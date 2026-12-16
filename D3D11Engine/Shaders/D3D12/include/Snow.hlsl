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

static const float3 SNOW_ALBEDO        = float3( 0.80, 0.83, 0.88 );   // linear; slightly blue-white
static const float  SNOW_ROUGHNESS     = 0.80;
static const float  SNOW_PRINT_ROUGH    = 0.55;   // a print's floor: compacted, smoother than loose snow
static const float  SNOW_PRINT_RANGE    = 3000.0; // prints are not looked up beyond this distance (the map spans +-25 m)

// Drift relief: the blanket is shaded as a soft height field of two value-noise octaves (world units), so a closed cover
// reads as rounded, wind-shaped snow instead of a flat tint. Only the slope is used (the normal), never a position.
static const float  SNOW_DRIFT_SCALE0  = 1.0 / 220.0;   // ~2 m mounds ...
static const float  SNOW_DRIFT_AMP0    = 20.0;          // ... up to ~20 cm high
static const float  SNOW_DRIFT_SCALE1  = 1.0 / 55.0;    // ~55 cm ripples ...
static const float  SNOW_DRIFT_AMP1    = 2.5;
static const float  SNOW_DRIFT_FADE    = 7000.0;        // the relief flattens out by this distance (it would only shimmer)

// Surface classes: how much of the cover a surface takes and over which slope (geometric normal .y).
#define SNOW_SURFACE_GROUND   0   // world and static VOBs, including leaves: full cover on flat tops
#define SNOW_SURFACE_SKINNED  1   // characters and creatures: a light dusting on heads and shoulders, no noise

#include "SnowNoise.hlsl"
#include "SnowPrints.hlsl"

// What ApplySnowSurface left for the lighting (Wetness.hlsl ApplySnowLight): the snow amount and the snow's own
// normal and albedo (set by the callers in Wetness.hlsl after the print). Statics so the lit shaders' call sites stay as they were; 0 = no snow on this fragment.
static float  g_SnowLit = 0.0;
static float3 g_SnowLitN = float3( 0.0, 1.0, 0.0 );
static float3 g_SnowLitAlbedo = float3( 0.0, 0.0, 0.0 );
// Skinned meshes: where snow can sit on the body (Skeletal.hlsl sets it from the rest-pose mask before the weather)
static float g_SkinSnowMask = 0.0;

float SnowPatchNoise( float3 wpos ) { return SnowPatchNoiseFrom( wpos, CamPosWS ); }

// Characters: snow sticks in patches anchored to the body: where the rest-pose mask allows it (g_SkinSnowMask: upward
// faces of the upper body in the bind pose, so a leg swinging up mid-stride never catches any), broken up by noise over
// the pre-snow albedo (it moves with the texture and never swims), more in dark crevices of cloth and hair, never a
// full cap. The current normal only fades it on faces turned away from the sky right now (bent over, lying down).
float SnowSkinnedPatches( float3 geomN, float amount, float3 albedo )
{
    const float top = g_SkinSnowMask * smoothstep( -0.2, 0.4, geomN.y );
    if ( amount <= 0.0 || top <= 0.0 ) return 0.0;
    const float luma = dot( albedo, float3( 0.2126, 0.7152, 0.0722 ) );
    const float grain = SnowValueNoise( albedo.rg * 19.0 + float2( albedo.b * 9.5, luma * 11.5 ) );
    const float speck = SnowValueNoise( albedo.rg * 54.0 + float2( luma * 23.5, albedo.b * 17.5 ) );
    const float crevice = 1.0 - smoothstep( 0.05, 0.45, luma );
    const float order = top * 0.36 + grain * 0.34 + speck * 0.18 + crevice * 0.12;
    const float threshold = lerp( 0.92, 0.50, saturate( amount ) );
    return smoothstep( threshold - 0.05, threshold + 0.05, order ) * lerp( 0.55, 0.85, top );
}

// How much snow sits on this fragment, 0..1. reach = rain-map exposure (1 = open sky). Skinned surfaces return the
// amount before SnowSkinnedPatches (ApplySnowSurface breaks it up with the albedo it is given).
float SnowAmount( float3 wpos, float3 geomN, float reach, uint surface )
{
    if ( surface == SNOW_SURFACE_SKINNED )
        return saturate( SnowCover * reach ) * 0.45;   // no world noise (it would swim over a moving body)
    float base = SnowCover * reach * SnowGroundSlope( geomN.y );
    return SnowFromBase( base, SnowPatchNoise( wpos ) );
}

// The footprint map at a fragment: the trough (0..1 of the print depth), the rim (0..1 of its crest) and the slope of
// the snow surface over the print (d height / d world x, z, in print depths per world unit). Only prints stamped within
// SNOW_PRINT_Y_TOL of this height count (a print on the path does not show on the roof above it).
struct SnowPrint
{
    float  trough;
    float  rim;
    float2 grad;
};

float SnowPrintTexelDepth( uint t, float y )
{
    const float tol = 1.0 - smoothstep( SNOW_PRINT_Y_TOL * 0.5, SNOW_PRINT_Y_TOL, abs( y - SnowPrintFloorY( t ) ) );
    return saturate( SnowPrintValue( t ) - SnowPrintFill + 1.0 ) * tol;
}

float SnowPrintAt( Texture2D<uint> map, int2 t, float y )
{
    return SnowPrintTexelDepth( map.Load( int3( uint2( t ) & SNOW_PRINT_MASK, 0 ) ), y );
}

// Bilinear value; the slope is the bilinear blend of the four texels' central differences (a 4x4 neighbourhood), so it
// is continuous across texels: no 2.5 cm facets in a print's walls. The 12 outer texels load only inside a print.
SnowPrint SampleSnowPrint( float3 wpos )
{
    SnowPrint r;
    r.trough = 0.0;
    r.rim = 0.0;
    r.grad = float2( 0.0, 0.0 );
    if ( SnowPrintIndex == 0xffffffffu || distance( wpos, CamPosWS ) > SNOW_PRINT_RANGE ) return r;
    const float2 t = wpos.xz / SNOW_PRINT_TEXEL - 0.5;   // texel centres at integers
    const float2 cell = floor( t );
    const int2 i0 = int2( cell );
    if ( any( i0 - 1 < SnowPrintOrigin ) || any( i0 + 2 >= SnowPrintOrigin + SNOW_PRINT_N ) ) return r;
    const float2 f = t - cell;
    Texture2D<uint> map = GD_HEAP( SnowPrintIndex );
    const float y = wpos.y;
    const float d00 = SnowPrintAt( map, i0, y );
    const float d10 = SnowPrintAt( map, i0 + int2( 1, 0 ), y );
    const float d01 = SnowPrintAt( map, i0 + int2( 0, 1 ), y );
    const float d11 = SnowPrintAt( map, i0 + int2( 1, 1 ), y );
    [branch]
    if ( max( max( d00, d10 ), max( d01, d11 ) ) <= 0.0 ) return r;
    const float dm0 = SnowPrintAt( map, i0 + int2( -1, 0 ), y ), dm1 = SnowPrintAt( map, i0 + int2( -1, 1 ), y );
    const float d20 = SnowPrintAt( map, i0 + int2( 2, 0 ), y ),  d21 = SnowPrintAt( map, i0 + int2( 2, 1 ), y );
    const float d0m = SnowPrintAt( map, i0 + int2( 0, -1 ), y ), d1m = SnowPrintAt( map, i0 + int2( 1, -1 ), y );
    const float d02 = SnowPrintAt( map, i0 + int2( 0, 2 ), y ),  d12 = SnowPrintAt( map, i0 + int2( 1, 2 ), y );
    const float d = lerp( lerp( d00, d10, f.x ), lerp( d01, d11, f.x ), f.y );
    const float2 g00 = float2( d10 - dm0, d01 - d0m ), g10 = float2( d20 - d00, d11 - d1m );
    const float2 g01 = float2( d11 - dm1, d02 - d00 ), g11 = float2( d21 - d01, d12 - d10 );
    const float2 gd = lerp( lerp( g00, g10, f.x ), lerp( g01, g11, f.x ), f.y ) * ( 0.5 / SNOW_PRINT_TEXEL );
    r.trough = SnowPrintTrough( d );
    r.rim = SnowPrintRim( d );
    r.grad = gd * SnowPrintHeightSlope( d );
    return r;
}

// Thin cover is pushed aside in a print, so the ground shows (done on `snow` before ApplySnowSurface).
float SnowAfterPrint( float snow, SnowPrint pr )
{
    return snow * ( 1.0 - pr.trough * 0.8 * saturate( 1.0 - SnowCover * 1.5 ) );
}

// Inside a print the surface follows the print's profile (normal from its slope: walls lit and shaded, the rim catching
// light), the floor is compacted (smoother, a little darker and cooler, ambient-occluded by the walls), the rim slightly
// brighter loose snow.
void ApplySnowPrint( SnowPrint pr, float snow, inout float3 N, inout float3 albedo, inout float3 orm )
{
    if ( snow <= 0.0 || pr.trough + pr.rim <= 0.0 ) return;
    const float k = pr.trough * snow;
    albedo *= lerp( float3( 1.0, 1.0, 1.0 ), float3( 0.92, 0.95, 1.0 ), k );
    albedo *= 1.0 + 0.03 * pr.rim * snow;   // loose, barely brighter: a lip of snow, not a drawn outline
    orm.g = lerp( orm.g, SNOW_PRINT_ROUGH, k * 0.6 );
    orm.r *= 1.0 - 0.22 * k;
    float2 tilt = -pr.grad * ( SnowPrintDepth * snow );   // normal = (-dh/dx, 1, -dh/dz)
    const float len = length( tilt );
    if ( len > 1.0 ) tilt *= 1.0 / len;   // never more than ~45 degrees: soft walls, no dark ring
    N = normalize( N + float3( tilt.x, 0.0, tilt.y ) );
}

// Characters' own snow (SnowTracks): built up over time, so more than the rain-map dusting; ApplySnowSurface patches it.
float ActorSnowAmount( float3 geomN, float actorSnow )
{
    return saturate( actorSnow );
}

// Snow over the surface. Ground: a closed blanket hides the surface under it: whiter albedo with a soft grain, rough and
// dielectric, its own normal (the geometric normal rounded upward, plus the drift relief) instead of the texture's
// bumps, cavities filled (AO toward 1), a slightly darker damp fringe where the cover thins out. Characters: patches
// (SnowSkinnedPatches) and only a partial normal change. orm = AO, roughness, metallic. Leaves g_SnowLit/g_SnowLitN.
void ApplySnowSurface( float snow, float3 wpos, float3 geomN, uint surface, inout float3 N, inout float3 albedo, inout float3 orm )
{
    const float3 up = float3( 0.0, 1.0, 0.0 );
    if ( surface == SNOW_SURFACE_SKINNED )
    {
        snow = SnowSkinnedPatches( geomN, snow, albedo );
        if ( snow <= 0.0 ) return;
        const float3 snowN = normalize( lerp( geomN, up, 0.25 ) );
        N = normalize( lerp( N, snowN, snow * 0.6 ) );
        albedo = lerp( albedo, SNOW_ALBEDO * 0.95, snow );
        orm.g = lerp( orm.g, max( orm.g, SNOW_ROUGHNESS ), snow );
        orm.b = lerp( orm.b, 0.0, snow );
        g_SnowLit = snow * 0.6;
        g_SnowLitN = N;
        return;
    }

    const float fade = saturate( 1.0 - distance( wpos, CamPosWS ) / SNOW_DRIFT_FADE );
    const float3 n0 = SnowValueNoiseGrad( wpos.xz * SNOW_DRIFT_SCALE0 + float2( wpos.y * 0.004, 3.7 ) );
    const float3 n1 = SnowValueNoiseGrad( wpos.xz * SNOW_DRIFT_SCALE1 + float2( 41.0, wpos.y * 0.01 ) );
    const float2 slope = ( n0.yz * ( SNOW_DRIFT_AMP0 * SNOW_DRIFT_SCALE0 ) + n1.yz * ( SNOW_DRIFT_AMP1 * SNOW_DRIFT_SCALE1 * fade ) ) * fade;
    // Rounded: lean the geometric normal up (soft caps on rocks and crates) and lay the drift relief over it
    float3 snowN = normalize( lerp( geomN, up, 0.35 ) + float3( -slope.x, 0.0, -slope.y ) * smoothstep( 0.3, 0.9, geomN.y ) );
    const float closed = smoothstep( 0.0, 0.65, snow );   // the texture's bumps vanish under a closed cover
    N = normalize( lerp( N, snowN, closed ) );

    // Overcast light hardly changes with a tilted normal, so the relief also shades itself: hollows of the drift field
    // take less sky (AO) and read a touch greyer, crests are the brightest snow.
    const float relief = n0.x * 0.6 + n1.x * 0.4;
    const float grain = lerp( 0.90, 1.04, relief );
    const float fringe = saturate( snow * ( 1.0 - snow ) * 4.0 );   // damp edge where snow thins out to ground
    albedo *= 1.0 - fringe * 0.12;
    albedo = lerp( albedo, SNOW_ALBEDO * grain, snow );
    orm.g = lerp( orm.g, max( orm.g, SNOW_ROUGHNESS ), snow );
    orm.b = lerp( orm.b, 0.0, snow );
    orm.r = lerp( orm.r, 1.0, closed * 0.7 ) * lerp( 1.0, lerp( 0.84, 1.0, relief ), closed * fade );
    g_SnowLit = snow;
    g_SnowLitN = N;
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
