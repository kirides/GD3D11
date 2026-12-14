// Ray-traced probe-volume GI (D3D12GraphicsEngine::RenderDDGI, D3D12DDGI.cpp). Every probe of the camera-centred
// box traces RaysPerProbe rays against the frame's ray-traced scene (CSTrace); a hit is lit by the sun, the
// nearest point lights and last frame's probes (so light keeps bouncing). CSUpdateIrradiance and
// CSUpdateDistance then fold the rays into the octahedral atlases the lit passes read (include/DDGISample.hlsl).

#include "include/ForwardPlusTypes.hlsl"   // NUM_CSM_CASCADES for ShadowCB, GPULight
#define SHADOWCB_REGISTER b0
#include "include/ShadowCB.hlsl"

cbuffer DdgiCB : register( b1 )
{
    uint   RayBufferIndex;   // RWStructuredBuffer<uint2>: per ray, half rgb radiance + half hit distance
    uint   IrradianceUav;    // this frame's atlases
    uint   DistanceUav;
    uint   SceneBase;        // D3D12RayTracing::PixelScene
    uint   IrradiancePrev;   // last frame's atlases (SRV)
    uint   DistancePrev;
    uint   LightCount;       // lights reaching the box, moving ones (spells, torches) first
    uint   RaysPerProbe;
    int3   PrevOrigin;       // last frame's box; probes outside it start over
    uint   Flags;            // bit 0: no history at all, bit 1: last frame's atlases may light hits
    float3 RotX;  float MaxRayDistance;   // per-frame random rotation of the ray set
    float3 RotY;  float Hysteresis;
    float3 RotZ;
};

StructuredBuffer<GPULight> Lights : register( t0 );
SamplerState smpRtWrap      : register( s0 );
SamplerState smpLinearClamp : register( s1 );

#define RT_SCENE_HEAP_BASE SceneBase
#define RT_SCENE_SAMPLER smpRtWrap
#include "include/RtScene.hlsl"
#undef RT_SCENE_HEAP_BASE
#undef RT_SCENE_SAMPLER
#include "include/DDGISample.hlsl"

static const float kDdgiPi = 3.14159265;
static const uint  kDdgiMaxRays = 128u;
static const uint  kDdgiTraceMask = 0x03u;     // world + static VOBs: NPCs would flicker through the probes
static const float kDdgiMissDistance = 10000.0;
static const float kDdgiLightNearClip = 15.0;  // as RtShadows.hlsl: the lamp around a light must not block it
static const uint  kDdgiMaxShadowedLights = 12u;  // per hit; the rest in reach are skipped, the list is priority ordered

float3 SrgbToLinear( float3 c ) { return select( c <= 0.04045, c / 12.92, pow( ( c + 0.055 ) / 1.055, 2.4 ) ); }

// Same de-lighting the lit passes apply to diffuse textures (PBRLighting.hlsl)
float3 DelightDiffuse( float3 linearAlbedo )
{
    float luminance = dot( linearAlbedo, float3( 0.2126, 0.7152, 0.0722 ) );
    float delightFactor = 1.0 / max( sqrt( luminance + 1e-4 ), 0.2 );
    return saturate( linearAlbedo * lerp( 1.0, delightFactor, 0.5 ) );
}

int3 VolumeCounts() { return DdgiCounts; }

// Probe stored at slot `probe` (x fastest, then y, then z) within this frame's box
int3 ProbeCoord( uint probe )
{
    int3 c = VolumeCounts();
    int3 s = int3( probe % uint( c.x ), ( probe / uint( c.x ) ) % uint( c.y ), probe / uint( c.x * c.y ) );
    return DdgiOrigin + DdgiStorage( s - DdgiOrigin, c );
}

// Spherical Fibonacci set, rotated per frame so the probes integrate new directions over time
float3 RayDirection( uint ray )
{
    const float goldenFrac = 0.61803399;
    float n = float( RaysPerProbe );
    float phi = 2.0 * kDdgiPi * frac( float( ray ) * goldenFrac );
    float cosTheta = 1.0 - ( 2.0 * float( ray ) + 1.0 ) / n;
    float sinTheta = sqrt( saturate( 1.0 - cosTheta * cosTheta ) );
    float3 d = float3( cos( phi ) * sinTheta, sin( phi ) * sinTheta, cosTheta );
    return normalize( RotX * d.x + RotY * d.y + RotZ * d.z );
}

DdgiVolume PrevVolume()
{
    DdgiVolume v;
    v.origin = PrevOrigin;
    v.counts = DdgiCounts;
    v.spacing = DdgiSpacing;
    v.irrIndex = IrradiancePrev;
    v.distIndex = DistancePrev;
    v.irrInvSize = DdgiIrrInvSize;
    v.distInvSize = DdgiDistInvSize;
    return v;
}

// --- Trace ----------------------------------------------------------------------------------------------------

float3 SkyRadiance( float3 dir )
{
    [branch] if ( SkySpecularIndex != 0xFFFFFFFFu )
    {
        TextureCube spec = GD_HEAP( SkySpecularIndex );
        return spec.SampleLevel( smpLinearClamp, dir, max( SkySpecularMips - 3.0, 0.0 ) ).rgb * SkyIblIntensity;
    }
    float3 sunCol = SrgbToLinear( SunColor );
    return AmbientStrength * dot( sunCol, float3( 0.3333, 0.3333, 0.3333 ) );
}

// The lit passes' ambient, for hits the previous volume does not cover
float3 SkyAmbient( float3 albedo, float3 N, float vertLighting )
{
    float3 sunCol = SrgbToLinear( SunColor );
    float shadowAO = lerp( 1.0, vertLighting, ShadowAOStrength );
    float3 ambient = albedo * AmbientStrength * dot( sunCol, float3( 0.3333, 0.3333, 0.3333 ) ) * shadowAO;
    [branch] if ( SkyIrradianceIndex != 0xFFFFFFFFu )
    {
        TextureCube irr = GD_HEAP( SkyIrradianceIndex );
        float skyVis = lerp( 1.0, vertLighting, SkyOccStrength );
        ambient = lerp( ambient, irr.SampleLevel( smpLinearClamp, N, 0 ).rgb * albedo * shadowAO * SkyIblIntensity, skyVis );
    }
    return ambient;
}

float Visibility( float3 origin, float3 dir, float maxT, bool alphaTest )
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 1.0;
    ray.TMax = maxT;
    return TraceVisibility( ray, kDdgiTraceMask, alphaTest, 8.0 );
}

// rgb = radiance arriving along -dir, a = hit distance (negative: the ray hit a back face, the probe is inside)
float4 TraceProbeRay( float3 origin, float3 dir, float coneSpread )
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 0.0;
    ray.TMax = MaxRayDistance;

    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline( RtsScene(), RAY_FLAG_NONE, kDdgiTraceMask, ray );
    while ( q.Proceed() )
    {
        if ( q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE ) continue;
        Tri c = FetchTri( q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex() );
        if ( PassesAlpha( c, q.CandidateTriangleBarycentrics(), coneSpread * q.CandidateTriangleRayT(), 0.0 ) )
            q.CommitNonOpaqueTriangleHit();
    }
    if ( q.CommittedStatus() != COMMITTED_TRIANGLE_HIT ) return float4( SkyRadiance( dir ), kDdgiMissDistance );

    float hitT = q.CommittedRayT();
    Tri t = FetchTri( q.CommittedInstanceID(), q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex() );
    // Alpha-tested cards and SUN_BLOCKER shells are double sided; any other back face means the probe sits inside
    // closed geometry
    if ( !q.CommittedTriangleFrontFace() && ( t.material & ( kMatAlphaTest | kMatTwoSided ) ) == 0u )
        return float4( 0.0, 0.0, 0.0, -hitT * 0.2 );

    float2 bary = q.CommittedTriangleBarycentrics();
    float3 nObj = cross( t.p[1] - t.p[0], t.p[2] - t.p[0] );
    float3 N = normalize( mul( (float3x3)q.CommittedObjectToWorld3x4(), nObj ) );
    if ( dot( N, dir ) > 0.0 ) N = -N;
    float3 wpos = origin + dir * hitT;
    float vertLighting = t.light[0] + bary.x * ( t.light[1] - t.light[0] ) + bary.y * ( t.light[2] - t.light[0] );

    float3 albedo = 0.3;
    [branch] if ( ( t.material & kMatNoTexture ) == 0u )
    {
        Texture2D tex = GD_HEAP_NONUNIFORM( t.material & kMatSlotMask );
        float lod = max( TextureLod( t, tex, coneSpread * hitT, abs( dot( N, dir ) ) ), 0.0 );
        albedo = DelightDiffuse( SrgbToLinear( tex.SampleLevel( smpRtWrap, InterpUV( t, bary ), lod ).rgb ) );
    }

    float worldAO = lerp( 1.0, vertLighting, WorldAOStrength );
    float3 shadowOrigin = wpos + N * 4.0;
    float3 light = 0.0;

    float NdotL = saturate( dot( N, SunDirWS ) );
    [branch] if ( NdotL > 0.0 && SunIntensity > 0.0 )
        light += SrgbToLinear( SunColor ) * ( SunIntensity * NdotL * worldAO * Visibility( shadowOrigin, SunDirWS, 60000.0, true ) );

    // Falloff as PBRLighting's ApplyTiledLight; each light in reach costs a shadow ray
    uint traced = 0u;
    [loop]
    for ( uint i = 0; i < LightCount && traced < kDdgiMaxShadowedLights; ++i )
    {
        GPULight L = Lights[i];
        float3 toLight = L.PositionWorld - wpos;
        float dist = length( toLight );
        if ( dist >= L.Range || dist < 1.0 ) continue;
        float3 l = toLight / dist;
        float nl = saturate( dot( N, l ) );
        if ( nl <= 0.0 ) continue;
        float nd = saturate( 1.0 - dist / L.Range );
        float falloff = nd * ( nd * 0.2 + 0.8 );
        float vis = Visibility( shadowOrigin, l, max( dist - kDdgiLightNearClip, 1.0 ), false );
        ++traced;
        light += L.Color.rgb * ( falloff * nl * vis );
    }

    float3 radiance = albedo * ( 1.0 / kDdgiPi ) * light;

    // Indirect: last frame's probes where they reach, else the lit passes' sky ambient
    float3 ambient = SkyAmbient( albedo, N, vertLighting );
    [branch] if ( ( Flags & 2u ) != 0u )
    {
        float w;
        float3 irr = DdgiIrradiance( PrevVolume(), wpos, N, -dir, smpLinearClamp, w );
        ambient = lerp( ambient, irr * albedo, w );
    }
    // Gothic's flat ambient is light the scene never models (its interiors are lit by it): hits give it off,
    // less what they reflect of it, so an enclosed room settles at the flat level and bounce adds on top
    float3 sunCol = SrgbToLinear( SunColor );
    float flat = AmbientStrength * dot( sunCol, float3( 0.3333, 0.3333, 0.3333 ) );   // the receiver applies the vertex-light AO
    float reflectance = dot( albedo, float3( 0.2126, 0.7152, 0.0722 ) );
    radiance += ambient + flat * ( 1.0 - reflectance ) + albedo * SrgbToLinear( NightFill ) * worldAO;
    return float4( radiance, hitT );
}

[numthreads( 32, 1, 1 )]
void CSTrace( uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID )
{
    uint ray = gid.x * 32u + gtid.x;
    uint probe = gid.y;
    if ( ray >= RaysPerProbe ) return;

    float3 origin = float3( ProbeCoord( probe ) ) * DdgiSpacing;
    float coneSpread = sqrt( 4.0 * kDdgiPi / float( RaysPerProbe ) );
    float4 r = TraceProbeRay( origin, RayDirection( ray ), coneSpread );
    r.rgb = min( r.rgb, 64.0 );   // fp16 headroom; nothing in the scene is this bright after the bounce

    RWStructuredBuffer<uint2> rays = GD_HEAP( RayBufferIndex );
    rays[probe * RaysPerProbe + ray] = uint2( f32tof16( r.r ) | ( f32tof16( r.g ) << 16 ), f32tof16( r.b ) | ( f32tof16( r.a ) << 16 ) );
}

// --- Update ---------------------------------------------------------------------------------------------------

groupshared float4 gsRay[kDdgiMaxRays];    // rgb radiance, a hit distance
groupshared float3 gsDir[kDdgiMaxRays];
groupshared float4 gsTexel[kDdgiDistTile * kDdgiDistTile];

void LoadProbeRays( uint probe, uint threadIndex, uint threadCount )
{
    RWStructuredBuffer<uint2> rays = GD_HEAP( RayBufferIndex );
    for ( uint r = threadIndex; r < RaysPerProbe; r += threadCount )
    {
        uint2 p = rays[probe * RaysPerProbe + r];
        gsRay[r] = float4( f16tof32( p.x ), f16tof32( p.x >> 16 ), f16tof32( p.y ), f16tof32( p.y >> 16 ) );
        gsDir[r] = RayDirection( r );
    }
    GroupMemoryBarrierWithGroupSync();
}

// True when the probe was outside last frame's box, so its texels belong to another probe
bool ProbeIsNew( uint probe )
{
    if ( ( Flags & 1u ) != 0u ) return true;
    int3 g = ProbeCoord( probe );
    return any( g < PrevOrigin ) || any( g >= PrevOrigin + VolumeCounts() );
}

// Tile texel -> the interior texel it shows: borders copy the octahedrally opposite edge
uint2 TileSource( uint2 xy, uint interior )
{
    uint e = interior + 1u;
    bool bx = xy.x == 0u || xy.x == e;
    bool by = xy.y == 0u || xy.y == e;
    if ( bx && by ) return uint2( xy.x == 0u ? interior : 1u, xy.y == 0u ? interior : 1u );
    if ( by ) return uint2( e - xy.x, xy.y == 0u ? 1u : interior );
    if ( bx ) return uint2( xy.x == 0u ? 1u : interior, e - xy.y );
    return xy;
}

uint2 TileOrigin( uint probe, uint tile )
{
    uint columns = uint( DdgiCounts.x * DdgiCounts.y );
    return uint2( probe % columns, probe / columns ) * tile;
}

float3 TexelDirection( uint2 xy, uint interior )
{
    return DdgiOctDecode( ( ( float2( xy ) - 0.5 ) / float( interior ) ) * 2.0 - 1.0 );
}

// A moving light (spell, carried torch) reaches the probe: it must follow within frames, not a second.
// The light list puts moving lights first, flagged by Color.w.
bool NearMovingLight( float3 probePos )
{
    for ( uint i = 0; i < LightCount; ++i )
    {
        GPULight L = Lights[i];
        if ( L.Color.w < 0.5 ) break;
        if ( distance( L.PositionWorld, probePos ) < L.Range + DdgiSpacing ) return true;
    }
    return false;
}

// Faster adaption where the light changed a lot (a torch lit, the sun came out)
float BlendFactor( float3 current, float3 previous )
{
    float3 delta = abs( current - previous );
    float change = max( max( delta.x, delta.y ), delta.z ) / max( max( max( previous.x, previous.y ), previous.z ), 0.05 );
    return change > 0.5 ? Hysteresis * 0.85 : Hysteresis;
}

[numthreads( kDdgiIrrTile, kDdgiIrrTile, 1 )]
void CSUpdateIrradiance( uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex )
{
    uint probe = gid.x;
    LoadProbeRays( probe, gi, kDdgiIrrTile * kDdgiIrrTile );

    uint2 xy = gtid.xy;
    uint2 texel = TileOrigin( probe, kDdgiIrrTile ) + xy;
    bool interior = all( xy >= 1u ) && all( xy <= kDdgiIrrInterior );
    if ( interior )
    {
        float3 texelDir = TexelDirection( xy, kDdgiIrrInterior );
        float3 sum = 0.0;
        float sky = 0.0;
        float weightSum = 0.0;
        uint backfaces = 0u;
        for ( uint r = 0; r < RaysPerProbe; ++r )
        {
            float4 ray = gsRay[r];
            if ( ray.a < 0.0 ) { ++backfaces; continue; }
            float w = saturate( dot( texelDir, gsDir[r] ) );
            sum += ray.rgb * w;
            // Misses store exactly kDdgiMissDistance; hits are at most MaxRayDistance (6000, D3D12DDGI.cpp), so the
            // old half-distance threshold (5000) counted real hits between 5000 and 6000 as sky.
            sky += ray.a >= kDdgiMissDistance - 1.0 ? w : 0.0;
            weightSum += w;
        }
        // A probe whose rays mostly meet back faces is buried in a wall or under the ground
        float live = backfaces * 4u < RaysPerProbe ? 1.0 : 0.0;
        float3 irr = weightSum > 1e-4 ? sum / weightSum : 0.0;
        sky = weightSum > 1e-4 ? sky / weightSum : 0.0;

        Texture2D<float4> prevTex = GD_HEAP( IrradiancePrev );
        float4 prev = prevTex.Load( int3( texel, 0 ) );
        if ( !ProbeIsNew( probe ) && prev.a > 0.5 && live > 0.5 )
        {
            float blend = BlendFactor( irr, prev.rgb );
            if ( NearMovingLight( float3( ProbeCoord( probe ) ) * DdgiSpacing ) ) blend = min( blend, 0.6 );
            irr = lerp( irr, prev.rgb, blend );
            sky = lerp( sky, saturate( prev.a - 1.0 ), blend );
        }
        gsTexel[xy.y * kDdgiIrrTile + xy.x] = float4( irr, live > 0.5 ? 1.0 + sky : 0.0 );
    }
    GroupMemoryBarrierWithGroupSync();

    uint2 src = TileSource( xy, kDdgiIrrInterior );
    RWTexture2D<float4> output = GD_HEAP( IrradianceUav );
    output[texel] = gsTexel[src.y * kDdgiIrrTile + src.x];
}

[numthreads( kDdgiDistTile, kDdgiDistTile, 1 )]
void CSUpdateDistance( uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex )
{
    uint probe = gid.x;
    LoadProbeRays( probe, gi, kDdgiDistTile * kDdgiDistTile );

    uint2 xy = gtid.xy;
    uint2 texel = TileOrigin( probe, kDdgiDistTile ) + xy;
    bool interior = all( xy >= 1u ) && all( xy <= kDdgiDistInterior );
    if ( interior )
    {
        float3 texelDir = TexelDirection( xy, kDdgiDistInterior );
        float maxDistance = DdgiSpacing * 1.5;
        float2 sum = 0.0;
        float weightSum = 0.0;
        for ( uint r = 0; r < RaysPerProbe; ++r )
        {
            float w = pow( saturate( dot( texelDir, gsDir[r] ) ), 50.0 );
            float d = min( abs( gsRay[r].a ), maxDistance );
            sum += float2( d, d * d ) * w;
            weightSum += w;
        }

        Texture2D<float2> prevTex = GD_HEAP( DistancePrev );
        float2 prev = prevTex.Load( int3( texel, 0 ) );
        float2 moments = weightSum > 1e-6 ? sum / weightSum : float2( maxDistance, maxDistance * maxDistance );
        if ( !ProbeIsNew( probe ) )
            moments = lerp( moments, prev, Hysteresis );
        gsTexel[xy.y * kDdgiDistTile + xy.x] = float4( moments, 0.0, 0.0 );
    }
    GroupMemoryBarrierWithGroupSync();

    uint2 src = TileSource( xy, kDdgiDistInterior );
    RWTexture2D<float2> output = GD_HEAP( DistanceUav );
    output[texel] = gsTexel[src.y * kDdgiDistTile + src.x].xy;
}
