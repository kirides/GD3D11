//--------------------------------------------------------------------------------------
// Visibility-buffer VOB resolve (D3D12VisResolve.cpp): shades the instanced VOBs (the CPU-built list and the GPU
// scene's) and the node attachments from the visibility buffer instead of drawing them a second time. The world
// resolve (VisResolve.hlsl) explains the scheme; here the draw key names a VobDrawCommand and the primitive word
// the triangle and the instance. The three vertices go through what Vob.hlsl's VSMain (wind sway, instance
// matrix, material waves) or VSMainAttach (fatness and scale) does to them, and ShadeVob runs without its alpha
// test: the prepass dropped what fails it.
//--------------------------------------------------------------------------------------
#define SURFGRAD_ANALYTIC 1
#define MATERIALCB_STATIC 1
#define SHADE_VOB_NO_CLIP 1
#define GD_PUSH_LAYOUT_OFF 1   // its own root signature, not World's push layout
#include "Vob.hlsl"
#include "include/VertexFetch.hlsl"
// Vob.hlsl holds t0..t5; the VOB sources of include/VisTriangle.hlsl move above them. The root signature has room
// for three: the attachment pass (VIS_RS_ATTACH, never together with VIS_RS_VOBS) binds its list and instances in
// place of the VOB ones, and the attachment registers stay unread.
#define VIS_VOB_ONLY 1
#define VIS_REG_VOB_ARGS    t6
#define VIS_REG_SCENE_ARGS  t7
#define VIS_REG_VOB_INST    t8
#define VIS_REG_ATTACH_ARGS t9
#define VIS_REG_ATTACH_INST t10
#include "include/VisTriangle.hlsl"

// b6 is free here: MaterialCB became per-pixel statics (MATERIALCB_STATIC).
cbuffer VisResolveVobCB : register( b6 )
{
    uint VisIndex;           // SRV heap slot of the visibility buffer
    uint TargetSize;         // render resolution (PackSize)
    uint Flags;              // VIS_RS_*
    uint VobVbSlot;          // D3D12GeometryStreams: the VOB arena's vertices and indices
    uint VobIbSlot;
    uint InstanceStride;     // VobInstanceInfo bytes
    uint AttachVbSlot;       // the attachment arena's
    uint AttachIbSlot;
};

#include "include/VisResolveTile.hlsl"

struct VobCommand
{
    uint3  tri;
    uint   instance;
    uint   normal, orm, diffuse;
    float2 windHeights;
};

template<typename Buf1, typename Buf2>
VobCommand LoadVobCommand( Buf1 args, Buf2 ib, uint index, uint2 v )
{
    uint startIndex, instanceBase;
    int baseVertex;
    VisVobCommand( args, index, startIndex, baseVertex, instanceBase );
    const uint at = index * kVisVobStride;
    VobCommand c;
    c.tri = VisArenaTriangle( ib, startIndex, baseVertex, v.y & 0xFFFFu );
    c.instance = VisVobInstance( instanceBase, v.y >> kVisInstanceShift );
    c.normal = args.Load( at );
    c.orm = args.Load( at + 4u );
    c.diffuse = args.Load( at + 8u );
    c.windHeights = VisVobWindHeights( args, index );
    return c;
}

struct ResolvedVobVertex
{
    float3 wpos, wnrm;
    float2 uv;
    float4 clip;
};

ResolvedVobVertex ResolveVobVertex( GD_HEAP_BAB_T vb, uint vertexIndex, bool attach, VobInstance inst, VobWindParams w )
{
    ResolvedVobVertex r;
    const FetchedVertex f = LoadFull( vb, VF_EX60, vertexIndex );
    if ( attach )
    {
        r.wpos = mul( inst.world, float4( ApplyAttachFatness( f.pos, f.nrm, inst.wind ), 1.0 ) );
        r.wnrm = mul( (float3x3)inst.world, f.nrm );
    }
    else
    {
        const float3 local = VobWindDisplaceEx( f.pos, inst.wind, inst.world, WindGlobalTime, false, w );
        r.wpos = mul( inst.world, float4( local, 1.0 ) );
        r.wpos += ObjectWaveOffset( r.wpos, MatDiffuseIndex, false );
        r.wnrm = mul( (float3x3)inst.world, VobWindNormal( f.pos, f.nrm, inst.wind, inst.world, WindGlobalTime, w ) );
    }
    r.uv = f.uv;
    r.clip = mul( float4( r.wpos, 1.0 ), ViewProj );
    return r;
}

float4 PSResolveVob( VS_RESOLVE_OUT input ) : SV_Target
{
    const int2 px = int2( input.pos.xy );
    const Texture2D<uint2> visTex = GD_HEAP( VisIndex );
    const uint2 v = visTex.Load( int3( px, 0 ) );
    VisResolveParams rp;
    rp.Flags = Flags;
    rp.WorldOpaqueCount = 0u;
    rp.GpuOpaqueCapacity = 0u;
    if ( !VisResolves( v, rp ) ) discard;

    const uint kind = VisKind( v ), index = VisDraw( v );
    // Attachments have their own pass (VIS_RS_ATTACH is never set together with VIS_RS_VOBS / VIS_RS_SCENE, and
    // VisResolves let only that pass's kinds through), so `attach` and the arena slots below are uniform. Reading
    // them per pixel made the vertex buffer a non-uniform descriptor (a waterfall loop around every fetch).
    const bool attach = ( Flags & VIS_RS_ATTACH ) != 0u;
    VobCommand c;
    if ( attach ) c = LoadVobCommand( VisVobArgs, GD_HEAP_BAB( AttachIbSlot ), index, v );   // the attachment list, see above
    else if ( kind == kVisKindVob ) c = LoadVobCommand( VisVobArgs, GD_HEAP_BAB( VobIbSlot ), index, v );
    else c = LoadVobCommand( VisSceneArgs, GD_HEAP_BAB( VobIbSlot ), index, v );
    MatNormalIndex = c.normal;
    MatOrmIndex = c.orm;
    MatDiffuseIndex = c.diffuse;
    MatAlpha = 1.0;
    MatDrawKey = v.x;

    const VobInstance inst = LoadVobInstance( VisVobInst, InstanceStride, c.instance );
    VobWindParams w;
    w.Dir = WindDir;
    w.PlayerPos = WindPlayerPos;
    w.MinHeight = c.windHeights.x;
    w.MaxHeight = c.windHeights.y;

    // The three vertices, as VSMain or VSMainAttach output them. Written out per vertex rather than as an
    // [unroll] loop: DXC's SPIR-V path kept that loop, so the arrays lived in scratch memory indexed by the
    // counter (RGA: 144 B scratch on Vulkan). Constant indices let them stay in registers.
    const GD_HEAP_BAB_T vb = GD_HEAP_BAB( attach ? AttachVbSlot : VobVbSlot );
    float3 wpos[3], wnrm[3];
    float2 uv[3];
    float3 hc[3];   // clip x, y, w
    float clipZ[3];
#define VIS_VOB_VERTEX( k ) \
    { \
        const ResolvedVobVertex rv = ResolveVobVertex( vb, c.tri[k], attach, inst, w ); \
        wpos[k] = rv.wpos; wnrm[k] = rv.wnrm; uv[k] = rv.uv; hc[k] = rv.clip.xyw; clipZ[k] = rv.clip.z; \
    }
    VIS_VOB_VERTEX( 0 )
    VIS_VOB_VERTEX( 1 )
    VIS_VOB_VERTEX( 2 )
#undef VIS_VOB_VERTEX

    float3 b, bdx, bdy;
    VisBarycentrics( input.pos.xy, hc[0], hc[1], hc[2], b, bdx, bdy );

    VS_OUT i;
    const float clipW = dot( b, float3( hc[0].z, hc[1].z, hc[2].z ) );
    i.clip = float4( input.pos.xy, dot( b, float3( clipZ[0], clipZ[1], clipZ[2] ) ) / clipW, clipW );
    i.uv = VisBary3( b, float3( uv[0], 0 ), float3( uv[1], 0 ), float3( uv[2], 0 ) ).xy;
    i.col = inst.color;
    i.wpos = VisBary3( b, wpos[0], wpos[1], wpos[2] );
    i.wnrm = VisBary3( b, wnrm[0], wnrm[1], wnrm[2] );
    i.fogDist = dot( b, float3( distance( wpos[0], CamPosWS ), distance( wpos[1], CamPosWS ), distance( wpos[2], CamPosWS ) ) );
    i.focus = ( inst.gpSlot >> 31u ) ? 2.0f : 0.0f;
    i.light = EngineLightScale( inst.gpSlot );

    // The scroll ShadeVob adds is a constant: the gradients of the raw uv are those of the scrolled one.
    SurfGrad g;
    const float2 e1 = uv[1] - uv[0], e2 = uv[2] - uv[0];
    g.uvDx = bdx.y * e1 + bdx.z * e2;
    g.uvDy = bdy.y * e1 + bdy.z * e2;
    const float3 p1 = wpos[1] - wpos[0], p2 = wpos[2] - wpos[0];
    g.posDx = bdx.y * p1 + bdx.z * p2;
    g.posDy = bdy.y * p1 + bdy.z * p2;

    VIS_MATERIAL_STATS( Flags );   // -VISMATSTATS builds only
    return ShadeVob( i, g );   // .a = GiBounceWeight
}
