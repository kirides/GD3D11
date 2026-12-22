// Resolves the multisampled linear HDR scene colour (D3D12Msaa.cpp). Weights: include/MsaaEdge.hlsl.
cbuffer MsaaResolveCB : register(b0) { uint SceneIndex; };

float4 VSFullscreen( uint vid : SV_VertexID ) : SV_POSITION
{
    const float2 uv = float2( ( vid << 1 ) & 2, vid & 2 );
    return float4( uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
}

#ifndef GD_MSAA
#define GD_MSAA 4
#endif
#include "include/MsaaEdge.hlsl"

float4 PSResolve( float4 pos : SV_POSITION ) : SV_TARGET
{
    Texture2DMS<float4> scene = GD_HEAP( SceneIndex );
    float3 rgb = 0.0;
    float a = 0.0, weights = 0.0;
    [unroll]
    for ( int s = 0; s < GD_MSAA; ++s )
    {
        const float4 c = scene.Load( int2( pos.xy ), s );
        const float w = MsaaResolveWeight( c.rgb );
        rgb += c.rgb * w;
        a += c.a;
        weights += w;
    }
    return float4( rgb / weights, a / GD_MSAA );
}
