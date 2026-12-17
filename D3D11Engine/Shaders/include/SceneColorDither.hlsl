// SceneColorDither.hlsl
// ---------------------------------------------------
// R11G11B10_FLOAT scene colour (CompressBackBuffer / integrated-GPU tuning) keeps only 6 mantissa bits for red and
// green and 5 for blue, so smooth gradients (sky, fog, cloud edges) band in visible steps. The passes that write
// such gradients add noise of one quantisation step before the write; the rounding then spreads the error over
// neighbouring pixels instead of collecting it in bands. Without SCENE_COLOR_R11G11B10 (RGBA16F scene colour,
// 10 mantissa bits) everything here is a no-op and compiles out. The host defines the macro only for the files
// that use it (D3D12ShaderBackend::AppendGlobalMacros; on D3D11 the ShaderRegistry entries of the sky, the
// fog/god-ray composition and the low-cloud composite). Plain SM5 HLSL, shared by both shader trees.
// ---------------------------------------------------
#ifndef SCENE_COLOR_DITHER_HLSL
#define SCENE_COLOR_DITHER_HLSL

#ifndef SCENE_COLOR_R11G11B10
#define SCENE_COLOR_R11G11B10 0
#endif

// Interleaved gradient noise in [0,1): cheap, no texture, and its spectrum is high-frequency, which TAA and the
// eye both filter well.
float SceneDitherNoise( uint2 pixel )
{
    return frac( 52.9829189f * frac( dot( float2( pixel ), float2( 0.06711056f, 0.00583715f ) ) ) );
}

// One R11G11B10 step at c: 2^(exponent - mantissa bits), 6/6/5 bits. Below 2^-14 the format is denormal and the
// step stays that of the smallest normal exponent.
float3 SceneColorQuantum( float3 c )
{
    const float3 e = floor( log2( max( c, 6.103515625e-5f ) ) );
    return exp2( e - float3( 6.0f, 6.0f, 5.0f ) );
}

// Opaque write (or a UAV store) of c.
float3 DitherSceneColor( float3 c, uint2 pixel )
{
#if SCENE_COLOR_R11G11B10
    return max( c + ( SceneDitherNoise( pixel ) - 0.5f ) * SceneColorQuantum( c ), 0.0f );
#else
    return c;
#endif
}

// Blended write: the stored value is src + dst * (1 - alpha), which the pass cannot see, so the step is taken at
// `reference`, the colour the result tends to (fog or cloud colour plus any added light). The noise may push src
// below zero; that subtracts from dst, which is what the dither needs.
float3 DitherSceneColorBlend( float3 src, float3 reference, uint2 pixel )
{
#if SCENE_COLOR_R11G11B10
    return src + ( SceneDitherNoise( pixel ) - 0.5f ) * SceneColorQuantum( reference );
#else
    return src;
#endif
}

#endif // SCENE_COLOR_DITHER_HLSL
