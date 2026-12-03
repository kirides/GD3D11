//--------------------------------------------------------------------------------------
// Tile classification for the visibility-buffer world resolve (D3D12VisResolve.cpp). One group per 8x8 tile: a
// tile with any pixel the resolve shades is appended to the list, and the list's length is the instance count of
// the indirect draw that resolves it (one quad per tile). Sky, water and tiles of nothing but VOBs, NPCs or
// alpha-tested world run nothing.
//
// Buffer (u0): DrawInstanced arguments { 6, tile count, 0, 0 }, then one uint per tile (x | y << 16).
//--------------------------------------------------------------------------------------
#include "include/VisResolveCommon.hlsl"

cbuffer VisClassifyCB : register( b0 )
{
    uint VisIndex;           // SRV heap slot of the visibility buffer
    uint Width;
    uint Height;
    uint Flags;              // VIS_RS_*
    uint WorldOpaqueCount;
    uint GpuOpaqueCapacity;
};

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
    if ( all( dt.xy < uint2( Width, Height ) ) )
    {
        const Texture2D<uint2> vis = GD_HEAP( VisIndex );
        VisResolveParams p;
        p.Flags = Flags;
        p.WorldOpaqueCount = WorldOpaqueCount;
        p.GpuOpaqueCapacity = GpuOpaqueCapacity;
        if ( VisResolvesWorld( vis.Load( int3( dt.xy, 0 ) ), p ) ) gsResolve = 1u;   // a benign race: all write 1
    }
    GroupMemoryBarrierWithGroupSync();
    if ( gi == 0u && gsResolve != 0u )
    {
        uint slot;
        Tiles.InterlockedAdd( 4u, 1u, slot );
        Tiles.Store( kVisTileListOffset + slot * 4u, gid.x | ( gid.y << 16 ) );
    }
}
