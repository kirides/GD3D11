#ifndef SNOW_D3D11_H
#define SNOW_D3D11_H
// Ground snow for the D3D11 renderer: the shared snow shading (include/SnowSurface.hlsl, the same code the D3D12/Vulkan
// passes run) on D3D11's bound slots. PS_Diffuse puts the snow into the surface before it is lit (Forward+) or written
// to the G-buffer (deferred), PS_Grass frosts the blades. Filled by D3D11GraphicsEngine::BindSnowResources (SnowCB at
// b9, the rain map at t27, the footprint map at t28, the comparison sampler at s2).
//
// D3D11 lights gamma-space albedo, so the snow (linear) is blended in linear and converted back. The G-buffer carries
// what the deferred sun pass needs for the light on snow (ApplySnowLightAt) and the wetness under it: the snow amount,
// encoded in the specular power (DS_Defines.h EncodeSnowSpecPower).

#include <include/SnowSurface.hlsl>
#include <include/RainWetnessSample.h>

cbuffer SnowCB : register( b9 )
{
	matrix SN_InvView;          // view -> world of the camera the scene is drawn with
	matrix SN_RainViewProj;     // the rain/sky occlusion map's camera
	float3 SN_CamPos;
	float  SN_Cover;            // GetSnowCover x GroundSnowStrength; 0 = no snow (SnowTracks::ShadedCover)
	float  SN_PrintFill;        // footprint map: its fill clock (SnowTrackMap)
	float  SN_PrintDepth;       // world units a full print sinks at this cover
	int2   SN_PrintOrigin;      // the map window's minimum world texel
	uint   SN_RainValid;        // the rain map was drawn this frame; without it there is no snow (as on D3D12)
	uint   SN_PrintValid;       // the footprint map is bound
	float2 SN_Pad;
	float4 SN_Heat[SNOW_HEAT_MAX];   // fires melting the snow (SnowTracks::HeatSources), w = radius, 0 = unused
};

Texture2D TX_SnowRainMap : register( t27 );
Texture2D<uint> TX_SnowPrints : register( t28 );
#ifndef FORWARD_PLUS   // ForwardPlusLighting.hlsl declares it at the same slot
SamplerComparisonState SS_Comp : register( s2 );
#endif

bool SnowActive()
{
	return SN_Cover > 0.0f && SN_RainValid != 0u;
}

float3 SnowViewToWorldDir( float3 v )
{
	return normalize( mul( v, (float3x3)SN_InvView ) );
}

float3 SnowWorldToViewDir( float3 w )
{
	// SN_InvView's rotation is orthonormal: its transpose takes world back to view
	return normalize( mul( (float3x3)SN_InvView, w ) );
}

// Skinned draws (VS_ExSkeletal) mark themselves in vTexcoord2: y <= SNOW_SKINNED_FLAG, x = the rest-pose snow mask
// (SkinSnowRestMask), and -(y - SNOW_SKINNED_FLAG) = the character's own snow (SnowTracks::ActorWeather), < 0 = none.
static const float SNOW_SKINNED_FLAG = -1000.0f;

struct SnowD3D11Result
{
	float amount;   // the snow on this fragment; 0 = none (what the deferred lighting gets as g_SnowLit)
	float lit;      // g_SnowLit for the light on snow
};

// Snow over a PS_Diffuse surface, before it is lit or stored. albedoGamma = the texel colour as D3D11 lights it,
// nrmVS = the shading normal (view space), geomNrmVS = the interpolated vertex normal (view space). specIntensity and
// specPower (Blinn-Phong) go toward rough snow. Leaves g_SnowLit/g_SnowLitN/g_SnowLitAlbedo for ApplySnowLightAt.
SnowD3D11Result ApplySnowD3D11( float3 posVS, float3 geomNrmVS, float2 skinTag, inout float3 albedoGamma,
	inout float3 nrmVS, inout float specIntensity, inout float specPower )
{
	SnowD3D11Result r;
	r.amount = 0.0f;
	r.lit = 0.0f;
	g_SnowLit = 0.0f;

	const bool skinned = skinTag.y <= SNOW_SKINNED_FLAG + 0.5f;
	const float actorSnow = skinned ? -( skinTag.y - SNOW_SKINNED_FLAG ) : -1.0f;
	[branch]
	if ( SnowActive() || actorSnow > 0.0f )
	{
		const float3 wpos = mul( float4( posVS, 1.0f ), SN_InvView ).xyz;
		const float3 geomN = SnowViewToWorldDir( geomNrmVS );
		const uint surface = skinned ? SNOW_SURFACE_SKINNED : SNOW_SURFACE_GROUND;

		float snow = 0.0f;
		SnowPrint pr = NoSnowPrint();
		[branch]
		if ( skinned && actorSnow >= 0.0f )
		{
			snow = ActorSnowAmount( geomN, actorSnow );   // the character's own snow (SnowTracks), as ApplyActorWeather
		}
		else
		{
			const float reach = SampleRainReachFull( TX_SnowRainMap, SS_Comp, SN_RainViewProj, wpos )
				* RainOpenAbove( TX_SnowRainMap, SS_Comp, SN_RainViewProj, wpos );
			const float melt = skinned ? 0.0f : SnowHeatMelt( SN_Heat, wpos );
			snow = SnowAmountAt( SN_Cover * ( 1.0f - melt ), SN_CamPos, wpos, geomN, reach, surface );
			[branch]
			if ( snow > 0.0f && !skinned && SN_PrintValid != 0u )
			{
				SnowPrintMap pm;
				pm.fill = SN_PrintFill;
				pm.depth = SN_PrintDepth;
				pm.origin = SN_PrintOrigin;
				pr = SampleSnowPrintFrom( TX_SnowPrints, pm, SN_CamPos, wpos );
				snow = SnowAfterPrintOf( snow, pr, SN_Cover );
			}
		}

		[branch]
		if ( snow > 0.0f )
		{
			g_SkinSnowMask = skinned ? skinTag.x : 0.0f;
			float3 N = SnowViewToWorldDir( nrmVS );
			float3 albedo = pow( saturate( albedoGamma ), 2.2f );
			float3 orm = float3( 1.0f, 0.5f, 0.0f );   // D3D11 has no material AO or roughness: only the snow's own matter
			ApplySnowSurfaceAt( SN_CamPos, snow, wpos, geomN, surface, N, albedo, orm );
			[branch]
			if ( g_SnowLit > 0.0f )   // skinned patches can leave nothing
			{
				if ( !skinned ) ApplySnowPrintOf( pr, snow, SN_PrintDepth, N, albedo, orm );
				albedoGamma = pow( max( albedo, 0.0f ), 1.0f / 2.2f );
				g_SnowLitN = N;
				g_SnowLitAlbedo = albedoGamma;
				nrmVS = SnowWorldToViewDir( N );
				// Snow is rough and dull: the Blinn-Phong lobe fades to a faint, broad sheen
				specIntensity = lerp( specIntensity, 0.05f, g_SnowLit );
				specPower = lerp( specPower, 6.0f, g_SnowLit );
				r.amount = snow;
				r.lit = g_SnowLit;
			}
		}
	}
	return r;
}

// Grass blades (PS_Grass): a lighter, patchy frosting from one rain-map tap. albedoGamma as D3D11 lights it.
void ApplyGrassSnowD3D11( float3 wpos, inout float3 albedoGamma )
{
	[branch]
	if ( !SnowActive() ) return;
	float3 albedo = pow( saturate( albedoGamma ), 2.2f );
	ApplyGrassSnowAt( SN_Cover * ( 1.0f - SnowHeatMelt( SN_Heat, wpos ) ), SampleRainReachOneTap( TX_SnowRainMap, SS_Comp, SN_RainViewProj, wpos ), SN_CamPos, wpos, albedo );
	albedoGamma = pow( max( albedo, 0.0f ), 1.0f / 2.2f );
}

#endif
