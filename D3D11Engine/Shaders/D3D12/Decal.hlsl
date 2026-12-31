// Decals (blood splatter, arrows stuck in walls, cobwebs, hanging cloth, spell marks). Gothic models a lot of
// these as camera-aligned or wall-mounted zCDecal quads; DrawDecalList (D3D12Scene.cpp) draws them in two
// passes — alpha-tested/opaque with the lit scene (PSMainLit), then blended over it (PSMainBlend).
//
// The opaque pass is LIT, and so is the alpha-BLENDED half of the transparent pass (ADD/MUL/MUL2 stay unlit —
// see PSMainBlend). They used to emit the raw (linearized) texel with no lighting at all, which is what
// made every cobweb in a torch-lit cellar read as a blazing white slab: the D3D12 scene target holds LINEAR
// radiance that is auto-exposed and tonemapped later, so a wall lit by one distant torch lands far below 1.0
// while an unlit decal sat at its full ~0.9 albedo — and the eye adaptation, seeing a dark room, then scaled
// that difference up rather than down. D3D11 gets away with an unlit PS_Transparency here because its
// transparency pass writes into a differently-exposed buffer; on this backend anything that is not emissive
// (particles/FX are, decals are not) has to go through the same Forward+ evaluation as the world and the VOBs.
//
// The lighting is the World/Vob one minus the per-material maps a decal doesn't have: no normal map, no ORM
// (fully rough dielectric), no vertex lighting (vertLighting = 1, the neutral value for the *AO* terms it
// feeds). The quad's own plane normal carries the shading, flipped toward the viewer because decals render
// with CULL_NONE.
cbuffer FrameCB : register(b0) { float4x4 ViewProj; };   // default column-major packing (see world shader)
#include "include/FogCB.hlsl"
#include "include/ForwardPlusTypes.hlsl"
#include "include/LightCB.hlsl"

// Forward+ tiled point lights (root-descriptor SRVs + per-cluster mask) — same t1/t2 the world pass binds.
StructuredBuffer<GPULight>  Lights        : register(t1);
StructuredBuffer<uint>      LightGridBuf  : register(t2);

Texture2D    tx  : register(t0);
SamplerState smp : register(s0);   // linear CLAMP: a decal is a single [0,1] sprite; wrap would bleed the edge

// Single source of truth for this layout: include/ShadowCB.hlsl (also bound by World/Vob/Skeletal/
// Vegetation.hlsl at their own registers — see that file for the byte-offset notes).
#include "include/ShadowCB.hlsl"
Texture2DArray          ShadowMap : register(t4);
SamplerComparisonState  shadowCmp : register(s2);
Texture2DArray          PointShadowCubes : register(t5);
#include "include/AOCB.hlsl"
SamplerState smpAoClamp : register(s1);
#include "include/ScreenSpaceAO.hlsl"
// SrgbToLinear, ComputeSunShadow, ComputeSunLightingPBR and AccumTiledPointLights live here — the same
// implementations World.hlsl/Vob.hlsl shade with, so a decal cannot drift away from the surface it sits on.
#include "include/PBRLighting.hlsl"
// PSMainBlend's own sun ray: a blended decal can hang off the surface the mask was traced for
#include "include/RtSunInline.hlsl"
#include "include/TransparencyFog.hlsl"

// A decal has no material maps: fully rough, non-metallic, unoccluded. Named constants so the two entry
// points can't drift apart — the blended pass must shade identically to the opaque one, or the same cobweb
// would change brightness with nothing but its alpha func.
static const float kDecalRoughness = 1.0;
static const float kDecalMetallic  = 0.0;
static const float kDecalAO        = 1.0;

struct VS_IN
{
    float3   pos    : POSITION;
    float2   uv     : TEXCOORD0;
    // Per-instance model matrix (world*offset*scale), applied as mul(M, v). row_major so element k is row k in
    // both DXIL and SPIR-V: DXC's SPIR-V ignores column_major on stage inputs.
    row_major float4x4 iworld : INSTANCE_WORLD_MATRIX;
    float4   icolor : INSTANCE_COLOR;          // .a = ghost alpha, .r = shade mode (0 unlit, 1 lit, 2 unlit indoors), .g = asuint SRV heap slot of the texture, .b = asuint fogBits
};
// Vertex pulling: the shared 20 B quad ({pos, uv}, 6 verts) and the frame's 80 B DecalInstanceInfo ring ({row_major world, color}) are root
// SRVs bound at offset 0; b8 = the draw's instance element (SV_InstanceID excludes StartInstanceLocation).
#include "include/VertexFetch.hlsl"
ByteAddressBuffer DecalQuadVb    : register(t6);
ByteAddressBuffer DecalInstances : register(t7);
#define DECAL_FIELDS_PULL( F, S ) F( S, uint, DecalInstanceBase )   // pushed per draw (include/RootLayout_Passes.hlsli)
#include "include/RootLayout_Passes.hlsli"
GD_SLOT_CBUFFER( DECAL, PULL, DecalPullCB )
struct VS_ENTRY_IN { uint vid : SV_VertexID; uint iid : SV_InstanceID; };
VS_IN FetchDecal( VS_ENTRY_IN e )
{
    const uint a = ( DecalInstanceBase + e.iid ) * 80;
    VS_IN i;
    LoadPosUv( DecalQuadVb, VF_POSED, e.vid, i.pos, i.uv );
    i.iworld = LoadFloat4x4Rows( DecalInstances, a );
    i.icolor = asfloat( DecalInstances.Load4( a + 64 ) );
    return i;
}

struct VS_OUT
{
    float4 clip    : SV_POSITION;
    float2 uv      : TEXCOORD0;
    float  alpha   : TEXCOORD1;
    float3 wpos    : TEXCOORD2;
    float3 wnrm    : TEXCOORD3;
    float  fogDist : TEXCOORD4;
    float  lit     : TEXCOORD5;
    nointerpolation uint texSlot : TEXCOORD6;   // bindless: consecutive decals with different textures share one draw
    nointerpolation uint fogBits : TEXCOORD7;   // PSMainBlend: TransparencyFrameData CBV + 1 (0 = none) | TF_MODE_* << 28
};
// The VS writes texSlot and the pixel shaders read the texture from the heap through it.
// Non-uniform: one draw spans decals with different textures, and a wave can hold pixels of several.
#define DECAL_TEXTURE_DECL( name, i ) Texture2D name = GD_HEAP_NONUNIFORM( i.texSlot )

VS_OUT VSMain( VS_ENTRY_IN e )
{
    const VS_IN i = FetchDecal( e );
    VS_OUT o;
    float3 worldPos = mul( i.iworld, float4( i.pos, 1.0 ) ).xyz;
    o.clip  = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv    = i.uv;
    o.alpha = i.icolor.a;
    o.lit   = i.icolor.r;
    o.texSlot = asuint( i.icolor.g );
    o.fogBits = asuint( i.icolor.b );
    o.wpos  = worldPos;
    // The quad lies in its local XY plane, so +Z is its face normal. The instance matrix's non-uniform XY
    // scale (DecalSize * 2, y negated) doesn't rotate that axis, so transforming it by the 3x3 is exact up to
    // sign — and the sign is resolved per pixel below, since decals draw with CULL_NONE.
    o.wnrm  = mul( (float3x3)i.iworld, float3( 0.0, 0.0, 1.0 ) );
    o.fogDist = distance(worldPos, CamPosWS);
    return o;
}

// Shared by both entry points: the Forward+ evaluation at the decal's surface. `svpos` is SV_Position.xyz,
// which AccumTiledPointLights needs to find the light cluster (xy = screen tile, z = hardware depth -> Z slice).
float3 ShadeDecal( float3 albedo, float3 wpos, float3 nrm, float3 svpos, uint2 rtMask )
{
    float3 N = normalize( nrm );
    // Double-sided: shade the face actually turned toward the camera, else a wall decal seen from its "back"
    // side (or any camera-aligned quad whose +Z ended up pointing away) shades as if it faced into the wall.
    if ( dot( N, normalize( CamPosWS - wpos ) ) < 0.0 ) N = -N;

    float shadow = ( rtMask.x & kRtMaskTraced ) != 0u ? ComputeSunShadow( rtMask, wpos, N, 1.0 )
                                                      : ComputeSunShadowTraced( wpos, N, 1.0 );
    float ssao   = SampleScreenSpaceAO( svpos.xy );
    // vertLighting = 1: decals carry no Gothic vertex/ground light, and 1.0 is the neutral value for the two
    // AO terms it feeds inside ComputeSunLightingPBR (lerp(1, vertLighting, strength) == 1).
    float3 rgb = ComputeSunLightingPBR( wpos, N, albedo, 1.0, shadow,
                                        kDecalRoughness, kDecalMetallic, kDecalAO, ssao );
    rgb += albedo * ( ( 1.0 - kDecalMetallic ) * kDecalAO * ssao ) * SampleScreenSpaceGI( svpos );   // screen-space GI bounce
    rgb += AccumTiledPointLights( svpos, wpos, N, albedo, kDecalRoughness, kDecalMetallic, rtMask );
    return rgb;
}

float4 PSMainLit( VS_OUT i ) : SV_TARGET   // opaque / alpha-test cutout, fully opaque output
{
    DECAL_TEXTURE_DECL( decalTex, i );
    float4 t = decalTex.Sample( smp, i.uv );
    clip( t.a - 0.5 );
    // Opaque decals lie on the prepass surface, so its ray-traced mask applies
    float3 rgb = ShadeDecal( SrgbToLinear( t.rgb ), i.wpos, i.wnrm, i.clip.xyz, LoadRtShadowMask( i.clip.xy ) );
    // Distance fog, like every other opaque surface (D3D11 draws this pass with PS_World_NoMV, which fogs).
    float f = saturate( ( i.fogDist - FogNear ) / max( 1.0, FogFar - FogNear ) );
    rgb = lerp( rgb, SrgbToLinear( FogColor ) + FogProbeLight( i.wpos, CamPosWS, f ), f );
    return float4( rgb, GiBounceWeight( rgb, f ) );   // alpha: what SSGI may bounce (no static lights)
}

float4 PSMainBlend( VS_OUT i ) : SV_TARGET // transparent — the PSO blend state picks add/alpha/modulate
{
    DECAL_TEXTURE_DECL( decalTex, i );
    float4 t = decalTex.Sample( smp, i.uv );
    float3 albedo = SrgbToLinear( t.rgb );
    // Only the true alpha-blend modes (BLEND / BLEND_TEST) are shaded. That is the case the "blazing white
    // cobweb" fix above was actually about; ADD and MUL/MUL2 must stay unlit, exactly like D3D11 draws all of
    // them with the unlit PS_Transparency:
    //   * ADD is emissive by construction (candle flames, spell glows). Shading it turns the flame in a dark
    //     cellar into a near-black quad added onto the scene, i.e. it disappears.
    //   * MUL/MUL2 multiply against the ALREADY LIT scene colour, so shading the source applies the lighting a
    //     second time and a floor stain reads as a black blob.
    // Same split Fx.hlsl makes for the quad marks, which carry the identical blend modes.
    float3 rgb = albedo;
    if ( i.lit > 1.5 ) return float4( albedo, pow( t.a * i.alpha, 2.2 ) );   // dark indoor world (no fog), see BlendAlphaOverDark
    [branch] if ( i.lit != 0.0 && t.a * i.alpha <= 0.0 ) return 0.0;   // blends to nothing: skip light and fog
    [branch] if ( i.lit != 0.0 ) rgb = ShadeDecal( albedo, i.wpos, i.wnrm, i.clip.xyz, uint2( 0, 0 ) );
    // Drawn after the fullscreen fog, so it fogs itself, toward what its blend mode fades out to
    const uint fogFrame = i.fogBits & 0x0FFFFFFFu;
    const uint fogMode = i.fogBits >> 28;
    if ( fogMode == TF_MODE_MODULATE2 ) rgb = Modulate2Source( t.rgb );
    [branch] if ( fogFrame != 0u )
        rgb = ApplyTransparencyFog( LoadTransparencyFrame( fogFrame - 1u ), fogMode, rgb, i.wpos );
    return float4( rgb, t.a * i.alpha );
}
