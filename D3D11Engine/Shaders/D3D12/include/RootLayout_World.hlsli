// Root constants of the World root signature (D3D12PipelineState::CreateWorld), shared by that C++ code and the
// shaders on it: World.hlsl (opaque/quad-mark entry points), Vob.hlsl, DepthPrepass.hlsl. See include/PushLayout.hlsli.
//
// Per block: register (bN), root dwords, Vulkan push offset in dwords, the stages its push range reaches.
// Per-draw blocks (ExecuteIndirect constants) come first and reach VS/PS only, so device-generated commands can push
// them; the per-pass blocks after them reach every graphics stage (the tessellation shaders read fog and ViewProj).
// Offsets are dword-granular: no block is padded to 16 bytes. 47 dwords = 188 of the 256 push-constant bytes.
#ifndef ROOTLAYOUT_WORLD_HLSLI
#define ROOTLAYOUT_WORLD_HLSLI
#include "PushLayout.hlsli"

#define WORLD_STAGES_GFX ( GD_STAGE_VS | GD_STAGE_PS | GD_STAGE_HS | GD_STAGE_DS | GD_STAGE_GS )

// b6 MaterialCB, per draw: bindless material indices, the per-shader 4th value, the visibility-buffer draw key
#define WORLD_PUSH_MATERIAL_REG    6
#define WORLD_PUSH_MATERIAL_DW     5
#define WORLD_PUSH_MATERIAL_OFS    0
#define WORLD_PUSH_MATERIAL_STAGES ( GD_STAGE_VS | GD_STAGE_PS )
// b4, per draw, VS: Vob.hlsl's wind sway (WindCB), World.hlsl's quad-mark world matrix rows (QuadMarkCB)
#define WORLD_PUSH_WIND_REG        4
#define WORLD_PUSH_WIND_DW         12
#define WORLD_PUSH_WIND_OFS        5
#define WORLD_PUSH_WIND_STAGES     GD_STAGE_VS
// b10 VobDrawCB, per draw, VS: pulled VOB/attachment vertex + instance base (include/VobVertexPull.hlsl)
#define WORLD_PUSH_VOBDRAW_REG     10
#define WORLD_PUSH_VOBDRAW_DW      2
#define WORLD_PUSH_VOBDRAW_OFS     17
#define WORLD_PUSH_VOBDRAW_STAGES  GD_STAGE_VS
// b8, PS: Vob.hlsl PSAlphaBlendBindless' TransparencyFrameCB
#define WORLD_PUSH_SCENEADD_REG    8
#define WORLD_PUSH_SCENEADD_DW     1
#define WORLD_PUSH_SCENEADD_OFS    19
#define WORLD_PUSH_SCENEADD_STAGES GD_STAGE_PS
// b7 AOCB, PS: SSAO mask heap index
#define WORLD_PUSH_AO_REG          7
#define WORLD_PUSH_AO_DW           1
#define WORLD_PUSH_AO_OFS          20
#define WORLD_PUSH_AO_STAGES       GD_STAGE_PS
// b9 WorldPullCB, VS: world VB heap index + packed VOB info (include/WorldVertexPull.hlsl)
#define WORLD_PUSH_WORLDPULL_REG    9
#define WORLD_PUSH_WORLDPULL_DW     2
#define WORLD_PUSH_WORLDPULL_OFS    21
#define WORLD_PUSH_WORLDPULL_STAGES GD_STAGE_VS
// b1 FogCB (include/FogCB.hlsl)
#define WORLD_PUSH_FOG_REG         1
#define WORLD_PUSH_FOG_DW          8
#define WORLD_PUSH_FOG_OFS         23
#define WORLD_PUSH_FOG_STAGES      WORLD_STAGES_GFX
// b0 WorldCB: ViewProj
#define WORLD_PUSH_VIEWPROJ_REG    0
#define WORLD_PUSH_VIEWPROJ_DW     16
#define WORLD_PUSH_VIEWPROJ_OFS    31
#define WORLD_PUSH_VIEWPROJ_STAGES WORLD_STAGES_GFX

#define WORLD_PUSH_TOTAL_DW        47

#ifndef __cplusplus
// Field lists. A shader defines the per-shader ones (WORLD_FIELDS_MATERIAL / _WIND / _SCENEADD) before including
// this file; a slot without a list is not declared. The shared ones default here.
#ifndef WORLD_FIELDS_VIEWPROJ
#define WORLD_FIELDS_VIEWPROJ( F ) F( float4x4, ViewProj )
#endif
#ifndef WORLD_FIELDS_FOG   // = include/FogCB.hlsl
#define WORLD_FIELDS_FOG( F ) F( float3, FogColor ) F( float, FogNear ) F( float3, CamPosWS ) F( float, FogFar )
#endif
#ifndef WORLD_FIELDS_AO    // = include/AOCB.hlsl
#define WORLD_FIELDS_AO( F ) F( uint, AoMaskIndex )
#endif
#ifndef WORLD_FIELDS_WORLDPULL
#define WORLD_FIELDS_WORLDPULL( F ) F( uint, WorldVbIndex ) F( uint, PackedVobInfo )
#endif
#ifndef WORLD_FIELDS_VOBDRAW
#define WORLD_FIELDS_VOBDRAW( F ) F( uint, VobVertexBase ) F( uint, VobInstanceBase )
#endif

// Per slot: the push struct member when this stage reaches it, and WORLD_CBUFFER_<slot>( name ), which the shader
// puts where the cbuffer used to be: nothing for a pushed block, else the cbuffer itself.
#if GD_PUSH_ON && defined( WORLD_FIELDS_MATERIAL ) && ( WORLD_PUSH_MATERIAL_STAGES & GD_STAGE )
GD_PUSH_BLOCK( MATERIAL, WORLD_FIELDS_MATERIAL, WORLD_PUSH_MATERIAL_DW )
#define WORLD_PUSHED_MATERIAL 1
#define WORLD_CBUFFER_MATERIAL( name )
#else
#define WORLD_CBUFFER_MATERIAL( name ) GD_CBUFFER( name, WORLD_PUSH_MATERIAL_REG, WORLD_FIELDS_MATERIAL )
#endif
#if GD_PUSH_ON && defined( WORLD_FIELDS_WIND ) && ( WORLD_PUSH_WIND_STAGES & GD_STAGE )
GD_PUSH_BLOCK( WIND, WORLD_FIELDS_WIND, WORLD_PUSH_WIND_DW )
#define WORLD_PUSHED_WIND 1
#define WORLD_CBUFFER_WIND( name )
#else
#define WORLD_CBUFFER_WIND( name ) GD_CBUFFER( name, WORLD_PUSH_WIND_REG, WORLD_FIELDS_WIND )
#endif
#if GD_PUSH_ON && ( WORLD_PUSH_VOBDRAW_STAGES & GD_STAGE )
GD_PUSH_BLOCK( VOBDRAW, WORLD_FIELDS_VOBDRAW, WORLD_PUSH_VOBDRAW_DW )
#define WORLD_PUSHED_VOBDRAW 1
#define WORLD_CBUFFER_VOBDRAW( name )
#else
#define WORLD_CBUFFER_VOBDRAW( name ) GD_CBUFFER( name, WORLD_PUSH_VOBDRAW_REG, WORLD_FIELDS_VOBDRAW )
#endif
#if GD_PUSH_ON && defined( WORLD_FIELDS_SCENEADD ) && ( WORLD_PUSH_SCENEADD_STAGES & GD_STAGE )
GD_PUSH_BLOCK( SCENEADD, WORLD_FIELDS_SCENEADD, WORLD_PUSH_SCENEADD_DW )
#define WORLD_PUSHED_SCENEADD 1
#define WORLD_CBUFFER_SCENEADD( name )
#else
#define WORLD_CBUFFER_SCENEADD( name ) GD_CBUFFER( name, WORLD_PUSH_SCENEADD_REG, WORLD_FIELDS_SCENEADD )
#endif
#if GD_PUSH_ON && ( WORLD_PUSH_AO_STAGES & GD_STAGE )
GD_PUSH_BLOCK( AO, WORLD_FIELDS_AO, WORLD_PUSH_AO_DW )
#define WORLD_PUSHED_AO 1
#define WORLD_CBUFFER_AO( name )
#else
#define WORLD_CBUFFER_AO( name ) GD_CBUFFER( name, WORLD_PUSH_AO_REG, WORLD_FIELDS_AO )
#endif
#if GD_PUSH_ON && ( WORLD_PUSH_WORLDPULL_STAGES & GD_STAGE )
GD_PUSH_BLOCK( WORLDPULL, WORLD_FIELDS_WORLDPULL, WORLD_PUSH_WORLDPULL_DW )
#define WORLD_PUSHED_WORLDPULL 1
#define WORLD_CBUFFER_WORLDPULL( name )
#else
#define WORLD_CBUFFER_WORLDPULL( name ) GD_CBUFFER( name, WORLD_PUSH_WORLDPULL_REG, WORLD_FIELDS_WORLDPULL )
#endif
#if GD_PUSH_ON && ( WORLD_PUSH_FOG_STAGES & GD_STAGE )
GD_PUSH_BLOCK( FOG, WORLD_FIELDS_FOG, WORLD_PUSH_FOG_DW )
#define WORLD_PUSHED_FOG 1
#define WORLD_CBUFFER_FOG( name )
#else
#define WORLD_CBUFFER_FOG( name ) GD_CBUFFER( name, WORLD_PUSH_FOG_REG, WORLD_FIELDS_FOG )
#endif
#if GD_PUSH_ON && ( WORLD_PUSH_VIEWPROJ_STAGES & GD_STAGE )
GD_PUSH_BLOCK( VIEWPROJ, WORLD_FIELDS_VIEWPROJ, WORLD_PUSH_VIEWPROJ_DW )
#define WORLD_PUSHED_VIEWPROJ 1
#define WORLD_CBUFFER_VIEWPROJ( name )
#else
#define WORLD_CBUFFER_VIEWPROJ( name ) GD_CBUFFER( name, WORLD_PUSH_VIEWPROJ_REG, WORLD_FIELDS_VIEWPROJ )
#endif

#if GD_PUSH_ON && ( GD_STAGE & WORLD_STAGES_GFX )   // every graphics stage gets fog + ViewProj, so never empty
// The struct name tells the Vulkan RHI which root signature the block was laid out for ("GdPush_" + its name).
struct GdPush_World {
#ifdef WORLD_PUSHED_MATERIAL
    GD_PUSH_MEMBER( MATERIAL, WORLD_PUSH_MATERIAL_OFS )
#endif
#ifdef WORLD_PUSHED_WIND
    GD_PUSH_MEMBER( WIND, WORLD_PUSH_WIND_OFS )
#endif
#ifdef WORLD_PUSHED_VOBDRAW
    GD_PUSH_MEMBER( VOBDRAW, WORLD_PUSH_VOBDRAW_OFS )
#endif
#ifdef WORLD_PUSHED_SCENEADD
    GD_PUSH_MEMBER( SCENEADD, WORLD_PUSH_SCENEADD_OFS )
#endif
#ifdef WORLD_PUSHED_AO
    GD_PUSH_MEMBER( AO, WORLD_PUSH_AO_OFS )
#endif
#ifdef WORLD_PUSHED_WORLDPULL
    GD_PUSH_MEMBER( WORLDPULL, WORLD_PUSH_WORLDPULL_OFS )
#endif
#ifdef WORLD_PUSHED_FOG
    GD_PUSH_MEMBER( FOG, WORLD_PUSH_FOG_OFS )
#endif
#ifdef WORLD_PUSHED_VIEWPROJ
    GD_PUSH_MEMBER( VIEWPROJ, WORLD_PUSH_VIEWPROJ_OFS )
#endif
};
[[vk::push_constant]] GdPush_World g_GdPush;

#define WORLD_ALIAS_MATERIAL( type, name ) static const type name = g_GdPush.blk_MATERIAL.name;
#define WORLD_ALIAS_WIND( type, name ) static const type name = g_GdPush.blk_WIND.name;
#define WORLD_ALIAS_VOBDRAW( type, name ) static const type name = g_GdPush.blk_VOBDRAW.name;
#define WORLD_ALIAS_SCENEADD( type, name ) static const type name = g_GdPush.blk_SCENEADD.name;
#define WORLD_ALIAS_AO( type, name ) static const type name = g_GdPush.blk_AO.name;
#define WORLD_ALIAS_WORLDPULL( type, name ) static const type name = g_GdPush.blk_WORLDPULL.name;
#define WORLD_ALIAS_FOG( type, name ) static const type name = g_GdPush.blk_FOG.name;
#define WORLD_ALIAS_VIEWPROJ( type, name ) static const type name = g_GdPush.blk_VIEWPROJ.name;
#ifdef WORLD_PUSHED_MATERIAL
WORLD_FIELDS_MATERIAL( WORLD_ALIAS_MATERIAL )
#endif
#ifdef WORLD_PUSHED_WIND
WORLD_FIELDS_WIND( WORLD_ALIAS_WIND )
#endif
#ifdef WORLD_PUSHED_VOBDRAW
WORLD_FIELDS_VOBDRAW( WORLD_ALIAS_VOBDRAW )
#endif
#ifdef WORLD_PUSHED_SCENEADD
WORLD_FIELDS_SCENEADD( WORLD_ALIAS_SCENEADD )
#endif
#ifdef WORLD_PUSHED_AO
WORLD_FIELDS_AO( WORLD_ALIAS_AO )
#endif
#ifdef WORLD_PUSHED_WORLDPULL
WORLD_FIELDS_WORLDPULL( WORLD_ALIAS_WORLDPULL )
#endif
#ifdef WORLD_PUSHED_FOG
WORLD_FIELDS_FOG( WORLD_ALIAS_FOG )
#endif
#ifdef WORLD_PUSHED_VIEWPROJ
WORLD_FIELDS_VIEWPROJ( WORLD_ALIAS_VIEWPROJ )
#endif
#endif // GD_PUSH_ON && graphics stage
#endif // !__cplusplus
#endif // ROOTLAYOUT_WORLD_HLSLI
