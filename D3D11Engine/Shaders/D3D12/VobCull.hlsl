// GPU-driven instanced-VOB culling (D3D12Cull.cpp). Replaces the CPU per-VOB frustum test: the CPU now
// only DISTANCE-culls when collecting (GothicAPI's BSP walk, RndCullContext::drawFlags.SkipVobFrustumCull),
// uploads every in-range instance, and this pass decides visibility on the GPU.
//
//   CSCull      : per instance, frustum-test its world AABB and Hi-Z-occlusion-test it against the WORLD-MESH
//                 depth prepass, then COMPACT the survivors into the front of that visual's instance range.
//   CSPatchArgs : per ExecuteIndirect command, overwrite DrawIndexedInstanced::InstanceCount with the
//                 surviving count for that command's visual (0 == the whole visual was culled).
//
// Both the depth prepass and the lit color pass ExecuteIndirect over the same patched argument buffer, so one
// cull serves both. The CSM cascades cull only the GPU scene's static casters here (VOB_SHADOW); their other
// casters keep the CPU cull and draw from the uncompacted per-frame instance ring.
//
// Everything is bound through root descriptors / root constants (no descriptor tables); the Hi-Z pyramid is
// the one texture and it comes in bindlessly (SM6.6 ResourceDescriptorHeap) as a full-mip-chain SRV.

#include "include/HiZTest.hlsl"
#include "../include/PackedSize.h"

// Root constants (include/RootLayout_Passes.hlsli). On Vulkan VobCullCB (CullVob) and SceneArgsCB (CullSceneArgs)
// are pushed and VobPatchCB (CullPatch, once per frame) stays a uniform buffer. A module has one push block: the
// CullSceneArgs entry points (CSClearCounts, CSBuild*Args) compile with VOBCULL_SCENE_ARGS, which switches the
// CullVob layout off; the others switch CullSceneArgs off.
//   VobCullCB: CullViewProj = the reversed-Z ViewProj the VOB passes use; HiZIndex = SRV heap slot of the Hi-Z
//   pyramid (full mip chain), HiZSize its mip 0 (half the render resolution, PackSize); EnableOcclusion 0 = frustum
//   only (debug toggle / no Hi-Z). CullCamPosWS @80. OutputOffset @92: added to InstanceBase for the output
//   element, 0 for the ring. LodDistance @100, 0 = no LOD split (bucketing is per INSTANCE: Gothic reuses a
//   few hundred visuals map-wide, so a per-visual decision would let one nearby barrel force full detail on every
//   barrel in the world). MinMeshSize @104: GPU scene casters skip visuals with a smaller bbox diagonal.
//   Indoor/Outdoor/SmallRadius @108..116: GPU scene draw distances (pivot to camera). FocusSlot @120: GPU scene
//   table index of the focused vob, 0xFFFFFFFF = none. MobRadius @124: GPU scene MOB snapshots, 0 = none.
//   -> 128 B == 32 root constants, Vulkan's guaranteed push size.
#define CULLVOB_FIELDS_CB( F, S ) F( S, float4x4, CullViewProj ) F( S, uint, VisualCount ) \
    F( S, uint, HiZIndex ) F( S, uint, HiZSize ) F( S, uint, HiZMipCount ) \
    F( S, float3, CullCamPosWS ) F( S, uint, OutputOffset ) \
    F( S, uint, EnableOcclusion ) F( S, float, LodDistance ) F( S, float, MinMeshSize ) F( S, float, IndoorRadius ) \
    F( S, float, OutdoorRadius ) F( S, float, SmallRadius ) F( S, uint, FocusSlot ) F( S, float, MobRadius )
//   SceneArgsCB: Opaque/AlphaCapacity = commands in the opaque list (from command 0) / the alpha list (from
//   OpaqueCapacity); SceneOutputOffset = the cull's OutputOffset; UseLodIndices: casters draw the LOD range (outer
//   cascades); FillCounter / InstanceCapacity: cube commands, CSCullSphere's fill counter in SceneCounts / the
//   view's instance region.
#define CULLSCENE_FIELDS_CB( F, S ) F( S, uint, TemplateCount ) F( S, uint, OpaqueCapacity ) \
    F( S, uint, AlphaCapacity ) F( S, uint, SceneOutputOffset ) F( S, uint, UseLodIndices ) \
    F( S, uint, FillCounter ) F( S, uint, InstanceCapacity )
#ifdef VOBCULL_SCENE_ARGS
#define GD_INACTIVE_CULLVOB GD_PROBE
#else
#define GD_INACTIVE_CULLSCENE GD_PROBE
#endif
#include "include/RootLayout_Passes.hlsli"

// Mirrors D3D12GraphicsEngine::VobCullVisual (32 B) — one record per visible VISUAL, describing where its
// instances live in the ring and the LOCAL-space bounding box shared by all of them.
struct VobCullVisual
{
    float3 BBoxMin;
    uint   InstanceBase;    // first instance index into the instance buffer (ring offset / sizeof(instance))
    float3 BBoxMax;
    uint   InstanceCount;
    // 0 = keep every instance in the near run. 1 = split at LodDistance (far run draws the simplified LOD
    // indices). Commands are emitted per sub-mesh, so splitting a visual whose far bucket has no command
    // strands those instances and they vanish from the main view — which is why the CPU only raises this
    // once it has emitted the far commands.
    uint   SplitMode;
    uint   SceneFlags;      // GPU scene: SCENE_VISUAL_*; 0 for ring records
};
#define SCENE_VISUAL_SMALL  1u   // outdoor instances use SmallRadius instead of OutdoorRadius
#define SCENE_VISUAL_MOB    2u   // a leaf MOB's node mesh: MobRadius
#define SCENE_VISUAL_HELPER 4u   // Spacer helper visual: never a shadow caster
#define VOB_SPLIT_NONE  0u
#define VOB_SPLIT_LOD   1u

// Mirrors ConstantBufferStructs.h's VobInstanceInfo (144 B) — the per-instance VERTEX stream, read here as a
// structured buffer instead. World/PrevWorld are stored ROW-major and consumed as `mul( float4(p,1), world )`
// in Vob.hlsl's VS, so the four float4s below are the matrix ROWS (see BuildWorldMatrix).
struct VobInstanceGpu
{
    float4 World0, World1, World2;      // VobInstanceInfo::world — the (0,0,0,1) row dropped
    uint   Color;
    float  WindStrength;
    float  CanBeAffectedByPlayer;
    uint   GPSlot;
#if !VOB_NO_MOTION
    float4 PrevWorld0, PrevWorld1, PrevWorld2;   // last — the no-motion upload stops before it
#endif
};

// GPU scene (D3D12GpuScene): the persistent table holds static instances without a previous transform, and
// flags in GPSlot that only the cull reads.
struct SceneInstanceGpu
{
    float4 World0, World1, World2;
    uint   Color;
    float  WindStrength;
    float  CanBeAffectedByPlayer;
    uint   GPSlot;
};
#define SCENE_GPSLOT_FOCUS   0x80000000u   // Vob.hlsl's focus highlight
#define SCENE_GPSLOT_HIDDEN  0x20000000u   // not drawn (hidden, or handed to the CPU path)
#define SCENE_GPSLOT_INDOOR  0x10000000u   // IndoorRadius instead of the visual's DrawRadius

//--------------------------------------------------------------------------------------
// Pass 1 — cull + compact
//--------------------------------------------------------------------------------------
GD_SLOT_CBUFFER( CULLVOB, CB, VobCullCB )                              // -> 128 B == 32 root constants
#if VOB_SHADOW
// The cascade's receiver edges (D3D12ShadowMap::ReceiverEdges) ride in the fields only the main view reads.
#define RECEIVER_EDGE0 float3( asfloat( HiZIndex ), asfloat( HiZSize ), asfloat( HiZMipCount ) )
#define RECEIVER_EDGE1 float3( asfloat( EnableOcclusion ), LodDistance, IndoorRadius )
#endif

StructuredBuffer<VobCullVisual>    Visuals       : register( t0 );
#if VOB_SCENE
StructuredBuffer<SceneInstanceGpu> InInstances   : register( t1 );
#else
StructuredBuffer<VobInstanceGpu>   InInstances   : register( t1 );
#endif
RWStructuredBuffer<VobInstanceGpu> OutInstances  : register( u0 );
RWStructuredBuffer<uint>           VisibleCounts : register( u1 );

float3x4 BuildWorldMatrix( VobInstanceGpu inst )
{
    // The rows are the matrix, as in Vob.hlsl's row_major iworld input.
    return float3x4( inst.World0, inst.World1, inst.World2 );
}

#if VOB_SCENE
// The draw instance for a table entry: no motion of its own, so the previous transform is the current one.
VobInstanceGpu ExpandSceneInstance( SceneInstanceGpu s, uint tableIndex )
{
    VobInstanceGpu o;
    o.World0 = s.World0; o.World1 = s.World1; o.World2 = s.World2;
    o.Color = s.Color;
    o.WindStrength = s.WindStrength;
    o.CanBeAffectedByPlayer = s.CanBeAffectedByPlayer;
    o.GPSlot = ( s.GPSlot & ~SCENE_GPSLOT_FOCUS ) | ( tableIndex == FocusSlot ? SCENE_GPSLOT_FOCUS : 0u );
#if !VOB_NO_MOTION
    o.PrevWorld0 = s.World0; o.PrevWorld1 = s.World1; o.PrevWorld2 = s.World2;
#endif
    return o;
}

// The draw-distance and hidden tests the CPU leaf walk used to make.
bool IsSceneInstanceInRange( VobCullVisual v, SceneInstanceGpu s )
{
    if ( s.GPSlot & SCENE_GPSLOT_HIDDEN ) return false;
#if VOB_SHADOW
    // The cascades' walk: no indoor casters, none smaller than a few of this cascade's texels.
    if ( ( s.GPSlot & SCENE_GPSLOT_INDOOR ) || ( v.SceneFlags & SCENE_VISUAL_HELPER ) ) return false;
    if ( length( v.BBoxMax - v.BBoxMin ) < MinMeshSize ) return false;
#endif
    const float radius = ( v.SceneFlags & SCENE_VISUAL_MOB ) ? MobRadius
        : ( s.GPSlot & SCENE_GPSLOT_INDOOR ) ? IndoorRadius
        : ( v.SceneFlags & SCENE_VISUAL_SMALL ) ? SmallRadius : OutdoorRadius;
    const float3 pivot = float3( s.World0.w, s.World1.w, s.World2.w );
    return distance( pivot, CullCamPosWS ) < radius;
}
#endif

#if VOB_SHADOW
// Shadow cascade: CullViewProj maps the cascade's cull box (Frustum::BuildOrthographic) onto x,y in [-1,1],
// z in [0,1], with w = 1. No occlusion test, the casters may sit outside the player's view.
bool IsInstanceVisible( VobCullVisual v, VobInstanceGpu inst )
{
    if ( any( v.BBoxMin > v.BBoxMax ) )
        return true;

    const float3x4 world = BuildWorldMatrix( inst );
    bool outNegX = true, outPosX = true, outNegY = true, outPosY = true, outNear = true, outFar = true;
    bool outEdge0 = true, outEdge1 = true;   // beyond a receiver edge its shadow never enters the view
    // The furthest wind and hero push move a vertex (Wind.hlsl; SwayReach in D3D12RayTracing.cpp)
    const float sway = max( inst.WindStrength, 0.0 ) * 16.0 * 1.4 + ( inst.CanBeAffectedByPlayer > 0.0 ? 38.0 : 0.0 );
    const float3 boxMin = v.BBoxMin - sway, boxMax = v.BBoxMax + sway;
    [unroll]
    for ( uint c = 0; c < 8; ++c )
    {
        float3 corner = float3(
            ( c & 1 ) ? boxMax.x : boxMin.x,
            ( c & 2 ) ? boxMax.y : boxMin.y,
            ( c & 4 ) ? boxMax.z : boxMin.z );
        const float3 p = mul( float4( mul( world, float4( corner, 1.0 ) ), 1.0 ), CullViewProj ).xyz;
        outNegX = outNegX && ( p.x < -1.0 );
        outPosX = outPosX && ( p.x >  1.0 );
        outNegY = outNegY && ( p.y < -1.0 );
        outPosY = outPosY && ( p.y >  1.0 );
        outNear = outNear && ( p.z <  0.0 );
        outFar  = outFar  && ( p.z >  1.0 );
        outEdge0 = outEdge0 && ( dot( p.xy, RECEIVER_EDGE0.xy ) + RECEIVER_EDGE0.z < 0.0 );
        outEdge1 = outEdge1 && ( dot( p.xy, RECEIVER_EDGE1.xy ) + RECEIVER_EDGE1.z < 0.0 );
    }
    return !( outNegX || outPosX || outNegY || outPosY || outNear || outFar || outEdge0 || outEdge1 );
}
#else
bool IsInstanceVisible( VobCullVisual v, VobInstanceGpu inst )
{
    // A degenerate/uninitialised visual box would collapse to a point and get culled at almost any angle;
    // treat it as always visible rather than risk making geometry disappear.
    if ( any( v.BBoxMin > v.BBoxMax ) )
        return true;

    const float3x4 world = BuildWorldMatrix( inst );

    // Frustum reject: a box is outside only when ALL EIGHT corners fall outside the SAME clip plane. (Testing
    // per-plane like this can keep a box that is outside the frustum but not outside any single plane — that
    // is fine, it only ever under-culls.) Reversed-Z with an infinite far plane: the visible range is
    // 0 <= z <= w, so there is no far-plane rejection at all, only the near plane (z > w).
    bool outNegX = true, outPosX = true, outNegY = true, outPosY = true, outNear = true;

    // Screen-space extent + the closest depth over the box, for the Hi-Z test.
    float2 uvMin =  float2( 1e30, 1e30 );
    float2 uvMax = -float2( 1e30, 1e30 );
    float  closestDepth = 0.0;      // reversed-Z: bigger == closer, 0 == infinitely far
    bool   allInFront = true;       // every corner strictly in front of the eye (w > 0)

    [unroll]
    for ( uint c = 0; c < 8; ++c )
    {
        float3 corner = float3(
            ( c & 1 ) ? v.BBoxMax.x : v.BBoxMin.x,
            ( c & 2 ) ? v.BBoxMax.y : v.BBoxMin.y,
            ( c & 4 ) ? v.BBoxMax.z : v.BBoxMin.z );

        float4 clip = mul( float4( mul( world, float4( corner, 1.0 ) ), 1.0 ), CullViewProj );

        outNegX = outNegX && ( clip.x < -clip.w );
        outPosX = outPosX && ( clip.x >  clip.w );
        outNegY = outNegY && ( clip.y < -clip.w );
        outPosY = outPosY && ( clip.y >  clip.w );
        outNear = outNear && ( clip.z >  clip.w );

        if ( clip.w > 1e-4 )
        {
            float3 ndc = clip.xyz / clip.w;
            float2 uv  = ndc.xy * float2( 0.5, -0.5 ) + 0.5;
            uvMin = min( uvMin, uv );
            uvMax = max( uvMax, uv );
            closestDepth = max( closestDepth, ndc.z );
        }
        else
        {
            allInFront = false;
        }
    }

    if ( outNegX || outPosX || outNegY || outPosY || outNear )
        return false;

    // Occlusion test. Skipped when the box straddles the eye plane (its screen-space extent is then unbounded
    // and the projected rect meaningless) — a box that close is almost certainly visible anyway.
    if ( EnableOcclusion == 0 || HiZMipCount == 0 || !allInFront )
        return true;

    return !HiZRectOccluded( uvMin, uvMax, closestDepth, HiZIndex, UnpackSize( HiZSize ), HiZMipCount );
}
#endif

// One thread group per VISUAL: the group owns that visual's whole instance range, so the compaction counters
// can live in groupshared memory and only the final counts need a buffer write (no global atomics at all).
#define VOBCULL_GROUP_SIZE 64
// Near packs FORWARD from InstanceBase, far packs BACKWARD from the end. Packing far backward is what keeps
// this single-pass: head-to-tail would need the near total before placing the first far instance. Every
// visible instance lands in exactly one run, so near + far <= InstanceCount and they cannot collide.
groupshared uint gNearInGroup;
groupshared uint gFarInGroup;

[numthreads(VOBCULL_GROUP_SIZE, 1, 1)]
void CSCull( uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex )
{
    const uint visualIdx = gid.x;   // uniform across the group -> the barriers below are never divergent

    if ( gtid == 0 )
    {
        gNearInGroup = 0;
        gFarInGroup  = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    if ( visualIdx < VisualCount )
    {
        VobCullVisual v = Visuals[visualIdx];
        for ( uint i = gtid; i < v.InstanceCount; i += VOBCULL_GROUP_SIZE )
        {
#if VOB_SCENE
            const SceneInstanceGpu sceneInst = InInstances[v.InstanceBase + i];
            VobInstanceGpu inst = ExpandSceneInstance( sceneInst, v.InstanceBase + i );
            const bool inRange = IsSceneInstanceInRange( v, sceneInst );
#else
            VobInstanceGpu inst = InInstances[v.InstanceBase + i];
            const bool inRange = true;
#endif

            // NOTE: no early-out/continue on visibility -- every lane must reach the wave ops below with the
            // same activity mask, so an invisible instance falls through with both predicates false instead
            // of exiting the loop.
            bool isFar = false;
            const bool visible = inRange && IsInstanceVisible( v, inst );
            if ( visible )
            {
                // Bbox centre, not the origin: Gothic vob pivots are often off the mesh entirely (a door's
                // hinge, a banner's mount point).
                const float3 centreLocal = ( v.BBoxMin + v.BBoxMax ) * 0.5;
                const float3 centreWorld = mul( BuildWorldMatrix( inst ), float4( centreLocal, 1.0 ) );
                const float  dist  = distance(centreWorld, CullCamPosWS);
#if VOB_SHADOW
                const float  splitDist = 0.0;   // casters never split
#else
                const float  splitDist = ( v.SplitMode == VOB_SPLIT_LOD ) ? LodDistance : 0.0;
#endif
                isFar = ( splitDist > 0.0 ) && ( dist > splitDist );
            }
            const bool isNear = visible && !isFar;
            const bool isFarVisible = visible && isFar;

            // One LDS atomic per wave instead of one per surviving instance: the wave reserves its whole run
            // and each lane takes its slot from the prefix popcount. Wave-size agnostic (no ballot-word
            // assumptions) -- mirrors LightCull.hlsl's Phase 1 compaction.
            const uint nearHits = WaveActiveCountBits( isNear );
            if ( nearHits != 0 )
            {
                uint nearBase = 0;
                if ( WaveIsFirstLane() ) InterlockedAdd( gNearInGroup, nearHits, nearBase );
                nearBase = WaveReadLaneFirst( nearBase );
                if ( isNear ) OutInstances[OutputOffset + v.InstanceBase + nearBase + WavePrefixCountBits( isNear )] = inst;
            }

            const uint farHits = WaveActiveCountBits( isFarVisible );
            if ( farHits != 0 )
            {
                uint farBase = 0;
                if ( WaveIsFirstLane() ) InterlockedAdd( gFarInGroup, farHits, farBase );
                farBase = WaveReadLaneFirst( farBase );
                if ( isFarVisible )
                    OutInstances[OutputOffset + v.InstanceBase + v.InstanceCount - 1 - ( farBase + WavePrefixCountBits( isFarVisible ) )] = inst;
            }
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if ( gtid == 0 && visualIdx < VisualCount )
    {
        VisibleCounts[visualIdx * 2u] = gNearInGroup;   // CSPatchArgs indexes (visualIdx * 2 + bucket)
        VisibleCounts[visualIdx * 2u + 1u] = gFarInGroup;
    }
}

#if VOB_SCENE
//--------------------------------------------------------------------------------------
// GPU scene, point-light bake: the table's static casters inside one light's sphere
//--------------------------------------------------------------------------------------
// A sphere keeps a few dozen of the table's instances, so they pack tightly into this view's region instead of
// keeping their table positions. Per visual VisibleCounts holds { count, first element }; the region's fill
// counter sits behind the visuals at VisibleCounts[VisualCount * 2]. CullCamPosWS is the light, OutdoorRadius
// its reach, MinMeshSize the caster size per unit of distance, OutputOffset the region and HiZIndex its size.
#define SphereCapacity HiZIndex

// CollectStaticCastersInSphere's test, on the instance's world box.
bool IsInSphere( VobCullVisual v, SceneInstanceGpu s )
{
    if ( ( s.GPSlot & SCENE_GPSLOT_HIDDEN ) || ( v.SceneFlags & SCENE_VISUAL_HELPER ) || any( v.BBoxMin > v.BBoxMax ) ) return false;
    const float3x4 world = float3x4( s.World0, s.World1, s.World2 );
    const float3 centre = mul( world, float4( ( v.BBoxMin + v.BBoxMax ) * 0.5, 1.0 ) );
    const float3 halfExtent = mul( abs( (float3x3)world ), ( v.BBoxMax - v.BBoxMin ) * 0.5 );
    const float3 d = clamp( CullCamPosWS, centre - halfExtent, centre + halfExtent ) - CullCamPosWS;
    const float distSq = dot( d, d );
    if ( distSq >= OutdoorRadius * OutdoorRadius ) return false;
    const float3 diagonal = halfExtent * 2.0;
    return dot( diagonal, diagonal ) >= distSq * MinMeshSize * MinMeshSize;
}

groupshared uint gSphereCount;
groupshared uint gSphereBase;
groupshared uint gSphereCursor;

[numthreads(VOBCULL_GROUP_SIZE, 1, 1)]
void CSCullSphere( uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex )
{
    const uint visualIdx = gid.x;
    const VobCullVisual v = Visuals[min( visualIdx, VisualCount - 1u )];
    const uint instances = visualIdx < VisualCount ? v.InstanceCount : 0u;
    if ( gtid == 0 ) { gSphereCount = 0; gSphereCursor = 0; }
    GroupMemoryBarrierWithGroupSync();

    // Count, reserve one run in the region, then write: the run must be contiguous for one draw per sub-mesh.
    for ( uint i = gtid; i < instances; i += VOBCULL_GROUP_SIZE )
    {
        const bool inside = IsInSphere( v, InInstances[v.InstanceBase + i] );
        const uint hits = WaveActiveCountBits( inside );
        if ( hits != 0 && WaveIsFirstLane() ) InterlockedAdd( gSphereCount, hits );
    }
    GroupMemoryBarrierWithGroupSync();
    if ( gtid == 0 )
    {
        uint count = gSphereCount, base = 0;
        if ( count != 0 ) InterlockedAdd( VisibleCounts[VisualCount * 2u], count, base );
        count = base < SphereCapacity ? min( count, SphereCapacity - base ) : 0u;   // full: the rest cast nothing
        gSphereCount = count;
        gSphereBase = base;
        if ( visualIdx < VisualCount )
        {
            VisibleCounts[visualIdx * 2u] = count;
            VisibleCounts[visualIdx * 2u + 1u] = OutputOffset + base;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    for ( uint i = gtid; i < instances; i += VOBCULL_GROUP_SIZE )
    {
        const SceneInstanceGpu s = InInstances[v.InstanceBase + i];
        const bool inside = IsInSphere( v, s );
        const uint hits = WaveActiveCountBits( inside );
        if ( hits == 0 ) continue;
        uint first = 0;
        if ( WaveIsFirstLane() ) InterlockedAdd( gSphereCursor, hits, first );
        first = WaveReadLaneFirst( first );
        const uint slot = first + WavePrefixCountBits( inside );
        if ( inside && slot < gSphereCount )
            OutInstances[OutputOffset + gSphereBase + slot] = ExpandSceneInstance( s, v.InstanceBase + i );
    }
}

// Zeroes a point view's fill counter ahead of its CSCullSphere.
[numthreads(1, 1, 1)]
void CSClearSphere()
{
    VisibleCounts[VisualCount * 2u] = 0u;
}
#endif

//--------------------------------------------------------------------------------------
// Pass 2 — patch the indirect argument buffer
//--------------------------------------------------------------------------------------
cbuffer VobPatchCB : register( b0 )
{
    uint PatchCmdCount;
    uint PatchCmdStride;          // sizeof(VobDrawCommand)
    uint PatchInstCountOffset;    // byte offset of Draw.InstanceCount within a command
    uint PatchVisualIdxOffset;    // byte offset of VobDrawCommand::VisualIndex
    uint PatchStartInstOffset;    // byte offset of Draw.StartInstanceLocation
    uint PatchLodBucketOffset;    // byte offset of VobDrawCommand::LodBucket
    uint PatchKeepStart;          // 1: leave StartInstanceLocation (the command's index, VOB_CMD_STREAM) alone
};

StructuredBuffer<uint>          PatchCounts  : register( t0 );
// Needed for InstanceBase (the visual's block in the shared instance buffer) and InstanceCount (the far run
// is packed against the END of that block, so its start is InstanceCount - farCount and cannot be derived
// from the survivor counts alone).
StructuredBuffer<VobCullVisual> PatchVisuals : register( t1 );
RWByteAddressBuffer             PatchArgs    : register( u0 );

[numthreads(64, 1, 1)]
void CSPatchArgs( uint3 DTid : SV_DispatchThreadID )
{
    if ( DTid.x >= PatchCmdCount )
        return;

    uint base       = DTid.x * PatchCmdStride;
    uint visualIdx  = PatchArgs.Load( base + PatchVisualIdxOffset );

    // 0xFFFFFFFF = "not culled" (the visual overflowed the cull-record cap, so the CPU pointed this command at
    // the uncompacted ring and wrote the full instance count). Leave the CPU's count alone.
    if ( visualIdx == 0xFFFFFFFF )
        return;

    const uint bucket = PatchArgs.Load( base + PatchLodBucketOffset );
    const uint count  = PatchCounts[visualIdx * 2u + bucket];
    // ABSOLUTE, not range-relative. With the VOB mega-buffers there is no per-command instance VBV any more
    // — each pass binds the whole instance buffer once — so StartInstanceLocation has to carry the visual's
    // block base itself. Near packs forward from the base, far backward from the end of the block.
    const VobCullVisual v = PatchVisuals[visualIdx];
    const uint start = v.InstanceBase + ( ( bucket == 0u ) ? 0u : ( v.InstanceCount - count ) );

    // Only the draw arguments: the command's InstanceBase root constant is CPU-written (a far run names its block end with
    // the far bit and the pulled VS walks it backward), so the Vulkan CPU replay never needs a GPU-patched root argument.
    PatchArgs.Store( base + PatchInstCountOffset, count );
    if ( PatchKeepStart == 0u ) PatchArgs.Store( base + PatchStartInstOffset, start );
}

//--------------------------------------------------------------------------------------
// GPU scene — generate the draw commands of every visual with survivors
//--------------------------------------------------------------------------------------
// Mirrors D3D12GpuScene::Template: the VobDrawCommand fields that do not depend on the cull.
struct SceneTemplate
{
    uint  MatNormalIndex;
    uint  MatOrmIndex;
    uint  MatDiffuseIndex;
    float WindMinHeight;
    float WindMaxHeight;
    uint  IndexCount;
    uint  StartIndex;
    int   BaseVertex;
    uint  VisualIndex;      // scene record
    uint  LodBucket;        // caster template: the LOD index count
    uint  Flags;            // SCENE_TEMPLATE_*
    uint  CasterLodStart;   // caster template: the first LOD index
};
#define SCENE_TEMPLATE_ALPHA   1u   // goes into the alpha-tested list
#define SCENE_TEMPLATE_READY   2u   // main view: its textures are resolved; not drawn until then
#define SCENE_TEMPLATE_CASTER  4u   // a shadow-caster template; IndexCount/StartIndex name its near-cascade range
#define SCENE_TEMPLATE_RESOLVED 8u  // caster: its diffuse is resident (or it has none)

GD_SLOT_CBUFFER( CULLSCENE, CB, SceneArgsCB )

StructuredBuffer<SceneTemplate> Templates     : register( t0 );
StructuredBuffer<VobCullVisual> SceneVisuals  : register( t1 );
StructuredBuffer<uint>          SceneCounts   : register( t2 );
RWByteAddressBuffer             SceneArgs     : register( u0 );   // VobDrawCommand x (OpaqueCapacity + AlphaCapacity)
RWByteAddressBuffer             SceneArgCount : register( u1 );   // [0] opaque, [4] alpha: the ExecuteIndirect counts
// Cube commands only: { count, visual indices } of the casters left out because their texture is not resident.
RWByteAddressBuffer             BakeReport    : register( u2 );

#define VOB_DRAW_COMMAND_STRIDE 64u   // D3D12GraphicsEngine::VobDrawCommand
#define SCENE_ARGS_USE_LOD 1u               // UseLodIndices bit 0: casters draw the LOD range
#define SCENE_ARGS_START_IS_COMMAND 2u      // bit 1: StartInstanceLocation = the command's index (vertex pulling, include/VobCmdStream.hlsl)

[numthreads(1, 1, 1)]
void CSClearCounts()
{
    SceneArgCount.Store2( 0, uint2( 0, 0 ) );
}

void AppendSceneCommand( SceneTemplate t, uint indexCount, uint startIndex, uint count, uint start, uint lodBucket )
{
    const bool alpha = ( t.Flags & SCENE_TEMPLATE_ALPHA ) != 0u;
    uint slot;
    SceneArgCount.InterlockedAdd( alpha ? 4u : 0u, 1u, slot );
    if ( slot >= ( alpha ? AlphaCapacity : OpaqueCapacity ) ) return;   // the draw clamps the count to capacity

    const uint index = ( alpha ? OpaqueCapacity : 0u ) + slot;
    const uint at = index * VOB_DRAW_COMMAND_STRIDE;
    // b6 x5 (alpha 1, the visibility-buffer draw key kVisKindVobScene), b4[4..5], { VertexBase, InstanceBase } (the
    // pulled VS), then the draw; a far run is final here, so no far bit.
    SceneArgs.Store4( at,      uint4( t.MatNormalIndex, t.MatOrmIndex, t.MatDiffuseIndex, asuint( 1.0 ) ) );
    SceneArgs.Store4( at + 16, uint4( ( 4u << 28 ) | index, asuint( t.WindMinHeight ), asuint( t.WindMaxHeight ), asuint( t.BaseVertex ) ) );
    SceneArgs.Store4( at + 32, uint4( start, indexCount, count, startIndex ) );
    const uint startInstance = ( UseLodIndices & SCENE_ARGS_START_IS_COMMAND ) ? index : start;   // the pulled VS walks InstanceBase
    SceneArgs.Store4( at + 48, uint4( asuint( t.BaseVertex ), startInstance, t.VisualIndex, lodBucket ) );
}

[numthreads(64, 1, 1)]
void CSBuildArgs( uint3 DTid : SV_DispatchThreadID )
{
    if ( DTid.x >= TemplateCount ) return;
    const SceneTemplate t = Templates[DTid.x];
    if ( ( t.Flags & ( SCENE_TEMPLATE_READY | SCENE_TEMPLATE_CASTER ) ) != SCENE_TEMPLATE_READY ) return;
    const uint count = SceneCounts[t.VisualIndex * 2u + t.LodBucket];
    if ( count == 0u ) return;

    // Near packs forward from the output base, far backward from its end (see CSCull).
    const VobCullVisual v = SceneVisuals[t.VisualIndex];
    const uint start = SceneOutputOffset + v.InstanceBase + ( t.LodBucket == 0u ? 0u : v.InstanceCount - count );
    AppendSceneCommand( t, t.IndexCount, t.StartIndex, count, start, t.LodBucket );
}

// One shadow cascade's caster commands, over the counts its CSCull (VOB_SHADOW) wrote. Casters never split.
[numthreads(64, 1, 1)]
void CSBuildCasterArgs( uint3 DTid : SV_DispatchThreadID )
{
    if ( DTid.x >= TemplateCount ) return;
    const SceneTemplate t = Templates[DTid.x];
    if ( ( t.Flags & ( SCENE_TEMPLATE_READY | SCENE_TEMPLATE_CASTER ) ) != ( SCENE_TEMPLATE_READY | SCENE_TEMPLATE_CASTER ) ) return;
    const uint count = SceneCounts[t.VisualIndex * 2u];
    if ( count == 0u ) return;

    const uint start = SceneOutputOffset + SceneVisuals[t.VisualIndex].InstanceBase;
    const bool lod = ( UseLodIndices & SCENE_ARGS_USE_LOD ) != 0u;
    AppendSceneCommand( t, lod ? t.LodBucket : t.IndexCount, lod ? t.CasterLodStart : t.StartIndex, count, start, 0u );
}

// A point light's cube commands over CSCullSphere's { count, first } pairs, in D3D12PointShadows'
// PointShadowCasterCommand layout: b1 diffuse + a draw whose instances repeat per cube face.
#define CUBE_COMMAND_STRIDE 32u
#define REPORT_CAPACITY 62u        // D3D12PointShadows::kReportCapacity
#define REPORT_OVERFLOW_WORD 63u   // non-zero: commands (1) or instances (2) were dropped

[numthreads(64, 1, 1)]
void CSBuildCubeArgs( uint3 DTid : SV_DispatchThreadID )
{
    // A cached bake that lost instances to a full region is incomplete; say so once.
    if ( DTid.x == 0u && SceneCounts[FillCounter] > InstanceCapacity ) BakeReport.InterlockedOr( REPORT_OVERFLOW_WORD * 4u, 2u );
    if ( DTid.x >= TemplateCount ) return;
    const SceneTemplate t = Templates[DTid.x];
    if ( ( t.Flags & ( SCENE_TEMPLATE_READY | SCENE_TEMPLATE_CASTER ) ) != ( SCENE_TEMPLATE_READY | SCENE_TEMPLATE_CASTER ) ) return;
    const uint count = SceneCounts[t.VisualIndex * 2u];
    if ( count == 0u ) return;

    // A cube is cached, so a caster whose texture is not resident must not bake with a fallback (an alpha-tested
    // one would stay solid): leave it out and report its visual.
    if ( ( t.Flags & SCENE_TEMPLATE_RESOLVED ) == 0u )
    {
        uint reported;
        BakeReport.InterlockedAdd( 0, 1u, reported );
        if ( reported < REPORT_CAPACITY ) BakeReport.Store( 4u + reported * 4u, t.VisualIndex );
        return;
    }

    const bool alpha = ( t.Flags & SCENE_TEMPLATE_ALPHA ) != 0u;
    uint slot;
    SceneArgCount.InterlockedAdd( alpha ? 4u : 0u, 1u, slot );
    if ( slot >= ( alpha ? AlphaCapacity : OpaqueCapacity ) )
    {
        BakeReport.InterlockedOr( REPORT_OVERFLOW_WORD * 4u, 1u );
        return;
    }
    const uint index = ( alpha ? OpaqueCapacity : 0u ) + slot;
    const uint at = index * CUBE_COMMAND_STRIDE;
    const uint first = SceneCounts[t.VisualIndex * 2u + 1u];   // the visual's first element in the view's instance region
    // The IA caster (step rate 6) fetches its instances from StartInstanceLocation; the pulled ones walk InstanceBase,
    // which frees StartInstanceLocation for the command's index (CUBE_CMD_STREAM, PointShadow.hlsl).
    const uint startInstance = ( UseLodIndices & SCENE_ARGS_START_IS_COMMAND ) ? index : first;
    SceneArgs.Store4( at,      uint4( t.MatDiffuseIndex, asuint( t.BaseVertex ), first, t.IndexCount ) );
    SceneArgs.Store4( at + 16, uint4( count * 6u, t.StartIndex, asuint( t.BaseVertex ), startInstance ) );
}
