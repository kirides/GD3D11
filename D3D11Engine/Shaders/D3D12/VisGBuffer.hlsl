//--------------------------------------------------------------------------------------
// The G-buffer from the visibility buffer (D3D12VisGBuffer.cpp). With the visibility buffer on, the depth prepass
// writes only depth and the IDs (grass alone still writes its velocity); this pass turns each pixel's triangle
// back into what the prepass used to export:
//   normals   the interpolated vertex normal, octahedral-encoded into the normal target XeGTAO and SSGI read
//             (RG16F, or RG8 SNORM without Accurate Normals)
//   velocity  only for pixels whose triangle moved on its own: waving materials, swaying or moved VOBs,
//             attachments, skeletal meshes. Every other pixel keeps the sentinel, and FillCameraVelocity gives it
//             the camera's motion at the end of the frame, which for something static is the same number.
//
// Per pixel: the draw key names the command, the primitive (and instance) the triangle; the three vertices come
// from the same buffers the prepass pulled from and go through what its vertex shader did to them (VOB wind,
// material waves, attachment fatness), this frame's and last frame's. The barycentrics come from intersecting the
// pixel's view ray with this frame's triangle. Grass, and any list this frame did not draw from, take the normal
// of the depth itself, which for grass is what its prepass shader did anyway (bent 70% toward up).
//--------------------------------------------------------------------------------------
#define MOTIONCB_REGISTER b1
#include "include/MotionVectors.hlsl"
#include "include/VisTriangle.hlsl"
#include "include/VertexFetch.hlsl"
#include "include/MaterialFx.hlsl"
#include "include/VobWind.hlsl"
#include "../include/PackedSize.h"

cbuffer VisGBufferCB : register( b0 )
{
    uint VisIndex;        // SRV heap slot of the visibility buffer
    uint DepthIndex;      // SRV heap slot of the depth buffer (R32_FLOAT)
    uint NormalIndex;     // UAV heap slot of the normal target
    uint TargetSize;      // render resolution (PackSize)
    uint Flags;           // VIS_SRC_* (include/VisTriangle.hlsl) | VIS_GB_*
    uint WorldVbSlot;     // D3D12GeometryStreams: raw SRVs of the vertex/index streams
    uint VobVbSlot;
    uint VobIbSlot;
    uint AttachVbSlot;
    uint AttachIbSlot;
    uint SkelIbSlot;
    uint PosUvSlot;
    uint NrmPrevSlot;
    uint InstanceStride;  // VobInstanceInfo bytes in the instance streams
    uint VelocityIndex;   // UAV heap slot of the velocity target
    uint DebugIndex;      // UAV heap slot of the debug view's IDs (R32_UINT), with VIS_GB_DEBUG
    uint SnowGridSlot;    // raw SRV of the snow sheet's vertex records (D3D12SnowShell), 0xFFFFFFFF = none this frame
};

// The snow sheet's grid triangles (include/SnowField.hlsl), read from this frame's vertex records
uint4 SnowGridLoad4( uint a ) { ByteAddressBuffer records = GD_HEAP( SnowGridSlot ); return records.Load4( a ); }
#define SNOW_FIELD_GRID_DRAW
#define SNOW_GRID_LOAD4( a ) SnowGridLoad4( a )
#include "../include/SnowField.hlsl"

// The frame's wind (VS_ExConstantBuffer_Wind, Vob.hlsl's WindCB); the per-visual heights come from each command.
cbuffer WindCB : register( b4 )
{
    float3 WindDir;        float WindGlobalTime;
    float  WindMinHeight;  float WindMaxHeight;   float WindPrevGlobalTime; float _windPad0;
    float3 WindPlayerPos;  float _windPad1;
};

static const uint VIS_GB_NORMALS  = 1u << 8;
static const uint VIS_GB_VELOCITY = 1u << 9;
static const uint VIS_GB_DEBUG    = 1u << 10;   // write the debug view's IDs: by draw,
static const uint VIS_GB_DEBUG_TRI = 1u << 11;  // or by triangle

// The debug view's IDs ([Debug] Display Visibility Buffer, by draw or by triangle). The draw key names a slot in
// this frame's command list, and the GPU-culled lists fill theirs in whatever order the cull threads finish, so
// a colour per key flickers. These hash what stays put instead: a world draw's material, a VOB or skinned
// mesh's place in its arena, the triangle's vertex indices, an instance's position.
uint DebugCombine( uint h, uint x )
{
    return ( h ^ x ) * 0x01000193u + 0x9E3779B9u;
}

template<typename Buf1, typename Buf2>
uint WorldDebugId( Buf1 args, Buf2 ib, uint index, uint prim, bool tri )
{
    uint h = DebugCombine( 1u, VisCommandMaterial( args, index, kVisWorldStride ) );
    if ( tri )
    {
        const uint3 t = VisWorldTriangle( args, ib, index, prim );
        h = DebugCombine( DebugCombine( DebugCombine( h, t.x ), t.y ), t.z );
    }
    return h;
}

template<typename Buf1, typename Buf2>
uint ArenaDebugId( Buf1 args, Buf2 instances, uint index, uint2 v, bool tri )
{
    uint startIndex, instanceBase;
    int baseVertex;
    VisVobCommand( args, index, startIndex, baseVertex, instanceBase );
    uint h = DebugCombine( DebugCombine( 3u, startIndex ), asuint( baseVertex ) );
    if ( tri )
    {
        const VobInstance inst = LoadVobInstance( instances, InstanceStride, VisVobInstance( instanceBase, v.y >> kVisInstanceShift ) );
        h = DebugCombine( h, v.y & 0xFFFFu );
        h = DebugCombine( DebugCombine( DebugCombine( h, asuint( inst.world[0].w ) ), asuint( inst.world[1].w ) ), asuint( inst.world[2].w ) );
    }
    return h;
}

uint SkeletalDebugId( uint index, uint prim, bool tri )
{
    const uint at = index * kVisSkelStride;
    const uint h = DebugCombine( DebugCombine( 5u, VisSkelArgs.Load( at + 32u ) ), VisSkelArgs.Load( at + 36u ) );
    return tri ? DebugCombine( h, prim ) : h;
}

uint DebugId( uint kind, uint index, uint2 v )
{
    if ( kind == kVisKindNone ) return 0u;
    const bool tri = ( Flags & VIS_GB_DEBUG_TRI ) != 0u;
    uint id = tri ? DebugCombine( v.x, v.y ) : v.x;   // grass, or a list this frame did not draw from
    if ( kind == kVisKindWorld )                                         id = WorldDebugId( VisWorldArgs, VisWorldIb, index, v.y, tri );
    else if ( kind == kVisKindWorldGpu && ( Flags & VIS_SRC_EARLY ) )    id = WorldDebugId( VisEarlyArgs, VisEarlyIb, index, v.y, tri );
    else if ( kind == kVisKindWorldGpuLate && ( Flags & VIS_SRC_LATE ) ) id = WorldDebugId( VisLateArgs, VisLateIb, index, v.y, tri );
    else if ( kind == kVisKindVob && ( Flags & VIS_SRC_VOBS ) )          id = ArenaDebugId( VisVobArgs, VisVobInst, index, v, tri );
    else if ( kind == kVisKindVobScene && ( Flags & VIS_SRC_SCENE ) )    id = ArenaDebugId( VisSceneArgs, VisVobInst, index, v, tri );
    else if ( kind == kVisKindAttach && ( Flags & VIS_SRC_ATTACH ) )     id = ArenaDebugId( VisAttachArgs, VisAttachInst, index, v, tri );
    else if ( kind == kVisKindSkeletal && ( Flags & VIS_SRC_SKEL ) )     id = SkeletalDebugId( index, v.y, tri );
    return id | 1u;   // 0 is the sky
}

float3 WorldAt( Texture2D<float> depthTex, int2 px, out float depth )
{
    depth = depthTex.Load( int3( px, 0 ) );
    const float2 uv = ( float2( px ) + 0.5 ) / float2( UnpackSize( TargetSize ) );
    const float2 ndc = float2( uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0 );
    const float4 world = mul( float4( ndc, depth, 1.0 ), InvUnjitteredViewProj );
    return world.xyz / world.w;
}

// The face normal of the depth around px, from the neighbours the same draw covered (either side), facing the eye.
float3 DepthNormal( Texture2D<uint2> vis, Texture2D<float> depthTex, int2 px, uint key, float3 P )
{
    const int2 size = int2( UnpackSize( TargetSize ) );
    int2 ox = int2( px.x + 1 < size.x ? 1 : -1, 0 );
    int2 oy = int2( 0, px.y + 1 < size.y ? 1 : -1 );
    if ( vis.Load( int3( px + ox, 0 ) ).x != key && px.x - ox.x >= 0 && px.x - ox.x < size.x ) ox = -ox;
    if ( vis.Load( int3( px + oy, 0 ) ).x != key && px.y - oy.y >= 0 && px.y - oy.y < size.y ) oy = -oy;
    float d;
    const float3 dx = ( WorldAt( depthTex, px + ox, d ) - P ) * float( ox.x );
    const float3 dy = ( WorldAt( depthTex, px + oy, d ) - P ) * float( oy.y );
    const float3 c = cross( dy, dx );
    const float len = length( c );
    float3 n = len > 1e-8 ? c / len : float3( 0, 1, 0 );
    return dot( n, CameraPosition.xyz - P ) < 0.0 ? -n : n;
}

// Barycentrics of the view ray o + t*d on triangle (a, b, c); the ray hits the plane even where the depth and
// the rebuilt triangle disagree a little (jitter, tessellation), and the weights are clamped onto the triangle.
float3 RayBarycentrics( float3 d, float3 a, float3 b, float3 c )
{
    const float3 e1 = b - a, e2 = c - a;
    const float3 pv = cross( d, e2 );
    const float det = dot( e1, pv );
    if ( abs( det ) < 1e-12 ) return float3( 1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0 );
    const float inv = 1.0 / det;
    const float3 tv = -a;   // origin at the eye: positions are eye-relative
    const float u = dot( tv, pv ) * inv;
    const float v = dot( d, cross( tv, e1 ) ) * inv;
    const float3 w = saturate( float3( 1.0 - u - v, u, v ) );
    return w / max( w.x + w.y + w.z, 1e-6 );
}

// A pixel's triangle as the prepass vertex shader saw it: world positions and normals this frame, and how far
// each vertex moved since last frame. The motion is kept apart from the position: a sway of a fraction of a
// millimetre is a few ulps of a world position, so it is worked out from the object-space terms that cause it.
struct VisVerts
{
    float3 pos[3];
    float3 move[3];   // last frame's position minus this frame's
    float3 nrm[3];
};

bool Moved( VisVerts t )
{
    return any( t.move[0] != 0.0 ) || any( t.move[1] != 0.0 ) || any( t.move[2] != 0.0 );
}

// The draw command and triangle of a pixel. Each kind loads these from its own list; the vertex work after it is one
// body per vertex format, so a wave with several kinds in it runs that body once instead of once per kind.
struct VisWorldRef { uint3 tri; uint mat; };
struct VisVobRef { uint startIndex; int baseVertex; uint instance; uint mat; float2 heights; };

template<typename Buf1, typename Buf2>
VisWorldRef WorldRef( Buf1 args, Buf2 ib, uint index, uint prim )
{
    VisWorldRef r;
    r.tri = VisWorldTriangle( args, ib, index, prim );
    r.mat = VisCommandMaterial( args, index, kVisWorldStride );
    return r;
}

template<typename Buf1>
VisVobRef VobRef( Buf1 args, uint index, uint2 v )
{
    VisVobRef r;
    uint instanceBase;
    VisVobCommand( args, index, r.startIndex, r.baseVertex, instanceBase );
    r.instance = VisVobInstance( instanceBase, v.y >> kVisInstanceShift );
    r.mat = VisCommandMaterial( args, index, kVisVobStride );
    r.heights = VisVobWindHeights( args, index );
    return r;
}

VisVerts WorldVerts( VisWorldRef ref )
{
    const uint3 tri = ref.tri;
    const uint mat = ref.mat;
    const GD_HEAP_BAB_T vb = GD_HEAP_BAB( WorldVbSlot );
    VisVerts t;
    // Written out per vertex: DXC's SPIR-V path kept an [unroll] loop here, which put pos/move/nrm in scratch
    // memory (RGA: CSVisGBuffer 288 B scratch on Vulkan). Constant indices keep them in registers.
#define VIS_WORLD_VERT( k ) \
    { \
        const FetchedVertex f = LoadFull( vb, VF_PACKED36, tri[k] );   /* world space already; only waves move it */ \
        const float3 wave = WorldWaveOffset( f.pos, tri[k], mat, false ); \
        t.pos[k] = f.pos + wave; \
        t.move[k] = WorldWaveOffset( f.pos, tri[k], mat, true ) - wave; \
        t.nrm[k] = f.nrm; \
    }
    VIS_WORLD_VERT( 0 )
    VIS_WORLD_VERT( 1 )
    VIS_WORLD_VERT( 2 )
#undef VIS_WORLD_VERT
    return t;
}

// Vob.hlsl VSDepthGBuf: wind sway at this and last frame's wind clock, the instance matrices, material waves.
VisVerts VobVerts( VisVobRef ref, uint2 v )
{
    const uint mat = ref.mat;
    VobWindParams w;
    w.Dir = WindDir;
    w.PlayerPos = WindPlayerPos;
    w.MinHeight = ref.heights.x;
    w.MaxHeight = ref.heights.y;
    const GD_HEAP_BAB_T ib = GD_HEAP_BAB( VobIbSlot );
    const GD_HEAP_BAB_T vb = GD_HEAP_BAB( VobVbSlot );
    const uint3 tri = VisArenaTriangle( ib, ref.startIndex, ref.baseVertex, v.y & 0xFFFFu );
    const VobInstance inst = LoadVobInstance( VisVobInst, InstanceStride, ref.instance );
    const float3x3 r = (float3x3)inst.world;
    VisVerts t;
    // Written out per vertex for the same reason as WorldVerts.
#define VIS_VOB_VERT( k ) \
    { \
        const FetchedVertex f = LoadFull( vb, VF_EX60, tri[k] ); \
        const float3 local = VobWindDisplace( f.pos, inst.wind, inst.world, WindGlobalTime, w ); \
        const float3 prevLocal = VobWindDisplace( f.pos, inst.wind, inst.world, WindPrevGlobalTime, w ); \
        const float3 world = mul( inst.world, float4( local, 1.0 ) ); \
        const float3 prevWorld = mul( inst.prevWorld, float4( prevLocal, 1.0 ) ); \
        const float3 wave = ObjectWaveOffset( world, mat, false ); \
        t.pos[k] = world + wave; \
        t.move[k] = mul( inst.prevWorld - inst.world, float4( prevLocal, 1.0 ) ) + mul( r, prevLocal - local ) \
            + ObjectWaveOffset( prevWorld, mat, true ) - wave; \
        t.nrm[k] = mul( r, VobWindNormal( f.pos, f.nrm, inst.wind, inst.world, WindGlobalTime, w ) ); \
    }
    VIS_VOB_VERT( 0 )
    VIS_VOB_VERT( 1 )
    VIS_VOB_VERT( 2 )
#undef VIS_VOB_VERT
    return t;
}

// Vob.hlsl VSDepthAttachGBuf: the instance's wind pair carries {fatness, scaling} instead.
VisVerts AttachVerts( uint index, uint2 v )
{
    uint startIndex, instanceBase;
    int baseVertex;
    VisVobCommand( VisAttachArgs, index, startIndex, baseVertex, instanceBase );
    const GD_HEAP_BAB_T ib = GD_HEAP_BAB( AttachIbSlot );
    const GD_HEAP_BAB_T vb = GD_HEAP_BAB( AttachVbSlot );
    const uint3 tri = VisArenaTriangle( ib, startIndex, baseVertex, v.y & 0xFFFFu );
    const VobInstance inst = LoadVobInstance( VisAttachInst, InstanceStride, VisVobInstance( instanceBase, v.y >> kVisInstanceShift ) );
    VisVerts t;
    [unroll] for ( uint k = 0; k < 3; ++k )
    {
        const FetchedVertex f = LoadFull( vb, VF_EX60, tri[k] );
        const float3 local = ( f.pos + inst.wind.x * f.nrm ) * inst.wind.y;   // Vob.hlsl ApplyAttachFatness
        t.pos[k] = mul( inst.world, float4( local, 1.0 ) );
        t.move[k] = mul( inst.prevWorld - inst.world, float4( local, 1.0 ) );
        t.nrm[k] = mul( (float3x3)inst.world, f.nrm );
    }
    return t;
}

// The posed streams are world space already, last frame's position included (SkinVertices.hlsl).
VisVerts SkeletalVerts( uint index, uint prim )
{
    const uint at = index * kVisSkelStride;
    const GD_HEAP_BAB_T ib = GD_HEAP_BAB( SkelIbSlot );
    const uint3 tri = VisArenaTriangle( ib, VisSkelArgs.Load( at + 32u ), asint( VisSkelArgs.Load( at + 36u ) ), prim );
    const GD_HEAP_BAB_T posUv = GD_HEAP_BAB( PosUvSlot );
    const GD_HEAP_BAB_T nrmPrev = GD_HEAP_BAB( NrmPrevSlot );
    VisVerts t;
    [unroll] for ( uint k = 0; k < 3; ++k )
    {
        t.pos[k] = LoadPosition( posUv, VF_POSED, tri[k] );
        t.move[k] = LoadPosedPrevPos( nrmPrev, tri[k] ) - t.pos[k];
        t.nrm[k] = LoadPosedNormal( nrmPrev, tri[k] );
    }
    return t;
}

// The sheet is still: its vertices only carry their normals
VisVerts SnowVerts( uint prim )
{
    VisVerts t = (VisVerts)0;
    float depth, light;
    SnowGridVertex( prim * 3u + 0u, t.pos[0], t.nrm[0], depth, light );
    SnowGridVertex( prim * 3u + 1u, t.pos[1], t.nrm[1], depth, light );
    SnowGridVertex( prim * 3u + 2u, t.pos[2], t.nrm[2], depth, light );
    return t;
}

[numthreads( 8, 8, 1 )]
void CSVisGBuffer( uint3 tid : SV_DispatchThreadID )
{
    if ( any( tid.xy >= UnpackSize( TargetSize ) ) ) return;
    Texture2D<uint2> vis = GD_HEAP( VisIndex );
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    const int2 px = int2( tid.xy );

    const uint2 v = vis.Load( int3( px, 0 ) );
    const uint kind = VisKind( v );
    if ( Flags & VIS_GB_DEBUG )
    {
        RWTexture2D<uint> debugIds = GD_HEAP( DebugIndex );
        debugIds[px] = DebugId( kind, VisDraw( v ), v );
    }
    float depth;
    const float3 P = WorldAt( depthTex, px, depth );
    if ( kind == kVisKindNone || !( depth > 0.0 ) )
    {
        if ( Flags & VIS_GB_NORMALS )
        {
            RWTexture2D<float2> normals = GD_HEAP( NormalIndex );
            normals[px] = float2( kOctNormalSentinel, kOctNormalSentinel );   // SNORM stores it as -1: still the sentinel
        }
        return;   // the velocity keeps its sentinel: camera motion, or the sky's
    }

    const uint index = VisDraw( v );
    bool have = true;
    bool isWorld = true, isVob = false;
    VisWorldRef world = (VisWorldRef)0;
    VisVobRef vob = (VisVobRef)0;
    if ( kind == kVisKindWorld )                                         world = WorldRef( VisWorldArgs, VisWorldIb, index, v.y );
    else if ( kind == kVisKindWorldGpu && ( Flags & VIS_SRC_EARLY ) )    world = WorldRef( VisEarlyArgs, VisEarlyIb, index, v.y );
    else if ( kind == kVisKindWorldGpuLate && ( Flags & VIS_SRC_LATE ) ) world = WorldRef( VisLateArgs, VisLateIb, index, v.y );
    else
    {
        isWorld = false;
        isVob = true;
        if ( kind == kVisKindVob && ( Flags & VIS_SRC_VOBS ) )               vob = VobRef( VisVobArgs, index, v );
        else if ( kind == kVisKindVobScene && ( Flags & VIS_SRC_SCENE ) )    vob = VobRef( VisSceneArgs, index, v );
        else isVob = false;
    }

    VisVerts t = (VisVerts)0;
    if ( isWorld )                                                       t = WorldVerts( world );
    else if ( isVob )                                                    t = VobVerts( vob, v );
    else if ( kind == kVisKindAttach && ( Flags & VIS_SRC_ATTACH ) )     t = AttachVerts( index, v );
    else if ( kind == kVisKindSkeletal && ( Flags & VIS_SRC_SKEL ) )     t = SkeletalVerts( index, v.y );
    else if ( kind == kVisKindSnow && SnowGridSlot != 0xFFFFFFFFu )     t = SnowVerts( v.y );
    else have = false;   // grass (its prepass wrote its velocity), or a list this frame did not draw from

    const float3 eye = CameraPosition.xyz;
    float3 bary = float3( 1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0 );
    if ( have ) bary = RayBarycentrics( P - eye, t.pos[0] - eye, t.pos[1] - eye, t.pos[2] - eye );

    if ( Flags & VIS_GB_NORMALS )
    {
        const float3 Ndepth = DepthNormal( vis, depthTex, px, v.x, P );
        float3 N = Ndepth;
        if ( have )
        {
            const float3 n = bary.x * t.nrm[0] + bary.y * t.nrm[1] + bary.z * t.nrm[2];
            const float len = length( n );
            if ( len > 1e-6 ) N = n / len;
        }
        else if ( kind == kVisKindGrass )
            N = normalize( lerp( Ndepth, float3( 0, 1, 0 ), 0.7 ) );   // Vegetation.hlsl PSDepthClipGBuf
        RWTexture2D<float2> normals = GD_HEAP( NormalIndex );
        normals[px] = EncodeOctNormal( N );
    }

    // The rasterizer interpolates clip positions perspective-correctly, which is projecting the point at the
    // triangle's world-space barycentrics: the same velocity the prepass pixel shader computed. The object's own
    // motion goes in as a direction (w = 0), so it never rounds against the size of the world coordinates.
    if ( ( Flags & VIS_GB_VELOCITY ) && have && Moved( t ) )
    {
        const float3 curr = bary.x * t.pos[0] + bary.y * t.pos[1] + bary.z * t.pos[2];
        const float3 moved = bary.x * t.move[0] + bary.y * t.move[1] + bary.z * t.move[2];
        const float4 prevClip = mul( float4( curr, 1.0 ), PrevViewProj ) + mul( float4( moved, 0.0 ), PrevViewProj );
        RWTexture2D<float2> velocity = GD_HEAP( VelocityIndex );
        velocity[px] = CalculateVelocity( mul( float4( curr, 1.0 ), UnjitteredViewProj ), prevClip );
    }
}
