//--------------------------------------------------------------------------------------
// World/VOB-Pixelshader for G2D3D11 by Degenerated
//--------------------------------------------------------------------------------------
#include <AtmosphericScattering.h>
#include <FFFog.h>
#include <DS_Defines.h>
#include <Toolbox.h>

cbuffer MI_MaterialInfo : register( b2 )
{
	float MI_SpecularIntensity;
	float MI_SpecularPower;
	float MI_NormalmapStrength;
	float MI_ParallaxOcclusionStrength;
	
	float4 MI_Color;
}

cbuffer DIST_Distance : register( b3 )
{
	float DIST_DrawDistance;
	float3 DIST_Pad;
}

//--------------------------------------------------------------------------------------
// Textures and Samplers
//--------------------------------------------------------------------------------------
SamplerState SS_Linear : register( s0 );
SamplerState SS_samMirror : register( s1 );
Texture2D	TX_Texture0 : register( t0 );
Texture2D	TX_Texture1 : register( t1 );
Texture2D	TX_Texture2 : register( t2 );
TextureCube	TX_ReflectionCube : register( t4 );
Texture2D	TX_DetailTexture : register( t20 );
Texture2D	TX_EnvTexture : register( t29 );
Texture2DArray	TX_CompiledLightmaps : register( t30 );

#include <MaterialFx.h>
#include <include/FarField.h>
#include <include/ZenGinEnvMap.hlsl>
#include <include/MaterialLayer.h>

// ZenGin's MUL2 detail stage, folded into the gamma-space albedo (exact for diffuse light).
float3 ApplyDetailTexture( float3 albedo, float2 uv )
{
	[branch]
	if ( MaterialDetailScale > 0.0f )
		albedo = saturate( albedo * 2.0f * TX_DetailTexture.Sample( SS_Linear, uv * MaterialDetailScale ).rgb );
	return albedo;
}

// ZenGin's env overlay stage: blended (additive when the alpha is negative), alpha scaled by the object's light.
// Metal and glass items (VS_ExInstancedObj: no tangent, the shine in .w) replace the material's strength.
float3 ApplyEnvMap( float3 color, float3 nrmVS, float3 geomNrmVS, float3 viewPosVS, float objectLight, float4 tangent )
{
	float envAlpha = MaterialEnvAlpha;
	const uint item = dot( tangent.xyz, tangent.xyz ) < 0.25f ? (uint)( max( tangent.w, 0.0f ) + 0.5f ) : 0u;
	if ( item != 0u && MaterialItemEnv.x != 0.0f )
	{
		envAlpha = MaterialItemEnv.x * ( ( item & 3u ) == 2u ? ZENGIN_ITEM_ENV_METAL : ZENGIN_ITEM_ENV_GLASS );
		if ( item & 4u ) objectLight = MaterialItemEnv.y;
	}
	[branch]
	if ( envAlpha != 0.0f )
	{
		// ZenGin's own texture follows the vertex normal
		float3 r = reflect( normalize( viewPosVS ), normalize( MaterialEnvSphere > 0.5f ? geomNrmVS : nrmVS ) );
		float3 rWS = normalize( float3( dot( r, MaterialViewToWorld[0].xyz ), dot( r, MaterialViewToWorld[1].xyz ), dot( r, MaterialViewToWorld[2].xyz ) ) );
		float4 env = MaterialEnvSphere > 0.5f
			? TX_EnvTexture.Sample( SS_Linear, MaterialEnvSphere > 1.5f ? ZenGinWaterEnvUv( rWS ) : ZenGinEnvUv( r ) )
			: float4( TX_ReflectionCube.Sample( SS_Linear, rWS ).rgb, 1.0f );
		float a = saturate( abs( envAlpha ) * objectLight ) * env.a;
		color = envAlpha < 0.0f ? color + env.rgb * a : lerp( color, env.rgb, a );
	}
	return color;
}

#ifdef FORWARD_PLUS
#include <include/ForwardPlusLighting.hlsl>
#endif
#include <include/SnowD3D11.h>   // ground snow (include/SnowSurface.hlsl, shared with D3D12)
#ifdef FORWARD_PLUS
// Pre-computed screen-space CSM shadow mask from the shadow mask pre-pass (bound at t12)
Texture2D FP_ShadowMask : register( t12 );
// Screen-space AO mask (R8). Applied to indirect light only. White = no occlusion.
Texture2D FP_AOMask : register( t13 );
#endif

//--------------------------------------------------------------------------------------
// Input / Output structures
//--------------------------------------------------------------------------------------
struct PS_INPUT
{
	float2 vTexcoord		: TEXCOORD0;
	float2 vTexcoord2		: TEXCOORD1;
	float4 vDiffuse			: TEXCOORD2;
	float3 vNormalVS		: TEXCOORD4;
	float3 vViewPosition	: TEXCOORD5;
	float4 vCurrClipPos     : TEXCOORD6;  // Current clip position for velocity (from instanced VS)
	float4 vPrevClipPos     : TEXCOORD7;  // Previous clip position for velocity (from instanced VS)
	// Precomputed view-space tangent (xyz) + bitangent handedness (w). Appended LAST so existing
	// interpolator registers stay put. Zero for geometry that doesn't supply one (perturb_normal
	// then falls back to screen-space derivatives).
	float4 vTangent			: TEXCOORD3;
	float4 vPosition		: SV_POSITION;
	float4 vFarField		: TEXCOORD8;   // static-light far field (VS_ExPacked / VS_ExInstancedObj): rgb irradiance, w valid
};

// Calculate screen-space velocity from clip positions
float2 CalculateVelocity(float4 currClipPos, float4 prevClipPos)
{
	// Handle edge case where clip positions are invalid (w == 0)
	if (currClipPos.w == 0.0 || prevClipPos.w == 0.0)
		return float2(0, 0);
	
	// Perspective divide to get NDC [-1,1]
	float2 currNDC = currClipPos.xy / currClipPos.w;
	float2 prevNDC = prevClipPos.xy / prevClipPos.w;
	
	// Convert NDC to UV space [0,1]
	// Note: Y is flipped between NDC (Y+ up) and UV (Y+ down)
	float2 currUV = float2(currNDC.x * 0.5 + 0.5, 1.0 - (currNDC.y * 0.5 + 0.5));
	float2 prevUV = float2(prevNDC.x * 0.5 + 0.5, 1.0 - (prevNDC.y * 0.5 + 0.5));
	
	// Velocity = current - previous (where the pixel came from)
	float2 velocity = prevUV - currUV;
	
	return velocity;
}

//--------------------------------------------------------------------------------------
// Pixel Shader
//--------------------------------------------------------------------------------------
#ifdef FORWARD_PLUS
//--------------------------------------------------------------------------------------
// Forward+ Lit Output
//--------------------------------------------------------------------------------------
FORWARD_PLUS_PS_OUTPUT PSMain( PS_INPUT Input )
{
	FORWARD_PLUS_PS_OUTPUT output;
	Input.vFarField = FF_ResolveLightmap(Input.vFarField, TX_CompiledLightmaps, SS_Linear);

	float4 color = TX_Texture0.Sample(SS_Linear, Input.vTexcoord);
	
#if ALPHATEST == 1
	// clip but only use z approximation
	ClipDistanceEffect(abs(Input.vViewPosition.z), DIST_DrawDistance, color.r * 2 - 1, 500.0f);

	float alphaCoverage = DoAlphaTestCoverage(color.a);
#endif
#if NORMALMAPPING == 1
	float3 nrm = perturb_normal(Input.vNormalVS, Input.vViewPosition, Input.vTangent, TX_Texture1, Input.vTexcoord, SS_Linear, MI_NormalmapStrength);
#else
	float3 nrm = normalize(Input.vNormalVS);
#endif
	ApplyMaterialLayer(Input.vTexcoord, Input.vNormalVS, Input.vViewPosition, Input.vTangent, color.rgb, nrm);
	color.rgb = ApplyDetailTexture(color.rgb, Input.vTexcoord);

	float4 fx;
#if FXMAP == 1
	fx = TX_Texture2.Sample(SS_Linear, Input.vTexcoord);
#else
	fx = 1.0f;
#endif

	const bool ignoreSun = Input.vDiffuse.w < -0.5f;   // VS_ExPacked: an ignoreSunLight world poly
	float specIntensity = ignoreSun ? 0.0f : MI_SpecularIntensity * fx.r;
	float specPower = MI_SpecularPower * fx.g;
	float vertLighting = Input.vDiffuse.y;

	const SnowD3D11Result snow = ApplySnowD3D11(Input.vViewPosition, normalize(Input.vNormalVS), Input.vTexcoord2,
		color.rgb, nrm, specIntensity, specPower);

	float3 vsPosition = Input.vViewPosition;
	float3 wsPosition = mul(float4(vsPosition, 1), SQ_InvView).xyz;
	
	float pixelDistZ = abs(vsPosition.z);

	// CSM shadow source is toggleable in Forward+: precomputed screen-space mask or direct CSM.
	float shadow = vertLighting;
#if SHD_ENABLE
	float3 wsNormal = normalize(mul(float4(nrm, 0.0f), SQ_InvView).xyz); 
	[branch]
	if (AC_LightPos.y > 0 || SQ_MoonLight.w > 0.5f) // the sun by day, the moon at night
	{
		#if FP_USE_SHADOW_MASK
			float2 screenUV = Input.vPosition.xy / FP_ViewportSize;
			shadow = FP_ShadowMask.SampleLevel( SS_Linear, screenUV, 0 ).r;
		#else
			float3 wsLightDirection = SQ_LightDirectionWS;

			float rawNoL = dot(wsNormal, wsLightDirection);

			float shadowNoL = saturate(rawNoL);
			float slopeScale = sqrt(saturate(1.0f - shadowNoL * shadowNoL));

			float constantDepthBias = 0.000003f;

			// Pass the UN-biased position plus normal/slope; the normal-offset bias is applied
			// per cascade inside the function so the blended (coarser) cascade isn't under-biased.
			shadow = ComputeCascadedShadowValueSoft(wsPosition, wsNormal, slopeScale, vsPosition.z, vertLighting, constantDepthBias, Input.vPosition.xy);

		#endif 
	} else {
        // Night-time sky ambient:
        // saturate(wsNormal.y) restricts the value to [0, 1].
        // Facing up = 1, Facing sides/down = 0.
        shadow = saturate(wsNormal.y) * vertLighting;
    }
#endif

	// Screen-space AO mask, applied to indirect/ambient light only (not direct sun),
	// so it doesn't produce deep shadows on ground/objects that are lit strongly by the sun.
	float ssao = FP_AOMask.Load( int3( int2( Input.vPosition.xy ), 0 ) ).r;

	// Sun lighting
	float3 litPixel = FP_ComputeSunLighting(wsPosition, vsPosition, nrm, color.rgb, specIntensity, specPower, shadow, vertLighting, ssao);
	// Light on snow (include/SnowSurface.hlsl, as the deferred sun pass): D3D11's sun term has no 1/pi, hence times pi
	[branch]
	if ( snow.lit > 0.0f && !ignoreSun )
	{
		const float3 snowSun = ( SQ_MoonLight.w > 0.5f ? SQ_MoonLight.rgb : SQ_LightColor.rgb * SQ_LightColor.a ) * 3.14159265f;
		litPixel = ApplySnowLightAt(litPixel, SQ_InvView[3].xyz, wsPosition, snowSun, SQ_LightDirectionWS, shadow,
			lerp(1.0f, vertLighting, SQ_WorldAOStrength) * ssao);
	}
	if ( ignoreSun ) litPixel = color.rgb * IGNORE_SUN_LIGHT;
	// Indoor movers: the original renderer's ambient level; the point lights below stay per pixel
	litPixel *= FF_EngineLight( Input.vFarField.w );
	
	// Atmospheric scattering
	litPixel = ApplyAtmosphericScatteringGround(wsPosition, litPixel);

	// Point lights, only when close enough; baked static ones hand over to the far field with distance
	const float farFieldWeight = FF_Weight(length(vsPosition), FP_FarFieldNear, FP_FarFieldInvFade, Input.vFarField.w);
	if (SQ_FarField.z > 2.5f) litPixel *= 1.0f - farFieldWeight;   // indoor world: the bake is all the static light, darkness included
	[branch]
	if (pixelDistZ < 6000.0f) 
	{
		litPixel += FP_ComputePointLighting(wsPosition, vsPosition, nrm, color.rgb, specIntensity, specPower, Input.vPosition.xy, farFieldWeight);
	}
	litPixel += color.rgb * Input.vFarField.rgb * farFieldWeight;
	litPixel = ApplyEnvMap(litPixel, nrm, Input.vNormalVS, vsPosition, Input.vDiffuse.x, Input.vTangent);

	float focusBrightness = 1.0f + step(1.5f, Input.vDiffuse.w);
#if ALPHATEST == 1
	output.vColor = float4(litPixel * focusBrightness, alphaCoverage);
#else
	output.vColor = float4(litPixel * focusBrightness, 1);
#endif
	output.vNrm = EncodeNormalGBuffer(nrm);
	output.vVelocity = CalculateVelocity(Input.vCurrClipPos, Input.vPrevClipPos);

	return output;
}

#else // !FORWARD_PLUS
//--------------------------------------------------------------------------------------
// Deferred GBuffer Output
//--------------------------------------------------------------------------------------
#if ALPHATEST_SHADOWS == 1
void PSMain( PS_INPUT Input )
{
	float4 color = TX_Texture0.Sample(SS_Linear, Input.vTexcoord);

	// clip but only use z approximation
	ClipDistanceEffect(abs(Input.vViewPosition.z), DIST_DrawDistance, color.r * 2 - 1, 500.0f);

	DoAlphaTest(color.a);
}


// Disable regular shader
DEFERRED_PS_OUTPUT PSMainDISABLED( PS_INPUT Input ) : SV_TARGET
#else
DEFERRED_PS_OUTPUT PSMain( PS_INPUT Input ) : SV_TARGET
#endif
{
	DEFERRED_PS_OUTPUT output;
	Input.vFarField = FF_ResolveLightmap(Input.vFarField, TX_CompiledLightmaps, SS_Linear);

	float4 color = TX_Texture0.Sample(SS_Linear, Input.vTexcoord);
	
	// Do alphatest if wanted
#if ALPHATEST == 1
	// clip but only use z approximation
	ClipDistanceEffect(abs(Input.vViewPosition.z), DIST_DrawDistance, color.r * 2 - 1, 500.0f);
	
	// WorldMesh can always do the alphatest
	DoAlphaTest(color.a);
#endif
	
	// Apply normalmapping if wanted
#if NORMALMAPPING == 1
	float3 nrm = perturb_normal(Input.vNormalVS, Input.vViewPosition, Input.vTangent, TX_Texture1, Input.vTexcoord, SS_Linear, MI_NormalmapStrength);
#else
	float3 nrm = normalize(Input.vNormalVS);
#endif
	
	float4 fx;
#if FXMAP == 1
	fx = TX_Texture2.Sample(SS_Linear, Input.vTexcoord);
#else
	fx = 1.0f;
#endif
	
	ApplyMaterialLayer(Input.vTexcoord, Input.vNormalVS, Input.vViewPosition, Input.vTangent, color.rgb, nrm);
	color.rgb = ApplyDetailTexture(color.rgb, Input.vTexcoord);
	// The G-buffer has no room for an unlit term, so the env stage joins the albedo and gets lit with it.
	color.rgb = ApplyEnvMap(color.rgb, nrm, Input.vNormalVS, Input.vViewPosition, Input.vDiffuse.x, Input.vTangent);

	const bool ignoreSun = Input.vDiffuse.w < -0.5f;   // VS_ExPacked: an ignoreSunLight world poly
	float rawSpecIntensity = ignoreSun ? 0.0f : MI_SpecularIntensity * fx.r; // fix negative specular intensity here.
	float specPower = MI_SpecularPower * fx.g;
	// Ground snow over the surface; its amount rides in the specular power for the sun pass (DS_Defines.h)
	const SnowD3D11Result snow = ApplySnowD3D11(Input.vViewPosition, normalize(Input.vNormalVS), Input.vTexcoord2,
		color.rgb, nrm, rawSpecIntensity, specPower);

	output.vDiffuse = float4(color.rgb, Input.vDiffuse.y);
	output.vFarField = Input.vFarField;
	//output.vDiffuse = float4(Input.vTexcoord2, 0, 1);
	//output.vDiffuse = float4(Input.vNormalVS, 1);

	output.vNrm = EncodeNormalGBuffer(nrm);

	// Encode focused flag as negative specIntensity so it survives into the deferred lighting pass.
	// PS_DS_AtmosphericScattering decodes it and applies the brightness boost post-lighting.
	bool focused = Input.vDiffuse.w > 1.5f;
	output.vSI_SP.x = focused ? -(rawSpecIntensity + 0.001f) : rawSpecIntensity;
	output.vSI_SP.y = ignoreSun ? -1.0f : EncodeSnowSpecPower(specPower, snow.lit);
	
	// Calculate velocity for motion vectors
	// For instanced objects (VOBs, skeletal meshes), vCurrClipPos/vPrevClipPos come from VS
	// For world mesh, these will be (0,0,0,0) resulting in zero velocity
	output.vVelocity = CalculateVelocity(Input.vCurrClipPos, Input.vPrevClipPos);
	
	return output;
}
#endif // FORWARD_PLUS

