// Snow height field around the camera, shared by D3D12/Vulkan (D3D12/SnowShell.hlsl, D3D12/World.hlsl) and D3D11
// (CS_SnowField.hlsl, VS_SnowGrid.hlsl). The includer supplies the resources and frame constants listed per part.

// The field's sizes: with SNOW_FIELD_DEFINES alone (for code ahead of the field functions) or with SNOW_FIELD_COMPUTE
#if ( defined( SNOW_FIELD_DEFINES ) || defined( SNOW_FIELD_COMPUTE ) ) && !defined( SNOW_FIELD_DEFINES_DONE )
#define SNOW_FIELD_DEFINES_DONE
#define FIELD_N        512u      // depth field texels a side (10 cm)
#define HEIGHT_N       1024u     // height map texels a side (5 cm)
#define FIELD_SIZE     5120.0    // world units a side
#define FIELD_TEXEL    ( FIELD_SIZE / FIELD_N )
#define HEIGHT_TEXEL   ( FIELD_SIZE / HEIGHT_N )
#define FIELD_MIN_UP   0.2       // triangles flatter than this (by their vertex normals' side) are drawn into the height map
#define FIELD_DROP     20.0      // a neighbour this much off the local slope is a drop (eave, ledge) or a rise
#define FIELD_ROUND    40.0      // the snow rounds off over this distance toward a drop
#define FIELD_RISE     20.0      // ...and over this one toward a rise (a wall, the drip line under an overhang)
#define PRESS_N        256u      // the press map: height texels PRESS_BASE .. + PRESS_N, 12.8 m around the camera
#define PRESS_BASE     384       // the camera sits at height texel 512..513 (the field origin is snapped below it)
#define COARSE_N       256u      // the coarse press map: the whole field at 20 cm (4 x 4 height texels each)
#define COARSE_STEP    4u
#define FIELD_STEP     30.0      // height steps inside a 10 cm texel beyond this: no snow surface there
#define FIELD_FOLIAGE  30.0      // alpha-tested texels with a hole this near (world units) are foliage

// The height map's alpha test for alpha-tested materials: a cut-out texel lets the surface below show through, and
// so does the foliage of a leaf or branch card. Its leaves and twigs are too small for a 10 cm snow sheet (it built
// grey slabs with stepped edges over the whole card); they keep the flat snow, which follows the alpha. A texel is
// kept only with solid alpha all round it out to FIELD_FOLIAGE in the world (two rings of eight taps, stepped with
// the UV's screen derivatives, at mip 0: a texture may not have its mips yet, and a coarser mip blurs the holes
// between twigs shut). True inside a ground texture with a ragged edge, hardly ever among leaves and branches.
// duvdx/duvdy: ddx/ddy of uv, taken in uniform control flow.
bool SnowHeightAlphaKeep( Texture2D tex, SamplerState s, float2 uv, float2 duvdx, float2 duvdy )
{
    if ( tex.SampleLevel( s, uv, 0.0 ).a < 0.5 ) return false;
    bool solid = true;
    [unroll] for ( int k = 0; k < 16; ++k )
    {
        float2 d;
        sincos( float( k ) * 0.785398 + ( k >= 8 ? 0.392699 : 0.0 ), d.y, d.x );
        d *= ( k >= 8 ? 1.0 : 0.5 ) * FIELD_FOLIAGE / HEIGHT_TEXEL;
        solid = solid && tex.SampleLevel( s, uv + duvdx * d.x + duvdy * d.y, 0.0 ).a >= 0.5;
    }
    return solid;
}
#endif

#if defined( SNOW_FIELD_COMPUTE ) && !defined( SNOW_FIELD_COMPUTE_DONE )
#define SNOW_FIELD_COMPUTE_DONE
// The field passes. Before this include: SnowSurface.hlsl + SnowTracksCore.hlsl; the constants ShellCam, ShellDepth,
// FieldOrigin, HeightTop, HeightRange, SnowCover, SnowHeat, SnowPrintFill, SnowPrintOrigin; FieldStat( offset, hit ),
// FieldReach( p ) (open sky over p); SNOW_FIELD_PRINTS_VALID and SNOW_FIELD_PRINT_MAP (the footprint map).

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

static const int2 kDirs[8] = { int2( -1, -1 ), int2( 0, -1 ), int2( 1, -1 ), int2( -1, 0 ), int2( 1, 0 ), int2( -1, 1 ), int2( 0, 1 ), int2( 1, 1 ) };

// The raw field texel t: (depth, ground height; -1e9 = no surface)
float2 SnowFieldRaw( Texture2D<float> heights, uint2 t )
{
    const int2 h0 = int2( t * 2u );   // the 2x2 height texels under this field texel
    const float a = HeightAt( heights, h0 ), b = HeightAt( heights, h0 + int2( 1, 0 ) );
    const float c = HeightAt( heights, h0 + int2( 0, 1 ) ), d = HeightAt( heights, h0 + int2( 1, 1 ) );
    const float hMax = max( max( a, b ), max( c, d ) ), hMin = min( min( a, b ), min( c, d ) );
    FieldStat( 24, hMin < -1.0e8 );
    FieldStat( 28, hMin >= -1.0e8 && hMax - hMin > FIELD_STEP );
    if ( hMin < -1.0e8 || hMax - hMin > FIELD_STEP ) return float2( 0.0, -1.0e9 );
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
    if ( amount <= 0.0 ) return float2( 0.0, y );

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
    return float2( ShellDepth * saturate( SnowCover ) * taper * rounded * lerp( 0.8, 1.2, relief ), y );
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

// The final field texel t from the across-blurred field: (snow surface height, depth, baked light); surface -1e9 = none
float4 SnowFieldFinal( Texture2D<float2> src, Texture2D<float> light, uint2 t, out float sum, out bool valid )
{
    const float2 c = FieldPass( src, int2( t ), int2( 0, 1 ) );
    sum = c.x;
    const int2 h0 = int2( t * 2u );
    const float l = ( light.Load( int3( h0, 0 ) ) + light.Load( int3( h0 + int2( 1, 0 ), 0 ) ) + light.Load( int3( h0 + int2( 0, 1 ), 0 ) )
        + light.Load( int3( h0 + int2( 1, 1 ), 0 ) ) ) * 0.25;
    valid = c.y > -1.0e8;
    return valid ? float4( c.y + sum, sum, l, 0.0 ) : float4( -1.0e9, 0.0, l, 0.0 );
}

// ---- The press map: prints and trenches as a surface offset (SnowPrintHeight: rim > 0, trough down to -1), smoothed over
// ~5 cm so the grid's vertices don't alias a deep print's hard wall into notches -------------------------------------

static const float kPress[7] = { 1.0 / 64.0, 6.0 / 64.0, 15.0 / 64.0, 20.0 / 64.0, 15.0 / 64.0, 6.0 / 64.0, 1.0 / 64.0 };

float PrintPressAt( Texture2D<float> heights, int2 h )
{
    h = clamp( h, 0, int( HEIGHT_N ) - 1 );
    const float ground = HeightAt( heights, h );
    if ( !SNOW_FIELD_PRINTS_VALID || ground < -1.0e8 ) return 0.0;
    Texture2D<uint> map = SNOW_FIELD_PRINT_MAP;
    const float2 xz = FieldTexelXZ( uint2( h ), HEIGHT_TEXEL );
    const float2 t = xz / SNOW_PRINT_TEXEL - 0.5;
    const float2 cell = floor( t );
    const int2 i0 = int2( cell );
    if ( any( i0 < SnowPrintOrigin ) || any( i0 + 1 >= SnowPrintOrigin + SNOW_PRINT_N ) ) return 0.0;
    const float2 f = t - cell;
    const float d = lerp( lerp( SnowPrintAt( map, i0, ground, SnowPrintFill ), SnowPrintAt( map, i0 + int2( 1, 0 ), ground, SnowPrintFill ), f.x ),
        lerp( SnowPrintAt( map, i0 + int2( 0, 1 ), ground, SnowPrintFill ), SnowPrintAt( map, i0 + int2( 1, 1 ), ground, SnowPrintFill ), f.x ), f.y );
    if ( d <= 0.0 ) return 0.0;
    // Trodden snow is not a clean cast: the pushed-up rim breaks into clumps (~12 cm) and the floor is trampled
    // uneven (~8 cm), both static in the world so they never crawl
    const float clumps = SnowValueNoise( xz * ( 1.0 / 12.0 ) );
    const float trampled = SnowValueNoise( xz * ( 1.0 / 8.0 ) + float2( 17.3, 5.1 ) );
    return SNOW_PRINT_RIM_HEIGHT * SnowPrintRim( d ) * ( 0.35 + 1.5 * clumps )
        - SnowPrintTrough( d ) * ( 0.88 + 0.24 * trampled );
}

// The press map, across (texel t) and down
float SnowPressAcross( Texture2D<float> heights, uint2 t )
{
    const int2 h = int2( t ) + PRESS_BASE;
    float sum = 0.0;
    [unroll] for ( int k = -3; k <= 3; ++k ) sum += kPress[k + 3] * PrintPressAt( heights, h + int2( k, 0 ) );
    return sum;
}

float SnowPressDown( Texture2D<float> src, uint2 t )
{
    float sum = 0.0;
    [unroll] for ( int k = -3; k <= 3; ++k ) sum += kPress[k + 3] * src.Load( int3( t.x, clamp( int( t.y ) + k, 0, int( PRESS_N ) - 1 ), 0 ) );
    return sum;
}

// The coarse press map (texel t, 20 cm): the mean of 2 x 2 taps 10 cm apart, so a trench far away keeps its depth
// on the coarser grid levels where the fine map does not reach. The field origin moves in whole metres, so its
// texels stay put in the world.
float SnowPressCoarse( Texture2D<float> heights, uint2 t )
{
    const int2 h0 = int2( t * COARSE_STEP ) + 1;
    return 0.25 * ( PrintPressAt( heights, h0 ) + PrintPressAt( heights, h0 + int2( 2, 0 ) )
        + PrintPressAt( heights, h0 + int2( 0, 2 ) ) + PrintPressAt( heights, h0 + int2( 2, 2 ) ) );
}
#endif // SNOW_FIELD_COMPUTE

// The grid's sizes: with SNOW_FIELD_DEFINES, SNOW_FIELD_GRID or SNOW_FIELD_GRID_DRAW
#if ( defined( SNOW_FIELD_DEFINES ) || defined( SNOW_FIELD_GRID ) || defined( SNOW_FIELD_GRID_DRAW ) ) && !defined( SNOW_GRID_DEFINES_DONE )
#define SNOW_GRID_DEFINES_DONE
#define SNOW_FIELD_N      512
#define SNOW_HEIGHT_N     1024
#define SNOW_FIELD_SIZE   5120.0
#define SNOW_FIELD_STEP   30.0     // field texels further apart in height than this don't blend (a wall, an eave)
#define SNOW_GRID_N       128      // quads a side per level
#define SNOW_GRID_LEVELS  4
#define SNOW_GRID_CELL    4.0      // level 0's quad size; each level doubles it
#define SNOW_GRID_SINK    3.0      // the sheet sits this far down, so thin snow fades into the ground's flat snow
#define SNOW_GRID_PRESS   0.85     // share of the depth a full print presses down
#define SNOW_COARSE_N     256      // SnowShell.hlsl COARSE_N: the whole field at 20 cm
#define SNOW_PRESS_FINE_BAND   150.0   // the fine press map hands over to the coarse one over this band inside its edge
#define SNOW_PRESS_COARSE_BAND 500.0   // ...and the coarse one fades out over this band inside the field's edge
#define SNOW_PRESS_N      256      // SnowShell.hlsl PRESS_N, PRESS_BASE
#define SNOW_PRESS_BASE   384
#define SNOW_GRID_VERTICES ( SNOW_GRID_LEVELS * SNOW_GRID_N * SNOW_GRID_N * 6 )
#define SNOW_GRID_VN      ( SNOW_GRID_N + 1 )   // lattice points a side per level
#define SNOW_GRID_RECORDS ( SNOW_GRID_LEVELS * SNOW_GRID_VN * SNOW_GRID_VN )
#define SNOW_GRID_STRIDE  48u
#endif

#if defined( SNOW_FIELD_GRID ) && !defined( SNOW_FIELD_GRID_DONE )
#define SNOW_FIELD_GRID_DONE
// Building the grid's vertex records over the field. Before this include: SNOW_GRID_FIELD (Texture2D<float4>: surface,
// depth, light), SNOW_GRID_PRESS_MAP and SNOW_GRID_PRESS_COARSE (Texture2D<float>), SNOW_GRID_ORIGIN (float2: the
// field's minimum x, z), SNOW_GRID_CAM (float3).

float SnowPressBilinear( Texture2D<float> map, float2 t, int n )
{
    const float2 c = floor( t );
    const int2 i0 = clamp( int2( c ), 0, n - 2 );
    const float2 f = saturate( t - float2( i0 ) );
    return lerp( lerp( map.Load( int3( i0, 0 ) ), map.Load( int3( i0 + int2( 1, 0 ), 0 ) ), f.x ),
        lerp( map.Load( int3( i0 + int2( 0, 1 ), 0 ) ), map.Load( int3( i0 + int2( 1, 1 ), 0 ) ), f.x ), f.y );
}

// x = surface height, y = depth, z = 1 where the field has a surface: bilinear over the texels that have one, none
// where those texels sit at different levels
float3 SnowFieldAt( float2 xz )
{
    Texture2D<float4> field = SNOW_GRID_FIELD;
    const float2 origin = SNOW_GRID_ORIGIN;
    const float2 t = float2( xz.x - origin.x, origin.y + SNOW_FIELD_SIZE - xz.y ) * ( SNOW_FIELD_N / SNOW_FIELD_SIZE ) - 0.5;
    const float2 c = floor( t );
    const float2 f = t - c;
    float wsum = 0.0, surface = 0.0, depth = 0.0, lo = 1.0e9, hi = -1.0e9;
    [unroll] for ( int k = 0; k < 4; ++k )
    {
        const int2 o = int2( k & 1, k >> 1 );
        const int2 i = int2( c ) + o;
        const float w = ( o.x != 0 ? f.x : 1.0 - f.x ) * ( o.y != 0 ? f.y : 1.0 - f.y );
        if ( w <= 0.0 || any( i < 0 ) || any( i >= SNOW_FIELD_N ) ) continue;
        const float2 v = field.Load( int3( i, 0 ) ).xy;
        if ( v.x < -1.0e8 ) continue;
        wsum += w;
        surface += w * v.x;
        depth += w * v.y;
        lo = min( lo, v.x );
        hi = max( hi, v.x );
    }
    if ( wsum <= 0.0 || hi - lo > SNOW_FIELD_STEP ) return float3( 0.0, 0.0, 0.0 );
    return float3( surface / wsum, depth / wsum, 1.0 );
}

// How far prints and trenches move the sheet at xz (down in the trough, up on the rim): the fine press map (5 cm,
// +-6.4 m) near the camera, handing over to the coarse one (20 cm, the whole field) over a wide band inside its
// edge, and that one fading out over metres inside the field's edge. Both are fixed in the world and filtered, so a
// trench neither pops nor swims as the camera walks away from it; past the field only its shading remains.
float SnowGridPress( float2 xz, float depth )
{
    if ( depth <= 0.0 ) return 0.0;
    const float2 origin = SNOW_GRID_ORIGIN;
    const float2 u = float2( xz.x - origin.x, origin.y + SNOW_FIELD_SIZE - xz.y );   // world units into the field
    const float2 edgeC = min( u, SNOW_FIELD_SIZE - u );
    const float wC = smoothstep( 0.0, SNOW_PRESS_COARSE_BAND, min( edgeC.x, edgeC.y ) - 100.0 );
    if ( wC <= 0.0 ) return 0.0;
    Texture2D<float> coarseMap = SNOW_GRID_PRESS_COARSE;
    Texture2D<float> fineMap = SNOW_GRID_PRESS_MAP;
    const float coarse = SnowPressBilinear( coarseMap, u * ( SNOW_COARSE_N / SNOW_FIELD_SIZE ) - 0.5, SNOW_COARSE_N );
    const float texel = SNOW_FIELD_SIZE / SNOW_HEIGHT_N;
    const float2 uf = u - float( SNOW_PRESS_BASE ) * texel;   // world units into the fine map
    const float2 edgeF = min( uf, SNOW_PRESS_N * texel - uf );
    const float wF = smoothstep( 0.0, SNOW_PRESS_FINE_BAND, min( edgeF.x, edgeF.y ) - 50.0 );
    float p = coarse;
    [branch] if ( wF > 0.0 ) p = lerp( coarse, SnowPressBilinear( fineMap, uf / texel - 0.5, SNOW_PRESS_N ), wF );
    return wC * depth * SNOW_GRID_PRESS * p;
}

// The sheet's height at xz (prints pressed in), its depth there, and whether there is a sheet
float3 SnowGridAt( float2 xz )
{
    const float3 s = SnowFieldAt( xz );
    return float3( s.x - SNOW_GRID_SINK + SnowGridPress( xz, s.y ), s.y, s.z );
}

// The grid's vertices are computed once per frame (SnowGridBuildVertex, one thread per lattice point of each level) into
// a buffer of SNOW_GRID_RECORDS records; every pass that draws the sheet reads them (SnowGridVertex below).
// Record (SNOW_GRID_STRIDE bytes): float4( position, depth; < 0: drops out ), float4( normal, baked light ),
// float4( ground under the field here, the field's depth here; < 0: no field, 0, 0 ).
float2 SnowGridLatticeXZ( uint level, int2 vi, out float cell )
{
    cell = SNOW_GRID_CELL * float( 1u << level );
    const float2 centre = round( SNOW_GRID_CAM.xz / ( 2.0 * cell ) ) * ( 2.0 * cell );   // on the next level's lattice
    return centre + ( float2( vi ) - SNOW_GRID_N * 0.5 ) * cell;
}

// Record r: three float4s
void SnowGridBuildVertex( uint r, out float4 r0, out float4 r1, out float4 r2 )
{
    const uint level = r / ( SNOW_GRID_VN * SNOW_GRID_VN );
    const uint rest = r % ( SNOW_GRID_VN * SNOW_GRID_VN );
    const int2 vi = int2( rest % SNOW_GRID_VN, rest / SNOW_GRID_VN );
    float cell;
    const float2 xz = SnowGridLatticeXZ( level, vi, cell );

    // The field at this vertex and its eight neighbours one cell away. Ground (surface - depth) steps beyond the
    // terrain's own slope mark a wall, an eave or a cliff edge.
    float3 g[9];
    [unroll] for ( int n = 0; n < 9; ++n ) g[n] = SnowFieldAt( xz + float2( n % 3 - 1, n / 3 - 1 ) * cell );
    const float stepMax = max( SNOW_FIELD_STEP, 2.0 * cell );
    bool edge = false;
    [unroll] for ( int m = 0; m < 9; ++m )
        edge = edge || g[m].z <= 0.0 || abs( ( g[m].x - g[m].y ) - ( g[4].x - g[4].y ) ) > stepMax;
    // At such an edge the snow thins to nothing, so what remains ends at the ground instead of in a cell-sized tooth
    float3 h = g[4];
    if ( edge ) h = float3( h.x - h.y, 0.0, h.z );
    h.x += SnowGridPress( xz, h.y ) - SNOW_GRID_SINK;
    // Odd vertices on the outer border follow the coarser level's edge, so the levels meet without cracks
    if ( level + 1u < SNOW_GRID_LEVELS )
    {
        const bool alongX = ( vi.y == 0 || vi.y == SNOW_GRID_N ) && ( vi.x & 1 ) != 0;
        const bool alongZ = ( vi.x == 0 || vi.x == SNOW_GRID_N ) && ( vi.y & 1 ) != 0;
        if ( alongX || alongZ )
        {
            const float2 e = alongX ? float2( cell, 0.0 ) : float2( 0.0, cell );
            const float3 a = SnowGridAt( xz - e ), b = SnowGridAt( xz + e );
            const float ground = h.x - h.y;   // across a step the coarse edge would pull this vertex up a wall: keep its own
            if ( a.z > 0.0 && b.z > 0.0 && abs( a.x - a.y - ground ) <= stepMax && abs( b.x - b.y - ground ) <= stepMax )
                h = float3( ( a.x + b.x ) * 0.5, ( a.y + b.y ) * 0.5, 1.0 );
        }
    }
    r0 = float4( xz.x, h.x, xz.y, h.z > 0.0 ? h.y : -1.0 );
    // Normal from the field's slope over the neighbours that are on this side of any step (prints shade per pixel)
    const float c0 = g[4].x;
    const bool okL = g[3].z > 0.0 && abs( g[3].x - c0 ) <= stepMax, okR = g[5].z > 0.0 && abs( g[5].x - c0 ) <= stepMax;
    const bool okB = g[1].z > 0.0 && abs( g[1].x - c0 ) <= stepMax, okF = g[7].z > 0.0 && abs( g[7].x - c0 ) <= stepMax;
    const float dx = ( ( okR ? g[5].x : c0 ) - ( okL ? g[3].x : c0 ) ) / ( ( okR ? cell : 0.0 ) + ( okL ? cell : 0.0 ) + 1e-4 );
    const float dz = ( ( okF ? g[7].x : c0 ) - ( okB ? g[1].x : c0 ) ) / ( ( okF ? cell : 0.0 ) + ( okB ? cell : 0.0 ) + 1e-4 );
    // The baked vertex light of the surface below
    Texture2D<float4> field = SNOW_GRID_FIELD;
    const float2 origin = SNOW_GRID_ORIGIN;
    const int2 lt = clamp( int2( float2( xz.x - origin.x, origin.y + SNOW_FIELD_SIZE - xz.y ) * ( SNOW_FIELD_N / SNOW_FIELD_SIZE ) ), 0, SNOW_FIELD_N - 1 );
    r1 = float4( normalize( float3( -dx, 1.0, -dz ) ), field.Load( int3( lt, 0 ) ).z );
    r2 = float4( g[4].x - g[4].y, g[4].z > 0.0 ? g[4].y : -1.0, 0.0, 0.0 );
}
#endif // SNOW_FIELD_GRID

#if defined( SNOW_FIELD_GRID_DRAW ) && !defined( SNOW_FIELD_GRID_DRAW_DONE )
#define SNOW_FIELD_GRID_DRAW_DONE
// Drawing the grid from the records. Before this include: SNOW_GRID_LOAD4( byteOffset ) (uint4 from the record buffer).

uint SnowGridRecord( uint level, uint2 vi ) { return ( ( level * SNOW_GRID_VN + vi.y ) * SNOW_GRID_VN + vi.x ) * SNOW_GRID_STRIDE; }

// Grid vertex vid (SNOW_GRID_VERTICES): the sheet's position, normal, depth and the baked light below. False: the
// vertex drops out (its quad has no sheet, or spans a step).
bool SnowGridVertex( uint vid, out float3 wpos, out float3 wnrm, out float depth, out float light )
{
    static const uint2 kCorner[6] = { uint2( 0, 0 ), uint2( 1, 0 ), uint2( 0, 1 ), uint2( 0, 1 ), uint2( 1, 0 ), uint2( 1, 1 ) };
    const uint perLevel = SNOW_GRID_N * SNOW_GRID_N * 6u;
    const uint level = vid / perLevel;
    const uint q = ( vid % perLevel ) / 6u;
    const uint2 qi = uint2( q % SNOW_GRID_N, q / SNOW_GRID_N );
    const uint self = SnowGridRecord( level, qi + kCorner[vid % 6u] );
    const float4 r0 = asfloat( SNOW_GRID_LOAD4( self ) );
    const float4 r1 = asfloat( SNOW_GRID_LOAD4( self + 16u ) );
    const float ground = asfloat( SNOW_GRID_LOAD4( self + 32u ) ).x;
    wpos = r0.xyz;
    depth = max( r0.w, 0.0 );
    wnrm = r1.xyz;
    light = r1.w;

    // The quad's corners: where they lie, and whether its ground is level and under snow (no curtain across a step)
    const float cell = SNOW_GRID_CELL * float( 1u << level );
    const float stepMax = max( SNOW_FIELD_STEP, 2.0 * cell );
    float2 qMin = 0.0;
    bool keep = r0.w >= 0.0;
    float quadDepth = 0.0;
    [unroll] for ( uint j = 0; j < 4; ++j )
    {
        const uint at = SnowGridRecord( level, qi + uint2( j & 1u, j >> 1 ) );
        const float2 f = asfloat( SNOW_GRID_LOAD4( at + 32u ).xy );
        if ( j == 0u ) qMin = asfloat( SNOW_GRID_LOAD4( at ).xz );
        keep = keep && f.y >= 0.0 && abs( f.x - ground ) <= stepMax;
        quadDepth = max( quadDepth, f.y );
    }
    // The finer level covers the middle quarter (around its own centre): its quads drop out here
    const float halfN = SNOW_GRID_N * 0.5;
    if ( level > 0u )
    {
        const float2 inner = asfloat( SNOW_GRID_LOAD4( SnowGridRecord( level - 1u, uint2( 0, 0 ) ) ).xz ) + halfN * 0.5 * cell;
        keep = keep && ( any( qMin < inner - halfN * 0.5 * cell ) || any( qMin + cell > inner + halfN * 0.5 * cell ) );
    }
    // No snow under the quad: a sunk sheet could still poke through a curved slope
    return keep && quadDepth > 0.5;
}
#endif // SNOW_FIELD_GRID_DRAW
