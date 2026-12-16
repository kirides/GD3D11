#pragma once

// FEAT_WETNESS 0 (only ever set with IGPU_TUNING, while the scene has never been wet; see D3D12ShaderBackend): the
// wetness code is compiled out of the lit shaders, which frees ~12 registers there. 1 = as before.
#ifndef FEAT_WETNESS
#define FEAT_WETNESS 1
#endif

// Scene wetness for the D3D12 Forward+ lit passes (World/Vob/Skeletal.hlsl): D3D11's deferred wet surface
// (Shaders/include/RainWetnessSample.h, included by PBRLighting.hlsl) evaluated per fragment in world space.
// Needs ShadowCB's wetness and wet-sky blocks, FogCB's CamPosWS, and the samplers `smp` (wrap) and `shadowCmp`.

// Rain-reach Poisson disk: the first 16 entries of ShadowSampling.h's g_PoissonDisk32; the first 8 are the inner ring.
static const float2 g_RainPoisson16[16] = {
    float2( -0.94201624, -0.39906216 ), float2(  0.94558609, -0.76890725 ),
    float2( -0.09418410, -0.92938870 ), float2(  0.34495938,  0.29387760 ),
    float2( -0.91588581,  0.45771432 ), float2( -0.81544232, -0.87912464 ),
    float2( -0.38277543,  0.27676845 ), float2(  0.97484398,  0.75648379 ),
    float2(  0.44323325, -0.97511554 ), float2(  0.53742981, -0.47373420 ),
    float2( -0.26496911, -0.41893023 ), float2(  0.79197514,  0.19090188 ),
    float2( -0.24188840,  0.99706507 ), float2( -0.81409955,  0.91437590 ),
    float2(  0.19984126,  0.78641367 ), float2(  0.14383161, -0.14100790 )
};

// 1 where rain reaches wpos, 0 under cover; 1:1 with D3D11's ComputeRainWetness (ShadowSampling.h). The kernel is
// sized in world units because this rain map spans 3x D3D11's. Outside the rain camera: assume open sky.
float SampleRainReach( float3 wpos )
{
    Texture2D rainMap = GD_HEAP( RainShadowIndex );

    float4 clip = mul( float4( wpos, 1.0 ), RainViewProj );
    clip.xyz /= clip.w;                                       // no-op for the ortho cast; kept for parity with IsWet()
    float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    if ( any( uv < 0.0 ) || any( uv > 1.0 ) || clip.z < 0.0 || clip.z > 1.0 )
        return 1.0;

    // World -> clip scale per axis (row-vector mul, so the columns of RainViewProj).
    float sx = length( float3( RainViewProj._11, RainViewProj._21, RainViewProj._31 ) );
    float sy = length( float3( RainViewProj._12, RainViewProj._22, RainViewProj._32 ) );
    float sz = length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) );

    float2 radiusUV = float2( sx, sy ) * ( 0.5 * RAIN_WET_BLUR_WORLD );
    float zReceiver = clip.z - ( 0.0001 + RAIN_WET_BLUR_WORLD * sz );

    // Gaussian weights, sigma = 0.5 * radius: exp(-r^2 / (2*sigma^2)).
    const float wCenter = 1.0;
    const float rInner  = 0.45;
    const float wInner  = 0.66698;   // exp(-0.45^2 * 2)
    const float wOuter  = 0.13534;   // exp(-1.00^2 * 2)

    float sum = wCenter * rainMap.SampleCmpLevelZero( shadowCmp, uv, zReceiver );
    float weight = wCenter;

    [unroll] for ( int i = 0; i < 8; ++i )
    {
        sum += wInner * rainMap.SampleCmpLevelZero( shadowCmp, uv + g_RainPoisson16[i] * ( rInner * radiusUV ), zReceiver );
        weight += wInner;
    }
    [unroll] for ( int j = 0; j < 16; ++j )
    {
        sum += wOuter * rainMap.SampleCmpLevelZero( shadowCmp, uv + g_RainPoisson16[j] * radiusUV, zReceiver );
        weight += wOuter;
    }

    return smoothstep( 0.0, 1.0, saturate( sum / weight ) );
}

#include "Snow.hlsl"

// Snow and wetness of one fragment, sharing one rain-map lookup. Snow goes over the wet surface, and where it lies the
// ground is not wet (the film, puddles and sheen scale with what is left). N/albedo/orm (AO, roughness, metallic)
// change in place: wet, N becomes the rippled diffuse normal, albedo darkens and roughness dips toward water (what the
// sky IBL and opaque SSR reflect with). The returned WetSurface feeds ApplyWetCoat and the point lights.
// geomN = the normalized interpolated vertex normal; snowSurface = SNOW_SURFACE_*.
WetSurface ApplySceneWeather( float3 wpos, float3 geomN, inout float3 N, inout float3 albedo, inout float3 orm, uint snowSurface )
{
    WetSurface wet = (WetSurface)0;
    wet.roughness = WET_FILM_ROUGHNESS;
    wet.rippleN = N;
    wet.coatN = N;
    if ( RainShadowIndex == 0xffffffff ) return wet;   // no rain map: neither can tell open sky from cover
#if FEAT_WETNESS
    const bool wetOn = SceneWetness > 0.0 && DistortionIndex != 0xffffffff;
#else
    const bool wetOn = false;
#endif
#if FEAT_SNOW
    const bool snowOn = SnowCover > 0.0;
#else
    const bool snowOn = false;
#endif
    [branch]
    if ( !wetOn && !snowOn ) return wet;

    const float reach = SampleRainReach( wpos );
    float snow = 0.0;
#if FEAT_SNOW
    SnowPrint pr;
    pr.trough = 0.0;
    pr.rim = 0.0;
    pr.grad = float2( 0.0, 0.0 );
    [branch]
    if ( snowOn )
    {
        snow = SnowAmount( wpos, geomN, reach, snowSurface );
        [branch]
        if ( snow > 0.0 && snowSurface == SNOW_SURFACE_GROUND )
        {
            pr = SampleSnowPrint( wpos );
            snow = SnowAfterPrint( snow, pr );
        }
    }
#endif
#if FEAT_WETNESS
    [branch]
    if ( wetOn )
    {
        Texture2D distTex = GD_HEAP( DistortionIndex );
        wet = EvaluateWetSurface( reach * SceneWetness * ( 1.0 - snow ), N, geomN, wpos, distance( wpos, CamPosWS ),
            distTex, smp, RainTime, RainFxWeight );
        [branch]
        if ( wet.wetness > 0.0 )
        {
            N = wet.rippleN;
            orm.g = lerp( orm.g, lerp( 0.10, 0.02, wet.puddle ), wet.wetness );
            ApplyWetAlbedo( albedo, wet );
        }
    }
#endif
#if FEAT_SNOW
    [branch]
    if ( snow > 0.0 )
    {
        ApplySnowSurface( snow, wpos, geomN, snowSurface, N, albedo, orm );
        ApplySnowPrint( pr, snow, N, albedo, orm );
        g_SnowLitN = N;
        g_SnowLitAlbedo = albedo;
    }
#endif
    return wet;
}

// Characters with their own weather (SnowTracks, the skeletal instance record): actor = snow | wetness << 16 as halves,
// built up over time on the CPU instead of read from the rain map per frame. Same snow-over-wet order as
// ApplySceneWeather, without its rain-map lookup.
WetSurface ApplyActorWeather( float3 wpos, float3 geomN, inout float3 N, inout float3 albedo, inout float3 orm, uint actor )
{
    WetSurface wet = (WetSurface)0;
    wet.roughness = WET_FILM_ROUGHNESS;
    wet.rippleN = N;
    wet.coatN = N;
    const float actorSnow = f16tof32( actor & 0xffffu );
    const float actorWet = f16tof32( actor >> 16 );
    float snow = 0.0;
#if FEAT_SNOW
    snow = ActorSnowAmount( geomN, actorSnow );
#endif
#if FEAT_WETNESS
    [branch]
    if ( actorWet > 0.0 && DistortionIndex != 0xffffffff )
    {
        Texture2D distTex = GD_HEAP( DistortionIndex );
        wet = EvaluateWetSurface( actorWet * ( 1.0 - snow ), N, geomN, wpos, distance( wpos, CamPosWS ),
            distTex, smp, RainTime, RainFxWeight );
        [branch]
        if ( wet.wetness > 0.0 )
        {
            N = wet.rippleN;
            orm.g = lerp( orm.g, lerp( 0.10, 0.02, wet.puddle ), wet.wetness );
            ApplyWetAlbedo( albedo, wet );
        }
    }
#endif
#if FEAT_SNOW
    [branch]
    if ( snow > 0.0 )
    {
        ApplySnowSurface( snow, wpos, geomN, SNOW_SURFACE_SKINNED, N, albedo, orm );
        g_SnowLitAlbedo = albedo;
    }
#endif
    return wet;
}

// Light on snow, over the sun/ambient term (ApplyWetCoat calls it first): snow scatters light under its surface, so
// (1) the sun's diffuse wraps past the terminator, which rounds off the blanket's relief and crease lines instead of
// cutting them hard; (2) a little light comes back out even in shadow, so snow stays brighter than the ground around it;
// (3) near the camera single crystals glint in the sun. Reads what ApplySnowSurface left (g_SnowLit, g_SnowLitN, g_SnowLitAlbedo).
float3 ApplySnowLight( float3 rgb, float3 wpos, float shadow, float vertLighting, float ao )
{
#if FEAT_SNOW
    [branch]
    if ( g_SnowLit <= 0.0 || SunIntensity <= 0.0 ) return rgb;
    const float3 N = g_SnowLitN;
    const float3 sun = SrgbToLinear( SunColor ) * SunIntensity;
    const float worldAO = lerp( 1.0, vertLighting, WorldAOStrength ) * ao;
    const float ndl = dot( N, SunDirWS );
    const float wrap = saturate( ( ndl + 0.35 ) / 1.35 ) - saturate( ndl );   // what a 0.35 wrap adds over plain N.L
    const float sss = 0.07 * lerp( 0.3, 1.0, shadow );                        // light coming back out of the snow
    rgb += g_SnowLitAlbedo * ( 1.0 / 3.14159265 ) * sun * ( g_SnowLit * worldAO * ( wrap * 0.8 * shadow + sss ) );

    // Glints: one candidate crystal per 2.5 cm cell, ~4% of them lit, jittered round points (no square grid), facing the
    // viewer; only within ~12 m, in sunlight, where the cover is closed.
    const float dist = distance( wpos, CamPosWS );
    [branch]
    if ( shadow > 0.02 && dist < 1200.0 && g_SnowLit > 0.3 )
    {
        const float2 sc = wpos.xz * 0.4 + float2( wpos.y * 0.31, -wpos.y * 0.27 );
        const float2 cellId = floor( sc );
        const float2 jitter = float2( SnowHash( cellId ), SnowHash( cellId + 71.3 ) ) * 2.0 - 1.0;
        const float dotMask = 1.0 - smoothstep( 0.0, 0.22, length( frac( sc ) - ( 0.5 + jitter * 0.3 ) ) );
        const float lit = smoothstep( 0.955, 0.985, SnowHash( cellId + 13.1 ) );
        const float3 V = normalize( CamPosWS - wpos );
        const float facing = pow( saturate( dot( N, V ) ), 0.6 ) * saturate( ndl * 4.0 );
        const float glint = dotMask * lit * facing * shadow * smoothstep( 0.3, 0.8, g_SnowLit ) * ( 1.0 - smoothstep( 500.0, 1200.0, dist ) );
        rgb += sun * ( glint * 0.6 );
    }
#endif
    return rgb;
}

// Water film over the sun/ambient term: sun and moon streaks, plus D3D11's fog-tinted sky Fresnel where no sky IBL
// already reflects the sky. Not gated by SunSpecularEnabled, which toggles material highlights only.
float3 ApplyWetCoat( float3 rgb, WetSurface wet, float3 wpos, float shadow, float vertLighting, float ao, float ssao )
{
    rgb = ApplySnowLight( rgb, wpos, shadow, vertLighting, ao );   // snow and wetness exclude each other per fragment
#if !FEAT_WETNESS
    return rgb;
#endif
    [branch]
    if ( wet.wetness <= 0.0 ) return rgb;

    float3 V = normalize( CamPosWS - wpos );
    float nightBlend = saturate( -WetSunHeight * 4.0 );
    float skyOcclusion = lerp( 1.0, vertLighting, WorldAOStrength ) * ao * ssao;

    // SunIntensity is 0 below the horizon and indoors; the 0.8 is D3D11's wet dimming of the sun colour.
    // While the moon is the directional light it gets the diffused glint below instead.
    float3 sun = SrgbToLinear( SunColor ) * ( SunIntensity * ( 1.0 - MoonMainLight ) * lerp( 1.0, 0.8, wet.wetness )
               * WetCoatSpecular( wet.coatN, V, SunDirWS, WET_SUN_DISTANCE, wet.roughness ) * shadow );
    float3 moon = SrgbToLinear( WET_MOON_COLOR ) * ( WetCoatSpecular( wet.coatN, V, WetMoonDir, WET_MOON_DISTANCE, wet.roughness )
                * WetMoonFade * nightBlend * skyOcclusion );
    float3 wetLight = WetCoatRolloff( ( sun + moon ) * ( WetLightReflections * wet.wetness ) );

    [branch]
    if ( SkySpecularIndex == 0xFFFFFFFFu )
    {
        float3 sky = SrgbToLinear( WetSkyReflectionColor( WetSkyTint, WetSunHeight ) );
        rgb = lerp( rgb, sky * skyOcclusion, WetSkyFresnel( wet.coatN, V ) * wet.wetness );
    }
    return rgb + wetLight;
}
