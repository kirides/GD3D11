// WORLD_CMD_STREAM (VERTEX_PULL only): an indirect world draw's material comes from its own WorldDrawCommand,
// fetched by the input assembler as a per-instance stream (slot 1 = the command buffer, stride 40), because the
// command's StartInstanceLocation is its index in that buffer. The draw then needs no per-draw root constants,
// which AMD's D3D12 ExecuteIndirect runs much slower with. The VS loads the fields into statics named like the b6
// MaterialCB members and forwards what the pixel shaders read as a flat varying.
// Without WORLD_CMD_STREAM every macro is empty and the material stays the b6 root constants.
//
// DECIDED (2026-12-07), don't revisit without new measurements: per-draw data for ExecuteIndirect goes through an
// instance-stepped vertex stream named by StartInstanceLocation, with a DRAW_INDEXED-only command signature. That is
// the fastest path measured here, ahead of the usual alternatives:
//   - root constants in the command signature (b6/b4/b10): AMD D3D12 pays per constant ARGUMENT, not per byte.
//     Gothic2NB city VOB prepass, RX 7900 XTX, 2560x1440: 3 constant args 0.74 ms, 1 arg 0.44 ms, none 0.23 ms;
//     world prepass 0.32 -> 0.10 ms (NB), 0.19 -> 0.04 ms (GOG market) once the stream replaced b6.
//   - "one DrawID root constant + a StructuredBuffer": still one constant argument per draw, so still the slow path.
//   - SV_StartInstanceLocation (SM 6.8): would also work, but needs SM 6.8 drivers; the stream works on every GPU.
//   - SV_InstanceID alone: excludes StartInstanceLocation on D3D12 (vertex-pull self-test), so it can't name the draw.
// The root signature stays static across the whole ExecuteIndirect, the input assembler fetches the per-draw words,
// and the max count is not a cost (-GPUEXPMAXCOUNT changed nothing). If the per-draw payload grows, keep the stream
// and put a single index into it that points at a frame-wide buffer, rather than adding root constants back.
// Tools: -GPUTIMERS, -GPUNOWORLDSTREAM (A/B), -GPUEXPNOCONST / -GPUEXPVOBB10 / -GPUEXPVOBNOCONST (timing only).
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
#define WORLD_CMD_VS_LOAD( e ) MatNormalIndex = e.cmdMat.x; MatOrmIndex = e.cmdMat.y; MatDiffuseIndex = e.cmdMat.z; \
                               MatNormalStrength = asfloat( e.cmdMat.w ); MatDrawKey = e.cmdKey
#ifdef WORLD_CMD_FULL   // the lit world pass (World.hlsl): its pixel shaders read every material field
#define WORLD_CMD_VARYING nointerpolation uint4 cmdMat : WORLDCMDV; nointerpolation uint cmdKey : WORLDCMDK;
#define WORLD_CMD_VS_STORE( o ) o.cmdMat = uint4( MatNormalIndex, MatOrmIndex, MatDiffuseIndex, asuint( MatNormalStrength ) ); \
                                o.cmdKey = MatDrawKey
#define WORLD_CMD_PS_LOAD( i ) MatNormalIndex = i.cmdMat.x; MatOrmIndex = i.cmdMat.y; MatDiffuseIndex = i.cmdMat.z; \
                               MatNormalStrength = asfloat( i.cmdMat.w ); MatDrawKey = i.cmdKey
#else   // the prepasses read only the diffuse and the draw key
#define WORLD_CMD_VARYING nointerpolation uint2 cmd : WORLDCMDV;   // MatDiffuseIndex, MatDrawKey
#define WORLD_CMD_VS_STORE( o ) o.cmd = uint2( MatDiffuseIndex, MatDrawKey )
#define WORLD_CMD_PS_LOAD( i ) MatDiffuseIndex = i.cmd.x; MatDrawKey = i.cmd.y
#endif
// Tessellation: the control points carry the whole command (VS -> HS -> DS); the DS reloads it from p[0].
#define WORLD_CMD_CP nointerpolation uint4 cmdMat : WORLDCMDCP0; nointerpolation uint cmdKey : WORLDCMDCP1;
#define WORLD_CMD_CP_STORE( o ) o.cmdMat = uint4( MatNormalIndex, MatOrmIndex, MatDiffuseIndex, asuint( MatNormalStrength ) ); \
                                o.cmdKey = MatDrawKey
#define WORLD_CMD_DS_LOAD( cp ) WORLD_CMD_VS_LOAD( cp )
#else
#define WORLD_CMD_IN
#define WORLD_CMD_VARYING
#define WORLD_CMD_VS_LOAD( e )
#define WORLD_CMD_VS_STORE( o )
#define WORLD_CMD_PS_LOAD( i )
#define WORLD_CMD_CP
#define WORLD_CMD_CP_STORE( o )
#define WORLD_CMD_DS_LOAD( cp )
#endif

#endif // D3D12_WORLDCMDSTREAM_HLSL
