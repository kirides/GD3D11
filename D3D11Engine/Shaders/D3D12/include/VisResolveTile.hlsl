#ifndef D3D12_VISRESOLVETILE_HLSL
#define D3D12_VISRESOLVETILE_HLSL
// The vertex half of a visibility-buffer resolve pass: one quad per tile of VisClassify.hlsl's list. Include after
// the pass's cbuffer, which names the packed target size TargetSize.
#include "VisResolveCommon.hlsl"
#include "../../include/PackedSize.h"

ByteAddressBuffer VisTiles : register( t12 );   // VisClassify.hlsl's list

struct VS_RESOLVE_OUT { float4 pos : SV_Position; };

// VIS_FETCH: the draw key and primitive this quad shades at the pixel; leaves the shader when the pass has none there.
// With MSAA it is the triangle of the pass's rank, on the samples it covers, and input.pos moves among those.
#ifdef GD_MSAA
#include "VisMsaa.hlsl"
#include "MsaaCoverage.hlsl"
#define VIS_FETCH( v, input, params ) \
    const uint2 v = VisOfRank( GD_HEAP( VisIndex ), params, input.pos.xy, msaaCoverage ); \
    if ( msaaCoverage == 0u ) discard;
#else
#define VIS_FETCH( v, input, params ) \
    const Texture2D<uint2> visTex = GD_HEAP( VisIndex ); \
    const uint2 v = visTex.Load( int3( int2( input.pos.xy ), 0 ) ); \
    if ( !VisResolves( v, params ) ) discard;
#ifndef MSAA_COVERAGE_OUT
#define MSAA_COVERAGE_OUT
#endif
#endif

// Instance = tile; six vertices = its two triangles.
VS_RESOLVE_OUT VSResolveTile( uint vid : SV_VertexID, uint iid : SV_InstanceID )
{
    const uint packed = VisTiles.Load( kVisTileListOffset + iid * 4u );
    const uint2 corner = uint2( ( 0x32u >> vid ) & 1u, ( 0x2Cu >> vid ) & 1u );
    const uint2 size = UnpackSize( TargetSize );
    const uint2 px = min( ( UnpackSize( packed ) + corner ) * kVisTileSize, size );
    VS_RESOLVE_OUT o;
    o.pos = float4( float2( px ) / float2( size ) * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 ), 0.0, 1.0 );
    return o;
}

// The pixel's perspective-correct barycentrics from the triangle's clip (x, y, w), and their screen derivatives:
// b is proportional to the inverse of the matrix with those as columns applied to (ndc, 1). Its rows are cross
// products, which stays exact for triangles that cross the camera plane; f is linear in ndc.
void VisBarycentrics( float2 pixel, float3 hc0, float3 hc1, float3 hc2, out float3 b, out float3 bdx, out float3 bdy )
{
    const float2 size = float2( UnpackSize( TargetSize ) );
    const float2 ndc = pixel / size * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 );
    const float3 r0 = cross( hc1, hc2 ), r1 = cross( hc2, hc0 ), r2 = cross( hc0, hc1 );
    const float3 p = float3( ndc, 1.0 );
    const float3 f = float3( dot( r0, p ), dot( r1, p ), dot( r2, p ) );
    const float invS = 1.0 / ( f.x + f.y + f.z );
    b = f * invS;
    const float3 fdx = float3( r0.x, r1.x, r2.x ) * ( 2.0 / size.x );    // per pixel step right
    const float3 fdy = float3( r0.y, r1.y, r2.y ) * ( -2.0 / size.y );  // per pixel step down
    bdx = ( fdx - b * ( fdx.x + fdx.y + fdx.z ) ) * invS;
    bdy = ( fdy - b * ( fdy.x + fdy.y + fdy.z ) ) * invS;
}

float3 VisBary3( float3 b, float3 a0, float3 a1, float3 a2 ) { return a0 + b.y * ( a1 - a0 ) + b.z * ( a2 - a0 ); }
float4 VisBary4( float3 b, float4 a0, float4 a1, float4 a2 ) { return a0 * b.x + a1 * b.y + a2 * b.z; }

#endif
