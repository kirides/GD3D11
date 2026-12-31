// Resolves the multisampled linear HDR scene colour (D3D12Msaa.cpp). Weights: include/MsaaEdge.hlsl.
cbuffer MsaaResolveCB : register(b0)
{
    uint SceneIndex;         // multisampled colour
    uint MsaaDepthIndex;     // PSResolveWater from here on: multisampled depth, with the water
    uint DepthIndex;         // scene depth with the water
    uint OpaqueDepthIndex;   // scene depth before the water
    uint WaterGateIndex;     // SsrGate.hlsl's gate + 1 when it limited the copy OpaqueDepthIndex names, 0 = a whole copy
};

float4 VSFullscreen( uint vid : SV_VertexID ) : SV_POSITION
{
    const float2 uv = float2( ( vid << 1 ) & 2, vid & 2 );
    return float4( uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
}

#ifndef GD_MSAA
#define GD_MSAA 4
#endif
#include "include/MsaaEdge.hlsl"

float4 ResolvePixel( int2 px )
{
    Texture2DMS<float4> scene = GD_HEAP( SceneIndex );
    float3 rgb = 0.0;
    float a = 0.0, weights = 0.0;
    [unroll]
    for ( int s = 0; s < GD_MSAA; ++s )
    {
        const float4 c = scene.Load( px, s );
        const float w = MsaaResolveWeight( c.rgb );
        rgb += c.rgb * w;
        a += c.a;
        weights += w;
    }
    return float4( rgb / weights, a / GD_MSAA );
}

float4 PSResolve( float4 pos : SV_POSITION ) : SV_TARGET { return ResolvePixel( int2( pos.xy ) ); }

bool WaterAt( int2 px )
{
    Texture2D<float> depth = GD_HEAP( DepthIndex );
    Texture2D<float> opaque = GD_HEAP( OpaqueDepthIndex );
    return depth.Load( int3( px, 0 ) ) > opaque.Load( int3( px, 0 ) );
}

// The pixels the multisampled water draw changed: those with water at their centre, and the edges next to them. The
// others keep what was drawn over the first resolve (decals).
float4 PSResolveWater( float4 pos : SV_POSITION ) : SV_TARGET
{
    const int2 px = int2( pos.xy );
    // The gated copy ends below the lowest row with visible water, and is missing without any
    [branch] if ( WaterGateIndex != 0u )
    {
        RWByteAddressBuffer gate = GD_HEAP( WaterGateIndex - 1u );
        const uint rows = gate.Load( 36 );
        if ( rows == 0u || uint( px.y ) > rows ) discard;
    }
    bool water = WaterAt( px );
    [branch] if ( !water )
    {
        Texture2D<float> depth = GD_HEAP( DepthIndex );
        float d[GD_MSAA];
        [branch] if ( MsaaEdgeDepths( MsaaDepthIndex, px, depth.Load( int3( px, 0 ) ), d ) )
            for ( int i = 0; i < 9; ++i ) water = water || WaterAt( px + int2( i % 3, i / 3 ) - 1 );
    }
    if ( !water ) discard;
    return ResolvePixel( px );
}
