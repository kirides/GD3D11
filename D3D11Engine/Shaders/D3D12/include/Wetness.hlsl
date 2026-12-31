#pragma once

// SCENE_DRY 1: the lit pipelines used while nothing is wet or snowed on (D3D12PipelineState) carry no weather code.
#if SCENE_DRY
#undef FEAT_WETNESS
#define FEAT_WETNESS 0
#undef FEAT_SNOW
#define FEAT_SNOW 0
#endif

// FEAT_WETNESS 0 (SCENE_DRY, or IGPU_TUNING while the scene has never been wet; see D3D12ShaderBackend): the
// wetness code is compiled out of the lit shaders, which frees ~12 registers there. 1 = as before.
#ifndef FEAT_WETNESS
#define FEAT_WETNESS 1
#endif

// Scene wetness for the D3D12 Forward+ lit passes (World/Vob/Skeletal.hlsl): D3D11's deferred wet surface
// (Shaders/include/RainWetnessSample.h, included by PBRLighting.hlsl) evaluated per fragment in world space.
// Needs ShadowCB's wetness and wet-sky blocks, FogCB's CamPosWS, and the samplers `smp` (wrap) and `shadowCmp`.

// 1 where rain reaches wpos, 0 under cover (include/RainWetnessSample.h, shared with D3D11's snow)
float SampleRainReach( float3 wpos )
{
    Texture2D rainMap = GD_HEAP( RainShadowIndex );
    return SampleRainReachFull( rainMap, shadowCmp, RainViewProj, wpos );
}

// Snow's own gate on top of the reach (RainOpenAbove)
float SampleRainOpenAbove( float3 wpos )
{
    Texture2D rainMap = GD_HEAP( RainShadowIndex );
    return RainOpenAbove( rainMap, shadowCmp, RainViewProj, wpos );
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
    SnowPrint pr = NoSnowPrint();
    [branch]
    if ( snowOn )
    {
        snow = SnowAmount( wpos, geomN, reach * SampleRainOpenAbove( wpos ), snowSurface );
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
    const float worldAO = lerp( 1.0, vertLighting, WorldAOStrength ) * ao;
    rgb = ApplySnowLightAt( rgb, CamPosWS, wpos, SrgbToLinear( SunColor ) * SunIntensity, SunDirWS, shadow, worldAO );   // include/SnowSurface.hlsl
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
