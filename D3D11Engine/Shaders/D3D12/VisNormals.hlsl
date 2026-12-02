//--------------------------------------------------------------------------------------
// Normals from the visibility buffer (D3D12VisNormals.cpp). With the visibility buffer on, the depth prepass
// writes only depth, velocity and the IDs; this pass turns each pixel's triangle back into the interpolated
// vertex normal the prepass used to export, octahedral-encoded into the normal target XeGTAO and SSGI read
// (RG16F, or RG8 SNORM without Accurate Normals).
//
// Per pixel: the draw key names the command, the primitive (and instance) the triangle; the three vertices come
// from the same buffers the prepass pulled from, and the barycentrics from intersecting the pixel's view ray with
// that triangle. What the prepass shaders did on top, and this pass leaves out: VOB wind sway and attachment
// fatness (a few degrees on swaying foliage at most). Grass, and any list this frame did not draw from, take the
// normal of the depth itself, which for grass is what its prepass shader did anyway (bent 70% toward up).
//--------------------------------------------------------------------------------------
#define MOTIONCB_REGISTER b1
#include "include/MotionVectors.hlsl"
#include "include/VisTriangle.hlsl"
#include "include/VertexFetch.hlsl"

cbuffer VisNormalsCB : register( b0 )
{
    uint VisIndex;        // SRV heap slot of the visibility buffer
    uint DepthIndex;      // SRV heap slot of the depth buffer (R32_FLOAT)
    uint OutIndex;        // UAV heap slot of the normal target
    uint Width;
    uint Height;
    uint Flags;           // VIS_SRC_* (include/VisTriangle.hlsl)
    uint WorldVbSlot;     // D3D12GeometryStreams: raw SRVs of the vertex/index streams
    uint VobVbSlot;
    uint VobIbSlot;
    uint AttachVbSlot;
    uint AttachIbSlot;
    uint SkelIbSlot;
    uint PosUvSlot;
    uint NrmPrevSlot;
    uint InstanceStride;  // VobInstanceInfo bytes in the instance streams
    uint _pad;
};

float3 WorldAt( Texture2D<float> depthTex, int2 px, out float depth )
{
    depth = depthTex.Load( int3( px, 0 ) );
    const float2 uv = ( float2( px ) + 0.5 ) / float2( Width, Height );
    const float2 ndc = float2( uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0 );
    const float4 world = mul( float4( ndc, depth, 1.0 ), InvUnjitteredViewProj );
    return world.xyz / world.w;
}

// The face normal of the depth around px, from the neighbours the same draw covered (either side), facing the eye.
float3 DepthNormal( Texture2D<uint2> vis, Texture2D<float> depthTex, int2 px, uint key, float3 P )
{
    int2 ox = int2( px.x + 1 < int( Width ) ? 1 : -1, 0 );
    int2 oy = int2( 0, px.y + 1 < int( Height ) ? 1 : -1 );
    if ( vis.Load( int3( px + ox, 0 ) ).x != key && px.x - ox.x >= 0 && px.x - ox.x < int( Width ) ) ox = -ox;
    if ( vis.Load( int3( px + oy, 0 ) ).x != key && px.y - oy.y >= 0 && px.y - oy.y < int( Height ) ) oy = -oy;
    float d;
    const float3 dx = ( WorldAt( depthTex, px + ox, d ) - P ) * float( ox.x );
    const float3 dy = ( WorldAt( depthTex, px + oy, d ) - P ) * float( oy.y );
    const float3 c = cross( dy, dx );
    const float len = length( c );
    float3 n = len > 1e-8 ? c / len : float3( 0, 1, 0 );
    return dot( n, CameraPosition.xyz - P ) < 0.0 ? -n : n;
}

// Barycentrics of the view ray o + t*d on triangle (a, b, c); the ray hits the plane even where the depth and
// the rebuilt triangle disagree a little (wind, jitter), and the weights are clamped onto the triangle.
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

float3 Interpolate( float3 bary, float3 n0, float3 n1, float3 n2, float3 fallback )
{
    const float3 n = bary.x * n0 + bary.y * n1 + bary.z * n2;
    const float len = length( n );
    return len > 1e-6 ? n / len : fallback;
}

float3 VobNormal( float3 eye, float3 dir, ByteAddressBuffer vb, uint3 tri, VobInstance inst, float3 fallback )
{
    const FetchedVertex v0 = LoadFull( vb, VF_EX60, tri.x );
    const FetchedVertex v1 = LoadFull( vb, VF_EX60, tri.y );
    const FetchedVertex v2 = LoadFull( vb, VF_EX60, tri.z );
    const float3 a = mul( inst.world, float4( v0.pos, 1.0 ) ) - eye;
    const float3 b = mul( inst.world, float4( v1.pos, 1.0 ) ) - eye;
    const float3 c = mul( inst.world, float4( v2.pos, 1.0 ) ) - eye;
    const float3 bary = RayBarycentrics( dir, a, b, c );
    const float3x3 r = (float3x3)inst.world;   // what Vob.hlsl's VSDepthGBuf does with the normal
    return Interpolate( bary, mul( r, v0.nrm ), mul( r, v1.nrm ), mul( r, v2.nrm ), fallback );
}

[numthreads( 8, 8, 1 )]
void CSVisNormals( uint3 tid : SV_DispatchThreadID )
{
    if ( tid.x >= Width || tid.y >= Height ) return;
    Texture2D<uint2> vis = GD_HEAP( VisIndex );
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    RWTexture2D<float2> output = GD_HEAP( OutIndex );
    const int2 px = int2( tid.xy );

    const uint2 v = vis.Load( int3( px, 0 ) );
    const uint kind = VisKind( v );
    float depth;
    const float3 P = WorldAt( depthTex, px, depth );
    if ( kind == kVisKindNone || !( depth > 0.0 ) )
    {
        output[px] = float2( kOctNormalSentinel, kOctNormalSentinel );   // SNORM stores it as -1: still the sentinel
        return;
    }

    const float3 eye = CameraPosition.xyz;
    const float3 dir = P - eye;
    const uint index = VisDraw( v );
    const float3 Ndepth = DepthNormal( vis, depthTex, px, v.x, P );
    float3 N = Ndepth;

    const bool worldCpu = kind == kVisKindWorld;
    const bool worldEarly = kind == kVisKindWorldGpu && ( Flags & VIS_SRC_EARLY );
    const bool worldLate = kind == kVisKindWorldGpuLate && ( Flags & VIS_SRC_LATE );
    if ( worldCpu || worldEarly || worldLate )
    {
        uint3 tri;
        if ( worldCpu )        tri = VisWorldTriangle( VisWorldArgs, VisWorldIb, index, v.y );
        else if ( worldEarly ) tri = VisWorldTriangle( VisEarlyArgs, VisEarlyIb, index, v.y );
        else                   tri = VisWorldTriangle( VisLateArgs, VisLateIb, index, v.y );
        const ByteAddressBuffer vb = GD_HEAP( WorldVbSlot );
        const FetchedVertex v0 = LoadFull( vb, VF_PACKED36, tri.x );
        const FetchedVertex v1 = LoadFull( vb, VF_PACKED36, tri.y );
        const FetchedVertex v2 = LoadFull( vb, VF_PACKED36, tri.z );
        const float3 bary = RayBarycentrics( dir, v0.pos - eye, v1.pos - eye, v2.pos - eye );
        N = Interpolate( bary, v0.nrm, v1.nrm, v2.nrm, Ndepth );
    }
    else if ( ( kind == kVisKindVob && ( Flags & VIS_SRC_VOBS ) ) || ( kind == kVisKindVobScene && ( Flags & VIS_SRC_SCENE ) ) )
    {
        uint startIndex, instanceBase;
        int baseVertex;
        if ( kind == kVisKindVob ) VisVobCommand( VisVobArgs, index, startIndex, baseVertex, instanceBase );
        else                       VisVobCommand( VisSceneArgs, index, startIndex, baseVertex, instanceBase );
        const ByteAddressBuffer ib = GD_HEAP( VobIbSlot );
        const ByteAddressBuffer vb = GD_HEAP( VobVbSlot );
        const uint3 tri = VisArenaTriangle( ib, startIndex, baseVertex, v.y & 0xFFFFu );
        const VobInstance inst = LoadVobInstance( VisVobInst, InstanceStride, VisVobInstance( instanceBase, v.y >> kVisInstanceShift ) );
        N = VobNormal( eye, dir, vb, tri, inst, Ndepth );
    }
    else if ( kind == kVisKindAttach && ( Flags & VIS_SRC_ATTACH ) )
    {
        uint startIndex, instanceBase;
        int baseVertex;
        VisVobCommand( VisAttachArgs, index, startIndex, baseVertex, instanceBase );
        const ByteAddressBuffer ib = GD_HEAP( AttachIbSlot );
        const ByteAddressBuffer vb = GD_HEAP( AttachVbSlot );
        const uint3 tri = VisArenaTriangle( ib, startIndex, baseVertex, v.y & 0xFFFFu );
        const VobInstance inst = LoadVobInstance( VisAttachInst, InstanceStride, VisVobInstance( instanceBase, v.y >> kVisInstanceShift ) );
        N = VobNormal( eye, dir, vb, tri, inst, Ndepth );
    }
    else if ( kind == kVisKindSkeletal && ( Flags & VIS_SRC_SKEL ) )
    {
        // The posed streams are world space already (SkinVertices.hlsl).
        const uint at = index * kVisSkelStride;
        const ByteAddressBuffer ib = GD_HEAP( SkelIbSlot );
        const uint3 tri = VisArenaTriangle( ib, VisSkelArgs.Load( at + 32u ), asint( VisSkelArgs.Load( at + 36u ) ), v.y );
        const ByteAddressBuffer posUv = GD_HEAP( PosUvSlot );
        const ByteAddressBuffer nrmPrev = GD_HEAP( NrmPrevSlot );
        const float3 bary = RayBarycentrics( dir, LoadPosition( posUv, VF_POSED, tri.x ) - eye,
            LoadPosition( posUv, VF_POSED, tri.y ) - eye, LoadPosition( posUv, VF_POSED, tri.z ) - eye );
        N = Interpolate( bary, LoadPosedNormal( nrmPrev, tri.x ), LoadPosedNormal( nrmPrev, tri.y ),
            LoadPosedNormal( nrmPrev, tri.z ), Ndepth );
    }
    else if ( kind == kVisKindGrass )
    {
        N = normalize( lerp( Ndepth, float3( 0, 1, 0 ), 0.7 ) );   // Vegetation.hlsl PSDepthClipGBuf
    }

    output[px] = EncodeOctNormal( N );
}
