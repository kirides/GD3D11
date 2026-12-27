// GPU-driven world mesh (D3D12GpuWorld): per view, cull every world mesh and its ~128-triangle clusters and
// write the view's ExecuteIndirect lists (WorldDrawCommand, opaque and alpha-tested, GPU-counted). A run of
// contiguous visible clusters becomes one command, so hidden clusters drop out without multiplying draws.
// The main view can run in two phases (CULLING_PLAN.md): early draws what was visible last frame, late tests the
// rest against the Hi-Z of that depth and records this frame's visibility.

#include "include/HiZTest.hlsl"

struct WorldSection
{
    float3 Min;
    int    GridX;
    float3 Max;
    int    GridY;
};

struct WorldMesh
{
    uint   ClusterFirst;
    uint   ClusterCount;
    uint   MaterialIndex;
    uint   FlagsSection;    // WORLD_MESH_* in the low byte, the section index above
    float3 Min;
    float3 Max;
};
#define WORLD_MESH_MAIN    1u   // drawn by the main view
#define WORLD_MESH_CASTER  2u   // drawn by the shadow cascades
#define WORLD_MESH_POINT   4u   // drawn into point-light cubes (everything but water)

struct WorldCluster
{
    float3 Min;
    uint   IndexStart;      // absolute, into the wrapped world index buffer
    float3 Max;
    uint   IndexCount;
};

// Normal cone (meshopt's): the cluster faces away when dot(normalize(Apex - eye), Axis) >= Cutoff. Cutoff 2 = none.
struct ClusterCone
{
    float3 Apex;
    float  Cutoff;
    float3 Axis;
    float  Pad;
};

struct WorldMaterial
{
    uint  Normal;           // 0xFFFFFFFF = none
    uint  Orm;
    uint  Diffuse;
    float NormalStrength;
    uint  Flags;            // WORLD_MATERIAL_*
    uint3 _pad;
};
#define WORLD_MATERIAL_ALPHA  1u
#define WORLD_MATERIAL_READY  2u   // its texture is resident (or it has none)

// b0 WorldCullCB, pushed (include/RootLayout_Passes.hlsli):
//   CullViewProj       world -> D3D clip space (x,y in [-w,w], z in [0,w])
//   SectionRadiusSq    main view: sections farther than this are skipped; 0 = no limit
//   ViewFlags          VIEW_*
//   OpaqueCapacity     commands in the opaque list, which starts at command 0
//   AlphaCapacity      commands in the alpha list, which starts at command OpaqueCapacity
//   WetNormalSlot      rain normal for materials without one; 0xFFFFFFFF = dry
//   CamSectionX/Y, SectionGridRadius   VIEW_GRID_RADIUS: the camera's section and the radius in sections
#define CULLWORLD_FIELDS_CB( F, S ) F( S, float4x4, CullViewProj ) F( S, float3, CamPos ) F( S, float, SectionRadiusSq ) \
    F( S, uint, MeshCount ) F( S, uint, ViewFlags ) F( S, uint, OpaqueCapacity ) F( S, uint, AlphaCapacity ) \
    F( S, uint, WetNormalSlot ) F( S, float, WetNormalStrength ) F( S, uint, DefaultOrm ) F( S, uint, MaterialCount ) \
    F( S, int, CamSectionX ) F( S, int, CamSectionY ) F( S, int, SectionGridRadius )
#include "include/RootLayout_Passes.hlsli"
GD_SLOT_CBUFFER( CULLWORLD, CB, WorldCullCB )
#define VIEW_MAIN         1u   // WORLD_MESH_MAIN meshes with full materials, else casters with diffuse only
#define VIEW_NO_FRUSTUM   2u
#define VIEW_FEEDBACK     4u   // mark the materials of drawn meshes in MaterialSeen
#define VIEW_GRID_RADIUS  8u   // section radius in grid cells instead of SectionRadiusSq
#define VIEW_SPHERE      16u   // boxes are tested against the sphere CamPos / SectionRadiusSq, not CullViewProj
#define VIEW_CUBE        32u   // point-light cube: WORLD_MESH_POINT meshes, PointShadowCasterCommand records
#define VIEW_EARLY       64u   // main view, phase 1: only clusters visible last frame
#define VIEW_LATE       128u   // main view, phase 2: the rest, Hi-Z tested; writes the history
#define VIEW_COMPACT    256u   // cascade: each mesh's surviving triangles are compacted into CompactIndices

cbuffer WorldCullExtCB : register( b1 )
{
    float4x4 ExtViewProj;       // VIEW_LATE: the Hi-Z's reversed-Z view-proj. VIEW_COMPACT: the cascade's render view-proj
    uint     HiZIndex;
    uint     HiZWidth;          // VIEW_COMPACT: the shadow map size
    uint     HiZHeight;
    uint     HiZMipCount;
    float3   ConeEye;
    uint     ExtFlags;          // EXT_*
    float4   ReceiverEdge[2];   // VIEW_COMPACT: dot( ndc.xy, xy ) + z < 0 shadows nothing in view; 0 = unused
};
#define EXT_CONES  1u           // reject clusters whose normal cone faces away from ConeEye

StructuredBuffer<WorldSection>  Sections     : register( t0 );
StructuredBuffer<WorldMesh>     Meshes       : register( t1 );
StructuredBuffer<WorldCluster>  Clusters     : register( t2 );
StructuredBuffer<WorldMaterial> Materials    : register( t3 );
RWByteAddressBuffer             Args         : register( u0 );   // WorldDrawCommand x (OpaqueCapacity + AlphaCapacity)
RWByteAddressBuffer             ArgCount     : register( u1 );   // [0] opaque, [4] alpha
// Main view: one seen flag per material. Cube view: the bake report, { count, material indices } of the casters
// left out because their texture is not resident (D3D12PointShadows re-bakes the light once they are).
RWByteAddressBuffer             Feedback     : register( u2 );
StructuredBuffer<ClusterCone>   Cones        : register( t4 );
RWByteAddressBuffer             History      : register( u3 );   // one uint per cluster: visible in the last late phase
ByteAddressBuffer               WorldIndices : register( t5 );   // the wrapped world IB (R32, absolute vertex indices)
ByteAddressBuffer               WorldVertices: register( t6 );   // the world VB, ExVertexStructGPU (position at 0)
RWByteAddressBuffer             CompactIndices : register( u4 ); // VIEW_COMPACT: this view's index buffer

#define WORLD_DRAW_COMMAND_STRIDE 40u
#define CUBE_COMMAND_STRIDE 32u       // D3D12PointShadows' PointShadowCasterCommand: b1 diffuse, { VertexBase, InstanceBase } (unused here), DrawIndexed
#define WORLDCULL_GROUP_SIZE 64
#define MAX_CLUSTER_WORDS 64        // 2048 clusters per mesh; the rest join the last run unculled
#define REPORT_CAPACITY 62u         // D3D12PointShadows::kReportCapacity
#define REPORT_OVERFLOW_WORD 63u    // non-zero: a list overflowed, casters were dropped

bool IsBoxVisible( float3 mn, float3 mx )
{
    if ( ViewFlags & VIEW_NO_FRUSTUM ) return true;
    if ( ViewFlags & VIEW_SPHERE )
    {
        const float3 d = CamPos - clamp( CamPos, mn, mx );
        return dot( d, d ) < SectionRadiusSq;
    }
    bool outNegX = true, outPosX = true, outNegY = true, outPosY = true, outNear = true, outFar = true;
    [unroll]
    for ( uint c = 0; c < 8; ++c )
    {
        const float3 corner = float3( ( c & 1 ) ? mx.x : mn.x, ( c & 2 ) ? mx.y : mn.y, ( c & 4 ) ? mx.z : mn.z );
        const float4 p = mul( float4( corner, 1.0 ), CullViewProj );
        outNegX = outNegX && ( p.x < -p.w );
        outPosX = outPosX && ( p.x >  p.w );
        outNegY = outNegY && ( p.y < -p.w );
        outPosY = outPosY && ( p.y >  p.w );
        outNear = outNear && ( p.z <  0.0 );
        outFar  = outFar  && ( p.z >  p.w );
    }
    return !( outNegX || outPosX || outNegY || outPosY || outNear || outFar );
}

bool IsSectionInRange( uint sectionIndex )
{
    const WorldSection s = Sections[sectionIndex];
    if ( ViewFlags & VIEW_GRID_RADIUS )
        return abs( s.GridX - CamSectionX ) < SectionGridRadius && abs( s.GridY - CamSectionY ) < SectionGridRadius;
    if ( SectionRadiusSq <= 0.0 ) return true;
    const float3 d = CamPos - clamp( CamPos, s.Min, s.Max );
    return dot( d, d ) < SectionRadiusSq;
}

void EmitCommand( WorldMaterial mat, uint startIndex, uint indexCount )
{
    const bool alpha = ( mat.Flags & WORLD_MATERIAL_ALPHA ) != 0u;
    uint slot;
    ArgCount.InterlockedAdd( alpha ? 4u : 0u, 1u, slot );
    ArgCount.InterlockedAdd( 8u, indexCount );   // stats: indices this view drew
    if ( slot >= ( alpha ? AlphaCapacity : OpaqueCapacity ) )   // the draw clamps the count to capacity
    {
        if ( ViewFlags & VIEW_CUBE ) Feedback.Store( REPORT_OVERFLOW_WORD * 4u, 1u );   // a cached bake lost casters
        return;
    }
    if ( ViewFlags & VIEW_CUBE )
    {
        // One instance per cube face, routed by the cube VS. StartInstanceLocation = the command's own index: the
        // CUBE_CMD_STREAM pipelines fetch the command as their per-draw stream (PointShadow.hlsl).
        const uint cubeIndex = ( alpha ? OpaqueCapacity : 0u ) + slot;
        const uint cubeAt = cubeIndex * CUBE_COMMAND_STRIDE;
        Args.Store4( cubeAt,      uint4( mat.Diffuse, 0u, 0u, indexCount ) );
        Args.Store4( cubeAt + 16, uint4( 6u, startIndex, 0u, cubeIndex ) );
        return;
    }

    uint normal= 0xFFFFFFFFu, orm = DefaultOrm;
    float strength = 0.0;
    if ( ViewFlags & VIEW_MAIN )
    {
        normal = mat.Normal;
        orm = mat.Orm;
        strength = mat.NormalStrength;
        if ( normal == 0xFFFFFFFFu && WetNormalSlot != 0xFFFFFFFFu )
        {
            normal = WetNormalSlot;
            strength = WetNormalStrength;
        }
    }
    const uint index = ( alpha ? OpaqueCapacity : 0u ) + slot;
    const uint at = index * WORLD_DRAW_COMMAND_STRIDE;
    // b6 x5 (the 5th the visibility-buffer draw key, kVisKindWorldGpu), then the draw.
    Args.Store4( at,      uint4( normal, orm, mat.Diffuse, asuint( strength ) ) );
    const uint visKind = ( ViewFlags & VIEW_LATE ) ? 8u : 2u;   // kVisKindWorldGpuLate / kVisKindWorldGpu
    Args.Store( at + 16,  ( ViewFlags & VIEW_MAIN ) ? ( ( visKind << 28 ) | index ) : 0u );
    Args.Store4( at + 20, uint4( indexCount, 1u, startIndex, 0u ) );
    // StartInstanceLocation = the command's own index: the WORLD_CMD_STREAM pipelines fetch this command as their
    // per-instance stream (include/WorldCmdStream.hlsl). The constant-driven pipelines read no instance data.
    Args.Store( at + 36, index );
}

void ReportMissing( uint materialIndex )
{
    uint at;
    Feedback.InterlockedAdd( 0, 1u, at );
    if ( at < REPORT_CAPACITY ) Feedback.Store( 4u + at * 4u, materialIndex );
}

groupshared uint gVisible[MAX_CLUSTER_WORDS];

bool IsConeBackfacing( ClusterCone cone )
{
    return cone.Cutoff <= 1.0 && dot( normalize( cone.Apex - ConeEye ), cone.Axis ) >= cone.Cutoff;
}

// Cascades cull front faces: a cluster whose whole normal cone points at the light draws nothing.
bool IsConeTowardLight( ClusterCone cone )
{
    const float3 toLight = -normalize( float3( CullViewProj[0][2], CullViewProj[1][2], CullViewProj[2][2] ) );
    return cone.Cutoff <= 1.0 && dot( cone.Axis, toLight ) >= cone.Cutoff + 0.001;
}

// VIEW_COMPACT: false when nothing the camera sees lies along the light behind this box.
bool ReachesReceivers( float3 mn, float3 mx )
{
    const float2 p = mul( float4( ( mn + mx ) * 0.5, 1.0 ), ExtViewProj ).xy;
    const float3 h = ( mx - mn ) * 0.5;
    [unroll]
    for ( uint k = 0; k < 2; ++k )
    {
        const float2 n = ReceiverEdge[k].xy;
        const float3 a = abs( float3( dot( ExtViewProj[0].xy, n ), dot( ExtViewProj[1].xy, n ), dot( ExtViewProj[2].xy, n ) ) );
        if ( dot( p, n ) + ReceiverEdge[k].z + dot( h, a ) < 0.0 ) return false;
    }
    return true;
}

// The cluster test for this view and phase. Late also records whether the cluster is visible this frame.
bool CullCluster( uint clusterIndex, WorldCluster c, bool still )
{
    bool visible = IsBoxVisible( c.Min, c.Max );
    if ( visible && still ) visible = !IsConeTowardLight( Cones[clusterIndex] ) && ReachesReceivers( c.Min, c.Max );
    if ( visible && ( ExtFlags & EXT_CONES ) ) visible = !IsConeBackfacing( Cones[clusterIndex] );
    if ( ViewFlags & VIEW_EARLY ) return visible && History.Load( clusterIndex * 4u ) != 0u;
    if ( !( ViewFlags & VIEW_LATE ) ) return visible;
    if ( visible && HiZMipCount > 0u )
        visible = !HiZBoxOccluded( c.Min, c.Max, ExtViewProj, HiZIndex, uint2( HiZWidth, HiZHeight ), HiZMipCount );
    const bool drawnEarly = History.Load( clusterIndex * 4u ) != 0u;
    History.Store( clusterIndex * 4u, visible ? 1u : 0u );
    return visible && !drawnEarly;
}

bool IsClusterVisible( uint i )
{
    return ( gVisible[i >> 5] >> ( i & 31u ) ) & 1u;
}

#define WORLD_VERTEX_STRIDE 36u   // ExVertexStructGPU

// Orthographic cascade, depth clip off: a triangle is drawn unless it is outside one side of the slice, has no
// area, faces the light (the casters cull front faces), shadows nothing in view, or its bounds hold no texel centre
// (with a little slack, so rounding never drops a covered texel).
bool IsTriangleDrawn( uint3 idx, bool still )
{
    float2 p[3];
    [unroll]
    for ( uint k = 0; k < 3; ++k )
        p[k] = mul( float4( asfloat( WorldVertices.Load3( idx[k] * WORLD_VERTEX_STRIDE ) ), 1.0 ), ExtViewProj ).xy;
    const float2 lo = min( p[0], min( p[1], p[2] ) ), hi = max( p[0], max( p[1], p[2] ) );
    if ( any( hi < -1.0 ) || any( lo > 1.0 ) ) return false;
    const float2 e1 = p[1] - p[0], e2 = p[2] - p[0];
    const float area = e1.x * e2.y - e1.y * e2.x;   // negative = clockwise = front face, which the casters cull
    if ( area == 0.0 || ( still && area < 0.0 ) ) return false;
    [unroll]
    for ( uint r = 0; still && r < 2; ++r )
    {
        const float3 e = ReceiverEdge[r].xyz;
        if ( max( dot( p[0], e.xy ), max( dot( p[1], e.xy ), dot( p[2], e.xy ) ) ) + e.z < 0.0 ) return false;
    }
    const float size = (float)HiZWidth;
    const float2 t0 = ( lo * 0.5 + 0.5 ) * size - 0.5, t1 = ( hi * 0.5 + 0.5 ) * size - 0.5;
    return all( floor( t1 + 1.0 / 64.0 ) >= ceil( t0 - 1.0 / 64.0 ) );
}

groupshared uint gCompactTotal, gCompactBase, gCompactCount;

// One command per mesh over its surviving triangles; clusters past the bitmask are taken whole. The group reserves
// room for every index of its visible clusters, then each wave walks its own clusters and appends the triangles it
// keeps, one atomic per wave-sized chunk. No group barriers in the loop: a chunk stays a contiguous run of one
// cluster's triangles in IB order, which keeps the vertex reuse, and the order between chunks does not matter for
// a depth-only caster.
void CompactMesh( WorldMesh m, WorldMaterial mat, uint gtid, uint culled, bool still )
{
    if ( gtid == 0u ) { gCompactTotal = 0u; gCompactCount = 0u; }
    GroupMemoryBarrierWithGroupSync();
    uint mine = 0u;
    for ( uint i = gtid; i < m.ClusterCount; i += WORLDCULL_GROUP_SIZE )
        if ( i >= culled || IsClusterVisible( i ) ) mine += Clusters[m.ClusterFirst + i].IndexCount;
    InterlockedAdd( gCompactTotal, mine );
    GroupMemoryBarrierWithGroupSync();
    // Every view's buffer holds the whole world IB, so the sum over meshes cannot overflow it.
    if ( gtid == 0u && gCompactTotal > 0u ) ArgCount.InterlockedAdd( 12u, gCompactTotal, gCompactBase );
    GroupMemoryBarrierWithGroupSync();
    if ( gCompactTotal == 0u ) return;
    const uint lanes = WaveGetLaneCount();
    const uint waves = ( WORLDCULL_GROUP_SIZE + lanes - 1u ) / lanes;
    const uint lane = WaveGetLaneIndex();
    for ( uint c = gtid / lanes; c < m.ClusterCount; c += waves )
    {
        if ( c < culled && !IsClusterVisible( c ) ) continue;   // wave-uniform: c is
        const WorldCluster cl = Clusters[m.ClusterFirst + c];
        for ( uint chunk = 0u; chunk * 3u < cl.IndexCount; chunk += lanes )
        {
            const uint t = chunk + lane;
            uint3 idx = uint3( 0u, 0u, 0u );
            bool keep = false;
            if ( t * 3u < cl.IndexCount )
            {
                idx = WorldIndices.Load3( ( cl.IndexStart + t * 3u ) * 4u );
                keep = IsTriangleDrawn( idx, still );
            }
            const uint kept = WaveActiveCountBits( keep );
            if ( kept == 0u ) continue;
            uint at = 0u;
            if ( WaveIsFirstLane() ) InterlockedAdd( gCompactCount, kept, at );
            at = WaveReadLaneFirst( at ) + WavePrefixCountBits( keep );
            if ( keep ) CompactIndices.Store3( ( gCompactBase + at * 3u ) * 4u, idx );
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if ( gtid == 0u && gCompactCount > 0u ) EmitCommand( mat, gCompactBase, gCompactCount * 3u );
}

// First cluster at or after `from` that is not visible, else `count`.
uint RunEnd( uint from, uint count )
{
    if ( from >= count ) return count;
    uint w = from >> 5;
    uint open = ~gVisible[w] & ( 0xFFFFFFFFu << ( from & 31u ) );
    const uint words = ( count + 31u ) >> 5;
    for ( ;; )
    {
        if ( open != 0u ) return min( w * 32u + firstbitlow( open ), count );
        if ( ++w >= words ) return count;
        open = ~gVisible[w];
    }
}

// One group per mesh. Every early-out below is uniform across the group, so the barriers stay convergent.
[numthreads(WORLDCULL_GROUP_SIZE, 1, 1)]
void CSWorldCull( uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex )
{
    const uint meshIndex = min( gid.x, MeshCount - 1u );
    const WorldMesh m = Meshes[meshIndex];
    const WorldMaterial mat = Materials[m.MaterialIndex];
    const uint wanted = ( ViewFlags & VIEW_MAIN ) ? WORLD_MESH_MAIN : ( ViewFlags & VIEW_CUBE ) ? WORLD_MESH_POINT : WORLD_MESH_CASTER;
    const bool inView = gid.x < MeshCount && ( m.FlagsSection & wanted ) != 0u
        && IsSectionInRange( m.FlagsSection >> 8 ) && IsBoxVisible( m.Min, m.Max );
    // A cube is cached, so a caster whose texture is not resident must not bake with a fallback (an alpha-tested
    // one would stay solid): leave it out and report it.
    const bool missing = inView && ( ViewFlags & VIEW_CUBE ) && !( mat.Flags & WORLD_MATERIAL_READY );
    if ( missing && gtid == 0 ) ReportMissing( m.MaterialIndex );
    const bool active = inView && !missing;
    // A cascade mesh without material effects: its vertices do not wave, so the exact caster tests hold.
    const bool still = ( ViewFlags & VIEW_COMPACT ) && ( mat.Diffuse >> 16 ) == 0u;

    const uint culled = min( m.ClusterCount, MAX_CLUSTER_WORDS * 32u );
    if ( gtid < MAX_CLUSTER_WORDS ) gVisible[gtid] = 0u;
    GroupMemoryBarrierWithGroupSync();
    if ( active )
    {
        for ( uint i = gtid; i < culled; i += WORLDCULL_GROUP_SIZE )
        {
            if ( CullCluster( m.ClusterFirst + i, Clusters[m.ClusterFirst + i], still ) ) InterlockedOr( gVisible[i >> 5], 1u << ( i & 31u ) );
        }
    }
    else if ( ( ViewFlags & VIEW_LATE ) && gid.x < MeshCount )
    {
        // Out of view: next frame's early phase must not draw it.
        for ( uint i = gtid; i < m.ClusterCount; i += WORLDCULL_GROUP_SIZE ) History.Store( ( m.ClusterFirst + i ) * 4u, 0u );
    }
    GroupMemoryBarrierWithGroupSync();
    if ( !active ) return;
    if ( ViewFlags & VIEW_COMPACT )
    {
        CompactMesh( m, mat, gtid, culled, still );
        return;
    }
    // Clusters past the bitmask are drawn unculled by the early (or only) phase.
    const bool drawTail = !( ViewFlags & VIEW_LATE );

    bool any = false;
    for ( uint i = gtid; i < culled; i += WORLDCULL_GROUP_SIZE )
    {
        if ( !IsClusterVisible( i ) || ( i > 0u && IsClusterVisible( i - 1u ) ) ) continue;   // not a run start
        any = true;
        uint end = RunEnd( i + 1u, culled );
        if ( end == culled && drawTail ) end = m.ClusterCount;   // clusters past the bitmask ride along with the last run
        const uint start = Clusters[m.ClusterFirst + i].IndexStart;
        const WorldCluster last = Clusters[m.ClusterFirst + end - 1u];
        EmitCommand( mat, start, last.IndexStart + last.IndexCount - start );
    }
    // Past the bitmask with no run reaching it: the tail draws on its own.
    if ( drawTail && gtid == 0u && m.ClusterCount > culled && !IsClusterVisible( culled - 1u ) )
    {
        any = true;
        const uint start = Clusters[m.ClusterFirst + culled].IndexStart;
        const WorldCluster last = Clusters[m.ClusterFirst + m.ClusterCount - 1u];
        EmitCommand( mat, start, last.IndexStart + last.IndexCount - start );
    }
    if ( ( ViewFlags & VIEW_FEEDBACK ) && WaveActiveAnyTrue( any ) && WaveIsFirstLane() )
        Feedback.Store( m.MaterialIndex * 4u, 1u );
}

// Zeroes a view's command counts and stats and, with VIEW_FEEDBACK, the material feedback (once per frame: not late).
[numthreads(64, 1, 1)]
void CSWorldClear( uint3 DTid : SV_DispatchThreadID )
{
    if ( DTid.x == 0u ) ArgCount.Store4( 0, uint4( 0u, 0u, 0u, 0u ) );
    if ( ( ViewFlags & VIEW_FEEDBACK ) && !( ViewFlags & VIEW_LATE ) && DTid.x < MaterialCount ) Feedback.Store( DTid.x * 4u, 0u );
}
