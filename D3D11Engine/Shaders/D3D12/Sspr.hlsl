// Screen-space planar reflections for the reflective ice (D3D12Sspr.cpp, include/TransparentReflection.hlsl).
// Every backdrop texel above the plane is mirrored across it and projected; the nearest mirrored point wins each
// half-res texel through an atomic min of (depth key | source texel). No march, so no stepping or smearing.
// The result is premultiplied by coverage and mipped, so the ice blurs it by distance with one trilinear fetch.
#include "include/TransparencyFog.hlsl"

cbuffer SsprCB : register( b0 )
{
    float4x4 InvViewProj;   // clip -> world, the inverse of TransparencyFrameData.ReflViewProj
    uint FrameIndex;        // TransparencyFrameData CBV
    uint HashIndex;         // RWStructuredBuffer<uint>, one key per half-res texel (image atomics need R32 formats)
    uint ColorIndex;        // RWTexture2D<float4>: CSResolve mip 0; CSDownsample the mip it writes
    float PlaneY;
    uint SceneIndex;        // backdrop color; CSDownsample: the mip it reads (UAV)
    uint DepthIndex;        // backdrop depth (R32_FLOAT)
    uint HalfSize;          // x | y << 16: the texture CSClear..CSResolve write; CSDownsample: its output mip
    uint HeightIndex;       // RWTexture2D<float>: height of the mirrored source above the plane, 0 = empty
};

static const uint kEmpty = 0xFFFFFFFFu;

uint2 HalfDims() { return uint2( HalfSize & 0xFFFFu, HalfSize >> 16 ); }
uint HashAt( uint2 p ) { return p.y * HalfDims().x + p.x; }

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
    RWStructuredBuffer<uint> hash = GD_HEAP( HashIndex );
    hash[HashAt( id.xy )] = kEmpty;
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
    RWStructuredBuffer<uint> hash = GD_HEAP( HashIndex );
    uint previous;
    InterlockedMin( hash[HashAt( min( uint2( uv * float2( halfDims ) ), halfDims - 1u ) )], key, previous );
}

// Decodes the winner of each texel; empty texels take a vertical neighbour (stretching leaves gaps along y)
[numthreads( 8, 8, 1 )]
void CSResolve( uint3 id : SV_DispatchThreadID )
{
    const uint2 halfDims = HalfDims();
    if ( any( id.xy >= halfDims ) ) return;
    RWStructuredBuffer<uint> hash = GD_HEAP( HashIndex );
    RWTexture2D<float4> color = GD_HEAP( ColorIndex );
    RWTexture2D<float> height = GD_HEAP( HeightIndex );

    uint key = hash[HashAt( id.xy )];
    static const int kFill[4] = { -1, 1, -2, 2 };
    [unroll] for ( uint k = 0; k < 4u; ++k )
    {
        const int y = int( id.y ) + kFill[k];
        if ( key == kEmpty && y >= 0 && y < int( halfDims.y ) ) key = hash[HashAt( uint2( id.x, y ) )];
    }
    if ( key == kEmpty ) { color[id.xy] = 0.0; height[id.xy] = 0.0; return; }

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
    color[id.xy] = float4( rgb * 0.25, 1.0 );   // premultiplied: a = coverage
    height[id.xy] = max( WorldAt( src, fullSize, depthTex.Load( int3( src, 0 ) ) ).y - PlaneY, 1.0 );
}

// One mip from the one above: a 2x2 box of premultiplied color keeps holes out of the average
[numthreads( 8, 8, 1 )]
void CSDownsample( uint3 id : SV_DispatchThreadID )
{
    const uint2 dims = HalfDims();
    if ( any( id.xy >= dims ) ) return;
    RWTexture2D<float4> src = GD_HEAP( SceneIndex );
    RWTexture2D<float4> dst = GD_HEAP( ColorIndex );
    uint2 srcDims;
    src.GetDimensions( srcDims.x, srcDims.y );
    float4 sum = 0.0;
    [unroll] for ( uint j = 0; j < 4u; ++j )
        sum += src[min( id.xy * 2u + uint2( j & 1u, j >> 1 ), srcDims - 1u )];
    dst[id.xy] = sum * 0.25;
}
