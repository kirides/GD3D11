//--------------------------------------------------------------------------------------
// Simple vertex shader
//--------------------------------------------------------------------------------------

#include "Globals_VS_ExConstants.h"
#include "MaterialFx.h"
#include "include/FarField.h"

cbuffer Matrices_PerFrame : register( b0 )
{
	VS_ExConstantBuffer_PerFrame frame;
};

cbuffer Matrices_PerInstances : register( b1 )
{
	VS_ExConstantBuffer_PerInstanceNode cbInstance;
};


//--------------------------------------------------------------------------------------
// Input / Output structures
//--------------------------------------------------------------------------------------
struct VS_INPUT
{
	float3 vPosition	: POSITION;
	float3 vNormal		: NORMAL;
	float2 vTex1		: TEXCOORD0;
	float2 vTex2		: TEXCOORD1;
	float4 vDiffuse		: DIFFUSE;
};

struct VS_OUTPUT
{
	float2 vTexcoord		: TEXCOORD0;
	float2 vTexcoord2		: TEXCOORD1;
	float4 vDiffuse			: TEXCOORD2;
	float3 vNormalVS		: TEXCOORD4;
	float3 vViewPosition	: TEXCOORD5;
	float4 vCurrClipPos     : TEXCOORD6;  // Current clip position for velocity
	float4 vPrevClipPos     : TEXCOORD7;  // Previous clip position for velocity
	float4 vTangent			: TEXCOORD3;  // no precomputed tangent -> zero (PS falls back to ddx/ddy)
	float4 vPosition		: SV_POSITION;
	float4 vFarField		: TEXCOORD8;   // static-light far field, after SV_POSITION so other PSs keep their registers
};

//--------------------------------------------------------------------------------------
// Vertex Shader
//--------------------------------------------------------------------------------------
VS_OUTPUT VSMain( VS_INPUT Input )
{
	VS_OUTPUT Output;
	
	float3 localPos = (Input.vPosition + cbInstance.M_Fatness * Input.vNormal) * cbInstance.M_Scaling;
	float3 positionWorld = mul(float4(localPos, 1), cbInstance.M_World).xyz;
	
	//Output.vPosition = float4(Input.vPosition, 1);
	Output.vPosition = mul( float4(positionWorld,1), frame.M_ViewProj);
	Output.vTexcoord2 = Input.vTex2;
	Output.vTexcoord = Input.vTex1 + TexAniOffset;
	Output.vDiffuse  = cbInstance.M_Color;
	Output.vNormalVS = mul(Input.vNormal, (float3x3)mul(cbInstance.M_World, frame.M_View));
	Output.vViewPosition = mul(float4(positionWorld,1), frame.M_View);
	//Output.vWorldPosition = positionWorld;
	
	// Motion Vectors - use UNJITTERED matrices for correct velocity
	Output.vCurrClipPos = mul(float4(positionWorld, 1), frame.M_UnjitteredViewProj);
	float3 prevPositionWorld = mul(float4(localPos, 1), cbInstance.M_PrevWorld).xyz;
	Output.vPrevClipPos = mul(float4(prevPositionWorld, 1), frame.M_PrevViewProj);
	Output.vTangent = float4(0,0,0,0);

	Output.vFarField = 0;
	if (cbInstance.M_Color.w > 3.5f)   // indoor world: StaticLightFarField::MoverLight, 4 on top of the focus value
	{
		Output.vDiffuse.w -= 4.0f;
		Output.vFarField = FF_EngineVobLight(cbInstance.M_Color, normalize(mul(Input.vNormal, (float3x3)cbInstance.M_World)));
	}
	return Output;
}

