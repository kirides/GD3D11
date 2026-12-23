// The ray-traced scene shared by WaterRT.hlsl and RtShadows.hlsl: the TLAS, its records and geometry
// (t0-t12, s0), triangle fetch and the alpha test. Records and bind order: D3D12RayTracing.cpp.
// Pixel shaders define RT_SCENE_HEAP_BASE and RT_SCENE_SAMPLER instead: the same resources from the heap.
#ifndef D3D12_RTSCENE_HLSL
#define D3D12_RTSCENE_HLSL

#include "VertexFetch.hlsl"
#include "TextureSize.hlsl"

// One record per BLAS geometry of every non-world instance, at InstanceID() + GeometryIndex().
struct RtGeom
{
    uint BaseVertex;
    uint StartIndex;
    uint Material;   // diffuse SRV slot (low 16 bits) | kMatAlphaTest | kMatNoTexture
    uint Kind;       // kKind*
};
// Per TLAS instance, at InstanceIndex().
struct RtInstance
{
    uint Color;      // R8G8B8A8 instance light; .g is the baked vertex light
    float SwayReach; // > 0: sways in the wind; how far its drawn surface strays from this rest-pose BLAS
    uint Pad1, Pad2;
};

static const uint kKindVob = 1u;
static const uint kKindAttach = 2u;
static const uint kKindSkinned = 3u;
static const uint kWorldInstanceId = 0xFFFFFFu;
static const uint kMatAlphaTest = 0x80000000u;
static const uint kMatNoTexture = 0x40000000u;
static const uint kMatTwoSided = 0x20000000u;   // world SUN_BLOCKER shell (D3D12RayTracing.cpp)
static const uint kMatSlotMask = 0x0000FFFFu;   // MaterialFx packs its table slot above

#ifdef RT_SCENE_HEAP_BASE
// Heap slot RT_SCENE_HEAP_BASE + n holds what tn holds below (D3D12RayTracing::PixelScene)
RaytracingAccelerationStructure RtsScene() { RaytracingAccelerationStructure r = GD_HEAP( RT_SCENE_HEAP_BASE ); return r; }
StructuredBuffer<RtGeom> RtsGeoms() { StructuredBuffer<RtGeom> r = GD_HEAP( RT_SCENE_HEAP_BASE + 1u ); return r; }
StructuredBuffer<RtInstance> RtsInstances() { StructuredBuffer<RtInstance> r = GD_HEAP( RT_SCENE_HEAP_BASE + 2u ); return r; }
StructuredBuffer<uint2> RtsWorldGeoms() { StructuredBuffer<uint2> r = GD_HEAP( RT_SCENE_HEAP_BASE + 3u ); return r; }
StructuredBuffer<uint> RtsWorldMats() { StructuredBuffer<uint> r = GD_HEAP( RT_SCENE_HEAP_BASE + 4u ); return r; }
GD_HEAP_BAB_T RtsBuffer( uint t ) { return GD_HEAP_BAB( RT_SCENE_HEAP_BASE + t ); }
// Undefined again at the end of this file
#define Scene      RtsScene()
#define Geoms      RtsGeoms()
#define Instances  RtsInstances()
#define WorldGeoms RtsWorldGeoms()
#define WorldMats  RtsWorldMats()
#define WorldVB    RtsBuffer( 5u )
#define WorldIB    RtsBuffer( 6u )
#define VobVB      RtsBuffer( 7u )
#define VobIB      RtsBuffer( 8u )
#define AttachVB   RtsBuffer( 9u )
#define AttachIB   RtsBuffer( 10u )
#define SkinPosUv  RtsBuffer( 11u )
#define SkelIB     RtsBuffer( 12u )
#define smpWrap    RT_SCENE_SAMPLER
#else
RaytracingAccelerationStructure Scene : register( t0 );
StructuredBuffer<RtGeom>     Geoms      : register( t1 );
StructuredBuffer<RtInstance> Instances  : register( t2 );
StructuredBuffer<uint2>      WorldGeoms : register( t3 );   // x = start index, y = world material index
StructuredBuffer<uint>       WorldMats  : register( t4 );   // per-frame Material words of the world materials
ByteAddressBuffer WorldVB    : register( t5 );   // 36-byte ExVertexStructGPU, R32 indices
ByteAddressBuffer WorldIB    : register( t6 );
ByteAddressBuffer VobVB      : register( t7 );   // 60-byte ExVertexStruct, R16 indices
ByteAddressBuffer VobIB      : register( t8 );
ByteAddressBuffer AttachVB   : register( t9 );   // same layout as the VOB arena
ByteAddressBuffer AttachIB   : register( t10 );
ByteAddressBuffer SkinPosUv  : register( t11 );  // 20-byte posed {world pos, uv}
ByteAddressBuffer SkelIB     : register( t12 );

SamplerState smpWrap : register( s0 );
#endif

template<typename Buf1>
uint LoadIndex16( Buf1 ib, uint index )
{
    uint addr = index * 2u;
    uint w = ib.Load( addr & ~3u );
    return ( addr & 2u ) ? ( w >> 16 ) : ( w & 0xFFFFu );
}

struct Tri
{
    float3 p[3];       // object space (world space for the world mesh and posed NPCs)
    float2 uv[3];
    float  light[3];   // baked vertex light (world mesh only, else the instance light)
    uint   material;
};

Tri FetchTri( uint instanceId, uint instanceIndex, uint geometry, uint primitive )
{
    Tri t;
    if ( instanceId == kWorldInstanceId )
    {
        uint2 g = WorldGeoms[geometry];
        t.material = WorldMats[g.y];
        [unroll] for ( uint k = 0; k < 3; ++k )
        {
            uint v = WorldIB.Load( ( g.x + primitive * 3u + k ) * 4u );
            LoadPosUv( WorldVB, VF_PACKED36, v, t.p[k], t.uv[k] );
            t.light[k] = float( ( WorldVB.Load( v * kStridePacked36 + 32u ) >> 8 ) & 0xFFu ) / 255.0;
        }
        return t;
    }

    RtGeom g = Geoms[instanceId + geometry];
    t.material = g.Material;
    float instLight = float( ( Instances[instanceIndex].Color >> 8 ) & 0xFFu ) / 255.0;
    [unroll] for ( uint k = 0; k < 3; ++k )
    {
        uint i = g.StartIndex + primitive * 3u + k;
        t.light[k] = instLight;
        if ( g.Kind == kKindSkinned )
        {
            LoadPosUv( SkinPosUv, VF_POSED, g.BaseVertex + LoadIndex16( SkelIB, i ), t.p[k], t.uv[k] );
        }
        else if ( g.Kind == kKindAttach )
        {
            LoadPosUv( AttachVB, VF_EX60, g.BaseVertex + LoadIndex16( AttachIB, i ), t.p[k], t.uv[k] );
        }
        else
        {
            LoadPosUv( VobVB, VF_EX60, g.BaseVertex + LoadIndex16( VobIB, i ), t.p[k], t.uv[k] );
        }
    }
    return t;
}

float2 InterpUV( Tri t, float2 bary ) { return t.uv[0] + bary.x * ( t.uv[1] - t.uv[0] ) + bary.y * ( t.uv[2] - t.uv[0] ); }

// Ray-cone mip selection (Akenine-Moeller et al.): texel-to-surface area ratio of the triangle plus the cone width.
float TextureLod( Tri t, float coneWidth, float cosine )
{
    const float2 size = float2( TextureSize( t.material & kMatSlotMask ) );
    float2 duv1 = t.uv[1] - t.uv[0], duv2 = t.uv[2] - t.uv[0];
    float ta = abs( duv1.x * duv2.y - duv2.x * duv1.y ) * size.x * size.y;
    float pa = length( cross( t.p[1] - t.p[0], t.p[2] - t.p[0] ) );
    float base = 0.5 * log2( max( ta, 1e-12 ) / max( pa, 1e-12 ) );
    return base + log2( max( coneWidth, 1e-4 ) / max( cosine, 0.1 ) );
}

// Candidate alpha test; true = the hit stands
bool PassesAlphaThreshold( Tri t, float2 bary, float coneWidth, float lodBias, float threshold )
{
    if ( ( t.material & kMatAlphaTest ) == 0u || ( t.material & kMatNoTexture ) != 0u ) return true;
    Texture2D tex = GD_HEAP_NONUNIFORM( t.material & kMatSlotMask );   // per-hit material: divergent across the wave
    float lod = max( TextureLod( t, coneWidth, 1.0 ) + lodBias, 0.0 );
    return tex.SampleLevel( smpWrap, InterpUV( t, bary ), lod ).a >= threshold;
}

// Kept as its own body so every non-water includer compiles to the same DXIL as before the threshold variant existed
bool PassesAlpha( Tri t, float2 bary, float coneWidth, float lodBias )
{
    if ( ( t.material & kMatAlphaTest ) == 0u || ( t.material & kMatNoTexture ) != 0u ) return true;
    Texture2D tex = GD_HEAP_NONUNIFORM( t.material & kMatSlotMask );   // per-hit material: divergent across the wave
    float lod = max( TextureLod( t, coneWidth, 1.0 ) + lodBias, 0.0 );
    return tex.SampleLevel( smpWrap, InterpUV( t, bary ), lod ).a >= 0.5;
}

uint CandidateMaterial( uint instanceId, uint geometry )
{
    return instanceId == kWorldInstanceId ? WorldMats[WorldGeoms[geometry].y] : Geoms[instanceId + geometry].Material;
}

// Distance to a blocker, -1 when nothing is in the way. The first accepted hit, not necessarily the nearest.
// Swaying instances are non-opaque: their rest pose next to the drawn surface would shadow it, so hits closer
// than SwayReach are skipped (RtShadows.hlsl's contact march covers that range from the real depth).
// rayFlags: RAY_FLAG_FORCE_OPAQUE at run time turns the alpha test and SwayReach off without a second trace in the
// shader (each inlined trace costs AMD's compiler roughly 80 MB of address space).
float TraceBlocker( RayDesc ray, uint mask, float coneWidth, uint rayFlags = RAY_FLAG_NONE )
{
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline( Scene, rayFlags, mask, ray );
    while ( q.Proceed() )
    {
        if ( q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE ) continue;
        if ( q.CandidateTriangleRayT() < Instances[q.CandidateInstanceIndex()].SwayReach ) continue;
        uint material = CandidateMaterial( q.CandidateInstanceID(), q.CandidateGeometryIndex() );
        bool hit = true;
        if ( ( material & kMatAlphaTest ) != 0u && ( material & kMatNoTexture ) == 0u )
        {
            Tri t = FetchTri( q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex() );
            hit = PassesAlpha( t, q.CandidateTriangleBarycentrics(), coneWidth, 0.0 );
        }
        if ( hit ) q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : -1.0;
}

// 1 = nothing in the way. Alpha-tested candidates are resolved against their diffuse alpha unless alphaTest is off;
// coneWidth picks the alpha mip.
float TraceVisibility( RayDesc ray, uint mask, bool alphaTest, float coneWidth )
{
    [branch] if ( !alphaTest )
    {
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
        q.TraceRayInline( Scene, RAY_FLAG_NONE, mask, ray );
        q.Proceed();
        return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 0.0 : 1.0;
    }
    return TraceBlocker( ray, mask, coneWidth ) < 0.0 ? 1.0 : 0.0;
}

#ifdef RT_SCENE_HEAP_BASE
#undef Scene
#undef Geoms
#undef Instances
#undef WorldGeoms
#undef WorldMats
#undef WorldVB
#undef WorldIB
#undef VobVB
#undef VobIB
#undef AttachVB
#undef AttachIB
#undef SkinPosUv
#undef SkelIB
#undef smpWrap
#endif

#endif // D3D12_RTSCENE_HLSL
