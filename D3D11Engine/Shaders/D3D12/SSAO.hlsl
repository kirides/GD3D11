// Input is THIS frame's depth buffer as the Forward+ DEPTH PREPASS left it: world mesh + instanced VOBs +
// skeletals + node attachments + (range-limited) vegetation. So the mask is already in this frame's screen
// space and the lit shaders read it straight (include/ScreenSpaceAO.hlsl) — no reprojection, no one-frame lag.
// Water, decals and the late transparents are not in that depth and therefore not occluders; folding grass in
// (D3D12Scene.cpp's DrawVegetationDepthPrepass) is what made that an acceptable trade.
// Forward+ has no GBuffer normals before lighting (see PBRLighting.hlsl), so this reconstructs a view-space
// normal from neighbouring depth samples (D3D11's CS_PFX_SAO SAO_RECONSTRUCT_NORMALS fallback) — same
// Alchemy-AO/SAO spiral-sample formula as D3D11's CS_PFX_SAO.hlsl, self-contained (no shared D3D11 headers;
// this file lives in the D3D12-only shader root). CSMain produces the raw AO estimate; CSBlur is a
// depth-aware separable blur, run twice (horizontal then vertical) to denoise it — mirrors
// D3D11's CS_PFX_SAO_Blur.hlsl pass-for-pass.

cbuffer SSAOCB : register( b0 )
{
    float2 ProjScale;     // (Proj._11, Proj._22): view->clip x/y scale (diagonal terms, layout-invariant)
    float2 ProjZ;         // (Proj._33, Proj._43): reversed-Z depth -> viewZ (viewZ = ProjZ.y / (depth - ProjZ.x))
    float  Radius;        // world-space AO sample radius
    float  Bias;          // normal bias to reduce self-occlusion
    float  Intensity;     // darkening strength
    int    NumSamples;    // spiral sample count
    float2 InvResolution; // 1/width, 1/height
    float2 _pad;
};

SamplerState    SS_Point : register( s0 );
Texture2D<float> DepthTex : register( t0 );   // previous frame's complete depth (reversed-Z)
RWTexture2D<float> OutputAO : register( u0 );

float3 ViewPosFromDepth( float2 uv, float depth )
{
    float2 ndc = uv * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 );
    float viewZ = ProjZ.y / ( depth - ProjZ.x );
    return float3( ndc.x / ProjScale.x * viewZ, ndc.y / ProjScale.y * viewZ, viewZ );
}

float3 ViewPosAtOffset( float2 uv, float2 texelOffset, float depth )
{
    return ViewPosFromDepth( uv + texelOffset * InvResolution, depth );
}

// Picks the closer neighbour per axis to keep silhouettes crisp (matches D3D11's ReconstructViewNormal).
// ul/br: the 2x2 texels up to and from the centre, gathered.
float3 ReconstructViewNormal( float3 centerPos, float2 uv, float4 ul, float4 br )
{
    float3 l = ViewPosAtOffset( uv, float2( -1,  0 ), ul.x );
    float3 r = ViewPosAtOffset( uv, float2(  1,  0 ), br.z );
    float3 d = ViewPosAtOffset( uv, float2(  0, -1 ), ul.z );
    float3 u = ViewPosAtOffset( uv, float2(  0,  1 ), br.x );

    float3 dpdx = ( abs( r.z - centerPos.z ) < abs( centerPos.z - l.z ) ) ? ( r - centerPos ) : ( centerPos - l );
    float3 dpdy = ( abs( u.z - centerPos.z ) < abs( centerPos.z - d.z ) ) ? ( u - centerPos ) : ( centerPos - d );

    float3 n = normalize( cross( dpdx, dpdy ) );
    if ( dot( n, centerPos ) > 0.0 ) n = -n;
    return n;
}

// Half resolution AO reads the full resolution depth: a gather would take neighbours of the depth, not of the AO
bool DepthMatchesOutput( Texture2D<float> depth, uint2 outSize )
{
    uint2 size;
    depth.GetDimensions( size.x, size.y );
    return all( size == outSize );
}

float InterleavedGradientNoise( float2 pos )
{
    float3 magic = float3( 0.06711056, 0.00583715, 52.9829189 );
    return frac( magic.z * frac( dot( pos, magic.xy ) ) );
}

[numthreads(8, 8, 1)]
void CSMain( uint3 DTid : SV_DispatchThreadID )
{
    uint2 outSize;
    OutputAO.GetDimensions( outSize.x, outSize.y );
    if ( DTid.x >= outSize.x || DTid.y >= outSize.y ) return;

    float2 uv = ( float2( DTid.xy ) + 0.5 ) * InvResolution;
    const bool gather = DepthMatchesOutput( DepthTex, outSize );
    float4 depthUL, depthBR;
    [branch]
    if ( gather ) depthUL = DepthTex.GatherRed( SS_Point, float2( DTid.xy ) * InvResolution );
    else          depthUL = DepthTex.SampleLevel( SS_Point, uv, 0 );
    float rawDepth = depthUL.y;
    [branch]
    if ( rawDepth <= 0.0 )   // reversed-Z: 0 == cleared (sky / no opaque geometry)
    {
        OutputAO[DTid.xy] = 1.0;
        return;
    }

    float3 viewPos = ViewPosFromDepth( uv, rawDepth );
    [branch]
    if ( gather ) depthBR = DepthTex.GatherRed( SS_Point, float2( DTid.xy + 1 ) * InvResolution );
    else {
        depthUL.x = DepthTex.SampleLevel( SS_Point, uv - float2( InvResolution.x, 0 ), 0 );
        depthUL.z = DepthTex.SampleLevel( SS_Point, uv - float2( 0, InvResolution.y ), 0 );
        depthBR = float4( DepthTex.SampleLevel( SS_Point, uv + float2( 0, InvResolution.y ), 0 ), 0,
                          DepthTex.SampleLevel( SS_Point, uv + float2( InvResolution.x, 0 ), 0 ), 0 );
    }
    float3 viewNormal = ReconstructViewNormal( viewPos, uv, depthUL, depthBR );

    // Pixels per world unit at view depth 1: H * P22 / 2. ProjScale.y is P22 here; D3D11's CS_PFX_SAO divides by its
    // 1/P22 constant, and dividing by P22 (as this port did) made the kernel 1/P22^2 (~3-4x) too small.
    float projScale = float( outSize.y ) * ProjScale.y * 0.5;
    float screenRadius = max( Radius * projScale / abs( viewPos.z ), 3.0 );

    float rotAngle = InterleavedGradientNoise( float2( DTid.xy ) ) * 6.28318530718;
    float sinR, cosR;
    sincos( rotAngle, sinR, cosR );
    float2 dir = float2( cosR, -sinR );

    float occlusion = 0.0;
    int numSamples = max( NumSamples, 1 );
    const float radiusSq = Radius * Radius;
    const float invRadiusSq = 1.0 / radiusSq;
    const float2 spiralScale = screenRadius * InvResolution * rsqrt( float( numSamples ) );
    for ( int i = 0; i < numSamples; i++ )
    {
        // Radius sqrt( ( i + 0.5 ) / n ), each sample turned by the golden angle (cos, sin below)
        float2 sampleUV = uv + dir * ( sqrt( float( i ) + 0.5 ) * spiralScale );
        dir = float2( dir.x * -0.73736888 - dir.y * 0.67549029, dir.y * -0.73736888 + dir.x * 0.67549029 );
        if ( sampleUV.x < 0.0 || sampleUV.x > 1.0 || sampleUV.y < 0.0 || sampleUV.y > 1.0 ) continue;

        float sampleDepth = DepthTex.SampleLevel( SS_Point, sampleUV, 0 );
        float3 sampleViewPos = ViewPosFromDepth( sampleUV, sampleDepth );

        float3 delta = sampleViewPos - viewPos;
        float dist2 = dot( delta, delta );
        if ( dist2 < 0.0001 || dist2 > radiusSq ) continue;

        float invDist = rsqrt( dist2 );
        float NdotD = max( dot( viewNormal, delta * invDist ) - Bias, 0.0 );
        // Squared falloff (vs. linear) concentrates weight on close-range samples, so open/flat surfaces
        // (where occluders sit near the radius edge) stay near-unoccluded instead of picking up a uniform
        // wash — only genuine contact/crease geometry (close occluders) contributes strongly.
        float falloffLin = saturate( 1.0 - dist2 * invRadiusSq );
        float falloff = falloffLin * falloffLin;
        occlusion += NdotD * falloff;
    }

    occlusion = saturate( occlusion / numSamples );
    // Quadratic contact boost: adds occlusion^2 on top of the raw average. This is monotonically
    // non-decreasing (never darkens a pixel below the plain-average result the old formula produced),
    // but the added term grows fastest where raw occlusion is already high — real contact/crease
    // geometry — while barely nudging the small values typical of open/flat surfaces. (A smoothstep
    // curve was tried here first but it also *suppresses* every value below the 0.5 midpoint, i.e.
    // nearly every pixel pre-Intensity-scaling, which read as "SAO does almost nothing" — this additive
    // form avoids that failure mode by construction.)
    occlusion = occlusion + occlusion * occlusion;
    OutputAO[DTid.xy] = saturate( 1.0 - occlusion * Intensity );
}

cbuffer BlurCB : register( b0 )
{
    float2 Blur_InvResolution;
    float2 Blur_Direction;    // (1,0) horizontal, (0,1) vertical
    float2 Blur_ProjZ;        // same reversed-Z terms as SSAOCB.ProjZ, for depth-aware weighting
    float  Blur_Sharpness;
    float  _blurPad;
};

Texture2D<float> BlurAOTex    : register( t0 );   // this pass's AO input
Texture2D<float> BlurDepthTex : register( t1 );

static const int   kBlurRadius = 4;
static const float kGaussianWeights[5] = { 0.2270270270, 0.1945945946, 0.1216216216, 0.0540540541, 0.0162162162 };

// The group's 8x8 pixels plus kBlurRadius on both ends along the blur: rows of kBlurSpan texels along it, 8 across.
static const uint kBlurSpan = 8 + 2 * kBlurRadius;
groupshared float gs_BlurAO[kBlurSpan * 8];
groupshared float gs_BlurDepth[kBlurSpan * 8];   // linear

[numthreads(8, 8, 1)]
void CSBlur( uint3 DTid : SV_DispatchThreadID, uint3 Gid : SV_GroupID, uint3 GTid : SV_GroupThreadID, uint ti : SV_GroupIndex )
{
    // Each texel is fetched once: a thread gathers one 2x2 block of the AO (odd) or of the depth (even)
    const int2 along = int2( Blur_Direction );
    const uint2 block = uint2( ( ti >> 1 ) & 7u, ti >> 4 ) * 2u;
    const int2 first = int2( Gid.xy * 8 ) + along * ( int( block.x ) - kBlurRadius ) + along.yx * int( block.y );
    const float2 corner = float2( first + 1 ) * Blur_InvResolution;
    uint2 outSize;
    OutputAO.GetDimensions( outSize.x, outSize.y );
    float4 g;
    [branch]
    if ( ti & 1u ) g = BlurAOTex.GatherRed( SS_Point, corner );
    else {
        [branch]
        if ( DepthMatchesOutput( BlurDepthTex, outSize ) ) g = BlurDepthTex.GatherRed( SS_Point, corner );
        else {
            const float2 h = 0.5 * Blur_InvResolution;
            g = float4( BlurDepthTex.SampleLevel( SS_Point, corner + float2( -h.x, h.y ), 0 ), BlurDepthTex.SampleLevel( SS_Point, corner + h, 0 ),
                        BlurDepthTex.SampleLevel( SS_Point, corner + float2( h.x, -h.y ), 0 ), BlurDepthTex.SampleLevel( SS_Point, corner - h, 0 ) );
        }
        g = Blur_ProjZ.y / ( g - Blur_ProjZ.x );
    }
    if ( along.y != 0 ) g.xz = g.zx;   // gather order is x first; the rows run along the blur
    const uint at = block.y * kBlurSpan + block.x;
    [branch]
    if ( ti & 1u ) {
        gs_BlurAO[at] = g.w; gs_BlurAO[at + 1] = g.z; gs_BlurAO[at + kBlurSpan] = g.x; gs_BlurAO[at + kBlurSpan + 1] = g.y;
    } else {
        gs_BlurDepth[at] = g.w; gs_BlurDepth[at + 1] = g.z; gs_BlurDepth[at + kBlurSpan] = g.x; gs_BlurDepth[at + kBlurSpan + 1] = g.y;
    }
    GroupMemoryBarrierWithGroupSync();

    if ( DTid.x >= outSize.x || DTid.y >= outSize.y ) return;

    const uint center = ( along.x != 0 ? GTid.y * kBlurSpan + GTid.x : GTid.x * kBlurSpan + GTid.y ) + kBlurRadius;
    float centerAO = gs_BlurAO[center];
    float centerDepth = gs_BlurDepth[center];
    [branch]
    if ( !( centerDepth < 1e30 ) )   // sky (infinite depth): unoccluded, and inf - inf below would be NaN
    {
        OutputAO[DTid.xy] = 1.0;
        return;
    }

    float totalAO = centerAO * kGaussianWeights[0];
    float totalWeight = kGaussianWeights[0];

    [unroll]
    for ( int i = 1; i <= kBlurRadius; i++ )
    {
        float aoP = gs_BlurAO[center + i];
        float depthDiffP = abs( gs_BlurDepth[center + i] - centerDepth );
        float weightP = kGaussianWeights[i] * exp( -depthDiffP * Blur_Sharpness );
        totalAO += aoP * weightP;
        totalWeight += weightP;

        float aoN = gs_BlurAO[center - i];
        float depthDiffN = abs( gs_BlurDepth[center - i] - centerDepth );
        float weightN = kGaussianWeights[i] * exp( -depthDiffN * Blur_Sharpness );
        totalAO += aoN * weightN;
        totalWeight += weightN;
    }

    OutputAO[DTid.xy] = totalAO / max( totalWeight, 0.001 );
}
