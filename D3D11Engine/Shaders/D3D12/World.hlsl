// Default (column-major) matrix packing — matches D3D11's VS_ExPacked, which reads the same
// row-major XMFLOAT4X4 bytes we upload here, so mul(float4(pos,1), ViewProj) is byte-for-byte identical.
// Root constants: include/RootLayout_World.hlsli declares them for the World root signature from these lists (and its
// shared ones). The transparency entry points below run on WorldTransparency and compile with GD_PUSH_LAYOUT_OFF.
#ifndef WORLD_CMD_STREAM   // with it the material comes from the instance stream (include/WorldCmdStream.hlsl)
#define WORLD_FIELDS_MATERIAL( F, S ) F( S, uint, MatNormalIndex ) F( S, uint, MatOrmIndex ) F( S, uint, MatDiffuseIndex ) F( S, float, MatNormalStrength )
#else
#define WORLD_CMD_FULL
#endif
#define WORLD_FIELDS_WIND( F, S ) F( S, float4, QmWorldRow0 ) F( S, float4, QmWorldRow1 ) F( S, float4, QmWorldRow2 )   // QuadMarkCB
#define WORLD_FIELDS_SCENEADD( F, S ) F( S, uint, AlphaRimFrame )   // PSAlphaRim: TransparencyFrameData CBV index + 1, 0 = none
#include "include/RootLayout_World.hlsli"
WORLD_CBUFFER( SCENEADD, AlphaRimCB )
WORLD_CBUFFER( VIEWPROJ, WorldCB )
WORLD_CBUFFER( FOG, FogCB )
#include "include/ForwardPlusTypes.hlsl"
// LightCB (LIGHTCB_REGISTER = b2, the default) — light count + tiles/row + cluster Z-slice basis.
#include "include/LightCB.hlsl"

// Bound as a ROOT descriptor SRV (no descriptor-table slot). The per-cluster mask produced by the light-cull
// compute (DispatchLightCulling) narrows this loop to only the lights visible in this pixel's cluster.
StructuredBuffer<GPULight>  Lights        : register(t1);   // root SRV — all visible lights, indexed by the grid
StructuredBuffer<uint>      LightGridBuf  : register(t2);   // root SRV — per-cluster 64-bit membership mask

Texture2D    tx  : register(t0);
GD_MATERIAL_SAMPLER( smp );

// CSM sun-shadow sampling (P2.9c-4a). b3 = the per-frame shadow constants (cascade view-projs + sun dir +
// darkening strength + per-cascade world texel size); t4 = the D32 cascade array (normal-Z, 1.0 == far);
// s2 = a LESS_EQUAL PCF comparison sampler. Uploaded row-major, read column-major → mul(pos, CascadeVP[c])
// matches the caster exactly. Shadow modulates the BAKED vertex lighting (darken sun-facing surfaces the
// sun can't reach); replacing baked lighting with a full computed sun term (FP_ComputeSunLighting) is later.
// (SHADOWCB_REGISTER defaults to b3, which is what World wants.)
#include "include/ShadowCB.hlsl"
Texture2DArray          ShadowMap : register(t4);
SamplerComparisonState  shadowCmp : register(s2);
// Per-material bindless indices (root consts b6): SM6.6 ResourceDescriptorHeap[...] indices for this material's
// diffuse + normal + ORM maps. The world mesh is drawn via ExecuteIndirect (P2.11), which sets these four per
// draw — so the diffuse is sampled bindless too (no per-draw descriptor table). MatNormalIndex == 0xFFFFFFFF ->
// no normal map (skip perturb); MatOrmIndex is always valid (1x1 default = AO 1 / rough 0.5 / metal 0) and its
// top 2 bits pack the FxMap's channel layout for SampleOrm() to decode (see PBRLighting.hlsl).
// World also gets MatNormalStrength (the world-only extra field — see include/MaterialCB.hlsl).
#ifdef MATERIALCB_STATIC   // VisResolve.hlsl: per-pixel statics
#define MATERIALCB_EXTRA_FIELDS float MatNormalStrength;
#include "include/MaterialCB.hlsl"
#undef MATERIALCB_EXTRA_FIELDS
#elif defined( WORLD_TRANSPARENCY )   // the WorldTransparency root signature's (include/RootLayout_World.hlsli)
GD_SLOT_CBUFFER( WTRANSP, MATERIAL, MaterialCB )
#elif !defined( WORLD_CMD_STREAM )
WORLD_CBUFFER( MATERIAL, MaterialCB )
#endif
#include "include/WorldCmdStream.hlsl"   // WORLD_CMD_STREAM: the material statics, fed by the command stream
#include "include/MaterialFx.hlsl"
Texture2DArray          PointShadowCubes : register(t5);   // point-light shadow atlas, static tier (GPULightShared.h)
WORLD_CBUFFER( AO, AOCB )
// Point-clamp for the AO mask: MUST be Sample-based (normalized UV, CLAMP addressing), not Load — Load() with
// raw pixel coords returns 0 out-of-bounds, which the 1x1 "AO disabled" fallback always is at screen res.
SamplerState smpAoClamp : register(s1);
// SampleScreenSpaceAO — a plain screen-space read of THIS frame's AO mask (RenderSSAO builds it from this
// frame's depth prepass, so no reprojection). Needs AOCB/smpAoClamp above, hence the include lands here.
#include "include/ScreenSpaceAO.hlsl"

// Octahedral normal decode — matches Shaders/VertexPacking.h DecodeOctNormal (the packed 36-byte vertex
// stores the normal as R16G16_SNORM at offset 12; world-mesh normals are already world-space).
float3 DecodeOctNormal( float2 e )
{
    float3 n = float3( e.xy, 1.0 - abs( e.x ) - abs( e.y ) );
    float t = saturate( -n.z );
    n.xy += select(n.xy >= 0., -t, t);
    return normalize( n );
}

// Packed tangent decode — matches Shaders/VertexPacking.h DecodeTangent / CPU VertexPacking::EncodeTangent
// (R10G10B10A2_UNORM at offset 16, already world-space like the normal — the world mesh has no per-instance
// transform). xyz = unit tangent, w = bitangent handedness sign; PerturbNormal reconstructs B as cross(N,T)*w.
float4 DecodeTangent( float4 packed )
{
    float3 t = packed.xyz * 2.0 - 1.0;
    float sign = packed.w > 0.5 ? 1.0 : -1.0;
    return float4( normalize( t ), sign );
}

// DelightDiffuse, SamplePointShadow, ComputeSunShadow, the Cook-Torrance PBR helpers, PerturbNormal/
// CotangentFrame, ComputeSunLightingPBR and AccumTiledPointLights are shared with Vob.hlsl/Skeletal.hlsl.
#include "include/PBRLighting.hlsl"
// Wet-ground / scene-wetness (rain): tri-planar ripple normals, desaturate+darken, glossier roughness and
// the additive wet sheen. Needs the ShadowCB wetness tail above plus `smp`/`shadowCmp`.
#include "include/Wetness.hlsl"
#include "include/MaterialFetch.hlsl"   // VIS_MATERIAL_LOOP: the resolves fetch a material's textures in one loop
#include "include/MaterialLayer.hlsl"   // layered materials (Materials\<name>.json): blend layer by mask
#include "include/AlphaRim.hlsl"
#include "include/WorldTessCB.hlsl"
#include "include/MaterialMaps.hlsl"
#include "include/HeightShading.hlsl"

// vid indexes the static-light far field: the world mesh is one vertex buffer drawn with BaseVertexLocation 0
struct VS_IN  { float3 pos : POSITION; float2 nrm : NORMAL; float4 tan : TANGENT; float2 uv : TEXCOORD0; float4 col : DIFFUSE; uint vid : SV_VertexID; };
// Vertex pulling: the VS entry points take only the vertex id and read the same fields from the world VB (include/WorldVertexPull.hlsl).
#include "include/WorldVertexPull.hlsl"
#include "include/WorldTessStream.hlsl"
struct VS_ENTRY_IN { uint vid : SV_VertexID; WORLD_CMD_IN };
VS_IN FetchWorldVertex( VS_ENTRY_IN e )
{
    const WorldRawVertex v = LoadWorldRaw( e.vid );
    VS_IN i;
    i.pos = v.pos; i.nrm = v.nrm; i.tan = v.tan; i.uv = v.uv; i.col = v.col; i.vid = e.vid;
    return i;
}
// `precise` (here and in DepthPrepass.hlsl) keeps clip bit-identical to the prepass, which PSMainOpaque's EQUAL test needs.
struct VS_OUT { GD_INVARIANT precise float4 clip : SV_POSITION; precise float2 uv : TEXCOORD0; float4 col : TEXCOORD1; float fogDist : TEXCOORD2; precise float3 wpos : TEXCOORD3; precise float3 wnrm : TEXCOORD4; precise float4 wtan : TEXCOORD5;
                float4 farField : TEXCOORD7;      // baked static-light irradiance, w = 1 when present
                precise float4 pom : TEXCOORD8;           // x uvDensity, y borderFade (1 interior, 0 boundary), zw curvature kT, kB; zeros = no POM
                WORLD_CMD_VARYING };      // WORLD_CMD_STREAM: the material, flat

VS_OUT VSMain( VS_ENTRY_IN e )
{
    WORLD_CMD_VS_LOAD( e );
    const VS_IN i = FetchWorldVertex( e );
    VS_OUT o;
    WORLD_CMD_VS_STORE( o );
    // World verts are already world-space; DepthPrepass.hlsl's VSWorld waves them identically
    const float3 wpos = i.pos + WorldWaveOffset( i.pos, i.vid, MatDiffuseIndex, false );
    o.clip = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv  = i.uv;
    o.col = i.col;
    o.wpos = wpos;
    o.wnrm = DecodeOctNormal( i.nrm );       // already world-space
    o.wtan = DecodeTangent( i.tan );         // already world-space, same basis as wnrm
    o.fogDist = distance(wpos, CamPosWS);
    o.farField = LoadWorldFarField( i.vid );
    o.pom = LoadWorldPom( i.vid );
    return o;
}

// Tessellated world (main view): the VS only fetches; transform and waves happen in the DS at the tessellated position.
#define WORLD_TESS_HULL
#include "include/WorldTess.hlsl"

WorldTessCP VSWorldTess( VS_ENTRY_IN e )
{
    WORLD_CMD_VS_LOAD( e );
    const uint vid = e.vid;
    const WorldRawVertex v = LoadWorldRaw( vid );
    const WorldTessRaw r = LoadWorldTessRaw( vid );
    const float4 prm = asfloat( r.entry );   // .x roundness scale, .y factor scale, .z displacement, .w see WorldTessStream.hlsl
    WorldTessCP o;
    o.pos = v.pos;
    o.tessN = VfDecodeOctNormal( VfUnpackSnorm2x16( r.nrmPacked ) );
    o.roundness = r.roundness8 * ( 1.0 / 255.0 ) * prm.x;
    o.factorScale = prm.y;
    o.heightSlot = MaterialHeightSlot( MatDiffuseIndex );
    o.uvDensity = f16tof32( r.entry.w >> 16 );
    o.boundary = WorldTessIsBoundary( r.entry ) ? 1u : 0u;
    o.canonSlot = WorldTessCanonSlot( r.entry, o.heightSlot );
    o.canonUv = r.canonUv;
    o.curv = r.curv;
    // Per position (rest position), so shared edges agree; the fade also gates the HS edge-factor test
    const float dispFade = saturate( ( TessRange - length( v.pos - TessCamPos ) ) / max( TessRange - TessFadeStart, 1e-3 ) );
    o.disp = ( TessDispScale > 0.0 && o.canonSlot != 0xFFFFFFFFu ) ? prm.z * dispFade : 0.0;
    o.texelDensity = 0.0;   // per position like canonSlot/uvDensity, so the HS edge factors agree
    [branch] if ( o.disp > 0.0 )
    {
        const uint2 size = TextureSize( o.canonSlot );   // per vertex: boundary corners use the canonical mesh's map
        o.texelDensity = o.uvDensity * max( size.x, size.y );
    }
    o.nrm = DecodeOctNormal( v.nrm );
    o.tan = DecodeTangent( v.tan );
    o.uv = v.uv;
    o.col = v.col;
    o.farField = LoadWorldFarField( vid );
    o.mat = MatDiffuseIndex;
    o.waveSrc = WorldWaveBorderSource( vid, MatDiffuseIndex );
    WORLD_CMD_CP_STORE( o );
    return o;
}

[domain( "tri" )]
VS_OUT DSWorld( WorldTessPatch t, float3 bary : SV_DomainLocation, const OutputPatch<WorldTessCP, 3> p )
{
    WORLD_CMD_DS_LOAD( p[0] );
    const float3 rest = WorldTessPosition( p, t, bary );
    const float3 wpos = rest + WorldTessWaveOffset( rest, uint3( p[0].waveSrc, p[1].waveSrc, p[2].waveSrc ), bary, p[0].mat, false );
    VS_OUT o;
    WORLD_CMD_VS_STORE( o );
    o.clip = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv = p[0].uv * bary.x + p[1].uv * bary.y + p[2].uv * bary.z;
    o.col = p[0].col * bary.x + p[1].col * bary.y + p[2].col * bary.z;
    o.wpos = wpos;
    o.wnrm = WorldTessInterpNormal( p, bary );
    o.wtan = WorldTessInterpTangent( p, bary );
    o.fogDist = distance( wpos, CamPosWS );
    o.farField = p[0].farField * bary.x + p[1].farField * bary.y + p[2].farField * bary.z;
    o.pom = WorldTessInterpPom( p, bary );
    [branch] if ( TessDebug > 0.5 && TessDebug < 1.5 ) o.pom = WorldTessDebugPom( p, bary );
    return o;
}

// Quad marks (zCQuadMark — blood splatter, spell ground marks). Same lit path as the world mesh: this VS only
// differs in its INPUT, so PSMain below is reused verbatim (which is what gets quad marks the identical
// SrgbToLinear -> DelightDiffuse albedo treatment, CSM shadows, tiled point lights, SSAO, wetness and sky IBL).
// D3D11's equivalent is DrawQuadMarks binding VS_Ex + PS_World.
//
// Two input differences from VSMain: the geometry is the CPU-side ExVertexStruct (stride 60, full-precision
// float3 normal at offset 12, not the packed 36-byte world vertex), and the vertices are in the mark's
// connected-vob LOCAL space, so a per-mark world matrix has to be applied here.
//
// That matrix rides in b4 — the wind CB slot of the shared World root signature, which this file never reads
// (only Vob.hlsl's VSMain does) and which is already VS-visible with room for 12 DWORDs. A cbuffer that an
// entry point doesn't reference emits no binding, so declaring it here cannot disturb VSMain/VSTransparent or
// the ExecuteIndirect command signatures anchored to this root sig. Only 3 of the 4 matrix rows fit, hence the
// explicit dot form below instead of a mul(): with the codebase's verbatim row-major upload read column-major
// (see Preview.hlsl), `mul(float4(pos,1), World).x` IS `dot(float4(pos,1), row0)` — translation sits at
// _14/_24/_34 because Gothic's vob matrices are column-vector form. The 4th row is (0,0,0,1) for a rigid
// transform and contributes nothing to xyz.
WORLD_CBUFFER( WIND, QuadMarkCB )   // { float4 QmWorldRow0, QmWorldRow1, QmWorldRow2 } (WORLD_FIELDS_WIND above)

struct VS_IN_QUADMARK { float3 pos : POSITION; float3 nrm : NORMAL; float2 uv : TEXCOORD0; float4 col : DIFFUSE; };

// Vertex alpha = zTQuadMarkAniState::alpha of a fading mark; VS_OUT's col.a means ignoreSunLight to PSMain.
struct VS_OUT_QUADMARK { VS_OUT v; float fade : TEXCOORD6; };

VS_OUT_QUADMARK VSQuadMark( VS_IN_QUADMARK i )
{
    VS_OUT o;
    const float4 lpos = float4( i.pos, 1.0 );
    const float3 wpos = float3( dot( lpos, QmWorldRow0 ), dot( lpos, QmWorldRow1 ), dot( lpos, QmWorldRow2 ) );
    // Normal: the same basis without the translation column. Quad-mark matrices are rigid (rotation +
    // translation), so no inverse-transpose is needed; PSMain normalizes again after the perturb anyway.
    const float3 wnrm = float3( dot( i.nrm, QmWorldRow0.xyz ), dot( i.nrm, QmWorldRow1.xyz ), dot( i.nrm, QmWorldRow2.xyz ) );

    o.clip = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv  = i.uv;
    o.col = float4( i.col.rgb, 1.0 );   // PSMain reads alpha 0 as ignoreSunLight
    o.wpos = wpos;
    o.wnrm = normalize( wnrm );
    o.wtan = float4( 0, 0, 0, 0 );   // no packed tangent on this CPU-side vertex — PerturbNormal falls back
                                      // to the derivative frame here, same as D3D11's untangented quad marks.
    o.fogDist = distance(wpos, CamPosWS);
    o.farField = 0.0;   // marks keep the real lights
    o.pom = 0.0;
    VS_OUT_QUADMARK r;
    r.v = o;
    r.fade = i.col.a;
    return r;
}

// ShadeWorld's GiBounceWeight, for the opaque callers' alpha (ShadeWorld's own .a is the texture's)
static float g_WorldGiBounceWeight = 1.0;

#ifndef WORLD_FAR_FIELD
#define WORLD_FAR_FIELD( i ) ( i ).farField   // the resolve fetches it late (VisResolve.hlsl)
#endif

// Lit color in .rgb, the diffuse texture's alpha in .a. i.uv comes in before the material scroll; g holds the screen
// gradients of the scrolled uv and of i.wpos (the scroll is a constant offset, so the uv gradients are the same).
// No implicit derivatives in here: the visibility-buffer resolve calls it with analytic gradients.
float4 ShadeWorld( VS_OUT i, SurfGrad g, bool alphaTest, bool feedback = true )
{
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    const uint heightSlot = MaterialHeightSlot( MatDiffuseIndex );
    float3 N = normalize( i.wnrm );
    float3 geomN = N;
    if ( alphaTest ) i.uv = PomResolve( heightSlot, i.uv, g, i.wpos, geomN, i.wtan, i.pom );   // same call as the prepass PSClip; height materials run here
    // The cascade lookup comes first (after the clip where there is one): the texels, height field and layer it does not
    // need would otherwise sit in registers across its taps.
    const float vertLighting = i.col.g;       // Gothic baked vertex lighting (green channel) as the AO modulator
    const uint2 rtMask = LoadRtShadowMask( i.clip.xy );
    float shadow = 1.0;
    if ( !alphaTest ) shadow = ComputeSunShadow( rtMask, i.wpos, geomN, vertLighting );
    // Every fetch uses the gradients of the original uv: POM shifts it per pixel.
#if VIS_MATERIAL_LOOP
    const MaterialTexels mt = FetchMaterialTexels( i.uv, g, false );
    float4 t = mt.diffuse;
#else
    Texture2D difTex = GD_HEAP_MAT( DiffuseSlot( MatDiffuseIndex ) );   // bindless diffuse (ExecuteIndirect, P2.11)
    float4 t = difTex.SampleGrad( smp, i.uv, g.uvDx, g.uvDy );
#endif
    if ( feedback ) MipFeedback( MatDiffuseIndex, g.uvDx, g.uvDy );
    if ( alphaTest ) CutoutClip( t.a );       // fixed alpha-test cutout (opaque textures have a==1 -> kept)
    if ( alphaTest ) shadow = ComputeSunShadow( rtMask, i.wpos, geomN, vertLighting );
    const HeightCtx hc = HeightBegin( heightSlot, i.uv, g, geomN, i.wtan, i.pom.x, i.fogDist );
    if ( MatNormalIndex != 0xffffffff )       // bindless normal map (BC5/BC1, Z reconstructed) if this material has one
    {
#if VIS_MATERIAL_LOOP
        N = PerturbNormalTexel( N, g, i.wtan, mt.normal, MatNormalStrength );
#else
        Texture2D nrmTex = GD_HEAP_MAT( MatNormalIndex );
        N = PerturbNormal( N, g, i.wtan, nrmTex, i.uv, smp, MatNormalStrength );
#endif
    }
    else if ( hc.fade > 0.0 )
        N = HeightNormal( hc, i.uv, N );      // no normal map: the height field supplies the bumps
#if VIS_MATERIAL_LOOP
    N = BendFoliageNormalTexel( N, BacklitClassOf( MatOrmIndex ), mt.diffuseAvg );
    float3 orm = DecodeOrm( MatOrmIndex, mt.orm );
#else
    N = BendFoliageNormal( N, BacklitClassOf( MatOrmIndex ), difTex, smp );
    float3 orm = SampleOrm( MatOrmIndex, i.uv, g );   // AO/Roughness/Metallic, decoded per the material's FxMap layout
#endif
    if ( hc.fade > 0.0 )
    {
        orm.r *= HeightCavity( hc, i.uv );
        if ( shadow > 0.0 ) shadow *= HeightMicroShadow( hc, i.uv, SunDirWS );
    }
    ApplyMaterialLayer( LoadMaterialFx( MatDiffuseIndex ), i.uv, g, geomN, i.wtan, t.rgb, N, orm, feedback );
    float3 albedo = SrgbToLinear( t.rgb );    // linearize for PBR (all HDR-buffer values are linear now)
    if ( !FarFieldIsAllLight() ) albedo = DelightDiffuse( albedo );
    // Scene wetness (rain) and ground snow, after the cascade lookup like D3D11. Perturbs N/albedo/orm in place.
    float3 V = normalize( CamPosWS - i.wpos );
    WetSurface wet = ApplySceneWeather( i.wpos, geomN, N, albedo, orm, SNOW_SURFACE_GROUND );
    float ssao = SampleScreenSpaceAO( i.clip.xy );
    float3 rgb;
    [branch]
    if ( i.col.a < 0.5 / 255.0 ) {
        // ignoreSunLight world poly (WorldConverter): ZenGin's flat 200 grey instead of sun and sky
        rgb = albedo * SrgbToLinear( 200.0 / 255.0 );
    } else {
        rgb = ComputeSunLightingPBR( i.wpos, N, albedo, vertLighting, shadow, orm.g, orm.b, orm.r, ssao, WetBaseSpecularScale( wet ),
                                     BacklitClassOf( MatOrmIndex ) );
        rgb += albedo * ( ( 1.0 - orm.b ) * orm.r * ssao ) * SampleScreenSpaceGI( i.clip.xyz );   // screen-space GI bounce
        rgb *= mad(wet.wetness, 0.8 - 1.0, 1.0);   // D3D11 dims the SUN light color 20% where the surface is wet
        rgb = ApplyWetCoat( rgb, wet, i.wpos, shadow, vertLighting, orm.r, ssao );
    }
    const float4 farField = ResolveLightmap( WORLD_FAR_FIELD( i ), smp );
    const float farFieldWeight = FarFieldWeight( i.wpos, farField.w );
    // The far field is a bake of the static lights. Added first, so only its luminance crosses the light loop
    const float3 farFieldLit = FarFieldDiffuse( albedo, orm.b, farField.rgb ) * farFieldWeight;
    const float farFieldLum = dot( farFieldLit, kGiLuma );
    if ( FarFieldIsAllLight() ) rgb *= 1.0 - farFieldWeight;   // indoor world: the bake is all the static light, darkness included
    rgb += farFieldLit;
    rgb += PointLightsOverDark( AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b, wet, rtMask, farFieldWeight ) );
    g_BakedPointLight += farFieldLum;
    // Opaque-surface SSR (temporal, D3D12 only) — additive, physically-weighted reflection sheen; 0
    // confidence on any miss reproduces today's output exactly. The weight MUST be PBR_FresnelSchlick, not
    // an ad hoc curve — see PBRLighting.hlsl's EvaluateOpaqueSSR header comment for why (a stronger weight
    // shipped and fed back into runaway brightness on the first GPU test).
    {
        float ssrConfidence;
        float3 ssrColor = EvaluateOpaqueSSR( i.wpos, N, V, orm.g, ssrConfidence );
        float3 ssrF0 = lerp( float3( 0.04, 0.04, 0.04 ), albedo, orm.b );
        float3 ssrFresnel = PBR_FresnelSchlick( saturate( dot( N, V ) ), ssrF0 );
        rgb += ssrColor * ssrConfidence * ssrFresnel;
    }
    // Linear distance fog toward the (linearized) atmosphere color — keeps the HDR buffer consistently linear.
    float f = saturate( ( i.fogDist - FogNear ) / max( 1.0, FogFar - FogNear ) );
    rgb = lerp( rgb, SrgbToLinear( FogColor ) + FogProbeLight( i.wpos, CamPosWS, f ), f );
    g_WorldGiBounceWeight = GiBounceWeight( rgb, f );
    return float4( rgb, t.a );
}

// The forward pixel shaders' gradients: of the scrolled uv, as ShadeWorld samples it.
SurfGrad WorldQuadGrad( VS_OUT i )
{
    return SurfGradFromQuad( TexAniUv( i.uv, MatDiffuseIndex ), i.wpos );
}

// [Display] WorldTessDebug=1 (test only): the tessellated world in flat corner-class colours (DSWorld's WorldTessDebugPom:
// x = distance to the base triangle's edge in barycentrics, yzw = colour), base triangles outlined in black.
float4 WorldTessDebugColor( float4 pom )
{
    return float4( pom.yzw * ( pom.x < 0.015 ? 0.1 : 1.0 ), 1.0 );
}

// Mip feedback writes a UAV, which would otherwise move the depth test after the shader. The color PSOs that use
// this run after the depth prepass with depth write OFF, so testing early changes nothing but the cost; clip()
// still drops the color.
[earlydepthstencil]
float4 PSMain( VS_OUT i ) : SV_TARGET
{
    WORLD_CMD_PS_LOAD( i );
    [branch] if ( TessDebug > 0.5 && TessDebug < 1.5 && TessActive > 0.5 ) return WorldTessDebugColor( i.pom );
    return float4( ShadeWorld( i, WorldQuadGrad( i ), true ).rgb, g_WorldGiBounceWeight );
}

// Opaque world materials after the depth prepass: depth EQUAL already rejects everything hidden, so no clip.
[earlydepthstencil]
float4 PSMainOpaque( VS_OUT i ) : SV_TARGET
{
    WORLD_CMD_PS_LOAD( i );
    [branch] if ( TessDebug > 0.5 && TessDebug < 1.5 && TessActive > 0.5 ) return WorldTessDebugColor( i.pom );
    return float4( ShadeWorld( i, WorldQuadGrad( i ), false ).rgb, g_WorldGiBounceWeight );
}

// Snow field grid (SnowShell.hlsl): b6 = the grid's vertex records (raw SRV, built by CSGrid for this camera).
// VSSnowHeight draws the world into the height map.
#include "include/VisBuffer.hlsl"   // kVisKindSnow
#define SNOW_FIELD_DEFINES   // SnowHeightAlphaKeep
#define SNOW_FIELD_GRID_DRAW
uint4 SnowGridLoad4( uint a ) { ByteAddressBuffer records = GD_HEAP( MatNormalIndex ); return records.Load4( a ); }
#define SNOW_GRID_LOAD4( a ) SnowGridLoad4( a )
#include "../include/SnowField.hlsl"

struct VS_SNOW_HEIGHT { float4 clip : SV_POSITION; float light : TEXCOORD0; float2 uv : TEXCOORD1; nointerpolation uint tex : TEXCOORD2; };

// SnowShell.hlsl SHELL_STRIDE records
VS_SNOW_HEIGHT VSSnowHeight( uint vid : SV_VertexID )
{
    const uint4 r = WorldVb().Load4( vid * 24u );
    VS_SNOW_HEIGHT o;
    o.clip = mul( float4( asfloat( r.xyz ), 1.0 ), ViewProj );
    o.light = float( r.w >> 24 ) / 255.0;
    o.tex = r.w & 0xFFFFFFu;
    o.uv = asfloat( WorldVb().Load2( vid * 24u + 16u ) );
    return o;
}

float PSSnowHeight( VS_SNOW_HEIGHT i ) : SV_Target
{
    const float2 duvdx = ddx( i.uv ), duvdy = ddy( i.uv );
    [branch] if ( i.tex != 0xFFFFFFu )
    {
        Texture2D tex = GD_HEAP_NONUNIFORM( i.tex );
        if ( !SnowHeightAlphaKeep( tex, smp, i.uv, duvdx, duvdy ) ) discard;
    }
    return i.light;
}

struct VS_SNOW { GD_INVARIANT precise float4 clip : SV_POSITION; float3 wpos : TEXCOORD0; float3 wnrm : TEXCOORD1; float depth : TEXCOORD2;
                 float light : TEXCOORD3; float fogDist : TEXCOORD4; };

VS_SNOW VSSnowField( uint vid : SV_VertexID )
{
    VS_SNOW o = (VS_SNOW)0;
    const float nan = asfloat( 0x7fc00000u );
    const bool keep = SnowGridVertex( vid, o.wpos, o.wnrm, o.depth, o.light );
    o.clip = keep ? mul( float4( o.wpos, 1.0 ), ViewProj ) : nan.xxxx;
    o.fogDist = distance( o.wpos, CamPosWS );
    return o;
}

// The motion G-buffer prepass: velocity stays masked off (the camera fill covers a static sheet), the normal is the sheet's
float2 PSSnowFieldGBuf( VS_SNOW i ) : SV_Target1
{
    float3 n = normalize( i.wnrm );
    n /= abs( n.x ) + abs( n.y ) + abs( n.z );
    if ( n.z < 0.0 ) n.xy = ( 1.0 - abs( n.yx ) ) * select( n.xy >= 0.0, 1.0, -1.0 );
    return n.xy;   // MotionVectors.hlsl EncodeOctNormal
}

// The visibility-buffer prepass: the sheet's own IDs, so the resolve shades it (VisResolve.hlsl PSResolveSnow) and
// VisGBuffer.hlsl rebuilds its normal; the primitive is the grid triangle (SV_VertexID / 3 of its corners).
#ifdef GD_MSAA
uint2 PSSnowFieldVis( VS_SNOW i, uint prim : SV_PrimitiveID ) : SV_Target0
#else
uint2 PSSnowFieldVis( VS_SNOW i, uint prim : SV_PrimitiveID ) : SV_Target1
#endif
{
    return VisPack( kVisKindSnow << kVisDrawBits, prim );
}

// The lit sheet, from the forward draw or the visibility-buffer resolve. SSAO darkens trenches and the foot of walls;
// GI and the RT shadow mask stay out for now.
float4 ShadeSnowField( VS_SNOW i )
{
    const float3 geomN = normalize( i.wnrm );
    const float3 ground = float3( i.wpos.x, i.wpos.y + SNOW_GRID_SINK - i.depth, i.wpos.z );
    float3 N = geomN;
    float3 albedo = SNOW_ALBEDO;
    float3 orm = float3( 1.0, SNOW_ROUGHNESS, 0.0 );
    ApplySnowSurface( 1.0, i.wpos, geomN, SNOW_SURFACE_GROUND, N, albedo, orm );
    // The print's walls tilt the normal by the sheet's real depth, not the flat snow's print depth
    ApplySnowPrintOf( SampleSnowPrint( ground ), 1.0, max( SnowPrintDepth, i.depth * SNOW_GRID_PRESS ), N, albedo, orm );
    g_SnowLitN = N;
    g_SnowLitAlbedo = albedo;
    WetSurface wet = (WetSurface)0;
    wet.roughness = WET_FILM_ROUGHNESS;
    wet.rippleN = N;
    wet.coatN = N;
    const float shadow = ComputeSunShadow( i.wpos, geomN, i.light );
    const float ssao = SampleScreenSpaceAO( i.clip.xy );
    float3 rgb = ComputeSunLightingPBR( i.wpos, N, albedo, i.light, shadow, orm.g, orm.b, orm.r, ssao );
    g_PointShadowSink = max( i.wpos.y - ground.y, 0.0 );   // the point-light cubes hold the ground, not the sheet
    rgb += PointLightsOverDark( AccumTiledPointLights( i.clip.xyz, i.wpos, N, albedo, orm.g, orm.b, wet, uint2( 0, 0 ) ) );
    g_PointShadowSink = 0.0;
    rgb = ApplyWetCoat( rgb, wet, i.wpos, shadow, i.light, orm.r, ssao );   // the snow's wrap, scatter and glints
    const float f = saturate( ( i.fogDist - FogNear ) / max( 1.0, FogFar - FogNear ) );
    rgb = lerp( rgb, SrgbToLinear( FogColor ) + FogProbeLight( i.wpos, CamPosWS, f ), f );
    return float4( rgb, GiBounceWeight( rgb, f ) );
}

// The sheet where the prepass left it (depth EQUAL)
[earlydepthstencil]
float4 PSSnowField( VS_SNOW i ) : SV_TARGET
{
    return ShadeSnowField( i );
}

// Lit quad marks: the texture's alpha drives the blend, faded by the mark's vertex alpha like D3D11
float4 PSQuadMark( VS_OUT_QUADMARK i ) : SV_TARGET
{
    const float4 c = ShadeWorld( i.v, WorldQuadGrad( i.v ), true, false );   // blended: no feedback, no early depth
    return float4( c.rgb, c.a * i.fade );
}

// =====================================================================================================
// Alpha-blended world mesh (ice, glass, magic barriers) — the port of D3D11's DrawMeshInfoListAlphablended.
//
// These surfaces are deliberately NOT lit, on either backend: D3D11 routes any material whose alpha func is
// BLEND/ADD to PS_Simple_FF (see D3D11ForwardPlusRenderer/D3D11DeferredRenderer::BindShaderForTexture — the
// Forward+ renderer explicitly bounces them to the deferred fallback shaders), which is just
//     color = texture * vertexDiffuse * FF textureFactor
// with the blend mode coming from the material's alpha func and depth-write off. `TextureFactor` is the
// per-material tint the CPU computes: the material color when its alpha < 255 (that IS the ice/glass
// translucency), or the env-map strength ramped by sun height for env-mapped materials.
// =====================================================================================================
// SunHeight is Gothic's AC_LightPos.y (sun height above the horizon), which the portal/waterfall-foam
// variants below need for their day/night darkening. It is passed as a scalar root constant rather than
// pulling in the whole Atmosphere CB the D3D11 shaders include, since that is all either one reads.
// EnvCamPosWS/EnvCubeIndex are read only by PSTransparentEnv (the env-map overlay stage). They live here
// rather than in a CB of their own because this pass's root signature is private to it, and CamPosWS is
// otherwise only in FogCB (b1) which this root signature does not carry — referencing that would emit a b1
// binding the PSO has no root parameter for. EnvCubeIndex == 0xFFFFFFFF means the cube is unavailable.
cbuffer TransparencyCB : register(b5) {
    float4 TextureFactor;
    float SunHeight; float3 EnvCamPosWS;
    uint EnvCubeIndex;
    uint TransparencyFrameIndex;   // heap CBV of TransparencyFrameData, 0xFFFFFFFF = unavailable
    uint FogMode;                  // TF_MODE_* of the current alpha func (include/TransparencyFog.hlsl)
    uint EnvReflect;               // PSTransparentEnv: 1 = real reflections (include/TransparentReflection.hlsl), 0 = the cube,
                                   // 2 / 3 = EnvCubeIndex is ZenGin's own env texture, plain / water
};
// World->view, VS only, used ONLY by VSTransparentPortal (see below). World.hlsl declares nothing else at
// b4 — the shared World.RootSig's b4 (wind) is never read by this file, and an unused declaration emits no
// binding, so this cannot collide with the opaque world/VOB PSOs.
cbuffer TransparencyViewCB : register(b4) { float4x4 TransparencyView; };

struct VST_OUT { float4 clip : SV_POSITION; float2 uv : TEXCOORD0; float4 col : TEXCOORD1; float3 wpos : TEXCOORD2; };

#include "include/TransparencyFog.hlsl"
#include "include/TransparentReflection.hlsl"

// The soft rim of the alpha-tested run (include/AlphaRim.hlsl), blended after the fog pass, so it fogs itself.
[earlydepthstencil]
float4 PSAlphaRim( VS_OUT i ) : SV_TARGET
{
    WORLD_CMD_PS_LOAD( i );
    g_AlphaRim = true;
    const float4 c = ShadeWorld( i, WorldQuadGrad( i ), true, false );
    const float a = BlendAlphaOverDark( AlphaRimOpacity( c.a ) );
    float matched;
    const float4 veil = TransparencyVeil( AlphaRimFrame - 1u, i.clip.xy, i.clip.z, matched );
    const float3 fogged = FinishTransparentColor( AlphaRimFrame - 1u, TF_MODE_BLEND, i.clip.xy, i.wpos, c.rgb, c.rgb, a )
        + TransparencyAddedLight( AlphaRimFrame - 1u, i.clip.xy, i.wpos, smp );
    return float4( fogged * ( 1.0 - veil.a ) + veil.rgb, a * matched );
}

// Shares VS_IN + the world input layout with VSMain; NORMAL is simply not read. This ONE blob feeds both
// the blended color PSO and the depth-fill PSO that follows it — same rule as the water Z-prepass: a
// depth-read-only color pass must share the VS *blob* with the pass that wrote that depth, or the two
// disagree by an ULP on coplanar surfaces and shimmer.
VST_OUT VSTransparent( VS_ENTRY_IN e )
{
    const VS_IN i = FetchWorldVertex( e );
    VST_OUT o;
    const float3 wpos = i.pos + WorldWaveOffset( i.pos, i.vid, MatDiffuseIndex, false );   // already world-space
    o.clip = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv = i.uv;
    o.col = i.col;
    o.wpos = wpos;
    return o;
}

float4 PSTransparent( VST_OUT i ) : SV_TARGET
{
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    float4 c = difTex.Sample( smp, i.uv );
    // Gothic's vertex color is a BGRA DWORD read through an R8G8B8A8 view — recover RGBA (CLAUDE.md).
    // (D3D11's PS_Simple multiplies it unswizzled, i.e. with R/B transposed; that is a latent bug there,
    // not something to reproduce.)
    c *= i.col.bgra;
    c *= TextureFactor;

    // The scene target is linear HDR on D3D12, so the sampled sRGB texel has to be linearized like every
    // other albedo read; the alpha rides through untouched for the blend.
    return float4( FinishTransparentColor( TransparencyFrameIndex, FogMode, i.clip.xy, i.wpos,
        c.rgb, SrgbToLinear( c.rgb ), c.a ), c.a );
}

// --- Env-map overlay stage (ZenGin zRenderManager.cpp:671-712, D3D11: PS_EnvMap.hlsl) ----------------
// ZenGin does not fold env mapping into the base surface: it appends an EXTRA stage to the same zCShader,
// drawn immediately after the base pass over the same geometry with rgbGen IDENTITY (the env texture
// alone, unlit) and alphaGen FACTOR (alpha = env-map strength scaled by the sky fog color's luma, which
// the CPU computes and passes in TextureFactor.a). That is what gives ice its sheen while the base pass
// keeps the material's own thickness.
//
// Divergence shared with D3D11's PS_EnvMap: ZenGin sphere-maps zFlare1.tga by the CAMERA-space reflection
// vector, which swims with the camera; we sample the reflect_cube.dds the water pass already loads, by the
// WORLD-space reflection vector. Needs the world normal, so this gets its own VS.
struct VSTE_OUT { float4 clip : SV_POSITION; float3 wpos : TEXCOORD0; float3 wnrm : TEXCOORD1; float2 uv : TEXCOORD2;
                  nointerpolation float3 viewX : TEXCOORD3; nointerpolation float3 viewY : TEXCOORD4; };

VSTE_OUT VSTransparentEnv( VS_ENTRY_IN e )
{
    const VS_IN i = FetchWorldVertex( e );
    VSTE_OUT o;
    const float3 wpos = i.pos + WorldWaveOffset( i.pos, i.vid, MatDiffuseIndex, false );   // already world-space
    o.clip = mul( float4( wpos, 1.0 ), ViewProj );
    o.wpos = wpos;
    o.wnrm = DecodeOctNormal( i.nrm );       // already world-space
    o.uv = i.uv;
    // The camera's axes out of ViewProj: clip.w is the view depth, clip.x and .y the scaled axes plus the jitter times it
    const float3 fwd = normalize( float3( ViewProj._14, ViewProj._24, ViewProj._34 ) );
    const float3 x = float3( ViewProj._11, ViewProj._21, ViewProj._31 ), y = float3( ViewProj._12, ViewProj._22, ViewProj._32 );
    o.viewX = normalize( x - fwd * dot( x, fwd ) );
    o.viewY = normalize( y - fwd * dot( y, fwd ) );
    return o;
}

float4 PSTransparentEnv( VSTE_OUT i ) : SV_TARGET
{
    [branch] if ( EnvReflect == 1 && TransparencyFrameIndex != 0xFFFFFFFF )
    {
        // Replaces ZenGin's sheen: the scene and sky mirrored, weighted by Fresnel instead of the stage alpha. The ice
        // texture's luminance bumps the surface, so the reflection wavers like uneven ice. EnvReflect is uniform.
        Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
        const float3 ice = SrgbToLinear( difTex.Sample( smp, TexAniUv( i.uv, MatDiffuseIndex ) ).rgb );
        const float3 N = TReflBumpNormal( normalize( i.wnrm ), i.wpos, dot( ice, float3( 0.2126, 0.7152, 0.0722 ) ) * TREFL_BUMP );
        const float4 r = TransparentReflection( TransparencyFrameIndex, i.wpos, N, ice, i.clip.xy, EnvCubeIndex, smp, smpAoClamp );   // s1: linear clamp on this root sig
        return float4( FinishTransparentColor( TransparencyFrameIndex, FogMode, i.clip.xy, i.wpos, r.rgb, r.rgb, r.a ), r.a );
    }
    if ( EnvCubeIndex == 0xFFFFFFFF ) discard;

    float3 eye = normalize( i.wpos - EnvCamPosWS );
    float3 r = normalize( reflect( eye, normalize( i.wnrm ) ) );

    float3 env;
    float alpha = TextureFactor.a;
    [branch] if ( EnvReflect >= 2 )
    {
        Texture2D envTex2D = GD_HEAP( EnvCubeIndex );
        const float4 e = envTex2D.Sample( smp, EnvReflect == 3 ? ZenGinWaterEnvUv( r )
            : ZenGinEnvUv( mul( float3x3( i.viewX, i.viewY, cross( i.viewX, i.viewY ) ), r ) ) );
        env = e.rgb;
        alpha *= e.a;
    }
    else
    {
        TextureCube envTex = GD_HEAP( EnvCubeIndex );
        env = envTex.Sample( smp, r ).rgb;
    }

    // rgbGen IDENTITY: emitted unlit and unmodulated, only the alpha is driven. The scene target is linear
    // HDR here, so the sRGB cube texel is linearized like every other albedo read (same rule PSTransparent
    // follows above).
    return float4( FinishTransparentColor( TransparencyFrameIndex, FogMode, i.clip.xy, i.wpos,
        env, SrgbToLinear( env ), alpha ), alpha );
}

// --- MT_WaterfallFoam (D3D11: PS_WaterfallFoam.hlsl) -------------------------------------------------
// Foam sheets over waterfalls. The FF texture factor is not read (D3D11's shader
// samples the texture and applies its own day/night tint and the vertex light) — ported line for line.
float4 PSTransparentFoam( VST_OUT i ) : SV_TARGET
{
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    float4 colour = difTex.Sample( smp, i.uv );

    // darken / lighten foam based on the day / night cycle
    float colourRGB = clamp( SunHeight + 0.2, 0.1, 0.6 );
    // SunHeight is a root-constant scalar (uniform for the whole draw), not per-pixel data.
    [branch]
    if ( SunHeight <= 0.08 ) {
        colour *= float4( colourRGB, colourRGB, colourRGB + 0.1, 0.80 );   // add blue tint at night
    } else {
        colour *= float4( colourRGB, colourRGB, colourRGB, 0.80 );
    }
    colour.rgb *= i.col.bgr;   // compiled light of an indoor world, white elsewhere (WorldConverter)
    return float4( FinishTransparentColor( TransparencyFrameIndex, FogMode, i.clip.xy, i.wpos,
        colour.rgb, SrgbToLinear( colour.rgb ), colour.a ), colour.a );
}

// --- MT_Portal (D3D11: PS_PortalDiffuse.hlsl, VS_Ex.hlsl's vViewPosition) ----------------------------
// Gothic 1's forest portals: a texture sheet that fades in with distance and darkens with the sun. Gated
// on RendererSettings.DrawG1ForestPortals, same as D3D11. Needs the VIEW-space position, so it gets its
// own VS; everything else in the pass shares VSTransparent.
struct VSTP_OUT { float4 clip : SV_POSITION; float2 uv : TEXCOORD0; float3 vpos : TEXCOORD1; float3 wpos : TEXCOORD2; };

VSTP_OUT VSTransparentPortal( VS_ENTRY_IN e )
{
    const VS_IN i = FetchWorldVertex( e );
    VSTP_OUT o;
    o.clip = mul( float4( i.pos, 1.0 ), ViewProj );
    o.uv = i.uv;
    // D3D11's VS_Ex sets vViewPosition = mul(float4(positionWorld,1), M_View); world verts are already
    // world-space here, so this is the same value.
    o.vpos = mul( float4( i.pos, 1.0 ), TransparencyView ).xyz;
    o.wpos = i.pos;
    return o;
}

float4 PSTransparentPortal( VSTP_OUT i ) : SV_TARGET
{
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    // Ported verbatim from PS_PortalDiffuse, INCLUDING its dimensional oddity: D3D11 writes
    // `distance(Input.vViewPosition, Input.vPosition)`, where vPosition is SV_POSITION — i.e. it measures
    // a view-space position against a PIXEL coordinate (HLSL silently truncates the float4 to float3).
    // That is what produces the fade the game actually ships, so it is reproduced rather than "fixed";
    // the explicit float3() below is only there because DXC warns on the implicit truncation.
    // (clip.z differs from D3D11's by the reversed-Z flip, but it is a 0..1 term inside a magnitude of
    // thousands — far below the fade's 1000-unit ramp.)
    float distFromCamera = distance( i.vpos, float3( i.clip.xy, i.clip.z ) );

    // correct issue with transparency of forest portals for certain camera angles
    if ( i.vpos.x > 0 ) { distFromCamera = mad( i.vpos.x, saturate(i.vpos.x / 9000), distFromCamera ); }

    // start / end distances for fading
    float startFade = 6500.0;
    float completeFade = 5500.0;

    // how much to fade the object by
    float percentageFade = saturate(( distFromCamera - completeFade ) / ( startFade - completeFade ));

    // darken the portals depending on where the sun is in the sky
    float darknessFactor = 4.0;
    // SunHeight is a root-constant scalar (uniform for the whole draw), not per-pixel data.
    [branch]
    if ( SunHeight <= 0.05 ) { darknessFactor += ( 1 - SunHeight ) * 6; }
    else                     { darknessFactor = 7.5 - ( 1 + SunHeight ) * 3; }

    // sample the texture we want to fade out and apply relevant darkness factor for day / night cycle
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    float4 color = difTex.Sample( smp, i.uv ) / darknessFactor;

    return float4( FinishTransparentColor( TransparencyFrameIndex, FogMode, i.clip.xy, i.wpos,
        color.rgb, SrgbToLinear( color.rgb ), percentageFade ), percentageFade );
}
