// Snow as geometry on D3D11 (D3D11SnowShell.cpp): keeps the triangles that face up (include/SnowField.hlsl
// FIELD_MIN_UP, by the face normal turned to the vertex normals' side, as D3D12's SnowShell.hlsl CSSelect) and writes
// their baked vertex light. The depth is the height.

#define SNOW_FIELD_DEFINES
#include <include/SnowField.hlsl>

cbuffer SnowHeightPS : register( b0 )
{
	uint SH_AlphaTest;   // the mesh's material is alpha-tested: its texture is in t0
	uint3 SH_Pad;
};
Texture2D TX_Diffuse : register( t0 );
SamplerState SS_Linear : register( s0 );

struct PS_INPUT
{
	float3 vWorldPos : TEXCOORD0;
	float3 vNormal   : TEXCOORD1;
	float  vLight    : TEXCOORD2;
	float2 vTex1     : TEXCOORD3;
	float4 vPosition : SV_POSITION;
};

float PSMain( PS_INPUT i ) : SV_Target
{
	const float2 duvdx = ddx( i.vTex1 ), duvdy = ddy( i.vTex1 );
	float3 n = cross( ddy( i.vWorldPos ), ddx( i.vWorldPos ) );
	n *= dot( n, i.vNormal ) < 0.0f ? -1.0f : 1.0f;
	const float len = length( n );
	clip( len > 0.0f && n.y >= FIELD_MIN_UP * len ? 1.0f : -1.0f );
	[branch] if ( SH_AlphaTest != 0u && !SnowHeightAlphaKeep( TX_Diffuse, SS_Linear, i.vTex1, duvdx, duvdy ) ) discard;
	return i.vLight;
}
