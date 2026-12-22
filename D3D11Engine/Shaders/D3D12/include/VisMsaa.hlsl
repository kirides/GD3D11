// The multisampled visibility buffer (GD_MSAA = samples): a pixel is shaded once per triangle that covers any of its
// samples, as the rasterizer would. Pass n of a resolve takes every pixel's n-th such triangle (its rank) and writes that
// triangle's samples; VisClassify.hlsl lists the tiles of each rank, so all but the first run on edges only.
#ifndef D3D12_VISMSAA_HLSL
#define D3D12_VISMSAA_HLSL
#include "VisResolveCommon.hlsl"

typedef Texture2DMS<uint2> VIS_TEXTURE;

static const uint VIS_RS_RANK_SHIFT = 12u;   // Flags: the pass's rank, 3 bits

struct VisSamples { uint2 v[GD_MSAA]; };

VisSamples LoadVisSamples( VIS_TEXTURE vis, int2 px )
{
    VisSamples o;
    [unroll] for ( uint s = 0; s < GD_MSAA; ++s ) o.v[s] = vis.Load( px, s );
    return o;
}

// The samples that hold the same triangle as sample s, or 0 when an earlier sample holds it already.
uint VisSampleMask( VisSamples a, uint s )
{
    uint mask = 0u;
    [unroll] for ( uint t = 0; t < GD_MSAA; ++t )
        if ( all( a.v[t] == a.v[s] ) ) mask |= 1u << t;
    return firstbitlow( mask ) == s ? mask : 0u;
}

// How many triangles of the pass the pixel sees.
uint VisRanks( VisSamples a, VisResolveParams p )
{
    uint n = 0u;
    [unroll] for ( uint s = 0; s < GD_MSAA; ++s )
        if ( VisSampleMask( a, s ) != 0u && VisResolves( a.v[s], p ) ) ++n;
    return n;
}

// The pixel's triangle of the pass's rank and its samples (0: none), and where to shade it: the middle of those samples.
uint2 VisOfRank( VIS_TEXTURE vis, VisResolveParams p, inout float2 pos, out uint coverage )
{
#if GD_MSAA == 2
    static const float2 kSamplePos[GD_MSAA] = { float2( 4, 4 ), float2( -4, -4 ) };
#elif GD_MSAA == 4
    static const float2 kSamplePos[GD_MSAA] = { float2( -2, -6 ), float2( 6, -2 ), float2( -6, 2 ), float2( 2, 6 ) };
#else
    static const float2 kSamplePos[GD_MSAA] = { float2( 1, -3 ), float2( -1, 3 ), float2( 5, 1 ), float2( -3, -5 ),
                                                float2( -5, 5 ), float2( -7, -1 ), float2( 3, 7 ), float2( 7, -7 ) };
#endif
    const VisSamples a = LoadVisSamples( vis, int2( pos ) );
    const uint rank = ( p.Flags >> VIS_RS_RANK_SHIFT ) & 7u;
    coverage = 0u;
    uint2 v = 0u;
    uint n = 0u;
    [unroll] for ( uint s = 0; s < GD_MSAA; ++s )
    {
        const uint mask = VisSampleMask( a, s );
        if ( mask == 0u || !VisResolves( a.v[s], p ) ) continue;
        if ( n == rank ) { v = a.v[s]; coverage = mask; }
        ++n;
    }
    if ( coverage != ( 1u << GD_MSAA ) - 1u && coverage != 0u )
    {
        float2 sum = 0.0;
        [unroll] for ( uint t = 0; t < GD_MSAA; ++t )
            if ( coverage & ( 1u << t ) ) sum += kSamplePos[t];
        pos += sum / ( 16.0 * countbits( coverage ) );
    }
    return v;
}

#endif // D3D12_VISMSAA_HLSL
