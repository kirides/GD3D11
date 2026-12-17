// Real reflections for reflective blended world surfaces (frozen lakes, env-mapped glass): a screen-space march
// against the transparency backdrop (opaque scene + water + fog, this frame), the live sky cube where it misses.
#ifndef D3D12_TRANSPARENT_REFLECTION_HLSL
#define D3D12_TRANSPARENT_REFLECTION_HLSL

#include "TransparencyFog.hlsl"

#define TREFL_MAX_DISTANCE  30000.0   // world units a ray may travel, as the water march
#define TREFL_THICKNESS     350.0     // largest depth gap that still counts as a hit, far away
#define TREFL_MAX_RADIANCE  4096.0

// The look (tuned for dark fantasy ice, not physics): blurred with distance from the surface, frosted toward a dim
// sky haze, tinted by the ice texture, and never fully gone even looking straight down.
#define TREFL_BLUR          0.08      // disc radius in uv for a hit as far behind the surface as in front of it
#define TREFL_BLUR_MIN      0.004     // even contact reflections are soft
#define TREFL_BUMP          4.0       // world units of relief the ice texture's luminance gives the surface
#define TREFL_SKY_MIP       2.0       // the blurred sky
#define TREFL_HAZE_DISTANCE 2500.0    // world units of reflected path for ~63% frost haze
#define TREFL_HAZE_MAX      0.75
#define TREFL_ICE_TINT      0.65      // how much the ice texture colours the reflection
#define TREFL_COLD_TINT     float3( 0.80, 0.90, 1.0 )
#define TREFL_DARKEN        0.75
#define TREFL_MIN_WEIGHT    0.10
#define TREFL_SSPR_WAVER    0.04      // screen uv the bumped normal shifts the planar lookup
#define TREFL_MAX_WEIGHT    0.85

float TReflBlurRadius( float travelled, float originZ )
{
    return TREFL_BLUR_MIN + TREFL_BLUR * travelled / max( originZ + travelled, 1.0 );
}

// Bumps N by a height field through screen derivatives (no tangents needed). Call outside divergent branches.
float3 TReflBumpNormal( float3 N, float3 wpos, float height )
{
    const float3 dpdx = ddx( wpos ), dpdy = ddy( wpos );
    const float3 r1 = cross( dpdy, N ), r2 = cross( N, dpdx );
    const float det = dot( dpdx, r1 );
    const float3 grad = sign( det ) * ( ddx( height ) * r1 + ddy( height ) * r2 );
    const float3 bumped = abs( det ) * N - grad;
    return dot( bumped, bumped ) > 1e-12 ? normalize( bumped ) : N;
}

struct TransparentReflectionFrame {
    float4x4 ViewProj;
    uint DepthIndex;
    uint Steps;
    uint Refine;
    uint SkyIndex;
    float SkyMip;
    uint SsprIndex;
    float SsprPlaneY;
    float3 CameraPos;
    float ProjA;
    float ProjB;
    float2 ViewportSize;
    uint RtScene;
    float3 SunDir;
    float Ambient;
    float3 SunRadiance;
    uint IrradianceIndex;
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
    f.SkyMip = 1.0;
    f.SsprIndex = cb.ReflSsprIndex;
    f.SsprPlaneY = cb.ReflSsprPlaneY;
    f.CameraPos = cb.ReflCameraPos;
    f.ProjA = cb.ReflProjA;
    f.ProjB = cb.ReflProjB;
    f.ViewportSize = float2( cb.ReflViewport & 0xFFFFu, cb.ReflViewport >> 16 );
    f.RtScene = cb.ReflRtScene;
    f.SunDir = cb.ReflSunDir;
    f.Ambient = cb.ReflAmbient;
    f.SunRadiance = cb.ReflSunRadiance;
    f.IrradianceIndex = cb.ReflIrradianceIndex;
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

// The planar reflection (Sspr.hlsl) around uv, blurred like the march's hits; empty texels don't count.
float3 TReflPlanar( TransparentReflectionFrame f, float2 uv, float viewZ, float reflectY, float2 pixel,
    out float coverage, out float travelled )
{
    Texture2D<float4> tex = GD_HEAP( f.SsprIndex );
    uint w, h;
    tex.GetDimensions( w, h );
    const float2 size = float2( w, h );
    const float centerH = tex.Load( int3( clamp( int2( uv * size ), int2( 0, 0 ), int2( size ) - 1 ), 0 ) ).a;
    // The reflected path to a point centerH above the plane; a miss in the centre blurs as if far away
    travelled = centerH > 0.0 ? centerH / max( reflectY, 0.05 ) : TREFL_MAX_DISTANCE * 0.25;
    const float radius = TReflBlurRadius( travelled, viewZ );

    static const float2 kDisc[8] = {
        float2( 0.0, 0.0 ), float2( 0.53, 0.18 ), float2( -0.30, 0.62 ), float2( -0.70, -0.12 ),
        float2( 0.14, -0.72 ), float2( 0.86, -0.45 ), float2( -0.52, -0.82 ), float2( 0.25, 0.96 ) };
    const float angle = 6.2831853 * frac( 52.9829189 * frac( dot( pixel, float2( 0.06711056, 0.00583715 ) ) ) );
    const float2x2 rot = float2x2( cos( angle ), -sin( angle ), sin( angle ), cos( angle ) );
    const float2 aspect = float2( size.y / size.x, 1.0 );
    float3 sum = 0.0;
    float heights = 0.0, count = 0.0;
    [unroll]
    for ( uint k = 0; k < 8; ++k )
    {
        const float2 tapUV = uv + mul( kDisc[k], rot ) * radius * aspect;
        const float4 c = tex.Load( int3( clamp( int2( tapUV * size ), int2( 0, 0 ), int2( size ) - 1 ), 0 ) );
        if ( c.a > 0.0 ) { sum += c.rgb; heights += c.a; count += 1.0; }
    }
    coverage = count / 8.0;
    if ( count == 0.0 ) return 0.0;
    travelled = ( heights / count ) / max( reflectY, 0.05 );
    // Toward the screen edges the mirrored content runs out
    const float2 edge = smoothstep( 0.0, 0.03, uv ) * smoothstep( 0.0, 0.03, 1.0 - uv );
    coverage *= edge.x * edge.y;
    return sum / count;
}

// Scene color where the reflected ray meets the backdrop, blurred by distance; confidence 0 on a miss.
float3 TraceTransparentReflection( TransparentReflectionFrame f, uint sceneIndex, float3 wpos, float3 dir, float2 pixel, out float confidence, out float hitDistance )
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
        // Thin near the camera: a ray passing behind a creature must not smear it downward
        const float thickness = clamp( curZ * 0.02, 40.0, TREFL_THICKNESS );
        if ( curZ - sceneZ >= 0.0 && sceneZ >= prevZ - thickness )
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
                if ( midGap >= 0.0 && midSceneZ >= loZ - thickness ) { hi = mid; hitUV = midUV; hitGap = midGap; }
                else { lo = mid; loZ = midZ; }
            }
            if ( hitGap >= thickness ) return 0.0;   // passed behind a thin object into empty space

            // Fade toward the screen borders, where the backdrop runs out, and at the end of the ray
            const float2 edge = smoothstep( 0.0, 0.03, hitUV ) * smoothstep( 0.0, 0.03, 1.0 - hitUV );
            confidence = edge.x * edge.y * saturate( 1.0 - travelled / TREFL_MAX_DISTANCE );
            hitDistance = travelled;
            return TReflBlurredScene( f, sceneIndex, hitUV, TReflBlurRadius( travelled, originZ ), pixel );
        }
        prevPos = curPos;
        prevZ = curZ;
    }
    return 0.0;
}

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

#if RT_TRANSPARENT_REFLECT
// Ray-traced reflections against the frame's scene (D3D12RayTracing::PixelScene; NPCs included). Hits the camera
// sees take the lit backdrop, so point lights reach them; the rest get sun + sky. Needs World.hlsl's smp.
static uint g_TReflRtScene;
#define RT_SCENE_HEAP_BASE ( g_TReflRtScene - 1u )
#define RT_SCENE_SAMPLER smp
#include "RtScene.hlsl"
#undef RT_SCENE_HEAP_BASE
#undef RT_SCENE_SAMPLER

#define TREFL_RT_CONE 0.0015   // radians per unit of travel for texture LOD, about a pixel at 1080p

float3 TReflShadeRtHit( TransparentReflectionFrame f, uint sceneIndex, float3 origin, float3 dir, float t, uint instanceId,
    uint instanceIndex, uint geometry, uint primitive, float2 bary, float3x4 objectToWorld, float viewDistance, float2 pixel )
{
    const float3 wpos = origin + dir * t;
    float2 uv;
    float hitZ;
    if ( TReflProject( f, wpos, uv, hitZ ) && all( uv > 0.002 ) && all( uv < 0.998 ) )
    {
        if ( abs( TReflSceneZ( f, uv ) - hitZ ) < max( 30.0, hitZ * 0.015 ) )
            return TReflBlurredScene( f, sceneIndex, uv, TReflBlurRadius( t, viewDistance ), pixel );
    }

    Tri tri = FetchTri( instanceId, instanceIndex, geometry, primitive );
    float3 N = normalize( mul( (float3x3)objectToWorld, cross( tri.p[1] - tri.p[0], tri.p[2] - tri.p[0] ) ) );
    if ( dot( N, dir ) > 0.0 ) N = -N;
    const float light = tri.light[0] + bary.x * ( tri.light[1] - tri.light[0] ) + bary.y * ( tri.light[2] - tri.light[0] );

    float3 albedo = float3( 0.10, 0.075, 0.05 );
    [branch] if ( ( tri.material & kMatNoTexture ) == 0u )
    {
        Texture2D tex = GD_HEAP_NONUNIFORM( tri.material & kMatSlotMask );
        const float lod = max( TextureLod( tri, tex, TREFL_RT_CONE * ( viewDistance + t ), abs( dot( N, dir ) ) ), 0.0 );
        albedo = SrgbToLinear( tex.SampleLevel( smp, InterpUV( tri, bary ), lod ).rgb );
        const float lum = dot( albedo, float3( 0.2126, 0.7152, 0.0722 ) );
        albedo = saturate( albedo * lerp( 1.0, 1.0 / max( sqrt( lum + 1e-4 ), 0.2 ), 0.5 ) );   // the lit passes' de-lighting
    }

    float3 ambient = albedo * f.Ambient * light;
    [branch] if ( f.IrradianceIndex != 0xFFFFFFFFu )
    {
        TextureCube irr = GD_HEAP( f.IrradianceIndex );
        ambient = irr.SampleLevel( smp, N, 0 ).rgb * albedo * f.Ambient * lerp( 1.0, light, 0.5 );
    }
    float3 direct = 0.0;
    const float NdotL = saturate( dot( N, f.SunDir ) );
    [branch] if ( NdotL > 0.0 && any( f.SunRadiance > 0.0 ) )
    {
        RayDesc sunRay;
        sunRay.Origin = wpos + N * 4.0;
        sunRay.Direction = f.SunDir;
        sunRay.TMin = 0.0;
        sunRay.TMax = 60000.0;
        direct = albedo * ( 1.0 / 3.14159265 ) * f.SunRadiance * NdotL * TraceVisibility( sunRay, 0xFF, false, 1.0 );
    }
    return ambient + direct;
}

// Nearest hit along the reflection ray, alpha-tested foliage included; confidence 0 on a miss.
float3 TraceTransparentReflectionRt( TransparentReflectionFrame f, uint sceneIndex, float3 wpos, float3 N, float3 dir,
    float viewDistance, float2 pixel, out float confidence, out float hitDistance )
{
    confidence = 0.0;
    hitDistance = TREFL_MAX_DISTANCE;
    g_TReflRtScene = f.RtScene;

    RayDesc ray;
    ray.Origin = wpos + N * 2.0;
    ray.Direction = dir;
    ray.TMin = 1.0;
    ray.TMax = TREFL_MAX_DISTANCE;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline( RtsScene(), RAY_FLAG_NONE, 0xFF, ray );   // RtScene.hlsl's Scene macro ends with the include
    while ( q.Proceed() )
    {
        if ( q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE ) continue;
        Tri t = FetchTri( q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex() );
        if ( PassesAlphaThreshold( t, q.CandidateTriangleBarycentrics(), TREFL_RT_CONE * ( viewDistance + q.CandidateTriangleRayT() ), 0.0, 0.5 ) )
            q.CommitNonOpaqueTriangleHit();
    }
    if ( q.CommittedStatus() != COMMITTED_TRIANGLE_HIT ) return 0.0;

    hitDistance = q.CommittedRayT();
    confidence = saturate( ( TREFL_MAX_DISTANCE - hitDistance ) / ( TREFL_MAX_DISTANCE * 0.15 ) );
    return min( TReflShadeRtHit( f, sceneIndex, ray.Origin, dir, hitDistance, q.CommittedInstanceID(), q.CommittedInstanceIndex(),
        q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), q.CommittedObjectToWorld3x4(),
        viewDistance, pixel ), TREFL_MAX_RADIANCE );
}
#endif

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
    bool traced = false;
#if RT_TRANSPARENT_REFLECT
    [branch] if ( f.RtScene != 0u && f.DepthIndex != 0xFFFFFFFFu && tf.OpaqueSceneIndex != 0xFFFFFFFFu )
    {
        float confidence;
        const float3 hit = TraceTransparentReflectionRt( f, tf.OpaqueSceneIndex, wpos, N, R, length( f.CameraPos - wpos ), pixel,
            confidence, hitDistance );
        rgb = lerp( sky, hit, confidence );
        hitDistance = lerp( TREFL_MAX_DISTANCE, hitDistance, confidence );
        traced = true;
    }
#endif
    // Flat ice: the planar reflection replaces the march (no stepping, no smearing under creatures)
    [branch] if ( !traced && f.SsprIndex != 0xFFFFFFFFu && abs( wpos.y - f.SsprPlaneY ) < 8.0 )
    {
        float coverage, travelled;
        const float2 uv = pixel / f.ViewportSize + N.xz * TREFL_SSPR_WAVER;
        const float3 planar = TReflPlanar( f, uv, length( f.CameraPos - wpos ), R.y, pixel, coverage, travelled );
        rgb = lerp( sky, planar, coverage );
        hitDistance = lerp( TREFL_MAX_DISTANCE, travelled, coverage );
        traced = true;
    }
    [branch] if ( !traced && f.Steps > 0 && f.DepthIndex != 0xFFFFFFFFu && tf.OpaqueSceneIndex != 0xFFFFFFFFu )
    {
        float confidence;
        const float3 hit = TraceTransparentReflection( f, tf.OpaqueSceneIndex, wpos, R, pixel, confidence, hitDistance );
        rgb = lerp( sky, hit, confidence );
        hitDistance = lerp( TREFL_MAX_DISTANCE, hitDistance, confidence );
    }

    // Frost: the longer the reflected path, the more it drowns in a pale, very blurred sky haze
    float3 haze = TReflSky( f, float3( R.x, max( R.y, 0.35 ), R.z ), f.SkyMip + TREFL_SKY_MIP + 1.0, legacyCube, smpWrap );
    haze = lerp( dot( haze, float3( 0.2126, 0.7152, 0.0722 ) ), haze, 0.4 ) * TREFL_COLD_TINT;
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
