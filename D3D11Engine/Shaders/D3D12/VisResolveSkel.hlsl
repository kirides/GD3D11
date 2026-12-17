//--------------------------------------------------------------------------------------
// Visibility-buffer skeletal resolve (D3D12VisResolve.cpp): shades the skinned meshes from the visibility buffer
// instead of drawing them a second time. The world resolve (VisResolve.hlsl) explains the scheme; here the draw
// key names a SkeletalDrawCommand and the primitive the triangle. SkinVertices.hlsl posed the vertices in world
// space already, so they come straight from its streams, as Skeletal.hlsl's VSMain reads them, and ShadeSkeletal
// runs without its alpha test: the prepass dropped what fails it.
//--------------------------------------------------------------------------------------
#define SURFGRAD_ANALYTIC 1
#define MATERIALCB_STATIC 1
#define SHADE_SKEL_NO_CLIP 1
#define GD_PUSH_LAYOUT_OFF 1   // its own root signature, not Skeletal's push layout
#include "Skeletal.hlsl"
#include "include/VertexFetch.hlsl"
// Skeletal.hlsl holds t1..t5; the skeletal list of include/VisTriangle.hlsl moves above them.
#define VIS_SKEL_ONLY 1
#define VIS_REG_SKEL_ARGS t6
#include "include/VisTriangle.hlsl"

// b6 is free here: MaterialCB became per-pixel statics (MATERIALCB_STATIC).
cbuffer VisResolveSkelCB : register( b6 )
{
    uint VisIndex;           // SRV heap slot of the visibility buffer
    uint TargetSize;         // render resolution (PackSize)
    uint Flags;              // VIS_RS_*
    uint PosUvSlot;          // D3D12GeometryStreams: the posed streams and the skeletal arena's indices
    uint NrmPrevSlot;
    uint SkelIbSlot;
};

#include "include/VisResolveTile.hlsl"

float4 PSResolveSkel( VS_RESOLVE_OUT input ) : SV_Target
{
    const int2 px = int2( input.pos.xy );
    const Texture2D<uint2> visTex = GD_HEAP( VisIndex );
    const uint2 v = visTex.Load( int3( px, 0 ) );
    VisResolveParams rp;
    rp.Flags = Flags;
    rp.WorldOpaqueCount = 0u;
    rp.GpuOpaqueCapacity = 0u;
    if ( !VisResolves( v, rp ) ) discard;

    // SkeletalDrawCommand: InstanceRow @0, b6 material @12..20, StartIndexLocation @32, BaseVertexLocation @36.
    const uint at = VisDraw( v ) * kVisSkelStride;
    const uint row = VisSkelArgs.Load( at );
    MatNormalIndex = VisSkelArgs.Load( at + 12u );
    MatOrmIndex = VisSkelArgs.Load( at + 16u );
    MatDiffuseIndex = VisSkelArgs.Load( at + 20u );
    const uint3 tri = VisArenaTriangle( GD_HEAP_BAB( SkelIbSlot ), VisSkelArgs.Load( at + 32u ),
        asint( VisSkelArgs.Load( at + 36u ) ), v.y );

    // The three vertices, as VSMain outputs them.
    const GD_HEAP_BAB_T posUv = GD_HEAP_BAB( PosUvSlot );
    const GD_HEAP_BAB_T nrmPrev = GD_HEAP_BAB( NrmPrevSlot );
    float3 wpos[3], wnrm[3];
    float snowMask[3];
    float2 uv[3];
    float3 hc[3];   // clip x, y, w
    float clipZ[3];
    [unroll] for ( uint k = 0; k < 3; ++k )
    {
        LoadPosUv( posUv, VF_POSED, tri[k], wpos[k], uv[k] );
        const float2 oct = LoadPosedOct( nrmPrev, tri[k] );
        wnrm[k] = DecodeOctNormalMV( oct );
        snowMask[k] = SkinSnowMaskDecode( oct );
        const float4 clip = mul( float4( wpos[k], 1.0 ), ViewProj );
        hc[k] = clip.xyw;
        clipZ[k] = clip.z;
    }

    float3 b, bdx, bdy;
    VisBarycentrics( input.pos.xy, hc[0], hc[1], hc[2], b, bdx, bdy );

    VS_OUT i;
    const float clipW = dot( b, float3( hc[0].z, hc[1].z, hc[2].z ) );
    i.clip = float4( input.pos.xy, dot( b, float3( clipZ[0], clipZ[1], clipZ[2] ) ) / clipW, clipW );
    i.uv = VisBary3( b, float3( uv[0], 0 ), float3( uv[1], 0 ), float3( uv[2], 0 ) ).xy;
    const SkeletalInstance inst = LoadSkelInstanceAt( row );
    i.col = inst.ModelColor;   // per-vob ground light + focus sentinel
    i.actor = inst.ActorWeather;
    i.wpos = VisBary3( b, wpos[0], wpos[1], wpos[2] );
    i.wnrm = VisBary3( b, wnrm[0], wnrm[1], wnrm[2] );
    i.snowMask = dot( b, float3( snowMask[0], snowMask[1], snowMask[2] ) );
    i.fogDist = dot( b, float3( distance( wpos[0], CamPosWS ), distance( wpos[1], CamPosWS ), distance( wpos[2], CamPosWS ) ) );

    // The scroll ShadeSkeletal adds is a constant: the gradients of the raw uv are those of the scrolled one.
    SurfGrad g;
    const float2 e1 = uv[1] - uv[0], e2 = uv[2] - uv[0];
    g.uvDx = bdx.y * e1 + bdx.z * e2;
    g.uvDy = bdy.y * e1 + bdy.z * e2;
    const float3 p1 = wpos[1] - wpos[0], p2 = wpos[2] - wpos[0];
    g.posDx = bdx.y * p1 + bdx.z * p2;
    g.posDy = bdy.y * p1 + bdy.z * p2;

    VIS_MATERIAL_STATS( Flags );   // -VISMATSTATS builds only
    return ShadeSkeletal( i, g );   // .a = GiBounceWeight
}
