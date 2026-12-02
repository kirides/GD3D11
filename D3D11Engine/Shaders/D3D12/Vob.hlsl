cbuffer WorldCB : register(b0) { float4x4 ViewProj; };   // default column-major packing (see world shader)
#include "include/FogCB.hlsl"
// Wind sway for instanced VOBs (flags/foliage). Mirrors D3D11's WindParams cbuffer (VS_ExInstancedObj.hlsl);
// minHeight/maxHeight are the flat (non-WIND_META_SRV) per-visual bounding-box fallback, refreshed per visual
// by DrawVobsInstanced before each visual's draw calls (see WindMinHeight/WindMaxHeight below).
cbuffer WindCB : register(b4)
{
    float3 WindDir;        float WindGlobalTime;
    float  WindMinHeight;  float WindMaxHeight;   float WindPrevGlobalTime; float _windPad0;
    float3 WindPlayerPos;  float _windPad1;
};

#include "include/ForwardPlusTypes.hlsl"
#include "include/LightCB.hlsl"
#include "include/Wind.hlsl"

// Forward+ tiled point lights (root-descriptor SRVs + per-tile grid)
StructuredBuffer<GPULight>  Lights        : register(t1);
StructuredBuffer<LightGrid> LightGridBuf  : register(t2);

Texture2D    tx  : register(t0);
SamplerState smp : register(s0);

// (SHADOWCB_REGISTER defaults to b3, which is what Vob wants.)
#include "include/ShadowCB.hlsl"
Texture2DArray          ShadowMap : register(t4);
SamplerComparisonState  shadowCmp : register(s2);
// MatDiffuseIndex (3rd field) is read by the static-VOB VSs (material waves) and the *Bindless PS variants — the ExecuteIndirect VOB path
// (P2.12) sets the diffuse SRV heap slot as a root constant instead of a per-draw t0 descriptor table, so the
// whole instanced-VOB pass (color/depth/shadow) submits as one ExecuteIndirect. The classic t0-table PS
// (PSMain/PSDepthClip/PSShadowClip, used by node attachments) simply never reads the 3rd field.
// Vob's 4th b6 constant: material color alpha, read only by PSAlphaBlendBindless.
#define MATERIALCB_EXTRA_FIELDS float MatAlpha; uint MatDrawKey;
#include "include/MaterialCB.hlsl"
#include "include/MaterialFx.hlsl"
#undef MATERIALCB_EXTRA_FIELDS
TextureCubeArray        PointShadowCubes : register(t5);
#include "include/AOCB.hlsl"
// PSAlphaBlendBindless only: bits 0-30 = TransparencyFrameData CBV index + 1 (0 = none), bit 31 = ADD.
cbuffer TransparencyFrameCB : register(b8) { uint TransparencyFrameAdd; };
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

// Shared by VSMain and VSDepth so the depth prepass writes EXACTLY the bit-for-bit same swayed position as the
// color pass — any divergence here would make the reversed-Z GREATER_EQUAL depth test discard swaying geometry
// the color pass draws in front of where the (unswayed) prepass depth said it should be.
// The instance matrices are row_major float3x4 inputs: element k is row k in both DXIL and SPIR-V (DXC's SPIR-V
// ignores column_major on stage inputs), applied as mul(M, float4(p,1)).
float3 ApplyVobWindEx( float3 pos, float2 iwind, float3x4 iworld, float time, bool smooth )
{
    float3 localPos = pos;

    // "Hero moves the bushes": push away from the player, height-masked + distance-falloff. Always evaluated at
    // the CURRENT player position even when `time` is WindPrevGlobalTime (no previous-frame player position is
    // tracked) — see VSDepthGBuf for why that's an acceptable, much smaller error than dropping tree sway motion.
    if ( iwind.y > 0 )
        localPos += ApplyHeroInfluenceEx( WindPlayerPos, localPos, WindMinHeight, WindMaxHeight, iworld, smooth );

    // Tree/flag/leaf sway.
    if ( iwind.x > 0 )
    {
        float heightRange = max( WindMaxHeight - WindMinHeight, 0.001 );
        float heightNorm  = saturate( ( pos.y - WindMinHeight ) / heightRange );
        localPos += ApplyTreeWindEx( pos, normalize( WindDir ), heightNorm, time, iworld, WindMaxHeight, iwind.x, smooth );
    }

    return localPos;
}

float3 ApplyVobWind( float3 pos, float2 iwind, float3x4 iworld, float time )
{
    return ApplyVobWindEx( pos, iwind, iworld, time, false );
}

// Object-space normal of the swayed surface: finite differences of the displacement field along an orthonormal
// tangent pair (no neighbour vertices needed). Probes use the smooth field (no per-vertex noise terms), eps in
// object units (~cm): <= 1/4 of the narrowest smooth feature (hero mask, 0.02 * bbox height) yet far above fp32 noise.
static const float kWindNormalEps = 0.25f;
float3 ApplyVobWindNormal( float3 pos, float3 nrm, float2 iwind, float3x4 iworld, float time )
{
    if ( iwind.x <= 0 && iwind.y <= 0 )
        return nrm;
    if ( dot( nrm, nrm ) < 1e-8 )
        return nrm;
    // Duff et al. branchless orthonormal basis
    const float sgn = nrm.z >= 0 ? 1.0 : -1.0;
    const float a = -1.0 / ( sgn + nrm.z );
    const float b = nrm.x * nrm.y * a;
    const float3 T = float3( 1.0 + sgn * nrm.x * nrm.x * a, sgn * b, -sgn * nrm.x );
    const float3 B = float3( b, sgn + nrm.y * nrm.y * a, -nrm.y );
    const float3 d0 = ApplyVobWindEx( pos, iwind, iworld, time, true );
    const float3 dT = ApplyVobWindEx( pos + kWindNormalEps * T, iwind, iworld, time, true ) - ( pos + kWindNormalEps * T ) - ( d0 - pos );
    const float3 dB = ApplyVobWindEx( pos + kWindNormalEps * B, iwind, iworld, time, true ) - ( pos + kWindNormalEps * B ) - ( d0 - pos );
    float3 n = cross( T + dT * ( 1.0 / kWindNormalEps ), B + dB * ( 1.0 / kWindNormalEps ) );
    const float l2 = dot( n, n );
    if ( l2 < 1e-12 )
        return nrm;
    n *= rsqrt( l2 );
    return dot( n, nrm ) < 0 ? -n : n;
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
    // VobInstanceInfo::GP_Slot (@140) — bit 31 is the focus-highlight flag.
    uint     igpslot  : INSTANCE_GP_SLOT;
};
struct VS_OUT { float4 clip : SV_POSITION; float2 uv : TEXCOORD0; float4 col : TEXCOORD1; float fogDist : TEXCOORD2; float3 wpos : TEXCOORD3; float3 wnrm : TEXCOORD4; float focus : TEXCOORD5; };

// VERTEX_PULL: the VS entry points take only the vertex/instance ids and read the arena vertex and the instance record
// (include/VobVertexPull.hlsl); the body below each entry is shared with the input-assembler variant.
#ifdef VERTEX_PULL
#include "include/VobVertexPull.hlsl"
struct VS_ENTRY_IN { uint vid : SV_VertexID; uint iid : SV_InstanceID; };
VS_IN FetchVobVertex( VS_ENTRY_IN e )
{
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
    worldPos += MaterialWaveOffset( worldPos, MatDiffuseIndex, false );   // same in VSDepth
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv  = i.uv;
    o.col = i.icolor;
    o.wpos = worldPos;
    o.wnrm = mul( (float3x3)i.iworld, ApplyVobWindNormal( i.pos, i.nrm, i.iwind, i.iworld, WindGlobalTime ) );
    o.fogDist = distance(worldPos, CamPosWS);
    o.focus = ( i.igpslot >> 31u ) ? 2.0f : 0.0f;
    return o;
}

float4 PSMain( VS_OUT i ) : SV_TARGET
{
    float4 t = tx.Sample( smp, i.uv );
    clip( t.a - 0.5 );
    float3 N = normalize( i.wnrm );
    float3 geomN = N;
    if ( MatNormalIndex != 0xffffffff )
    {
        Texture2D nrmTex = GD_HEAP( MatNormalIndex );
        N = PerturbNormal( N, i.wpos, nrmTex, i.uv, smp );
    }
    N = BendFoliageNormal( N, BacklitClassOf( MatOrmIndex ), tx, smp );
    float3 orm = SampleOrm( MatOrmIndex, i.uv );
    float3 albedo = SrgbToLinear( t.rgb );
    albedo = DelightDiffuse( albedo );
    float vertLighting = i.col.g;
    uint2 rtMask = LoadRtShadowMask( i.clip.xy );
    float shadow = ComputeSunShadow( rtMask, i.wpos, geomN, vertLighting );
    // Scene wetness (rain) — see World.hlsl's PSMain for why this runs after the cascade lookup.
    float3 V = normalize( CamPosWS - i.wpos );
    WetSurface wet = ApplySceneWetness( i.wpos, geomN, N, albedo, orm.g );
    float ssao = SampleScreenSpaceAO( i.clip.xy );
    float3 rgb = ComputeSunLightingPBR( i.wpos, N, albedo, vertLighting, shadow, orm.g, orm.b, orm.r, ssao, WetBaseSpecularScale( wet ),
                                        BacklitClassOf( MatOrmIndex ) );
    rgb += albedo * ( ( 1.0 - orm.b ) * orm.r * ssao ) * SampleScreenSpaceGI( i.clip.xyz );   // screen-space GI bounce
    rgb *= mad(wet.wetness, 0.8 - 1.0, 1.0);
    rgb = ApplyWetCoat( rgb, wet, i.wpos, shadow, vertLighting, orm.r, ssao );
    rgb += AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b, wet, rtMask );
    // Opaque-surface SSR (temporal, D3D12 only) — see World.hlsl's PSMain for the full explanation. The
    // weight MUST be PBR_FresnelSchlick, not an ad hoc curve (see EvaluateOpaqueSSR's header comment).
    {
        float ssrConfidence;
        float3 ssrColor = EvaluateOpaqueSSR( i.wpos, N, V, orm.g, ssrConfidence );
        float3 ssrF0 = lerp( float3( 0.04, 0.04, 0.04 ), albedo, orm.b );
        float3 ssrFresnel = PBR_FresnelSchlick( saturate( dot( N, V ) ), ssrF0 );
        rgb += ssrColor * ssrConfidence * ssrFresnel;
    }
    rgb *= 1.0f + step( 1.5f, i.focus );   // focus highlight
    float f = saturate( ( i.fogDist - FogNear ) / max( 1.0, FogFar - FogNear ) );
    return float4( lerp( rgb, SrgbToLinear( FogColor ) + FogProbeLight( i.wpos, CamPosWS, f ), f ), 1.0 );
}

// Same per-instance wind fields as VS_IN (see ApplyVobWind) — the depth prepass must sway identically to VSMain,
// or the color pass's swayed fragments fail the GREATER_EQUAL depth test against an unswayed prepass depth.
struct VS_DEPTH_IN  { float3 pos : POSITION; float2 uv : TEXCOORD0;
    row_major float3x4 iworld : INSTANCE_WORLD_MATRIX;
    float2 iwind : INSTANCE_WINDFLUENCE; };
struct VS_DEPTH_OUT { float4 clip : SV_POSITION; float2 uv : TEXCOORD0; };
#ifdef VERTEX_PULL
typedef VS_ENTRY_IN VS_DEPTH_ENTRY_IN;
VS_DEPTH_IN FetchVobDepthVertex( VS_DEPTH_ENTRY_IN e )
{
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
    float3 localPos = ApplyVobWind( i.pos, i.iwind, i.iworld, WindGlobalTime );
    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    worldPos += MaterialWaveOffset( worldPos, MatDiffuseIndex, false );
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
    o.focus = ( i.igpslot >> 31u ) ? 2.0f : 0.0f;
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
    return o;
}

// --- Bindless-diffuse PS variants (ExecuteIndirect VOB path, P2.12) ---
// Identical to PSMain/PSDepthClip/PSShadowClip except the diffuse texture comes from the SRV heap by index
// (b6 MatDiffuseIndex) instead of the t0 descriptor table — ExecuteIndirect can set root constants but not
// descriptor tables, so the whole instanced-VOB pass (each visual/material/mesh a command) collapses into a
// single indirect submit. Only the instanced-VOB PSOs use these; node-attachment PSOs keep the t0 variants.
float4 PSMainBindless( VS_OUT i ) : SV_TARGET
{
    const MaterialFxEntry fx = LoadMaterialFx( MatDiffuseIndex );
    i.uv += fx.Scroll;
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    float4 t = difTex.Sample( smp, i.uv );
    clip( t.a - 0.5 );
    float3 N = normalize( i.wnrm );
    float3 geomN = N;
    if ( MatNormalIndex != 0xffffffff )
    {
        Texture2D nrmTex = GD_HEAP( MatNormalIndex );
        N = PerturbNormal( N, i.wpos, nrmTex, i.uv, smp );
    }
    N = BendFoliageNormal( N, BacklitClassOf( MatOrmIndex ), difTex, smp );
    float3 orm = SampleOrm( MatOrmIndex, i.uv );
    float3 albedo = SrgbToLinear( ApplyDetailTexture( t.rgb, i.uv, fx, smp ) );
    albedo = DelightDiffuse( albedo );
    float vertLighting = i.col.g;
    uint2 rtMask = LoadRtShadowMask( i.clip.xy );
    float shadow = ComputeSunShadow( rtMask, i.wpos, geomN, vertLighting );
    // Scene wetness (rain) — see World.hlsl's PSMain for why this runs after the cascade lookup.
    float3 V = normalize( CamPosWS - i.wpos );
    WetSurface wet = ApplySceneWetness( i.wpos, geomN, N, albedo, orm.g );
    float ssao = SampleScreenSpaceAO( i.clip.xy );
    float3 rgb = ComputeSunLightingPBR( i.wpos, N, albedo, vertLighting, shadow, orm.g, orm.b, orm.r, ssao, WetBaseSpecularScale( wet ),
                                        BacklitClassOf( MatOrmIndex ) );
    rgb += albedo * ( ( 1.0 - orm.b ) * orm.r * ssao ) * SampleScreenSpaceGI( i.clip.xyz );   // screen-space GI bounce
    rgb *= mad(wet.wetness, 0.8 - 1.0, 1.0);
    rgb = ApplyWetCoat( rgb, wet, i.wpos, shadow, vertLighting, orm.r, ssao );
    // Static VOB instances carry the static-light far field in their color's spare bytes
    const float4 farField = DecodeVobFarField( i.col );
    const float farFieldWeight = FarFieldWeight( i.wpos, farField.w );
    rgb += AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b, wet, rtMask, farFieldWeight );
    rgb += FarFieldDiffuse( albedo, orm.b, farField.rgb ) * farFieldWeight;
    // Opaque-surface SSR (temporal, D3D12 only) — see World.hlsl's PSMain for the full explanation. The
    // weight MUST be PBR_FresnelSchlick, not an ad hoc curve (see EvaluateOpaqueSSR's header comment).
    {
        float ssrConfidence;
        float3 ssrColor = EvaluateOpaqueSSR( i.wpos, N, V, orm.g, ssrConfidence );
        float3 ssrF0 = lerp( float3( 0.04, 0.04, 0.04 ), albedo, orm.b );
        float3 ssrFresnel = PBR_FresnelSchlick( saturate( dot( N, V ) ), ssrF0 );
        rgb += ssrColor * ssrConfidence * ssrFresnel;
    }
    rgb = ApplyEnvMap( rgb, N, V, fx, i.col.g, smp );
    rgb *= 1.0f + step( 1.5f, i.focus );   // focus highlight
    float f = saturate( ( i.fogDist - FogNear ) / max( 1.0, FogFar - FogNear ) );
    return float4( lerp( rgb, SrgbToLinear( FogColor ) + FogProbeLight( i.wpos, CamPosWS, f ), f ), 1.0 );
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
float4 PSAlphaBlendBindless( VS_OUT i ) : SV_TARGET
{
    const MaterialFxEntry fx = LoadMaterialFx( MatDiffuseIndex );
    i.uv += fx.Scroll;
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    float4 t = difTex.Sample( smp, i.uv );
    float3 N = normalize( i.wnrm );
    float3 geomN = N;
    if ( MatNormalIndex != 0xffffffff )
    {
        Texture2D nrmTex = GD_HEAP( MatNormalIndex );
        N = PerturbNormal( N, i.wpos, nrmTex, i.uv, smp );
    }
    float3 orm = SampleOrm( MatOrmIndex, i.uv );
    float3 albedo = SrgbToLinear( ApplyDetailTexture( t.rgb, i.uv, fx, smp ) );
    albedo = DelightDiffuse( albedo );
    float shadow = ComputeSunShadowTraced( i.wpos, geomN, i.col.g );
    float ssao = SampleScreenSpaceAO( i.clip.xy );
    float3 rgb = ComputeSunLightingPBR( i.wpos, N, albedo, i.col.g, shadow, orm.g, orm.b, orm.r, ssao );
    rgb += AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b );
    rgb = ApplyEnvMap( rgb, N, normalize( CamPosWS - i.wpos ), fx, i.col.g, smp );
    // ZenGin blend alpha = material color alpha x texture alpha; i.col is ground light, not an alpha.
    float a = t.a * MatAlpha;
    const uint frameIndex = ( TransparencyFrameAdd & 0x7FFFFFFFu ) - 1u;   // 0 wraps to 0xFFFFFFFF = none
    const uint mode = ( TransparencyFrameAdd >> 31 ) ? TF_MODE_ADD : TF_MODE_BLEND;
    return float4( FinishTransparentColor( frameIndex, mode, i.clip.xy, i.wpos,
        GSA_ToSrgb( max( rgb, 0.0 ) ), rgb, a ), a );
}

float4 PSDepthClipBindless( VS_DEPTH_OUT i ) : SV_TARGET
{
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    clip( difTex.Sample( smp, i.uv ).a - 0.5 );
    return float4( 0, 0, 0, 1 );
}

void PSShadowClipBindless( VS_DEPTH_OUT i )
{
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    clip( difTex.Sample( smp, i.uv ).a - 0.5 );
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
    float4 clip     : SV_POSITION;
    float2 uv       : TEXCOORD0;
    float3 wnrm     : TEXCOORD1;
    float4 currClip : TEXCOORD2;
    float4 prevClip : TEXCOORD3;
    nointerpolation uint inst : TEXCOORD4;   // instance within the draw, for the visibility buffer
};

#ifdef VERTEX_PULL
typedef VS_ENTRY_IN VS_GBUF_ENTRY_IN;
VS_GBUF_IN FetchVobGBufVertex( VS_GBUF_ENTRY_IN e )
{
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
    float3 localPos = ApplyVobWind( i.pos, i.iwind, i.iworld, WindGlobalTime );
    float3 worldPos = mul( i.iworld, float4( localPos, 1.0 ) );
    worldPos += MaterialWaveOffset( worldPos, MatDiffuseIndex, false );
    o.clip = mul( float4( worldPos, 1.0 ), ViewProj );
    o.uv   = i.uv;
    o.wnrm = mul( (float3x3)i.iworld, ApplyVobWindNormal( i.pos, i.nrm, i.iwind, i.iworld, WindGlobalTime ) );
    o.currClip = mul( float4( worldPos, 1.0 ), UnjitteredViewProj );
    // Re-evaluate the sway at last frame's wind phase (WindPrevGlobalTime) rather than reusing this frame's
    // swayed `localPos` — for a static instance (iprevworld == iworld) that reuse made the entire sway term
    // cancel out of the velocity (both clip positions carried the identical current-frame displacement), so a
    // swaying tree/bush reported only its rigid (usually zero) motion and TAA/FSR resolved the sway as smeared
    // foliage. The hero-push term still uses the CURRENT WindPlayerPos for both evaluations (no previous-frame
    // player position is tracked), which under-reports motion only very close to the player.
    float3 prevLocalPos = ApplyVobWind( i.pos, i.iwind, i.iworld, WindPrevGlobalTime );
    float3 prevWorldPos = mul( i.iprev, float4( prevLocalPos, 1.0 ) );
    prevWorldPos += MaterialWaveOffset( prevWorldPos, MatDiffuseIndex, true );
    o.prevClip = mul( float4( prevWorldPos, 1.0 ), PrevViewProj );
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
    o.currClip = mul( float4( worldPos, 1.0 ), UnjitteredViewProj );
    // Attachments (weapons/heads/held items) ride the bone they hang off, so their prevWorld is a genuinely
    // different matrix each frame — this is what gives a swung sword real motion vectors.
    o.prevClip = mul( float4( mul( i.iprev, float4( localPos, 1.0 ) ), 1.0 ), PrevViewProj );
    o.inst = i.iid;
    return o;
}

GBUF_OUT PSDepthClipBindlessGBuf( VS_GBUF_OUT i, uint prim : SV_PrimitiveID )
{
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    clip( difTex.Sample( smp, i.uv ).a - 0.5 );
    return MakeGBufOut( i.currClip, i.prevClip, i.wnrm, VisPackInstanced( MatDrawKey, prim, i.inst ) );
}
