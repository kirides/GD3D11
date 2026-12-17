//--------------------------------------------------------------------------------------
// The editor's selection outline (D3D12VisOutline.cpp), from the visibility buffer.
//
// CSVisOutline, after the prepass: names every pixel's object the way the editor's pick does and writes an ID where
// it is the selected or the hovered one: class << 30 (1 hovered, 2 selected) | the pixel's triangle, 0 elsewhere.
//   world meshes   the triangle's first vertex lies in the mesh's range of the wrapped world vertex buffer
//   VOBs           the instance sits where the VOB does (the translation of its world matrix)
//   skinned meshes the CPU lists the skeletal and attachment commands this frame emitted for the model, and
//                  for a still MOB drawn from the GPU scene, where its node meshes sit
// PSOutline, over the finished image: an outer outline around each class, the triangle edges inside it, and a
// faint tint, so the selection reads at any distance and through any lighting.
//--------------------------------------------------------------------------------------
#include "include/VisTriangle.hlsl"
#include "include/VertexFetch.hlsl"
#include "../include/PackedSize.h"

// One entry per class, D3D12VisOutline::Entry: Kind, WorldLo, WorldHi, SkelCount, AttachCount, PosCount @0;
// Pos[16] (float4) @32; Skel[32] @288; Attach[32] (index << 16 | instance) @416.
static const uint kOutlineEntryStride = 544u;
static const uint kOutlineMaxList = 32u;
static const uint kOutlineMaxPos = 16u;
static const uint kOutlineWorld = 1u, kOutlineVob = 2u, kOutlineSkel = 3u;

cbuffer VisOutlineCB : register( b0 )
{
    uint VisIndex;         // SRV heap slot of the visibility buffer
    uint OutIndex;         // UAV heap slot of the outline IDs (R32_UINT)
    uint TargetSize;       // render resolution (PackSize)
    uint Flags;            // VIS_SRC_* (include/VisTriangle.hlsl)
    uint InstanceStride;   // VobInstanceInfo bytes in the instance streams
    uint BackSize;         // PSOutline: the display resolution (PackSize)
};

ByteAddressBuffer Entries : register( t12 );

bool InList( uint entry, uint at, uint count, uint value )
{
    for ( uint i = 0; i < min( count, kOutlineMaxList ); ++i )
        if ( Entries.Load( entry + at + i * 4u ) == value ) return true;
    return false;
}

bool Matches( uint entry, uint2 v )
{
    const uint want = Entries.Load( entry );
    if ( want == 0u ) return false;
    const uint kind = VisKind( v );
    const uint index = VisDraw( v );

    if ( want == kOutlineWorld )
    {
        uint3 tri;
        if ( kind == kVisKindWorld )                                          tri = VisWorldTriangle( VisWorldArgs, VisWorldIb, index, v.y );
        else if ( kind == kVisKindWorldGpu && ( Flags & VIS_SRC_EARLY ) )     tri = VisWorldTriangle( VisEarlyArgs, VisEarlyIb, index, v.y );
        else if ( kind == kVisKindWorldGpuLate && ( Flags & VIS_SRC_LATE ) )  tri = VisWorldTriangle( VisLateArgs, VisLateIb, index, v.y );
        else return false;
        return tri.x >= Entries.Load( entry + 4u ) && tri.x < Entries.Load( entry + 8u );
    }
    if ( want == kOutlineSkel )
    {
        if ( kind == kVisKindSkeletal && ( Flags & VIS_SRC_SKEL ) )
            return InList( entry, 288u, Entries.Load( entry + 12u ), index );
        if ( kind == kVisKindAttach && ( Flags & VIS_SRC_ATTACH ) )
            return InList( entry, 416u, Entries.Load( entry + 16u ), ( index << 16 ) | ( v.y >> kVisInstanceShift ) );
    }

    // VOBs, and a still MOB's snapshot node meshes: the instance's translation is one of the listed positions.
    const uint posCount = min( Entries.Load( entry + 20u ), kOutlineMaxPos );
    if ( posCount == 0u ) return false;
    uint startIndex, instanceBase;
    int baseVertex;
    if ( kind == kVisKindVob && ( Flags & VIS_SRC_VOBS ) )            VisVobCommand( VisVobArgs, index, startIndex, baseVertex, instanceBase );
    else if ( kind == kVisKindVobScene && ( Flags & VIS_SRC_SCENE ) ) VisVobCommand( VisSceneArgs, index, startIndex, baseVertex, instanceBase );
    else return false;
    const VobInstance inst = LoadVobInstance( VisVobInst, InstanceStride, VisVobInstance( instanceBase, v.y >> kVisInstanceShift ) );
    const float3 at = float3( inst.world[0].w, inst.world[1].w, inst.world[2].w );
    for ( uint i = 0; i < posCount; ++i )
    {
        const float3 d = at - asfloat( Entries.Load3( entry + 32u + i * 16u ) );
        if ( dot( d, d ) < 0.25 ) return true;
    }
    return false;
}

uint TriangleId( uint2 v )
{
    uint x = v.x * 0x9E3779B9u ^ v.y;
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15;
    return max( x & 0x3FFFFFFFu, 1u );
}

[numthreads( 8, 8, 1 )]
void CSVisOutline( uint3 tid : SV_DispatchThreadID )
{
    if ( any( tid.xy >= UnpackSize( TargetSize ) ) ) return;
    Texture2D<uint2> vis = GD_HEAP( VisIndex );
    RWTexture2D<uint> ids = GD_HEAP( OutIndex );
    const uint2 v = vis.Load( int3( tid.xy, 0 ) );
    uint id = 0u;
    if ( VisKind( v ) != kVisKindNone )
    {
        if ( Matches( 0u, v ) )                       id = ( 2u << 30 ) | TriangleId( v );   // selected
        else if ( Matches( kOutlineEntryStride, v ) ) id = ( 1u << 30 ) | TriangleId( v );   // hovered
    }
    ids[tid.xy] = id;
}

//--------------------------------------------------------------------------------------

struct VS_OUT { float4 pos : SV_POSITION; };

VS_OUT VSFullscreen( uint vid : SV_VertexID )
{
    VS_OUT o;
    const float2 uv = float2( ( vid << 1 ) & 2, vid & 2 );
    o.pos = float4( uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

uint IdAt( Texture2D<uint> ids, int2 bb )
{
    const uint2 size = UnpackSize( TargetSize ), back = UnpackSize( BackSize );
    bb = clamp( bb, int2( 0, 0 ), int2( back ) - 1 );
    const uint2 px = min( uint2( ( float2( bb ) + 0.5 ) * float2( size ) / float2( back ) ), size - 1u );
    return ids.Load( int3( px, 0 ) );
}

float3 ClassColor( uint cls )
{
    return cls >= 2u ? float3( 1.0, 0.55, 0.12 ) : float3( 0.85, 0.92, 1.0 );
}

float4 PSOutline( VS_OUT i ) : SV_TARGET
{
    Texture2D<uint> ids = GD_HEAP( OutIndex );
    const int2 p = int2( i.pos.xy );
    const uint c = IdAt( ids, p );
    const uint cls = c >> 30;

    if ( cls == 0u )
    {
        // Outside: the outline, two pixels wide, in the colour of the strongest class around.
        uint best = 0u;
        [unroll] for ( int y = -2; y <= 2; ++y )
            [unroll] for ( int x = -2; x <= 2; ++x )
            {
                if ( x * x + y * y > 5 ) continue;
                best = max( best, IdAt( ids, p + int2( x, y ) ) >> 30 );
            }
        if ( best == 0u ) discard;
        return float4( ClassColor( best ), 1.0 );
    }

    // Inside: the triangle edges, and a light tint.
    const uint r = IdAt( ids, p + int2( 1, 0 ) ), d = IdAt( ids, p + int2( 0, 1 ) );
    if ( r != c || d != c ) return float4( ClassColor( cls ), 0.6 );
    return float4( ClassColor( cls ), 0.1 );
}
