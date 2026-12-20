#ifndef D3D12_VISRESOLVECOMMON_HLSL
#define D3D12_VISRESOLVECOMMON_HLSL
// What the visibility-buffer resolve shades, shared by its tile classification (VisClassify.hlsl) and the resolves
// themselves (VisResolve.hlsl, VisResolveVob.hlsl) so both agree pixel for pixel. The world pass takes the opaque
// world commands; alpha-tested and height (POM) materials sit behind the opaque ones in each list and stay forward.
// The VOB pass (VIS_RS_PASS_VOB) takes instanced VOBs and node attachments, the skeletal pass (VIS_RS_PASS_SKEL)
// the skinned meshes, the snow pass (VIS_RS_PASS_SNOW) the snow sheet: each kind draws with one pixel shader, which alpha-tests what the prepass alpha-tested
// already, so all of them resolve. The forward lit pass skips whatever a pass resolved.
#include "VisBuffer.hlsl"

static const uint VIS_RS_EARLY = 1u;   // = VIS_SRC_EARLY: D3D12GpuWorld main view this frame
static const uint VIS_RS_LATE  = 2u;   // = VIS_SRC_LATE: its late phase
static const uint VIS_RS_CPU   = 4u;   // the CPU-built world list
static const uint VIS_RS_VOBS  = 8u;   // the CPU-built VOB list
static const uint VIS_RS_SCENE = 16u;  // the GPU scene list
static const uint VIS_RS_ATTACH = 32u; // node attachments
static const uint VIS_RS_SKEL  = 64u;  // skinned meshes
static const uint VIS_RS_PASS_VOB  = 1u << 8;   // the VOB pass rather than the world one
static const uint VIS_RS_PASS_SKEL = 1u << 9;   // the skeletal pass
static const uint VIS_RS_PASS_SNOW = 1u << 10;  // the snow sheet's pass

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

bool VisResolves( uint2 v, VisResolveParams p )
{
    const uint kind = VisKind( v );
    if ( p.Flags & VIS_RS_PASS_SNOW ) return kind == kVisKindSnow;
    if ( p.Flags & VIS_RS_PASS_SKEL ) return kind == kVisKindSkeletal && ( p.Flags & VIS_RS_SKEL ) != 0u;
    if ( !( p.Flags & VIS_RS_PASS_VOB ) ) return VisResolvesWorld( v, p );
    if ( kind == kVisKindVob ) return ( p.Flags & VIS_RS_VOBS ) != 0u;
    if ( kind == kVisKindVobScene ) return ( p.Flags & VIS_RS_SCENE ) != 0u;
    if ( kind == kVisKindAttach ) return ( p.Flags & VIS_RS_ATTACH ) != 0u;
    return false;
}

// -VISMATSTATS (D3D12VisResolve.cpp builds the resolves with VIS_MAT_STATS=1): Flags >> VIS_RS_STATS_SHIFT is the heap
// slot of a RWByteAddressBuffer that counts, per pass (world, VOB, attachment, skeletal; 16 bytes each): waves, shaded
// lanes, distinct materials summed over the waves, and waves with more than one material. A material is the
// (diffuse, normal, ORM) index triple that include/MaterialFetch.hlsl keys its loop on.
static const uint VIS_RS_STATS_SHIFT = 16u;

#if VIS_MAT_STATS
void VisMaterialStats( uint flags, uint3 key )
{
    const uint slot = flags >> VIS_RS_STATS_SHIFT;
    [branch] if ( slot == 0u || IsHelperLane() ) return;
    uint distinct = 0u;
    [loop] for ( uint n = 0u; n < 128u; ++n )
    {
        ++distinct;
        if ( all( key == WaveReadLaneFirst( key ) ) ) break;
    }
    const uint materials = WaveActiveMax( distinct );
    const uint lanes = WaveActiveCountBits( true );
    if ( WaveIsFirstLane() )
    {
        const uint pass = ( flags & VIS_RS_PASS_SKEL ) ? 3u : ( flags & VIS_RS_PASS_VOB ) ? ( ( flags & VIS_RS_ATTACH ) ? 2u : 1u ) : 0u;
        RWByteAddressBuffer stats = ResourceDescriptorHeap[slot];
        stats.InterlockedAdd( pass * 16u + 0u, 1u );
        stats.InterlockedAdd( pass * 16u + 4u, lanes );
        stats.InterlockedAdd( pass * 16u + 8u, materials );
        if ( materials > 1u ) stats.InterlockedAdd( pass * 16u + 12u, 1u );
    }
}
#define VIS_MATERIAL_STATS( flags ) VisMaterialStats( flags, uint3( MatDiffuseIndex, MatNormalIndex, MatOrmIndex ) )
#else
#define VIS_MATERIAL_STATS( flags )
#endif

static const uint kVisTileSize = 8u;
static const uint kVisTileListOffset = 16u;   // the tile list follows the indirect draw arguments

#endif
