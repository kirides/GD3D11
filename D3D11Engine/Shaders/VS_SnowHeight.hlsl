// Snow as geometry on D3D11 (D3D11SnowShell.cpp): the world mesh from straight above into the snow height map (the
// topmost surface) and its baked vertex light. The packed world vertex (VS_ExPacked's input); world space as stored.

#include "VertexPacking.h"

cbuffer SnowHeightCB : register( b0 )
{
	float4x4 SH_ViewProj;   // straight down onto the field, normal-Z depth 0 = the top
};

struct VS_INPUT
{
	float3 vPosition  : POSITION;
	float2 vNormalOct : NORMAL;
	float2 vTex1      : TEXCOORD0;
	float4 vDiffuse   : DIFFUSE;
};

struct VS_OUTPUT
{
	float3 vWorldPos : TEXCOORD0;
	float3 vNormal   : TEXCOORD1;
	float  vLight    : TEXCOORD2;
	float2 vTex1     : TEXCOORD3;
	float4 vPosition : SV_POSITION;
};

VS_OUTPUT VSMain( VS_INPUT i )
{
	VS_OUTPUT o;
	o.vWorldPos = i.vPosition;
	o.vNormal = DecodeOctNormal( i.vNormalOct );
	o.vLight = i.vDiffuse.y;
	o.vTex1 = i.vTex1;
	o.vPosition = mul( float4( i.vPosition, 1.0f ), SH_ViewProj );
	return o;
}
