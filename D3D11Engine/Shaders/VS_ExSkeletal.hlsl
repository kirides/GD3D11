//--------------------------------------------------------------------------------------
// Simple vertex shader
//--------------------------------------------------------------------------------------

static const int NUM_MAX_BONES = 96;

#include "Globals_VS_ExConstants.h"
#include "MaterialFx.h"

cbuffer Matrices_PerFrame : register( b0 )
{
	VS_ExConstantBuffer_PerFrame frame;
};

cbuffer Matrices_PerInstances : register( b1 )
{
	VS_ExConstantBuffer_PerInstanceSkeletal cbInstance;
};

#if SKINNING_STRUCTURED
StructuredBuffer<float4x4> BoneTransforms : register( t0 );
StructuredBuffer<float4x4> PrevBoneTransforms : register( t1 );

cbuffer BoneTransformRange : register( b2 )
{
	uint BT_BoneOffset;
	uint BT_PrevBoneOffset;
	uint BT_BoneCount;
	uint BT_UseStructuredBones;
};

#define BT_CURR(idx) BoneTransforms[BT_BoneOffset + (idx)]
#define BT_PREV(idx) PrevBoneTransforms[BT_PrevBoneOffset + (idx)]
#else
cbuffer BoneTransforms : register( b2 )
{
	matrix BT_Transforms[NUM_MAX_BONES];
};

cbuffer PrevBoneTransforms : register( b3 )
{
	matrix BT_PrevTransforms[NUM_MAX_BONES];
};

#define BT_CURR(idx) BT_Transforms[(idx)]
#define BT_PREV(idx) BT_PrevTransforms[(idx)]
#endif

//--------------------------------------------------------------------------------------
// Input / Output structures
//--------------------------------------------------------------------------------------
struct VS_INPUT
{
	float4 vPosition[4]	: POSITION;
	float3 vNormal		: NORMAL;
	float3 vBindPoseNormal		: TEXCOORD0;
	float2 vTex1		: TEXCOORD1;
	uint4 BoneIndices : BONEIDS;
	float4 Weights 	: WEIGHTS;
};

struct VS_OUTPUT
{
	float2 vTexcoord		: TEXCOORD0;
	float2 vTexcoord2		: TEXCOORD1;
	float4 vDiffuse			: TEXCOORD2;
	float3 vNormalVS		: TEXCOORD4;
	float3 vViewPosition	: TEXCOORD5;
	float4 vCurrClipPos     : TEXCOORD6;
	float4 vPrevClipPos     : TEXCOORD7;
	float4 vTangent			: TEXCOORD3;  // no precomputed tangent -> zero (PS falls back to ddx/ddy)
	float4 vPosition		: SV_POSITION;
	float4 vFarField		: TEXCOORD8;   // static-light far field, after SV_POSITION so other PSs keep their registers
};

void ApplySkinningCurrent(
	in float4 vPosition[4],
	in float3 vNormal,
	in uint4 boneIndices,
	in float4 weights,
	out float3 skinnedPos,
	out float3 skinnedNormal)
{
    skinnedPos = float3(0, 0, 0);
    skinnedNormal = float3(0, 0, 0);

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        uint boneIndex = boneIndices[i];
        float weight = weights[i];

		float4x4 boneTransform = BT_CURR( boneIndex );
		skinnedPos += weight * mul(float4(vPosition[i].xyz, 1.0f), boneTransform).xyz;
    }
	// The softskin normal list is stored in the local space of the vertex's FIRST bone only (checked against the bind-pose
	// wedge normals of all 135 G2 softskins). Rotating it by bones 1..3 applies other bones' rotations (they differ by
	// 90-125 degrees in bind pose), so the weighted blend was >25 degrees off on ~16% of multi-bone vertices.
	skinnedNormal = mul(vNormal, (float3x3)BT_CURR( boneIndices.x ));
}

void ApplySkinningPrevious(
	in float4 vPosition[4],
	in float3 vNormal,
	in uint4 boneIndices,
	in float4 weights,
	out float3 skinnedPos,
	out float3 skinnedNormal)
{
	skinnedPos = float3(0, 0, 0);
	skinnedNormal = float3(0, 0, 0);

	[unroll]
	for (int i = 0; i < 4; ++i)
	{
		uint boneIndex = boneIndices[i];
		float weight = weights[i];

		float4x4 boneTransform = BT_PREV( boneIndex );
		skinnedPos += weight * mul(float4(vPosition[i].xyz, 1.0f), boneTransform).xyz;
	}
	// The normal is in the first bone's space only (see ApplySkinningCurrent).
	skinnedNormal = mul(vNormal, (float3x3)BT_PREV( boneIndices.x ));
}

//--------------------------------------------------------------------------------------
// Vertex Shader
//--------------------------------------------------------------------------------------
VS_OUTPUT VSMain( VS_INPUT Input )
{
	VS_OUTPUT Output;
	
	float3 position, prevPosition;
    float3 normal, prevNormal;

	ApplySkinningCurrent( Input.vPosition, Input.vNormal, Input.BoneIndices, Input.Weights, position, normal );

	ApplySkinningPrevious( Input.vPosition, Input.vNormal, Input.BoneIndices, Input.Weights, prevPosition, prevNormal );

    // 3. Apply fatness and world transforms
    float3 positionWorld = mul(float4(position + cbInstance.PI_ModelFatness * normal, 1), cbInstance.M_World).xyz;
    float3 prevPositionWorld = mul(float4(prevPosition + cbInstance.PI_ModelFatness * prevNormal, 1), cbInstance.M_PrevWorld).xyz;
	
	//Output.vPosition = float4(Input.vPosition, 1);
	Output.vPosition = mul(float4(positionWorld,1), frame.M_ViewProj);
	Output.vTexcoord2 = Input.vTex1;
	Output.vTexcoord = Input.vTex1 + TexAniOffset;
	Output.vDiffuse  = cbInstance.PI_ModelColor;
	Output.vDiffuse.w  = cbInstance.PI_Pad1.x;
	// Skinned normal, not the bind-pose one: the position is skinned, so a raised or bent limb kept its rest-pose lighting.
	Output.vNormalVS = normalize(mul(normal, (float3x3)mul(cbInstance.M_World, frame.M_View)));
	Output.vViewPosition = mul(float4(positionWorld,1), frame.M_View).xyz;

	// Motion Vectors - use UNJITTERED matrices for correct velocity
	Output.vCurrClipPos = mul(float4(positionWorld, 1.0), frame.M_UnjitteredViewProj);
	Output.vPrevClipPos = mul(float4(prevPositionWorld, 1.0), frame.M_PrevViewProj);
	Output.vTangent = float4(0,0,0,0);

	//Output.vWorldPosition = positionWorld;

	Output.vFarField = 0;
	return Output;
}
