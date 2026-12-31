// D3D12 water surfaces — port of the D3D11 spec pair VS_ExWater.hlsl + PS_Water.hlsl.
//
// The MVP version of this shader was a flat alpha-blended texture lookup: no refraction, no reflection,
// and translucency faked with a constant `WaterAlpha` on an SRC_ALPHA/INV_SRC_ALPHA blend. That reads as
// "too solid" because real water here is NOT a blended surface at all — D3D11 draws water OPAQUE
// (GothicBlendStateInfo::SetDefault leaves BlendEnabled = false) and does the see-through part itself, by
// sampling a *copy* of the finished scene through a distorted UV. That is what makes shallow water show
// the ground beneath it, deep water go dark, and the surface pick up sky/geometry reflections.
//
// The shading itself is include/WaterShading.hlsl, shared with PS_Water.hlsl. It runs in D3D11's gamma
// space: the hooks below convert the linear scene copy in and the result back out, so both backends match.
//
// Two deliberate deviations from D3D11:
//   1. SSR quality is a RUNTIME uniform (SsrMaxSteps/SsrRefineSteps from the CB), not the SSR_QUALITY
//      compile-time permutation. D3D12 shaders are baked at Init() and this backend has no live shader
//      reload yet (see D3D12GraphicsEngine::ReloadShaders), so a macro permutation would need a restart
//      to change; the loop bounds are uniform across the draw, so the branch is free.
//   2. Every screen-space input (scene copy, depth copy, distortion, reflection cube) is fetched
//      BINDLESSLY via SM6.6 ResourceDescriptorHeap instead of fixed t2..t5 slots. Only the per-material
//      diffuse still rides a descriptor table, because the color loop rebinds it per texture batch.
//   3. The vertex waves (D3D11's SHD_WATERANI permutation) are the runtime WaveAnimation mode, for the
//      same reason as 1.

#include "include/AtmosphericScattering.hlsl"   // ApplyAtmosphericScatteringGround + the Atmosphere cbuffer (b1)
#include "../include/MathHelpers.hlsl"
#include "../include/SsrThickness.hlsl"
#include "../include/WaterVertexWaves.hlsl"

cbuffer WorldCB : register(b0) { float4x4 ViewProj; };   // root constants, VS only

cbuffer WaterCB : register(b2)
{
    float4x4 RI_Projection;      // Gothic's projection matrix, uploaded verbatim (mul(v, M) == M*v, see below)
    float4x4 RI_View;            // world->view, likewise verbatim — same as D3D11's RefractionInfo.RI_View

    float2 RI_ViewportSize;
    float  RI_Time;              // seconds, drives the distortion scroll (D3D11: GetTimeSeconds)
    float  RI_TotalTime;         // milliseconds, drives the per-material UV scroll (D3D11: M_TotalTime)

    float3 RI_CameraPosition;
    float  RI_ProjA;             // == HLSL RI_Projection._33 — see the depth note below
    float  RI_ProjB;             // == HLSL RI_Projection._43
    uint   DepthIndex;           // R32_FLOAT SRV of the pre-water depth copy
    uint   SceneIndex;           // HDR SRV of the pre-water scene-color copy
    uint   DistortionIndex;      // distortion2.dds

    uint   ReflectionCubeIndex;  // reflect_cube.dds as a TextureCube (0xFFFFFFFF = unavailable)
    uint   SsrMaxSteps;          // 0 disables SSR entirely (WATER_SSR_DISABLED)
    uint   SsrRefineSteps;
    uint   UseAtmosphere;        // 0 when GSky had no atmosphere data this frame (skip scattering)

    uint   CameraUnderwater;     // 1 while the camera is below the surface: no water body above it
    uint   SurfaceDepthIndex;    // depth after the water prepass, for shore probes (0xFFFFFFFF = unavailable)
    float  OceanClimate;         // 0 = coastal Khorinis, 1 = clear Jharkendar
    float  OceanTintStrength;

    float3 MoonDir;              // world space, toward the moon
    float  MoonGlint;            // 0 by day, below the horizon, in fog and rain
    float3 OceanTint;            // luma-neutral regional ocean tint
    float  MoonDisc;             // visibility of the moon disc in the sky

    uint   LowCloudIndex;        // premultiplied low cloud layer (0xFFFFFFFF = none)
    float  SkyReflection;        // 1 = march the reflected sky in screen space
    uint   SkyAverageIndex;      // 4x1 average on-screen sky, linear (0xFFFFFFFF = none)
    float  OceanTexture;         // 0 = pure water body, 1 = legacy-strength texture blend

    uint   RtColorIndex;         // WaterRT.hlsl result, premultiplied (0xFFFFFFFF = screen-space reflections)
    uint   RtDistanceIndex;      // its hit distance, premultiplied
    uint   WaveAnimation;        // WATER_WAVES_*, for water materials with a wave mode
    float  ShoreFoam;            // 0 = off, 1 = ocean only, 2 = all water

    float4 ShoreFieldMapping;    // xy = field corner (world xz), zw = 1 / its extent
    uint   ShoreFieldIndex;      // ShoreField.cpp: distance, depth, seaward xz (0xFFFFFFFF = none)
    float  ShoreFieldState;      // 0 = no shoreline field, 1 = field, 2 = debug paint
    uint   OceanDispIndex;       // FFT ocean displacement array, D3D12Ocean.h (0xFFFFFFFF = not simulated)
    uint   OceanDerivIndex;

    float4 OceanTile;            // cascade tile sizes in metres, 0 = unused
    float4 OceanParams;          // x tile texels N, y world units per metre, z unused, w max tess factor of the tessellated wave water
    float4 OceanDirection;       // x wind drift (rad, rotates the whole sea), y shore swell height (world units), z shore swell phase (cycles), w unused

    float3 SunGlint;             // sun reflection colour, gamma space (sky coupling: the sun's own colour)
    uint   SkyEnvIndex;          // sky-IBL radiance cube, linear (0xFFFFFFFF = none)
    float  SkyEnvMip;            // mip the reflection fallback reads
    float  SkyCoupling;          // 0..1: the fallback cube follows the live sky instead of reflect_cube.dds
    uint   VisGateIndex;         // PSVisible: the SSR copy gate's UAV slot + 1 (Shaders/D3D12/SsrGate.hlsl), 0 = none
    uint   RippleIndex;          // wake ripple slope texture, D3D12WaterRipples.h (0xFFFFFFFF = none)

    float4 RippleMapping;        // xy = map corner (world xz), z = 1 / map extent, w = slope gain

    uint   SsprIndex;            // planar mirror (Sspr.hlsl): premultiplied mipped color, height at +1; 0xFFFFFFFF = none
    float  SsprPlaneY;           // the water plane it mirrors across
    uint2  SsprPad;
};

#define WATER_FIELDS_BATCH( F, S ) F( S, uint, IsOcean )   // per texture batch: NW_WATER_LAKE*, pushed (include/RootLayout_Passes.hlsli)
#include "include/RootLayout_Passes.hlsli"
GD_SLOT_CBUFFER( WATER, BATCH, WaterBatchCB )

Texture2D    tx  : register(t0);   // per-material diffuse (descriptor table — rebound per texture batch)
SamplerState smp : register(s0);   // linear WRAP  — diffuse + the world-space distortion lookups
SamplerState smpClamp : register(s1); // linear CLAMP — screen-space fetches (scene copy, depth copy)

// Octahedral normal decode — matches Shaders/VertexPacking.h DecodeOctNormal (the packed 36-byte world
// vertex stores its world-space normal as an R16G16_SNORM octahedral pair).
float3 DecodeOctNormal( float2 e )
{
    float3 n = float3( e.xy, 1.0 - abs( e.x ) - abs( e.y ) );
    float t = saturate( -n.z );
    n.xy += select( n.xy >= 0.0, -t, t );
    return normalize( n );
}

struct VS_IN  { float3 pos : POSITION; float2 nrm : NORMAL; float2 uv : TEXCOORD0; float2 scroll : TEXCOORD1; float4 col : DIFFUSE; };
// Vertex pulling: the VS entry points take only the vertex id and read the same fields from the world VB (include/WorldVertexPull.hlsl).
#include "include/WorldVertexPull.hlsl"
struct VS_ENTRY_IN { uint vid : SV_VertexID; };
VS_IN FetchWaterVertex( VS_ENTRY_IN e )
{
    const WorldRawVertex v = LoadWorldRaw( e.vid );
    VS_IN i;
    i.pos = v.pos; i.nrm = v.nrm; i.uv = v.uv; i.scroll = v.scroll; i.col = v.col;
    return i;
}
struct VS_OUT
{
    float4 clip    : SV_POSITION;
    float2 uv      : TEXCOORD0;
    float2 vz      : TEXCOORD1;   // .x = view-space Z, .y = view-space distance (D3D11's vTexcoord2)
    float3 light   : TEXCOORD2;   // WaterVertexLight
    float3 wnrm    : TEXCOORD3;   // geometric world normal — waterfall detection only
    float3 wpos    : TEXCOORD4;
    float2 oxz     : TEXCOORD5;   // undisplaced world xz (simulated ocean only; the FFT is sampled there)
};

VS_OUT VSMain( VS_ENTRY_IN e )
{
    const VS_IN i = FetchWaterVertex( e );
    VS_OUT o;
    float3 pos = i.pos;
    [branch] if ( WaveAnimation != WATER_WAVES_OFF ) pos += WaterWaveOffset( pos, i.col, RI_TotalTime, WaveAnimation );
    o.clip = mul( float4( pos, 1.0 ), ViewProj );
    float2 ani = i.scroll * RI_TotalTime;   // scroll delta (TexCoord2) * total time (ms), like VS_ExWater
    ani -= floor( ani );                    // wrap to [0,1) so the float stays precise over long sessions
    o.uv = i.uv + ani;
    o.light = WaterVertexLight( i.col );
    o.wnrm = DecodeOctNormal( i.nrm );      // already world-space
    o.wpos = pos;
    // mul(v, M) with a verbatim-uploaded Gothic matrix evaluates to M*v (see CLAUDE.md's column-major
    // note) — the same convention D3D11's PS_Water/VS_ExWater rely on.
    o.vz.x = mul( float4( pos, 1.0 ), RI_View ).z;
    o.vz.y = length( mul( float4( pos, 1.0 ), RI_View ) );
    o.oxz = i.pos.xz;
    return o;
}

// --- Depth-only prepass (mirrors D3D11's "DrawWaterSurfaces::ZPrepass": same VS transform, null PS,
// color writes masked off, depth-write ON). Water is drawn depth-read-only in the color pass, so without
// this the main depth buffer keeps the OPAQUE geometry behind the water surface (or the far plane over
// open ocean) — and every later pass that reconstructs world position from depth (height fog, god rays)
// then fogs the sea floor / sky instead of the water surface. Also makes overlapping water surfaces blend
// once instead of stacking, since the color pass's GREATER_EQUAL test now only passes on the nearest layer.
// No alpha clip here (unlike the world/VOB prepass): water opacity is decided by the refraction math in
// the PS, not by the diffuse texture's alpha, so clipping on it would punch holes into the depth.
//
// The prepass PSO reuses **VSMain verbatim** (like D3D11 reuses VS_ExWater for its Z-prepass) rather than a
// leaner position-only VS. That is deliberate and load-bearing: a separate VS is only *algebraically* equal,
// and DXC/the driver may emit a different instruction sequence for the same matrix multiply, so the two
// passes can disagree by an ULP. Gothic's water is full of coplanar/near-coplanar overlapping surfaces (two
// water materials meeting, double-sided quads), and a 1-ULP disagreement there makes the color pass'
// GREATER_EQUAL test reject the layer the prepass accepted on some pixels but not others — i.e. exactly the
// z-fighting/shimmering patchwork of stacked water textures. Same VS => bit-identical depth => coplanar
// layers all compare EQUAL and blend, stable. Only the PS below is swapped out.
void PSDepth( float4 clip : SV_POSITION ) {}   // subset of VS_OUT's signature; writes nothing

// Visibility test before the opaque snapshot (D3D12Water.cpp DrawWaterVisibility): the prepass geometry, depth-tested
// against the opaque depth without writing it. Any surviving pixel asks the gate for the snapshot this frame, so
// water hidden behind terrain costs no full-screen copy. Helper lanes' stores are dropped, so a real lane writes.
// It records the lowest visible water row (+1) rather than the full-copy flag, so the gate may copy only the rows
// the water reads (SsrGate.hlsl [36]).
[earlydepthstencil]
void PSVisible( float4 clip : SV_POSITION )
{
    [branch] if ( VisGateIndex != 0u && !IsHelperLane() )
    {
        const uint row = WaveActiveMax( uint( clip.y ) ) + 1u;
        if ( WaveIsFirstLane() )
        {
            RWByteAddressBuffer gate = GD_HEAP( VisGateIndex - 1u );
            gate.InterlockedMax( 36, row );
        }
    }
}

//--------------------------------------------------------------------------------------
// Depth helpers
//
// The main camera writes reversed-Z with an infinite far plane, so linear view Z is
// RI_ProjB / (raw - RI_ProjA). Gothic pins those to 1.0 / 0.0 (i.e. plain rcp(raw)), but the two values
// are uploaded rather than baked so this stays exactly D3D11's `RI_Projection._43 / (d - _33)` formula.
//--------------------------------------------------------------------------------------
float LinearizeWaterDepth( float raw ) { return RI_ProjB / ( raw - RI_ProjA ); }

// Point-sample (Load), never bilinear: at silhouette edges of thin geometry (masts, poles) bilinear
// filtering blends foreground and far-background raw depth into a phantom Z that matches no real surface.
// The ray "hits" that phantom depth and then samples the bright sky behind the edge -> sparse blue/white
// speckles. Nearest-texel depth removes those false intersections. (Verbatim reasoning from PS_Water.)
float SSR_SceneZ( float2 uv )
{
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    int2 px = clamp( int2( uv * RI_ViewportSize ), int2( 0, 0 ), int2( RI_ViewportSize ) - 1 );
    return LinearizeWaterDepth( depthTex.Load( int3( px, 0 ) ).r );
}


//--------------------------------------------------------------------------------------
// Screen-space reflections — a direct port of PS_Water.hlsl's TraceWaterSSR. Marches the (wave-perturbed)
// reflection ray in view space against the copied scene depth and returns the scene color at the hit. On
// a miss the confidence is 0 so the caller falls back to the static reflection cube.
//--------------------------------------------------------------------------------------
#define SSR_MAX_DISTANCE    30000.0f  // view-space units the ray may travel
#define SSR_START_BIAS      2.0f      // push off the surface to avoid self-intersection
#define SSR_MAX_RADIANCE    4096.0f   // linear cap: the gamma-space shading's ^2.2 must stay inside fp16

bool SSR_ClipToUV( float4 clip, out float2 uv )
{
    if ( clip.w <= 0.0f ) { uv = float2( 0.0f, 0.0f ); return false; }
    uv = ( clip.xy / clip.w ) * float2( 0.5f, -0.5f ) + 0.5f;
    return true;
}

bool SSR_ProjectToUV( float3 posVS, out float2 uv ) { return SSR_ClipToUV( mul( float4( posVS, 1.0f ), RI_Projection ), uv ); }

static float2 g_WaterScreenUV;   // set first thing in PSMain

// --- Planar mirror (Sspr.hlsl) -----------------------------------------------------------------------------------
#define SSPR_PLANE_TOLERANCE 60.0f   // world units a (wave-displaced) pixel may sit off the mirrored plane
#define SSPR_BLUR_CONE       0.006f  // blur radius per unit of reflected distance (~0.35 degrees)

// The mirror holds, at each screen texel, the scene point whose reflection across the plane lands there, and its
// height above the plane. Follow the (wave-bent) reflected ray to that height and look up its mirror image there:
// two passes converge on the point the ray meets, so waves distort the mirror with the right parallax.
float3 WaterPlanarReflection( float3 worldPos, float3 dir, out float coverage, out float travelled )
{
    coverage = 0.0f;
    travelled = 0.0f;
    Texture2D<float4> tex = GD_HEAP( SsprIndex );
    Texture2D<float> heightTex = GD_HEAP( SsprIndex + 1u );
    uint w, h, mips;
    tex.GetDimensions( 0, w, h, mips );
    const float2 size = float2( w, h );

    const float originH = worldPos.y - SsprPlaneY;
    float2 uv = g_WaterScreenUV;
    float hitH = 0.0f;
    [unroll] for ( uint k = 0; k < 2u; ++k )
    {
        const float sh = heightTex.Load( int3( clamp( int2( uv * size ), int2( 0, 0 ), int2( size ) - 1 ), 0 ) );
        if ( sh <= 0.0f ) break;   // nothing mirrored here: keep the last lookup
        hitH = sh;
        const float t = max( ( sh - originH ) / max( dir.y, 0.02f ), 0.0f );
        const float3 p = worldPos + dir * t;
        const float3 mirrored = float3( p.x, 2.0f * SsprPlaneY - p.y, p.z );
        float2 m;
        if ( !SSR_ProjectToUV( mul( float4( mirrored, 1.0f ), RI_View ).xyz, m ) ) return 0.0f;
        uv = m;
        travelled = t;
    }
    if ( any( uv < 0.0f ) || any( uv > 1.0f ) ) return 0.0f;
    if ( hitH <= 0.0f ) travelled = SSR_MAX_DISTANCE * 0.25f;

    // Blur with the reflected distance: mip n box-filters 2^n texels
    const float viewZ = max( mul( float4( worldPos, 1.0f ), RI_View ).z, 1.0f );
    const float radiusPx = SSPR_BLUR_CONE * travelled * RI_Projection._22 * 0.5f * size.y / viewZ;
    const float lod = clamp( log2( max( radiusPx, 1.0f ) ), 0.0f, float( mips - 1u ) );
    const float4 s = tex.SampleLevel( smpClamp, uv, lod );
    const float2 edge = smoothstep( 0.0f, 0.03f, uv ) * smoothstep( 0.0f, 0.03f, 1.0f - uv );
    coverage = saturate( s.a ) * edge.x * edge.y * saturate( 1.0f - travelled / SSR_MAX_DISTANCE );
    return s.a > 1e-3f && all( isfinite( s.rgb ) ) ? min( s.rgb / s.a, SSR_MAX_RADIANCE ) : 0.0f;
}

float3 TraceWaterSSR( float3 worldPos, float3 reflectDirWS, out float confidence, out float hitDistance )
{
    confidence = 0.0f;
    hitDistance = 0.0f;

    float3 originVS = mul( float4( worldPos, 1.0f ), RI_View ).xyz;
    float3 dirVS = normalize( mul( float4( reflectDirWS, 0.0f ), RI_View ).xyz );

    // Quadratic step spacing: short steps near the water catch thin foliage, long ones reach the far shore.
    // Binary search recovers precision at the hit.
    float startBias = max( SSR_START_BIAS, originVS.z * 0.002f );

    // The ray is linear in clip space: project its origin and direction once, then step with FMAs
    const float4 clipOrigin = mul( float4( originVS, 1.0f ), RI_Projection );
    const float4 clipDir = mul( float4( dirVS, 0.0f ), RI_Projection );
    float prevT = startBias;

    [loop]
    for ( uint i = 0; i < SsrMaxSteps; ++i )
    {
        float s = (float)( i + 1 ) / (float)SsrMaxSteps;
        float travelled = startBias + SSR_MAX_DISTANCE * s * s;
        float curZ = originVS.z + dirVS.z * travelled;

        float2 uv;
        if ( !SSR_ClipToUV( clipOrigin + clipDir * travelled, uv ) )
            return float3( 0.0f, 0.0f, 0.0f ); // behind camera -> fall back to cube
        if ( any( uv < 0.0f ) || any( uv > 1.0f ) )
            return float3( 0.0f, 0.0f, 0.0f ); // left the screen -> fall back to cube

        float sceneZ = SSR_SceneZ( uv );
        float curDelta = curZ - sceneZ;

        // Behind a surface no nearer than the previous sample: a crossing. A much nearer surface is a foreground
        // occluder (player, thin branches) the ray passes behind; the march stays "in front" and continues.
        const float thickness = SsrHitThickness( curZ );
        if ( curDelta >= 0.0f && sceneZ >= originVS.z + dirVS.z * prevT - thickness )
        {
            // Binary-search refine; samples behind a foreground occluder count as in front.
            float lo = prevT;
            float hi = travelled;
            float2 hitUV = uv;
            float hitGap = curDelta;
            [loop]
            for ( uint j = 0; j < SsrRefineSteps; ++j )
            {
                float mid = ( lo + hi ) * 0.5f;
                float2 midUV;
                if ( !SSR_ClipToUV( clipOrigin + clipDir * mid, midUV ) )
                    break;
                float midSceneZ = SSR_SceneZ( midUV );
                float midGap = originVS.z + dirVS.z * mid - midSceneZ;
                if ( midGap >= 0.0f && midSceneZ >= originVS.z + dirVS.z * lo - thickness ) { hi = mid; hitUV = midUV; hitGap = midGap; }
                else                                                                          { lo = mid; }
            }

            // A real surface converges to a gap within the last search interval; a larger one means the ray passed
            // behind a thin object, whose outline would smear over the water.
            if ( hitGap < thickness + ( hi - lo ) )
            {
                // Fade only in the outermost sliver near the screen borders (where the reflected data
                // genuinely runs out), plus at the end of the ray.
                float2 edge = smoothstep( 0.0f, 0.001f, hitUV ) * smoothstep( 0.0f, 0.001f, 1.0f - hitUV );
                float edgeFade = edge.x * edge.y;
                float distFade = saturate( 1.0f - travelled / SSR_MAX_DISTANCE );

                Texture2D sceneTex = GD_HEAP( SceneIndex );
                float3 hitColor = sceneTex.SampleLevel( smpClamp, hitUV, 0 ).rgb;
                if ( !all( isfinite( hitColor ) ) )
                    return float3( 0.0f, 0.0f, 0.0f );   // a NaN/Inf scene pixel falls back to the cube instead of spreading
                confidence = edgeFade * distFade;
                hitDistance = travelled;
                return min( hitColor, SSR_MAX_RADIANCE );
            }
        }

        prevT = travelled;
    }

    return float3( 0.0f, 0.0f, 0.0f ); // nothing hit -> fall back to cube
}

//--------------------------------------------------------------------------------------
// Hooks for include/WaterShading.hlsl, which shades in gamma space like D3D11
//--------------------------------------------------------------------------------------
float3 WaterToGamma( float3 c ) { return pow( max( c, 0.0f ), 1.0f / 2.2f ); }
float3 WaterToLinear( float3 c ) { return pow( max( c, 0.0f ), 2.2f ); }

float WaterSceneRawDepth( float2 uv )
{
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    return depthTex.SampleLevel( smpClamp, uv, 0 ).r;
}

float WaterSceneRawDepthTexel( float2 uv )
{
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    int2 px = clamp( int2( uv * RI_ViewportSize ), int2( 0, 0 ), int2( RI_ViewportSize ) - 1 );
    return depthTex.Load( int3( px, 0 ) );
}

float WaterSurfaceRawDepth( float2 uv )
{
    if ( SurfaceDepthIndex == 0xFFFFFFFFu ) return 0.0f;
    Texture2D<float> depthTex = GD_HEAP( SurfaceDepthIndex );
    return depthTex.SampleLevel( smpClamp, uv, 0 ).r;
}

float WaterLinearDepth( float raw ) { return LinearizeWaterDepth( raw ); }
float3 WaterWorldToView( float3 p ) { return mul( float4( p, 1.0f ), RI_View ).xyz; }
float3 WaterWorldDirToView( float3 d ) { return mul( d, (float3x3)RI_View ); }
float4 WaterViewToClip( float4 v ) { return mul( v, RI_Projection ); }


float3 WaterSceneColor( float2 uv )
{
    Texture2D sceneTex = GD_HEAP( SceneIndex );
    return WaterToGamma( sceneTex.SampleLevel( smpClamp, uv, 0 ).rgb );
}

float3 WaterDistortion( float2 uv )
{
    Texture2D distortionTex = GD_HEAP( DistortionIndex );
    return distortionTex.Sample( smp, uv ).xyz;
}

float3 WaterDiffuse( float2 uv ) { return tx.Sample( smp, uv ).rgb; }   // gamma-encoded texels, used as-is

float3 WaterCube( float3 dir )
{
    float3 cube = float3( 0.0f, 0.0f, 0.0f );
    if ( ReflectionCubeIndex != 0xFFFFFFFFu )
    {
        TextureCube reflectionCube = GD_HEAP( ReflectionCubeIndex );
        cube = reflectionCube.Sample( smp, dir ).xyz;
    }
    // Sky coupling: where nothing better is reflected, the water shows the sky that is actually up there (the
    // sky-IBL cube: the scattering dome by day, Gothic's palette at night) instead of a fixed blue sky.
    [branch] if ( SkyCoupling > 0.0f && SkyEnvIndex != 0xFFFFFFFFu )
    {
        TextureCube skyEnv = GD_HEAP( SkyEnvIndex );
        float3 up = normalize( float3( dir.x, max( dir.y, 0.02f ), dir.z ) );   // the cube's lower half is ground bounce
        cube = lerp( cube, WaterToGamma( skyEnv.SampleLevel( smp, up, SkyEnvMip ).rgb ), SkyCoupling );
    }
    return cube;
}

float3 WaterSunGlintColor() { return SunGlint; }

float3 WaterScatterGround( float3 worldPos, float3 color )
{
    return UseAtmosphere != 0 ? ApplyAtmosphericScatteringGround( GetAtmosphere(), worldPos, color ) : color;
}

bool WaterSSREnabled() { return SsrMaxSteps > 0 || RtColorIndex != 0xFFFFFFFFu; }

// Away from the field: as far from any shore as WATER_SHORE_FAR / WATER_SHORE_NO_FLOOR say
float4 WaterShoreField( float2 xz )
{
    float2 uv = ( xz - ShoreFieldMapping.xy ) * ShoreFieldMapping.zw;
    if ( ShoreFieldIndex == 0xFFFFFFFFu || any( uv < 0.0f ) || any( uv > 1.0f ) ) return float4( 30000.0f, 5000.0f, 0.0f, 0.0f );
    Texture2D field = GD_HEAP( ShoreFieldIndex );
    return field.SampleLevel( smpClamp, uv, 0 );
}

// ---- simulated ocean (OceanSurface.hlsl): the tessellated sea samples the FFT cascades --------------------------------------
#define OceanTexels OceanParams.x
#define OceanUnitsPerMetre OceanParams.y
float4 OceanFetchDisp( uint c, float2 uv, float lod )
{
    Texture2DArray<float4> t = GD_HEAP( OceanDispIndex );
    return t.SampleLevel( smp, float3( uv, c ), lod );
}
float4 OceanFetchDeriv( uint c, float2 uv, float lod )
{
    Texture2DArray<float4> t = GD_HEAP( OceanDerivIndex );
    return t.SampleLevel( smp, float3( uv, c ), lod );
}

float4 WaterLowClouds( float2 uv )   // stored in gamma space like the shading here
{
    if ( LowCloudIndex == 0xFFFFFFFFu ) return float4( 0.0f, 0.0f, 0.0f, 0.0f );
    Texture2D clouds = GD_HEAP( LowCloudIndex );
    return clouds.SampleLevel( smpClamp, uv, 0 );
}

float4 WaterSkyAverage()
{
    if ( SkyAverageIndex == 0xFFFFFFFFu ) return float4( 0.0f, 0.0f, 0.0f, 0.0f );
    Texture2D<float> avg = GD_HEAP( SkyAverageIndex );
    float3 c = float3( avg.Load( int3( 0, 0, 0 ) ), avg.Load( int3( 1, 0, 0 ) ), avg.Load( int3( 2, 0, 0 ) ) );
    return float4( WaterToGamma( c ), avg.Load( int3( 3, 0, 0 ) ) );
}


// Wakes of wading and swimming characters (WaterRipples.hlsl): surface slope at a world position, faded out where a pixel
// covers more than a couple of the field's 25 cm texels (it would only alias there)
float2 WaterRippleSlope( float2 xz, float footprint )
{
    if ( RippleIndex == 0xFFFFFFFFu ) return float2( 0.0f, 0.0f );
    float2 uv = ( xz - RippleMapping.xy ) * RippleMapping.z;
    if ( any( uv < 0.0f ) || any( uv > 1.0f ) ) return float2( 0.0f, 0.0f );
    Texture2D<float2> slope = GD_HEAP( RippleIndex );
    float fade = 1.0f - smoothstep( 15.0f, 60.0f, footprint );
    return slope.SampleLevel( smpClamp, uv, 0 ) * ( RippleMapping.w * fade );
}

float3 WaterTraceSSR( float3 worldPos, float3 dir, out float confidence, out float hitDistance )
{
    [branch] if ( RtColorIndex != 0xFFFFFFFFu )
    {
        // Premultiplied by coverage, so the bilinear upsample does not bleed misses into hits
        Texture2D rtColor = GD_HEAP( RtColorIndex );
        Texture2D<float> rtDistance = GD_HEAP( RtDistanceIndex );
        float4 c = rtColor.SampleLevel( smpClamp, g_WaterScreenUV, 0 );
        float inv = c.a > 1e-4 ? 1.0f / c.a : 0.0f;
        float3 hitColor = c.rgb * inv;
        confidence = all( isfinite( hitColor ) ) ? saturate( c.a ) : 0.0f;
        hitDistance = rtDistance.SampleLevel( smpClamp, g_WaterScreenUV, 0 ) * inv;
        return WaterToGamma( confidence > 0.0f ? min( hitColor, SSR_MAX_RADIANCE ) : 0.0f );
    }
    // On swell flanks the wave normal tilts the reflected ray below the water plane, and the march then reads the
    // bed under the surface (dark bands along the crests). A reflection never leaves below the plane: run along it.
    dir.y = max( dir.y, 0.01f );
    dir = normalize( dir );

    float planarCoverage = 0.0f, planarDistance = 0.0f;
    float3 planar = 0.0f;
    [branch] if ( SsprIndex != 0xFFFFFFFFu && abs( worldPos.y - SsprPlaneY ) < SSPR_PLANE_TOLERANCE )
        planar = WaterPlanarReflection( worldPos, dir, planarCoverage, planarDistance );
    [branch] if ( planarCoverage > 0.995f )
    {
        confidence = planarCoverage;
        hitDistance = planarDistance;
        return WaterToGamma( planar );
    }
    // The march fills what the mirror lacks (holes, the screen edges, water off the plane)
    float marchConfidence, marchDistance;
    const float3 march = TraceWaterSSR( worldPos, dir, marchConfidence, marchDistance );
    const float marchWeight = marchConfidence * ( 1.0f - planarCoverage );
    confidence = saturate( planarCoverage + marchWeight );
    const float inv = confidence > 1e-4f ? 1.0f / confidence : 0.0f;
    hitDistance = ( planarDistance * planarCoverage + marchDistance * marchWeight ) * inv;
    return WaterToGamma( ( planar * planarCoverage + march * marchWeight ) * inv );
}

#include "../include/OceanSurface.hlsl"

// The sea at an undisplaced position: calmed and turned towards the shore by the baked field
OceanSurfaceSample OceanAt( float2 xz, float footprintM, float4 field )
{
    return OceanEvaluateAtShore( xz, footprintM, field, OceanDirection.x );
}

#include "../include/WaterShading.hlsl"

#ifdef GD_MSAA
// The pixel whose floor depth and scene colour the water is shaded with: where an object hides the centre, a neighbour that
// sees water. The object itself would count as a floor right under the surface (foam, no refraction).
float2 WaterFloorPixel( float4 clip )
{
    static const int2 kNeighbours[8] = { int2( 1, 0 ), int2( -1, 0 ), int2( 0, 1 ), int2( 0, -1 ), int2( 1, 1 ), int2( -1, -1 ), int2( 1, -1 ), int2( -1, 1 ) };
    Texture2D<float> sceneDepth = GD_HEAP( DepthIndex );
    [branch] if ( sceneDepth.Load( int3( clip.xy, 0 ) ) <= clip.z ) return clip.xy;
    [loop] for ( uint n = 0; n < 8; ++n )
    {
        const int2 pixel = int2( clip.xy ) + kNeighbours[n];
        if ( any( pixel < 0 ) || any( pixel >= int2( RI_ViewportSize ) ) ) continue;   // outside, Load returns 0 = sky
        if ( sceneDepth.Load( int3( pixel, 0 ) ) < clip.z ) return pixel + 0.5f;
    }
    return clip.xy;
}
#endif

//--------------------------------------------------------------------------------------
// Pixel Shader
//--------------------------------------------------------------------------------------
float4 PSMain( VS_OUT Input ) : SV_TARGET
{
#ifdef GD_MSAA
    g_WaterScreenUV = WaterFloorPixel( Input.clip ) / RI_ViewportSize;
#else
    g_WaterScreenUV = Input.clip.xy / RI_ViewportSize;
#endif
    WaterPixel px;
    px.screenUV = g_WaterScreenUV;
    px.texcoord = Input.uv;
    px.surfaceViewZ = Input.vz.x;
    px.surfaceViewDistance = Input.vz.y;
    px.worldPos = Input.wpos;
    px.geometricNormal = Input.wnrm;
    px.oceanNormal = float3( 0.0f, 1.0f, 0.0f );
    px.oceanFoam = 0.0f;
    px.oceanActive = 0.0f;
    px.restXZ = Input.oxz;
    px.light = Input.light;
    px.rippleSlope = WaterRippleSlope( Input.wpos.xz, max( fwidth( Input.wpos.x ), fwidth( Input.wpos.z ) ) );
    float2 oceanFootprint = abs( ddx( Input.oxz ) ) + abs( ddy( Input.oxz ) );
    [branch] if ( IsOcean != 0 && OceanDispIndex != 0xFFFFFFFFu )
    {
        OceanSurfaceSample os = OceanAt( Input.oxz, max( oceanFootprint.x, oceanFootprint.y ) / OceanUnitsPerMetre, WaterShoreField( Input.oxz ) );
        px.oceanNormal = normalize( float3( -os.slope.x, 1.0f, -os.slope.y ) );
        px.oceanFoam = os.foam;
        px.oceanActive = 1.0f;
    }

    WaterFrame fr;
    fr.cameraPos = RI_CameraPosition;
    fr.time = RI_Time;
    fr.viewportSize = RI_ViewportSize;
    fr.cameraBelow = CameraUnderwater != 0 ? 1.0f : 0.0f;
    fr.isOcean = IsOcean != 0 ? 1.0f : 0.0f;
    fr.oceanClimate = OceanClimate;
    fr.oceanTint = OceanTint;
    fr.oceanTintStrength = OceanTintStrength;
    fr.oceanTexture = OceanTexture;
    fr.moonDir = MoonDir;
    fr.moonGlint = MoonGlint;
    fr.moonDisc = MoonDisc;
    fr.skyReflection = SkyReflection;
    fr.shoreFoam = ShoreFoam;
    fr.shoreFieldState = ShoreFieldIndex != 0xFFFFFFFFu ? ShoreFieldState : 0.0f;
    fr.swellHeight = OceanDirection.y;
    fr.swellPhase = OceanDirection.z;

    // Opaque write: the see-through look is composited from the scene copy, exactly like D3D11
    return float4( WaterToLinear( ShadeWater( px, fr ) ), 1.0f );
}

//--------------------------------------------------------------------------------------
// Simulated ocean: the same triangles, tessellated, displaced by the FFT cascades (VSOcean -> HSOcean -> DSOcean)
//--------------------------------------------------------------------------------------
struct TessVertex
{
    float3 pos  : POSITION;
    float3 wnrm : NORMAL;
    float2 uv   : TEXCOORD0;
    float4 col  : TEXCOORD1;
};

TessVertex VSOcean( VS_ENTRY_IN e )
{
    const VS_IN i = FetchWaterVertex( e );
    TessVertex o;
    o.pos = i.pos;
    o.wnrm = DecodeOctNormal( i.nrm );
    float2 ani = i.scroll * RI_TotalTime;
    ani -= floor( ani );
    o.uv = i.uv + ani;
    o.col = i.col;
    return o;
}

struct PatchTess
{
    float edge[3] : SV_TessFactor;
    float inside  : SV_InsideTessFactor;
};

static const float kOceanPixelsPerEdge = 8.0f;

// Edge factor from the edge's length and midpoint distance; symmetric in its endpoints so neighbouring patches agree
float OceanEdgeFactor( float3 a, float3 b )
{
    float dist = length( 0.5f * ( a + b ) - RI_CameraPosition );
    float spacing = max( dist * 0.0014f * kOceanPixelsPerEdge, 60.0f );   // ~ world units covered by kOceanPixelsPerEdge pixels
    return clamp( length( a - b ) / spacing, 1.0f, 64.0f );
}

PatchTess OceanPatchConstants( InputPatch<TessVertex, 3> p )
{
    PatchTess t;
    // All three corners outside one frustum plane (with room for the displacement) -> culled
    float4 c0 = mul( float4( p[0].pos, 1.0f ), ViewProj ), c1 = mul( float4( p[1].pos, 1.0f ), ViewProj ), c2 = mul( float4( p[2].pos, 1.0f ), ViewProj );
    float m = 1.35f;
    bool outside =
        ( c0.x < -c0.w * m && c1.x < -c1.w * m && c2.x < -c2.w * m ) || ( c0.x > c0.w * m && c1.x > c1.w * m && c2.x > c2.w * m ) ||
        ( c0.y < -c0.w * m && c1.y < -c1.w * m && c2.y < -c2.w * m ) || ( c0.y > c0.w * m && c1.y > c1.w * m && c2.y > c2.w * m ) ||
        ( c0.w < 0.0f && c1.w < 0.0f && c2.w < 0.0f );
    float f0 = OceanEdgeFactor( p[1].pos, p[2].pos );   // edge i is opposite corner i
    float f1 = OceanEdgeFactor( p[2].pos, p[0].pos );
    float f2 = OceanEdgeFactor( p[0].pos, p[1].pos );
    t.edge[0] = outside ? 0.0f : f0;
    t.edge[1] = outside ? 0.0f : f1;
    t.edge[2] = outside ? 0.0f : f2;
    t.inside = outside ? 0.0f : max( f0, max( f1, f2 ) );
    return t;
}

[domain( "tri" )]
[partitioning( "fractional_odd" )]
[outputtopology( "triangle_cw" )]
[outputcontrolpoints( 3 )]
[patchconstantfunc( "OceanPatchConstants" )]
TessVertex HSOcean( InputPatch<TessVertex, 3> p, uint id : SV_OutputControlPointID )
{
    return p[id];
}

[domain( "tri" )]
VS_OUT DSOcean( PatchTess t, float3 bary : SV_DomainLocation, const OutputPatch<TessVertex, 3> p )
{
    float3 pos = p[0].pos * bary.x + p[1].pos * bary.y + p[2].pos * bary.z;
    VS_OUT o;
    o.oxz = pos.xz;
    float dist = length( pos - RI_CameraPosition );
    float4 field = WaterShoreField( pos.xz );
    OceanSurfaceSample s = OceanAt( pos.xz, dist * 0.0014f * kOceanPixelsPerEdge / OceanUnitsPerMetre, field );
    pos += s.offset;
    // The coast simulation's swell carries the sea in where the long FFT waves hand over to it
    [branch] if ( ShoreFieldIndex != 0xFFFFFFFFu )
        pos.y += WaterSurfAt( WaterShoreFromField( field ), o.oxz, RI_Time, OceanDirection.z, true, OceanDirection.y ).swellHeight;
    o.clip = mul( float4( pos, 1.0 ), ViewProj );
    o.uv = p[0].uv * bary.x + p[1].uv * bary.y + p[2].uv * bary.z;
    o.light = 1.0f;
    o.wnrm = normalize( p[0].wnrm * bary.x + p[1].wnrm * bary.y + p[2].wnrm * bary.z );
    o.wpos = pos;
    o.vz.x = mul( float4( pos, 1.0 ), RI_View ).z;
    o.vz.y = length( mul( float4( pos, 1.0 ), RI_View ) );
    return o;
}

//--------------------------------------------------------------------------------------
// Tessellated wave water (DX11 Gerstner mode only): the same VSOcean control points, WaterGerstnerOffset per domain point.
// The depth prepass and the colour pass bind the same HS/DS blobs, and the factors depend only on the patch geometry.
//--------------------------------------------------------------------------------------
#define WaterTessMaxFactor OceanParams.w

// Symmetric in its endpoints, so patches sharing the edge agree; an edge between two wave-free vertices stays one segment
float WaterEdgeFactor( float3 a, float4 ca, float3 b, float4 cb )
{
    if ( ca.z <= 0.0f && cb.z <= 0.0f ) return 1.0f;
    return clamp( OceanEdgeFactor( a, b ), 1.0f, WaterTessMaxFactor );
}

PatchTess WaterPatchConstants( InputPatch<TessVertex, 3> p )
{
    PatchTess t;
    // Cull with the full wave amplitude as slack: |offset| <= amplitude, so each clip coordinate moves by at most amplitude * its matrix column length
    const float amp = max( p[0].col.z, max( p[1].col.z, p[2].col.z ) ) * 1275.0f;
    const float3 slack = amp * float3( length( float3( ViewProj[0][0], ViewProj[1][0], ViewProj[2][0] ) ),
                                       length( float3( ViewProj[0][1], ViewProj[1][1], ViewProj[2][1] ) ),
                                       length( float3( ViewProj[0][3], ViewProj[1][3], ViewProj[2][3] ) ) );
    const float4 c0 = mul( float4( p[0].pos, 1.0f ), ViewProj ), c1 = mul( float4( p[1].pos, 1.0f ), ViewProj ), c2 = mul( float4( p[2].pos, 1.0f ), ViewProj );
    const float sx = slack.x + slack.z, sy = slack.y + slack.z;
    const bool outside =
        ( c0.x + c0.w + sx < 0.0f && c1.x + c1.w + sx < 0.0f && c2.x + c2.w + sx < 0.0f ) || ( c0.w - c0.x + sx < 0.0f && c1.w - c1.x + sx < 0.0f && c2.w - c2.x + sx < 0.0f ) ||
        ( c0.y + c0.w + sy < 0.0f && c1.y + c1.w + sy < 0.0f && c2.y + c2.w + sy < 0.0f ) || ( c0.w - c0.y + sy < 0.0f && c1.w - c1.y + sy < 0.0f && c2.w - c2.y + sy < 0.0f ) ||
        ( c0.w + slack.z < 0.0f && c1.w + slack.z < 0.0f && c2.w + slack.z < 0.0f );
    const float f0 = WaterEdgeFactor( p[1].pos, p[1].col, p[2].pos, p[2].col );   // edge i is opposite corner i
    const float f1 = WaterEdgeFactor( p[2].pos, p[2].col, p[0].pos, p[0].col );
    const float f2 = WaterEdgeFactor( p[0].pos, p[0].col, p[1].pos, p[1].col );
    t.edge[0] = outside ? 0.0f : f0;
    t.edge[1] = outside ? 0.0f : f1;
    t.edge[2] = outside ? 0.0f : f2;
    t.inside = outside ? 0.0f : max( f0, max( f1, f2 ) );
    return t;
}

[domain( "tri" )]
[partitioning( "fractional_odd" )]
[outputtopology( "triangle_cw" )]
[outputcontrolpoints( 3 )]
[patchconstantfunc( "WaterPatchConstants" )]
TessVertex HSWater( InputPatch<TessVertex, 3> p, uint id : SV_OutputControlPointID )
{
    return p[id];
}

// Wave amplitude (.z) and speed (.w) are per-material bytes and equal at shared vertices (WorldConverter waveByPos), so they are
// interpolated; the packed grid/wall bits (.xy) only matter in Original mode, which is never tessellated.
[domain( "tri" )]
VS_OUT DSWater( PatchTess t, float3 bary : SV_DomainLocation, const OutputPatch<TessVertex, 3> p )
{
    precise float3 rest = p[0].pos * bary.x + p[1].pos * bary.y + p[2].pos * bary.z;
    const float4 col = p[0].col * bary.x + p[1].col * bary.y + p[2].col * bary.z;
    precise float3 pos = rest;
    [branch] if ( col.z > 0.0f ) pos += WaterGerstnerOffset( rest, col, RI_TotalTime );
    VS_OUT o;
    o.oxz = rest.xz;
    o.clip = mul( float4( pos, 1.0 ), ViewProj );
    o.uv = p[0].uv * bary.x + p[1].uv * bary.y + p[2].uv * bary.z;
    o.light = WaterVertexLight( p[0].col ) * bary.x + WaterVertexLight( p[1].col ) * bary.y + WaterVertexLight( p[2].col ) * bary.z;
    o.wnrm = normalize( p[0].wnrm * bary.x + p[1].wnrm * bary.y + p[2].wnrm * bary.z );
    o.wpos = pos;
    o.vz.x = mul( float4( pos, 1.0 ), RI_View ).z;
    o.vz.y = length( mul( float4( pos, 1.0 ), RI_View ) );
    return o;
}
