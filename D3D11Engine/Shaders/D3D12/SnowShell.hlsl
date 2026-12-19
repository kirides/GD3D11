// Snow height field around the camera (D3D12SnowShell): select up-facing world triangles (raster from above = height map),
// CSField per-texel depth, CSBlurX/Y slope limit + blur, CSPressX/Y print map; World.hlsl VSSnowField draws the grid.

#include "include/ForwardPlusTypes.hlsl"   // NUM_CSM_CASCADES for ShadowCB
#define SHADOWCB_REGISTER b1
#include "include/ShadowCB.hlsl"
#include "../include/SnowSurface.hlsl"
#include "../include/SnowTracksCore.hlsl"   // StOpenSky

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
    uint   ShellPad;
};

#define FIELD_N        512u      // depth field texels a side (10 cm)
#define HEIGHT_N       1024u     // height map texels a side (5 cm)
#define FIELD_SIZE     5120.0    // world units a side
#define FIELD_TEXEL    ( FIELD_SIZE / FIELD_N )
#define HEIGHT_TEXEL   ( FIELD_SIZE / HEIGHT_N )
#define FIELD_MIN_UP   0.2       // triangles flatter than this (by their vertex normals' side) are drawn into the height map
#define FIELD_DROP     20.0      // a neighbour this much off the local slope is a drop (eave, ledge) or a rise
#define FIELD_ROUND    40.0      // the snow rounds off over this distance toward a drop
#define FIELD_RISE     20.0      // ...and over this one toward a rise (a wall, the drip line under an overhang)
#define SHELL_STRIDE   16u       // float3 position, float baked light
#define PRESS_N        256u      // the press map: height texels PRESS_BASE .. + PRESS_N, 12.8 m around the camera
#define PRESS_BASE     384       // the camera sits at height texel 512..513 (the field origin is snapped below it)
#define FIELD_STEP     30.0      // height steps inside a 10 cm texel beyond this: no snow surface there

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
                    for ( uint i = at; i < ShellCapacity; ++i ) ShellVertices.Store4( i * SHELL_STRIDE, 0u.xxxx );
                    continue;
                }
                [unroll] for ( int k = 0; k < 3; ++k ) ShellVertices.Store4( ( at + k ) * SHELL_STRIDE, asuint( float4( p[k], light[k] ) ) );
            }
        }
    }
}

// ---- The depth field ------------------------------------------------------------------------------------------------

float HeightAt( Texture2D<float> heights, int2 t )
{
    const float d = heights.Load( int3( clamp( t, 0, int( HEIGHT_N ) - 1 ), 0 ) );
    return d >= 1.0 ? -1.0e9 : HeightTop - d * HeightRange;   // nothing drawn: far below everything
}

float2 FieldTexelXZ( uint2 t, float texel )
{
    return float2( FieldOrigin.x + ( t.x + 0.5 ) * texel, FieldOrigin.y + FIELD_SIZE - ( t.y + 0.5 ) * texel );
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

static const int2 kDirs[8] = { int2( -1, -1 ), int2( 0, -1 ), int2( 1, -1 ), int2( -1, 0 ), int2( 1, 0 ), int2( -1, 1 ), int2( 0, 1 ), int2( 1, 1 ) };

[numthreads( 8, 8, 1 )]
void CSField( uint2 t : SV_DispatchThreadID )
{
    RWTexture2D<float2> raw = GD_HEAP( RawUav );
    Texture2D<float> heights = GD_HEAP( HeightIndex );
    const int2 h0 = int2( t * 2u );   // the 2x2 height texels under this field texel
    const float a = HeightAt( heights, h0 ), b = HeightAt( heights, h0 + int2( 1, 0 ) );
    const float c = HeightAt( heights, h0 + int2( 0, 1 ) ), d = HeightAt( heights, h0 + int2( 1, 1 ) );
    const float hMax = max( max( a, b ), max( c, d ) ), hMin = min( min( a, b ), min( c, d ) );
    FieldStat( 24, hMin < -1.0e8 );
    FieldStat( 28, hMin >= -1.0e8 && hMax - hMin > FIELD_STEP );
    if ( hMin < -1.0e8 || hMax - hMin > FIELD_STEP ) { raw[t] = float2( 0.0, -1.0e9 ); return; }
    const float y = ( a + b + c + d ) * 0.25;
    const float2 xz = FieldTexelXZ( t, FIELD_TEXEL );
    const float3 p = float3( xz.x, y, xz.y );

    // Slope (rise per unit along +x, +z) from the height map; a step nearby counts as flat here
    const float gx = HeightAt( heights, h0 + int2( 3, 0 ) ) - HeightAt( heights, h0 + int2( -2, 0 ) );
    const float gz = HeightAt( heights, h0 + int2( 0, -2 ) ) - HeightAt( heights, h0 + int2( 0, 3 ) );
    const float2 g = float2( abs( gx ) < FIELD_STEP * 2.0 ? gx : 0.0, abs( gz ) < FIELD_STEP * 2.0 ? gz : 0.0 ) / ( 5.0 * HEIGHT_TEXEL );
    const float3 n = normalize( float3( -g.x, 1.0, -g.y ) );

    const float cover = SnowCover * ( 1.0 - SnowHeatMelt( SnowHeat, p ) );
    const float base = cover * FieldReach( p ) * SnowGroundSlope( n.y );
    const float patch = SnowPatchNoiseFrom( p, ShellCam );
    const float amount = SnowFromBase( base, patch );
    FieldStat( 32, amount <= 0.0 );
    FieldStat( 36, amount > 0.0 );
    if ( amount <= 0.0 ) { raw[t] = float2( 0.0, y ); return; }

    // Nearest drop and rise off the local slope, in eight directions at four distances
    float drop = FIELD_ROUND, rise = FIELD_RISE;
    [unroll] for ( int s = 1; s <= 4; ++s )
    {
        const float dist = FIELD_ROUND * s / 4.0;
        const int k = int( round( dist / HEIGHT_TEXEL ) );
        [unroll] for ( int dir = 0; dir < 8; ++dir )
        {
            const float2 off = float2( kDirs[dir].x, -kDirs[dir].y ) * ( k * HEIGHT_TEXEL );
            const float dh = HeightAt( heights, h0 + kDirs[dir] * k ) - ( y + dot( g, off ) );
            if ( dh < -FIELD_DROP ) drop = min( drop, dist );
            if ( dh > FIELD_DROP ) rise = min( rise, dist );
        }
    }
    const float rounded = smoothstep( 0.0, FIELD_ROUND, drop ) * smoothstep( 0.0, FIELD_RISE, rise );
    // Drift relief: the snow piles up a little in the noise crests (the shading's own drift field)
    const float relief = SnowValueNoise( xz * SNOW_DRIFT_SCALE0 + float2( y * 0.004, 3.7 ) ) * 0.6
        + SnowValueNoise( xz * SNOW_DRIFT_SCALE1 + float2( 41.0, y * 0.01 ) ) * 0.4;
    // The depth grows with the cover, and over a band three times the pattern's edge: patches thin out, no slabs
    const float taper = smoothstep( 0.0, 1.0, saturate( ( base * 1.2 - patch * 0.9 ) / ( SNOW_EDGE * 3.0 ) ) );
    raw[t] = float2( ShellDepth * saturate( SnowCover ) * taper * rounded * lerp( 0.8, 1.2, relief ), y );
}

static const float kBlur[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };
#define FIELD_SLOPE  8.0   // the snow drops at most this much per 10 cm texel (about 40 degrees): no walls at melt rings
#define FIELD_REACH  12    // texels each way the slope limit looks (96 cm of drop)
#define FIELD_EDGE_SLOPE 4.0   // ...and toward an edge, so far grid levels (32 cm cells) don't end in a tall face

// One axis of the field: the depth limited to a slope away from lower snow (min-plus), then smoothed. dir = (1,0) or
// (0,1). x = depth, y = ground height (-1e9: none); a ground jump beyond FIELD_STEP between neighbours is an edge.
bool FieldLinked( float2 a, float2 b ) { return a.y > -1.0e8 && b.y > -1.0e8 && abs( a.y - b.y ) <= FIELD_STEP; }

float2 FieldPass( Texture2D<float2> src, int2 t, int2 dir )
{
    float2 row[2 * ( FIELD_REACH + 2 ) + 1];
    [unroll] for ( int i = 0; i < 2 * ( FIELD_REACH + 2 ) + 1; ++i )
        row[i] = src.Load( int3( clamp( t + dir * ( i - FIELD_REACH - 2 ), 0, int( FIELD_N ) - 1 ), 0 ) );
    const int mid = FIELD_REACH + 2;
    const float2 c = row[mid];
    const bool linkL1 = FieldLinked( row[mid], row[mid - 1] ), linkR1 = FieldLinked( row[mid], row[mid + 1] );
    const bool reach[5] = { linkL1 && FieldLinked( row[mid - 1], row[mid - 2] ), linkL1, true, linkR1, linkR1 && FieldLinked( row[mid + 1], row[mid + 2] ) };
    // The last grid cell before an edge stays at the ground (under the sink): coarse cells grow with distance
    // (4 cm doubling per level, about distance / 64), and their staircase outline would show over the surface
    const float2 fromCam = abs( FieldTexelXZ( uint2( t ), FIELD_TEXEL ) - ShellCam.xz );
    const float band = 1.0 + max( fromCam.x, fromCam.y ) / ( 64.0 * FIELD_TEXEL );
    float sum = 0.0;
    [unroll] for ( int k = -2; k <= 2; ++k )
    {
        const int at = mid + k;
        if ( !reach[k + 2] ) { sum += kBlur[k + 2] * c.x; continue; }   // across an edge: this side's own depth
        // Outward each way up to the first edge, which counts as no snow: the sheet slopes down to an eave or a curb
        float d = row[at].x;
        bool openL = true, openR = true;
        [unroll] for ( int j = 1; j <= FIELD_REACH; ++j )
        {
            const bool okL = openL && FieldLinked( row[at - j + 1], row[at - j] );
            const bool okR = openR && FieldLinked( row[at + j - 1], row[at + j] );
            if ( openL ) d = min( d, okL ? row[at - j].x + j * FIELD_SLOPE : max( j - band, 0.0 ) * FIELD_EDGE_SLOPE );
            if ( openR ) d = min( d, okR ? row[at + j].x + j * FIELD_SLOPE : max( j - band, 0.0 ) * FIELD_EDGE_SLOPE );
            openL = okL;
            openR = okR;
        }
        sum += kBlur[k + 2] * d;
    }
    return float2( sum, c.y );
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
    const float2 c = FieldPass( src, int2( t ), int2( 0, 1 ) );
    const float sum = c.x;
    const int2 h0 = int2( t * 2u );
    Texture2D<float> light = GD_HEAP( LightIndex );
    const float l = ( light.Load( int3( h0, 0 ) ) + light.Load( int3( h0 + int2( 1, 0 ), 0 ) ) + light.Load( int3( h0 + int2( 0, 1 ), 0 ) )
        + light.Load( int3( h0 + int2( 1, 1 ), 0 ) ) ) * 0.25;
    const bool valid = c.y > -1.0e8;
    dst[t] = valid ? float4( c.y + sum, sum, l, 0.0 ) : float4( -1.0e9, 0.0, l, 0.0 );
    FieldStat( 40, valid && sum >= 1.0 );
    if ( ShellStats != 0u && valid )
    {
        const float m = WaveActiveMax( sum );
        if ( WaveIsFirstLane() ) ShellArgs.InterlockedMax( 44, asuint( max( m, 0.0 ) ) );
    }
}

// ---- The press map: prints and trenches as a surface offset (SnowPrintHeight: rim > 0, trough down to -1), smoothed over
// ~5 cm so the grid's vertices don't alias a deep print's hard wall into notches -------------------------------------

static const float kPress[7] = { 1.0 / 64.0, 6.0 / 64.0, 15.0 / 64.0, 20.0 / 64.0, 15.0 / 64.0, 6.0 / 64.0, 1.0 / 64.0 };

float PrintPressAt( Texture2D<float> heights, int2 h )
{
    h = clamp( h, 0, int( HEIGHT_N ) - 1 );
    const float ground = HeightAt( heights, h );
    if ( SnowPrintIndex == 0xffffffffu || ground < -1.0e8 ) return 0.0;
    Texture2D<uint> map = GD_HEAP( SnowPrintIndex );
    const float2 xz = FieldTexelXZ( uint2( h ), HEIGHT_TEXEL );
    const float2 t = xz / SNOW_PRINT_TEXEL - 0.5;
    const float2 cell = floor( t );
    const int2 i0 = int2( cell );
    if ( any( i0 < SnowPrintOrigin ) || any( i0 + 1 >= SnowPrintOrigin + SNOW_PRINT_N ) ) return 0.0;
    const float2 f = t - cell;
    const float d = lerp( lerp( SnowPrintAt( map, i0, ground, SnowPrintFill ), SnowPrintAt( map, i0 + int2( 1, 0 ), ground, SnowPrintFill ), f.x ),
        lerp( SnowPrintAt( map, i0 + int2( 0, 1 ), ground, SnowPrintFill ), SnowPrintAt( map, i0 + int2( 1, 1 ), ground, SnowPrintFill ), f.x ), f.y );
    return SnowPrintHeight( d );
}

[numthreads( 8, 8, 1 )]
void CSPressX( uint2 t : SV_DispatchThreadID )
{
    Texture2D<float> heights = GD_HEAP( HeightIndex );
    RWTexture2D<float> dst = GD_HEAP( PressTempUav );
    const int2 h = int2( t ) + PRESS_BASE;
    float sum = 0.0;
    [unroll] for ( int k = -3; k <= 3; ++k ) sum += kPress[k + 3] * PrintPressAt( heights, h + int2( k, 0 ) );
    dst[t] = sum;
}

[numthreads( 8, 8, 1 )]
void CSPressY( uint2 t : SV_DispatchThreadID )
{
    Texture2D<float> src = GD_HEAP( PressTempSrv );
    RWTexture2D<float> dst = GD_HEAP( PressUav );
    float sum = 0.0;
    [unroll] for ( int k = -3; k <= 3; ++k ) sum += kPress[k + 3] * src.Load( int3( t.x, clamp( int( t.y ) + k, 0, int( PRESS_N ) - 1 ), 0 ) );
    dst[t] = sum;
}
