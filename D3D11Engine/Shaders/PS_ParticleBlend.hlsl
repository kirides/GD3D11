//--------------------------------------------------------------------------------------
// Alpha-blended particles (smoke, ground mist, dust, steam): PS_Simple plus the weather and time of day.
// Gothic draws them as unlit vertex colours, so they glowed at full brightness at night and kept their clear-day
// tint in rain. Under open sky they now follow the light: greyer, darker and thinner in rain or overcast, warmer
// while the sun is low, dim and cool at night. Clear day is left exactly as before, and so is everything under a
// roof or in an indoor world. Additive and multiplicative particles (fire, magic, glows) keep PS_Simple.
// Mirrors Shaders/D3D12/Particle.hlsl (ApplyParticleWeather, ParticleSkyExposure); idea from the MarcoMarwin fork.
//--------------------------------------------------------------------------------------

#include <TransparencyFog.h>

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

// How much open sky a particle sees: 1 outdoors, 0 under a roof or in a cave. Read once at the particle's centre
// (5-tap PCF, about 1 m wide), so a puff straddling a door frame changes as a whole. Outside the map: open sky.
float ParticleSkyExposure( float3 center )
{
	[branch] if ( PW_RainMapValid == 0u ) return 1.0f;
	float4 clip = mul( float4( center, 1.0f ), PW_RainViewProj );
	clip.xyz /= clip.w;
	const float2 uv = clip.xy * float2( 0.5f, -0.5f ) + 0.5f;
	if ( any( uv < 0.0f ) || any( uv > 1.0f ) || clip.z < 0.0f || clip.z > 1.0f )
		return 1.0f;
	const float sx = length( float3( PW_RainViewProj._11, PW_RainViewProj._21, PW_RainViewProj._31 ) );
	const float sy = length( float3( PW_RainViewProj._12, PW_RainViewProj._22, PW_RainViewProj._32 ) );
	const float sz = length( float3( PW_RainViewProj._13, PW_RainViewProj._23, PW_RainViewProj._33 ) );
	const float2 r = float2( sx, sy ) * 50.0f;            // 0.5 m in uv
	const float z = clip.z - ( 0.0001f + 50.0f * sz );     // 0.5 m bias: a puff just under an eave still counts as covered
	float sum = TX_RainShadowmap.SampleCmpLevelZero( SS_Comp, uv, z );
	sum += TX_RainShadowmap.SampleCmpLevelZero( SS_Comp, uv + float2(  r.x,  r.y ), z );
	sum += TX_RainShadowmap.SampleCmpLevelZero( SS_Comp, uv + float2( -r.x,  r.y ), z );
	sum += TX_RainShadowmap.SampleCmpLevelZero( SS_Comp, uv + float2(  r.x, -r.y ), z );
	sum += TX_RainShadowmap.SampleCmpLevelZero( SS_Comp, uv + float2( -r.x, -r.y ), z );
	return sum * 0.2f;
}

// Linear-light factors, as D3D12 applies them to the linearised colour.
float3 ApplyParticleWeather( float3 rgb, inout float alpha, float exposure )
{
	const float night = saturate( -PW_SunHeight * 4.0f );   // same ramp as the sky's stars
	const float dusk = smoothstep( 0.2f, 0.0f, PW_SunHeight ) * ( 1.0f - night );
	const float rain = saturate( PW_RainFx ) * exposure;
	const float weather = max( rain, saturate( PW_Overcast ) * 0.65f * exposure );

	// Rain / overcast: colour drains toward the grey of the weather sky, and the haze dims the puff
	const float luma = dot( rgb, float3( 0.2126f, 0.7152f, 0.0722f ) );
	rgb = lerp( rgb, luma * PW_WeatherTint, weather * 0.7f );
	rgb *= lerp( 1.0f, 0.72f, weather * ( 1.0f - night ) );
	alpha *= lerp( 1.0f, 0.75f, rain );   // rain beats smoke and mist down

	// Low sun (less of it under a grey sky), then night: moon and sky light only
	rgb *= lerp( float3( 1.0f, 1.0f, 1.0f ), float3( 1.0f, 0.82f, 0.64f ), dusk * 0.6f * exposure * ( 1.0f - weather ) );
	rgb *= lerp( float3( 1.0f, 1.0f, 1.0f ), float3( 0.28f, 0.32f, 0.40f ), night * exposure );
	return rgb;
}

float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	float4 color = TX_Texture0.Sample( SS_Linear, Input.vTexcoord );
	color *= float4( Input.vDiffuse.rgb, saturate( Input.vDiffuse.w ) );

	// Clear day: nothing to do, and the exposure taps are skipped
	[branch]
	if ( PW_WeatherActive != 0u && ( PW_RainFx > 0.0f || PW_Overcast > 0.0f || PW_SunHeight < 0.2f ) )
	{
		// D3D11 draws particles in gamma space; the factors are linear-light, like on D3D12
		float3 lin = pow( saturate( color.rgb ), 2.2f );
		lin = ApplyParticleWeather( lin, color.a, ParticleSkyExposure( Input.vNormalVS ) );
		color.rgb = pow( max( lin, 0.0f ), 1.0f / 2.2f );
	}

	return float4( ApplyTransparencyFog( color.rgb, Input.vViewPosition ), color.a );
}
