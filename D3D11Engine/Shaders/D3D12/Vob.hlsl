// Root constants: include/RootLayout_World.hlsli declares them for the World root signature from these lists (and its
// shared ones). VisResolveVob.hlsl includes this file with GD_PUSH_LAYOUT_OFF (its own root signature).
#ifdef VOB_CMD_STREAM   // min/max height and the material come from the command stream (include/VobCmdStream.hlsl)
#define VOB_WIND_MINMAX_FIELDS( F, S ) F( S, float, _windCbMinHeight ) F( S, float, _windCbMaxHeight )
#else
#define VOB_WIND_MINMAX_FIELDS( F, S ) F( S, float, WindMinHeight ) F( S, float, WindMaxHeight )
#define WORLD_FIELDS_MATERIAL( F, S ) F( S, uint, MatNormalIndex ) F( S, uint, MatOrmIndex ) F( S, uint, MatDiffuseIndex ) F( S, float, MatAlpha ) F( S, uint, MatDrawKey )
#endif
#define WORLD_FIELDS_WIND( F, S ) F( S, float3, WindDir ) F( S, float, WindGlobalTime ) \
    VOB_WIND_MINMAX_FIELDS( F, S ) F( S, float, WindPrevGlobalTime ) F( S, float, _windPad0 ) \
    F( S, float3, WindPlayerPos ) F( S, float, _windPad1 )
#define WORLD_FIELDS_SCENEADD( F, S ) F( S, uint, TransparencyFrameAdd )
#include "include/RootLayout_World.hlsli"
#include "include/VobCmdStream.hlsl"
// The alpha rim (PSAlphaRimBindless) reflects the sky and last frame's screen only: up to 20 rays per pixel are not
// worth a blended edge, and its second draw has the overdraw of all foliage.
#if VOB_ALPHA_RIM
#undef METAL_REFLECT_RT
#define METAL_REFLECT_RT 0
#endif
WORLD_CBUFFER( VIEWPROJ, WorldCB )   // default column-major packing (see world shader)
WORLD_CBUFFER( FOG, FogCB )
// Wind sway for instanced VOBs (flags/foliage). Mirrors D3D11's WindParams cbuffer (VS_ExInstancedObj.hlsl);
// minHeight/maxHeight are the flat (non-WIND_META_SRV) per-visual bounding-box fallback, refreshed per visual
// by DrawVobsInstanced before each visual's draw calls (see WindMinHeight/WindMaxHeight below).
// { float3 WindDir; float WindGlobalTime; float WindMinHeight, WindMaxHeight, WindPrevGlobalTime, _windPad0;
//   float3 WindPlayerPos; float _windPad1; } (WORLD_FIELDS_WIND above)
WORLD_CBUFFER( WIND, WindCB )

#include "include/ForwardPlusTypes.hlsl"
#include "include/LightCB.hlsl"
#include "include/Wind.hlsl"
#include "include/VobWind.hlsl"

// Forward+ tiled point lights (root-descriptor SRVs + per-tile grid)
StructuredBuffer<GPULight>  Lights        : register(t1);
StructuredBuffer<uint>      LightGridBuf  : register(t2);

Texture2D    tx  : register(t0);
GD_MATERIAL_SAMPLER( smp );

// (SHADOWCB_REGISTER defaults to b3, which is what Vob wants.)
#include "include/ShadowCB.hlsl"
Texture2DArray          ShadowMap : register(t4);
SamplerComparisonState  shadowCmp : register(s2);
// MatDiffuseIndex (3rd field) is read by the static-VOB VSs (material waves) and the *Bindless PS variants — the ExecuteIndirect VOB path
// (P2.12) sets the diffuse SRV heap slot as a root constant instead of a per-draw t0 descriptor table, so the
// whole instanced-VOB pass (color/depth/shadow) submits as one ExecuteIndirect. The classic t0-table PS
// (PSMain/PSDepthClip/PSShadowClip, used by node attachments) simply never reads the 3rd field.
// Vob's 4th b6 constant: material color alpha, read only by PSAlphaBlendBindless.
#ifdef MATERIALCB_STATIC   // VisResolveVob.hlsl: per-pixel statics
#define MATERIALCB_EXTRA_FIELDS float MatAlpha; static uint MatDrawKey;   // both static (MaterialCB.hlsl)
#include "include/MaterialCB.hlsl"
#undef MATERIALCB_EXTRA_FIELDS
#elif !defined( VOB_CMD_STREAM )
WORLD_CBUFFER( MATERIAL, MaterialCB )
#endif
#include "include/MaterialFx.hlsl"
Texture2DArray          PointShadowCubes : register(t5);
WORLD_CBUFFER( AO, AOCB )
// PSAlphaBlendBindless only: bits 0-30 = TransparencyFrameData CBV index + 1 (0 = none), bit 31 = ADD.
WORLD_CBUFFER( SCENEADD, TransparencyFrameCB )
#include "include/TransparencyFog.hlsl"
// Point-clamp for the AO mask — see World.hlsl's identical declaration for why Sample (not Load) is required.
SamplerState smpAoClamp : register(s1);
// SampleScreenSpaceAO — see World.hlsl; needs AOCB/smpAoClamp declared above.
#include "include/ScreenSpaceAO.hlsl"

// DelightDiffuse, SamplePointShadow, ComputeSunShadow, the Cook-Torrance PBR helpers, PerturbNormal/
// CotangentFrame, ComputeSunLightingPBR and AccumTiledPointLights are shared with World.hlsl/Skeletal.hlsl.
#include "include/PBRLighting.hlsl"
// PSAlphaBlendBindless' own sun ray: blended surfaces are not in the ray-traced mask
#include "include/RtSunInline.hlsl"
// Wet-ground / scene-wetness (rain) — see World.hlsl.
#include "include/Wetness.hlsl"
#include "include/MaterialFetch.hlsl"   // VIS_MATERIAL_LOOP: the resolves fetch a material's textures in one loop
#include "include/MetalReflection.hlsl"
#include "include/MaterialLayer.hlsl"   // layered materials (Materials\<name>.json): blend layer by mask
#include "include/AlphaRim.hlsl"
#include "include/MsaaCoverage.hlsl"

// Shared by VSMain and VSDepth so the depth prepass writes EXACTLY the bit-for-bit same swayed position as the
// color pass — any divergence here would make the reversed-Z GREATER_EQUAL depth test discard swaying geometry
// the color pass draws in front of where the (unswayed) prepass depth said it should be.
// The instance matrices are row_major float3x4 inputs: element k is row k in both DXIL and SPIR-V (DXC's SPIR-V
// ignores column_major on stage inputs), applied as mul(M, float4(p,1)).
VobWindParams VobWindFromCB()
{
    VobWindParams w;
    w.Dir = WindDir;
    w.PlayerPos = WindPlayerPos;
    w.MinHeight = WindMinHeight;
    w.MaxHeight = WindMaxHeight;
    return w;
}

float3 ApplyVobWindEx( float3 pos, float2 iwind, float3x4 iworld, float time, bool smooth )
{
    return VobWindDisplaceEx( pos, iwind, iworld, time, smooth, VobWindFromCB() );
}

float3 ApplyVobWind( float3 pos, float2 iwind, float3x4 iworld, float time )
{
    return VobWindDisplaceEx( pos, iwind, iworld, time, false, VobWindFromCB() );
}

float3 ApplyVobWindNormal( float3 pos, float3 nrm, float2 iwind, float3x4 iworld, float time )
{
    return VobWindNormal( pos, nrm, iwind, iworld, time, VobWindFromCB() );
}

struct VS_IN
{
    float3   pos      : POSITION;
    float3   nrm      : NORMAL;                  // ExVertexStruct object-space float3 normal (@12)
    float2   uv       : TEXCOORD0;
    // VobInstanceInfo::world (@0) — three rows; the dropped 4th is (0,0,0,1).
    row_major float3x4 iworld : INSTANCE_WORLD_MATRIX;
    float4   icolor   : INSTANCE_COLOR;
    // VobInstanceInfo::{windStrenth, canBeAffectedByPlayer} (@132/@136) — 0 for non-wind-flagged vobs, so the
    // branches below are no-ops for ordinary instances (matches D3D11's per-instance InstanceWind.x/y > 0 gate).
    float2   iwind    : INSTANCE_WINDFLUENCE;
    // VobInstanceInfo::GP_Slot (@140) — bit 31 is the focus-highlight flag, bits 19..27 the engine light (below), 16..18 the item shine.
    uint     igpslot  : INSTANCE_GP_SLOT;
};
// light: the original renderer's ambient level for this vob (EngineLightScale); scales everything but point lights.
struct VS_OUT { MSAA_PRECISE float4 clip : SV_POSITION; float2 uv : TEXCOORD0; float4 col : TEXCOORD1; float fogDist : TEXCOORD2; float3 wpos : TEXCOORD3; float3 wnrm : TEXCOORD4; nointerpolation uint gpSlot : TEXCOORD5; float light : TEXCOORD6; VOB_CMD_LIT_VARYING };

// GP_Slot bits 19..27 (kGpSlotEngineLightFlag in ConstantBufferStructs.h): the ambient of an indoor mover the DX7
// renderer took from its own static-light sample, 0 where no static light reaches it (the Adanos temple trap plates).
float EngineLightScale( uint gpSlot )
{
    return ( gpSlot & ( 1u << 27 ) ) ? ( ( gpSlot >> 19 ) & 0xFFu ) / 255.0 : 1.0;
}

// VERTEX_PULL: the VS entry points take only the vertex/instance ids and read the arena vertex and the instance record
// (include/VobVertexPull.hlsl); the body below each entry is shared with the input-assembler variant.
#ifdef VERTEX_PULL
#include "include/VobVertexPull.hlsl"
struct VS_ENTRY_IN { uint vid : SV_VertexID; uint iid : SV_InstanceID; VOB_CMD_IN };
VS_IN FetchVobVertex( VS_ENTRY_IN e )
{
    VOB_CMD_VS_LOAD( e );
    const FetchedVertex v = LoadFull( VobVb(), VF_EX60, VobVertexIndex( e.vid ) );
    const VobInstance inst = LoadPulledVobInstance( e.iid );
    VS_IN i;
    i.pos = v.pos; i.nrm = v.nrm; i.uv = v.uv;
    i.iworld = inst.world; i.icolor = inst.color; i.iwind = inst.wind; i.igpslot = inst.gpSlot;
    return i;
}
#else
typedef VS_IN VS_ENTRY_IN;
VS_IN FetchVobVertex( VS_ENTRY_IN e ) { return e; }
#endif

VS_OUT VSMain( VS_ENTRY_IN e )
{
    const VS_IN i = FetchVobVertex( e );
    VS_OUT o;
    float3 localPos = ApplyVobWind( i.pos, i.iwind, i.iworld, WindGlobalTime );

    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    worldPos += ObjectWaveOffset( worldPos, MatDiffuseIndex, false );   // same in VSDepth
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv  = i.uv;
    o.col = i.icolor;
    o.wpos = worldPos;
    o.wnrm = mul( (float3x3)i.iworld, ApplyVobWindNormal( i.pos, i.nrm, i.iwind, i.iworld, WindGlobalTime ) );
    o.fogDist = distance(worldPos, CamPosWS);
    o.gpSlot = i.igpslot;
    o.light = EngineLightScale( i.igpslot );
    VOB_CMD_LIT_VS_STORE( o );
    return o;
}

float4 PSMain( VS_OUT i ) : SV_TARGET
{
    const SurfGrad g = SurfGradFromQuad( i.uv, i.wpos );
    float4 t = tx.SampleGrad( smp, i.uv, g.uvDx, g.uvDy );
    clip( t.a - 0.5 );
    float3 N = normalize( i.wnrm );
    float3 geomN = N;
    if ( MatNormalIndex != 0xffffffff )
    {
        Texture2D nrmTex = GD_HEAP( MatNormalIndex );
        N = PerturbNormal( N, g, nrmTex, i.uv, smp );
    }
    N = BendFoliageNormal( N, BacklitClassOf( MatOrmIndex ), tx, smp );
    float3 orm = SampleOrm( MatOrmIndex, i.uv, g );
    float3 albedo = SrgbToLinear( t.rgb );
    if ( !FarFieldIsAllLight() ) albedo = DelightDiffuse( albedo );
    float vertLighting = VobGroundLight( i.col );
    uint2 rtMask = LoadRtShadowMask( i.clip.xy );
    float shadow = ComputeSunShadow( rtMask, i.wpos, geomN, vertLighting );
    // Scene wetness (rain) — see World.hlsl's PSMain for why this runs after the cascade lookup.
    float3 V = normalize( CamPosWS - i.wpos );
    WetSurface wet = ApplySceneWeather( i.wpos, geomN, N, albedo, orm, SNOW_SURFACE_GROUND );
    float ssao = SampleScreenSpaceAO( i.clip.xy );
    float3 rgb = ComputeSunLightingPBR( i.wpos, N, albedo, vertLighting, shadow, orm.g, orm.b, orm.r, ssao, WetBaseSpecularScale( wet ),
                                        BacklitClassOf( MatOrmIndex ) );
    rgb += albedo * ( ( 1.0 - orm.b ) * orm.r * ssao ) * SampleScreenSpaceGI( i.clip.xyz );   // screen-space GI bounce
    rgb *= mad(wet.wetness, 0.8 - 1.0, 1.0);
    rgb = ApplyWetCoat( rgb, wet, i.wpos, shadow, vertLighting, orm.r, ssao );
    rgb *= i.light;   // the original renderer's ambient level (EngineLightScale); point lights below stay per pixel
    rgb += PointLightsOverDark( AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b, wet, rtMask ) );
    // Opaque-surface SSR (temporal, D3D12 only) — see World.hlsl's PSMain for the full explanation. The
    // weight MUST be PBR_FresnelSchlick, not an ad hoc curve (see EvaluateOpaqueSSR's header comment).
    {
        float ssrConfidence;
        float3 ssrColor = EvaluateOpaqueSSR( i.wpos, N, V, orm.g, ssrConfidence );
        float3 ssrF0 = lerp( float3( 0.04, 0.04, 0.04 ), albedo, orm.b );
        float3 ssrFresnel = PBR_FresnelSchlick( saturate( dot( N, V ) ), ssrF0 );
        rgb += ssrColor * ssrConfidence * ssrFresnel * i.light;
    }
    rgb *= ( i.gpSlot >> 31u ) ? 2.0f : 1.0f;   // focus highlight
    float f = saturate( ( i.fogDist - FogNear ) / max( 1.0, FogFar - FogNear ) );
    rgb = lerp( rgb, SrgbToLinear( FogColor ) + FogProbeLight( i.wpos, CamPosWS, f ), f );
    return float4( rgb, GiBounceWeight( rgb, f ) );   // alpha: what SSGI may bounce (no static lights)
}

// Same per-instance wind fields as VS_IN (see ApplyVobWind) — the depth prepass must sway identically to VSMain,
// or the color pass's swayed fragments fail the GREATER_EQUAL depth test against an unswayed prepass depth.
struct VS_DEPTH_IN  { float3 pos : POSITION; float2 uv : TEXCOORD0;
    row_major float3x4 iworld : INSTANCE_WORLD_MATRIX;
    float2 iwind : INSTANCE_WINDFLUENCE; };
struct VS_DEPTH_OUT { MSAA_PRECISE float4 clip : SV_POSITION; float2 uv : TEXCOORD0; VOB_CMD_VARYING };
#ifdef VERTEX_PULL
typedef VS_ENTRY_IN VS_DEPTH_ENTRY_IN;
VS_DEPTH_IN FetchVobDepthVertex( VS_DEPTH_ENTRY_IN e )
{
    VOB_CMD_VS_LOAD( e );
    float3 pos; float2 uv;
    LoadPosUv( VobVb(), VF_EX60, VobVertexIndex( e.vid ), pos, uv );
    const VobInstance inst = LoadPulledVobInstance( e.iid );
    VS_DEPTH_IN i;
    i.pos = pos; i.uv = uv; i.iworld = inst.world; i.iwind = inst.wind;
    return i;
}
#else
typedef VS_DEPTH_IN VS_DEPTH_ENTRY_IN;
VS_DEPTH_IN FetchVobDepthVertex( VS_DEPTH_ENTRY_IN e ) { return e; }
#endif
VS_DEPTH_OUT VSDepth( VS_DEPTH_ENTRY_IN e )
{
    const VS_DEPTH_IN i = FetchVobDepthVertex( e );
    VS_DEPTH_OUT o;
    VOB_CMD_VS_STORE( o );
    float3 localPos = ApplyVobWind( i.pos, i.iwind, i.iworld, WindGlobalTime );
    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    worldPos += ObjectWaveOffset( worldPos, MatDiffuseIndex, false );
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv = i.uv;
    return o;
}
float4 PSDepthClip( VS_DEPTH_OUT i ) : SV_TARGET
{
    float4 t = tx.Sample( smp, i.uv );
    clip( t.a - 0.5 );
    return float4( 0, 0, 0, 1 );
}
void PSShadowClip( VS_DEPTH_OUT i )
{
    clip( tx.Sample( smp, i.uv ).a - 0.5 );
}

// --- Node-attachment variant (weapons/heads/lamps, and morph meshes attached to a bone node) ---
// Node attachments never sway in the wind, so they reuse VS_IN/VS_DEPTH_IN's INSTANCE_WINDFLUENCE slot to instead
// carry {Fatness, Scaling} — mirrors D3D11's VS_ExNode.hlsl (VS_ExConstantBuffer_PerInstanceNode::Fatness/Scaling),
// which every node attachment (not just morph meshes) needs: a NON-morph attachment gets Fatness=0/Scaling=1 (a
// no-op, matching how it renders today), but an MMS morph-mesh attachment (facial morphs, bow/crossbow draw
// meshes) gets a real inflate-along-normal + rescale so it fits the model's Fatness slider the same way D3D11
// does — omitting it left morph attachments mismatched in size against the (Fatness-affected) skeletal body,
// which reads as the attachment poking through / clipping against the head. VSDepthAttach needs the vertex
// NORMAL for the inflate, unlike the plain VOB depth prepass, so it takes the fuller VS_IN (not VS_DEPTH_IN).
float3 ApplyAttachFatness( float3 pos, float3 nrm, float2 fatnessScaling )
{
    return ( pos + fatnessScaling.x * nrm ) * fatnessScaling.y;
}

VS_OUT VSMainAttach( VS_ENTRY_IN e )
{
    const VS_IN i = FetchVobVertex( e );
    VS_OUT o;
    float3 localPos = ApplyAttachFatness( i.pos, i.nrm, i.iwind );

    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv  = i.uv;
    o.col = i.icolor;
    o.wpos = worldPos;
    o.wnrm = mul( (float3x3)i.iworld, i.nrm );
    o.fogDist = distance(worldPos, CamPosWS);
    o.gpSlot = i.igpslot;
    o.light = 1.0;
    VOB_CMD_LIT_VS_STORE( o );
    return o;
}

VS_DEPTH_OUT VSDepthAttach( VS_ENTRY_IN e )
{
    const VS_IN i = FetchVobVertex( e );
    VS_DEPTH_OUT o;
    float3 localPos = ApplyAttachFatness( i.pos, i.nrm, i.iwind );
    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv = i.uv;
    VOB_CMD_VS_STORE( o );
    return o;
}

// --- Bindless-diffuse PS variants (ExecuteIndirect VOB path, P2.12) ---
// Identical to PSMain/PSDepthClip/PSShadowClip except the diffuse texture comes from the SRV heap by index
// (b6 MatDiffuseIndex) instead of the t0 descriptor table — ExecuteIndirect can set root constants but not
// descriptor tables, so the whole instanced-VOB pass (each visual/material/mesh a command) collapses into a
// single indirect submit. Only the instanced-VOB PSOs use these; node-attachment PSOs keep the t0 variants.
// The forward pixel shaders' gradients: of the scrolled uv, as ShadeVob samples it.
SurfGrad VobQuadGrad( VS_OUT i )
{
    return SurfGradFromQuad( i.uv + LoadMaterialFx( MatDiffuseIndex ).Scroll, i.wpos );
}

// The opaque instanced-VOB shading. i.uv comes in before the material scroll; g holds the screen gradients of the
// scrolled uv and of i.wpos. No implicit derivatives in here: the visibility-buffer resolve calls it with analytic ones,
// and defines SHADE_VOB_NO_CLIP: its pixels passed the prepass's alpha test already.
float4 ShadeVob( VS_OUT i, SurfGrad g )
{
    MaterialFxEntry fx = LoadMaterialFx( MatDiffuseIndex );
    float envLight = VobGroundLight( i.col );
    ApplyItemEnv( i.gpSlot, fx, envLight );
    i.uv += fx.Scroll;
#if VIS_MATERIAL_LOOP
    const MaterialTexels mt = FetchMaterialTexels( i.uv, g, true );
    float4 t = mt.diffuse;
#else
    Texture2D difTex = GD_HEAP_MAT( DiffuseSlot( MatDiffuseIndex ) );
    float4 t = difTex.SampleGrad( smp, i.uv, g.uvDx, g.uvDy );
#endif
#ifndef SHADE_VOB_NO_CLIP
    CutoutClip( t.a );
#endif
    float3 N = normalize( i.wnrm );
    float3 geomN = N;
    if ( MatNormalIndex != 0xffffffff )
    {
#if VIS_MATERIAL_LOOP
        N = PerturbNormalTexel( N, g, mt.normal );
#else
        Texture2D nrmTex = GD_HEAP_MAT( MatNormalIndex );
        N = PerturbNormal( N, g, nrmTex, i.uv, smp );
#endif
    }
#if VIS_MATERIAL_LOOP
    N = BendFoliageNormalTexel( N, BacklitClassOf( MatOrmIndex ), mt.diffuseAvg );
    float3 orm = DecodeOrm( MatOrmIndex, mt.orm );
    ApplyMaterialLayer( fx, i.uv, g, geomN, t.rgb, N, orm, false );
    float3 albedo = SrgbToLinear( ApplyDetailTexel( t.rgb, fx, mt.detail ) );
#else
    N = BendFoliageNormal( N, BacklitClassOf( MatOrmIndex ), difTex, smp );
    float3 orm = SampleOrm( MatOrmIndex, i.uv, g );
    ApplyMaterialLayer( fx, i.uv, g, geomN, t.rgb, N, orm, false );
    float3 albedo = SrgbToLinear( ApplyDetailTexture( t.rgb, i.uv, g, fx, smp ) );
#endif
    if ( !FarFieldIsAllLight() ) albedo = DelightDiffuse( albedo );
    float vertLighting = VobGroundLight( i.col );
    uint2 rtMask = LoadRtShadowMask( i.clip.xy );
    float shadow = ComputeSunShadow( rtMask, i.wpos, geomN, vertLighting );
    // Scene wetness (rain) — see World.hlsl's PSMain for why this runs after the cascade lookup.
    float3 V = normalize( CamPosWS - i.wpos );
    WetSurface wet = ApplySceneWeather( i.wpos, geomN, N, albedo, orm, SNOW_SURFACE_GROUND );
    float ssao = SampleScreenSpaceAO( i.clip.xy );
    // Reflection overlay, applied after the lighting: see SurfaceOverlay
    float3 rDx, rDy;
    ReflectGrad( g, i.wpos, CamPosWS, N, rDx, rDy );
    if ( !g_AlphaRim ) MipFeedback( MatDiffuseIndex, g.uvDx, g.uvDy );   // after the last ddx/ddy: DXC warns about derivatives behind wave ops
    MaterialLayerFeedback( fx, g );
#if !METAL_REFLECT_RT
    SurfaceOverlay overlay = SampleObjectOverlay( fx, i.wpos, N, geomN, V, rDx, rDy, albedo, VobGroundLight( i.col ), envLight, orm.r * ssao );
#endif
    float3 rgb = ComputeSunLightingPBR( i.wpos, N, albedo, vertLighting, shadow, orm.g, orm.b, orm.r, ssao, WetBaseSpecularScale( wet ),
                                        BacklitClassOf( MatOrmIndex ) );
    rgb += albedo * ( ( 1.0 - orm.b ) * orm.r * ssao ) * SampleScreenSpaceGI( i.clip.xyz );   // screen-space GI bounce
    rgb *= mad(wet.wetness, 0.8 - 1.0, 1.0);
    rgb = ApplyWetCoat( rgb, wet, i.wpos, shadow, vertLighting, orm.r, ssao );
    // Static VOB instances carry the static-light far field in their color's spare bytes
    float4 farField = DecodeVobFarField( i.col );
    if ( FarFieldIsAllLight() ) farField.rgb *= EngineVobShade( (uint)round( i.col.g * 255.0 ), N );
    const float farFieldWeight = FarFieldWeight( i.wpos, farField.w );
    rgb *= i.light;   // the original renderer's ambient level (EngineLightScale); point lights below stay per pixel
    // The far field is a bake of the static lights. Added first, so only its luminance crosses the light loop
    const float3 farFieldLit = FarFieldDiffuse( albedo, orm.b, farField.rgb ) * farFieldWeight;
    const float farFieldLum = dot( farFieldLit, kGiLuma );
    if ( FarFieldIsAllLight() ) rgb *= 1.0 - farFieldWeight;   // indoor world: the bake is all the static light, darkness included
    rgb += farFieldLit;
    rgb += PointLightsOverDark( AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b, wet, rtMask, farFieldWeight ) );
    g_BakedPointLight += farFieldLum;
    // Opaque-surface SSR (temporal, D3D12 only) — see World.hlsl's PSMain for the full explanation. The
    // weight MUST be PBR_FresnelSchlick, not an ad hoc curve (see EvaluateOpaqueSSR's header comment).
    {
        float ssrConfidence;
        float3 ssrColor = EvaluateOpaqueSSR( i.wpos, N, V, orm.g, ssrConfidence );
        float3 ssrF0 = lerp( float3( 0.04, 0.04, 0.04 ), albedo, orm.b );
        float3 ssrFresnel = PBR_FresnelSchlick( saturate( dot( N, V ) ), ssrF0 );
        rgb += ssrColor * ssrConfidence * ssrFresnel * i.light;
    }
#if METAL_REFLECT_RT   // after the lighting, so little of it is live across the rays
    SurfaceOverlay overlay = SampleObjectOverlay( fx, i.wpos, N, geomN, V, rDx, rDy, albedo, VobGroundLight( i.col ), envLight, orm.r * ssao );
#endif
    rgb = ApplyOverlay( rgb, overlay );
    rgb *= ( i.gpSlot >> 31u ) ? 2.0f : 1.0f;   // focus highlight
    float f = saturate( ( i.fogDist - FogNear ) / max( 1.0, FogFar - FogNear ) );
    rgb = lerp( rgb, SrgbToLinear( FogColor ) + FogProbeLight( i.wpos, CamPosWS, f ), f );
    return float4( rgb, GiBounceWeight( rgb, f ) );   // alpha: what SSGI may bounce (no static lights)
}

// Mip feedback writes a UAV, which would otherwise move the depth test after the shader. The color PSOs that use
// this run after the depth prepass with depth write OFF, so testing early changes nothing but the cost; clip()
// still drops the color.
[earlydepthstencil]
float4 PSMainBindless( VS_OUT i ) : SV_TARGET
{
    VOB_CMD_LIT_PS_LOAD( i );
    return ShadeVob( i, VobQuadGrad( i ) );
}

// The soft rim of the alpha-tested run (include/AlphaRim.hlsl), blended after the fog pass, so it fogs itself.
[earlydepthstencil]
float4 PSAlphaRimBindless( VS_OUT i ) : SV_TARGET
{
    VOB_CMD_LIT_PS_LOAD( i );
    g_AlphaRim = true;
    const float3 rgb = ShadeVob( i, VobQuadGrad( i ) ).rgb;
    const float a = BlendAlphaOverDark( AlphaRimOpacity( g_CutoutAlpha ) );
    float matched;
    const float4 veil = TransparencyVeil( TransparencyFrameAdd - 1u, i.clip.xy, i.clip.z, matched );
    const float3 fogged = TransparencyFogAndLight( TransparencyFrameAdd - 1u, i.clip.xy, i.wpos, rgb, smp );
    return float4( fogged * ( 1.0 - veil.a ) + veil.rgb, a * matched );
}

// --- BLENDED instanced VOBs (cobwebs, hanging cloth, magic sheets) ---
// Port of D3D11's DrawFrameAlphaMeshes. Every VOB material whose alpha func is a real blend mode (BLEND/ADD)
// is peeled out of the opaque ExecuteIndirect set by BuildVobDrawCommands and drawn here instead, blended and
// WITHOUT writing depth. It cannot go through PSMainBindless: that one clip()s at a - 0.5 and returns alpha 1,
// which is exactly what makes a spider web read as a solid slab.
//
// LIT, unlike D3D11's PS_Simple for this pass. D3D11 can leave these unlit because of how its transparency
// pass is exposed; on this backend the scene target holds linear radiance that is auto-exposed and tonemapped
// later, so an unlit surface at full albedo blows out against the dimly-lit room around it (the same defect
// the decal pass had). Modulating by the raw per-instance ground colour instead is no fix either — indoor
// vobs carry a flat 0.05 grey there (DEFAULT_LIGHTMAP_POLY_COLOR) because indoor light comes entirely from the
// point lights, so that would render cobwebs nearly black. So: the full Forward+ evaluation, identical to
// PSMainBindless apart from the alpha handling, which keeps a peeled material shading exactly as it did while
// it was still in the opaque set.
//
// Self-fogs by its own position (drawn after the fog pass): BLEND fades to the fog colour, ADD toward black.
[earlydepthstencil]   // the mip feedback writes a buffer, which would shade hidden pixels too
float4 PSAlphaBlendBindless( VS_OUT i ) : SV_TARGET
{
    MaterialFxEntry fx = LoadMaterialFx( MatDiffuseIndex );
    float envLight = VobGroundLight( i.col );
    ApplyItemEnv( i.gpSlot, fx, envLight );
    i.uv += fx.Scroll;
    const SurfGrad g = SurfGradFromQuad( i.uv, i.wpos );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    float4 t = difTex.SampleGrad( smp, i.uv, g.uvDx, g.uvDy );
    float3 N = normalize( i.wnrm );
    float3 geomN = N;
    if ( MatNormalIndex != 0xffffffff )
    {
        Texture2D nrmTex = GD_HEAP( MatNormalIndex );
        N = PerturbNormal( N, g, nrmTex, i.uv, smp );
    }
    float3 orm = SampleOrm( MatOrmIndex, i.uv, g );
    ApplyMaterialLayer( fx, i.uv, g, geomN, t.rgb, N, orm, false );
    float3 rDx, rDy;
    ReflectGrad( g, i.wpos, CamPosWS, N, rDx, rDy );
    // ZenGin blend alpha = material color alpha x texture alpha; i.col is ground light, not an alpha.
    float a = t.a * MatAlpha;
    // Both blend modes scale by the alpha, so an empty texel adds nothing: skip its lighting (after the last ddx/ddy).
    [branch] if ( a <= 0.0 ) return 0.0;
    float3 albedo = SrgbToLinear( ApplyDetailTexture( t.rgb, i.uv, g, fx, smp ) );
    if ( !FarFieldIsAllLight() ) albedo = DelightDiffuse( albedo );
    float shadow = ComputeSunShadowTraced( i.wpos, geomN, VobGroundLight( i.col ) );
    float ssao = SampleScreenSpaceAO( i.clip.xy );
    MaterialLayerFeedback( fx, g );
    const SurfaceOverlay overlay = SampleEnvMap( N, geomN, normalize( CamPosWS - i.wpos ), rDx, rDy, ViewAxisX.xyz, ViewAxisY.xyz, fx, envLight, smp );
    float3 rgb = ComputeSunLightingPBR( i.wpos, N, albedo, VobGroundLight( i.col ), shadow, orm.g, orm.b, orm.r, ssao );
    rgb *= i.light;   // the original renderer's ambient level (EngineLightScale); point lights below stay per pixel
    if ( FarFieldIsAllLight() ) rgb = FarFieldDiffuse( albedo, 0.0, DecodeVobFarField( i.col ).rgb * EngineVobShade( (uint)round( i.col.g * 255.0 ), N ) );
    rgb += PointLightsOverDark( AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b ) );
    rgb = ApplyOverlay( rgb, overlay );
    const uint frameIndex = ( TransparencyFrameAdd & 0x7FFFFFFFu ) - 1u;   // 0 wraps to 0xFFFFFFFF = none
    const uint mode = ( TransparencyFrameAdd >> 31 ) ? TF_MODE_ADD : TF_MODE_BLEND;
    if ( mode == TF_MODE_BLEND ) a = BlendAlphaOverDark( a );
    return float4( FinishTransparentColor( frameIndex, mode, i.clip.xy, i.wpos,
        GSA_ToSrgb( max( rgb, 0.0 ) ), rgb, a ), a );
}

float4 PSDepthClipBindless( VS_DEPTH_OUT i MSAA_COVERAGE_OUT ) : SV_TARGET
{
    VOB_CMD_PS_LOAD( i );
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    ALPHA_TEST( difTex.Sample( smp, i.uv ).a - 0.5 );
    return float4( 0, 0, 0, 1 );
}

#if !RT_SUN_INLINE   // else RtSunInline.hlsl declares it
SamplerState smpRtWrap : register( s3 );
#endif
// Trilinear like the world casters (DepthPrepass.hlsl PSShadowClip)
void PSShadowClipBindless( VS_DEPTH_OUT i )
{
    VOB_CMD_PS_LOAD( i );
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    clip( difTex.Sample( smpRtWrap, i.uv ).a - 0.5 );
}

// --- G-buffer prepass variants: depth + motion vectors + normals (see include/MotionVectors.hlsl) ---
// New entry points rather than an extension of VSDepth/VSDepthAttach, because those blobs also build the CSM
// cascade caster PSOs, which bind no render targets and never bind b5.
//
// Both take the FULLER VS_IN (VSDepth's own VS_DEPTH_IN has no NORMAL) plus the previous-frame instance matrix.
// That matrix costs nothing to fetch: VobInstanceInfo::prevWorld has been sitting at offset 64 of the instance
// stream all along — D3D12RenderQueue::PushStaticVob fills it — it simply was never declared in an input layout.
#include "include/MotionVectors.hlsl"

struct VS_GBUF_IN
{
    float3   pos       : POSITION;
    float3   nrm       : NORMAL;
    float2   uv        : TEXCOORD0;
    row_major float3x4 iworld : INSTANCE_WORLD_MATRIX;
    row_major float3x4 iprev  : INSTANCE_PREV_WORLD_MATRIX;   // VobInstanceInfo::prevWorld (@64)
    float2   iwind     : INSTANCE_WINDFLUENCE;
    uint     iid       : SV_InstanceID;
};
struct VS_GBUF_OUT
{
    MSAA_PRECISE float4 clip : SV_POSITION;
    float2 uv       : TEXCOORD0;
    float3 wnrm     : TEXCOORD1;
    float4 currClip : TEXCOORD2;
    float4 prevClip : TEXCOORD3;
    nointerpolation uint inst : TEXCOORD4;   // instance within the draw, for the visibility buffer
    VOB_CMD_VARYING
};

#ifdef VERTEX_PULL
typedef VS_ENTRY_IN VS_GBUF_ENTRY_IN;
VS_GBUF_IN FetchVobGBufVertex( VS_GBUF_ENTRY_IN e )
{
    VOB_CMD_VS_LOAD( e );
    const FetchedVertex v = LoadFull( VobVb(), VF_EX60, VobVertexIndex( e.vid ) );
    const VobInstance inst = LoadPulledVobInstance( e.iid );
    VS_GBUF_IN i;
    i.pos = v.pos; i.nrm = v.nrm; i.uv = v.uv;
    i.iworld = inst.world; i.iprev = inst.prevWorld; i.iwind = inst.wind;
    i.iid = e.iid;
    return i;
}
#else
typedef VS_GBUF_IN VS_GBUF_ENTRY_IN;
VS_GBUF_IN FetchVobGBufVertex( VS_GBUF_ENTRY_IN e ) { return e; }
#endif

VS_GBUF_OUT VSDepthGBuf( VS_GBUF_ENTRY_IN e )
{
    const VS_GBUF_IN i = FetchVobGBufVertex( e );
    VS_GBUF_OUT o;
    VOB_CMD_VS_STORE( o );
    float3 localPos = ApplyVobWind( i.pos, i.iwind, i.iworld, WindGlobalTime );
    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    worldPos += ObjectWaveOffset( worldPos, MatDiffuseIndex, false );
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv   = i.uv;
    o.wnrm = mul( (float3x3)i.iworld, ApplyVobWindNormal( i.pos, i.nrm, i.iwind, i.iworld, WindGlobalTime ) );
#ifdef GBUF_NO_VELOCITY
    o.currClip = 0.0; o.prevClip = 0.0;
#else
    o.currClip = mul( float4( worldPos, 1.0 ), UnjitteredViewProj );
    // Re-evaluate the sway at last frame's wind phase (WindPrevGlobalTime) rather than reusing this frame's
    // swayed `localPos` — for a static instance (iprevworld == iworld) that reuse made the entire sway term
    // cancel out of the velocity (both clip positions carried the identical current-frame displacement), so a
    // swaying tree/bush reported only its rigid (usually zero) motion and TAA/FSR resolved the sway as smeared
    // foliage. The hero-push term still uses the CURRENT WindPlayerPos for both evaluations (no previous-frame
    // player position is tracked), which under-reports motion only very close to the player.
    float3 prevLocalPos = ApplyVobWind( i.pos, i.iwind, i.iworld, WindPrevGlobalTime );
    float3 prevWorldPos = mul( i.iprev, float4( prevLocalPos, 1.0 ) );
    prevWorldPos += ObjectWaveOffset( prevWorldPos, MatDiffuseIndex, true );
    o.prevClip = mul( float4( prevWorldPos, 1.0 ), PrevViewProj );
#endif
    o.inst = i.iid;
    return o;
}

VS_GBUF_OUT VSDepthAttachGBuf( VS_GBUF_ENTRY_IN e )
{
    const VS_GBUF_IN i = FetchVobGBufVertex( e );
    VS_GBUF_OUT o;
    float3 localPos = ApplyAttachFatness( i.pos, i.nrm, i.iwind );
    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv   = i.uv;
    o.wnrm = mul( (float3x3)i.iworld, i.nrm );
#ifdef GBUF_NO_VELOCITY
    o.currClip = 0.0; o.prevClip = 0.0;
#else
    o.currClip = mul( float4( worldPos, 1.0 ), UnjitteredViewProj );
    // Attachments (weapons/heads/held items) ride the bone they hang off, so their prevWorld is a genuinely
    // different matrix each frame — this is what gives a swung sword real motion vectors.
    o.prevClip = mul( float4( mul( i.iprev, float4( localPos, 1.0 ) ), 1.0 ), PrevViewProj );
#endif
    o.inst = i.iid;
    VOB_CMD_VS_STORE( o );
    return o;
}

GBUF_OUT PSDepthClipBindlessGBuf( VS_GBUF_OUT i, uint prim : SV_PrimitiveID MSAA_COVERAGE_OUT )
{
    VOB_CMD_PS_LOAD( i );
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    ALPHA_TEST( difTex.Sample( smp, i.uv ).a - 0.5 );
    return MakeGBufOut( i.currClip, i.prevClip, i.wnrm, VisPackInstanced( MatDrawKey, prim, i.inst ) );
}

// Opaque-prefix twin of PSDepthClipBindlessGBuf: no diffuse fetch or clip, so depth stays early (see DepthPrepass.hlsl PSOpaqueGBuf).
[earlydepthstencil]
GBUF_OUT PSDepthOpaqueBindlessGBuf( VS_GBUF_OUT i, uint prim : SV_PrimitiveID )
{
    VOB_CMD_PS_LOAD( i );
    return MakeGBufOut( i.currClip, i.prevClip, i.wnrm, VisPackInstanced( MatDrawKey, prim, i.inst ) );
}
