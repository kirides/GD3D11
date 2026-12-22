//--------------------------------------------------------------------------------------
// Tile classification for the visibility-buffer resolves (D3D12VisResolve.cpp), once per pass. One group per 8x8
// tile: a tile with any pixel the pass shades is appended to the list, and the list's length is the instance count
// of the indirect draw that resolves it (one quad per tile). Tiles with nothing for the pass run nothing.
//
// With MSAA (GD_MSAA) there is one such list per rank, VisTileListStride() apart: include/VisMsaa.hlsl.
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

#ifdef GD_MSAA
#include "include/VisMsaa.hlsl"
static const uint kLists = GD_MSAA;
// D3D12VisResolve::TileListStride
uint VisTileListStride()
{
    const uint2 tiles = ( UnpackSize( TargetSize ) + kVisTileSize - 1u ) / kVisTileSize;
    return ( kVisTileListOffset + tiles.x * tiles.y * 4u + 255u ) & ~255u;
}
#else
static const uint kLists = 1u;
uint VisTileListStride() { return 0u; }
#endif

[numthreads( 1, 1, 1 )]
void CSReset()
{
#ifdef GD_MSAA
    for ( uint r = 0; r < kLists; ++r ) Tiles.Store4( r * VisTileListStride(), uint4( 6u, 0u, 0u, 0u ) );
#else
    Tiles.Store4( 0, uint4( 6u, 0u, 0u, 0u ) );
#endif
}

groupshared uint gsResolve;

[numthreads( 8, 8, 1 )]
void CSClassify( uint3 dt : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex )
{
    if ( gi == 0u ) gsResolve = 0u;
    GroupMemoryBarrierWithGroupSync();
    if ( all( dt.xy < UnpackSize( TargetSize ) ) )
    {
        VisResolveParams p;
        p.Flags = Flags;
        p.WorldOpaqueCount = WorldOpaqueCount;
        p.GpuOpaqueCapacity = GpuOpaqueCapacity;
#ifdef GD_MSAA
        const VIS_TEXTURE vis = GD_HEAP( VisIndex );
        const uint ranks = VisRanks( LoadVisSamples( vis, int2( dt.xy ) ), p );
        if ( ranks != 0u ) InterlockedMax( gsResolve, ranks );
#else
        const Texture2D<uint2> vis = GD_HEAP( VisIndex );
        // Atomic, so the store isn't a shared-memory race (Vulkan GPU-AV flagged the plain "all write 1" store).
        if ( VisResolves( vis.Load( int3( dt.xy, 0 ) ), p ) ) InterlockedOr( gsResolve, 1u );
#endif
    }
    GroupMemoryBarrierWithGroupSync();
    if ( gi == 0u && gsResolve != 0u )
    {
#ifdef GD_MSAA
        for ( uint r = 0; r < gsResolve; ++r )
        {
            const uint list = r * VisTileListStride();
            uint at;
            Tiles.InterlockedAdd( list + 4u, 1u, at );
            Tiles.Store( list + kVisTileListOffset + at * 4u, gid.x | ( gid.y << 16 ) );
        }
#else
        uint slot;
        Tiles.InterlockedAdd( 4u, 1u, slot );
        Tiles.Store( kVisTileListOffset + slot * 4u, gid.x | ( gid.y << 16 ) );
#endif
    }
}
