// Real reflections for environmentalMapping objects (MetalReflections setting) instead of ZenGin's fixed cube: the live
// sky cube, last frame's screen (EvaluateOpaqueSSR) and, with METAL_REFLECT_RT, rays into the ray-traced scene.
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

// Reduced ComputeSunLightingPBR at a hit without the sun, as WaterRT.hlsl's LightSurface
float3 MetalAmbientHit( float3 albedo, float3 N, float light )
{
    const float worldAO = lerp( 1.0, light, WorldAOStrength );
    const float shadowAO = lerp( 1.0, light, ShadowAOStrength );
    float3 ambient = albedo * AmbientStrength * dot( SrgbToLinear( SunColor ), 0.3333 ) * shadowAO;
    [branch] if ( SkyIrradianceIndex != 0xFFFFFFFFu )
    {
        TextureCube irr = GD_HEAP( SkyIrradianceIndex );
        ambient = lerp( ambient, irr.SampleLevel( smp, N, 0 ).rgb * albedo * shadowAO * SkyIblIntensity, lerp( 1.0, light, SkyOccStrength ) );
    }
    return ambient + albedo * SrgbToLinear( NightFill ) * worldAO;
}

// Ray k of a fixed ring: softens silhouettes without noise, which would need a temporal resolve
float3 MetalRingDir( float3 R, uint k )
{
    static const float2 kRing[4] = { float2( 0.35, 0.94 ), float2( -0.94, 0.35 ), float2( -0.35, -0.94 ), float2( 0.94, -0.35 ) };
    const float3 T = normalize( cross( R, abs( R.y ) < 0.9 ? float3( 0, 1, 0 ) : float3( 1, 0, 0 ) ) );
    return normalize( R + ( T * kRing[k].x + cross( R, T ) * kRing[k].y ) * METAL_RT_SPREAD );
}

// The ring rays and the shadow rays of their hits share one loop around a single ray query. A driver inlines the traversal
// at every TraceRayInline and unrolls loops of a fixed length; written that way, AMD's compiler took 1.2 GB of address
// space per lit pipeline (100 MB like this), more than the 32-bit game has left, and CreateGraphicsPipelineState failed.
// What lives across the traversal is kept small: it costs every pixel of the shader registers.
float3 TraceMetalRays( float3 wpos, float3 geomN, float3 R )
{
    const uint lightCount = MetalRtLights >> 20;
    lf_t3 sum = 0.0;
    uint k = 0u;
    // The ray: a ring ray, or while `next` is not 0 the shadow ray of the hit being lit
    float3 origin = wpos + geomN * 2.0;
    float3 rayDir = MetalRingDir( R, 0u );
    float tMax = METAL_RT_DISTANCE;
    uint next = 0u, traced = 0u;   // the hit's next light; 1 is the sun
    lf_t3 N = 0.0, albedo = 0.0, lit = 0.0, pending = 0.0;
    lf_t ao = 1.0, skyPart = 0.0;

    [loop] while ( k < 4u )
    {
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = rayDir;
        ray.TMin = next != 0u ? 1.0 : 6.0;   // ring rays: past the low-poly facets around the start point
        ray.TMax = tMax;
        RayQuery<RAY_FLAG_NONE> q;
        q.TraceRayInline( RtsScene(), next != 0u ? ( RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH ) : RAY_FLAG_NONE,
                          next > 2u ? kRtLightTraceMask : 0xFFu, ray );
        while ( q.Proceed() )
        {
            if ( q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE ) continue;
            Tri t = FetchTri( q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex() );
            if ( PassesAlpha( t, q.CandidateTriangleBarycentrics(), METAL_RT_CONE * ( length( CamPosWS - wpos ) + q.CandidateTriangleRayT() ), 0.0 ) )
                q.CommitNonOpaqueTriangleHit();
        }
        const bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
        [branch] if ( next != 0u )
        {
            if ( !hit ) lit += pending;
        }
        else if ( hit )
        {
            const float dist = q.CommittedRayT();
            const float2 bary = q.CommittedTriangleBarycentrics();
            Tri tri = FetchTri( q.CommittedInstanceID(), q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex() );
            float3 n = normalize( mul( (float3x3)q.CommittedObjectToWorld3x4(), cross( tri.p[1] - tri.p[0], tri.p[2] - tri.p[0] ) ) );
            if ( dot( n, rayDir ) > 0.0 ) n = -n;
            const float light = tri.light[0] + bary.x * ( tri.light[1] - tri.light[0] ) + bary.y * ( tri.light[2] - tri.light[0] );
            float3 a = float3( 0.10, 0.075, 0.05 );
            [branch] if ( ( tri.material & kMatNoTexture ) == 0u )
            {
                Texture2D tex = GD_HEAP_NONUNIFORM( tri.material & kMatSlotMask );
                const float lod = max( TextureLod( tri, METAL_RT_CONE * ( length( CamPosWS - wpos ) + dist ), abs( dot( n, rayDir ) ) ), 0.0 );
                a = DelightDiffuse( SrgbToLinear( tex.SampleLevel( smp, InterpUV( tri, bary ), lod ).rgb ) );
            }
            lit = lf_t3( MetalAmbientHit( a, n, light ) );
            ao = lf_t( lerp( 1.0, light, WorldAOStrength ) );
            skyPart = lf_t( smoothstep( METAL_RT_DISTANCE * 0.8, METAL_RT_DISTANCE, dist ) );
            origin += rayDir * dist + n * 4.0;
            N = lf_t3( n );
            albedo = lf_t3( a );
            next = 1u;
            traced = 0u;
        }
        else
        {
            lit = 0.0;
            skyPart = 1.0;
        }

        bool done = true;
        [branch] if ( next != 0u )
        {
            const float3 hitPos = origin - N * 4.0;
            // The next light that reaches the hit
            [loop] while ( next <= lightCount + 1u && traced < METAL_RT_MAX_LIGHTS )
            {
                const uint l = next++;
                if ( l == 1u )
                {
                    const float NdotL = saturate( dot( N, SunDirWS ) );
                    if ( NdotL <= 0.0 || SunIntensity <= 0.0 ) continue;
                    pending = lf_t3( albedo * ( 1.0 / PBR_PI ) * SrgbToLinear( SunColor ) * ( SunIntensity * NdotL * ao ) );
                    rayDir = SunDirWS;
                    tMax = 60000.0;
                }
                else
                {
                    StructuredBuffer<GPULight> lights = GD_HEAP( MetalRtLights & 0xFFFFFu );
                    GPULight L = lights[l - 2u];
                    float3 toLight;
                    float dist;
                    const float w = RtLightWeight( L, hitPos, N, toLight, dist );
                    if ( w <= 0.0 ) continue;
                    ++traced;
                    pending = lf_t3( albedo * L.Color.rgb * ( METAL_RT_LIGHT_GAIN / PBR_PI * w ) );
                    rayDir = toLight;
                    tMax = max( dist - kRtLightNearClip, 1.0 );
                }
                done = false;
                break;
            }
        }
        [branch] if ( done )
        {
            sum += lf_t3( lerp( lit, MetalSky( MetalRingDir( R, k ) ), skyPart ) );
            next = 0u;
            ++k;
            origin = wpos + geomN * 2.0;
            rayDir = MetalRingDir( R, k & 3u );
            tMax = METAL_RT_DISTANCE;
        }
    }
    return sum * 0.25;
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
        reflected = TraceMetalRays( wpos, geomN, R );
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

// An object's reflection: the one above, or ZenGin's env texture (envLight: its light, GetVobEnvLight)
SurfaceOverlay SampleObjectOverlay( MaterialFxEntry fx, float3 wpos, float3 N, float3 geomN, float3 V, float3 rDx, float3 rDy,
                                    float3 albedo, float objectLight, float envLight, float ao )
{
    SurfaceOverlay overlay;
    [branch] if ( MetalStrength > 0.0 && fx.EnvStrength > 0.0 )
        overlay = SampleMetalReflection( wpos, N, geomN, V, albedo, fx.EnvStrength, objectLight, ao );
    else
        overlay = SampleEnvMap( N, geomN, V, rDx, rDy, ViewAxisX.xyz, ViewAxisY.xyz, fx, envLight, smp );
    return overlay;
}

#endif // D3D12_METALREFLECTION_HLSL
