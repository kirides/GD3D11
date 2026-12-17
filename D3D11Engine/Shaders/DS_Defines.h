// ignoreSunLight world polys (WorldConverter): ZenGin's flat vertex light instead of sun and sky. PS_Diffuse
// flags them in the G-buffer as a negative specular power.
static const float IGNORE_SUN_LIGHT = 200.0f / 255.0f;

// Ground snow (include/SnowD3D11.h) rides in the G-buffer's specular power: |power| >= SNOW_SPEC_FLAG marks a snowy
// fragment, its snow-light amount (g_SnowLit, 0..1) above it; the power itself is then the snow's own. The sign still
// says ignoreSunLight. The sun pass uses the amount for the light on snow and keeps the wetness off it.
static const float SNOW_SPEC_FLAG = 4096.0f;
static const float SNOW_SPEC_RANGE = 2048.0f;
static const float SNOW_SPEC_POWER = 6.0f;

float EncodeSnowSpecPower( float specPower, float snowLit )
{
	return snowLit > 0.0f ? SNOW_SPEC_FLAG + saturate( snowLit ) * SNOW_SPEC_RANGE : specPower;
}

// |gbuffer.y| -> the Blinn-Phong power, and the snow-light amount (0 = no snow)
float DecodeSpecPower( float storedPower, out float snowLit )
{
	const float p = abs( storedPower );
	snowLit = p >= SNOW_SPEC_FLAG ? saturate( ( p - SNOW_SPEC_FLAG ) / SNOW_SPEC_RANGE ) : 0.0f;
	return p >= SNOW_SPEC_FLAG ? SNOW_SPEC_POWER : p;
}

struct DEFERRED_PS_OUTPUT
{
	float4 vDiffuse : SV_TARGET0;
	float2 vNrm : SV_TARGET1; 
	float2 vSI_SP : SV_TARGET2;
	float2 vVelocity : SV_TARGET3;  // Screen-space velocity for motion vectors
	float4 vFarField : SV_TARGET4;  // static-light far field: rgb irradiance, w = 1 where the bake covers the pixel
};

struct DEFERRED_PS_OUTPUT_ALPHA_TO_COVERAGE
{
	float4 vDiffuse : SV_TARGET0;
	float4 vNrm_SI_SP : SV_TARGET1; 
	uint fCoverage	: SV_Coverage;
};

struct FORWARD_PLUS_PS_OUTPUT
{
	float4 vColor : SV_TARGET0;
	float2 vNrm : SV_TARGET1;
	float2 vVelocity : SV_TARGET2;
};


// Octahedral encoding: map a unit normal to [-1,1]^2 for R16G16_SNORM storage
// Reference: "A Survey of Efficient Representations for Independent Unit Vectors" (Cigolle et al. 2014)
float2 OctWrap(float2 v)
{
    return (1.0 - abs(v.yx)) * (v.xy >= 0.0 ? 1.0 : -1.0);
}

float2 EncodeNormalGBuffer(float3 n)
{
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    n.xy = n.z >= 0.0 ? n.xy : OctWrap(n.xy);
    return n.xy;
}

// Decode octahedral [-1,1]^2 back to a unit normal
float3 DecodeNormalGBuffer(float2 encoded)
{
    float3 n;
    n.z = 1.0 - abs(encoded.x) - abs(encoded.y);
    n.xy = n.z >= 0.0 ? encoded.xy : OctWrap(encoded.xy);
    return normalize(n);
}
