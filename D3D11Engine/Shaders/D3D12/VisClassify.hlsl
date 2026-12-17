//--------------------------------------------------------------------------------------
// Tile classification for the visibility-buffer resolves (D3D12VisResolve.cpp), once per pass. One group per 8x8
// tile: a tile with any pixel the pass shades is appended to the list, and the list's length is the instance count
// of the indirect draw that resolves it (one quad per tile). Tiles with nothing for the pass run nothing.
//
// Buffer (u0): DrawInstanced arguments { 6, tile count, 0, 0 }, then one uint per tile (x | y << 16).
//--------------------------------------------------------------------------------------
#include "include/VisResolveCommon.hlsl"
#include "../include/PackedSize.h"

// b0 VisClassifyCB, pushed (include/RootLayout_Passes.hlsli): VisIndex = SRV heap slot of the visibility buffer,
// TargetSize (PackSize), Flags = VIS_RS_*, WorldOpaqueCount, GpuOpaqueCapacity.
#define VISCLASSIFY_FIELDS_CB( F, S ) F( S, uint, VisIndex ) F( S, uint, TargetSize ) F( S, uint, Flags ) \
    F( S, uint, WorldOpaqueCount ) F( S, uint, GpuOpaqueCapacity )
#include "include/RootLayout_Passes.hlsli"
GD_SLOT_CBUFFER( VISCLASSIFY, CB, VisClassifyCB )

RWByteAddressBuffer Tiles : register( u0 );

[numthreads( 1, 1, 1 )]
void CSReset()
{
    Tiles.Store4( 0, uint4( 6u, 0u, 0u, 0u ) );
}

groupshared uint gsResolve;

[numthreads( 8, 8, 1 )]
void CSClassify( uint3 dt : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex )
{
    if ( gi == 0u ) gsResolve = 0u;
    GroupMemoryBarrierWithGroupSync();
    if ( all( dt.xy < UnpackSize( TargetSize ) ) )
    {
        const Texture2D<uint2> vis = GD_HEAP( VisIndex );
        VisResolveParams p;
        p.Flags = Flags;
        p.WorldOpaqueCount = WorldOpaqueCount;
        p.GpuOpaqueCapacity = GpuOpaqueCapacity;
        // Atomic, so the store isn't a shared-memory race (Vulkan GPU-AV flagged the plain "all write 1" store).
        if ( VisResolves( vis.Load( int3( dt.xy, 0 ) ), p ) ) InterlockedOr( gsResolve, 1u );
    }
    GroupMemoryBarrierWithGroupSync();
    if ( gi == 0u && gsResolve != 0u )
    {
        uint slot;
        Tiles.InterlockedAdd( 4u, 1u, slot );
        Tiles.Store( kVisTileListOffset + slot * 4u, gid.x | ( gid.y << 16 ) );
    }
}
