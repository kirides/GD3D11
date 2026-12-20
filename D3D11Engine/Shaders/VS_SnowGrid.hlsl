// Snow as geometry on D3D11 (D3D11SnowShell.cpp): the clipmap grid over the snow field, displaced by the shared
// include/SnowField.hlsl (as D3D12's World.hlsl VSSnowField). SNOW_GRID_CASTER: position only, for the sun cascades.
// Drawn without vertex buffers: SNOW_GRID_VERTICES vertices from SV_VertexID.

#include "Globals_VS_ExConstants.h"

cbuffer Matrices_PerFrame : register( b0 )
{
	VS_ExConstantBuffer_PerFrame frame;
};

cbuffer SnowGridCB : register( b10 )   // b1 stays the callers' per-instance matrices
{
	float2 SG_Origin;   // the field's minimum x, z
	float2 SG_Pad0;
	float3 SG_Cam;      // the camera the grid is centred on (the field's, not a cascade's)
	float  SG_Pad1;
};

Texture2D<float4> TX_SnowField : register( t0 );   // (surface, depth, light)
Texture2D<float> TX_SnowPress : register( t1 );

#define SNOW_FIELD_GRID
#define SNOW_GRID_FIELD TX_SnowField
#define SNOW_GRID_PRESS_MAP TX_SnowPress
#define SNOW_GRID_ORIGIN SG_Origin
#define SNOW_GRID_CAM SG_Cam
#include <include/SnowField.hlsl>

#if SNOW_GRID_CASTER
float4 VSMain( uint vid : SV_VertexID ) : SV_POSITION
{
	float3 wpos, wnrm;
	float depth, light;
	const bool keep = SnowGridVertex( vid, wpos, wnrm, depth, light );
	return keep ? mul( float4( wpos, 1.0f ), frame.M_ViewProj ) : asfloat( 0x7fc00000u ).xxxx;
}
#else
struct VS_OUTPUT
{
	float3 vWorldPos  : TEXCOORD0;
	float3 vNormalWS  : TEXCOORD1;
	float  vDepth     : TEXCOORD2;
	float  vLight     : TEXCOORD3;
	float4 vPosition  : SV_POSITION;
};

VS_OUTPUT VSMain( uint vid : SV_VertexID )
{
	VS_OUTPUT o;
	const bool keep = SnowGridVertex( vid, o.vWorldPos, o.vNormalWS, o.vDepth, o.vLight );
	o.vPosition = keep ? mul( float4( o.vWorldPos, 1.0f ), frame.M_ViewProj ) : asfloat( 0x7fc00000u ).xxxx;
	return o;
}
#endif
