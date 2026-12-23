// Static-light far field (StaticLightFarField.h), D3D11 side: decoding the bake's per-vertex and per-VOB data.
// The world/VOB vertex shaders hand it to PS_Diffuse in vFarField (rgb = irradiance, w = 1 when present).
#ifndef FARFIELD_D3D11_H
#define FARFIELD_D3D11_H

static const float kVobFarFieldMax = 4.0;   // StaticLightFarField.cpp kVobFarMax

float3 FF_DecodeRGB9E5( uint v )
{
	const float scale = exp2( (float)( v >> 27 ) - 24.0f );
	return float3( v & 511u, ( v >> 9 ) & 511u, ( v >> 18 ) & 511u ) * scale;
}

// One wrapped world vertex of the bake: irradiance, or in an indoor world the place on a compiled lightmap
// (CompiledLightmaps::PackVertex), as uv and w = 2 + layer: FF_ResolveLightmap turns it into irradiance per pixel.
float4 FF_DecodeVertex( uint v )
{
	if ( ( v >> 30 ) == 3u )
		return float4( float2( ( v >> 11 ) & 2047u, v & 2047u ) / 2047.0f, 0.0f, 2.0f + ( ( v >> 22 ) & 255u ) );
	return float4( FF_DecodeRGB9E5( v ), 1.0f );
}

float4 FF_ResolveLightmap( float4 farField, Texture2DArray lightmaps, SamplerState samp )
{
	[branch] if ( farField.w > 1.5f )
		return float4( lightmaps.SampleLevel( samp, float3( farField.xy, round( farField.w - 2.0f ) ), 0 ).rgb, 1.0f );
	return farField;
}

// An indoor world's compiled light on a VOB (StaticLightFarField::MoverLight): ZenGin's one directional light plus ambient.
// dir = octahedral 4+4 bits towards the light.
float FF_EngineVobShade( uint dir, float3 worldNormal )
{
	float3 d;
	d.xy = float2( dir & 15u, ( dir >> 4 ) & 15u ) / 7.5f - 1.0f;
	d.z = 1.0f - abs( d.x ) - abs( d.y );
	if ( d.z < 0.0f ) d.xy = ( 1.0f - abs( d.yx ) ) * ( d.xy >= 0.0f ? 1.0f : -1.0f );
	return 0.4f + saturate( dot( worldNormal, normalize( d ) ) );
}

// Instance color's spare bytes (StaticLightFarField PackVob): .b = red, .r = blue, .a = 2-bit tag + 6-bit green.
// Tag 2 = baked, 1 = compiled light with its direction in .g
float4 FF_DecodeVob( float4 c, float3 worldNormal )
{
	const uint a = (uint)round( c.a * 255.0f );
	const uint tag = a >> 6;
	if ( tag != 1u && tag != 2u ) return 0.0f;
	const float3 s = float3( c.b, ( a & 63u ) / 63.0f, c.r );
	const float shade = tag == 1u ? FF_EngineVobShade( (uint)round( c.g * 255.0f ), worldNormal ) : 1.0f;
	return float4( s * s * kVobFarFieldMax * shade, 1.0f );
}

// The same light on a skinned model or a single attachment: a display color, w's fraction = direction / 1024
float4 FF_EngineVobLight( float4 color, float3 worldNormal )
{
	return float4( color.rgb * FF_EngineVobShade( (uint)( frac( color.w ) * 1024.0f ), worldNormal ), 1.0f );
}

// 0 near the camera (real lights), 1 where only the bake lights the static point lights. invFade 0 = no bake.
float FF_Weight( float distanceToCamera, float nearRadius, float invFade, float valid )
{
	if ( invFade <= 0.0f || valid <= 0.0f ) return 0.0f;
	return saturate( ( distanceToCamera - nearRadius ) * invFade );
}

// The original renderer's ambient level for an indoor mover (GP_Slot bits 19..27, VobInfo::EngineLight), carried in
// vFarField.w as -1 - level, so every far-field reader sees "no bake here" (movers never carry one). 1 = unscaled.
float4 FF_EncodeEngineLight( float4 farField, uint gpSlot )
{
	[branch] if ( gpSlot & ( 1u << 27 ) )
		return float4( 0.0f, 0.0f, 0.0f, -1.0f - ( ( gpSlot >> 19 ) & 0xFFu ) / 255.0f );
	return farField;
}

// Scales sun, sky and the rest of the ambient; point lights stay per pixel (Vob.hlsl's EngineLightScale on D3D12).
float FF_EngineLight( float farFieldW )
{
	return farFieldW < -0.5f ? saturate( -farFieldW - 1.0f ) : 1.0f;
}

#endif
