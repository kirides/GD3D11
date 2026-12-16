// Water wake ripples (D3D12WaterRipples.cpp), bindless. A 256x256 height field around the camera, stepped with the 2D wave
// equation; the state is (height, previous height) per texel in a structured buffer, ping-ponged between two of them.
//   CSClear  zeroes both state buffers
//   CSStep   one 60 Hz step: shift by the origin move, wave equation, damping, sources, absorbing border
//   CSSlope  writes d height / d world xz of the latest state into the slope texture Water.hlsl samples

#define RIPPLE_N 256

cbuffer RippleCB : register( b0 )
{
    int2  rpShift;        // this step's map origin minus the previous state's, in texels (first step of a frame only)
    uint  rpSrc;          // state read: RWStructuredBuffer<float2> (height, previous height), world units
    uint  rpDst;          // state written
    uint  rpSources;      // StructuredBuffer<float4>, 2 per source: (x, z, radius in texels, strength 0..1), (pulse 0..1, -, -, -)
    uint  rpSourceCount;
    float rpWave;         // c^2 dt^2 / dx^2
    float rpDamping;      // per step
    uint  rpSlope;        // slope texture UAV (R16G16_FLOAT)
    float rpPush;         // world units a source at full strength pushes the surface down per step
    float rpPulse;        // world units of an entry ring's depression (0 on all but the frame's first step)
    float rpTexel;        // world units per texel
};

float2 RpLoad( int2 p )
{
    // Outside the map the water is calm
    if ( any( p < 0 ) || any( p >= RIPPLE_N ) ) return float2( 0.0f, 0.0f );
    RWStructuredBuffer<float2> state = GD_HEAP( rpSrc );
    return state[p.y * RIPPLE_N + p.x];
}

[numthreads( 8, 8, 1 )]
void CSClear( uint3 id : SV_DispatchThreadID )
{
    const uint i = id.y * RIPPLE_N + id.x;
    RWStructuredBuffer<float2> a = GD_HEAP( rpSrc );
    RWStructuredBuffer<float2> b = GD_HEAP( rpDst );
    a[i] = float2( 0.0f, 0.0f );
    b[i] = float2( 0.0f, 0.0f );
}

[numthreads( 8, 8, 1 )]
void CSStep( uint3 id : SV_DispatchThreadID )
{
    const int2 p = int2( id.xy );
    const int2 q = p + rpShift;
    const float2 c = RpLoad( q );
    const float lap = RpLoad( q + int2( -1, 0 ) ).x + RpLoad( q + int2( 1, 0 ) ).x
                    + RpLoad( q + int2( 0, -1 ) ).x + RpLoad( q + int2( 0, 1 ) ).x - 4.0f * c.x;
    float h = ( 2.0f * c.x - c.y + rpWave * lap ) * rpDamping;
    float prev = c.x;

    // Moving characters press a smooth dent into the surface; the wave equation turns it into a wake
    StructuredBuffer<float4> sources = GD_HEAP( rpSources );
    const float2 at = float2( p ) + 0.5f;
    [loop] for ( uint i = 0; i < rpSourceCount; ++i )
    {
        const float4 s = sources[i * 2u];
        const float pulse = sources[i * 2u + 1u].x;
        const float2 d = at - s.xy;
        const float r2 = s.z * s.z;
        const float d2 = dot( d, d );
        [branch] if ( d2 < 9.0f * r2 )
            h -= ( s.w * rpPush + pulse * rpPulse ) * exp( -d2 / r2 );
    }

    // Absorbing border: waves die out over the outer 16 texels instead of reflecting off the map edge
    const float edge = (float)min( min( p.x, p.y ), min( RIPPLE_N - 1 - p.x, RIPPLE_N - 1 - p.y ) );
    const float sponge = saturate( 1.0f - edge / 16.0f );
    const float keep = 1.0f - 0.2f * sponge * sponge;
    h = clamp( h * keep, -40.0f, 40.0f );
    prev = clamp( prev * keep, -40.0f, 40.0f );
    if ( !isfinite( h ) || !isfinite( prev ) ) { h = 0.0f; prev = 0.0f; }

    RWStructuredBuffer<float2> dst = GD_HEAP( rpDst );
    dst[p.y * RIPPLE_N + p.x] = float2( h, prev );
}

[numthreads( 8, 8, 1 )]
void CSSlope( uint3 id : SV_DispatchThreadID )
{
    const int2 p = int2( id.xy );
    const float hl = RpLoad( p + int2( -1, 0 ) ).x, hr = RpLoad( p + int2( 1, 0 ) ).x;
    const float hd = RpLoad( p + int2( 0, -1 ) ).x, hu = RpLoad( p + int2( 0, 1 ) ).x;
    RWTexture2D<float2> slope = GD_HEAP( rpSlope );
    slope[p] = float2( hr - hl, hu - hd ) / ( 2.0f * rpTexel );
}
