// Snow as geometry on D3D11 (D3D11SnowShell.cpp): the clipmap grid over the snow field, from the vertex records
// CS_SnowField.hlsl (CS_SNOW_GRID) built this frame (as D3D12's World.hlsl VSSnowField). SNOW_GRID_CASTER: position
// only, for the sun cascades. Drawn without vertex buffers: SNOW_GRID_VERTICES vertices from SV_VertexID.

#include "Globals_VS_ExConstants.h"

cbuffer Matrices_PerFrame : register( b0 )
{
	VS_ExConstantBuffer_PerFrame frame;
};

ByteAddressBuffer TX_SnowGrid : register( t0 );   // the vertex records (include/SnowField.hlsl SNOW_GRID_STRIDE)

#define SNOW_FIELD_GRID_DRAW
#define SNOW_GRID_LOAD4( a ) TX_SnowGrid.Load4( a )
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
