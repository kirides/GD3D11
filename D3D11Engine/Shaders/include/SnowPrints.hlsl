#ifndef SNOW_PRINTS_HLSL
#define SNOW_PRINTS_HLSL
// The footprint map's layout, shared by every renderer: the footprint compute passes (include/SnowTracksShapes.hlsl)
// write it and include/SnowSurface.hlsl shades with it. C++ side: SnowTrackMap.h (kSize, kTexel must match).
//
// R32_UINT, SNOW_PRINT_N x SNOW_PRINT_N texels of SNOW_PRINT_TEXEL world units, addressed toroidally: world texel t
// lives at t & SNOW_PRINT_MASK. A texel holds two halves: low = fill clock at the stamp + depth - 1 (relative to the
// map's base), high = the floor height of the stamp. Cleared texels hold SNOW_PRINT_EMPTY (-16, height 0).

#define SNOW_PRINT_N      2048
#define SNOW_PRINT_MASK   2047
#define SNOW_PRINT_TEXEL  2.5
#define SNOW_PRINT_EMPTY  0x0000CC00u   // f32tof16(-16.0)
#define SNOW_PRINT_FLOOR  -16.0         // rebasing never takes a texel below this
#define SNOW_PRINT_Y_TOL  60.0          // a print shows on surfaces within this height of its floor (world units)

// The snow surface over a print, from its fill-adjusted stamp value d (0 = untouched .. 1 = the deepest part): the soft
// outer band of a stamp (the stamp reaches past the sole, SnowTracks.hlsl StPrintShape) is the snow the foot pushed up
// and out, a low rim; further in it drops into the trough. In units of the print depth: rim > 0, trough down to -1. As
// a print fills, d drops everywhere, so the trough shrinks and the rim walks inward before it fades.
static const float SNOW_PRINT_RIM_BAND   = 0.30;   // d below this is rim
static const float SNOW_PRINT_RIM_HEIGHT = 0.18;   // the rim's crest, in print depths

float SnowPrintRim( float d )
{
    const float t = saturate( d / SNOW_PRINT_RIM_BAND );
    return t * t * ( 3.0 - 2.0 * t ) * ( 1.0 - smoothstep( SNOW_PRINT_RIM_BAND * 0.6, SNOW_PRINT_RIM_BAND * 1.6, d ) );
}

float SnowPrintTrough( float d )
{
    return smoothstep( SNOW_PRINT_RIM_BAND * 0.7, 0.9, d );
}

float SnowPrintHeight( float d )
{
    return SNOW_PRINT_RIM_HEIGHT * SnowPrintRim( d ) - SnowPrintTrough( d );
}

// d SnowPrintHeight / d d, numerically (the profile is a handful of ALU; the chain rule needs it per pixel)
float SnowPrintHeightSlope( float d )
{
    return ( SnowPrintHeight( d + 0.01 ) - SnowPrintHeight( d - 0.01 ) ) * 50.0;
}

uint SnowPrintPack( float p, float floorY )
{
    return f32tof16( p ) | ( f32tof16( floorY ) << 16 );
}

float SnowPrintValue( uint texel ) { return f16tof32( texel & 0xffffu ); }
float SnowPrintFloorY( uint texel ) { return f16tof32( texel >> 16 ); }

#endif
