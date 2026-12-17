//--------------------------------------------------------------------------------------
// Simple vertex shader
//--------------------------------------------------------------------------------------
#include "Globals_VS_ExConstants.h"

cbuffer Matrices_PerFrame : register( b0 )
{
	VS_ExConstantBuffer_PerFrame frame;
};

cbuffer ParticleGSInfo : register( b2 )
{
    float3 CameraPosition;
    float PGS_RainFxWeight;
    float PGS_RainHeight;
    float PGS_Pad;
    float2 PGS_RainScale;
};

//--------------------------------------------------------------------------------------
// Input / Output structures
//--------------------------------------------------------------------------------------
struct VS_INPUT
{
    uint vertexID : SV_VertexID;
	float3 vPosition : POSITION;
	float4 vDiffuse : DIFFUSE;
    float3 vSize : SIZE;
    uint type : TYPE;
    float3 vVelocity : VELOCITY;
};

struct VS_OUTPUT
{
    float2 vTexcoord : TEXCOORD0;
    float2 vTexcoord2 : TEXCOORD1;
    float4 vDiffuse : TEXCOORD2;
    float3 vNormalVS : TEXCOORD4;
    float3 vViewPosition : TEXCOORD5;
	float4 vCurrClipPos     : TEXCOORD6;
	float4 vPrevClipPos     : TEXCOORD7;
	float4 vTangent			: TEXCOORD3;  // zero-initialized via (VS_OUTPUT)0; keeps family signature consistent
    float4 vPosition : SV_POSITION;
};

//--------------------------------------------------------------------------------------
// Vertex Shader
//--------------------------------------------------------------------------------------

static const float tu[4] = { 0.0, 1.0, 0.0, 1.0 };
static const float tv[4] = { 1.0, 1.0, 0.0, 0.0 };

static const float vr[4] = { -1.0,  1.0, -1.0, 1.0 };
static const float vu[4] = { -1.0, -1.0,  1.0, 1.0 };

// Billboard axes must never come out of normalize( 0 ): that is NaN, and a NaN corner drops (or smears) the whole
// quad. It happens for VELO/VELO3D particles that don't move (the Light spell's MFX_LIGHT_* rays, velavg 0.001),
// for velocity along the view ray, and for the default orientation seen straight from above or below.
float3 ParticleSafeNormalize(float3 v, float3 fallback)
{
    float lenSq = dot(v, v);
    return lenSq > 1.0e-16f ? v * rsqrt(lenSq) : fallback;
}

// Unit vector perpendicular to n, cross(n, preferred) when that exists.
float3 ParticlePerpendicular(float3 n, float3 preferred)
{
    float3 c = cross(n, preferred);
    if (dot(c, c) > 1.0e-12f)
        return normalize(c);
    float3 alt = cross(n, abs(n.x) < 0.9f ? float3(1.0f, 0.0f, 0.0f) : float3(0.0f, 0.0f, 1.0f));
    return normalize(alt);
}

VS_OUTPUT VSMain( VS_INPUT Input )
{
    float3 planeNormal = ParticleSafeNormalize(CameraPosition - Input.vPosition, float3(0.0f, 0.0f, 1.0f));
    
    float3 position = Input.vPosition;
    float3 upVector;
    float3 rightVector;
    
    int visIsQuadPoly = int(step(10.0, float(Input.type)));
    int visOrientation = Input.type - (10 * visIsQuadPoly);
    float sizeScale = mad(0.5, float(visIsQuadPoly), 0.5);
    if (visOrientation == 2)
    {
        rightVector = Input.vSize;
        upVector = Input.vVelocity;
    }
    else if (visOrientation == 3)
    {
        float3 velYPos = ParticleSafeNormalize(Input.vVelocity, float3(0.0f, 1.0f, 0.0f));
        float3 velXPos = ParticlePerpendicular(planeNormal, velYPos);

        rightVector = velXPos * Input.vSize.x * sizeScale;
        upVector = velYPos * Input.vSize.y * sizeScale;
    }
    else if (visOrientation == 1)
    {
        float3 velYPos = ParticleSafeNormalize(Input.vVelocity, float3(0.0f, 1.0f, 0.0f));
        float3 velXPos = ParticlePerpendicular(planeNormal, velYPos);
        velYPos = normalize(cross(planeNormal, velXPos)); // velXPos is unit and perpendicular to planeNormal

        rightVector = velXPos * Input.vSize.x * sizeScale;
        upVector = velYPos * Input.vSize.y * sizeScale;
    }
    else
    {
        upVector = float3(0.0f, 1.0f, 0.0f);
        rightVector = ParticlePerpendicular(planeNormal, upVector);
        upVector = normalize(cross(planeNormal, rightVector));
        
        rightVector = rightVector * Input.vSize.x * sizeScale;
        upVector = upVector * Input.vSize.y * sizeScale;
        
        position += float3(Input.vSize.x * 0.5, -Input.vSize.y * 0.5, 0.0) * float(1 - visIsQuadPoly);
    }
    
    position += rightVector * vr[Input.vertexID];
    position += upVector * vu[Input.vertexID];
    
    VS_OUTPUT Output = (VS_OUTPUT)0;
    Output.vPosition = mul(float4(position, 1.0f), frame.M_ViewProj);
    Output.vViewPosition = mul(float4(position, 1.0f), frame.M_View).xyz;
    Output.vDiffuse = float4(Input.vDiffuse.rgb, pow(Input.vDiffuse.a, 2.2f));
    Output.vNormalVS = Input.vPosition;   // the particle's own world position: PS_ParticleBlend reads its sky exposure there
    Output.vTexcoord = float2(tu[Input.vertexID], tv[Input.vertexID]);
	return Output;
}
