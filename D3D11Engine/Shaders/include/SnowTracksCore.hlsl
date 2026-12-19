#ifndef SNOW_TRACKS_CORE_HLSL
#define SNOW_TRACKS_CORE_HLSL
// The footprint map's compute work, shared by every renderer: D3D12/Vulkan (Shaders/D3D12/SnowTracks.hlsl, bindless) and
// D3D11 (CS_SnowTracks.hlsl, bound slots) wrap these with their own resources; the host side plans the same passes for
// both (SnowTrackMap.h). Map layout: include/SnowPrints.hlsl.
//   clear     empties a rectangle of world texels (the rows/columns that came into the window, or all of it)
//   rebase    moves every texel's fill clock down (the host moved its base up by as much)
//   stamp     one 64x64-texel window (1.6 m) per print, presses a boot, bare foot, paw, claw, hoof, round print or furrow
//   probe     sky exposure over a character's head from the rain map

#include "SnowPrints.hlsl"

bool StInWindow( int2 t, int2 origin )
{
    return all( t >= origin ) && all( t < origin + SNOW_PRINT_N );
}

uint2 StAddress( int2 t )
{
    return uint2( t ) & SNOW_PRINT_MASK;   // two's complement: the same as a positive modulo for negative texels
}

uint StRebaseTexel( uint t, float rebase )
{
    const float p = max( SnowPrintValue( t ) - rebase, SNOW_PRINT_FLOOR );
    return SnowPrintPack( isfinite( p ) ? p : SNOW_PRINT_FLOOR, SnowPrintFloorY( t ) );
}

// Print shapes (SnowTracks::PrintShape). Each is a distance field r over (u, v) = position along the toe direction /
// length and across / width, both centred: r = 1 on the foot's outline. q is the same point in length units on both
// axes (q.y = v * width / length), for round toes and claws. `detail` 0..1 marks where the foot presses hardest (ball,
// heel, toe tips): the dent is a little deeper there, so its floor is not flat.
float StEll( float2 p, float2 c, float2 rad ) { return length( ( p - c ) / rad ); }

float StSmin( float a, float b, float k )
{
    const float h = saturate( 0.5 + 0.5 * ( b - a ) / k );
    return lerp( b, a, h ) - k * h * ( 1.0 - h );
}

// A toe or claw: segment a..b (length units) with radius rad, in outline units
float StCapsule( float2 q, float2 a, float2 b, float rad )
{
    const float2 pa = q - a, ba = b - a;
    const float h = saturate( dot( pa, ba ) / dot( ba, ba ) );
    return length( pa - ba * h ) / rad;
}

float StBump( float2 p, float2 c, float2 rad ) { const float e = StEll( p, c, rad ); return saturate( 1.0 - e * e ); }

float StPrintField( uint shape, float u, float v, float aspect, out float detail )
{
    const float2 p = float2( u, v );
    const float2 q = float2( u, v * aspect );
    float r;
    detail = 0.0;
    [branch] if ( shape == 1u )        // bare foot (orc, goblin, zombie): broad sole, heel, five toes on an arc, the big one inside
    {
        r = StSmin( StEll( p, float2( 0.04, 0.03 ), float2( 0.40, 0.52 ) ), StEll( p, float2( -0.30, 0.0 ), float2( 0.22, 0.44 ) ), 0.25 );
        float toes = StEll( p, float2( 0.47, 0.26 ), float2( 0.10, 0.16 ) );
        toes = min( toes, StEll( p, float2( 0.50, 0.06 ), float2( 0.075, 0.11 ) ) );
        toes = min( toes, StEll( p, float2( 0.47, -0.10 ), float2( 0.07, 0.10 ) ) );
        toes = min( toes, StEll( p, float2( 0.42, -0.24 ), float2( 0.065, 0.09 ) ) );
        toes = min( toes, StEll( p, float2( 0.35, -0.36 ), float2( 0.06, 0.08 ) ) );
        r = min( r, toes );
        detail = max( max( StBump( p, float2( 0.24, 0.05 ), float2( 0.20, 0.40 ) ), StBump( p, float2( -0.32, 0.0 ), float2( 0.18, 0.36 ) ) ),
                      saturate( 1.0 - toes ) );
    }
    else if ( shape == 2u )            // paw: a main pad and four toe pads
    {
        const float pad = StEll( p, float2( -0.14, 0.0 ), float2( 0.27, 0.34 ) );
        float toes = StEll( p, float2( 0.30, 0.11 ), float2( 0.12, 0.13 ) );
        toes = min( toes, StEll( p, float2( 0.30, -0.11 ), float2( 0.12, 0.13 ) ) );
        toes = min( toes, StEll( p, float2( 0.17, 0.32 ), float2( 0.11, 0.12 ) ) );
        toes = min( toes, StEll( p, float2( 0.17, -0.32 ), float2( 0.11, 0.12 ) ) );
        r = min( pad, toes );
        detail = max( saturate( 1.0 - toes ), 0.5 * StBump( p, float2( -0.14, 0.0 ), float2( 0.20, 0.25 ) ) );
    }
    else if ( shape == 3u )            // claw: three long toes from a pad and a short spur behind (birds, raptors, demons, dragons)
    {
        const float2 c = float2( -0.18, 0.0 );
        float toes = StCapsule( q, c, float2( 0.48, 0.0 ), 0.075 );
        toes = min( toes, StCapsule( q, c, float2( 0.30, 0.30 * aspect ), 0.07 ) );
        toes = min( toes, StCapsule( q, c, float2( 0.30, -0.30 * aspect ), 0.07 ) );
        toes = min( toes, StCapsule( q, c, float2( -0.46, 0.06 * aspect ), 0.055 ) );
        r = StSmin( toes, StEll( p, c, float2( 0.15, 0.20 ) ), 0.3 );
        detail = saturate( 1.0 - min( StEll( p, float2( 0.46, 0.0 ), float2( 0.06, 0.08 ) ),
                                      min( StEll( p, float2( 0.28, 0.29 ), float2( 0.06, 0.08 ) ), StEll( p, float2( 0.28, -0.29 ), float2( 0.06, 0.08 ) ) ) ) );
    }
    else if ( shape == 4u )            // hoof: two cloven halves, the toes deeper
    {
        r = min( StEll( p, float2( 0.04, 0.22 ), float2( 0.42, 0.21 ) ), StEll( p, float2( 0.04, -0.22 ), float2( 0.42, 0.21 ) ) );
        detail = saturate( u * 2.0 + 0.3 );
    }
    else if ( shape == 5u )            // round: a huge sole and three blunt toes (trolls, golems)
    {
        float toes = StEll( p, float2( 0.40, 0.26 ), float2( 0.13, 0.14 ) );
        toes = min( toes, StEll( p, float2( 0.45, 0.0 ), float2( 0.13, 0.14 ) ) );
        toes = min( toes, StEll( p, float2( 0.40, -0.26 ), float2( 0.13, 0.14 ) ) );
        r = StSmin( StEll( p, float2( -0.06, 0.0 ), float2( 0.44, 0.47 ) ), toes, 0.2 );
        detail = max( saturate( 1.0 - toes ), StBump( p, float2( -0.20, 0.0 ), float2( 0.30, 0.38 ) ) );
    }
    else if ( shape == 7u )            // drag: a furrow with round ends along the heading, an even floor
    {
        const float half = 0.5 * aspect;   // the end caps' radius, length units
        r = StCapsule( q, float2( -0.5 + half, 0.0 ), float2( 0.5 - half, 0.0 ), half );
    }
    else if ( shape == 6u )            // bones: a thin heel, a narrow middle and three thin toes (skeletons)
    {
        const float2 c = float2( 0.02, 0.0 );
        float toes = StCapsule( q, c, float2( 0.48, 0.12 * aspect ), 0.04 );
        toes = min( toes, StCapsule( q, c, float2( 0.50, -0.04 * aspect ), 0.04 ) );
        toes = min( toes, StCapsule( q, c, float2( 0.44, -0.20 * aspect ), 0.035 ) );
        r = StSmin( StSmin( StEll( p, float2( -0.33, 0.0 ), float2( 0.15, 0.32 ) ), StEll( p, c, float2( 0.24, 0.30 ) ), 0.2 ), toes, 0.15 );
        detail = StBump( p, float2( -0.33, 0.0 ), float2( 0.14, 0.30 ) );
    }
    else                               // boot: a sole and a heel joined smoothly (no waist crease); ball and heel press deepest
    {
        r = StSmin( StEll( p, float2( 0.14, 0.04 ), float2( 0.36, 0.50 ) ), StEll( p, float2( -0.30, 0.0 ), float2( 0.20, 0.42 ) ), 0.25 );
        detail = max( StBump( p, float2( 0.24, 0.06 ), float2( 0.22, 0.42 ) ), StBump( p, float2( -0.32, 0.0 ), float2( 0.17, 0.36 ) ) );
    }
    return r;
}

// Value noise over world texels: wobbles the outline so a print reads as pressed snow, not a drawn oval
float StHash( float2 p )
{
    float3 p3 = frac( p.xyx * 0.1031 );
    p3 += dot( p3, p3.yzx + 33.33 );
    return frac( ( p3.x + p3.y ) * p3.z );
}

float StNoise( float2 x )
{
    const float2 i = floor( x ), f = x - i;
    const float2 s = f * f * ( 3.0 - 2.0 * f );
    return lerp( lerp( StHash( i ), StHash( i + float2( 1.0, 0.0 ) ), s.x ), lerp( StHash( i + float2( 0.0, 1.0 ) ), StHash( i + float2( 1.0, 1.0 ) ), s.x ), s.y );
}

// Depth 0..1 of a print: full and slightly uneven inside the outline (deeper under the ball, heel and toes), then a wide
// soft wall that falls off well past it (to ~1.45x). That outer band is the low lip of pushed-up snow (include/SnowPrints.hlsl
// SnowPrintHeight); the outline wobbles with world-space noise. Overlapping prints blend smoothly under the max.
// roll -1..1 tips the floor: deeper at the heel (< 0) or the toe (> 0), never deeper than 1 overall.
float StPrintShape( uint shape, float u, float v, float aspect, float roll, float2 worldTexel )
{
    float detail;
    float r = StPrintField( shape, u, v, aspect, detail );
    r += ( StNoise( worldTexel * 0.25 ) - 0.5 ) * 0.16 + ( StNoise( worldTexel * 0.7 + 31.0 ) - 0.5 ) * 0.06;
    const float x = saturate( ( r - 0.25 ) / 1.20 );   // 0 inside 0.25, 1 at 1.45
    const float wall = 1.0 - x * x * ( 3.0 - 2.0 * x );
    const float tip = ( 1.0 + 0.3 * roll * clamp( u * 2.0, -1.0, 1.0 ) ) / ( 1.0 + 0.3 * abs( roll ) );
    return wall * ( 0.80 + 0.20 * detail ) * tip;
}

// A stamp's 64x64-texel window: the world texel this thread covers (group.xy, local.xy as CSStamp dispatches them).
// a = x, z, floor y, side (-1 left, +1 right); the window is centred on the print.
int2 StStampTexel( float4 a, uint2 group, uint2 local )
{
    const int2 centre = int2( floor( a.xy / SNOW_PRINT_TEXEL ) );
    return centre - 32 + int2( group * 8u + local );
}

// The print's depth at world texel t, 0 = untouched. b = heading x, z, length, width; k = shape
// (SnowTracks::PrintShape), depth 0..1 (the creature's weight), roll -1 heel .. +1 toe.
float StStampDepth( float4 a, float4 b, float4 k, int2 t )
{
    if ( b.z <= 0.0 || b.w <= 0.0 ) return 0.0;
    const float2 w = ( float2( t ) + 0.5 ) * SNOW_PRINT_TEXEL - a.xy;
    const float u = dot( w, b.xy ) / b.z;
    const float v = dot( w, float2( -b.y, b.x ) ) / b.w * ( a.w < 0.0 ? -1.0 : 1.0 );   // mirrored: the arch is inside
    return StPrintShape( (uint)k.x, u, v, b.w / b.z, clamp( k.z, -1.0, 1.0 ), float2( t ) ) * saturate( k.y );
}

// Deeper or newer wins; a print at another height (under a bridge, an old one on a roof) is replaced. False = keep old.
bool StStampTexelValue( uint old, float shape, float fill, float floorY, out uint value )
{
    const float p = fill + shape - 1.0;
    value = SnowPrintPack( p, floorY );
    return p > SnowPrintValue( old ) || abs( SnowPrintFloorY( old ) - floorY ) > SNOW_PRINT_Y_TOL;
}

// 1 where rain/snow reaches wpos (the rain map's caster is farther from the rain camera), averaged over 3x3 texels.
// Outside the rain camera: open sky, as the lit passes' rain reach.
float StOpenSky( Texture2D<float> rainMap, float4x4 rainViewProj, float3 wpos, float zBias, float2 size )
{
    const float4 clip = mul( float4( wpos, 1.0 ), rainViewProj );
    const float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    float open = 9.0;
    if ( all( uv >= 0.0 ) && all( uv <= 1.0 ) && clip.z >= 0.0 && clip.z <= 1.0 )
    {
        const int2 c = int2( uv * size );
        const float z = clip.z - zBias;
        open = 0.0;
        [unroll] for ( int y = -1; y <= 1; ++y )
        {
            [unroll] for ( int x = -1; x <= 1; ++x )
            {
                const int2 p = clamp( c + int2( x, y ), int2( 0, 0 ), int2( size ) - 1 );
                open += z <= rainMap.Load( int3( p, 0 ) ) ? 1.0 : 0.0;
            }
        }
    }
    return open / 9.0;
}

// Sky exposure over a character: p = top centre, sample radius; five 3x3 spots. 0 = covered, 1 = open sky.
float StProbeExposure( Texture2D<float> rainMap, float4x4 rainViewProj, float4 p )
{
    uint w, h;
    rainMap.GetDimensions( w, h );
    const float2 size = float2( w, h );
    // An occluder must be more than 20 world units above the sample to count (depth precision, the rain camera's tilt)
    const float zPerWorld = length( float3( rainViewProj._13, rainViewProj._23, rainViewProj._33 ) );
    const float bias = 0.0001 + 20.0 * zPerWorld;
    float open = StOpenSky( rainMap, rainViewProj, p.xyz, bias, size );
    open += StOpenSky( rainMap, rainViewProj, p.xyz + float3( p.w, 0.0, 0.0 ), bias, size );
    open += StOpenSky( rainMap, rainViewProj, p.xyz - float3( p.w, 0.0, 0.0 ), bias, size );
    open += StOpenSky( rainMap, rainViewProj, p.xyz + float3( 0.0, 0.0, p.w ), bias, size );
    open += StOpenSky( rainMap, rainViewProj, p.xyz - float3( 0.0, 0.0, p.w ), bias, size );
    return open / 5.0;
}

#endif
