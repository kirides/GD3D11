// Footprint map and actor-weather probes (D3D12SnowTracks.cpp), bindless: the shared passes of
// include/SnowTracksCore.hlsl (also D3D11's CS_SnowTracks.hlsl) on this renderer's root constants and heap.
//   CSClearRect  empties a rectangle of world texels (the rows/columns that came into the window, or all of it)
//   CSRebase     moves every texel's fill clock down by stRebase (the host moved its base up by as much)
//   CSStamp      one 64x64-texel window (1.6 m) per print
//   CSProbe      sky exposure over a character's head from the rain map, one thread per character

#include "../include/SnowTracksCore.hlsl"

cbuffer SnowTracksCB : register( b0 )
{
    int2  stRect0;        // CSClearRect: first world texel
    int2  stRectSize;     // CSClearRect: size in texels
    int2  stOrigin;       // the window's minimum world texel
    uint  stMap;          // RWTexture2D<uint> footprint map
    uint  stItems;        // StructuredBuffer<float4>: stamps (3 each) from 0, probes (1 each) from stFirst
    uint  stCount;
    float stFill;         // CSStamp: fill clock relative to the map's base
    float stRebase;       // CSRebase: subtracted from every texel
    uint  stRain;         // CSProbe: rain map SRV (R32_FLOAT depth, normal Z)
    uint  stOut;          // CSProbe: RWStructuredBuffer<float> exposure per probe
    uint  stFirst;
    uint2 stPad;               // the matrix starts on its own register anyway (byte 64); explicit so the host matches
    float4x4 stRainViewProj;   // CSProbe: ShadowCB's RainViewProj
};

[numthreads( 8, 8, 1 )]
void CSClearRect( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= uint2( stRectSize ) ) ) return;
    RWTexture2D<uint> map = GD_HEAP( stMap );
    map[StAddress( stRect0 + int2( id.xy ) )] = SNOW_PRINT_EMPTY;
}

[numthreads( 8, 8, 1 )]
void CSRebase( uint3 id : SV_DispatchThreadID )
{
    RWTexture2D<uint> map = GD_HEAP( stMap );
    map[id.xy] = StRebaseTexel( map[id.xy], stRebase );
}

[numthreads( 8, 8, 1 )]
void CSStamp( uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID )
{
    const uint s = group.z;
    if ( s >= stCount ) return;
    StructuredBuffer<float4> items = GD_HEAP( stItems );
    const float4 a = items[s * 3u];
    const float4 b = items[s * 3u + 1u];
    const float4 k = items[s * 3u + 2u];
    const int2 t = StStampTexel( a, group.xy, local.xy );
    if ( !StInWindow( t, stOrigin ) ) return;
    const float shape = StStampDepth( a, b, k, t );
    if ( shape < 0.02 ) return;

    RWTexture2D<uint> map = GD_HEAP( stMap );
    const uint2 at = StAddress( t );
    uint value;
    if ( StStampTexelValue( map[at], shape, stFill, a.z, value ) )
        map[at] = value;
}

[numthreads( 64, 1, 1 )]
void CSProbe( uint3 id : SV_DispatchThreadID )
{
    if ( id.x >= stCount ) return;
    StructuredBuffer<float4> items = GD_HEAP( stItems );
    Texture2D<float> rainMap = GD_HEAP( stRain );
    RWStructuredBuffer<float> outBuf = GD_HEAP( stOut );
    outBuf[id.x] = StProbeExposure( rainMap, stRainViewProj, items[stFirst + id.x] );
}
