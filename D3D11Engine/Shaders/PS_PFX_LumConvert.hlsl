//--------------------------------------------------------------------------------------
// G2D3D11 by Degenerated
//--------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------
// Textures and Samplers
//--------------------------------------------------------------------------------------
SamplerState SS_Linear : register( s0 );
SamplerState SS_samMirror : register( s1 );
Texture2D	TX_Texture0 : register( t0 );
Texture2D	TX_Texture1 : register( t1 );

static const float MIN_LUM = 0.05f;

static const float3 LUM_CONVERT = float3(0.333f, 0.333f, 0.333f); 

//--------------------------------------------------------------------------------------
// Input / Output structures
//--------------------------------------------------------------------------------------
struct PS_INPUT
{
	float2 vTexcoord		: TEXCOORD0;
	float3 vEyeRay			: TEXCOORD1;
	float4 vPosition		: SV_POSITION;
};



//--------------------------------------------------------------------------------------
// Pixel Shader
//--------------------------------------------------------------------------------------
float PSMain( PS_INPUT Input ) : SV_TARGET
{
	float3 color = TX_Texture0.Sample(SS_Linear, Input.vTexcoord).rgb;
	
	// One Inf/NaN pixel would make the whole mip-chain average Inf and pin auto-exposure; meter it as the floor and
	// cap finite values at the fp16 maximum (the exponent test cannot be optimised away and also catches NaN).
	float lum = dot(color, LUM_CONVERT);
	return ((asuint(lum) & 0x7F800000u) == 0x7F800000u) ? MIN_LUM : clamp(lum, MIN_LUM, 65504.0f); 
}

