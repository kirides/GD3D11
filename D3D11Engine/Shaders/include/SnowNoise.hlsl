#ifndef SNOW_NOISE_HLSL
#define SNOW_NOISE_HLSL
// The static world-space drift noise of the ground snow, without any constant buffer, shared by every renderer:
// include/SnowSurface.hlsl (lit passes, D3D11 and D3D12) and D3D12's include/WorldTess.hlsl (footprints in the
// tessellated ground) use it, so the dents follow the same patches.

static const float  SNOW_PATCH_SCALE   = 1.0 / 420.0;   // coarse drifts, ~4 m
static const float  SNOW_DETAIL_SCALE  = 1.0 / 95.0;    // ragged edges, ~1 m
static const float  SNOW_DETAIL_FADE   = 6000.0;        // the detail octave fades out by this distance (aliasing)
static const float  SNOW_EDGE          = 0.30;          // softness of a patch edge, in noise units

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

// SnowValueNoise and its slope: x = value, yz = d value / d p (the smoothstep interpolation differentiated)
float3 SnowValueNoiseGrad( float2 p )
{
    float2 i = floor( p );
    float2 f = p - i;
    float2 u = f * f * ( 3.0 - 2.0 * f );
    float2 du = 6.0 * f * ( 1.0 - f );
    float a = SnowHash( i );
    float b = SnowHash( i + float2( 1.0, 0.0 ) );
    float c = SnowHash( i + float2( 0.0, 1.0 ) );
    float d = SnowHash( i + float2( 1.0, 1.0 ) );
    float k = a - b - c + d;
    return float3( a + ( b - a ) * u.x + ( c - a ) * u.y + k * u.x * u.y,
                   du.x * ( ( b - a ) + k * u.y ),
                   du.y * ( ( c - a ) + k * u.x ) );
}

// 0..1, static in world space. The detail octave goes flat with distance from the camera, where it would only shimmer.
float SnowPatchNoiseFrom( float3 wpos, float3 camPos )
{
    float coarse = SnowValueNoise( wpos.xz * SNOW_PATCH_SCALE );
    float detail = SnowValueNoise( wpos.xz * SNOW_DETAIL_SCALE + 17.0 );
    detail = lerp( detail, 0.5, saturate( distance( wpos, camPos ) / SNOW_DETAIL_FADE ) );
    return coarse * 0.65 + detail * 0.35;
}

// base = SnowCover x exposure x slope, 0..1. Full base closes every gap, low base leaves the low-noise patches.
float SnowFromBase( float base, float noise )
{
    return saturate( ( base * 1.2 - noise * 0.9 ) / SNOW_EDGE );
}

// Slope factor of the ground cover: the geometric normal's y
float SnowGroundSlope( float ny ) { return smoothstep( 0.50, 0.85, ny ); }

#endif
