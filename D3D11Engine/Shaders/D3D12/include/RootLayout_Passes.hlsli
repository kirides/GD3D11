// Pushed root constants of root signatures whose shaders live in one file, shared by their C++ code and shaders. See
// include/PushLayout.hlsli. Each block here is set for every dispatch or draw with new values (MorphFold per submesh,
// WorldCull per view and phase, VisClassify per pass and resolve, InventoryItem / Particle / Decal / Fx per draw,
// Grass per box, Water per texture batch, the cull passes per view and mip, UI / Preview / Ghost per draw), so it is
// pushed; the signatures' other root constants are set once per
// frame or pass and stay uniform buffers, declared as plain cbuffers. A shader defines its blocks' field lists, then
// includes this file, which declares the push struct of the root signature whose field lists it found:
//     #define MORPHFOLD_FIELDS_CB( F, S ) F( S, uint, OutVertexCount ) ...
//     #include "include/RootLayout_Passes.hlsli"
//     GD_SLOT_CBUFFER( MORPHFOLD, CB, MorphFoldCB )
#ifndef ROOTLAYOUT_PASSES_HLSLI
#define ROOTLAYOUT_PASSES_HLSLI
#include "PushLayout.hlsli"

//                                 reg  dw push stages
#define MORPHFOLD_SLOT_CB      (     0,  8,  0, CS )    // b0 MorphFoldCB (MorphFold.hlsl)
#define MORPHFOLD_SLOTS( X ) X( MORPHFOLD, CB )
#define CULLWORLD_SLOT_CB      (     0, 31,  0, CS )    // b0 WorldCullCB (WorldCull.hlsl)
#define CULLWORLD_SLOTS( X ) X( CULLWORLD, CB )
#define VISCLASSIFY_SLOT_CB    (     0,  6,  0, CS )    // b0 VisClassifyCB (VisClassify.hlsl)
#define VISCLASSIFY_SLOTS( X ) X( VISCLASSIFY, CB )
#define INVITEM_SLOT_DRAW      (     0,  2,  0, VS )    // b0 DrawCB (InventoryItem.hlsl), an ExecuteIndirect token
#define INVITEM_SLOTS( X ) X( INVITEM, DRAW )
#define PARTICLE_SLOT_PULL     (     3,  1,  0, VS )    // b3 ParticlePullCB (Particle.hlsl, VERTEX_PULL): the draw's first instance
#define PARTICLE_SLOT_PS       (     2,  2,  1, PS )    // b2 ParticlePSCB: transparency frame index, fog mode
#define PARTICLE_SLOTS( X ) X( PARTICLE, PULL ) X( PARTICLE, PS )
#define DECAL_SLOT_PULL        (     8,  1,  0, VS )    // b8 DecalPullCB (Decal.hlsl, VERTEX_PULL): the draw's first instance
#define DECAL_SLOTS( X ) X( DECAL, PULL )
#define GRASS_SLOT_GRASS       (     1,  8,  0, VSPS )  // b1 GrassCB (Vegetation.hlsl): sway + draw key of the box
#define GRASS_SLOTS( X ) X( GRASS, GRASS )
#define WATER_SLOT_BATCH       (     3,  1,  0, PS )    // b3 WaterBatchCB (Water.hlsl): IsOcean of the texture batch
#define WATER_SLOTS( X ) X( WATER, BATCH )
#define FX_SLOT_WORLD          (     1, 16,  0, VS )    // b1 FxWorldCB (Fx.hlsl): the effect's world matrix
#define FX_SLOT_MATERIAL       (     2,  4, 16, PS )    // b2 FxMaterialCB
#define FX_SLOTS( X ) X( FX, WORLD ) X( FX, MATERIAL )
#define CULLHIZ_SLOT_CB        (     0,  4,  0, CS )    // b0 HiZCopyCB / HiZReduceCB (HiZ.hlsl), per mip
#define CULLHIZ_SLOTS( X ) X( CULLHIZ, CB )
#define CULLVOB_SLOT_CB        (     0, 36,  0, CS )    // b0 VobCullCB (VobCull.hlsl), per view
#define CULLVOB_SLOTS( X ) X( CULLVOB, CB )
#define CULLSCENE_SLOT_CB      (     0,  7,  0, CS )    // b0 SceneArgsCB (VobCull.hlsl, VOBCULL_SCENE_ARGS), per view
#define CULLSCENE_SLOTS( X ) X( CULLSCENE, CB )
#define UI_SLOT_VIEWPORT       (     0,  4,  0, VS )    // b0 Viewport (UI.hlsl), per draw
#define UI_SLOT_FF             (     1, 36,  4, PS )    // b1 FFPipelineConstantBuffer: Gothic's GraphicsState, per draw
#define UI_SLOTS( X ) X( UI, VIEWPORT ) X( UI, FF )
// Preview.hlsl serves three root signatures; its Ghost entry points compile with PREVIEW_GHOST, the skinned one
// with PREVIEW_SKELETAL. ViewProj (b0) stays a uniform buffer; PreviewSkeletal's bone palette (b2) is a root CBV.
#define PREVIEW_SLOT_WORLD     (     1, 18,  0, VS )    // b1 WorldCB: world matrix + texAniMap offset, per draw
#define PREVIEW_SLOTS( X ) X( PREVIEW, WORLD )
#define PREVSKEL_SLOT_WORLD    PREVIEW_SLOT_WORLD
#define PREVSKEL_SLOTS( X ) X( PREVSKEL, WORLD )
#define GHOST_SLOT_WORLD       PREVIEW_SLOT_WORLD
#define GHOST_SLOT_GHOST       (     2,  1, 18, PS )    // b2 GhostCB (include/GhostCB.hlsl): the fade alpha
#define GHOST_SLOTS( X ) X( GHOST, WORLD ) X( GHOST, GHOST )

#ifdef __cplusplus
GD_PUSH_LAYOUT( MorphFold, MORPHFOLD_SLOTS )
GD_PUSH_LAYOUT( CullWorld, CULLWORLD_SLOTS )
GD_PUSH_LAYOUT( VisClassify, VISCLASSIFY_SLOTS )
GD_PUSH_LAYOUT( InventoryItem, INVITEM_SLOTS )
GD_PUSH_LAYOUT( Particle, PARTICLE_SLOTS )
GD_PUSH_LAYOUT( Decal, DECAL_SLOTS )
GD_PUSH_LAYOUT( Grass, GRASS_SLOTS )
GD_PUSH_LAYOUT( Water, WATER_SLOTS )
GD_PUSH_LAYOUT( Fx, FX_SLOTS )
GD_PUSH_LAYOUT( CullHiZ, CULLHIZ_SLOTS )
GD_PUSH_LAYOUT( CullVob, CULLVOB_SLOTS )
GD_PUSH_LAYOUT( CullSceneArgs, CULLSCENE_SLOTS )
GD_PUSH_LAYOUT( UI, UI_SLOTS )
GD_PUSH_LAYOUT( Preview, PREVIEW_SLOTS )
GD_PUSH_LAYOUT( PreviewSkeletal, PREVSKEL_SLOTS )
GD_PUSH_LAYOUT( Ghost, GHOST_SLOTS )
#else
// The push struct of the shader's root signature: the one whose field list it defined.
#if defined( MORPHFOLD_FIELDS_CB ) && GD_PUSH_ANY( MORPHFOLD_SLOTS )
GD_PUSH_STRUCT( MorphFold, MORPHFOLD_SLOTS )
#endif
#if defined( CULLWORLD_FIELDS_CB ) && GD_PUSH_ANY( CULLWORLD_SLOTS )
GD_PUSH_STRUCT( CullWorld, CULLWORLD_SLOTS )
#endif
#if defined( VISCLASSIFY_FIELDS_CB ) && GD_PUSH_ANY( VISCLASSIFY_SLOTS )
GD_PUSH_STRUCT( VisClassify, VISCLASSIFY_SLOTS )
#endif
#if defined( INVITEM_FIELDS_DRAW ) && GD_PUSH_ANY( INVITEM_SLOTS )
GD_PUSH_STRUCT( InventoryItem, INVITEM_SLOTS )
#endif
#if defined( PARTICLE_FIELDS_PS ) && GD_PUSH_ANY( PARTICLE_SLOTS )
GD_PUSH_STRUCT( Particle, PARTICLE_SLOTS )
#endif
#if defined( DECAL_FIELDS_PULL ) && GD_PUSH_ANY( DECAL_SLOTS )
GD_PUSH_STRUCT( Decal, DECAL_SLOTS )
#endif
#if defined( GRASS_FIELDS_GRASS ) && GD_PUSH_ANY( GRASS_SLOTS )
GD_PUSH_STRUCT( Grass, GRASS_SLOTS )
#endif
#if defined( WATER_FIELDS_BATCH ) && GD_PUSH_ANY( WATER_SLOTS )
GD_PUSH_STRUCT( Water, WATER_SLOTS )
#endif
#if defined( FX_FIELDS_WORLD ) && GD_PUSH_ANY( FX_SLOTS )
GD_PUSH_STRUCT( Fx, FX_SLOTS )
#endif
#if defined( CULLHIZ_FIELDS_CB ) && GD_PUSH_ANY( CULLHIZ_SLOTS )
GD_PUSH_STRUCT( CullHiZ, CULLHIZ_SLOTS )
#endif
#if defined( CULLVOB_FIELDS_CB ) && GD_PUSH_ANY( CULLVOB_SLOTS )
GD_PUSH_STRUCT( CullVob, CULLVOB_SLOTS )
#endif
#if defined( CULLSCENE_FIELDS_CB ) && GD_PUSH_ANY( CULLSCENE_SLOTS )
GD_PUSH_STRUCT( CullSceneArgs, CULLSCENE_SLOTS )
#endif
#if defined( UI_FIELDS_FF ) && GD_PUSH_ANY( UI_SLOTS )
GD_PUSH_STRUCT( UI, UI_SLOTS )
#endif
#if defined( PREVIEW_FIELDS_WORLD ) && GD_PUSH_ANY( PREVIEW_SLOTS )
GD_PUSH_STRUCT( Preview, PREVIEW_SLOTS )
#endif
#if defined( PREVSKEL_FIELDS_WORLD ) && GD_PUSH_ANY( PREVSKEL_SLOTS )
GD_PUSH_STRUCT( PreviewSkeletal, PREVSKEL_SLOTS )
#endif
#if defined( GHOST_FIELDS_WORLD ) && GD_PUSH_ANY( GHOST_SLOTS )
GD_PUSH_STRUCT( Ghost, GHOST_SLOTS )
#endif
#endif // __cplusplus
#endif // ROOTLAYOUT_PASSES_HLSLI
