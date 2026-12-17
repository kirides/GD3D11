// Screen-space planar reflections for the reflective ice (D3D12Sspr.cpp, include/TransparentReflection.hlsl).
// Every backdrop pixel above the plane is mirrored across it and projected; the nearest mirrored point wins each
// half-res texel through an atomic min of (depth key | source texel). No march, so no stepping or smearing.
#include "include/TransparencyFog.hlsl"

cbuffer SsprCB : register( b0 )
{
    float4x4 InvViewProj;   // clip -> world, the inverse of TransparencyFrameData.ReflViewProj
    uint FrameIndex;        // TransparencyFrameData CBV
    uint HashIndex;         // RWTexture2D<uint>, half res
    uint ColorIndex;        // RWTexture2D<float4>, half res: rgb, a = source height above the plane (0 = empty)
    float PlaneY;
    uint SceneIndex;        // backdrop color
    uint DepthIndex;        // backdrop depth (R32_FLOAT)
    uint HalfSize;          // x | y << 16
    uint Pad;
};

static const uint kEmpty = 0xFFFFFFFFu;

uint2 HalfDims() { return uint2( HalfSize & 0xFFFFu, HalfSize >> 16 ); }

float3 WorldAt( uint2 px, float2 fullSize, float raw )
{
    const float2 uv = ( float2( px ) + 0.5 ) / fullSize;
    const float4 w = mul( float4( uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, raw, 1.0 ), InvViewProj );
    return w.xyz / w.w;
}

[numthreads( 8, 8, 1 )]
void CSClear( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= HalfDims() ) ) return;
    RWTexture2D<uint> hash = GD_HEAP( HashIndex );
    hash[id.xy] = kEmpty;
}

// One thread per half-res source texel: 11 bits each for its x and y, 10 for the mirrored depth
[numthreads( 8, 8, 1 )]
void CSProject( uint3 id : SV_DispatchThreadID )
{
    const uint2 halfDims = HalfDims();
    if ( any( id.xy >= halfDims ) ) return;
    GD_HEAP_CB( TransparencyFrameData, cb, FrameIndex );
    const float2 fullSize = float2( cb.ReflViewport & 0xFFFFu, cb.ReflViewport >> 16 );

    const uint2 src = min( id.xy * 2u, uint2( fullSize ) - 1u );
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    const float raw = depthTex.Load( int3( src, 0 ) );
    if ( raw <= 0.0 ) return;   // sky: the shader's sky fallback covers it

    const float3 wpos = WorldAt( src, fullSize, raw );
    const float h = wpos.y - PlaneY;
    if ( h <= 1.0 ) return;     // the ice itself and everything below it
    const float4 clip = mul( float4( wpos.x, PlaneY - h, wpos.z, 1.0 ), cb.ReflViewProj );
    if ( clip.w <= 0.0 ) return;
    const float2 uv = clip.xy / clip.w * float2( 0.5, -0.5 ) + 0.5;
    if ( any( uv < 0.0 ) || any( uv >= 1.0 ) ) return;

    const uint depthKey = uint( saturate( log2( 1.0 + clip.w ) / log2( 1.0 + 100000.0 ) ) * 1023.0 );
    const uint key = ( depthKey << 22 ) | ( min( id.y, 2047u ) << 11 ) | min( id.x, 2047u );
    RWTexture2D<uint> hash = GD_HEAP( HashIndex );
    InterlockedMin( hash[uint2( uv * float2( halfDims ) )], key );
}

// Decodes the winner of each texel; empty texels take a vertical neighbour (stretching leaves gaps along y)
[numthreads( 8, 8, 1 )]
void CSResolve( uint3 id : SV_DispatchThreadID )
{
    const uint2 halfDims = HalfDims();
    if ( any( id.xy >= halfDims ) ) return;
    RWTexture2D<uint> hash = GD_HEAP( HashIndex );
    RWTexture2D<float4> color = GD_HEAP( ColorIndex );

    uint key = hash[id.xy];
    static const int kFill[4] = { -1, 1, -2, 2 };
    [unroll] for ( uint k = 0; k < 4u && key == kEmpty; ++k )
    {
        const int y = int( id.y ) + kFill[k];
        if ( y >= 0 && y < int( halfDims.y ) ) key = hash[uint2( id.x, y )];
    }
    if ( key == kEmpty ) { color[id.xy] = 0.0; return; }

    GD_HEAP_CB( TransparencyFrameData, cb, FrameIndex );
    const float2 fullSize = float2( cb.ReflViewport & 0xFFFFu, cb.ReflViewport >> 16 );
    const uint2 srcHalf = uint2( key & 2047u, ( key >> 11 ) & 2047u );
    const uint2 src = min( srcHalf * 2u, uint2( fullSize ) - 2u );
    Texture2D<float4> scene = GD_HEAP( SceneIndex );
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    float3 rgb = 0.0;
    [unroll] for ( uint j = 0; j < 4u; ++j )
    {
        const float3 c = scene.Load( int3( src + uint2( j & 1u, j >> 1 ), 0 ) ).rgb;
        rgb += all( isfinite( c ) ) ? min( c, 4096.0 ) : 0.0;
    }
    const float h = WorldAt( src, fullSize, depthTex.Load( int3( src, 0 ) ) ).y - PlaneY;
    color[id.xy] = float4( rgb * 0.25, max( h, 1.0 ) );
}
