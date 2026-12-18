//--------------------------------------------------------------------------------------
// Fog zones, composite: upsamples the mist layer onto the scene and dims the view in _SUB zones (ONE / INV_SRC_ALPHA)
//--------------------------------------------------------------------------------------
#include <AtmosphericScattering.h>

Texture2D TX_FogZones : register( t0 );
Texture2D TX_FogZoneDepth : register( t1 );
Texture2D TX_Depth : register( t2 );   // full-resolution scene depth

float3 FogZoneScatterGround( float3 worldPos, float3 color ) { return ApplyAtmosphericScatteringGround( worldPos, color, true ); }
float4 FogZoneLoadLayer( int2 p ) { return TX_FogZones.Load( int3( p, 0 ) ); }
float FogZoneLoadDepth( int2 p ) { return TX_FogZoneDepth.Load( int3( p, 0 ) ).r; }
int2 FogZoneLayerSize()
{
	uint width, height;
	TX_FogZones.GetDimensions( width, height );
	return max( int2( width, height ), int2( 1, 1 ) );
}

#define FOG_ZONES_COMPOSITE
#include <include/FogZones.hlsl>

struct PS_INPUT
{
	float2 vTexcoord : TEXCOORD0;
	float3 vEyeRay : TEXCOORD1;
	float4 vPosition : SV_POSITION;
};

float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	float depth = TX_Depth.Load( int3( int2( Input.vPosition.xy ), 0 ) ).r;
	float4 fog = 0.0f;
	[branch] if ( FZ_Count > 0u ) fog = CompositeFogZones( Input.vTexcoord, depth, Input.vPosition.xy );   // else no layer
	return ApplyFogZoneSubView( fog, Input.vTexcoord, depth );
}
