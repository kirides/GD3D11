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
#include "World.hlsl"
#include "include/VisTriangle.hlsl"
#include "include/VisResolveCommon.hlsl"

// b6 is free here: MaterialCB became per-pixel statics (MATERIALCB_STATIC).
cbuffer VisResolveCB : register( b6 )
{
    uint VisIndex;           // SRV heap slot of the visibility buffer
    uint Width;
    uint Height;
    uint Flags;              // VIS_RS_*
    uint WorldOpaqueCount;
    uint GpuOpaqueCapacity;
};

ByteAddressBuffer VisTiles : register( t12 );   // VisClassify.hlsl's list

struct VS_RESOLVE_OUT { float4 pos : SV_Position; };

// Instance = tile; six vertices = its two triangles.
VS_RESOLVE_OUT VSResolveTile( uint vid : SV_VertexID, uint iid : SV_InstanceID )
{
    const uint packed = VisTiles.Load( kVisTileListOffset + iid * 4u );
    const uint2 corner = uint2( ( 0x32u >> vid ) & 1u, ( 0x2Cu >> vid ) & 1u );
    const uint2 px = min( ( uint2( packed & 0xFFFFu, packed >> 16 ) + corner ) * kVisTileSize, uint2( Width, Height ) );
    VS_RESOLVE_OUT o;
    o.pos = float4( float2( px ) / float2( Width, Height ) * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 ), 0.0, 1.0 );
    return o;
}

struct WorldCommand
{
    uint3 tri;
    uint  normal, orm, diffuse;
    float normalStrength;
};

WorldCommand LoadWorldCommand( ByteAddressBuffer args, ByteAddressBuffer ib, uint index, uint prim )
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

float3 Bary3( float3 b, float3 a0, float3 a1, float3 a2 ) { return a0 + b.y * ( a1 - a0 ) + b.z * ( a2 - a0 ); }
float4 Bary4( float3 b, float4 a0, float4 a1, float4 a2 ) { return a0 * b.x + a1 * b.y + a2 * b.z; }

float4 PSResolveWorld( VS_RESOLVE_OUT input ) : SV_Target
{
    const int2 px = int2( input.pos.xy );
    const Texture2D<uint2> visTex = GD_HEAP( VisIndex );
    const uint2 v = visTex.Load( int3( px, 0 ) );
    VisResolveParams rp;
    rp.Flags = Flags;
    rp.WorldOpaqueCount = WorldOpaqueCount;
    rp.GpuOpaqueCapacity = GpuOpaqueCapacity;
    if ( !VisResolvesWorld( v, rp ) ) discard;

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
        wpos[k] = raw[k].pos + MaterialWaveOffset( raw[k].pos, MatDiffuseIndex, false );
        const float4 clip = mul( float4( wpos[k], 1.0 ), ViewProj );
        hc[k] = clip.xyw;
        clipZ[k] = clip.z;
    }

    // Perspective-correct barycentrics of the pixel centre: b is proportional to the inverse of the matrix with the
    // clip (x, y, w) as columns applied to (ndc, 1). Its rows are cross products, which stays exact for triangles
    // that cross the camera plane. Their screen derivatives follow from f being linear in ndc.
    const float2 ndc = input.pos.xy / float2( Width, Height ) * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 );
    const float3 r0 = cross( hc[1], hc[2] ), r1 = cross( hc[2], hc[0] ), r2 = cross( hc[0], hc[1] );
    const float3 p = float3( ndc, 1.0 );
    const float3 f = float3( dot( r0, p ), dot( r1, p ), dot( r2, p ) );
    const float invS = 1.0 / ( f.x + f.y + f.z );
    const float3 b = f * invS;
    const float3 fdx = float3( r0.x, r1.x, r2.x ) * ( 2.0 / float( Width ) );    // per pixel step right
    const float3 fdy = float3( r0.y, r1.y, r2.y ) * ( -2.0 / float( Height ) );  // per pixel step down
    const float3 bdx = ( fdx - b * ( fdx.x + fdx.y + fdx.z ) ) * invS;
    const float3 bdy = ( fdy - b * ( fdy.x + fdy.y + fdy.z ) ) * invS;

    VS_OUT i;
    const float w = b.x * hc[0].z + b.y * hc[1].z + b.z * hc[2].z;
    i.clip = float4( input.pos.xy, ( b.x * clipZ[0] + b.y * clipZ[1] + b.z * clipZ[2] ) / w, w );
    i.uv = Bary3( b, float3( raw[0].uv, 0 ), float3( raw[1].uv, 0 ), float3( raw[2].uv, 0 ) ).xy;
    i.col = Bary4( b, raw[0].col, raw[1].col, raw[2].col );
    i.wpos = Bary3( b, wpos[0], wpos[1], wpos[2] );
    i.wnrm = Bary3( b, DecodeOctNormal( raw[0].nrm ), DecodeOctNormal( raw[1].nrm ), DecodeOctNormal( raw[2].nrm ) );
    i.wtan = Bary4( b, DecodeTangent( raw[0].tan ), DecodeTangent( raw[1].tan ), DecodeTangent( raw[2].tan ) );
    i.fogDist = dot( b, float3( distance( wpos[0], CamPosWS ), distance( wpos[1], CamPosWS ), distance( wpos[2], CamPosWS ) ) );
    i.farField = Bary4( b, LoadWorldFarField( c.tri[0] ), LoadWorldFarField( c.tri[1] ), LoadWorldFarField( c.tri[2] ) );
    i.pom = Bary4( b, LoadWorldPom( c.tri[0] ), LoadWorldPom( c.tri[1] ), LoadWorldPom( c.tri[2] ) );

    SurfGrad g;
    const float2 e1 = raw[1].uv - raw[0].uv, e2 = raw[2].uv - raw[0].uv;
    g.uvDx = bdx.y * e1 + bdx.z * e2;
    g.uvDy = bdy.y * e1 + bdy.z * e2;
    const float3 p1 = wpos[1] - wpos[0], p2 = wpos[2] - wpos[0];
    g.posDx = bdx.y * p1 + bdx.z * p2;
    g.posDy = bdy.y * p1 + bdy.z * p2;

    return float4( ShadeWorld( i, g, false ).rgb, 1.0 );
}
