// Snow height field around the camera (D3D12SnowShell): select up-facing world triangles (raster from above = height map),
// CSField per-texel depth, CSBlurX/Y slope limit + blur, CSPressX/Y print map; World.hlsl VSSnowField draws the grid.

#include "include/ForwardPlusTypes.hlsl"   // NUM_CSM_CASCADES for ShadowCB
#define SHADOWCB_REGISTER b1
#include "include/ShadowCB.hlsl"
#include "../include/SnowSurface.hlsl"
#include "../include/SnowTracksCore.hlsl"   // StOpenSky
#define SNOW_FIELD_DEFINES
#include "../include/SnowField.hlsl"   // FIELD_* sizes (the field functions follow FieldStat and FieldReach below)

cbuffer SnowShellCB : register( b0 )
{
    float3 ShellCam;
    float  ShellDepth;        // world units (cm) of full snow
    uint   ShellMeshCount;
    uint   ShellCapacity;     // vertices
    uint   ShellGroups;       // groups dispatched; each walks meshes gid, gid + ShellGroups, ...
    uint   ShellRainIndex;    // last frame's rain map
    float2 FieldOrigin;       // the field's minimum x, z (world units)
    float  HeightTop;         // height map depth 0 is this high; depth 1 is HeightRange below it
    float  HeightRange;
    uint   HeightIndex;       // the height map (SRV, normal-Z depth)
    uint   RawUav, RawSrv;    // raw (depth, ground height; -1e9 = no surface)
    uint   TempUav, TempSrv;  // after the horizontal blur
    uint   SnowUav;           // final (snow surface height, depth, baked light); surface -1e9 = none
    uint   ShellStats;        // -SNOWFIELDLOG: count field texels into ShellArgs @24..
    uint   LightIndex;        // the height map's baked light (SRV)
    float4x4 ShellRainViewProj;
    uint   PressTempUav, PressTempSrv, PressUav;   // prints and trenches, smoothed (PRESS_N^2 at the height map's texels)
    uint   GridUav;           // the grid's vertex records (include/SnowField.hlsl SNOW_GRID_RECORDS)
    uint   SnowSrv, PressSrv; // the final field and the press map, read by CSGrid
    uint   CoarseUav, CoarseSrv;   // the coarse press map (COARSE_N^2 at 20 cm, the whole field)
};

#define SHELL_STRIDE   24u       // float3 position, uint baked light (8 bits) << 24 | alpha texture (24 bits), float2 uv
#define SHELL_NO_ALPHA 0xFFFFFFu  // an opaque material: no alpha test

struct WorldMesh
{
    uint   ClusterFirst;
    uint   ClusterCount;
    uint   MaterialIndex;
    uint   FlagsSection;
    float3 Min;
    float3 Max;
};
struct WorldCluster
{
    float3 Min;
    uint   IndexStart;
    float3 Max;
    uint   IndexCount;
};
struct WorldMaterial
{
    uint  Normal;
    uint  Orm;
    uint  Diffuse;
    float NormalStrength;
    uint  Flags;
    uint3 _pad;
};
#define WORLD_MESH_MAIN       1u
#define WORLD_MATERIAL_ALPHA  1u
#define WORLD_MATERIAL_READY  2u   // WorldCull.hlsl: its texture is resident
#define WORLD_DIFFUSE_SLOT_MASK 0xFFFFu   // MaterialFx.hlsl kDiffuseSlotMask: scroll and wave ids sit above the slot

StructuredBuffer<WorldMesh>     Meshes        : register( t0 );
StructuredBuffer<WorldCluster>  Clusters      : register( t1 );
StructuredBuffer<WorldMaterial> Materials     : register( t2 );
ByteAddressBuffer               WorldIndices  : register( t3 );
ByteAddressBuffer               WorldVertices : register( t4 );   // ExVertexStructGPU, 36 B
RWByteAddressBuffer             ShellVertices : register( u0 );   // SHELL_STRIDE (World.hlsl VSSnowHeight)
RWByteAddressBuffer             ShellArgs     : register( u1 );   // D3D12_DRAW_ARGUMENTS @0, counter @16, wanted @20, stats @24

#define SHELL_GROUP 64

float2 UnpackSnorm2x16( uint u )
{
    const int2 s = int2( int( u << 16 ) >> 16, int( u ) >> 16 );
    return max( float2( s ) / 32767.0, -1.0 );
}

float3 OctDecode( float2 e )
{
    float3 n = float3( e.xy, 1.0 - abs( e.x ) - abs( e.y ) );
    const float t = saturate( -n.z );
    n.xy += select( n.xy >= 0.0, -t, t );
    return normalize( n );
}

bool OverField( float3 mn, float3 mx )
{
    return all( mx.xz >= FieldOrigin ) && all( mn.xz <= FieldOrigin + FIELD_SIZE );
}

[numthreads( 1, 1, 1 )]
void CSReset()
{
    ShellArgs.Store4( 0, uint4( 0, 1, 0, 0 ) );
    ShellArgs.Store2( 16, uint2( 0, 0 ) );
    ShellArgs.Store4( 24, uint4( 0, 0, 0, 0 ) );
    ShellArgs.Store2( 40, uint2( 0, 0 ) );
    ShellArgs.Store4( 48, uint4( 0, 0, 0, 0 ) );
    ShellArgs.Store4( 64, uint4( 0, 0, 0, 0 ) );
}

// -SNOWFIELDLOG, when the selection is kept from an earlier frame: the field's counters only
[numthreads( 1, 1, 1 )]
void CSResetStats()
{
    ShellArgs.Store4( 24, uint4( 0, 0, 0, 0 ) );
    ShellArgs.Store2( 40, uint2( 0, 0 ) );
}

// -SNOWFIELDLOG: one atomic per wave. @24 no surface, @28 step, @32 no snow, @36 snow, @40 sheet >= 1 cm, @44 max depth;
// select: @48 meshes, @52 main, @56 over the field, @60 clusters, @64 triangles, @68 with a non-zero vertex, @72 kept
void FieldStat( uint offset, bool hit )
{
    if ( ShellStats == 0u ) return;
    const uint n = WaveActiveCountBits( hit );
    if ( WaveIsFirstLane() && n ) ShellArgs.InterlockedAdd( offset, n );
}

[numthreads( 1, 1, 1 )]
void CSFinalize()
{
    const uint wanted = ShellArgs.Load( 16 );
    ShellArgs.Store4( 0, uint4( min( wanted, ShellCapacity ), 1, 0, 0 ) );
    ShellArgs.Store( 20, wanted );
}

groupshared uint gsCount;
groupshared uint gsBase;

[numthreads( SHELL_GROUP, 1, 1 )]
void CSSelect( uint gid : SV_GroupID, uint lane : SV_GroupIndex )
{
    for ( uint m = gid; m < ShellMeshCount; m += ShellGroups )
    {
        const WorldMesh mesh = Meshes[m];
        // Uniform per group: every lane reads the same mesh and leaves together
        FieldStat( 48, lane == 0 );
        if ( ( mesh.FlagsSection & WORLD_MESH_MAIN ) == 0u ) continue;
        FieldStat( 52, lane == 0 );
        if ( !OverField( mesh.Min, mesh.Max ) ) continue;
        FieldStat( 56, lane == 0 );
        // Alpha-tested materials are alpha-tested in the height map too (World.hlsl PSSnowHeight), once their texture is in
        // An alpha-tested mesh waits for its texture (whole, it would lay a slab over a leaf card)
        const WorldMaterial mat = Materials[mesh.MaterialIndex];
        if ( ( mat.Flags & WORLD_MATERIAL_ALPHA ) && !( mat.Flags & WORLD_MATERIAL_READY ) ) continue;
        const uint alphaTex = ( mat.Flags & WORLD_MATERIAL_ALPHA ) ? mat.Diffuse & WORLD_DIFFUSE_SLOT_MASK : SHELL_NO_ALPHA;
        for ( uint c = 0; c < mesh.ClusterCount; ++c )
        {
            const WorldCluster cl = Clusters[mesh.ClusterFirst + c];
            if ( !OverField( cl.Min, cl.Max ) ) continue;
            FieldStat( 60, lane == 0 );
            const uint tris = cl.IndexCount / 3u;
            const uint rounds = ( tris + SHELL_GROUP - 1 ) / SHELL_GROUP;
            for ( uint r = 0; r < rounds; ++r )
            {
                const uint t = r * SHELL_GROUP + lane;
                float3 p[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx };
                float light[3] = { 0.0, 0.0, 0.0 };
                float2 uv[3] = { 0.0.xx, 0.0.xx, 0.0.xx };
                bool keep = false;
                if ( t < tris )
                {
                    const uint3 idx = WorldIndices.Load3( ( cl.IndexStart + t * 3u ) * 4u );
                    float3 nsum = 0.0.xxx;
                    [unroll] for ( int k = 0; k < 3; ++k )
                    {
                        const uint a = idx[k] * 36u;
                        p[k] = asfloat( WorldVertices.Load3( a ) );
                        nsum += OctDecode( UnpackSnorm2x16( WorldVertices.Load( a + 12u ) ) );
                        light[k] = float( ( WorldVertices.Load( a + 32u ) >> 8 ) & 0xffu ) / 255.0;
                        uv[k] = asfloat( WorldVertices.Load2( a + 20u ) );
                    }
                    const float3 fn = cross( p[1] - p[0], p[2] - p[0] );
                    const float len = length( fn );
                    // Faces up by its vertex normals (Gothic winds both ways): ceilings stay out of the height map
                    const float up = len > 0.0 ? ( dot( fn, nsum ) >= 0.0 ? fn.y : -fn.y ) / len : 0.0;
                    keep = up >= FIELD_MIN_UP && OverField( min( p[0], min( p[1], p[2] ) ), max( p[0], max( p[1], p[2] ) ) );
                }
                FieldStat( 64, t < tris );
                FieldStat( 68, t < tris && any( p[0] != 0.0 ) );
                FieldStat( 72, keep );
                const uint count = keep ? 3u : 0u;

                if ( lane == 0 ) gsCount = 0u;
                GroupMemoryBarrierWithGroupSync();
                uint local = 0u;
                if ( count ) InterlockedAdd( gsCount, count, local );
                GroupMemoryBarrierWithGroupSync();
                if ( lane == 0 )
                {
                    uint base = 0u;
                    if ( gsCount ) ShellArgs.InterlockedAdd( 16, gsCount, base );
                    gsBase = base;
                }
                GroupMemoryBarrierWithGroupSync();
                if ( count == 0u ) continue;
                const uint at = gsBase + local;
                if ( at + count > ShellCapacity )
                {
                    // Whatever of the range still fits becomes degenerate; CSFinalize clamps the count to the capacity
                    for ( uint i = at; i < ShellCapacity; ++i ) { ShellVertices.Store4( i * SHELL_STRIDE, 0u.xxxx ); ShellVertices.Store2( i * SHELL_STRIDE + 16u, 0u.xx ); }
                    continue;
                }
                [unroll] for ( int k = 0; k < 3; ++k )
                {
                    const uint lightTex = ( uint( saturate( light[k] ) * 255.0 + 0.5 ) << 24 ) | alphaTex;
                    ShellVertices.Store4( ( at + k ) * SHELL_STRIDE, uint4( asuint( p[k] ), lightTex ) );
                    ShellVertices.Store2( ( at + k ) * SHELL_STRIDE + 16u, asuint( uv[k] ) );
                }
            }
        }
    }
}

// Open sky over p from the rain map, 3x3 taps, none where something lies just above (an attic roof)
float FieldReach( float3 p )
{
    Texture2D<float> rainMap = GD_HEAP( ShellRainIndex );
    uint w, h;
    rainMap.GetDimensions( w, h );
    const float zPerWorld = length( float3( ShellRainViewProj._13, ShellRainViewProj._23, ShellRainViewProj._33 ) );
    return StOpenSky( rainMap, ShellRainViewProj, p + float3( 0.0, 10.0, 0.0 ), 0.0001 + 20.0 * zPerWorld, float2( w, h ) );
}

#define SNOW_FIELD_COMPUTE
#define SNOW_FIELD_PRINTS_VALID ( SnowPrintIndex != 0xffffffffu )
#define SNOW_FIELD_PRINT_MAP GD_HEAP( SnowPrintIndex )
#include "../include/SnowField.hlsl"

[numthreads( 8, 8, 1 )]
void CSField( uint2 t : SV_DispatchThreadID )
{
    RWTexture2D<float2> raw = GD_HEAP( RawUav );
    Texture2D<float> heights = GD_HEAP( HeightIndex );
    raw[t] = SnowFieldRaw( heights, t );
}

[numthreads( 8, 8, 1 )]
void CSBlurX( uint2 t : SV_DispatchThreadID )
{
    Texture2D<float2> src = GD_HEAP( RawSrv );
    RWTexture2D<float2> dst = GD_HEAP( TempUav );
    dst[t] = FieldPass( src, int2( t ), int2( 1, 0 ) );
}

[numthreads( 8, 8, 1 )]
void CSBlurY( uint2 t : SV_DispatchThreadID )
{
    Texture2D<float2> src = GD_HEAP( TempSrv );
    RWTexture2D<float4> dst = GD_HEAP( SnowUav );
    Texture2D<float> light = GD_HEAP( LightIndex );
    float sum;
    bool valid;
    dst[t] = SnowFieldFinal( src, light, t, sum, valid );
    FieldStat( 40, valid && sum >= 1.0 );
    if ( ShellStats != 0u && valid )
    {
        const float m = WaveActiveMax( sum );
        if ( WaveIsFirstLane() ) ShellArgs.InterlockedMax( 44, asuint( max( m, 0.0 ) ) );
    }
}

[numthreads( 8, 8, 1 )]
void CSPressX( uint2 t : SV_DispatchThreadID )
{
    Texture2D<float> heights = GD_HEAP( HeightIndex );
    RWTexture2D<float> dst = GD_HEAP( PressTempUav );
    dst[t] = SnowPressAcross( heights, t );
}

[numthreads( 8, 8, 1 )]
void CSPressY( uint2 t : SV_DispatchThreadID )
{
    Texture2D<float> src = GD_HEAP( PressTempSrv );
    RWTexture2D<float> dst = GD_HEAP( PressUav );
    dst[t] = SnowPressDown( src, t );
}

[numthreads( 8, 8, 1 )]
void CSPressCoarse( uint2 t : SV_DispatchThreadID )
{
    Texture2D<float> heights = GD_HEAP( HeightIndex );
    RWTexture2D<float> dst = GD_HEAP( CoarseUav );
    dst[t] = SnowPressCoarse( heights, t );
}

// The grid's vertices, once per frame, for every pass that draws the sheet (World.hlsl VSSnowField)
#define SNOW_FIELD_GRID
#define SNOW_GRID_FIELD GD_HEAP( SnowSrv )
#define SNOW_GRID_PRESS_MAP GD_HEAP( PressSrv )
#define SNOW_GRID_PRESS_COARSE GD_HEAP( CoarseSrv )
#define SNOW_GRID_ORIGIN FieldOrigin
#define SNOW_GRID_CAM ShellCam
#include "../include/SnowField.hlsl"

[numthreads( 64, 1, 1 )]
void CSGrid( uint r : SV_DispatchThreadID )
{
    if ( r >= SNOW_GRID_RECORDS ) return;
    float4 r0, r1, r2;
    SnowGridBuildVertex( r, r0, r1, r2 );
    RWByteAddressBuffer records = GD_HEAP( GridUav );
    records.Store4( r * SNOW_GRID_STRIDE, asuint( r0 ) );
    records.Store4( r * SNOW_GRID_STRIDE + 16u, asuint( r1 ) );
    records.Store4( r * SNOW_GRID_STRIDE + 32u, asuint( r2 ) );
}
