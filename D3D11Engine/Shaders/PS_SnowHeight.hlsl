// Snow as geometry on D3D11 (D3D11SnowShell.cpp): keeps the triangles that face up (include/SnowField.hlsl
// FIELD_MIN_UP, by the face normal turned to the vertex normals' side, as D3D12's SnowShell.hlsl CSSelect) and writes
// their baked vertex light. The depth is the height.

#define SNOW_FIELD_DEFINES
#include <include/SnowField.hlsl>

struct PS_INPUT
{
	float3 vWorldPos : TEXCOORD0;
	float3 vNormal   : TEXCOORD1;
	float  vLight    : TEXCOORD2;
	float4 vPosition : SV_POSITION;
};

float PSMain( PS_INPUT i ) : SV_Target
{
	float3 n = cross( ddy( i.vWorldPos ), ddx( i.vWorldPos ) );
	n *= dot( n, i.vNormal ) < 0.0f ? -1.0f : 1.0f;
	const float len = length( n );
	clip( len > 0.0f && n.y >= FIELD_MIN_UP * len ? 1.0f : -1.0f );
	return i.vLight;
}
