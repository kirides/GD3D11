// Snow as geometry on D3D11 (D3D11SnowShell.cpp): the grid into the deferred G-buffer, shaded by the shared snow
// surface (include/SnowSurface.hlsl, as D3D12's World.hlsl PSSnowField) and lit by the deferred passes like PS_Diffuse.

#include <DS_Defines.h>
#include <include/SnowD3D11.h>
#define SNOW_FIELD_DEFINES
#include <include/SnowField.hlsl>   // SNOW_GRID_SINK, SNOW_GRID_PRESS

struct PS_INPUT
{
	float3 vWorldPos  : TEXCOORD0;
	float3 vNormalWS  : TEXCOORD1;
	float  vDepth     : TEXCOORD2;
	float  vLight     : TEXCOORD3;
	float4 vPosition  : SV_POSITION;
};

DEFERRED_PS_OUTPUT PSMain( PS_INPUT i )
{
	const float3 geomN = normalize( i.vNormalWS );
	float3 N = geomN;
	float3 albedo = SNOW_ALBEDO;
	float3 orm = float3( 1.0f, SNOW_ROUGHNESS, 0.0f );
	g_SnowLit = 0.0f;
	ApplySnowSurfaceAt( SN_CamPos, 1.0f, i.vWorldPos, geomN, SNOW_SURFACE_GROUND, N, albedo, orm );
	[branch]
	if ( SN_PrintValid != 0u )
	{
		// The print's walls tilt the normal by the sheet's real depth, not the flat snow's print depth
		const float3 ground = float3( i.vWorldPos.x, i.vWorldPos.y + SNOW_GRID_SINK - i.vDepth, i.vWorldPos.z );
		SnowPrintMap pm;
		pm.fill = SN_PrintFill;
		pm.depth = SN_PrintDepth;
		pm.origin = SN_PrintOrigin;
		ApplySnowPrintOf( SampleSnowPrintFrom( TX_SnowPrints, pm, SN_CamPos, ground ), 1.0f,
			max( SN_PrintDepth, i.vDepth * SNOW_GRID_PRESS ), N, albedo, orm );
	}

	DEFERRED_PS_OUTPUT output;
	output.vDiffuse = float4( pow( max( albedo, 0.0f ), 1.0f / 2.2f ), i.vLight );   // D3D11 lights gamma albedo
	output.vNrm = EncodeNormalGBuffer( SnowWorldToViewDir( N ) );
	output.vSI_SP = float2( 0.05f, EncodeSnowSpecPower( 6.0f, saturate( g_SnowLit ) ) );   // rough, dull snow
	output.vVelocity = float2( 0.0f, 0.0f );   // a static sheet: the camera fill covers it
	output.vFarField = float4( 0.0f, 0.0f, 0.0f, 0.0f );
	return output;
}
