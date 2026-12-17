//--------------------------------------------------------------------------------------
// World/VOB-Pixelshader for G2D3D11 by Degenerated
//--------------------------------------------------------------------------------------
#include <DS_Defines.h>
#include "DepthReconstruction.h"
#include "include/PointLightShadows.h"
#include "include/RainWetnessSample.h"
#include "include/FarField.h"

cbuffer DS_PointLightConstantBuffer : register( b0 )
{
	float4 PL_Color;

	float PL_Range;
	float3 Pl_PositionWorld;

	float PL_Outdoor;
	float3 Pl_PositionView;

	float2 PL_ViewportSize;
	float2 PL_JitterOffset;

	float4 PL_ProjParams; // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
	matrix PL_InvView;

	float3 PL_LightScreenPos;
	float PL_ShadowRange;   // cube far-plane basis; NOT PL_Range - see the C++ struct

	// Rain wetness, frame-constant (see ApplyPointLightWetness / RainWetnessSample.h).
	matrix PL_RainViewProj;
	float PL_SceneWettness;
	float PL_WetLightReflections;
	float PL_RainTime;
	float PL_RainFxWeight;

	float PL_WetCoatScale;   // wet-ground reflection gate; PL_Color.w only gates material highlights
	float3 PL_FarField;      // static-light far field: x = 1 for a baked light, y = near radius, z = 1 / fade width
};

//--------------------------------------------------------------------------------------
// Textures and Samplers
//--------------------------------------------------------------------------------------
SamplerState SS_Linear : register( s0 );
SamplerState SS_samMirror : register( s1 );
SamplerComparisonState SS_Comp : register( s2 );
Texture2D	TX_Diffuse : register( t0 );
Texture2D	TX_Nrm : register( t1 );
Texture2D	TX_Depth : register( t2 );
TextureCube	TX_ShadowCube : register( t3 );
Texture2D	TX_SI_SP : register( t7 );
Texture2D	TX_FarField : register( t21 );   // static-light far field G-buffer, w = covered
Texture2D	TX_RainShadowmap : register( t4 );
Texture2D	TX_Distortion : register( t6 );

//--------------------------------------------------------------------------------------
// Input / Output structures
//--------------------------------------------------------------------------------------
struct PS_INPUT
{
	float4 vPosition		: SV_POSITION;
};

float3 VSPositionFromDepth(float depth, float2 vTexCoord)
{
	return ReconstructVSPositionFromDepthReverseZInfinite( depth, vTexCoord - PL_JitterOffset, PL_ProjParams.xy );
}

//--------------------------------------------------------------------------------------
// Pixel Shader
//--------------------------------------------------------------------------------------
float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	// Get screen UV
	float2 uv = Input.vPosition.xy / PL_ViewportSize;
	
	// Look up the diffuse color
	float4 diffuse = TX_Diffuse.Sample(SS_Linear, uv);
	
	// Get the second GBuffer
	float2 gb2 = TX_Nrm.Sample(SS_Linear, uv).xy;
	
	// Decode the view-space normal from octahedral R16G16_SNORM
	float3 normal = DecodeNormalGBuffer(gb2);
	
	// Get specular parameters
	float4 gb3 = TX_SI_SP.Sample(SS_Linear, uv);
	float specIntensity = gb3.x;
	float snowLit;
	float specPower = DecodeSpecPower(gb3.y, snowLit);   // negative: ignoreSunLight; snow (DS_Defines.h)
	
	// Reconstruct VS World Position from depth
	float expDepth = TX_Depth.Sample(SS_Linear, uv).r;
	float3 vsPosition = VSPositionFromDepth(expDepth, uv);
	float3 wsPosition = mul(float4(vsPosition, 1), PL_InvView).xyz;
	float3 wsNormal = normalize(mul(float4(normal, 0), PL_InvView).xyz);

	// Rain wetness: the same wet surface (albedo, puddles, water film) the sun pass shaded.
	float3 wsGeomNormal = normalize(mul(float4(GeomNormalFromDerivativesVS(vsPosition, normal), 0), PL_InvView).xyz);
	WetSurface wet = ApplyPointLightWetness(wsPosition, wsNormal, wsGeomNormal, length(vsPosition),
		TX_RainShadowmap, SS_Comp, PL_RainViewProj, PL_SceneWettness * (1.0f - snowLit), TX_Distortion, SS_Linear, PL_RainTime, PL_RainFxWeight,
		diffuse.rgb, specIntensity, specPower);

	//return float4(normalize(wsPosition - Pl_PositionWorld), 1.0f);
	
	// Compute flat normal
	//float3 flatNormal = normalize(cross(ddx(vsPosition),ddy(vsPosition)));
	
	//if(Input.vPosition.z > expDepth)
	//	discard;
	
	//return float4(Pl_PositionView, 1);
	
	// Get direction and distance from the light to that position
	float3 lightDir = Pl_PositionView - vsPosition;
	float distance = length(lightDir);
	lightDir /= distance; // Normalize the direction
	
	// Do some simple NdL-Lighting
	float3 litN = normalize(mul((float3x3)PL_InvView, wet.rippleN));   // G-buffer normal plus rain ripples/drop rings
	float ndl = max(0, dot(lightDir, litN));
	
	// Apply dynamic shadow
	bool taaActive = PL_JitterOffset.x != 0.0f || PL_JitterOffset.y != 0.0f;
	float shadow = PLS_SampleShadowCube(TX_ShadowCube, SS_Comp, wsPosition, wsNormal, Pl_PositionWorld, PL_ShadowRange, taaActive);
	//return float4(ndl.rrr,1);
	
	// Get rid of lighting on the backfaces of normalmapped surfaces
	//ndl *= saturate(dot(lightDir, flatNormal)  / 0.00001f);
	
	// Compute range falloff
	float falloff = PLS_ComputeRangeFalloff(distance, PL_Range);
	
	// Compute specular lighting
	float3 V = normalize(-vsPosition);
	float3 H = normalize(lightDir + V);
	float spec = PLS_CalcBlinnPhongLighting(litN, H) * PL_Color.w;
	float specMod = PLS_ComputeSpecMod(diffuse.rgb);
	float3 lighting = saturate(PLS_ComputePointLightLighting(diffuse.rgb, PL_Color.rgb, ndl, falloff, spec, specIntensity, specPower, specMod));

	// Wet ground: water-film reflection, kept out of the clamp above so it can go HDR.
	[branch]
	if (wet.wetness > 0.0f && PL_WetLightReflections > 0.0f)
	{
		float3 coatN = normalize(mul((float3x3)PL_InvView, wet.coatN));
		lighting += PL_Color.rgb * WetCoatRolloff(WetCoatSpecular(coatN, V, lightDir, distance, wet.roughness)
			* falloff * wet.wetness * PL_WetCoatScale * PL_WetLightReflections);
	}

	lighting *= shadow;
	
	//lighting = GetShadow(uv);
	
	// If this is an indoor-light, and this pixel already gets light from the sun, don't light it here.
	//float indoor = 1.0f - PL_Outdoor;
	//float indoorPixel = diffuse.a < 0.5f ? 1.0f : 0.0f;
	//lighting *= saturate(PL_Outdoor + indoor * indoorPixel);
	//lighting = indoorPixel;
	
	//return float4(0.2f,0.2f,0.2f,1);
	//return float4(ndl.rrr,1);
	// A baked light hands over to the far field (added by the sun pass) with distance
	[branch]
	if (PL_FarField.x > 0.5f)
		lighting *= 1.0f - FF_Weight(length(vsPosition), PL_FarField.y, PL_FarField.z, TX_FarField.Load(int3(Input.vPosition.xy, 0)).w);
	return float4(lighting,1);
}

