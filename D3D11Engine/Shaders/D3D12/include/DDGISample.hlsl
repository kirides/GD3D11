// DDGI probe-volume lookup (Majercik et al. 2019), shared by the lit passes and DDGI.hlsl's multi-bounce.
// Probes sit on a world-aligned grid (probe g at g * spacing); a camera-centred box of them is stored with
// wrap-around addressing, so a probe keeps its texels while the box scrolls. Layouts: D3D12DDGI.cpp.
#ifndef D3D12_DDGI_SAMPLE_HLSL
#define D3D12_DDGI_SAMPLE_HLSL

// Octahedral tiles: an interior plus a one-texel border copied from the opposite edges
static const uint kDdgiIrrInterior = 6u;
static const uint kDdgiIrrTile = 8u;
static const uint kDdgiDistInterior = 14u;
static const uint kDdgiDistTile = 16u;

struct DdgiVolume
{
    int3   origin;      // probe-grid coordinate of the box's min corner
    int3   counts;
    float  spacing;
    uint   irrIndex;    // RGBA16F atlas: rgb = mean incoming radiance (irradiance / pi), a = 0 dead, else 1 + sky share
    uint   distIndex;   // RG16F atlas: mean and mean squared hit distance
    float2 irrInvSize;
    float2 distInvSize;
};

float2 DdgiSignNotZero( float2 v ) { return select( v >= 0.0, 1.0, -1.0 ); }

float2 DdgiOctEncode( float3 d )
{
    float2 uv = d.xy / ( abs( d.x ) + abs( d.y ) + abs( d.z ) );
    return d.z < 0.0 ? ( 1.0 - abs( uv.yx ) ) * DdgiSignNotZero( uv ) : uv;
}

float3 DdgiOctDecode( float2 uv )
{
    float3 d = float3( uv, 1.0 - abs( uv.x ) - abs( uv.y ) );
    if ( d.z < 0.0 ) d.xy = ( 1.0 - abs( d.yx ) ) * DdgiSignNotZero( d.xy );
    return normalize( d );
}

int3 DdgiStorage( int3 g, int3 counts ) { return ( g % counts + counts ) % counts; }
// The same for box probe `local` in [0, counts): only `originStorage` = DdgiStorage( origin, counts ) divides, once and scalar
int3 DdgiStorageLocal( int3 originStorage, int3 local, int3 counts )
{
    const int3 s = originStorage + local;
    return select( s >= counts, s - counts, s );
}

// Atlas texel position of direction `oct` in stored probe s's tile
float2 DdgiTileTexel( int3 s, int3 counts, float2 oct, uint interior, uint tile )
{
    float2 tileOrigin = float2( s.x + s.y * counts.x, s.z ) * float( tile );
    return tileOrigin + 1.0 + ( oct * 0.5 + 0.5 ) * float( interior );
}

// Mean incoming radiance at wpos around N (albedo * it = the diffuse bounce); V points back to the viewer.
// weight is 0 outside the box and when no probe sees the point, and fades in over the outer probe layer.
// With wantR, also the probes' blurred radiance toward R (rgb) and the share of it that is open sky (a).
// Irradiance alpha: 0 = probe inside geometry, else 1 + the cosine-weighted sky share around the texel.
float3 DdgiSample( DdgiVolume vol, float3 wpos, float3 N, float3 V, float3 R, bool wantR, SamplerState smpLinear,
    out float weight, out float4 towardR )
{
    weight = 0.0;
    towardR = float4( 0.0, 0.0, 0.0, 1.0 );
    float3 biased = wpos + ( N * 0.2 + V * 0.3 ) * vol.spacing;   // off the surface, so walls don't self-shadow
    float3 rel = biased / vol.spacing - float3( vol.origin );
    float3 edge = min( rel, float3( vol.counts - 1 ) - rel );
    float volWeight = saturate( min( min( edge.x, edge.y ), edge.z ) );
    [branch] if ( volWeight <= 0.0 ) return 0.0;

    Texture2D<float4> irrTex = GD_HEAP( vol.irrIndex );
    Texture2D<float2> distTex = GD_HEAP( vol.distIndex );
    int3 base = clamp( int3( floor( rel ) ), int3( 0, 0, 0 ), vol.counts - 2 );
    float3 alpha = saturate( rel - float3( base ) );
    float2 irrOct = DdgiOctEncode( N );
    float2 rOct = DdgiOctEncode( R );
    float4 sumR = 0.0;
    float3 sum = 0.0;
    float weightSum = 0.0;
    const int3 originStorage = DdgiStorage( vol.origin, vol.counts );

    // Rolled: unrolled, the 8 probes' overlapping fetches set the register peak of every lit shader.
#if RT_SUN_INLINE
    // A bound the driver cannot see: next to an inline sun ray, AMD's compiler unrolls 8 anyway and takes twice the
    // address space (blended VOBs 550 -> 300 MB).
    const uint probes = min( 8u, uint( vol.counts.x ) * 8u );
#else
    const uint probes = 8u;
#endif
    [loop]
    for ( uint i = 0; i < probes; ++i )
    {
        int3 offset = int3( i & 1u, ( i >> 1 ) & 1u, i >> 2 );
        int3 s = DdgiStorageLocal( originStorage, base + offset, vol.counts );
        float3 probePos = float3( vol.origin + base + offset ) * vol.spacing;

        // Probes behind the surface count less; wrapped so a thin wall still gets some light
        float3 toProbe = probePos - wpos;
        float wrap = ( dot( toProbe * rsqrt( max( dot( toProbe, toProbe ), 1e-4 ) ), N ) + 1.0 ) * 0.5;
        float w = wrap * wrap + 0.2;

        // Chebyshev visibility against the probe's mean hit distance toward the point
        float3 probeToPoint = biased - probePos;
        float dist = length( probeToPoint );
        float2 distUv = DdgiTileTexel( s, vol.counts, DdgiOctEncode( probeToPoint / max( dist, 1e-4 ) ), kDdgiDistInterior, kDdgiDistTile ) * vol.distInvSize;
        float2 moments = distTex.SampleLevel( smpLinear, distUv, 0 );
        if ( dist > moments.x )
        {
            float variance = abs( moments.x * moments.x - moments.y );
            float d = dist - moments.x;
            float chebyshev = variance / ( variance + d * d );
            w *= chebyshev * chebyshev * chebyshev;
        }
        w = max( w, 1e-6 );
        if ( w < 0.2 ) w *= w * w * 25.0;   // crush near-zero weights (0.2^-2)

        float3 tri = lerp( 1.0 - alpha, alpha, float3( offset ) );
        w *= tri.x * tri.y * tri.z;

        float4 irr = irrTex.SampleLevel( smpLinear, DdgiTileTexel( s, vol.counts, irrOct, kDdgiIrrInterior, kDdgiIrrTile ) * vol.irrInvSize, 0 );
        w *= saturate( irr.a );   // 0 = probe inside geometry
        sum += irr.rgb * w;
        weightSum += w;
        if ( wantR )
        {
            float4 r = irrTex.SampleLevel( smpLinear, DdgiTileTexel( s, vol.counts, rOct, kDdgiIrrInterior, kDdgiIrrTile ) * vol.irrInvSize, 0 );
            sumR += float4( r.rgb, saturate( r.a - 1.0 ) ) * w;
        }
    }
    [branch] if ( weightSum <= 1e-9 ) return 0.0;
    weight = volWeight;
    if ( wantR ) towardR = sumR / weightSum;
    return sum / weightSum;
}

float3 DdgiIrradiance( DdgiVolume vol, float3 wpos, float3 N, float3 V, SamplerState smpLinear, out float weight )
{
    float4 unused;
    return DdgiSample( vol, wpos, N, V, N, false, smpLinear, weight, unused );
}

#ifndef FOG_PROBE_LOOP
#define FOG_PROBE_LOOP [loop]
#endif
#ifndef FOG_POINT_LOOP
#define FOG_POINT_LOOP [loop]
#endif
// DdgiSample for the fog glow (N = V = R = the probe-facing direction `n`, so towardR's texel is the irradiance
// one): one irradiance fetch per probe. rgb = mean radiance, a = its open-sky share.
float4 DdgiFogSample( DdgiVolume vol, Texture2D<float4> irrTex, Texture2D<float2> distTex, float3 wpos, float3 n,
    float2 nOct, SamplerState smpLinear, out float weight )
{
    weight = 0.0;
    float3 biased = wpos + n * ( 0.5 * vol.spacing );
    float3 rel = biased / vol.spacing - float3( vol.origin );
    float3 edge = min( rel, float3( vol.counts - 1 ) - rel );
    float volWeight = saturate( min( min( edge.x, edge.y ), edge.z ) );
    [branch] if ( volWeight <= 0.0 ) return 0.0;

    int3 base = clamp( int3( floor( rel ) ), int3( 0, 0, 0 ), vol.counts - 2 );
    float3 alpha = saturate( rel - float3( base ) );
    float4 sum = 0.0;
    float weightSum = 0.0;
    const int3 originStorage = DdgiStorage( vol.origin, vol.counts );
    FOG_PROBE_LOOP
    for ( uint i = 0; i < 8u; ++i )
    {
        int3 offset = int3( i & 1u, ( i >> 1 ) & 1u, i >> 2 );
        int3 s = DdgiStorageLocal( originStorage, base + offset, vol.counts );
        float3 probePos = float3( vol.origin + base + offset ) * vol.spacing;

        float3 toProbe = probePos - wpos;
        float wrap = ( dot( toProbe * rsqrt( max( dot( toProbe, toProbe ), 1e-4 ) ), n ) + 1.0 ) * 0.5;
        float w = wrap * wrap + 0.2;

        float3 probeToPoint = biased - probePos;
        float dist = length( probeToPoint );
        float2 distUv = DdgiTileTexel( s, vol.counts, DdgiOctEncode( probeToPoint / max( dist, 1e-4 ) ), kDdgiDistInterior, kDdgiDistTile ) * vol.distInvSize;
        float2 moments = distTex.SampleLevel( smpLinear, distUv, 0 );
        if ( dist > moments.x )
        {
            float variance = abs( moments.x * moments.x - moments.y );
            float d = dist - moments.x;
            float chebyshev = variance / ( variance + d * d );
            w *= chebyshev * chebyshev * chebyshev;
        }
        w = max( w, 1e-6 );
        if ( w < 0.2 ) w *= w * w * 25.0;

        float3 tri = lerp( 1.0 - alpha, alpha, float3( offset ) );
        w *= tri.x * tri.y * tri.z;

        float4 irr = irrTex.SampleLevel( smpLinear, DdgiTileTexel( s, vol.counts, nOct, kDdgiIrrInterior, kDdgiIrrTile ) * vol.irrInvSize, 0 );
        w *= saturate( irr.a );
        sum += float4( irr.rgb, saturate( irr.a - 1.0 ) ) * w;
        weightSum += w;
    }
    [branch] if ( weightSum <= 1e-9 ) return 0.0;
    weight = volWeight;
    return sum / weightSum;
}

// Light fog picks up along the ray from camPos to wpos: the probes' radiance toward the camera less its open
// sky share, which the fog colour already stands for, and less `floorLevel`, the flat ambient every surface
// gives off, so only torches, spells and real bounce make the haze glow. Averaged over three points of the
// part of the ray that lies in the box.
float3 DdgiFogLight( DdgiVolume vol, float3 camPos, float3 wpos, float floorLevel, SamplerState smpLinear )
{
    float3 toP = wpos - camPos;
    float len = length( toP );
    [branch] if ( len < 1.0 ) return 0.0;
    float3 dir = toP / len;
    float reach = min( len, vol.spacing * float( min( vol.counts.x, vol.counts.z ) ) * 0.5 );
    Texture2D<float4> irrTex = GD_HEAP( vol.irrIndex );
    Texture2D<float2> distTex = GD_HEAP( vol.distIndex );
    const float2 nOct = DdgiOctEncode( -dir );
    float3 sum = 0.0;
    FOG_POINT_LOOP
    for ( uint i = 0; i < 3u; ++i )
    {
        float3 p = camPos + dir * ( reach * ( float( i ) + 0.5 ) / 3.0 );
        float w;
        float4 irr = DdgiFogSample( vol, irrTex, distTex, p, -dir, nOct, smpLinear, w );
        sum += max( irr.rgb - floorLevel, 0.0 ) * ( ( 1.0 - irr.a ) * w );
    }
    return sum / 3.0;
}

#ifdef D3D12_SHADOWCB_HLSL
// The flat ambient the probe hits give off (DDGI.hlsl TraceProbeRay), the base level of every probe
float DdgiFlatAmbient()
{
    // The same sRGB decode DDGI.hlsl's probe rays (and the lit passes' flat ambient) apply to SunColor; pow 2.2
    // gave a different base level, so FogProbeLight subtracted the wrong floor.
    const float3 c = SunColor;
    const float3 sunCol = select( c <= 0.04045, c / 12.92, pow( ( max( c, 0.0 ) + 0.055 ) / 1.055, 2.4 ) );
    return AmbientStrength * dot( sunCol, float3( 0.3333, 0.3333, 0.3333 ) );
}

DdgiVolume DdgiVolumeFromCB()
{
    DdgiVolume v;
    v.origin = DdgiOrigin;
    v.counts = DdgiCounts;
    v.spacing = DdgiSpacing;
    v.irrIndex = DdgiIrradianceIndex - 1u;
    v.distIndex = DdgiDistanceIndex - 1u;
    v.irrInvSize = DdgiIrrInvSize;
    v.distInvSize = DdgiDistInvSize;
    return v;
}
#endif

#endif // D3D12_DDGI_SAMPLE_HLSL
