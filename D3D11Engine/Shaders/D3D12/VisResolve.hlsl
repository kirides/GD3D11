//--------------------------------------------------------------------------------------
// Visibility-buffer world resolve (D3D12VisResolve.cpp): shades the opaque world mesh from the visibility buffer
// instead of rasterizing it a second time. One quad per 8x8 tile that VisClassify.hlsl found world in; per pixel
// the draw key names the command (its material) and the primitive the triangle. The three vertices come from the
// world VB exactly as World.hlsl's VSMain pulls them (waves included), the perspective-correct barycentrics and
// their screen derivatives from the triangle's clip positions, and ShadeWorld runs on the interpolated VS_OUT
// with those analytic gradients (SURFGRAD_ANALYTIC). Pixels it does not own are discarded and keep what the sky
// pass wrote; the forward lit pass draws the rest (alpha-tested and height materials, VOBs, NPCs).
//
// A pixel shader rather than compute: every input the lit world shading reads (shadow maps, AO, SSGI, DDGI, RT
// mask, SSR history) already rests in PIXEL_SHADER_RESOURCE for the forward pass, and the scene target needs no
// UAV (which would cost it its colour compression).
//--------------------------------------------------------------------------------------
#define VERTEX_PULL 1
#define SURFGRAD_ANALYTIC 1
#define MATERIALCB_STATIC 1
// World.hlsl holds t0..t5; the world sources of include/VisTriangle.hlsl move above them.
#define VIS_WORLD_ONLY 1
#define VIS_REG_WORLD_ARGS t6
#define VIS_REG_EARLY_ARGS t7
#define VIS_REG_LATE_ARGS  t8
#define VIS_REG_WORLD_IB   t9
#define VIS_REG_EARLY_IB   t10
#define VIS_REG_LATE_IB    t11
#define GD_PUSH_LAYOUT_OFF 1   // its own root signature, not World's push layout
#include "World.hlsl"
#include "include/VisTriangle.hlsl"

// b6 is free here: MaterialCB became per-pixel statics (MATERIALCB_STATIC).
cbuffer VisResolveCB : register( b6 )
{
    uint VisIndex;           // SRV heap slot of the visibility buffer
    uint TargetSize;         // render resolution (PackSize)
    uint Flags;              // VIS_RS_*
    uint WorldOpaqueCount;
    uint GpuOpaqueCapacity;
};

#include "include/VisResolveTile.hlsl"

struct WorldCommand
{
    uint3 tri;
    uint  normal, orm, diffuse;
    float normalStrength;
};

template<typename Buf1, typename Buf2>
WorldCommand LoadWorldCommand( Buf1 args, Buf2 ib, uint index, uint prim )
{
    const uint at = index * kVisWorldStride;
    WorldCommand c;
    c.tri = VisWorldTriangle( args, ib, index, prim );
    c.normal = args.Load( at );
    c.orm = args.Load( at + 4u );
    c.diffuse = args.Load( at + 8u );
    c.normalStrength = asfloat( args.Load( at + 12u ) );
    return c;
}

float4 PSResolveWorld( VS_RESOLVE_OUT input ) : SV_Target
{
    const int2 px = int2( input.pos.xy );
    const Texture2D<uint2> visTex = GD_HEAP( VisIndex );
    const uint2 v = visTex.Load( int3( px, 0 ) );
    VisResolveParams rp;
    rp.Flags = Flags;
    rp.WorldOpaqueCount = WorldOpaqueCount;
    rp.GpuOpaqueCapacity = GpuOpaqueCapacity;
    if ( !VisResolves( v, rp ) ) discard;

    const uint kind = VisKind( v ), index = VisDraw( v );
    WorldCommand c;
    if ( kind == kVisKindWorld ) c = LoadWorldCommand( VisWorldArgs, VisWorldIb, index, v.y );
    else if ( kind == kVisKindWorldGpu ) c = LoadWorldCommand( VisEarlyArgs, VisEarlyIb, index, v.y );
    else c = LoadWorldCommand( VisLateArgs, VisLateIb, index, v.y );
    MatNormalIndex = c.normal;
    MatOrmIndex = c.orm;
    MatDiffuseIndex = c.diffuse;
    MatNormalStrength = c.normalStrength;

    // The three vertices, as VSMain outputs them.
    WorldRawVertex raw[3];
    float3 wpos[3];
    float3 hc[3];   // clip x, y, w
    float clipZ[3];
    [unroll] for ( uint k = 0; k < 3; ++k )
    {
        raw[k] = LoadWorldRaw( c.tri[k] );
        wpos[k] = raw[k].pos + WorldWaveOffset( raw[k].pos, c.tri[k], MatDiffuseIndex, false );
        const float4 clip = mul( float4( wpos[k], 1.0 ), ViewProj );
        hc[k] = clip.xyw;
        clipZ[k] = clip.z;
    }

    float3 b, bdx, bdy;
    VisBarycentrics( input.pos.xy, hc[0], hc[1], hc[2], b, bdx, bdy );

    VS_OUT i;
    const float w = b.x * hc[0].z + b.y * hc[1].z + b.z * hc[2].z;
    i.clip = float4( input.pos.xy, ( b.x * clipZ[0] + b.y * clipZ[1] + b.z * clipZ[2] ) / w, w );
    i.uv = VisBary3( b, float3( raw[0].uv, 0 ), float3( raw[1].uv, 0 ), float3( raw[2].uv, 0 ) ).xy;
    i.col = VisBary4( b, raw[0].col, raw[1].col, raw[2].col );
    i.wpos = VisBary3( b, wpos[0], wpos[1], wpos[2] );
    i.wnrm = VisBary3( b, DecodeOctNormal( raw[0].nrm ), DecodeOctNormal( raw[1].nrm ), DecodeOctNormal( raw[2].nrm ) );
    i.wtan = VisBary4( b, DecodeTangent( raw[0].tan ), DecodeTangent( raw[1].tan ), DecodeTangent( raw[2].tan ) );
    i.fogDist = dot( b, float3( distance( wpos[0], CamPosWS ), distance( wpos[1], CamPosWS ), distance( wpos[2], CamPosWS ) ) );
    i.farField = VisBary4( b, LoadWorldFarField( c.tri[0] ), LoadWorldFarField( c.tri[1] ), LoadWorldFarField( c.tri[2] ) );
    i.pom = VisBary4( b, LoadWorldPom( c.tri[0] ), LoadWorldPom( c.tri[1] ), LoadWorldPom( c.tri[2] ) );

    SurfGrad g;
    const float2 e1 = raw[1].uv - raw[0].uv, e2 = raw[2].uv - raw[0].uv;
    g.uvDx = bdx.y * e1 + bdx.z * e2;
    g.uvDy = bdy.y * e1 + bdy.z * e2;
    const float3 p1 = wpos[1] - wpos[0], p2 = wpos[2] - wpos[0];
    g.posDx = bdx.y * p1 + bdx.z * p2;
    g.posDy = bdy.y * p1 + bdy.z * p2;

    VIS_MATERIAL_STATS( Flags );   // -VISMATSTATS builds only
    return float4( ShadeWorld( i, g, false ).rgb, g_WorldGiBounceWeight );
}

// The snow sheet (VIS_RS_PASS_SNOW): the pixel's grid triangle from this frame's vertex records (SnowShell.hlsl
// CSGrid), shaded as World.hlsl's PSSnowField. The snow pass sends the records' heap slot in WorldOpaqueCount.
float4 PSResolveSnow( VS_RESOLVE_OUT input ) : SV_Target
{
    const int2 px = int2( input.pos.xy );
    const Texture2D<uint2> visTex = GD_HEAP( VisIndex );
    const uint2 v = visTex.Load( int3( px, 0 ) );
    if ( VisKind( v ) != kVisKindSnow ) discard;
    MatNormalIndex = WorldOpaqueCount;   // SnowGridLoad4 reads the records through it

    float3 wpos[3], wnrm[3], hc[3];
    float depth[3], light[3], clipZ[3];
    [unroll] for ( uint k = 0; k < 3; ++k )
    {
        SnowGridVertex( v.y * 3u + k, wpos[k], wnrm[k], depth[k], light[k] );
        const float4 clip = mul( float4( wpos[k], 1.0 ), ViewProj );
        hc[k] = clip.xyw;
        clipZ[k] = clip.z;
    }
    float3 b, bdx, bdy;
    VisBarycentrics( input.pos.xy, hc[0], hc[1], hc[2], b, bdx, bdy );

    VS_SNOW i;
    const float w = b.x * hc[0].z + b.y * hc[1].z + b.z * hc[2].z;
    i.clip = float4( input.pos.xy, ( b.x * clipZ[0] + b.y * clipZ[1] + b.z * clipZ[2] ) / w, w );
    i.wpos = VisBary3( b, wpos[0], wpos[1], wpos[2] );
    i.wnrm = VisBary3( b, wnrm[0], wnrm[1], wnrm[2] );
    i.depth = dot( b, float3( depth[0], depth[1], depth[2] ) );
    i.light = dot( b, float3( light[0], light[1], light[2] ) );
    i.fogDist = dot( b, float3( distance( wpos[0], CamPosWS ), distance( wpos[1], CamPosWS ), distance( wpos[2], CamPosWS ) ) );
    return ShadeSnowField( i );
}
