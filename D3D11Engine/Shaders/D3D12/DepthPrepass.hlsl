// Root constants: include/RootLayout_World.hlsli declares them for the World root signature (lists below + shared ones).
#ifndef WORLD_CMD_STREAM   // with it the material comes from the instance stream (include/WorldCmdStream.hlsl)
#define WORLD_FIELDS_MATERIAL( F, S ) F( S, uint, _matN ) F( S, uint, _matO ) F( S, uint, MatDiffuseIndex ) F( S, float, _matStrength ) F( S, uint, MatDrawKey )
#endif
#include "include/RootLayout_World.hlsli"
#include "include/WorldCmdStream.hlsl"
WORLD_CBUFFER( VIEWPROJ, WorldCB )   // default column-major packing (see world shader)
Texture2D    tx  : register(t0);                          // CSM shadow caster (PSShadowClip) still binds diffuse here
GD_MATERIAL_SAMPLER( smp );
// b6 material indices (ExecuteIndirect, P2.11): the world depth prepass (PSClip) samples its diffuse bindless so
// it can be driven by ExecuteIndirect like the color pass. Only MatDiffuseIndex (DWORD 2) is read here; the
// normal/ORM slots share the layout with the world color shader's MaterialCB so ONE command signature drives both.
#ifndef WORLD_CMD_STREAM
WORLD_CBUFFER( MATERIAL, MaterialCB )   // { _matN, _matO, MatDiffuseIndex, _matStrength, MatDrawKey }
#endif
#include "include/MaterialFx.hlsl"
#include "include/MsaaCoverage.hlsl"
#include "include/MotionVectors.hlsl"
#include "include/WorldTessCB.hlsl"
#include "include/MaterialMaps.hlsl"
#include "include/HeightShading.hlsl"

// Packed tangent decode, same as World.hlsl's DecodeTangent (the POM frame must match the lit pass)
float4 DecodeTangent( float4 packed )
{
    float3 t = packed.xyz * 2.0 - 1.0;
    float sign = packed.w > 0.5 ? 1.0 : -1.0;
    return float4( normalize( t ), sign );
}

// World mesh: single stream, packed 36-byte ExVertexStructGPU. Only Position (@0) + TexCoord0 (@20) are
// fetched here; the normal/tangent/uv2/color fields are not needed for a depth+alpha-clip pass.
struct VS_IN  { float3 pos : POSITION; float2 uv : TEXCOORD0; uint vid : SV_VertexID; };   // vid: the world mesh is drawn at base vertex 0
// Vertex pulling: the VS entry points take only the vertex id and read the same fields from the world VB.
#include "include/WorldVertexPull.hlsl"
#include "include/WorldTessStream.hlsl"
struct VS_ENTRY_IN { uint vid : SV_VertexID; WORLD_CMD_IN };
VS_IN FetchWorldVertex( VS_ENTRY_IN e )
{
    const WorldRawVertex v = LoadWorldRaw( e.vid );
    VS_IN i;
    i.pos = v.pos; i.uv = v.uv; i.vid = e.vid;
    return i;
}
// precise: see World.hlsl VS_OUT. wpos/wnrm/wtan/pom feed PomResolve (PSClip) and match World.hlsl's VS_OUT; PSShadowClip ignores them.
struct VS_OUT { GD_INVARIANT precise float4 clip : SV_POSITION; precise float2 uv : TEXCOORD0; precise float3 wpos : TEXCOORD1; precise float3 wnrm : TEXCOORD2; precise float4 wtan : TEXCOORD3; precise float4 pom : TEXCOORD4; WORLD_CMD_VARYING };

VS_OUT WorldDepthVS( VS_ENTRY_IN e, bool pom )
{
    WORLD_CMD_VS_LOAD( e );
    const VS_IN i = FetchWorldVertex( e );
    VS_OUT o;
    WORLD_CMD_VS_STORE( o );
    // World verts are already world-space (identity world); waves match World.hlsl's VSMain
    const float3 wpos = i.pos + WorldWaveOffset( i.pos, i.vid, MatDiffuseIndex, false );
    o.clip = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv   = i.uv;
    o.wpos = wpos;
    o.wnrm = 0.0; o.wtan = 0.0; o.pom = 0.0;   // no POM for shadow casters
    if ( pom ) {
        const WorldRawVertex v = LoadWorldRaw( e.vid );
        o.wnrm = DecodeOctNormalMV( v.nrm );
        o.wtan = DecodeTangent( v.tan );
        o.pom  = LoadWorldPom( e.vid );
    }
    return o;
}

VS_OUT VSWorld( VS_ENTRY_IN e ) { return WorldDepthVS( e, true ); }
// CSM/rain world casters: same clip, none of the POM loads (PSShadowClip doesn't read them)
VS_OUT VSWorldCaster( VS_ENTRY_IN e ) { return WorldDepthVS( e, false ); }

float4 PSClip( VS_OUT i MSAA_COVERAGE_OUT ) : SV_TARGET
{
    WORLD_CMD_PS_LOAD( i );
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    const SurfGrad g = SurfGradFromQuad( i.uv, i.wpos );   // of the original uv: POM shifts it per pixel
    i.uv = PomResolve( MaterialHeightSlot( MatDiffuseIndex ), i.uv, g, i.wpos, i.wnrm, i.wtan, i.pom );   // same call as World.hlsl ShadeWorld
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );   // bindless diffuse (ExecuteIndirect, P2.11)
    float4 t = difTex.SampleGrad( smp, i.uv, g.uvDx, g.uvDy );
    ALPHA_TEST( t.a - 0.5 );    // same cutout as the opaque world PS so gaps don't lay down depth
    return float4( 0, 0, 0, 1 );   // discarded: the PSO's color write mask is 0 (depth-only pass)
}

// Shadow caster (P2.9c): void PS (no SV_Target) so the depth-only shadow PSO binds NO render target without a
// validation warning. Only alpha-clips foliage/fence cutouts so their gaps don't cast solid shadows.
SamplerState smpShadowClip : register( s3 );   // trilinear: anisotropic taps only cost on casters steep to the sun
void PSShadowClip( VS_OUT i )
{
    WORLD_CMD_PS_LOAD( i );
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    clip( difTex.Sample( smpShadowClip, i.uv ).a - 0.5 );
}

// Fills the part of a cascade behind one receiver edge at depth 0, so no caster is rasterized there.
// ViewProj places the quad ( -1..1, 0..1 ).
float4 VSReceiverMask( uint vid : SV_VertexID ) : SV_POSITION
{
    return mul( float4( ( vid & 1u ) ? 1.0 : -1.0, ( vid & 2u ) ? 1.0 : 0.0, 0.0, 1.0 ), ViewProj );
}

// --- G-buffer prepass variant: depth + motion vectors + normals ---
// Separate entry points rather than an extension of VSWorld/PSClip above, because those two blobs are ALSO what
// the CSM cascade world caster is built from (D3D12ShadowMap), and that PSO binds no render targets and does not
// bind b5 — emitting velocity/normal from the shared VS would leave its MotionCB root parameter undefined.
//
// World-mesh vertices are already world-space and static except for material waves, so the velocity is camera
// motion plus the wave's frame-to-frame step, and it is EXACT (not the depth-reprojection approximation that
// FillCameraVelocity falls back to for pixels no prepass draw covered). The packed normal at offset 12 is
// already octahedral world-space, but it is decoded per-vertex and re-encoded per-pixel here (NOT passed
// through raw): interpolating the raw encoded pair across a triangle is only valid when its vertices share
// the same octahedron hemisphere, and a large flat wall's few huge triangles can straddle that fold,
// producing solid-black garbage. Decoding to a real float3 and interpolating that avoids the discontinuity.
struct VS_GBUF_IN  { float3 pos : POSITION; float2 nrm : NORMAL; float2 uv : TEXCOORD0; uint vid : SV_VertexID; };
struct VS_GBUF_OUT
{
    GD_INVARIANT precise float4 clip : SV_POSITION;   // see World.hlsl VS_OUT
    precise float2 uv       : TEXCOORD0;
    precise float3 wnrm     : TEXCOORD1;   // decoded world-space normal, interpolated as a plain vector
    float4 currClip : TEXCOORD2;
    float4 prevClip : TEXCOORD3;
    precise float3 wpos     : TEXCOORD4;   // POM inputs, see VS_OUT
    precise float4 wtan     : TEXCOORD5;
    precise float4 pom      : TEXCOORD6;
    WORLD_CMD_VARYING
};

typedef VS_ENTRY_IN VS_GBUF_ENTRY_IN;
VS_GBUF_IN FetchWorldGBufVertex( VS_GBUF_ENTRY_IN e )
{
    const WorldRawVertex v = LoadWorldRaw( e.vid );
    VS_GBUF_IN i;
    i.pos = v.pos; i.nrm = v.nrm; i.uv = v.uv; i.vid = e.vid;
    return i;
}

VS_GBUF_OUT VSWorldGBuf( VS_GBUF_ENTRY_IN e )
{
    WORLD_CMD_VS_LOAD( e );
    const VS_GBUF_IN i = FetchWorldGBufVertex( e );
    VS_GBUF_OUT o;
    WORLD_CMD_VS_STORE( o );
    const float3 wpos = i.pos + WorldWaveOffset( i.pos, i.vid, MatDiffuseIndex, false );
    o.clip     = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv       = i.uv;
    o.wnrm     = DecodeOctNormalMV( i.nrm );
#ifdef GBUF_NO_VELOCITY
    o.currClip = 0.0; o.prevClip = 0.0;
#else
    const float3 prevPos = i.pos + WorldWaveOffset( i.pos, i.vid, MatDiffuseIndex, true );   // only waves move
    o.currClip = mul( float4( wpos, 1.0 ), UnjitteredViewProj );
    o.prevClip = mul( float4( prevPos, 1.0 ), PrevViewProj );
#endif
    o.wpos     = wpos;
    o.wtan     = DecodeTangent( LoadWorldRaw( e.vid ).tan );
    o.pom      = LoadWorldPom( e.vid );
    return o;
}

// Tessellated main-view prepass: the HS blob comes from World.hlsl (same WorldTessCP), position from the shared WorldTessPosition.
#include "include/WorldTess.hlsl"

[domain( "tri" )]
VS_OUT DSWorldDepth( WorldTessPatch t, float3 bary : SV_DomainLocation, const OutputPatch<WorldTessCP, 3> p )
{
    WORLD_CMD_DS_LOAD( p[0] );
    const float3 rest = WorldTessPosition( p, t, bary );
    const float3 wpos = rest + WorldTessWaveOffset( rest, uint3( p[0].waveSrc, p[1].waveSrc, p[2].waveSrc ), bary, p[0].mat, false );
    VS_OUT o;
    WORLD_CMD_VS_STORE( o );
    o.clip = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv = p[0].uv * bary.x + p[1].uv * bary.y + p[2].uv * bary.z;
    o.wpos = wpos;
    o.wnrm = WorldTessInterpNormal( p, bary );
    o.wtan = WorldTessInterpTangent( p, bary );
    o.pom = WorldTessInterpPom( p, bary );
    return o;
}

[domain( "tri" )]
VS_GBUF_OUT DSWorldGBuf( WorldTessPatch t, float3 bary : SV_DomainLocation, const OutputPatch<WorldTessCP, 3> p )
{
    WORLD_CMD_DS_LOAD( p[0] );
    const float3 rest = WorldTessPosition( p, t, bary );
    const float3 wpos = rest + WorldTessWaveOffset( rest, uint3( p[0].waveSrc, p[1].waveSrc, p[2].waveSrc ), bary, p[0].mat, false );
    VS_GBUF_OUT o;
    WORLD_CMD_VS_STORE( o );
    o.clip     = mul( float4( wpos, 1.0 ), ViewProj );
    o.uv       = p[0].uv * bary.x + p[1].uv * bary.y + p[2].uv * bary.z;
    o.wnrm     = WorldTessInterpNormal( p, bary );
#ifdef GBUF_NO_VELOCITY
    o.currClip = 0.0; o.prevClip = 0.0;
#else
    const float3 prevPos = rest + WorldTessWaveOffset( rest, uint3( p[0].waveSrc, p[1].waveSrc, p[2].waveSrc ), bary, p[0].mat, true );
    o.currClip = mul( float4( wpos, 1.0 ), UnjitteredViewProj );
    o.prevClip = mul( float4( prevPos, 1.0 ), PrevViewProj );
#endif
    o.wpos     = wpos;
    o.wtan     = WorldTessInterpTangent( p, bary );
    o.pom      = WorldTessInterpPom( p, bary );
    return o;
}

GBUF_OUT PSClipGBuf( VS_GBUF_OUT i, uint prim : SV_PrimitiveID MSAA_COVERAGE_OUT )
{
    WORLD_CMD_PS_LOAD( i );
    i.uv = TexAniUv( i.uv, MatDiffuseIndex );
    const SurfGrad g = SurfGradFromQuad( i.uv, i.wpos );
    i.uv = PomResolve( MaterialHeightSlot( MatDiffuseIndex ), i.uv, g, i.wpos, i.wnrm, i.wtan, i.pom );
    Texture2D difTex = GD_HEAP( DiffuseSlot( MatDiffuseIndex ) );
    ALPHA_TEST( difTex.SampleGrad( smp, i.uv, g.uvDx, g.uvDy ).a - 0.5 );   // identical cutout to PSClip — same depth, same coverage
    return MakeGBufOut( i.currClip, i.prevClip, i.wnrm, VisPack( MatDrawKey, prim ) );
}

// Opaque materials (the command list's opaque prefix): no cutout, so no diffuse fetch, no POM march and no clip.
// Without a discard the depth test and write stay early, which PSClipGBuf's clip() takes away from every
// world pixel. Same interpolants as PSClipGBuf so both pair with VSWorldGBuf / DSWorldGBuf.
[earlydepthstencil]
GBUF_OUT PSOpaqueGBuf( VS_GBUF_OUT i, uint prim : SV_PrimitiveID )
{
    WORLD_CMD_PS_LOAD( i );
    return MakeGBufOut( i.currClip, i.prevClip, i.wnrm, VisPack( MatDrawKey, prim ) );
}
