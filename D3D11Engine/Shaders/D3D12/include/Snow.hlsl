#pragma once

// FEAT_SNOW 0 (only ever set with IGPU_TUNING, while no snow has settled yet; see D3D12ShaderBackend): the snow
// code is compiled out of the lit shaders. 1 = snow follows ShadowCB's SnowCover at runtime.
#ifndef FEAT_SNOW
#define FEAT_SNOW 1
#endif

// Ground snow for the D3D12 Forward+ lit passes and the visibility-buffer resolves. SnowCover (ShadowCB, built up
// and melted on the host by GothicAPI::GetSnowCover) is the settled amount on open level ground. Per fragment it is
// limited by the rain map (no snow under roofs, in caves or below tree canopies), by the slope of the geometric
// normal, and broken into drifts by world-space noise, so light cover starts as patches and full cover is closed.
// Needs ShadowCB (SnowCover, RainViewProj, RainShadowIndex), FogCB's CamPosWS and the comparison sampler shadowCmp.

static const float3 SNOW_ALBEDO        = float3( 0.70, 0.74, 0.80 );   // linear; slightly blue-white
static const float  SNOW_ROUGHNESS     = 0.80;
static const float  SNOW_PATCH_SCALE   = 1.0 / 420.0;   // coarse drifts, ~4 m
static const float  SNOW_DETAIL_SCALE  = 1.0 / 95.0;    // ragged edges, ~1 m
static const float  SNOW_DETAIL_FADE   = 6000.0;        // the detail octave fades out by this distance (aliasing)
static const float  SNOW_EDGE          = 0.30;          // softness of a patch edge, in noise units

// Surface classes: how much of the cover a surface takes and over which slope (geometric normal .y).
#define SNOW_SURFACE_GROUND   0   // world and static VOBs, including leaves: full cover on flat tops
#define SNOW_SURFACE_SKINNED  1   // characters and creatures: a light dusting on heads and shoulders, no noise

float SnowHash( float2 p )
{
    float3 p3 = frac( float3( p.xyx ) * 0.1031 );
    p3 += dot( p3, p3.yzx + 33.33 );
    return frac( ( p3.x + p3.y ) * p3.z );
}

float SnowValueNoise( float2 p )
{
    float2 i = floor( p );
    float2 f = p - i;
    float2 u = f * f * ( 3.0 - 2.0 * f );
    float a = SnowHash( i );
    float b = SnowHash( i + float2( 1.0, 0.0 ) );
    float c = SnowHash( i + float2( 0.0, 1.0 ) );
    float d = SnowHash( i + float2( 1.0, 1.0 ) );
    return lerp( lerp( a, b, u.x ), lerp( c, d, u.x ), u.y );
}

// 0..1, static in world space. The detail octave goes flat with distance, where it would only shimmer.
float SnowPatchNoise( float3 wpos )
{
    float coarse = SnowValueNoise( wpos.xz * SNOW_PATCH_SCALE );
    float detail = SnowValueNoise( wpos.xz * SNOW_DETAIL_SCALE + 17.0 );
    detail = lerp( detail, 0.5, saturate( distance( wpos, CamPosWS ) / SNOW_DETAIL_FADE ) );
    return coarse * 0.65 + detail * 0.35;
}

// base = SnowCover x exposure x slope, 0..1. Full base closes every gap, low base leaves the low-noise patches.
float SnowFromBase( float base, float noise )
{
    return saturate( ( base * 1.2 - noise * 0.9 ) / SNOW_EDGE );
}

// How much snow sits on this fragment, 0..1. reach = rain-map exposure (1 = open sky).
float SnowAmount( float3 wpos, float3 geomN, float reach, uint surface )
{
    if ( surface == SNOW_SURFACE_SKINNED )
    {
        // No noise (it would swim over a moving body) and no full cover: a dusting on upward faces.
        return saturate( SnowCover * reach * smoothstep( 0.45, 0.90, geomN.y ) ) * 0.45;
    }
    float base = SnowCover * reach * smoothstep( 0.50, 0.85, geomN.y );
    return SnowFromBase( base, SnowPatchNoise( wpos ) );
}

// Snow over the surface: whiter albedo, rough and dielectric, bumps filled in (normal toward the geometric normal,
// tilted up), cavities filled (AO toward 1). orm = AO, roughness, metallic.
void ApplySnowSurface( float snow, float3 geomN, inout float3 N, inout float3 albedo, inout float3 orm )
{
    float3 snowN = normalize( lerp( geomN, float3( 0.0, 1.0, 0.0 ), 0.3 ) );
    N = normalize( lerp( N, snowN, snow * 0.85 ) );
    albedo = lerp( albedo, SNOW_ALBEDO, snow );
    orm.g = lerp( orm.g, max( orm.g, SNOW_ROUGHNESS ), snow );
    orm.b = lerp( orm.b, 0.0, snow );
    orm.r = lerp( orm.r, 1.0, snow * 0.5 );
}

// Grass blades (Vegetation.hlsl): a lighter, patchy frosting, as the blades poke through the snow on the ground.
// One rain-map tap instead of SampleRainReach's 25: grass is heavy overdraw, and a blade is small.
void ApplyGrassSnow( float3 wpos, inout float3 albedo )
{
#if FEAT_SNOW
    [branch]
    if ( SnowCover <= 0.0 || RainShadowIndex == 0xffffffffu ) return;
    Texture2D rainMap = GD_HEAP( RainShadowIndex );
    float4 clip = mul( float4( wpos, 1.0 ), RainViewProj );
    float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    float reach = 1.0;   // outside the rain camera: open sky, as SampleRainReach
    if ( all( uv >= 0.0 ) && all( uv <= 1.0 ) && clip.z >= 0.0 && clip.z <= 1.0 )
    {
        float zPerWorld = length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) );
        reach = rainMap.SampleCmpLevelZero( shadowCmp, uv, clip.z - ( 0.0001 + 100.0 * zPerWorld ) );
    }
    float snow = SnowFromBase( SnowCover * reach * 0.5, SnowPatchNoise( wpos ) );
    albedo = lerp( albedo, SNOW_ALBEDO, snow * 0.8 );
#endif
}
