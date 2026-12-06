#ifndef D3D12_VISTRIANGLE_HLSL
#define D3D12_VISTRIANGLE_HLSL
//--------------------------------------------------------------------------------------
// Rebuilding a visibility-buffer pixel's triangle: the command lists and index buffers the prepass drew from,
// bound as root SRVs by D3D12VisSources (D3D12VisGBuffer.cpp) in this register order. A list a frame did not
// draw from is bound to something harmless and its VIS_SRC_* bit is clear; never read it then.
//--------------------------------------------------------------------------------------
#include "VisBuffer.hlsl"

static const uint VIS_SRC_EARLY  = 1u;    // t1/t6: D3D12GpuWorld main view, early phase
static const uint VIS_SRC_LATE   = 2u;    // t2/t7: its late phase
static const uint VIS_SRC_VOBS   = 4u;    // t3: the CPU-built VOB list
static const uint VIS_SRC_SCENE  = 8u;    // t4: the GPU scene list
static const uint VIS_SRC_SKEL   = 16u;   // t8
static const uint VIS_SRC_ATTACH = 32u;   // t9/t11

// A resolve pass binds the lit shading's t registers first, so it declares only the sources it reads and moves them
// above those: VisResolve.hlsl defines VIS_WORLD_ONLY, VisResolveVob.hlsl VIS_VOB_ONLY (VOBs, the GPU scene and
// attachments), VisResolveSkel.hlsl VIS_SKEL_ONLY, each with its VIS_REG_* registers.
#if !defined( VIS_WORLD_ONLY ) && !defined( VIS_VOB_ONLY ) && !defined( VIS_SKEL_ONLY )
#define VIS_ALL_SOURCES 1
#endif

#if defined( VIS_ALL_SOURCES ) || defined( VIS_WORLD_ONLY )
#ifndef VIS_REG_WORLD_ARGS
#define VIS_REG_WORLD_ARGS t0
#define VIS_REG_EARLY_ARGS t1
#define VIS_REG_LATE_ARGS  t2
#define VIS_REG_WORLD_IB   t5
#define VIS_REG_EARLY_IB   t6
#define VIS_REG_LATE_IB    t7
#endif
ByteAddressBuffer VisWorldArgs   : register( VIS_REG_WORLD_ARGS );    // WorldDrawCommand (40 B), CPU-built ring of this frame
ByteAddressBuffer VisEarlyArgs   : register( VIS_REG_EARLY_ARGS );    // WorldDrawCommand, D3D12GpuWorld main view
ByteAddressBuffer VisLateArgs    : register( VIS_REG_LATE_ARGS );     // WorldDrawCommand, D3D12GpuWorld main view, late phase
ByteAddressBuffer VisWorldIb     : register( VIS_REG_WORLD_IB );      // the wrapped world index buffer (R32)
ByteAddressBuffer VisEarlyIb     : register( VIS_REG_EARLY_IB );      // what the early list indexes: a compacted IB, or the world IB
ByteAddressBuffer VisLateIb      : register( VIS_REG_LATE_IB );       // the same for the late list
#endif

#if defined( VIS_ALL_SOURCES ) || defined( VIS_VOB_ONLY )
#ifndef VIS_REG_VOB_ARGS
#define VIS_REG_VOB_ARGS     t3
#define VIS_REG_SCENE_ARGS   t4
#define VIS_REG_ATTACH_ARGS  t9
#define VIS_REG_VOB_INST     t10
#define VIS_REG_ATTACH_INST  t11
#endif
ByteAddressBuffer VisVobArgs     : register( VIS_REG_VOB_ARGS );      // VobDrawCommand (64 B), CPU-built ring of this frame
ByteAddressBuffer VisSceneArgs   : register( VIS_REG_SCENE_ARGS );    // VobDrawCommand, D3D12GpuScene main view
ByteAddressBuffer VisAttachArgs  : register( VIS_REG_ATTACH_ARGS );   // VobDrawCommand over the attachment arena
ByteAddressBuffer VisVobInst     : register( VIS_REG_VOB_INST );      // the instances the main-view VOB draws bound (compacted when GPU culled)
ByteAddressBuffer VisAttachInst  : register( VIS_REG_ATTACH_INST );   // the VOB upload ring the attachment draws address
#endif

#if defined( VIS_ALL_SOURCES ) || defined( VIS_SKEL_ONLY )
#ifndef VIS_REG_SKEL_ARGS
#define VIS_REG_SKEL_ARGS t8
#endif
ByteAddressBuffer VisSkelArgs    : register( VIS_REG_SKEL_ARGS );     // SkeletalDrawCommand (44 B)
#endif

static const uint kVisWorldStride = 40u;   // D3D12GraphicsEngine::WorldDrawCommand
static const uint kVisVobStride   = 64u;   // D3D12GraphicsEngine::VobDrawCommand
static const uint kVisSkelStride  = 44u;   // D3D12GraphicsEngine::SkeletalDrawCommand
static const uint kVisFarRun      = 0x80000000u;   // VobDrawCommand::InstanceBase: the run is walked backward

// A world command's triangle as three absolute vertex indices into the wrapped world VB.
template<typename Buf1, typename Buf2>
uint3 VisWorldTriangle( Buf1 args, Buf2 ib, uint index, uint prim )
{
    const uint at = index * kVisWorldStride;
    const uint startIndex = args.Load( at + 28u );
    const int baseVertex = asint( args.Load( at + 32u ) );
    const uint3 v = ib.Load3( ( startIndex + prim * 3u ) * 4u );
    return uint3( int3( v ) + baseVertex );
}

// The packed diffuse index (MaterialFx.hlsl) of a world or VOB command: both keep it at @8.
template<typename Buf1>
uint VisCommandMaterial( Buf1 args, uint index, uint stride )
{
    return args.Load( index * stride + 8u );
}

// VobDrawCommand::WindMinHeight / WindMaxHeight: the visual's sway bounds, b4[4..5] of its draw.
template<typename Buf1>
float2 VisVobWindHeights( Buf1 args, uint index )
{
    return asfloat( args.Load2( index * kVisVobStride + 20u ) );
}

template<typename Buf1>
uint VisIndex16( Buf1 ib, uint i )
{
    const uint w = ib.Load( ( i * 2u ) & ~3u );
    return ( i & 1u ) ? ( w >> 16 ) : ( w & 0xFFFFu );
}

// A triangle of the R16 arenas (VOB, attachment, skeletal): three absolute vertex indices.
template<typename Buf1>
uint3 VisArenaTriangle( Buf1 ib, uint startIndex, int baseVertex, uint prim )
{
    const uint first = startIndex + prim * 3u;
    return uint3( int3( VisIndex16( ib, first ), VisIndex16( ib, first + 1u ), VisIndex16( ib, first + 2u ) ) + baseVertex );
}

// VobDrawCommand fields: StartIndexLocation, BaseVertexLocation, InstanceBase.
template<typename Buf1>
void VisVobCommand( Buf1 args, uint index, out uint startIndex, out int baseVertex, out uint instanceBase )
{
    const uint at = index * kVisVobStride;
    startIndex = args.Load( at + 44u );
    baseVertex = asint( args.Load( at + 48u ) );
    instanceBase = args.Load( at + 32u );
}

// The instance element a VOB command's SV_InstanceID names (VobVertexPull.hlsl's VobInstanceIndex).
uint VisVobInstance( uint instanceBase, uint iid )
{
    return ( instanceBase & kVisFarRun ) ? ( instanceBase & ~kVisFarRun ) - iid : instanceBase + iid;
}

#endif // D3D12_VISTRIANGLE_HLSL
