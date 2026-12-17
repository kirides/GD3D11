// Pushed root constants of the PointShadow root signature (D3D12PipelineState::CreatePointShadow), shared by that C++
// code and PointShadow.hlsl. See include/PushLayout.hlsli.
//
// Pushed: the per-draw blocks (the point-light caster ExecuteIndirect's tokens). The cube view-projs are a root CBV and
// the world pull block (b9, set per pass) stays a uniform buffer, declared as a plain cbuffer.
#ifndef ROOTLAYOUT_POINTSHADOW_HLSLI
#define ROOTLAYOUT_POINTSHADOW_HLSLI
#include "PushLayout.hlsli"

//                              reg dw push stages
#define PSHADOW_SLOT_CASTER   (   1, 1,  0, PS )   // b1 CasterCB: the bindless diffuse slot
#define PSHADOW_SLOT_VOBDRAW  (  10, 2,  1, VS )   // b10 VobDrawCB (include/VobVertexPull.hlsl)
#define PSHADOW_SLOTS( X ) X( PSHADOW, CASTER ) X( PSHADOW, VOBDRAW )

#ifdef __cplusplus
GD_PUSH_LAYOUT( PointShadow, PSHADOW_SLOTS )
#else
#ifdef CUBE_CMD_STREAM   // the command stream carries them (PointShadow.hlsl); the push blocks stay, unread
#define PSHADOW_FIELDS_CASTER( F, S ) F( S, uint, _casterCbDiffuseIndex )
#define PSHADOW_FIELDS_VOBDRAW( F, S ) F( S, uint, _vobDrawCbVertexBase ) F( S, uint, _vobDrawCbInstanceBase )
#else
#define PSHADOW_FIELDS_CASTER( F, S ) F( S, uint, DiffuseIndex )
#define PSHADOW_FIELDS_VOBDRAW( F, S ) F( S, uint, VobVertexBase ) F( S, uint, VobInstanceBase )
#endif
#define VOBDRAWCB_DECL GD_SLOT_CBUFFER( PSHADOW, VOBDRAW, VobDrawCB )   // include/VobVertexPull.hlsl
#if GD_PUSH_ANY( PSHADOW_SLOTS )
GD_PUSH_STRUCT( PointShadow, PSHADOW_SLOTS )
#endif
#endif // __cplusplus
#endif // ROOTLAYOUT_POINTSHADOW_HLSLI
