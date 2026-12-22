// Height fog + god-ray composition — D3D12 port of D3D11's PS_PFX_Composition.hlsl (the uber shader that
// merges COMPOSE_HEIGHTFOG and COMPOSE_GODRAYS into one fullscreen blit over the finished scene).
//
// Difference from D3D11, and the reason this needs no scene-color copy: D3D11 renders into the backbuffer
// while sampling a full-resolution COPY of it (TX_Backbuffer) so it can do `lerp(color, fog, fog.a)` in the
// shader. Both composition terms are pure blend ops though — fog is an alpha lerp, god rays are additive —
// so this version emits PREMULTIPLIED output
//
//     rgb = fogColor * fogAlpha + godRays,   a = fogAlpha
//
// and the PSO blends it with SrcBlend=ONE / DestBlend=INV_SRC_ALPHA, which evaluates to exactly the same
// result directly against m_SceneColor. No copy, no extra full-res HDR texture, one pass.
//
// Depth and the god-ray texture are fetched bindlessly (SM6.6 ResourceDescriptorHeap) via b2 root constants;
// the two real constant buffers (b0 height fog, b1 atmosphere) are root CBVs.

#include "include/AtmosphericScattering.hlsl"    // declares cbuffer Atmosphere : register(b1)
#include "include/ForwardPlusTypes.hlsl"           // NUM_CSM_CASCADES for ShadowCB
#define SHADOWCB_REGISTER b3                       // only its DDGI block: fog lit by the probes
#include "include/ShadowCB.hlsl"
#include "include/DDGISample.hlsl"
#include "../include/SceneColorDither.hlsl"             // R11G11B10 scene colour: fog gradients band without it

//--------------------------------------------------------------------------------------
// Constant buffers
//--------------------------------------------------------------------------------------
// Mirrors ConstantBufferStructs.h's HeightfogConstantBuffer 1:1 (the same struct D3D11 uploads) — the CPU
// side fills it with a verbatim copy of D3D11PfxRenderer::RenderPostFXComposition's setup code.
cbuffer PFXBuffer : register( b0 )
{
    float4 HF_ProjParams;      // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
    matrix HF_InvView;
    float3 HF_CameraPosition;
    float  HF_FogHeight;

    float  HF_HeightFalloff;
    float  HF_GlobalDensity;
    float  HF_WeightZNear;
    float  HF_WeightZFar;

    float3 HF_FogColorMod;
    float  HF_pad2;

    float2 HF_ProjAB;
    float2 HF_JitterOffset;

    float4 HF_SunGlow;         // rgb = time-of-day glow toward a low sun (0 = off), see GSky::UpdateTimeOfDayGrade
    float4 HF_NightFog;        // rgb = open-sky night haze (day kinds may tint it), w = 1 when set
    float4 HF_SkyHaze;         // x = sky-coupled haze weight (0 = off), y = Mie g, z = 1 / dome horizon luma
    float4 HF_Glaze;           // golden glaze: x = azimuth lift, y = gain, z = haze floor start distance, w = floor coverage
};

cbuffer FogCompositeCB : register( b2 )
{
    uint HFC_DepthIndex;      // full-res depth SRV (reversed-Z), heap index
    uint HFC_GodRaysIndex;    // quarter-res god-ray SRV, heap index
    uint HFC_Flags;           // bit0 = height fog enabled, bit1 = god rays enabled
    uint HFC_HalfIndex;       // PSUpsample: the half-resolution fog (PSFogHalf output), heap index
    uint HFC_HalfDepthIndex;  // PSUpsample: PSFogHalf's log2 view distance per half-res pixel (R16F), heap index
    uint HFC_SkyVisIndex;     // with FOGFLAG_SKYVIS_TEX: PSViewerSkyVis's 1x1 result, heap index
    uint HFC_MsaaDepthIndex;  // GD_MSAA: the opaque scene's multisampled depth and (pre-fog) colour, heap indices
    uint HFC_MsaaColorIndex;
};

#define FOGFLAG_HEIGHTFOG 1u
#define FOGFLAG_GODRAYS   2u
#define FOGFLAG_EDGE_FULL 4u   // PSUpsample: unmatched pixels always evaluate the fog themselves (A/B of the old path)
#define FOGFLAG_SKYVIS_TEX 8u  // the viewer's sky visibility was computed once this frame (HFC_SkyVisIndex)

SamplerState SS_LinearClamp : register( s0 );   // god-ray upscale (quarter -> full res)
SamplerState SS_PointClamp  : register( s1 );   // depth (1:1, never filtered across silhouettes)

//--------------------------------------------------------------------------------------
// Height fog (inlined from PS_PFX_Composition.hlsl's COMPOSE_HEIGHTFOG block)
//--------------------------------------------------------------------------------------
// Reversed-Z with an infinite far plane: GothicAPI::GetProjectionMatrix pins _33=0 / _34=NearClip(1.0), so
// depth == 1 / viewZ and the reconstruction is a plain reciprocal — same as D3D11's
// ReconstructVSPositionFromDepthReverseZInfinite (Shaders/DepthReconstruction.h).
float3 VSPositionFromDepth( float depth, float2 vTexCoord )
{
    float linearZ = rcp( max( depth, 1e-8f ) );
    float2 uv = vTexCoord - HF_JitterOffset;
    float2 ndc = uv * float2( 2.0f, -2.0f ) + float2( -1.0f, 1.0f );
    float3 pos = float3( ndc * HF_ProjParams.xy * linearZ, linearZ );

    // Sky pixels (depth == 0, reversed-Z "infinite") reconstruct to an extremely large (~1e8) view-space
    // position. Right at the horizon its vertical component swings between huge positive/negative values
    // across adjacent pixels, destabilizing the height-falloff term below. Clamp to a bound comfortably
    // beyond HF_WeightZFar (where fog weight w already saturates to 1.0) so far/sky pixels get smooth,
    // fully-saturated fog instead of a discontinuity.
    float len = length( pos );
    float maxLen = HF_WeightZFar * 2.0f;
    if ( len > maxLen )
        pos *= maxLen / len;

    return pos;
}

float ComputeVolumetricFog( float3 cameraToWorldPos, float3 posOriginal );

// The depth the fog is evaluated at: the pixel's own, or with MSAA the sample's the caller picked.
#ifdef GD_MSAA
#include "include/MsaaEdge.hlsl"
static float g_FogDepth;
#define FOG_PIXEL_DEPTH( uv ) { Texture2D fogDepthTex = GD_HEAP( HFC_DepthIndex ); g_FogDepth = fogDepthTex.SampleLevel( SS_PointClamp, uv, 0 ).r; }
#define FOG_DEPTH( tex, uv ) g_FogDepth
#else
#define FOG_PIXEL_DEPTH( uv )
#define FOG_DEPTH( tex, uv ) tex.SampleLevel( SS_PointClamp, uv, 0 ).r
#endif

// Fog coverage alone (the alpha ComputeHeightFog returns), without the colour terms.
float FogAlphaAt( float depth, float2 texcoord )
{
    float3 position = mul( float4( VSPositionFromDepth( depth, texcoord ), 1 ), HF_InvView ).xyz;
    float3 posOriginal = position;
    position -= HF_CameraPosition;
    position.y -= HF_FogHeight;
    return saturate( 1.0f - ComputeVolumetricFog( position, posOriginal ) ) * 0.85f;
}

float ComputeVolumetricFog( float3 cameraToWorldPos, float3 posOriginal )
{
    float cVolFogHeightDensityAtViewer = exp( -HF_HeightFalloff );

    float lenOrig = distance(posOriginal, HF_CameraPosition);
    float len = length( cameraToWorldPos );
    float fogInt = len * cVolFogHeightDensityAtViewer;
    const float cSlopeThreshold = 0.01;

    float w = saturate( ( lenOrig - HF_WeightZNear ) / ( HF_WeightZFar - HF_WeightZNear ) );

    if ( abs( cameraToWorldPos.y ) > cSlopeThreshold )
    {
        float t = HF_HeightFalloff * cameraToWorldPos.y * w;
        fogInt *= ( abs( t ) > 0.0001 ? ( ( 1.0 - exp( -t ) ) / t ) : 1.0 );
    }

    return exp( -HF_GlobalDensity * w * fogInt );
}

// How open to the sky the viewer's surroundings are, from the rain/sky occlusion map in ShadowCB (the map
// PBRLighting.hlsl's SampleSkyVisibility reads; no comparison sampler here, so the compare is done by hand).
// 1 = open sky or no map, 0 = roofed. The camera and a ring around it, soft-compared, so walking through a
// doorway fades over a few metres rather than flipping the frame.
float FogOpenAt( Texture2D occMap, float2 texel, float3 p, float zPerWorld )
{
    float4 clip = mul( float4( p, 1.0 ), RainViewProj );
    float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    if ( any( uv < 0.0 ) || any( uv > 1.0 ) || clip.z < 0.0 || clip.z > 1.0 ) return 1.0;
    // normal-Z occluder depth: open where the point lies at or in front of the nearest caster. Bilinear PCF by hand.
    float4 occ = occMap.GatherRed( SS_PointClamp, uv );   // (-,+) (+,+) (+,-) (-,-) texel order
    float4 open = step( clip.z - 30.0 * zPerWorld, occ );
    float2 f = frac( uv / texel - 0.5 );
    return lerp( lerp( open.w, open.z, f.x ), lerp( open.x, open.y, f.x ), f.y );
}

float FogViewerSkyVisibility( float3 cameraPos )
{
    [branch]
    if ( RainShadowIndex == 0xFFFFFFFFu ) return 1.0;
    Texture2D occMap = GD_HEAP( RainShadowIndex );
    float w, h;
    occMap.GetDimensions( w, h );
    const float2 texel = float2( 1.0 / w, 1.0 / h );
    const float zPerWorld = length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) );

    float open = FogOpenAt( occMap, texel, cameraPos, zPerWorld );
    [unroll]
    for ( uint d = 0; d < 8; ++d )
    {
        float a = d * ( 3.14159265 / 4.0 );
        open += FogOpenAt( occMap, texel, cameraPos + float3( cos( a ), 0.0, sin( a ) ) * 300.0, zPerWorld );
    }
    return open / 9.0;
}

// Frame-uniform: read the value PSViewerSkyVis wrote this frame, else evaluate it here.
float ViewerSkyVisibility()
{
    [branch] if ( HFC_Flags & FOGFLAG_SKYVIS_TEX )
    {
        Texture2D<float> skyVis = GD_HEAP( HFC_SkyVisIndex );
        return skyVis.Load( int3( 0, 0, 0 ) );
    }
    return FogViewerSkyVisibility( HF_CameraPosition );
}

// How much of the air between the eye and a surface lies under open sky: six soft tests in the air along the
// view ray. Only consulted while the viewer is under cover (see ComputeHeightFog), where it keeps a long
// corridor covered to its end and lets a doorway's view of the valley have its outdoor haze.
float FogRaySkyVisibility( float3 cameraPos, float3 surfacePos )
{
    [branch]
    if ( RainShadowIndex == 0xFFFFFFFFu ) return 1.0;
    Texture2D occMap = GD_HEAP( RainShadowIndex );
    float w, h;
    occMap.GetDimensions( w, h );
    const float2 texel = float2( 1.0 / w, 1.0 / h );
    const float zPerWorld = length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) );

    float open = 0.0;
    [unroll]
    for ( uint k = 0; k < 6; ++k )
        open += FogOpenAt( occMap, texel, lerp( cameraPos, surfacePos, ( k + 0.5 ) / 6.0 ), zPerWorld );
    return open / 6.0;
}

float4 ComputeHeightFog( float2 texcoord, out float3 glaze )
{
    Texture2D depthTex = GD_HEAP( HFC_DepthIndex );

    float expDepth = FOG_DEPTH( depthTex, texcoord );
    float3 position = VSPositionFromDepth( expDepth, texcoord );
    position = mul( float4( position, 1 ), HF_InvView ).xyz;
    float3 posOriginal = position;
    position -= HF_CameraPosition;
    position.y -= HF_FogHeight;

    float fog = 1.0f - ComputeVolumetricFog( position, posOriginal );
    // The scattering function makes its input camera-relative itself (it subtracts AC_SpherePosition = camera + offset,
    // then AC_CameraPos = -offset), so it takes a WORLD position. Passing the camera-relative vector subtracted the camera
    // twice (ray = world - 2 * camera) and skewed the tint with the player's map position. Keep the FogHeight shift.
    float3 color = ApplyAtmosphericScatteringGround( GetAtmosphere(), position + HF_CameraPosition, HF_FogColorMod, true );

    // Darken / lighten the fog based on the day/night cycle (values copied from the D3D11 composition shader).
    float3 nightFogColor = float3( 0.12f, 0.18f, 0.27f );
    float nightTimeBlend = saturate( -AC_LightPos.y * 4.0f );
    color = lerp( color, HF_NightFog.w > 0.5f ? HF_NightFog.rgb : nightFogColor, nightTimeBlend );

    float darknessFactor = 2.5f;
    // AC_LightPos is a cbuffer scalar (frame-uniform), not per-pixel data.
    [branch]
    if ( AC_LightPos.y > 0.0f ) {
        darknessFactor -= ( AC_LightPos.y * 0.8f );
    }

    // Haze under a roof is not lit by the sky, so it must not follow the clock: covered pixels take the night
    // look (dim, blue-grey) at any hour. Fog Glow below still adds the probes' local light (torches) to it.
    // A viewer under open sky always sees outdoor haze: testing the coarse map out in the scene turned every
    // tree canopy and overhang into blocks of night colour. Only a covered viewer consults the view ray.
    float viewerVis = ViewerSkyVisibility();
    float skyVis = viewerVis;
    [branch]
    if ( viewerVis < 0.999 )
        skyVis = lerp( FogRaySkyVisibility( HF_CameraPosition, posOriginal ), 1.0, viewerVis );
    color = lerp( nightFogColor, color, skyVis );
    darknessFactor = lerp( 2.5f, darknessFactor, skyVis );

    // Never let the fog become a 100% solid wall of color.
    float maxFogOpacity = 0.85f;

    float3 fogRgb = saturate( color / darknessFactor );
    // The haze follows the sky behind it: brighter toward a low sun, darker and shifted away from it.
    fogRgb = SkyCoupledHaze( GetAtmosphere(), fogRgb, posOriginal - HF_CameraPosition, HF_SkyHaze, skyVis );
    // Dawn and dusk: haze toward a low sun forward-scatters its warm light. Covered haze sees no sun.
    float3 sunGlow = TimeOfDaySunGlow( HF_SunGlow.rgb, AC_LightPos, posOriginal - HF_CameraPosition ) * skyVis;
    fogRgb = saturate( fogRgb + sunGlow );
    // Sky coupling: the glow is also in-scattered sunlight ADDED over the scene (see PSComposite), so thin haze in
    // front of dark trees reads as a golden glaze rather than a khaki mix of gold fog and green leaves.
    // Only through air: the floor that lets it show over thin haze fades in with distance, so near trees and roofs
    // in front of the sun are not painted orange (the fog coverage below already rises with distance itself).
    float glazeCover = max( saturate( fog ) * maxFogOpacity,
        HF_Glaze.w * smoothstep( HF_Glaze.z, HF_Glaze.z + 9500.0, length( posOriginal - HF_CameraPosition ) ) );
    // A higher sun (07:00) still lights the haze band along the horizon under it: there the lobe follows the
    // sun's azimuth, fading out upward so it does not stand in the sky as a column.
    float3 glazeGlow = sunGlow;
    [branch] if ( HF_Glaze.x > 0.0 )
    {
        float3 v = posOriginal - HF_CameraPosition;
        float3 flatSun = float3( AC_LightPos.x, 0.0, AC_LightPos.z );
        float3 flatView = float3( v.x, 0.0, v.z );
        [branch] if ( dot( flatSun, flatSun ) > 1e-6 && dot( flatView, flatView ) > 1e-6 )
        {
            float3 azGlow = TimeOfDaySunGlow( HF_SunGlow.rgb, normalize( flatSun ), flatView ) * skyVis;
            float band = 1.0 - smoothstep( 0.0, 0.25, normalize( v ).y );
            glazeGlow = max( sunGlow, azGlow * ( HF_Glaze.x * band ) );
        }
    }
    glaze = glazeGlow * ( HF_SkyHaze.x * HF_Glaze.y ) * glazeCover;

    return float4( fogRgb, saturate( fog ) * maxFogOpacity );
}

//--------------------------------------------------------------------------------------
// Fullscreen triangle (same trick as Tonemap.hlsl / Bloom_Composite.hlsl)
//--------------------------------------------------------------------------------------
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VS_OUT VSFullscreen( uint vid : SV_VertexID )
{
    VS_OUT o;
    o.uv = float2( ( vid << 1 ) & 2, vid & 2 );
    o.pos = float4( o.uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

// The viewer's sky visibility, once per frame into a 1x1 R32F target (the fog passes read it as HFC_SkyVisIndex).
float PSViewerSkyVis( VS_OUT i ) : SV_TARGET
{
    return FogViewerSkyVisibility( HF_CameraPosition );
}

// Height fog, glaze and fog glow at one pixel, premultiplied (rgb = fog * alpha + added light, a = alpha), and the
// colour the blended result tends to (for the R11G11B10 dither). God rays are not part of it.
float4 FogTerms( float2 uv, out float3 ditherRef )
{
    float3 glaze;
    float4 fog = ComputeHeightFog( uv, glaze );
    float3 rgb = fog.rgb * fog.a;   // premultiplied — see the file header
    ditherRef = fog.rgb;
    // Golden glaze: light, so the scene behind is not dimmed; a floor of haze lets it show over near ground too
    rgb += glaze * 0.8;
    ditherRef += glaze * 0.8;
    // Fog Glow: the haze picks up the probes' local light (torches, spells, bounce). Added light, so the
    // scene behind is not dimmed; a thin floor of haze keeps it visible where Gothic's fog is near zero.
    [branch] if ( DdgiIrradianceIndex != 0u && GiFogGlow > 0.0 )
    {
        Texture2D depthTex = GD_HEAP( HFC_DepthIndex );
        float3 vpos = VSPositionFromDepth( FOG_DEPTH( depthTex, uv ), uv );
        float3 wpos = mul( float4( vpos, 1 ), HF_InvView ).xyz;
        float haze = max( fog.a, 0.06 );
        const float3 glow = DdgiFogLight( DdgiVolumeFromCB(), HF_CameraPosition, wpos, DdgiFlatAmbient(), SS_LinearClamp ) * ( DdgiIntensity * GiFogGlow * haze );
        rgb += glow;
        ditherRef += glow;
    }
    return float4( rgb, fog.a );
}

#ifdef GD_MSAA
// A pixel whose samples lie on different surfaces: every sample is fogged at its own depth over its own colour, then
// resolved to T. The blend target already holds the unfogged resolve C, so this returns the premultiplied pair with
// C ( 1 - alpha ) + rgb = T. Alpha is raised until rgb >= 0: the unsigned R11G11B10 target clips a negative source.
bool FogMsaaEdge( float2 uv, int2 px, out float4 fog, out float3 ditherRef )
{
    fog = 0.0;
    ditherRef = 0.0;
    float d[GD_MSAA];
    if ( !MsaaEdgeDepths( HFC_MsaaDepthIndex, px, g_FogDepth, d ) ) return false;
    Texture2DMS<float4> scene = GD_HEAP( HFC_MsaaColorIndex );
    float3 plain = 0.0, fogged = 0.0;
    float plainWeights = 0.0, foggedWeights = 0.0;
    [loop] for ( uint s = 0; s < GD_MSAA; ++s )
    {
        const float3 c = scene.Load( px, s ).rgb;
        g_FogDepth = d[s];
        float3 ref;
        const float4 f = FogTerms( uv, ref );
        const float3 r = c * ( 1.0 - f.a ) + f.rgb;
        const float wc = MsaaResolveWeight( c ), wr = MsaaResolveWeight( r );
        plain += c * wc;
        plainWeights += wc;
        fogged += r * wr;
        foggedWeights += wr;
    }
    plain /= plainWeights;
    fogged /= foggedWeights;
    const float3 keep = fogged / max( plain, 1e-6 );
    const float k = saturate( min( keep.r, min( keep.g, keep.b ) ) );
    fog = float4( max( fogged - plain * k, 0.0 ), 1.0 - k );
    ditherRef = fogged;
    return true;
}
#endif

float3 GodRaysAt( float2 uv )
{
    Texture2D godRayTex = GD_HEAP( HFC_GodRaysIndex );
    return godRayTex.SampleLevel( SS_LinearClamp, uv, 0 ).rgb;
}

float4 PSComposite( VS_OUT i ) : SV_TARGET
{
    float3 rgb = 0.0f;
    float  alpha = 0.0f;
    float3 ditherRef = 0.0f;   // what the blended result tends to: the fog colour plus the light added on top

    // Composition order matches D3D11: HeightFog (alpha blend) -> GodRays (additive). Both flags are uniform
    // across the draw, so these branches cost nothing.
    if ( HFC_Flags & FOGFLAG_HEIGHTFOG )
    {
        FOG_PIXEL_DEPTH( i.uv );
#ifdef GD_MSAA
        float4 fog;
        [branch] if ( !FogMsaaEdge( i.uv, int2( i.pos.xy ), fog, ditherRef ) ) fog = FogTerms( i.uv, ditherRef );
#else
        const float4 fog = FogTerms( i.uv, ditherRef );
#endif
        rgb = fog.rgb;
        alpha = fog.a;
    }

    if ( HFC_Flags & FOGFLAG_GODRAYS )
    {
        const float3 rays = GodRaysAt( i.uv );
        rgb += rays;
        ditherRef += rays;
    }

    return float4( DitherSceneColorBlend( rgb, ditherRef, uint2( i.pos.xy ) ), alpha );
}

//--------------------------------------------------------------------------------------
// Half-resolution fog (integrated GPUs, [Debug] HalfResFogOverride). The fog is smooth in screen space except at
// depth edges, so PSFogHalf evaluates it once per 2x2 block, at the block's top-left full-resolution pixel, into an
// RGBA16F target (premultiplied, no blend) plus that pixel's log2 view distance (R16F). PSUpsample blends it onto
// the scene at full resolution: every pixel takes the bilinear neighbours whose depth is similar to its own, read
// with one gather from the small depth target. God rays and the dither stay full resolution.
//--------------------------------------------------------------------------------------
// View distance of a reversed-Z depth with the infinite far plane (sky = very far), for the depth weights only.
float FogLinearDepth( float d ) { return rcp( max( d, 1e-8 ) ); }

struct FogHalfOut
{
    float4 fog   : SV_TARGET0;
    float  depth : SV_TARGET1;   // log2 view distance: the sky (1e8) stays in R16F range, steps are relative
};

FogHalfOut PSFogHalf( VS_OUT i )
{
    Texture2D depthTex = GD_HEAP( HFC_DepthIndex );
    float2 fullSize;
    depthTex.GetDimensions( fullSize.x, fullSize.y );
    const float2 src = min( floor( i.pos.xy ) * 2.0, fullSize - 1.0 );
    float3 ditherRef;
    FogHalfOut o;
    FOG_PIXEL_DEPTH( ( src + 0.5 ) / fullSize );
    o.fog = FogTerms( ( src + 0.5 ) / fullSize, ditherRef );
    o.depth = log2( FogLinearDepth( depthTex.Load( int3( src, 0 ) ).r ) );
    return o;
}

float4 PSUpsample( VS_OUT i ) : SV_TARGET
{
    Texture2D depthTex = GD_HEAP( HFC_DepthIndex );
    Texture2D halfTex = GD_HEAP( HFC_HalfIndex );
    Texture2D halfDepthTex = GD_HEAP( HFC_HalfDepthIndex );
    int2 halfSize;
    halfTex.GetDimensions( halfSize.x, halfSize.y );

    const int2 px = int2( i.pos.xy );
    const float depth = depthTex.Load( int3( px, 0 ) ).r;
    const float z = log2( FogLinearDepth( depth ) );

    // Half-res pixel h holds full-res pixel 2h. An even coordinate sits exactly on one, an odd one halfway between two.
    const int2 h0 = px >> 1;
    const float2 f = float2( px & 1 ) * 0.5;
    // The four candidates h0 + (0|1, 0|1) in one gather; the clamp sampler repeats the last row/column like min() did.
    const float4 zg = halfDepthTex.GatherRed( SS_PointClamp, ( float2( h0 ) + 1.0 ) / float2( halfSize ) );
    const float zs[4] = { zg.w, zg.z, zg.x, zg.y };   // gather order (-,+) (+,+) (+,-) (-,-) -> o = (0,0) (1,0) (0,1) (1,1)

    float4 sum = 0.0;
    float wsum = 0.0;
    float bestGap = 1e30;
    int2 best = h0;
    [unroll]
    for ( uint k = 0; k < 4; ++k )
    {
        const int2 o = int2( k & 1u, k >> 1 );
        const float bw = ( o.x ? f.x : 1.0 - f.x ) * ( o.y ? f.y : 1.0 - f.y );
        [branch] if ( bw > 0.0 )
        {
            const int2 h = min( h0 + o, halfSize - 1 );
            const float gap = abs( zs[k] - z );
            // Relative depth difference exp2(gap) - 1; past ~12 % the neighbour belongs to another surface (or the sky).
            const float w = bw * saturate( 1.0 - ( exp2( gap ) - 1.0 ) * 8.0 );
            [branch] if ( w > 0.0 )
            {
                sum += halfTex.Load( int3( h, 0 ) ) * w;
                wsum += w;
            }
            if ( gap < bestGap ) { bestGap = gap; best = h; }
        }
    }

    float4 fog;
    float3 ditherRef;
    FOG_PIXEL_DEPTH( i.uv );
#ifdef GD_MSAA
    [branch] if ( FogMsaaEdge( i.uv, px, fog, ditherRef ) ) {}
    else
#endif
    [branch] if ( wsum > 0.05 )
    {
        fog = sum / wsum;
        // The colour the result tends to, for the dither amplitude only.
        ditherRef = fog.rgb / max( fog.a, 0.06 );
    }
    else
    {
        // No neighbour on this surface (thin silhouettes, 1-2 px gaps). Take the closest-depth neighbour's fog colour
        // and rescale it to this pixel's own coverage, which is cheap; only a pixel that needs real fog where that
        // neighbour has almost none (sky seen through a gap in near foliage) has no colour to borrow and evaluates it.
        const float4 n = halfTex.Load( int3( best, 0 ) );
        const float a = FogAlphaAt( depth, i.uv );
        [branch] if ( ( HFC_Flags & FOGFLAG_EDGE_FULL ) || ( n.a < 0.02 && a > n.a + 0.1 ) )
        {
            fog = FogTerms( i.uv, ditherRef );
        }
        else
        {
            fog = n.a >= 0.02 ? float4( n.rgb * ( a / n.a ), a ) : n;
            ditherRef = fog.rgb / max( fog.a, 0.06 );
        }
    }

    float3 rgb = fog.rgb;
    if ( HFC_Flags & FOGFLAG_GODRAYS )
    {
        const float3 rays = GodRaysAt( i.uv );
        rgb += rays;
        ditherRef += rays;
    }
    return float4( DitherSceneColorBlend( rgb, ditherRef, uint2( px ) ), fog.a );
}
