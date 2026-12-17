// Dynamic exposure (auto-exposure), level 1: parallel-reduces the finished HDR scene color to one average
// luminance partial-sum per 16x16 thread group. Mirrors D3D11's PS_PFX_LumConvert (per-pixel luminance) plus
// the GenerateMips box-filter it relied on to average down to a 1x1 texel — here the whole first reduction
// step happens in one compute dispatch instead of a mip chain. CS_LumAdapt.hlsl finishes the reduction and
// applies temporal adaptation.
cbuffer LumReduceCB : register(b0)
{
    uint Width; uint Height; uint NumGroupsX; uint _pad;
    // Bloom folded into the tonemap (D3D12PostFX.cpp RenderBloom): metered as part of the scene. 0 = none.
    float BloomIntensity; uint BloomIndex; uint2 _pad2;
};
Texture2D SceneHDR : register(t0);
RWStructuredBuffer<float2> PartialSums : register(u0);   // per-group {sum, count}

// Numerical floor only. This used to be 0.05 (D3D11 PS_PFX_LumConvert's floor), applied PER PIXEL and therefore
// baked into the average: every black pixel metered as 0.05, so the whole dark half of the range collapsed and a
// torchless cave measured no darker than a dim room — the meter saturated and auto-exposure handed it the maximum
// boost. The floor belongs on the FINAL adapted value (CS_LumAdapt) and on the exposure multiplier itself
// (AutoExposureMin/Max), not on individual samples; all this needs to do is keep the value away from zero.
static const float MIN_LUM = 1e-4;
static const float3 LUM_CONVERT = float3( 0.333, 0.333, 0.333 );

groupshared float gs_sum[256];
groupshared float gs_count[256];

// Metered luminance of one colour; Inf/NaN as black, finite values capped (see CSMain).
float MeterLum( float3 color )
{
    float lum = dot( color, LUM_CONVERT );
    return ( ( asuint( lum ) & 0x7F800000u ) == 0x7F800000u ) ? MIN_LUM : clamp( lum, MIN_LUM, 65504.0 );
}

SamplerState SS_LinearClamp : register( s0 );

// The folded bloom at a screen position (0 when the bloom went onto the scene colour itself).
float3 BloomAt( float2 uv )
{
    [branch] if ( BloomIntensity > 0.0 )
    {
        Texture2D<float4> bloom = ResourceDescriptorHeap[BloomIndex];
        return bloom.SampleLevel( SS_LinearClamp, uv, 0 ).rgb * BloomIntensity;
    }
    return 0.0;
}

#if LUM_REDUCE_BLOCK4
// Each thread meters a 4x4 block with four bilinear taps, one at the shared corner of each 2x2 quad: the tap is that
// quad's exact mean and the metering is linear, so the average is the same (only the per-pixel clamp now applies per
// quad). Quads cut by the right/bottom edge load their pixels one by one.
#endif

[numthreads(16, 16, 1)]
void CSMain( uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID )
{
    uint ti = gtid.y * 16 + gtid.x;
#if LUM_REDUCE_BLOCK4
    float sum = 0.0, count = 0.0;
    const float2 invSize = 1.0 / float2( Width, Height );
    [unroll]
    for ( uint q = 0; q < 4; ++q )
    {
        const uint2 p = dtid.xy * 4 + uint2( q & 1u, q >> 1 ) * 2;
        [branch] if ( p.x + 1 < Width && p.y + 1 < Height )
        {
            const float2 uv = ( float2( p ) + 1.0 ) * invSize;
            sum += MeterLum( SceneHDR.SampleLevel( SS_LinearClamp, uv, 0 ).rgb + BloomAt( uv ) ) * 4.0;
            count += 4.0;
        }
        else
        {
            for ( uint k = 0; k < 4; ++k )
            {
                const uint2 s = p + uint2( k & 1u, k >> 1 );
                if ( s.x < Width && s.y < Height )
                {
                    sum += MeterLum( SceneHDR.Load( int3( s, 0 ) ).rgb + BloomAt( ( float2( s ) + 0.5 ) * invSize ) );
                    count += 1.0;
                }
            }
        }
    }
    gs_sum[ti] = sum;
    gs_count[ti] = count;
#else
    if ( dtid.x < Width && dtid.y < Height )
    {
        float3 color = SceneHDR.Load( int3( dtid.xy, 0 ) ).rgb + BloomAt( ( float2( dtid.xy ) + 0.5 ) / float2( Width, Height ) );
        // One Inf/NaN pixel (fp16 overflow in lighting) made the whole sum Inf, CS_LumAdapt clamped the adapted value
        // to its 1e4 cap, and exposure stayed at its minimum for ~20 s while it decayed. Meter such a pixel as black
        // and cap finite ones at the fp16 maximum, like the bloom prefilter sanitises its input. The exponent test
        // (not isinf/isnan, not max()) cannot be optimised away and also catches NaN, which max() does not
        // reliably absorb on SPIR-V.
        float lum = dot( color, LUM_CONVERT );
        gs_sum[ti] = ( ( asuint( lum ) & 0x7F800000u ) == 0x7F800000u ) ? MIN_LUM : clamp( lum, MIN_LUM, 65504.0 );
        gs_count[ti] = 1.0;
    }
    else
    {
        gs_sum[ti] = 0.0;
        gs_count[ti] = 0.0;
    }
#endif
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for ( uint stride = 128; stride > 0; stride >>= 1 )
    {
        if ( ti < stride )
        {
            gs_sum[ti]   += gs_sum[ti + stride];
            gs_count[ti] += gs_count[ti + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if ( ti == 0 )
    {
        uint groupIndex = gid.y * NumGroupsX + gid.x;
        PartialSums[groupIndex] = float2( gs_sum[0], gs_count[0] );
    }
}
