// VOB_CMD_STREAM (VERTEX_PULL only): an indirect VOB draw's per-draw data comes from its own VobDrawCommand instead of
// the b6 / b4[4..5] / b10 root constants (which AMD's D3D12 ExecuteIndirect runs slowly with, see include/WorldCmdStream.hlsl).
// The command's StartInstanceLocation is its index in the command buffer, which is bound as vertex slot 2 with one element
// per draw (InstanceDataStepRate UINT_MAX: every instance reads the element at StartInstanceLocation). The pulled VS walks
// its instances from InstanceBase, so StartInstanceLocation is free for this. Without VOB_CMD_STREAM the macros are empty.
// Why this and not root constants or a DrawID constant: the DECIDED note in include/WorldCmdStream.hlsl.
#ifndef D3D12_VOBCMDSTREAM_HLSL
#define D3D12_VOBCMDSTREAM_HLSL

#ifdef VOB_CMD_STREAM
static uint MatNormalIndex;
static uint MatOrmIndex;
static uint MatDiffuseIndex;
static float MatAlpha;
static uint MatDrawKey;
static float WindMinHeight;
static float WindMaxHeight;
static uint VobVertexBase;
static uint VobInstanceBase;
// VobDrawCommand: { normal, orm, diffuse, alpha } @0, { draw key, wind min, wind max, VertexBase } @16, InstanceBase @32.
#define VOB_CMD_IN uint4 vcmd0 : VOBCMD0; uint4 vcmd1 : VOBCMD1; uint vcmd2 : VOBCMD2;
#define VOB_CMD_VARYING nointerpolation uint2 vcmd : VOBCMDV;   // MatDiffuseIndex, MatDrawKey
#define VOB_CMD_VS_LOAD( e ) MatNormalIndex = e.vcmd0.x; MatOrmIndex = e.vcmd0.y; MatDiffuseIndex = e.vcmd0.z; \
    MatAlpha = asfloat( e.vcmd0.w ); MatDrawKey = e.vcmd1.x; WindMinHeight = asfloat( e.vcmd1.y ); \
    WindMaxHeight = asfloat( e.vcmd1.z ); VobVertexBase = e.vcmd1.w; VobInstanceBase = e.vcmd2
#define VOB_CMD_VS_STORE( o ) o.vcmd = uint2( MatDiffuseIndex, MatDrawKey )
#define VOB_CMD_PS_LOAD( i ) MatDiffuseIndex = i.vcmd.x; MatDrawKey = i.vcmd.y
// The lit pass (VSMain / VSMainAttach -> PSMainBindless) hands the whole material to the pixel shader.
#define VOB_CMD_LIT_VARYING nointerpolation uint4 vmat : VOBMATV;   // normal, orm, diffuse, alpha bits
#define VOB_CMD_LIT_VS_STORE( o ) o.vmat = uint4( MatNormalIndex, MatOrmIndex, MatDiffuseIndex, asuint( MatAlpha ) )
#define VOB_CMD_LIT_PS_LOAD( i ) MatNormalIndex = i.vmat.x; MatOrmIndex = i.vmat.y; MatDiffuseIndex = i.vmat.z; MatAlpha = asfloat( i.vmat.w )
#else
#define VOB_CMD_IN
#define VOB_CMD_VARYING
#define VOB_CMD_VS_LOAD( e )
#define VOB_CMD_VS_STORE( o )
#define VOB_CMD_PS_LOAD( i )
#define VOB_CMD_LIT_VARYING
#define VOB_CMD_LIT_VS_STORE( o )
#define VOB_CMD_LIT_PS_LOAD( i )
#endif

#endif // D3D12_VOBCMDSTREAM_HLSL
