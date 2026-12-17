// Screen-space global illumination (D3D12GraphicsEngine::RenderSSGI, D3D12SSGI.cpp): one diffuse bounce at
// half resolution. Rays march this frame's prepass depth; a hit takes its radiance from last frame's opaque
// scene (m_SsrPrevColor), reprojected, without what static level lights put there (its alpha, GiBounceWeight):
// their light is already baked into the world. CSTrace -> CSTemporal (history) -> CSBlur (what the lit passes read).
// Every GI texture holds rgb = mean incoming radiance, a = view depth of its pixel (0 = no surface).

#define MOTIONCB_REGISTER b0
#include "include/MotionVectors.hlsl"

cbuffer SsgiCB : register( b1 )
{
    uint  DepthIndex;      // R32_FLOAT SRV, this frame's prepass depth (full res)
    uint  NormalIndex;     // RG16F SRV, octahedral world-space normals (full res)
    uint  PrevColorIndex;  // last frame's opaque scene color (full res)
    uint  InputIndex;      // the pass's half-res GI input
    uint  HistoryIndex;    // last frame's accumulated GI (temporal only)
    uint  OutputIndex;     // RGBA16F UAV, half res
    uint  FullW, FullH;
    uint  HalfW, HalfH;
    float ProjA, ProjB;    // view depth = ProjB / ( device depth - ProjA )
    float Radius;          // ray length, world units
    float Thickness;       // assumed surface thickness, world units
    uint  RayCount;
    uint  StepCount;
    uint  FrameIndex;
    uint  Flags;           // bit 0: history valid, bit 1: last frame's color is valid, bit 2: ignore the alpha
    float BlurStep;        // blur tap spacing, half-res pixels
    float _pad0;           // FogColor may not straddle a 16-byte boundary
    float3 FogColor;       // the lit passes' linear distance fog (World.hlsl), sRGB
    float FogNear;
    float3 FogCamPos;
    float FogFar;
};

SamplerState SS_PointClamp  : register( s0 );
SamplerState SS_LinearClamp : register( s1 );

static const float kSsgiPi = 3.14159265;

float ViewDepth( float deviceDepth ) { return ProjB / ( deviceDepth - ProjA ); }

float3 SrgbToLinear( float3 c ) { return select( c <= 0.04045, c / 12.92, pow( ( c + 0.055 ) / 1.055, 2.4 ) ); }

// The source holds the scene after the lit passes' distance fog; bounce the colour from before it, so distant
// walls give back their own hue instead of the fog's grey. Mostly-fogged hits keep the fog: too little is left.
float3 RemoveDistanceFog( float3 c, float3 wpos )
{
    float f = saturate( ( distance( wpos, FogCamPos ) - FogNear ) / max( 1.0, FogFar - FogNear ) );
    [branch] if ( f <= 0.0 ) return c;
    float3 clean = max( ( c - SrgbToLinear( FogColor ) * f ) / max( 1.0 - f, 0.1 ), 0.0 );
    return lerp( clean, c, smoothstep( 0.6, 0.9, f ) );
}

float3 DecodeOct( float2 e )
{
    float3 n = float3( e.xy, 1.0 - abs( e.x ) - abs( e.y ) );
    float t = saturate( -n.z );
    n.xy += select( n.xy >= 0.0, -t, t );
    return normalize( n );
}

bool InsideUV( float2 uv ) { return all( uv >= 0.0 ) && all( uv <= 1.0 ); }

// Half-res pixel -> the full-res pixel it stands for (its top-left one).
uint2 FullPixelOf( uint2 halfPixel ) { return min( halfPixel * 2, uint2( FullW, FullH ) - 1 ); }

float3 WorldFromDepth( float2 uv, float deviceDepth )
{
    float4 w = mul( float4( uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, deviceDepth, 1.0 ), InvUnjitteredViewProj );
    return w.xyz / w.w;
}

float InterleavedGradientNoise( float2 pixel, uint frame )
{
    pixel += 5.588238 * float( frame & 63 );
    return frac( 52.9829189 * frac( 0.06711056 * pixel.x + 0.00583715 * pixel.y ) );
}

float3 CosineHemisphere( float2 u, float3 n )
{
    float r = sqrt( u.x );
    float phi = 2.0 * kSsgiPi * u.y;
    float3 up = abs( n.y ) < 0.999 ? float3( 0, 1, 0 ) : float3( 1, 0, 0 );
    float3 t = normalize( cross( up, n ) );
    float3 b = cross( n, t );
    return t * ( r * cos( phi ) ) + b * ( r * sin( phi ) ) + n * sqrt( saturate( 1.0 - u.x ) );
}

[numthreads( 8, 8, 1 )]
void CSTrace( uint3 tid : SV_DispatchThreadID )
{
    if ( tid.x >= HalfW || tid.y >= HalfH ) return;
    RWTexture2D<float4> output = GD_HEAP( OutputIndex );
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    Texture2D<float2> normalTex = GD_HEAP( NormalIndex );
    Texture2D<float4> prevColor = GD_HEAP( PrevColorIndex );

    uint2 fullPixel = FullPixelOf( tid.xy );
    float depth = depthTex.Load( int3( fullPixel, 0 ) );
    float2 enc = normalTex.Load( int3( fullPixel, 0 ) );
    if ( !( depth > 0.0 ) || ( enc.x < -0.995 && enc.y < -0.995 ) ) { output[tid.xy] = 0.0; return; }   // sky / no prepass normal

    float viewZ = ViewDepth( depth );
    if ( ( Flags & 2u ) == 0u ) { output[tid.xy] = float4( 0, 0, 0, viewZ ); return; }

    float2 uv = ( float2( fullPixel ) + 0.5 ) / float2( FullW, FullH );
    float3 wpos = WorldFromDepth( uv, depth );
    float3 n = DecodeOct( enc );
    float3 origin = wpos + n * max( 2.0, viewZ * 0.002 );

    float noise = InterleavedGradientNoise( float2( tid.xy ), FrameIndex );
    float2 rayNoise = float2( noise, InterleavedGradientNoise( float2( tid.yx ) + 37.0, FrameIndex ) );
    float3 radiance = 0.0;

    [loop]
    for ( uint r = 0; r < RayCount; ++r )
    {
        // R2 sequence, offset per pixel and rotated per frame so the temporal pass integrates new directions
        float2 u = frac( float2( 0.7548777, 0.5698403 ) * float( r + 1 + ( FrameIndex & 15 ) * RayCount ) + rayNoise );
        float3 dir = CosineHemisphere( u, n );

        float prevT = 0.0;
        [loop]
        for ( uint s = 0; s < StepCount; ++s )
        {
            float k = ( float( s ) + noise ) / float( StepCount );
            float t = Radius * k * k + 1.0;   // denser near the origin, where most bounce comes from
            float4 clip = mul( float4( origin + dir * t, 1.0 ), UnjitteredViewProj );
            if ( clip.w <= 1.0 ) break;
            float2 suv = MvClipToUV( clip );
            if ( !InsideUV( suv ) ) break;

            float sceneDepth = depthTex.SampleLevel( SS_PointClamp, suv, 0 );
            float stepLen = t - prevT;
            prevT = t;
            if ( !( sceneDepth > 0.0 ) ) continue;   // sky behind the ray: keep going

            float behind = clip.w - ViewDepth( sceneDepth );
            if ( behind <= 0.0 || behind > max( Thickness, stepLen * 1.5 ) ) continue;

            // Only a surface facing back along the ray sends light to the origin
            float2 hitEnc = normalTex.SampleLevel( SS_PointClamp, suv, 0 );
            if ( !( hitEnc.x < -0.995 && hitEnc.y < -0.995 ) && dot( DecodeOct( hitEnc ), -dir ) > 0.0 )
            {
                float3 hitPos = WorldFromDepth( suv, sceneDepth );
                float4 prevClip = mul( float4( hitPos, 1.0 ), PrevViewProj );
                float2 puv = prevClip.w > 0.0 ? MvClipToUV( prevClip ) : float2( -1, -1 );
                if ( InsideUV( puv ) )
                {
                    // .a = GiBounceWeight (PBRLighting.hlsl): the share not lit by static level lights, which the
                    // baked lighting already holds. Taken off before the fog, as the weight is of the fogged colour.
                    // A compressed scene colour has no alpha and reads 1: everything bounces.
                    const float4 hitColor = prevColor.SampleLevel( SS_LinearClamp, puv, 0 );
                    const float bounce = ( Flags & 4u ) != 0u ? 1.0 : saturate( hitColor.a );
                    float3 l = RemoveDistanceFog( hitColor.rgb * bounce, hitPos );
                    // Small bright spots (flames, glints) would sparkle at this ray count
                    float lum = dot( l, float3( 0.2126, 0.7152, 0.0722 ) );
                    radiance += l * ( min( lum, 4.0 ) / max( lum, 1e-4 ) );
                }
            }
            break;
        }
    }

    // Cosine-weighted rays: the mean radiance is irradiance / pi, i.e. what a white Lambert surface reflects
    output[tid.xy] = float4( radiance / float( RayCount ), viewZ );
}

[numthreads( 8, 8, 1 )]
void CSTemporal( uint3 tid : SV_DispatchThreadID )
{
    if ( tid.x >= HalfW || tid.y >= HalfH ) return;
    RWTexture2D<float4> output = GD_HEAP( OutputIndex );
    Texture2D<float4> currentTex = GD_HEAP( InputIndex );
    Texture2D<float4> historyTex = GD_HEAP( HistoryIndex );
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );

    float4 current = currentTex.Load( int3( tid.xy, 0 ) );
    if ( current.a <= 0.0 ) { output[tid.xy] = 0.0; return; }

    float4 result = current;
    [branch]
    if ( ( Flags & 1u ) != 0u )
    {
        uint2 fullPixel = FullPixelOf( tid.xy );
        float2 uv = ( float2( fullPixel ) + 0.5 ) / float2( FullW, FullH );
        float4 prevClip = mul( float4( WorldFromDepth( uv, depthTex.Load( int3( fullPixel, 0 ) ) ), 1.0 ), PrevViewProj );
        float2 puv = prevClip.w > 0.0 ? MvClipToUV( prevClip ) : float2( -1, -1 );
        if ( InsideUV( puv ) )
        {
            // Bilinear over the history texels whose depth matches, so edges don't drag light across
            // Half texel i holds full pixel 2i (FullPixelOf), centred at uv (2i + 0.5) / FullW, so the inverse is
            // (uv * FullW - 0.5) / 2. puv * HalfW - 0.5 is i - 0.25 for a still camera: every frame pulled 25% from the
            // up-left neighbour, which the 0.9 history weight compounded into a few pixels of drift and blur.
            float2 texel = ( puv * float2( FullW, FullH ) - 0.5 ) * 0.5;
            int2 base = int2( floor( texel ) );
            float2 f = frac( texel );
            float3 accum = 0.0;
            float weightSum = 0.0;
            [unroll]
            for ( int i = 0; i < 4; ++i )
            {
                int2 o = int2( i & 1, i >> 1 );
                int2 c = clamp( base + o, int2( 0, 0 ), int2( HalfW, HalfH ) - 1 );
                float4 h = historyTex.Load( int3( c, 0 ) );
                float bilinear = ( o.x ? f.x : 1.0 - f.x ) * ( o.y ? f.y : 1.0 - f.y );
                float w = abs( h.a - prevClip.w ) < prevClip.w * 0.05 + 10.0 ? bilinear : 0.0;
                accum += h.rgb * w;
                weightSum += w;
            }
            if ( weightSum > 0.05 )
                result.rgb = lerp( accum / weightSum, current.rgb, 0.1 );
        }
    }
    output[tid.xy] = float4( result.rgb, current.a );
}

[numthreads( 8, 8, 1 )]
void CSBlur( uint3 tid : SV_DispatchThreadID )
{
    if ( tid.x >= HalfW || tid.y >= HalfH ) return;
    RWTexture2D<float4> output = GD_HEAP( OutputIndex );
    Texture2D<float4> inputTex = GD_HEAP( InputIndex );

    float4 center = inputTex.Load( int3( tid.xy, 0 ) );
    if ( center.a <= 0.0 ) { output[tid.xy] = center; return; }

    static const float kWeights[3] = { 0.375, 0.25, 0.0625 };
    const int tapStep = int( BlurStep );
    float3 sum = 0.0;
    float weightSum = 0.0;
    [unroll]
    for ( int y = -2; y <= 2; ++y )
    {
        [unroll]
        for ( int x = -2; x <= 2; ++x )
        {
            int2 c = clamp( int2( tid.xy ) + int2( x, y ) * tapStep, int2( 0, 0 ), int2( HalfW, HalfH ) - 1 );
            float4 s = inputTex.Load( int3( c, 0 ) );
            float depthW = s.a > 0.0 ? saturate( 1.0 - abs( s.a - center.a ) / ( center.a * 0.03 + 5.0 ) ) : 0.0;
            float w = kWeights[abs( x )] * kWeights[abs( y )] * depthW;
            sum += s.rgb * w;
            weightSum += w;
        }
    }
    output[tid.xy] = float4( sum / max( weightSum, 1e-4 ), center.a );
}
