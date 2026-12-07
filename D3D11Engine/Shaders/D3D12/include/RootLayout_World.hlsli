// Root constants of the World root signature (D3D12PipelineState::CreateWorld), shared by that C++ code and the
// shaders on it: World.hlsl (opaque/quad-mark entry points), Vob.hlsl, DepthPrepass.hlsl. See include/PushLayout.hlsli.
//
// Pushed: the per-draw blocks (ExecuteIndirect tokens: material, wind / quad-mark rows, pulled VOB draw), first and
// reaching VS/PS only so device-generated commands can push them, then the small per-pass blocks. 23 dwords = 92 of
// the 256 push-constant bytes. Uniform buffers: ViewProj and fog, set a few times per frame (per view) and read by
// thousands of draws; the tessellation stages read only these, so they get no push range.
#ifndef ROOTLAYOUT_WORLD_HLSLI
#define ROOTLAYOUT_WORLD_HLSLI
#include "PushLayout.hlsli"

//                             reg  dw  push   stages
#define WORLD_SLOT_MATERIAL  (   6,  5,     0, VSPS )   // b6 MaterialCB, per draw: bindless material indices, the per-shader 4th value, the draw key
#define WORLD_SLOT_WIND      (   4, 12,     5, VS )     // b4, per draw: Vob.hlsl's WindCB, World.hlsl's quad-mark world matrix rows
#define WORLD_SLOT_VOBDRAW   (  10,  2,    17, VS )     // b10 VobDrawCB, per draw: pulled VOB vertex + instance base (include/VobVertexPull.hlsl)
#define WORLD_SLOT_SCENEADD  (   8,  1,    19, PS )     // b8, Vob.hlsl PSAlphaBlendBindless' TransparencyFrameCB
#define WORLD_SLOT_AO        (   7,  1,    20, PS )     // b7 AOCB: SSAO mask heap index
#define WORLD_SLOT_WORLDPULL (   9,  2,    21, VS )     // b9 WorldPullCB: world VB heap index + packed VOB info (include/WorldVertexPull.hlsl)
#define WORLD_SLOT_FOG       (   1,  8, GD_UBO, UBO )   // b1 FogCB (include/FogCB.hlsl)
#define WORLD_SLOT_VIEWPROJ  (   0, 16, GD_UBO, UBO )   // b0 WorldCB: ViewProj

#define WORLD_SLOTS( X ) X( WORLD, MATERIAL ) X( WORLD, WIND ) X( WORLD, VOBDRAW ) X( WORLD, SCENEADD ) X( WORLD, AO ) \
    X( WORLD, WORLDPULL ) X( WORLD, FOG ) X( WORLD, VIEWPROJ )

// The WorldTransparency root signature (D3D12PipelineState::CreateWorldTransparency): World.hlsl's transparent entry
// points, compiled with WORLD_TRANSPARENCY. Only the material is set per draw; ViewProj (b0), TransparencyCB (b5),
// TransparencyViewCB (b4) and WorldPullCB (b9) are set per pass and stay uniform buffers (plain cbuffers).
#define WTRANSP_SLOT_MATERIAL (  6,  4,     0, VSPS )   // b6 MaterialCB: the WORLD material fields without the draw key
#define WTRANSP_SLOTS( X ) X( WTRANSP, MATERIAL )

#ifdef __cplusplus
GD_PUSH_LAYOUT( World, WORLD_SLOTS )
GD_PUSH_LAYOUT( WorldTransparency, WTRANSP_SLOTS )
#else
// Field lists. A shader defines the per-shader ones (MATERIAL, WIND, SCENEADD) before including this file; one that
// doesn't use such a block gets a placeholder (a push member it never reads). The shared ones default here.
#ifndef WORLD_FIELDS_MATERIAL
#define WORLD_FIELDS_MATERIAL( F, S ) F( S, uint, S##_unused )
#endif
#ifndef WORLD_FIELDS_WIND
#define WORLD_FIELDS_WIND( F, S ) F( S, uint, S##_unused )
#endif
#ifndef WORLD_FIELDS_SCENEADD
#define WORLD_FIELDS_SCENEADD( F, S ) F( S, uint, S##_unused )
#endif
#define WTRANSP_FIELDS_MATERIAL WORLD_FIELDS_MATERIAL
#ifdef WORLD_TRANSPARENCY
#define GD_INACTIVE_WORLD GD_PROBE   // the World blocks become plain cbuffers; WorldTransparency's push block instead
#else
#define GD_INACTIVE_WTRANSP GD_PROBE
#endif
#define WORLD_FIELDS_VIEWPROJ( F, S ) F( S, float4x4, ViewProj )
#define WORLD_FIELDS_FOG( F, S ) F( S, float3, FogColor ) F( S, float, FogNear ) F( S, float3, CamPosWS ) F( S, float, FogFar )   // = include/FogCB.hlsl
#define WORLD_FIELDS_AO( F, S ) F( S, uint, AoMaskIndex )   // = include/AOCB.hlsl
#define WORLD_FIELDS_WORLDPULL( F, S ) F( S, uint, WorldVbIndex ) F( S, uint, PackedVobInfo )
#ifdef VOB_CMD_STREAM   // the command stream carries them (include/VobCmdStream.hlsl); the push block stays, unread
#define WORLD_FIELDS_VOBDRAW( F, S ) F( S, uint, _vobDrawCbVertexBase ) F( S, uint, _vobDrawCbInstanceBase )
#else
#define WORLD_FIELDS_VOBDRAW( F, S ) F( S, uint, VobVertexBase ) F( S, uint, VobInstanceBase )
#endif

// WORLD_CBUFFER( slot, name ) goes where the cbuffer was: the cbuffer, or nothing for a pushed block.
#define WORLD_CBUFFER( slot, name ) GD_SLOT_CBUFFER( WORLD, slot, name )
#define VOBDRAWCB_DECL WORLD_CBUFFER( VOBDRAW, VobDrawCB )        // include/VobVertexPull.hlsl
#define WORLDPULLCB_DECL WORLD_CBUFFER( WORLDPULL, WorldPullCB )  // include/WorldVertexPull.hlsl
#if GD_PUSH_ANY( WORLD_SLOTS )
GD_PUSH_STRUCT( World, WORLD_SLOTS )
#endif
#if GD_PUSH_ANY( WTRANSP_SLOTS )
GD_PUSH_STRUCT( WorldTransparency, WTRANSP_SLOTS )
#endif
#endif // __cplusplus
#endif // ROOTLAYOUT_WORLD_HLSLI
