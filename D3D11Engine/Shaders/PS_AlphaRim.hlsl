// Soft edges of alpha-tested geometry (SoftAlphaEdges). The geometry pass keeps the texels at or above FF_AlphaRef; this
// draws the same meshes again after the fog and blends the texels below it, in the lit, fogged colour of the nearest solid pixel.
#include "FFConstantBuffer.h"

SamplerState SS_Linear : register( s0 );
Texture2D TX_Texture0 : register( t0 );
Texture2D TX_Scene    : register( t1 );   // the scene before this pass
Texture2D<float> TX_Depth : register( t2 );

struct PS_INPUT
{
    float2 vTexcoord        : TEXCOORD0;
    float2 vTexcoord2       : TEXCOORD1;
    float4 vDiffuse         : TEXCOORD2;
    float3 vNormalVS        : TEXCOORD4;
    float3 vViewPosition    : TEXCOORD5;
    float4 vCurrClipPos     : TEXCOORD6;
    float4 vPrevClipPos     : TEXCOORD7;
    float4 vTangent         : TEXCOORD3;
    float4 vPosition        : SV_POSITION;
};

static const float kRimMinAlpha = 1.0f / 16.0f;   // DXT3's alpha step
static const float kRimMaxPixels = 8.0f;

// The colour there with weight 1 if it is this surface's solid part, else 0. Reversed-Z depth is linear in screen space, so
// depthGrad predicts the surface's own depth at the other pixel.
float4 SolidPixel( float2 pixel, float2 offset, float depth, float2 depthGrad )
{
    const int3 p = int3( int2( pixel + offset ), 0 );
    const float expected = depth + dot( depthGrad, float2( p.xy ) + 0.5f - pixel );
    return abs( TX_Depth.Load( p ) - expected ) < 0.01f * depth ? float4( TX_Scene.Load( p ).rgb, 1.0f ) : 0.0f;
}

float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
    const float a = TX_Texture0.Sample( SS_Linear, Input.vTexcoord ).a;
    const float2 grad = float2( ddx( a ), ddy( a ) );
    const float depth = Input.vPosition.z;
    const float2 depthGrad = float2( ddx( depth ), ddy( depth ) );
    clip( a < FF_AlphaRef ? a - kRimMinAlpha : -1.0f );

    const float slope = max( length( grad ), 1e-4f );
    const float2 dir = grad / slope;
    const float reach = ( FF_AlphaRef - a ) / slope;
    clip( kRimMaxPixels - reach );

    // The touching pixels, so the rim continues the edge texels' (often dark) colour; only a wider rim looks further
    float4 sum = 0.0f;
    [unroll] for ( int y = -1; y <= 1; ++y )
        [unroll] for ( int x = -1; x <= 1; ++x )
            if ( x != 0 || y != 0 ) sum += SolidPixel( Input.vPosition.xy, float2( x, y ), depth, depthGrad ) * ( x == 0 || y == 0 ? 1.0f : 0.5f );
    [branch] if ( sum.a < 0.4f )
    {
        sum = SolidPixel( Input.vPosition.xy, dir * ( reach + 0.75f ), depth, depthGrad )
            + SolidPixel( Input.vPosition.xy, dir * ( reach + 1.75f ), depth, depthGrad );
    }
    clip( sum.a - 0.4f );

    const float x2 = saturate( a / FF_AlphaRef );
    return float4( sum.rgb / sum.a, x2 * x2 );   // reaches 1 where the solid part starts, as D3D12's AlphaRim.hlsl
}
