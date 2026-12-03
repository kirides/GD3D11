#ifndef D3D12_VISRESOLVECOMMON_HLSL
#define D3D12_VISRESOLVECOMMON_HLSL
// What the visibility-buffer world resolve shades, shared by its tile classification (VisClassify.hlsl) and the
// resolve itself (VisResolve.hlsl) so both agree pixel for pixel: the opaque world commands, which the forward
// lit pass then skips. Alpha-tested and height (POM) materials sit behind the opaque ones in each list and stay
// forward, like every other kind.
#include "VisBuffer.hlsl"

static const uint VIS_RS_EARLY = 1u;   // = VIS_SRC_EARLY: D3D12GpuWorld main view this frame
static const uint VIS_RS_LATE  = 2u;   // = VIS_SRC_LATE: its late phase
static const uint VIS_RS_CPU   = 4u;   // the CPU-built world list

struct VisResolveParams
{
    uint Flags;
    uint WorldOpaqueCount;   // CPU list: commands [0, this) are opaque
    uint GpuOpaqueCapacity;  // D3D12GpuWorld lists: commands [0, this) are opaque, the alpha-tested list follows
};

bool VisResolvesWorld( uint2 v, VisResolveParams p )
{
    const uint kind = VisKind( v ), index = VisDraw( v );
    if ( kind == kVisKindWorld ) return ( p.Flags & VIS_RS_CPU ) != 0u && index < p.WorldOpaqueCount;
    if ( kind == kVisKindWorldGpu ) return ( p.Flags & VIS_RS_EARLY ) != 0u && index < p.GpuOpaqueCapacity;
    if ( kind == kVisKindWorldGpuLate ) return ( p.Flags & VIS_RS_LATE ) != 0u && index < p.GpuOpaqueCapacity;
    return false;
}

static const uint kVisTileSize = 8u;
static const uint kVisTileListOffset = 16u;   // the tile list follows the indirect draw arguments

#endif
