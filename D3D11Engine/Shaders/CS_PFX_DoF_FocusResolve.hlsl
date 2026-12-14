//--------------------------------------------------------------------------------------
// Compute Shader - Depth of Field Focus Resolve
// Samples depth in a disc around screen center and temporally smooths the result
// Writes to a 1x1 R32_FLOAT UAV storing the linearized focus distance
//--------------------------------------------------------------------------------------

#include "DepthReconstruction.h"

cbuffer DepthOfFieldConstantBuffer : register( b0 )
{
    float DoF_FocusDistance;
    float DoF_FocusRange;
    float DoF_BokehRadius;
    float DoF_MaxBlur;

    float4 DoF_ProjParams;
    float DoF_NearPlane;
    float DoF_FarPlane;
    float DoF_Pad;
    float DoF_Pad2;
};

SamplerState SS_Linear : register( s0 );
Texture2D TX_Depth : register( t0 );
Texture2D TX_PrevFocus : register( t1 ); // 1x1 R32_FLOAT from previous frame

RWTexture2D<float> OutputFocus : register( u0 );

float LinearizeDepth( float d )
{
    // Sky (depth 0) sits at a finite 1e6 so the focus can converge onto it.
    return LinearizeDepthReverseZInfinite( max( d, 1e-6f ) );
}

[numthreads(1, 1, 1)]
void CSMain( uint3 DTid : SV_DispatchThreadID )
{
    static const float2 offsets[13] = {
        float2( 0.000,  0.000),
        float2(-0.035,  0.000), float2( 0.035,  0.000),
        float2( 0.000, -0.035), float2( 0.000,  0.035),
        float2(-0.025, -0.025), float2( 0.025, -0.025),
        float2(-0.025,  0.025), float2( 0.025,  0.025),
        float2(-0.060,  0.000), float2( 0.060,  0.000),
        float2( 0.000, -0.060), float2( 0.000,  0.060),
    };

    static const float weights[13] = {
        0.20,
        0.08, 0.08,
        0.08, 0.08,
        0.06, 0.06,
        0.06, 0.06,
        0.04, 0.04,
        0.04, 0.04,
    };

    float targetDepth = 0.0;
    float totalWeight = 0.0;
    [unroll]
    for ( int i = 0; i < 13; i++ )
    {
        float2 uv = float2( 0.5, 0.5 ) + offsets[i];
        float d = TX_Depth.SampleLevel( SS_Linear, uv, 0 ).r;
        targetDepth += max( d, 1e-6f ) * weights[i];
        totalWeight += weights[i];
    }
    // Average the 1/z device depth and linearize once (harmonic mean of distance): the arithmetic mean of linear
    // distance let one sky tap (1e6) throw the focus to 40000+. Pure sky still lands on 1e6.
    targetDepth = LinearizeDepth( targetDepth / totalWeight );

    float prevFocus = TX_PrevFocus.SampleLevel( SS_Linear, float2( 0.5, 0.5 ), 0 ).r;

    // First frame: no previous data
    if ( prevFocus <= 0.0 )
    {
        OutputFocus[uint2(0,0)] = targetDepth;
        return;
    }

    // Adaptive smoothing
    // Relative term damps near-focus jitter; the FocusRange term keeps far jumps (sky) from crawling.
    float absDiff = abs( targetDepth - prevFocus );
    float relDiff = max( absDiff / max( prevFocus, 1.0 ), absDiff / DoF_FocusRange );
    float smoothing = mad(saturate( relDiff * 2.0 ), 0.20 - 0.015, 0.015);

    float newFocus = lerp( prevFocus, targetDepth, smoothing );

    OutputFocus[uint2(0,0)] = newFocus;
}
