// WORLD_CMD_STREAM (VERTEX_PULL only): an indirect world draw's material comes from its own WorldDrawCommand,
// fetched by the input assembler as a per-instance stream (slot 1 = the command buffer, stride 40), because the
// command's StartInstanceLocation is its index in that buffer. The draw then needs no per-draw root constants,
// which AMD's D3D12 ExecuteIndirect runs much slower with. The VS loads the fields into statics named like the b6
// MaterialCB members and forwards what the pixel shaders read as a flat varying.
// Without WORLD_CMD_STREAM every macro is empty and the material stays the b6 root constants.
#ifndef D3D12_WORLDCMDSTREAM_HLSL
#define D3D12_WORLDCMDSTREAM_HLSL

#ifdef WORLD_CMD_STREAM
static uint MatNormalIndex;
static uint MatOrmIndex;
static uint MatDiffuseIndex;
static float MatNormalStrength;
static uint MatDrawKey;
// WorldDrawCommand { MatNormalIndex, MatOrmIndex, MatDiffuseIndex, MatNormalStrength } @0, DrawKey @16.
#define WORLD_CMD_IN uint4 cmdMat : WORLDCMD0; uint cmdKey : WORLDCMD1;
#define WORLD_CMD_VARYING nointerpolation uint2 cmd : WORLDCMDV;   // MatDiffuseIndex, MatDrawKey
#define WORLD_CMD_VS_LOAD( e ) MatNormalIndex = e.cmdMat.x; MatOrmIndex = e.cmdMat.y; MatDiffuseIndex = e.cmdMat.z; \
                               MatNormalStrength = asfloat( e.cmdMat.w ); MatDrawKey = e.cmdKey
#define WORLD_CMD_VS_STORE( o ) o.cmd = uint2( MatDiffuseIndex, MatDrawKey )
#define WORLD_CMD_PS_LOAD( i ) MatDiffuseIndex = i.cmd.x; MatDrawKey = i.cmd.y
#else
#define WORLD_CMD_IN
#define WORLD_CMD_VARYING
#define WORLD_CMD_VS_LOAD( e )
#define WORLD_CMD_VS_STORE( o )
#define WORLD_CMD_PS_LOAD( i )
#endif

#endif // D3D12_WORLDCMDSTREAM_HLSL
