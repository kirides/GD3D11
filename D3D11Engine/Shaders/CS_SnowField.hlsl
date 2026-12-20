// Snow as geometry on D3D11 (D3D11SnowShell.cpp): the snow depth field over the height map, the shared passes of
// include/SnowField.hlsl (also D3D12's Shaders/D3D12/SnowShell.hlsl) on bound slots. One file, seven entry points
// picked by define: CS_SNOW_FIELD, CS_SNOW_BLUR_X, CS_SNOW_BLUR_Y, CS_SNOW_PRESS_X, CS_SNOW_PRESS_Y, CS_SNOW_PRESS_COARSE and CS_SNOW_GRID
// (the grid's vertex records, read by VS_SnowGrid.hlsl) (ShaderRegistry.cpp).

#include <include/SnowSurface.hlsl>
#include <include/SnowTracksCore.hlsl>   // StOpenSky

cbuffer SnowFieldCB : register( b0 )
{
	float3   ShellCam;
	float    ShellDepth;          // world units (cm) of full snow
	float2   FieldOrigin;         // the field's minimum x, z
	float    HeightTop;           // height map depth 0 is this high; depth 1 is HeightRange below it
	float    HeightRange;
	float4x4 ShellRainViewProj;   // this frame's rain map
	float    SnowCover;           // SnowTracks::ShadedCover
	float    SnowPrintFill;
	int2     SnowPrintOrigin;
	uint     SnowPrintValid;
	uint3    ShellPad;
	float4   SnowHeat[SNOW_HEAT_MAX];
};

Texture2D<float> TX_Heights : register( t0 );   // the height map (normal-Z depth)
Texture2D<float> TX_Light : register( t1 );     // its baked vertex light
Texture2D<float> TX_RainMap : register( t2 );
Texture2D<uint> TX_Prints : register( t3 );
Texture2D<float2> TX_Field2 : register( t4 );   // raw / across-blurred field
Texture2D<float> TX_PressTemp : register( t5 );
Texture2D<float4> TX_Snow : register( t6 );     // the final field (surface, depth, light)
Texture2D<float> TX_Press : register( t7 );     // the smoothed press map
Texture2D<float> TX_PressCoarse : register( t8 );   // the coarse press map

#define FieldStat( offset, hit )

// Open sky over p from the rain map, 3x3 taps, none where something lies just above (an attic roof)
float FieldReach( float3 p )
{
	uint w, h;
	TX_RainMap.GetDimensions( w, h );
	const float zPerWorld = length( float3( ShellRainViewProj._13, ShellRainViewProj._23, ShellRainViewProj._33 ) );
	return StOpenSky( TX_RainMap, ShellRainViewProj, p + float3( 0.0, 10.0, 0.0 ), 0.0001 + 20.0 * zPerWorld, float2( w, h ) );
}

#define SNOW_FIELD_COMPUTE
#define SNOW_FIELD_PRINTS_VALID ( SnowPrintValid != 0u )
#define SNOW_FIELD_PRINT_MAP TX_Prints
#include <include/SnowField.hlsl>

#if CS_SNOW_FIELD
RWTexture2D<float2> OutField : register( u0 );
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	OutField[id.xy] = SnowFieldRaw( TX_Heights, id.xy );
}
#elif CS_SNOW_BLUR_X
RWTexture2D<float2> OutField : register( u0 );
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	OutField[id.xy] = FieldPass( TX_Field2, int2( id.xy ), int2( 1, 0 ) );
}
#elif CS_SNOW_BLUR_Y
RWTexture2D<float4> OutSnow : register( u0 );
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	float sum;
	bool valid;
	OutSnow[id.xy] = SnowFieldFinal( TX_Field2, TX_Light, id.xy, sum, valid );
}
#elif CS_SNOW_PRESS_X
RWTexture2D<float> OutPress : register( u0 );
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	OutPress[id.xy] = SnowPressAcross( TX_Heights, id.xy );
}
#elif CS_SNOW_PRESS_Y
RWTexture2D<float> OutPress : register( u0 );
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	OutPress[id.xy] = SnowPressDown( TX_PressTemp, id.xy );
}
#elif CS_SNOW_PRESS_COARSE
RWTexture2D<float> OutPress : register( u0 );
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	OutPress[id.xy] = SnowPressCoarse( TX_Heights, id.xy );
}
#elif CS_SNOW_GRID
#define SNOW_FIELD_GRID
#define SNOW_GRID_FIELD TX_Snow
#define SNOW_GRID_PRESS_MAP TX_Press
#define SNOW_GRID_PRESS_COARSE TX_PressCoarse
#define SNOW_GRID_ORIGIN FieldOrigin
#define SNOW_GRID_CAM ShellCam
#include <include/SnowField.hlsl>
RWByteAddressBuffer OutGrid : register( u0 );
[numthreads( 64, 1, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	const uint r = id.x;
	if ( r >= SNOW_GRID_RECORDS ) return;
	float4 r0, r1, r2;
	SnowGridBuildVertex( r, r0, r1, r2 );
	OutGrid.Store4( r * SNOW_GRID_STRIDE, asuint( r0 ) );
	OutGrid.Store4( r * SNOW_GRID_STRIDE + 16u, asuint( r1 ) );
	OutGrid.Store4( r * SNOW_GRID_STRIDE + 32u, asuint( r2 ) );
}
#endif
