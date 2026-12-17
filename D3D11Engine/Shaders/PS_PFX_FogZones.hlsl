//--------------------------------------------------------------------------------------
// Fog zones, generate: marches the half-resolution mist layer (include/FogZones.hlsl)
//--------------------------------------------------------------------------------------
#include <AtmosphericScattering.h>

float3 FogZoneScatterGround( float3 worldPos, float3 color ) { return ApplyAtmosphericScatteringGround( worldPos, color, true ); }

#include <include/FogZones.hlsl>

Texture2D TX_Depth : register( t0 );   // full-resolution scene depth

struct PS_INPUT
{
	float2 vTexcoord : TEXCOORD0;
	float3 vEyeRay : TEXCOORD1;
	float4 vPosition : SV_POSITION;
};

struct PS_OUTPUT
{
	float4 Fog : SV_TARGET0;
	float Depth : SV_TARGET1;
};

PS_OUTPUT PSMain( PS_INPUT Input )
{
	uint width, height;
	TX_Depth.GetDimensions( width, height );
	int2 maxPixel = int2( width, height ) - 1;
	int2 base = int2( floor( Input.vTexcoord * float2( width, height ) + 0.5f ) ) - 1;
	float4 footprint = float4(
		TX_Depth.Load( int3( clamp( base, 0, maxPixel ), 0 ) ).r,
		TX_Depth.Load( int3( clamp( base + int2( 1, 0 ), 0, maxPixel ), 0 ) ).r,
		TX_Depth.Load( int3( clamp( base + int2( 0, 1 ), 0, maxPixel ), 0 ) ).r,
		TX_Depth.Load( int3( clamp( base + int2( 1, 1 ), 0, maxPixel ), 0 ) ).r );

	PS_OUTPUT o;
	o.Fog = GenerateFogZoneTexel( Input.vTexcoord, footprint, Input.vPosition.xy, o.Depth );
	return o;
}
