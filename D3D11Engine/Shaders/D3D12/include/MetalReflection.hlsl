// Real reflections for environmentalMapping objects (MetalReflections setting) instead of ZenGin's fixed cube: the live
// sky cube, last frame's screen (EvaluateOpaqueSSR) and, with METAL_REFLECT_RT, one ray into the ray-traced scene.
#ifndef D3D12_METALREFLECTION_HLSL
#define D3D12_METALREFLECTION_HLSL

static const float METAL_SKY_MIP = 1.5;       // polished, not a mirror
static const float METAL_TINT = 0.8;          // how much the texture filters the reflection
static const float METAL_ALBEDO_GAIN = 1.8;   // Gothic's metal textures are painted darker than a metal's reflectance
static const float METAL_GRAZING = 0.5;       // Fresnel rise of the weight toward the silhouette

float3 MetalSky( float3 dir )
{
    [branch] if ( SkySpecularIndex == 0xFFFFFFFFu ) return 0.0;
    TextureCube sky = GD_HEAP( SkySpecularIndex );
    return sky.SampleLevel( smp, dir, METAL_SKY_MIP ).rgb * SkyIblIntensity;   // the scale the scene's sky light has
}

#if METAL_REFLECT_RT
// RtSunInline.hlsl may have brought the scene in already, with the same heap base
#ifndef D3D12_RTSCENE_HLSL
#define RT_SCENE_HEAP_BASE ( RtSunSceneIndex - 1u )
#define RT_SCENE_SAMPLER smp
#include "RtScene.hlsl"
#undef RT_SCENE_HEAP_BASE
#undef RT_SCENE_SAMPLER
#endif
#include "RtHitLights.hlsl"

static const float METAL_RT_DISTANCE = 8000.0;
static const float METAL_RT_CONE = 0.004;       // radians per unit of travel, picks the hit's texture mip
static const float METAL_RT_LIGHT_GAIN = 12.0;  // as WaterRayTracingLightGain
static const float METAL_RT_SPREAD = 0.09;      // brushed-metal cone, tangent of its half angle
static const uint  METAL_RT_MAX_LIGHTS = 3u;    // shadow rays per hit

// Reduced ComputeSunLightingPBR at a hit, as WaterRT.hlsl's LightSurface
float3 MetalLightHit( float3 albedo, float3 N, float3 wpos, float light )
{
    const float3 sunCol = SrgbToLinear( SunColor );
    const float worldAO = lerp( 1.0, light, WorldAOStrength );
    const float shadowAO = lerp( 1.0, light, ShadowAOStrength );

    float3 ambient = albedo * AmbientStrength * dot( sunCol, 0.3333 ) * shadowAO;
    [branch] if ( SkyIrradianceIndex != 0xFFFFFFFFu )
    {
        TextureCube irr = GD_HEAP( SkyIrradianceIndex );
        ambient = lerp( ambient, irr.SampleLevel( smp, N, 0 ).rgb * albedo * shadowAO * SkyIblIntensity, lerp( 1.0, light, SkyOccStrength ) );
    }
    float3 lit = ambient + albedo * SrgbToLinear( NightFill ) * worldAO;

    const float3 origin = wpos + N * 4.0;
    const float NdotL = saturate( dot( N, SunDirWS ) );
    [branch] if ( NdotL > 0.0 && SunIntensity > 0.0 )
    {
        RayDesc sunRay;
        sunRay.Origin = origin;
        sunRay.Direction = SunDirWS;
        sunRay.TMin = 1.0;
        sunRay.TMax = 60000.0;
        lit += albedo * ( 1.0 / PBR_PI ) * sunCol * ( SunIntensity * NdotL * worldAO * TraceVisibility( sunRay, 0xFF, false, 8.0 ) );
    }

    const uint count = MetalRtLights >> 20;
    [branch] if ( count != 0u )
    {
        StructuredBuffer<GPULight> lights = GD_HEAP( MetalRtLights & 0xFFFFFu );
        uint traced = 0u;
        [loop] for ( uint k = 0; k < count && traced < METAL_RT_MAX_LIGHTS; ++k )
        {
            GPULight L = lights[k];
            float3 l;
            float dist;
            const float w = RtLightWeight( L, wpos, N, l, dist );
            if ( w <= 0.0 ) continue;
            ++traced;
            lit += albedo * L.Color.rgb * ( METAL_RT_LIGHT_GAIN / PBR_PI * w * TraceVisibility( RtLightShadowRay( origin, l, dist ), kRtLightTraceMask, false, 8.0 ) );
        }
    }
    return lit;
}

float3 TraceMetalReflection( float3 wpos, float3 geomN, float3 dir )
{
    const float viewDistance = length( CamPosWS - wpos );
    RayDesc ray;
    ray.Origin = wpos + geomN * 2.0;
    ray.Direction = dir;
    ray.TMin = 6.0;   // past the low-poly facets around the start point
    ray.TMax = METAL_RT_DISTANCE;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline( RtsScene(), RAY_FLAG_NONE, 0xFF, ray );
    while ( q.Proceed() )
    {
        if ( q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE ) continue;
        Tri t = FetchTri( q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex() );
        if ( PassesAlpha( t, q.CandidateTriangleBarycentrics(), METAL_RT_CONE * ( viewDistance + q.CandidateTriangleRayT() ), 0.0 ) )
            q.CommitNonOpaqueTriangleHit();
    }
    if ( q.CommittedStatus() != COMMITTED_TRIANGLE_HIT ) return MetalSky( dir );

    const float dist = q.CommittedRayT();
    const float2 bary = q.CommittedTriangleBarycentrics();
    const float3 hitPos = ray.Origin + dir * dist;
    Tri tri = FetchTri( q.CommittedInstanceID(), q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex() );
    float3 N = normalize( mul( (float3x3)q.CommittedObjectToWorld3x4(), cross( tri.p[1] - tri.p[0], tri.p[2] - tri.p[0] ) ) );
    if ( dot( N, dir ) > 0.0 ) N = -N;
    const float light = tri.light[0] + bary.x * ( tri.light[1] - tri.light[0] ) + bary.y * ( tri.light[2] - tri.light[0] );

    float3 albedo = float3( 0.10, 0.075, 0.05 );
    [branch] if ( ( tri.material & kMatNoTexture ) == 0u )
    {
        Texture2D tex = GD_HEAP_NONUNIFORM( tri.material & kMatSlotMask );
        const float lod = max( TextureLod( tri, METAL_RT_CONE * ( viewDistance + dist ), abs( dot( N, dir ) ) ), 0.0 );
        albedo = DelightDiffuse( SrgbToLinear( tex.SampleLevel( smp, InterpUV( tri, bary ), lod ).rgb ) );
    }
    const float fade = smoothstep( METAL_RT_DISTANCE * 0.8, METAL_RT_DISTANCE, dist );
    return lerp( MetalLightHit( albedo, N, hitPos, light ), MetalSky( dir ), fade );
}
#endif

// `strength` = the material's env strength. Where nothing is known of the reflected direction (blocked sky, no hit) the
// surface keeps its own shading.
SurfaceOverlay SampleMetalReflection( float3 wpos, float3 N, float3 geomN, float3 V, float3 albedo, float strength,
                                      float objectLight, float ao )
{
    float3 R = reflect( -V, N );
    R = normalize( R + geomN * max( 0.05 - dot( R, geomN ), 0.0 ) );   // normal maps must not aim it into the surface

    float3 reflected;     // premultiplied by `known`
    float known;
    bool traced = false;
#if METAL_REFLECT_RT
    [branch] if ( RtSunSceneIndex != 0u )
    {
        // A fixed ring of rays: softens silhouettes without noise, which would need a temporal resolve
        static const float2 kRing[4] = { float2( 0.35, 0.94 ), float2( -0.94, 0.35 ), float2( -0.35, -0.94 ), float2( 0.94, -0.35 ) };
        const float3 T = normalize( cross( R, abs( R.y ) < 0.9 ? float3( 0, 1, 0 ) : float3( 1, 0, 0 ) ) );
        const float3 B = cross( R, T );
        reflected = 0.0;
        [loop] for ( uint k = 0; k < 4u; ++k )
            reflected += 0.25 * TraceMetalReflection( wpos, geomN, normalize( R + ( T * kRing[k].x + B * kRing[k].y ) * METAL_RT_SPREAD ) );
        known = 1.0;
        traced = true;
    }
#endif
    [branch] if ( !traced )
    {
        float skyVis = SkySpecularIndex != 0xFFFFFFFFu ? lerp( 1.0, objectLight, SkyOccStrength ) : 0.0;
        const float geoVis = SampleSkyVisibility( wpos, geomN );
        if ( geoVis >= 0.0 ) skyVis = min( skyVis, geoVis );
        float hit;
        const float3 screen = EvaluateOpaqueSSR( wpos, N, V, 0.0, hit );
        known = lerp( skyVis, 1.0, hit );
        reflected = lerp( MetalSky( R ) * skyVis, screen, hit );
    }

    const float3 tint = saturate( albedo * METAL_ALBEDO_GAIN );
    const float grazing = pow( 1.0 - saturate( dot( N, V ) ), 5.0 );
    const float base = saturate( strength * MetalStrength );
    const float weight = lerp( base, 1.0, grazing * METAL_GRAZING ) * saturate( base * 4.0 ) * ao;
    SurfaceOverlay o;
    o.add = reflected * lerp( 1.0, tint, METAL_TINT ) * weight;
    o.keep = 1.0 - weight * known;
    o.gammaSpace = false;
    return o;
}

#endif // D3D12_METALREFLECTION_HLSL
