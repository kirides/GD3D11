//--------------------------------------------------------------------------------------
// Depth of Field (D3D12 port of Shaders/CS_PFX_DoF_FocusResolve.hlsl, CS_PFX_DoF.hlsl and
// PS_PFX_DoF_Composite.hlsl — the path D3D11PFX_DepthOfField::RenderCS drives).
//
// The MATHS is unchanged from those three shaders: the same 13-tap centre-weighted focus disc with
// the same adaptive temporal smoothing, the same 48-tap spiral bokeh kernel with luminance boost and
// asymmetric foreground rejection (or the separable Gaussian when DOF_GAUSS_BLUR is defined), and the
// same 5-tap min-CoC erosion in the composite. What changed is the plumbing:
//
//  1. BINDLESS. The t0..t3 / u0 bindings become SM6.6 ResourceDescriptorHeap[] fetches off root
//     constants, matching the rest of this backend (TAA, XeGTAO, SMAA, sharpen).
//  2. ONE ROOT SIGNATURE, ONE CONSTANT BLOCK. All three passes share the 16-root-constant DoFCB
//     below; each uses the subset it needs. Unused indices are simply not read.
//  3. RESOLUTIONS ARE PASSED, NOT QUERIED. The D3D11 shaders call GetDimensions because they had no
//     constants to spare; here FullRes/OutRes are in the root block.
//  4. THREE ENTRY POINTS IN ONE FILE instead of three files, since they share the constant block.
//  5. THE COMPOSITE IS A BLENDED FULLSCREEN DRAW, not a compute pass. It only ever read the scene colour at
//     its own texel, and lerp(sharp, blur, f) is exactly SRC_ALPHA/INV_SRC_ALPHA blending — so it writes
//     straight into the scene-colour render target and needs neither a scratch texture nor a copy back.
//
// LinearizeDepth is inlined rather than pulled from ../DepthReconstruction.h — same convention as
// TAAResolve.hlsl and SSAO.hlsl on this backend. Reversed-Z with an infinite far plane and NearClip
// pinned to 1, so depth == 1 / viewZ.
//--------------------------------------------------------------------------------------

cbuffer DoFCB : register( b0 )
{
    float DoF_FocusRange;      // range around the focus point that stays sharp (RendererSettings.DoFFocusRange)
    float DoF_BokehRadius;     // blur disc size in full-res pixels
    float DoF_MaxBlur;         // hard cap on the above
    uint  DoF_FocusValid;      // 0 = the previous-focus texture holds no history yet (snap instead of blending)

    uint  DoF_SceneIndex;      // SRV: full-res HDR scene colour
    uint  DoF_DepthIndex;      // SRV: full-res hardware depth (R32_FLOAT view)
    uint  DoF_PrevFocusIndex;  // SRV: 1x1 focus distance from the previous frame
    uint  DoF_FocusIndex;      // SRV: 1x1 focus distance for THIS frame (written by CSFocusResolve)

    uint  DoF_BlurIndex;       // SRV: half-res bokeh result (rgb = blur, a = CoC) — composite input
    uint  DoF_FocusUavIndex;   // UAV: CSFocusResolve's 1x1 output
    uint  DoF_OutIndex;        // UAV: CSBlur's half-res target / CSComposite's full-res target
    uint  DoF_Pad;

    float DoF_FullResX;        // full-res scene/depth dimensions
    float DoF_FullResY;
    float DoF_OutResX;         // CSBlur's dispatch/output dimensions
    float DoF_OutResY;
};

SamplerState SS_LinearClamp : register( s0 );

float LinearizeDepth( float d )
{
    // Sky (depth 0) sits at a finite 1e6 so the focus can converge onto it.
    return rcp( max( d, 1e-6f ) );
}

float ComputeCoC( float linearDepth, float focusDepth )
{
    return saturate( ( linearDepth - focusDepth ) / DoF_FocusRange );
}

#include "../DoFSky.h"
#include "../DoFGaussBlur.h"

//--------------------------------------------------------------------------------------
// Pass 0 — focus resolve. Samples depth across a centre-weighted disc (~12% of the screen: "what is
// the player looking at") and temporally smooths it into a 1x1 R32_FLOAT texture.
//--------------------------------------------------------------------------------------
[numthreads(1, 1, 1)]
void CSFocusResolve( uint3 DTid : SV_DispatchThreadID )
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

    Texture2D<float>   depthTex = GD_HEAP( DoF_DepthIndex );
    Texture2D<float>   prevTex  = GD_HEAP( DoF_PrevFocusIndex );
    RWTexture2D<float> outFocus = GD_HEAP( DoF_FocusUavIndex );

    float targetDepth = 0.0;
    float totalWeight = 0.0;
    [unroll]
    for ( int i = 0; i < 13; i++ )
    {
        float2 uv = float2( 0.5, 0.5 ) + offsets[i];
        float d = depthTex.SampleLevel( SS_LinearClamp, uv, 0 );
        targetDepth += max( d, 1e-6f ) * weights[i];
        totalWeight += weights[i];
    }
    // Average the 1/z device depth, then linearize once: the harmonic mean of distance. The arithmetic mean of
    // linear distance let one outer tap on sky (1e6, weight 0.04) push the focus out to 40000+, switching DoF off
    // for everything nearer whenever the focus disc touched a gap. Pure sky still lands on 1e6.
    targetDepth = LinearizeDepth( targetDepth / totalWeight );

    float prevFocus = prevTex.SampleLevel( SS_LinearClamp, float2( 0.5, 0.5 ), 0 );

    // No usable history: the very first frame after the textures were created (their contents are
    // undefined, hence the explicit DoF_FocusValid flag rather than trusting a <= 0 test alone), or a
    // frame in which the previous value was never written.
    if ( DoF_FocusValid == 0 || prevFocus <= 0.0 )
    {
        outFocus[uint2(0, 0)] = targetDepth;
        return;
    }

    // Adaptive smoothing: creep while the focus target is stable, snap harder when it jumps.
    // Relative term damps near-focus jitter; the FocusRange term keeps far jumps (sky) from crawling.
    float absDiff = abs( targetDepth - prevFocus );
    float relDiff = max( absDiff / max( prevFocus, 1.0 ), absDiff / DoF_FocusRange );
    float smoothing = mad(saturate( relDiff * 2.0 ), 0.20 - 0.015, 0.015);

    outFocus[uint2(0, 0)] = lerp( prevFocus, targetDepth, smoothing );
}

//--------------------------------------------------------------------------------------
// Pass 1 — half-res bokeh (or Gaussian) blur. Writes rgb = blurred colour, a = centre CoC.
//--------------------------------------------------------------------------------------
static const int SAMPLE_COUNT = 48;

// Point-sample (nearest texel) the centre depth. This pass runs at half-res, so a half-res texel
// centre falls between full-res depth texels; bilinear filtering would blend foreground and
// background there into a phantom depth, skewing the centre CoC at silhouettes. Load has no address
// clamping, so clamp to the depth texture extent.
// (The spiral taps stay bilinear — they feed a blur and don't need per-texel precision.)
float SampleCenterDepthPoint( Texture2D<float> depthTex, float2 uv )
{
    int2 dim = int2( DoF_FullResX, DoF_FullResY );
    int2 px = clamp( int2( uv * float2( dim ) ), int2( 0, 0 ), dim - int2( 1, 1 ) );
    return depthTex.Load( int3( px, 0 ) );
}

[numthreads(8, 8, 1)]
void CSBlur( uint3 DTid : SV_DispatchThreadID )
{
    const float2 outSize = float2( DoF_OutResX, DoF_OutResY );
    if ( DTid.x >= (uint)DoF_OutResX || DTid.y >= (uint)DoF_OutResY )
        return;

    Texture2D<float4>   sceneTex  = GD_HEAP( DoF_SceneIndex );
    Texture2D<float>    depthTex  = GD_HEAP( DoF_DepthIndex );
    Texture2D<float>    focusTex  = GD_HEAP( DoF_FocusIndex );
    RWTexture2D<float4> outBlur   = GD_HEAP( DoF_OutIndex );

    float2 texcoord = ( float2( DTid.xy ) + 0.5 ) / outSize;

#ifdef DOF_GAUSS_VERTICAL
    // BlurIndex is the horizontal pass's half-res output (rgb = blur, a = CoC); offsets stay in full-res pixels.
    Texture2D<float4> hTex = GD_HEAP( DoF_BlurIndex );
    // Sky texels already hold their 2D spill; sky taps read the scene colour.
    float4 center = hTex.SampleLevel( SS_LinearClamp, texcoord, 0 );
    if ( center.a >= 0.01 && center.a < DOF_SKY_ALPHA_MIN )
    {
        float radius = min( center.a * DoF_BokehRadius, DoF_MaxBlur );
        center.rgb = DoFGaussBlur1D( hTex, sceneTex, SS_LinearClamp, texcoord, float2( 0.0, 1.0 / DoF_FullResY ), radius, 3.0, center.a, 0.0 );
    }
    outBlur[DTid.xy] = center;
    return;
#endif

    // Texel size of the FULL-res scene: the sample offsets are in full-res pixels (DoF_BokehRadius),
    // even though this pass rasterizes at half res.
    float2 texelSize = 1.0 / float2( DoF_FullResX, DoF_FullResY );

    float focusDepth = focusTex.Load( int3( 0, 0, 0 ) );

    float centerDepth = SampleCenterDepthPoint( depthTex, texcoord );
    float centerLinear = LinearizeDepth( centerDepth );
    float centerCoC = ComputeCoC( centerLinear, focusDepth );

    float3 centerColor = sceneTex.SampleLevel( SS_LinearClamp, texcoord, 0 ).rgb;

    Texture2D<float4> depthTex4 = GD_HEAP( DoF_DepthIndex );
    if ( centerDepth <= 0.0 )
    {
        outBlur[DTid.xy] = DoFSkySpill( sceneTex, depthTex4, SS_LinearClamp, texcoord, texelSize, centerColor, focusDepth );
        return;
    }

    // Early out: pass through sharp pixel
    if ( centerCoC < 0.01 )
    {
        outBlur[DTid.xy] = float4( centerColor, 0.0 );
        return;
    }

    float blurRadius = min( centerCoC * DoF_BokehRadius, DoF_MaxBlur );

#ifdef DOF_GAUSS_BLUR
    // Horizontal half of a separable Gaussian; the DOF_GAUSS_VERTICAL pass finishes it.
    float3 colorAccum = DoFGaussBlur1D( sceneTex, depthTex4, SS_LinearClamp, texcoord, float2( texelSize.x, 0.0 ), blurRadius, 1.5, centerCoC, focusDepth );
#else
    // --- Bokeh spiral blur (48 taps) ---
    // Seed the accumulator with the centre pixel so that if all 48 spiral samples are
    // foreground-rejected (e.g. background visible through a leaf gap), the result falls back to the
    // centre colour instead of producing black. Weight uses the same luminance-boost formula applied
    // to every spiral sample.
    float centerLum = dot( centerColor, float3( 0.2126, 0.7152, 0.0722 ) );
    float3 colorAccum = centerColor * ( 1.0 + centerLum * 2.0 );
    float weightAccum = 1.0 + centerLum * 2.0;

    [unroll]
    for ( int i = 0; i < SAMPLE_COUNT; i++ )
    {
        float2 offset = GetSpiralSample( i, SAMPLE_COUNT );
        float2 sampleUV = texcoord + offset * blurRadius * texelSize;

        float3 sampleColor = sceneTex.SampleLevel( SS_LinearClamp, sampleUV, 0 ).rgb;
        float sampleDepth = depthTex.SampleLevel( SS_LinearClamp, sampleUV, 0 );
        float sampleLinear = LinearizeDepth( sampleDepth );
        float sampleCoC = ComputeCoC( sampleLinear, focusDepth );

        float weight = ( sampleCoC >= length( offset ) * centerCoC ) ? 1.0 : sampleCoC;

        // Asymmetric foreground rejection
        float depthMargin = max( centerLinear * 0.05, 5.0 );
        float foregroundReject = saturate( ( sampleLinear - centerLinear + depthMargin ) / depthMargin );
        weight *= foregroundReject;

        float luminance = dot( sampleColor, float3( 0.2126, 0.7152, 0.0722 ) );
        weight *= 1.0 + luminance * 2.0;

        colorAccum += sampleColor * weight;
        weightAccum += weight;
    }

    colorAccum /= max( weightAccum, 0.001 );
#endif

    outBlur[DTid.xy] = float4( colorAccum, centerCoC );
}

//--------------------------------------------------------------------------------------
// Pass 2 — full-res composite. Blends the bilinearly-upsampled half-res bokeh over the scene colour by
// per-pixel CoC, eroded by one pixel at depth discontinuities.
//
// A fullscreen triangle with SRC_ALPHA/INV_SRC_ALPHA blending (same VS trick as Bloom_Composite.hlsl):
// the blend unit computes lerp(dst, blur, blendFactor) for us, so the scene colour is never read as a
// texture and the result lands in place. Alpha is masked off in the PSO, leaving the target's own.
//--------------------------------------------------------------------------------------
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VS_OUT VSFullscreen( uint vid : SV_VertexID )
{
    VS_OUT o;
    o.uv = float2( ( vid << 1 ) & 2, vid & 2 );
    o.pos = float4( o.uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

float4 PSComposite( VS_OUT i ) : SV_TARGET
{
    Texture2D<float4> blurTex = GD_HEAP( DoF_BlurIndex );
    Texture2D<float>  depthTex = GD_HEAP( DoF_DepthIndex );
    Texture2D<float>  focusTex = GD_HEAP( DoF_FocusIndex );

    // The five erosion taps land on exact texel centres, so they are Loads off the pixel coordinate; that
    // also drops the uv round-trip the bilinear samples went through. Load has no address clamping.
    const int2 maxPx = int2( DoF_FullResX, DoF_FullResY ) - int2( 1, 1 );
    const int2 px = min( int2( i.pos.xy ), maxPx );

    // ComputeCoC is monotonically decreasing in raw reversed-Z depth (CoC rises with 1/d), so the minimum
    // CoC over the cross is the CoC of the maximum depth — one linearize and one CoC instead of five.
    float d = depthTex.Load( int3( px, 0 ) );

    // Sky: never blurred itself, only covered by the spill of nearby blurred geometry.
    if ( d <= 0.0 )
    {
        float4 spill = DoFUpsampleBlur( blurTex, SS_LinearClamp, i.uv, true );
        if ( spill.a <= 0.0 )
            discard;
        return float4( spill.rgb, saturate( spill.a ) );
    }

    d = max( d, depthTex.Load( int3( max( px.x - 1, 0 ), px.y, 0 ) ) );
    d = max( d, depthTex.Load( int3( min( px.x + 1, maxPx.x ), px.y, 0 ) ) );
    d = max( d, depthTex.Load( int3( px.x, max( px.y - 1, 0 ), 0 ) ) );
    d = max( d, depthTex.Load( int3( px.x, min( px.y + 1, maxPx.y ), 0 ) ) );

    float focusDepth = focusTex.Load( int3( 0, 0, 0 ) );
    float minCoC = ComputeCoC( LinearizeDepth( d ), focusDepth );

    // Fully sharp — the blend would be a no-op, so skip the blur fetch and leave the target untouched.
    if ( minCoC <= 0.0 )
        discard;

    float4 blurSample = DoFUpsampleBlur( blurTex, SS_LinearClamp, i.uv, false );
    return float4( blurSample.rgb, smoothstep( 0.0, 1.0, minCoC ) );
}
