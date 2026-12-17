// Real reflections for reflective blended world surfaces (frozen lakes, env-mapped glass): a screen-space march
// against the transparency backdrop (opaque scene + water + fog, this frame), the live sky cube where it misses.
#ifndef D3D12_TRANSPARENT_REFLECTION_HLSL
#define D3D12_TRANSPARENT_REFLECTION_HLSL

#include "TransparencyFog.hlsl"

#define TREFL_MAX_DISTANCE  30000.0   // world units a ray may travel, as the water march
#define TREFL_THICKNESS     350.0     // largest depth gap that still counts as a hit
#define TREFL_MAX_RADIANCE  4096.0

struct TransparentReflectionFrame {
    float4x4 ViewProj;
    uint DepthIndex;
    uint Steps;
    uint Refine;
    uint SkyIndex;
    float SkyMip;
    float3 CameraPos;
    float ProjA;
    float ProjB;
    float2 ViewportSize;
};

TransparentReflectionFrame LoadTransparentReflectionFrame( uint index )
{
    GD_HEAP_CB( TransparencyFrameData, cb, index );
    TransparentReflectionFrame f;
    f.ViewProj = cb.ReflViewProj;
    f.DepthIndex = cb.ReflDepthIndex;
    f.Steps = cb.ReflSteps & 0xFFFFu;
    f.Refine = cb.ReflSteps >> 16;
    f.SkyIndex = cb.ReflSkyIndex;
    f.SkyMip = cb.ReflSkyMip;
    f.CameraPos = cb.ReflCameraPos;
    f.ProjA = cb.ReflProjA;
    f.ProjB = cb.ReflProjB;
    f.ViewportSize = cb.ReflViewportSize;
    return f;
}

// Clip w is the view depth; the backdrop depth linearizes to the same scale (reversed-Z, as the water march).
bool TReflProject( TransparentReflectionFrame f, float3 wpos, out float2 uv, out float viewZ )
{
    float4 clip = mul( float4( wpos, 1.0 ), f.ViewProj );
    viewZ = clip.w;
    uv = ( clip.xy / max( clip.w, 1e-4 ) ) * float2( 0.5, -0.5 ) + 0.5;
    return clip.w > 0.0;
}

// Point loads: bilinear depth at silhouettes invents surfaces the ray then "hits" (PS_Water's speckle lesson).
float TReflSceneZ( TransparentReflectionFrame f, float2 uv )
{
    Texture2D<float> depthTex = GD_HEAP( f.DepthIndex );
    int2 px = clamp( int2( uv * f.ViewportSize ), int2( 0, 0 ), int2( f.ViewportSize ) - 1 );
    return f.ProjB / ( depthTex.Load( int3( px, 0 ) ) - f.ProjA );
}

// A rotated disc of backdrop taps around the hit: the frosted blur. radius is in uv units.
float3 TReflBlurredScene( TransparentReflectionFrame f, uint sceneIndex, float2 uv, float radius, float2 pixel )
{
    static const float2 kDisc[8] = {
        float2( 0.0, 0.0 ), float2( 0.53, 0.18 ), float2( -0.30, 0.62 ), float2( -0.70, -0.12 ),
        float2( 0.14, -0.72 ), float2( 0.86, -0.45 ), float2( -0.52, -0.82 ), float2( 0.25, 0.96 ) };
    Texture2D<float4> sceneTex = GD_HEAP( sceneIndex );
    const float angle = 6.2831853 * frac( 52.9829189 * frac( dot( pixel, float2( 0.06711056, 0.00583715 ) ) ) );   // interleaved gradient noise
    const float2x2 rot = float2x2( cos( angle ), -sin( angle ), sin( angle ), cos( angle ) );
    const float2 aspect = float2( f.ViewportSize.y / f.ViewportSize.x, 1.0 );
    float3 sum = 0.0;
    float weight = 0.0;
    [unroll]
    for ( uint k = 0; k < 8; ++k )
    {
        const float2 tapUV = uv + mul( kDisc[k], rot ) * radius * aspect;
        const int2 px = clamp( int2( tapUV * f.ViewportSize ), int2( 0, 0 ), int2( f.ViewportSize ) - 1 );
        const float3 c = sceneTex.Load( int3( px, 0 ) ).rgb;
        if ( all( isfinite( c ) ) ) { sum += min( c, TREFL_MAX_RADIANCE ); weight += 1.0; }
    }
    return weight > 0.0 ? sum / weight : 0.0;
}

// Scene color where the reflected ray meets the backdrop, blurred by distance; confidence 0 on a miss.
float3 TraceTransparentReflection( TransparentReflectionFrame f, uint sceneIndex, float3 wpos, float3 dir, float blurRadius,
    float2 pixel, out float confidence, out float hitDistance )
{
    confidence = 0.0;
    hitDistance = TREFL_MAX_DISTANCE;
    float2 uv;
    float originZ;
    TReflProject( f, wpos, uv, originZ );
    const float startBias = max( 2.0, originZ * 0.002 );

    float3 prevPos = wpos + dir * startBias;
    float prevZ = originZ;
    [loop]
    for ( uint i = 0; i < f.Steps; ++i )
    {
        const float s = (float)( i + 1 ) / (float)f.Steps;
        const float travelled = startBias + TREFL_MAX_DISTANCE * s * s;
        const float3 curPos = wpos + dir * travelled;
        float curZ;
        if ( !TReflProject( f, curPos, uv, curZ ) || any( uv < 0.0 ) || any( uv > 1.0 ) )
            return 0.0;

        const float sceneZ = TReflSceneZ( f, uv );
        // A crossing behind a surface no nearer than the last sample; much nearer ones are occluders the ray passes behind
        if ( curZ - sceneZ >= 0.0 && sceneZ >= prevZ - TREFL_THICKNESS )
        {
            float3 lo = prevPos, hi = curPos;
            float loZ = prevZ;
            float2 hitUV = uv;
            float hitGap = curZ - sceneZ;
            [loop]
            for ( uint j = 0; j < f.Refine; ++j )
            {
                const float3 mid = ( lo + hi ) * 0.5;
                float2 midUV;
                float midZ;
                if ( !TReflProject( f, mid, midUV, midZ ) ) break;
                const float midSceneZ = TReflSceneZ( f, midUV );
                const float midGap = midZ - midSceneZ;
                if ( midGap >= 0.0 && midSceneZ >= loZ - TREFL_THICKNESS ) { hi = mid; hitUV = midUV; hitGap = midGap; }
                else { lo = mid; loZ = midZ; }
            }
            if ( hitGap >= TREFL_THICKNESS ) return 0.0;   // passed behind a thin object into empty space

            // Fade toward the screen borders, where the backdrop runs out, and at the end of the ray
            const float2 edge = smoothstep( 0.0, 0.03, hitUV ) * smoothstep( 0.0, 0.03, 1.0 - hitUV );
            confidence = edge.x * edge.y * saturate( 1.0 - travelled / TREFL_MAX_DISTANCE );
            hitDistance = travelled;
            return TReflBlurredScene( f, sceneIndex, hitUV, blurRadius * travelled / max( originZ + travelled, 1.0 ), pixel );
        }
        prevPos = curPos;
        prevZ = curZ;
    }
    return 0.0;
}

// The look (tuned for dark fantasy ice, not physics): blurred with distance from the surface, frosted toward a dim
// sky haze, tinted by the ice texture, and never fully gone even looking straight down.
#define TREFL_BLUR          0.035     // disc radius in uv for a hit as far behind the surface as in front of it
#define TREFL_SKY_MIP       3.0       // the blurred sky
#define TREFL_HAZE_DISTANCE 2500.0    // world units of reflected path for ~63% frost haze
#define TREFL_HAZE_MAX      0.75
#define TREFL_ICE_TINT      0.65      // how much the ice texture colours the reflection
#define TREFL_COLD_TINT     float3( 0.80, 0.90, 1.0 )
#define TREFL_DARKEN        0.75
#define TREFL_MIN_WEIGHT    0.10
#define TREFL_MAX_WEIGHT    0.85

float3 TReflSky( TransparentReflectionFrame f, float3 dir, float mip, uint legacyCube, SamplerState smpWrap )
{
    [branch] if ( f.SkyIndex != 0xFFFFFFFFu )
    {
        TextureCube skyEnv = GD_HEAP( f.SkyIndex );
        return skyEnv.SampleLevel( smpWrap, normalize( float3( dir.x, max( dir.y, 0.02 ), dir.z ) ), mip ).rgb;   // the lower half is ground bounce
    }
    [branch] if ( legacyCube != 0xFFFFFFFFu )
    {
        TextureCube cube = GD_HEAP( legacyCube );
        return pow( max( cube.SampleLevel( smpWrap, dir, mip ).rgb, 0.0 ), 2.2 );
    }
    return 0.0;
}

// Linear reflected radiance and its blend weight. iceColor: the surface texel, linear. legacyCube (sRGB,
// 0xFFFFFFFF = none) stands in for the sky cube when that is unavailable.
float4 TransparentReflection( uint frameIndex, float3 wpos, float3 N, float3 iceColor, float2 pixel,
    uint legacyCube, SamplerState smpWrap )
{
    TransparencyFrameData tf = LoadTransparencyFrame( frameIndex );
    TransparentReflectionFrame f = LoadTransparentReflectionFrame( frameIndex );

    const float3 V = normalize( f.CameraPos - wpos );
    if ( dot( N, V ) < 0.0 ) N = -N;   // seen from below (the double-sided sheets)
    const float3 R = reflect( -V, N );

    const float3 sky = TReflSky( f, R, f.SkyMip + TREFL_SKY_MIP, legacyCube, smpWrap );
    float3 rgb = sky;
    float hitDistance = TREFL_MAX_DISTANCE;
    [branch] if ( f.Steps > 0 && f.DepthIndex != 0xFFFFFFFFu && tf.OpaqueSceneIndex != 0xFFFFFFFFu )
    {
        float confidence;
        const float3 hit = TraceTransparentReflection( f, tf.OpaqueSceneIndex, wpos, R, TREFL_BLUR, pixel, confidence, hitDistance );
        rgb = lerp( sky, hit, confidence );
        hitDistance = lerp( TREFL_MAX_DISTANCE, hitDistance, confidence );
    }

    // Frost: the longer the reflected path, the more it drowns in a pale, very blurred sky haze
    const float3 haze = TReflSky( f, float3( R.x, max( R.y, 0.35 ), R.z ), f.SkyMip + TREFL_SKY_MIP + 2.0, legacyCube, smpWrap );
    rgb = lerp( rgb, haze, TREFL_HAZE_MAX * ( 1.0 - exp( -hitDistance / TREFL_HAZE_DISTANCE ) ) );

    // Seen through the ice: its own colour (normalized, so dark texels don't black it out) and a cold cast
    const float3 tint = iceColor / max( max( iceColor.r, max( iceColor.g, iceColor.b ) ), 1e-3 );
    rgb *= lerp( 1.0, tint, TREFL_ICE_TINT ) * TREFL_COLD_TINT * TREFL_DARKEN;

    // Schlick with ice's F0 (n = 1.31), remapped so straight down still shows a ghost of the scene
    const float NdotV = saturate( dot( N, V ) );
    const float fresnel = 0.018 + 0.982 * pow( 1.0 - NdotV, 5.0 );
    return float4( rgb, lerp( TREFL_MIN_WEIGHT, TREFL_MAX_WEIGHT, fresnel ) );
}

#endif // D3D12_TRANSPARENT_REFLECTION_HLSL
