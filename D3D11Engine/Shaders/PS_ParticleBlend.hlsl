//--------------------------------------------------------------------------------------
// Alpha-blended particles (smoke, ground mist, dust, steam): PS_Simple plus the weather and time of day.
// Gothic draws them as unlit vertex colours, so they glowed at full brightness at night and kept their clear-day
// tint in rain. Under open sky they now follow the light: greyer, darker and thinner in rain or overcast, warmer
// while the sun is low, dim and cool at night. Clear day is left exactly as before, and so is everything under a
// roof or in an indoor world. Additive and multiplicative particles (fire, magic, glows) keep PS_Simple.
// The weather step is include/ParticleWeather.hlsl, shared with Shaders/D3D12/Particle.hlsl.
//--------------------------------------------------------------------------------------

#include <TransparencyFog.h>
#include <include/ParticleWeather.hlsl>

SamplerState SS_Linear : register( s0 );
SamplerComparisonState SS_Comp : register( s2 );   // rain map (sky exposure)
Texture2D	TX_Texture0 : register( t0 );
Texture2D	TX_RainShadowmap : register( t4 );

// ParticleWeatherConstantBuffer in ConstantBufferStructs.h, filled by D3D11GraphicsEngine::DrawFrameParticles.
cbuffer ParticleWeather : register( b3 )
{
	matrix PW_RainViewProj;   // rain/sky occlusion map camera
	float PW_RainFx;          // GetRainFXWeight: rain or snow falling now
	float PW_Overcast;        // GSky overcast (AC_Weather.x)
	float PW_SunHeight;       // AC_LightPos.y
	uint PW_RainMapValid;     // the rain map was drawn this frame; else everything counts as open sky
	float3 PW_WeatherTint;    // GSky weather tint (AC_Weather.yzw), multiplies a grey
	uint PW_WeatherActive;    // outdoor world with a sky; 0 = leave particles alone
};

struct PS_INPUT
{
	float2 vTexcoord		: TEXCOORD0;
	float2 vTexcoord2		: TEXCOORD1;
	float4 vDiffuse			: TEXCOORD2;
	float3 vNormalVS		: TEXCOORD4;   // VS_ParticlePoint: the particle's own world position (for its sky exposure)
	float3 vViewPosition	: TEXCOORD5;
	float4 vCurrClipPos     : TEXCOORD6;
	float4 vPrevClipPos     : TEXCOORD7;
	float4 vTangent			: TEXCOORD3;
	float4 vPosition		: SV_POSITION;
};

float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	float4 color = TX_Texture0.Sample( SS_Linear, Input.vTexcoord );
	color *= float4( Input.vDiffuse.rgb, saturate( Input.vDiffuse.w ) );

	ParticleWeatherState w;
	w.rainFx = PW_RainFx;
	w.overcast = PW_Overcast;
	w.sunHeight = PW_SunHeight;
	w.tint = PW_WeatherTint;
	w.active = PW_WeatherActive;
	[branch]
	if ( ParticleWeatherWanted( w ) )
	{
		const float exposure = PW_RainMapValid != 0u ? ParticleSkyExposure( TX_RainShadowmap, SS_Comp, PW_RainViewProj, Input.vNormalVS ) : 1.0f;
		// D3D11 draws particles in gamma space; the factors are linear-light, like on D3D12
		float3 lin = pow( saturate( color.rgb ), 2.2f );
		lin = ApplyParticleWeather( w, lin, color.a, exposure );
		color.rgb = pow( max( lin, 0.0f ), 1.0f / 2.2f );
	}

	return float4( ApplyTransparencyFog( color.rgb, Input.vViewPosition ), color.a );
}
