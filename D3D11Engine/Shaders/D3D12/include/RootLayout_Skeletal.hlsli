// Pushed root constants of the Skeletal and GhostSkeletal root signatures (D3D12PipelineState::CreateSkeletal /
// CreateGhostSkeletal), shared by that C++ code and Skeletal.hlsl. See include/PushLayout.hlsli.
//
// Pushed: the per-draw blocks (the skeletal ExecuteIndirect's tokens: draw row, material; a ghost's fade alpha).
// Their other root constants (ViewProj, fog, AO mask, pull stream base) are set once per pass and stay uniform
// buffers, declared as plain cbuffers. Skeletal.hlsl compiles its ghost entry points (VSGhost/PSGhost) with
// SKELETAL_GHOST, which selects the GhostSkeletal layout.
#ifndef ROOTLAYOUT_SKELETAL_HLSLI
#define ROOTLAYOUT_SKELETAL_HLSLI
#include "PushLayout.hlsli"

//                              reg dw push stages
#define SKEL_SLOT_DRAW      (  10,  3,  0, VS )   // b10 SkelDrawCB (include/SkeletalInstance.hlsl)
#define SKEL_SLOT_MATERIAL  (   6,  3,  3, PS )   // b6 MaterialCB (include/MaterialCB.hlsl)
#define SKEL_SLOTS( X ) X( SKEL, DRAW ) X( SKEL, MATERIAL )

#define GSKEL_SLOT_DRAW     (  10,  3,  0, VS )
#define GSKEL_SLOT_MATERIAL (   6,  3,  3, PS )
#define GSKEL_SLOT_GHOST    (   7,  1,  6, PS )   // b7 GhostCB (include/GhostCB.hlsl): the fade alpha
#define GSKEL_SLOTS( X ) X( GSKEL, DRAW ) X( GSKEL, MATERIAL ) X( GSKEL, GHOST )

#ifdef __cplusplus
GD_PUSH_LAYOUT( Skeletal, SKEL_SLOTS )
GD_PUSH_LAYOUT( GhostSkeletal, GSKEL_SLOTS )
#else
#ifdef SKEL_CMD_STREAM   // the command stream carries them (include/SkelCmdStream.hlsl); the blocks stay, unread
#define SKEL_FIELDS_DRAW( F, S ) F( S, uint, _skelDrawCbRow ) F( S, uint, _skelDrawCbVertexBase ) F( S, uint, _skelDrawCbKey )
#define SKEL_FIELDS_MATERIAL( F, S ) F( S, uint, _skelMatCbNormal ) F( S, uint, _skelMatCbOrm ) F( S, uint, _skelMatCbDiffuse )
#else
#define SKEL_FIELDS_DRAW( F, S ) F( S, uint, SkelInstanceRow ) F( S, uint, SkelVertexBase ) F( S, uint, SkelDrawKey )
#define SKEL_FIELDS_MATERIAL( F, S ) F( S, uint, MatNormalIndex ) F( S, uint, MatOrmIndex ) F( S, uint, MatDiffuseIndex )
#endif
#define GSKEL_FIELDS_DRAW( F, S ) F( S, uint, SkelInstanceRow ) F( S, uint, SkelVertexBase ) F( S, uint, SkelDrawKey )
#define GSKEL_FIELDS_MATERIAL( F, S ) F( S, uint, MatNormalIndex ) F( S, uint, MatOrmIndex ) F( S, uint, MatDiffuseIndex )
#define GSKEL_FIELDS_GHOST( F, S ) F( S, float, GhostAlpha )

// The shared includes declare these blocks through their *_DECL hooks.
#ifdef SKELETAL_GHOST
#define SKELDRAWCB_DECL GD_SLOT_CBUFFER( GSKEL, DRAW, SkelDrawCB )
#define MATERIALCB_DECL GD_SLOT_CBUFFER( GSKEL, MATERIAL, MaterialCB )
#define GHOSTCB_DECL GD_SLOT_CBUFFER( GSKEL, GHOST, GhostCB )
#if GD_PUSH_ANY( GSKEL_SLOTS )
GD_PUSH_STRUCT( GhostSkeletal, GSKEL_SLOTS )
#endif
#else
#define SKELDRAWCB_DECL GD_SLOT_CBUFFER( SKEL, DRAW, SkelDrawCB )
#define MATERIALCB_DECL GD_SLOT_CBUFFER( SKEL, MATERIAL, MaterialCB )
#if GD_PUSH_ANY( SKEL_SLOTS )
GD_PUSH_STRUCT( Skeletal, SKEL_SLOTS )
#endif
#endif
#endif // __cplusplus
#endif // ROOTLAYOUT_SKELETAL_HLSLI
