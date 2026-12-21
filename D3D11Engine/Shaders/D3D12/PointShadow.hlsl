// Per light and tier (512 B): the 6 face view-projs (90-deg perspective, near 15, far range*2), and the clip-space
// transform of each face onto its tile of the atlas page the draws are bound to.
cbuffer CubeCB : register(b0) {
    float4x4 PCR_ViewProj[6];
    float4   PCR_Tile[6];   // xy scale, zw offset: tile clip = face clip.xy * xy + face clip.w * zw
};
// Root constants: include/RootLayout_PointShadow.hlsli pushes the per-draw blocks (CasterCB, VobDrawCB).
#include "include/RootLayout_PointShadow.hlsli"
GD_SLOT_CBUFFER( PSHADOW, CASTER, CasterCB )   // per draw: { DiffuseIndex }, the bindless diffuse SRV-heap slot
#include "include/MaterialFx.hlsl"
SamplerState smp : register(s0);
// CUBE_CMD_STREAM (VERTEX_PULL only): a GPU-built cube command's { DiffuseIndex, VertexBase, InstanceBase } come from the
// command itself, bound as vertex slot 1 with one element per draw (step rate UINT_MAX, the element at
// StartInstanceLocation = the command's index), instead of the b1 / b10 root constants. The draw-only signature then
// needs no per-draw constants, which Vulkan cannot take from GPU-written commands.
// See the DECIDED note in include/WorldCmdStream.hlsl.
#ifdef CUBE_CMD_STREAM
static uint DiffuseIndex;
static uint VobVertexBase;
static uint VobInstanceBase;
#define CUBE_CMD_PARAM , uint3 ccmd : CUBECMD0
#define CUBE_CMD_VARYING nointerpolation uint diffuse : CUBECMDV;
#define CUBE_CMD_VS_LOAD() DiffuseIndex = ccmd.x; VobVertexBase = ccmd.y; VobInstanceBase = ccmd.z
#define CUBE_CMD_VS_STORE( o ) o.diffuse = DiffuseIndex
#define CUBE_CMD_PS_LOAD( i ) DiffuseIndex = i.diffuse
#else
#define CUBE_CMD_PARAM
#define CUBE_CMD_VARYING
#define CUBE_CMD_VS_LOAD()
#define CUBE_CMD_VS_STORE( o )
#define CUBE_CMD_PS_LOAD( i )
#endif
struct VS_OUT { float4 clip : SV_POSITION; float4 tileClip : SV_ClipDistance0; float2 uv : TEXCOORD0; CUBE_CMD_VARYING };

// A world position into face `face` of this light's cube: the face's own clip position moved onto its atlas tile,
// clipped to the face frustum's sides, so nothing spills onto a neighbouring tile.
void CubeFaceClip( float3 wp, uint face, inout VS_OUT o )
{
    const float4 c = mul( float4( wp, 1.0 ), PCR_ViewProj[face] );
    const float4 t = PCR_Tile[face];
    o.clip = float4( c.xy * t.xy + c.w * t.zw, c.zw );
    o.tileClip = float4( c.w - c.x, c.w + c.x, c.w - c.y, c.w + c.y );
}

// World caster: one draw = 6 instances, instanceID selects the face view-proj AND its atlas tile. Also
// draws skinned meshes, which SkinVertices.hlsl has already posed in world space.
struct VS_IN  { float3 pos : POSITION; float2 uv : TEXCOORD0; uint iid : SV_InstanceID; };
VS_OUT VSCube( VS_IN i )
{
    VS_OUT o;
    CubeFaceClip( i.pos, i.iid, o );   // 90-deg perspective from the light, face = instance
    o.uv   = i.uv;
    CUBE_CMD_VS_STORE( o );
    return o;
}

// World caster pulling the world VB (VERTEX_PULLING_PLAN.md phase 1); the skinned casters keep VSCube over the posed IA stream.
#include "include/WorldVertexPull.hlsl"
VS_OUT VSCubeWorldPull( uint vid : SV_VertexID, uint iid : SV_InstanceID CUBE_CMD_PARAM )
{
    CUBE_CMD_VS_LOAD();
    float3 pos; float2 uv;
    LoadPosUv( WorldVb(), VF_PACKED36, vid, pos, uv );
    VS_IN i;
    i.pos = pos; i.uv = uv; i.iid = iid;
    return VSCube( i );
}

// VOB caster: instanceID spans (numInstances * 6). The per-instance world stream uses InstanceDataStepRate=6, so
// each real instance is fetched for 6 consecutive instanceIDs; face = iid % 6 picks the face view-proj + tile.
// iworld is row_major (applied as mul(M, v)) so element k is row k in both DXIL and SPIR-V.
struct VSVOB_IN { float3 pos : POSITION; float2 uv : TEXCOORD0; row_major float4x4 iworld : INSTANCE_WORLD_MATRIX; uint iid : SV_InstanceID; };
VS_OUT VSCubeVob( VSVOB_IN i )
{
    VS_OUT o;
    uint   face = i.iid % 6u;
    float3 wp   = mul( i.iworld, float4( i.pos, 1.0 ) ).xyz;
    CubeFaceClip( wp, face, o );
    o.uv   = i.uv;
    CUBE_CMD_VS_STORE( o );
    return o;
}

// The same pulling the arena runs of a cube bake (attachments, GPU-scene points) use: instance = InstanceBase + iid / 6.
// Both instance streams start with a VobInstanceInfo (stride 112, or 64 for the tight point/caster regions).
#include "include/VobVertexPull.hlsl"
VS_OUT VSCubeVobPull( uint vid : SV_VertexID, uint iid : SV_InstanceID CUBE_CMD_PARAM )
{
    CUBE_CMD_VS_LOAD();
    float3 pos; float2 uv;
    LoadPosUv( VobVb(), VF_EX60, VobVertexIndex( vid ), pos, uv );
    const uint face = iid % 6u;
    const VobInstance inst = LoadPulledVobInstance( iid / 6u );
    VS_OUT o;
    float3 wp = mul( inst.world, float4( pos, 1.0 ) ).xyz;
    CubeFaceClip( wp, face, o );
    o.uv   = uv;
    CUBE_CMD_VS_STORE( o );
    return o;
}

// Skinned casters pulling the {pos, uv} stream SkinVertices.hlsl posed in world space; b10.x = the posed vertex base, b9.x = the stream-table base.
#include "include/SkinnedVertexPull.hlsl"
VS_OUT VSCubeSkinnedPull( uint vid : SV_VertexID, uint iid : SV_InstanceID CUBE_CMD_PARAM )
{
    CUBE_CMD_VS_LOAD();
    float3 pos; float2 uv;
    LoadPosUv( PosedPosUvVb( WorldVbIndex ), VF_POSED, vid + VobVertexBase, pos, uv );
    VS_IN i;
    i.pos = pos; i.uv = uv; i.iid = iid;
    return VSCube( i );
}

// Depth-only (void PS, no SV_Depth) so the caster keeps early-Z / Hi-Z rejection and the PSO's hardware slope-
// scaled depth bias — the stored depth is the NATURAL hyperbolic z of the 90-deg perspective, which the sampler
// reconstructs from the dominant-axis distance (more efficient than writing linear SV_Depth). Alpha-clip cutouts.
void PSCubeClip( VS_OUT i )
{
    CUBE_CMD_PS_LOAD( i );
    i.uv = TexAniUv( i.uv, DiffuseIndex );
    Texture2D tx = GD_HEAP( DiffuseSlot( DiffuseIndex ) );
    clip( tx.Sample( smp, i.uv ).a - 0.5 );
}
