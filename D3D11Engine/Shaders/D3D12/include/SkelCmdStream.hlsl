// SKEL_CMD_STREAM (VERTEX_PULL only): a skeletal indirect draw's per-draw data comes from its own SkeletalDrawCommand
// instead of the b10 / b6 root constants (AMD's D3D12 ExecuteIndirect runs slowly with those, see include/WorldCmdStream.hlsl).
// The command buffer is bound as vertex slot 2 with one element per instance (InstanceDataStepRate 1), so instance i of a
// draw reads the command at StartInstanceLocation + i. A one-instance draw points at its own command; an instanced draw
// over a run of commands that share their indices (skinned instancing) gives every instance its own row, VertexBase,
// draw key and materials. The posed vertices come from SV_VertexID + SkelVertexBase (instanced draws use
// BaseVertexLocation 0), so nothing else reads the instance index. Without SKEL_CMD_STREAM the macros are empty.
#ifndef D3D12_SKELCMDSTREAM_HLSL
#define D3D12_SKELCMDSTREAM_HLSL

#ifdef SKEL_CMD_STREAM
static uint SkelInstanceRow;
static uint SkelVertexBase;
static uint SkelDrawKey;
static uint MatNormalIndex;
static uint MatOrmIndex;
static uint MatDiffuseIndex;
// SkeletalDrawCommand: { instance row, VertexBase, draw key } @0, { normal, orm, diffuse } @12.
#define SKEL_CMD_IN uint3 scmd0 : SKELCMD0; uint3 scmd1 : SKELCMD1;
#define SKEL_CMD_VARYING nointerpolation uint scmd : SKELCMDV;   // MatDiffuseIndex
#define SKEL_CMD_VS_LOAD( e ) SkelInstanceRow = e.scmd0.x; SkelVertexBase = e.scmd0.y; SkelDrawKey = e.scmd0.z; \
    MatNormalIndex = e.scmd1.x; MatOrmIndex = e.scmd1.y; MatDiffuseIndex = e.scmd1.z
#define SKEL_CMD_VS_STORE( o ) o.scmd = MatDiffuseIndex
#define SKEL_CMD_PS_LOAD( i ) MatDiffuseIndex = i.scmd
// The lit pass (VSMain -> PSMain) hands the whole material to the pixel shader.
#define SKEL_CMD_LIT_VARYING nointerpolation uint3 smat : SKELMATV;   // normal, orm, diffuse
#define SKEL_CMD_LIT_VS_STORE( o ) o.smat = uint3( MatNormalIndex, MatOrmIndex, MatDiffuseIndex )
#define SKEL_CMD_LIT_PS_LOAD( i ) MatNormalIndex = i.smat.x; MatOrmIndex = i.smat.y; MatDiffuseIndex = i.smat.z
#else
#define SKEL_CMD_IN
#define SKEL_CMD_VARYING
#define SKEL_CMD_VS_LOAD( e )
#define SKEL_CMD_VS_STORE( o )
#define SKEL_CMD_PS_LOAD( i )
#define SKEL_CMD_LIT_VARYING
#define SKEL_CMD_LIT_VS_STORE( o )
#define SKEL_CMD_LIT_PS_LOAD( i )
#endif

#endif // D3D12_SKELCMDSTREAM_HLSL
