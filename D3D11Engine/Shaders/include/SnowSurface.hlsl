#ifndef SNOW_SURFACE_HLSL
#define SNOW_SURFACE_HLSL
// Ground snow, footprints and snow on characters: the shading every renderer shares. D3D12/Vulkan wrap it with their
// constant buffers and bindless map in Shaders/D3D12/include/Snow.hlsl; D3D11 in include/SnowD3D11.h (PS_Diffuse,
// PS_Grass, the deferred lighting). Nothing here reads a constant buffer or a global resource: the cover, the camera,
// the footprint map and its constants come in as parameters. Host side: GothicAPI::GetSnowCover (the cover),
// SnowTracks.h (prints, characters), SnowTrackMap.h (the footprint map window).
//
// SnowCover is the settled amount on open level ground. Per fragment it is limited by the rain map (no snow under roofs,
// in caves or below tree canopies), by the slope of the geometric normal, and broken into drifts by world-space noise,
// so light cover starts as patches and full cover is closed.

static const float3 SNOW_ALBEDO        = float3( 0.80, 0.83, 0.88 );   // linear; slightly blue-white
static const float  SNOW_ROUGHNESS     = 0.80;
static const float  SNOW_PRINT_ROUGH    = 0.55;   // a print's floor: compacted, smoother than loose snow
static const float  SNOW_PRINT_RANGE    = 3000.0; // prints fade out toward this distance (the map spans +-25 m) ...
static const float  SNOW_PRINT_FADE     = 2200.0; // ... from this one, so a far trench never pops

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

// What ApplySnowSurface left for the lighting (ApplySnowLight): the snow amount and the snow's own normal and albedo
// (set by the callers after the print). Statics so the lit shaders' call sites stay simple; 0 = no snow here.
static float  g_SnowLit = 0.0;
static float3 g_SnowLitN = float3( 0.0, 1.0, 0.0 );
static float3 g_SnowLitAlbedo = float3( 0.0, 0.0, 0.0 );
// Skinned meshes: where snow can sit on the body (set from the rest-pose mask before the weather)
static float g_SkinSnowMask = 0.0;

// Where snow can sit on a skinned vertex, 0..1, from its rest (bind) pose so it stays on the body whatever the animation
// does: upward faces of the upper body (head, shoulders, the tops of the arms), never the legs. Model space, so the
// patch noise moves with the character. restHeight = the rest pose's node height range (min, max).
float SkinSnowRestMask( float3 restPos, float3 restNormal, float2 restHeight )
{
    const float h = ( restPos.y - restHeight.x ) / max( restHeight.y - restHeight.x, 1.0 );
    const float up = smoothstep( 0.35, 0.85, normalize( restNormal ).y );
    const float upper = smoothstep( 0.55, 0.72, h );
    const float noise = SnowValueNoise( restPos.xz * ( 1.0 / 9.0 ) + restPos.y * ( 1.0 / 13.0 ) );
    return saturate( up * upper * lerp( 0.55, 1.0, noise ) );
}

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
float SnowAmountAt( float cover, float3 camPos, float3 wpos, float3 geomN, float reach, uint surface )
{
    if ( surface == SNOW_SURFACE_SKINNED )
        return saturate( cover * reach ) * 0.45;   // no world noise (it would swim over a moving body)
    float base = cover * reach * SnowGroundSlope( geomN.y );
    return SnowFromBase( base, SnowPatchNoiseFrom( wpos, camPos ) );
}

// Fires melt the snow around them (SnowTracks::HeatSources): xyz = the light, w = the melted radius, 0 = unused. Bare
// inside ~half the radius, then the cover returns over the rest; the rim wobbles with world noise. 0 = untouched.
#define SNOW_HEAT_MAX 8

float SnowHeatMelt( float4 heat[SNOW_HEAT_MAX], float3 wpos )
{
    float m = 0.0;
    [unroll] for ( int i = 0; i < SNOW_HEAT_MAX; ++i )
    {
        [branch] if ( heat[i].w > 0.0 )
        {
            const float3 d = ( wpos - heat[i].xyz ) * float3( 1.0, 0.5, 1.0 );   // a flame melts sideways more than down
            const float r = length( d ) / heat[i].w + ( SnowValueNoise( wpos.xz * ( 1.0 / 60.0 ) + i * 7.3 ) - 0.5 ) * 0.25;
            m = max( m, 1.0 - smoothstep( 0.45, 1.0, r ) );
        }
    }
    return m;
}

// The footprint map as the shaders see it (SnowTrackMap::Shading on the host)
struct SnowPrintMap
{
    float fill;      // the map's fill clock, relative to its stored base
    float depth;     // world units a full print sinks at this cover
    int2  origin;    // the window's minimum world texel
};

// The footprint map at a fragment: the trough (0..1 of the print depth), the rim (0..1 of its crest) and the slope of
// the snow surface over the print (d height / d world x, z, in print depths per world unit). Only prints stamped within
// SNOW_PRINT_Y_TOL of this height count (a print on the path does not show on the roof above it).
struct SnowPrint
{
    float  trough;
    float  rim;
    float2 grad;
    float2 xz;     // where it was sampled: the trodden snow's detail is fixed in the world
};

SnowPrint NoSnowPrint()
{
    SnowPrint r;
    r.trough = 0.0;
    r.rim = 0.0;
    r.grad = float2( 0.0, 0.0 );
    r.xz = float2( 0.0, 0.0 );
    return r;
}

float SnowPrintTexelDepth( uint t, float y, float fill )
{
    const float tol = 1.0 - smoothstep( SNOW_PRINT_Y_TOL * 0.5, SNOW_PRINT_Y_TOL, abs( y - SnowPrintFloorY( t ) ) );
    return saturate( SnowPrintValue( t ) - fill + 1.0 ) * tol;
}

float SnowPrintAt( Texture2D<uint> map, int2 t, float y, float fill )
{
    return SnowPrintTexelDepth( map.Load( int3( uint2( t ) & SNOW_PRINT_MASK, 0 ) ), y, fill );
}

// Bilinear value; the slope is the bilinear blend of the four texels' central differences (a 4x4 neighbourhood), so it
// is continuous across texels: no 2.5 cm facets in a print's walls. The 12 outer texels load only inside a print.
SnowPrint SampleSnowPrintFrom( Texture2D<uint> map, SnowPrintMap pm, float3 camPos, float3 wpos )
{
    SnowPrint r = NoSnowPrint();
    const float fade = 1.0 - smoothstep( SNOW_PRINT_FADE, SNOW_PRINT_RANGE, distance( wpos, camPos ) );
    if ( fade <= 0.0 ) return r;
    const float2 t = wpos.xz / SNOW_PRINT_TEXEL - 0.5;   // texel centres at integers
    const float2 cell = floor( t );
    const int2 i0 = int2( cell );
    if ( any( i0 - 1 < pm.origin ) || any( i0 + 2 >= pm.origin + SNOW_PRINT_N ) ) return r;
    const float2 f = t - cell;
    const float y = wpos.y;
    const float fill = pm.fill;
    const float d00 = SnowPrintAt( map, i0, y, fill );
    const float d10 = SnowPrintAt( map, i0 + int2( 1, 0 ), y, fill );
    const float d01 = SnowPrintAt( map, i0 + int2( 0, 1 ), y, fill );
    const float d11 = SnowPrintAt( map, i0 + int2( 1, 1 ), y, fill );
    [branch]
    if ( max( max( d00, d10 ), max( d01, d11 ) ) <= 0.0 ) return r;
    const float dm0 = SnowPrintAt( map, i0 + int2( -1, 0 ), y, fill ), dm1 = SnowPrintAt( map, i0 + int2( -1, 1 ), y, fill );
    const float d20 = SnowPrintAt( map, i0 + int2( 2, 0 ), y, fill ),  d21 = SnowPrintAt( map, i0 + int2( 2, 1 ), y, fill );
    const float d0m = SnowPrintAt( map, i0 + int2( 0, -1 ), y, fill ), d1m = SnowPrintAt( map, i0 + int2( 1, -1 ), y, fill );
    const float d02 = SnowPrintAt( map, i0 + int2( 0, 2 ), y, fill ),  d12 = SnowPrintAt( map, i0 + int2( 1, 2 ), y, fill );
    const float d = lerp( lerp( d00, d10, f.x ), lerp( d01, d11, f.x ), f.y );
    const float2 g00 = float2( d10 - dm0, d01 - d0m ), g10 = float2( d20 - d00, d11 - d1m );
    const float2 g01 = float2( d11 - dm1, d02 - d00 ), g11 = float2( d21 - d01, d12 - d10 );
    const float2 gd = lerp( lerp( g00, g10, f.x ), lerp( g01, g11, f.x ), f.y ) * ( 0.5 / SNOW_PRINT_TEXEL );
    r.trough = SnowPrintTrough( d ) * fade;
    r.rim = SnowPrintRim( d ) * fade;
    r.grad = gd * ( SnowPrintHeightSlope( d ) * fade );
    r.xz = wpos.xz;
    return r;
}

// Thin cover is pushed aside in a print, so the ground shows (done on `snow` before ApplySnowSurface).
float SnowAfterPrintOf( float snow, SnowPrint pr, float cover )
{
    return snow * ( 1.0 - pr.trough * 0.8 * saturate( 1.0 - cover * 1.5 ) );
}

// Inside a print the surface follows the print's profile (normal from its slope: walls lit and shaded, the rim catching
// light). The floor is trodden snow: packed (smoother, greyer and cooler, more so the deeper the print, occluded by its
// walls), uneven and in places dirtied from below; the rim is broken into loose clumps. printDepth =
// SnowPrintMap.depth (or the sheet's real press). orm = AO, roughness, metallic.
void ApplySnowPrintOf( SnowPrint pr, float snow, float printDepth, inout float3 N, inout float3 albedo, inout float3 orm )
{
    if ( snow <= 0.0 || pr.trough + pr.rim <= 0.0 ) return;
    const float k = pr.trough * snow;
    const float deep = smoothstep( 4.0, 30.0, printDepth );   // a dusting print vs a trench in deep snow
    const float3 floorN = SnowValueNoiseGrad( pr.xz * ( 1.0 / 8.0 ) + float2( 17.3, 5.1 ) );     // trampled floor
    const float3 clumpN = SnowValueNoiseGrad( float2( pr.xz.x * 0.6 + pr.xz.y * 0.8, pr.xz.y * 0.6 - pr.xz.x * 0.8 ) * ( 1.0 / 7.0 )
        + float2( 3.9, 29.4 ) );   // clumps on the rim (rotated lattice: no rows along the axes)
    const float dirt = smoothstep( 0.55, 0.95, SnowValueNoise( pr.xz * ( 1.0 / 23.0 ) + float2( 61.0, 7.7 ) ) );
    const float packed = k * lerp( 0.45, 1.0, deep ) * lerp( 0.85, 1.1, floorN.x );
    albedo *= lerp( float3( 1.0, 1.0, 1.0 ), float3( 0.78, 0.82, 0.90 ), packed );
    albedo *= lerp( float3( 1.0, 1.0, 1.0 ), float3( 0.80, 0.79, 0.78 ), k * dirt * 0.5 );
    albedo *= 1.0 + 0.05 * pr.rim * snow * clumpN.x;   // loose lumps catch a touch more light, not a drawn outline
    orm.g = lerp( orm.g, SNOW_PRINT_ROUGH, k * 0.6 );
    orm.r *= 1.0 - k * lerp( 0.22, 0.5, deep );
    float2 tilt = -pr.grad * ( printDepth * snow );   // normal = (-dh/dx, 1, -dh/dz)
    tilt -= floorN.yz * ( 0.45 * k ) + clumpN.yz * ( 0.5 * pr.rim * snow );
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
// (SnowSkinnedPatches) and only a partial normal change. All vectors in world space; albedo linear; orm = AO,
// roughness, metallic. Leaves g_SnowLit/g_SnowLitN.
void ApplySnowSurfaceAt( float3 camPos, float snow, float3 wpos, float3 geomN, uint surface, inout float3 N, inout float3 albedo, inout float3 orm )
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

    const float fade = saturate( 1.0 - distance( wpos, camPos ) / SNOW_DRIFT_FADE );
    const float3 n0 = SnowValueNoiseGrad( wpos.xz * SNOW_DRIFT_SCALE0 + float2( wpos.y * 0.004, 3.7 ) );
    const float3 n1 = SnowValueNoiseGrad( wpos.xz * SNOW_DRIFT_SCALE1 + float2( 41.0, wpos.y * 0.01 ) );
    // Wind-packed crust: a fine ~7 cm relief, only close up where it resolves
    const float microFade = 1.0 - smoothstep( 300.0, 1200.0, distance( wpos, camPos ) );
    const float3 n2 = SnowValueNoiseGrad( float2( wpos.x * 0.8 - wpos.z * 0.6, wpos.x * 0.6 + wpos.z * 0.8 ) * ( 1.0 / 7.0 ) + float2( 13.1, 71.7 ) );
    const float2 slope = ( n0.yz * ( SNOW_DRIFT_AMP0 * SNOW_DRIFT_SCALE0 ) + n1.yz * ( SNOW_DRIFT_AMP1 * SNOW_DRIFT_SCALE1 * fade ) ) * fade
        + n2.yz * ( 0.02 * microFade );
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

// Grass blades: a lighter, patchy frosting, as the blades poke through the snow on the ground. reach from one rain-map
// tap (grass is heavy overdraw, and a blade is small). albedo linear.
void ApplyGrassSnowAt( float cover, float reach, float3 camPos, float3 wpos, inout float3 albedo )
{
    float snow = SnowFromBase( cover * reach * 0.5, SnowPatchNoiseFrom( wpos, camPos ) );
    albedo = lerp( albedo, SNOW_ALBEDO, snow * 0.8 );
}

// Light on snow, over the sun/ambient term: snow scatters light under its surface, so (1) the sun's diffuse wraps past
// the terminator, which rounds off the blanket's relief and crease lines instead of cutting them hard; (2) a little light
// comes back out even in shadow, so snow stays brighter than the ground around it; (3) near the camera single crystals
// glint in the sun. Reads what ApplySnowSurfaceAt left (g_SnowLit, g_SnowLitN, g_SnowLitAlbedo). sunLinear = the sun's
// linear colour x intensity, sunDir toward the sun (world), worldAO = vertex/world AO x SSAO, shadow 0..1. Linear light.
float3 ApplySnowLightAt( float3 rgb, float3 camPos, float3 wpos, float3 sunLinear, float3 sunDir, float shadow, float worldAO )
{
    [branch]
    if ( g_SnowLit > 0.0 )
    {
        const float3 N = g_SnowLitN;
        const float ndl = dot( N, sunDir );
        const float wrap = saturate( ( ndl + 0.35 ) / 1.35 ) - saturate( ndl );   // what a 0.35 wrap adds over plain N.L
        const float sss = 0.07 * lerp( 0.3, 1.0, shadow );                        // light coming back out of the snow
        rgb += g_SnowLitAlbedo * ( 1.0 / 3.14159265 ) * sunLinear * ( g_SnowLit * worldAO * ( wrap * 0.8 * shadow + sss ) );

        // Glints: one candidate crystal per 2.5 cm cell, ~4% of them lit, jittered round points (no square grid), facing
        // the viewer; only within ~12 m, in sunlight, where the cover is closed.
        const float dist = distance( wpos, camPos );
        [branch]
        if ( shadow > 0.02 && dist < 1200.0 && g_SnowLit > 0.3 )
        {
            const float2 sc = wpos.xz * 0.4 + float2( wpos.y * 0.31, -wpos.y * 0.27 );
            const float2 cellId = floor( sc );
            const float2 jitter = float2( SnowHash( cellId ), SnowHash( cellId + 71.3 ) ) * 2.0 - 1.0;
            const float dotMask = 1.0 - smoothstep( 0.0, 0.22, length( frac( sc ) - ( 0.5 + jitter * 0.3 ) ) );
            const float lit = smoothstep( 0.955, 0.985, SnowHash( cellId + 13.1 ) );
            const float3 V = normalize( camPos - wpos );
            const float facing = pow( saturate( dot( N, V ) ), 0.6 ) * saturate( ndl * 4.0 );
            const float glint = dotMask * lit * facing * shadow * smoothstep( 0.3, 0.8, g_SnowLit ) * ( 1.0 - smoothstep( 500.0, 1200.0, dist ) );
            rgb += sunLinear * ( glint * 0.6 );
        }
    }
    return rgb;
}

#endif
