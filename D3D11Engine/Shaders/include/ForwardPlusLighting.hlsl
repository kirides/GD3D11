//--------------------------------------------------------------------------------------
// ForwardPlusLighting.hlsl - Reusable Forward+ lighting include
// 
// Provides tiled point light accumulation and sun/CSM lighting for
// forward-rendered geometry. Include this from Forward+ pixel shaders.
//
// Expected defines (set by ConstructShaderMakroList):
//   MAX_CSM_CASCADES, NUM_CSM_CASCADES, CSM_PCF_LIMIT
//   SHD_ENABLE, SHD_FILTER_16TAP_PCF, SHD_FILTER_PCSS, SHADOW_ATLAS
//   FP_USE_SHADOW_MASK
//
// Expected resources already declared by the including shader:
//   (FP_SS_Linear is declared internally at register(s0))
//--------------------------------------------------------------------------------------
#ifndef FORWARD_PLUS_LIGHTING_H
#define FORWARD_PLUS_LIGHTING_H

#ifndef MAX_CSM_CASCADES
#define MAX_CSM_CASCADES 4
#endif

#ifndef NUM_CSM_CASCADES
#define NUM_CSM_CASCADES 3
#endif

#ifndef CSM_PCF_LIMIT
#define CSM_PCF_LIMIT 3
#endif

#ifndef SHD_FILTER_PCSS
#define SHD_FILTER_PCSS 0
#endif

#ifndef SHADOW_ATLAS
#define SHADOW_ATLAS 0
#endif

#include "FogZoneSub.h"

// ============================================
// Constant Buffers
// ============================================

// Sun / CSM data (same layout as DS_ScreenQuadConstantBuffer in C++)
// Placed at b4 to avoid conflict with FFPipelineConstantBuffer at b0
cbuffer FP_ScreenQuadConstantBuffer : register( b4 )
{
    float4 SQ_ProjParams;
    matrix SQ_InvView;
    matrix SQ_View;
    matrix SQ_RainViewProj;
    float3 SQ_LightDirectionVS;
    float SQ_ShadowmapSize;
    float3 SQ_LightDirectionWS;
    float SQ_SunSpecularEnabled;   // 0/1 toggle for the sun's specular highlight
    float4 SQ_LightColor;
    matrix SQ_ShadowViewProj[MAX_CSM_CASCADES];
    float SQ_ShadowStrength;
    float SQ_ShadowAOStrength;
    float SQ_WorldAOStrength;
    float SQ_ShadowSoftness;
    uint SQ_FrameIndex;
    float SQ_LightSize;
    float2 SQ_JitterOffset; // unused here (forward+ uses interpolated world pos), kept for layout parity
    float4 SQ_CascadeAtlasRect[MAX_CSM_CASCADES];

    // World-space units per texel, precomputed on CPU (x=cascade0 ... w=cascade3).
    float4 SQ_CascadeTexelSize;

    float4 SQ_WetSky;       // unused here, keeps the moon fields at their DS_ScreenQuadConstantBuffer offsets
    float4 SQ_MoonDir;      // xyz = view-space moon direction, w = above-horizon fade
    float4 SQ_MoonLight;    // rgb = direct moonlight, w = 1 while the moon is the main light
    float4 SQ_NightFill;    // rgb = indirect night fill, 0 by day and indoors
    float4 SQ_FarField;           // z = 3: indoor world lit by its compiled light (PS_Diffuse)
    float4 SQ_FogSubCenterAmount[FOG_SUB_MAX];   // darkening fog zones (include/FogZoneSub.h)
    float4 SQ_FogSubInvRadiusInner[FOG_SUB_MAX];
};

// Forward+ tile data
cbuffer FP_TileConstantBuffer : register( b5 )
{
    float2 FP_ViewportSize;
    uint FP_NumTilesX;
    uint FP_LimitLightIntensity;

    // Cluster Z range; must match what CS_LightCulling was dispatched with, or a pixel reads a different
    // cluster than the one culled for it.
    float FP_ClusterNearZ;
    float FP_ClusterFarZ;
    float FP_FarFieldNear;      // static-light far field crossfade; FP_FarFieldInvFade 0 = no bake
    float FP_FarFieldInvFade;
};

// ============================================
// Textures and Samplers
// ============================================

// CSM shadow map (t3)
#if SHADOW_ATLAS
Texture2D TX_ShadowmapAtlas : register( t3 );
#else
Texture2DArray TX_ShadowmapArray : register( t3 );
#endif

Texture2D TX_ShadowBlueNoise : register( t6 );

// Comparison sampler for shadow maps
SamplerComparisonState SS_Comp : register( s2 );
// Linear sampler for shadow map level sampling

#define FP_SS_Linear SS_Linear
// SamplerState FP_SS_Linear : register( s0 );


#include "ShadowSampling.h"
#include "PointLightShadows.h"

// ============================================
// Point Light Structures & Resources
// ============================================

#ifdef TILE_SIZE
#define FP_TILE_SIZE TILE_SIZE
#else
#define FP_TILE_SIZE 16
#endif

struct TiledPointLight
{
    float3 PositionView;
    float Range;
    float4 Color;
    float3 PositionWorld;
    int ShadowCubeIndex; // 0 = no shadow, else HI-LO slot pair (see PLS_SHADOW_SLOT_SHIFT)
    float ShadowRange;   // cube far-plane basis (far = ShadowRange*2); NOT Range - see TiledPointLight
    float WetCoatScale;
    float FarFieldFade;  // 1 = in the static-light bake: fades out where the far field fades in
    float _pad;
};

// Clustered Forward+ grid — layout-identical to CS_LightCulling.hlsl's and the C++ LightGrid.
#define FP_NUM_Z_SLICES 16u
#define FP_MASK_WORDS 16u

struct LightGrid
{
    uint WordOccupancy;
    uint Mask[FP_MASK_WORDS];
};

StructuredBuffer<TiledPointLight> FP_Lights : register( t8 );
StructuredBuffer<LightGrid> FP_LightGrid : register( t9 );
// Overlay tier: only this frame's movers, min'd with the static core cube (HI half of ShadowCubeIndex).
// t12/t13 are the shadow and AO masks, so this lands at t14.
TextureCubeArray FP_ShadowDynCubeArray : register( t14 );
TextureCubeArray FP_ShadowStaticCubeArray : register( t15 ); // core tier, LO half of ShadowCubeIndex

// ============================================
// Point Light Accumulation (matches CS_TiledShading.hlsl)
// ============================================

float3 FP_ComputePointLighting(
    float3 wsPosition, float3 vsPosition, float3 normal,
    float3 diffuseColor, float specIntensity, float specPower,
    float2 screenPos, float farFieldWeight = 0.0f )
{
    uint tileX = (uint)screenPos.x / FP_TILE_SIZE;
    uint tileY = (uint)screenPos.y / FP_TILE_SIZE;
    uint tileIndex = tileY * FP_NumTilesX + tileX;

    // Log-distributed slice from view Z. MUST match CS_LightCulling's SliceOfViewZ; we already have the
    // view-space position, so unlike a depth-buffer consumer there is nothing to invert first.
    float zView = abs( vsPosition.z );
    float t = log2( max( zView, FP_ClusterNearZ ) / FP_ClusterNearZ )
        / log2( FP_ClusterFarZ / FP_ClusterNearZ );
    uint slice = (uint)clamp( floor( t * (float)FP_NUM_Z_SLICES ), 0.0f, (float)( FP_NUM_Z_SLICES - 1 ) );
    uint cluster = tileIndex * FP_NUM_Z_SLICES + slice;

    float3 totalLighting = float3( 0, 0, 0 );
    float3 maxLighting = float3( 0, 0, 0 );

    // These only need to be calculated once per pixel
    float3 V = normalize( -vsPosition );
    float specMod = PLS_ComputeSpecMod( diffuseColor );
    float3 wsNormal = normalize( mul( float4( normal, 0 ), SQ_InvView ).xyz );

    // Walk only the mask words WordOccupancy flags as non-empty. An empty cluster - the common case - is one
    // load instead of FP_MASK_WORDS, and the loop bound stays a popcount, so a corrupt entry bounds exactly
    // as a fixed loop would.
    uint wm = FP_LightGrid[cluster].WordOccupancy;
    while ( wm != 0 )
    {
        uint w = firstbitlow( wm );
        wm &= wm - 1;
        uint m = FP_LightGrid[cluster].Mask[w];
        while ( m != 0 )
        {
            uint bit = firstbitlow( m );
            m &= m - 1;   // clear the lowest set bit
            uint lightIdx = w * 32u + bit;
            TiledPointLight light = FP_Lights[lightIdx];
            const float realShare = light.FarFieldFade > 0.5f ? 1.0f - farFieldWeight : 1.0f;

            float3 lightDir = light.PositionView - vsPosition;
            float distance = length( lightDir );

            if ( distance >= light.Range || realShare <= 0.0f )
                continue;

            lightDir /= distance;

            float ndl = max( 0, dot( lightDir, normal ) );

            // instead of pow(..., 1.2f) we use a fast quadratic-like approach.
            float falloff = PLS_ComputeRangeFalloff( distance, light.Range );

            float3 H = normalize( lightDir + V );
            float spec = PLS_CalcBlinnPhongLighting( normal, H ) * light.Color.w;
            float3 lighting = PLS_ComputePointLightLighting( diffuseColor, light.Color.rgb, ndl, falloff, spec, specIntensity, specPower, specMod );

            // Don't fetch shadows if the light contribution is effectively zero. [branch]: this guards a real
            // cube-shadow sample, so forcing a branch instead of flattening avoids paying for it on every lane.
            // In max mode a light that can't raise the running maximum even unshadowed needs no lookup.
            const bool canContribute = !FP_LimitLightIntensity || any( saturate( lighting ) * realShare > maxLighting );
            [branch]
            if ( light.ShadowCubeIndex != 0 && canContribute && any(lighting > 0.001f) )
            {
                // SQ_FrameIndex is only ever incremented while camera jitter (TAA/FSR) is baked into the
                // projection (see D3D11ShadowMap.cpp's FillSunCSMConstantBuffer) - same "is TAA active" signal
                // GetPoissonRotationSCForCascade uses above for the sun CSM.
                bool taaActive = SQ_FrameIndex != 0;
                float shadow = PLS_SampleShadowCubeArray( FP_ShadowStaticCubeArray, FP_ShadowDynCubeArray, SS_Comp, wsPosition, wsNormal, light.PositionWorld, light.ShadowRange, light.ShadowCubeIndex, taaActive );
                lighting *= shadow;
            }

            lighting = saturate( lighting ) * realShare;
            totalLighting += lighting;
            maxLighting = max( maxLighting, lighting );
        }
    }

    return FP_LimitLightIntensity ? maxLighting : totalLighting;
}

// ============================================
// Sun Lighting (matches PS_DS_AtmosphericScattering.hlsl PSMain)
// ============================================

float3 FP_ComputeSunLighting(
    float3 wsPosition, float3 vsPosition, float3 normal,
    float3 diffuseColor, float specIntensity, float specPower,
    float shadow, float vertLighting, float ssao)
{
    float3 V = normalize( -vsPosition );
    float3 H = normalize( SQ_LightDirectionVS + V );
    float spec = PLS_CalcBlinnPhongLighting( normal, H );
    float specMod = pow( dot( float3( 0.333f, 0.333f, 0.333f ), diffuseColor ), 2 );

    float4 lightColor = SQ_LightColor;
    float sunStrength = dot( lightColor.rgb, float3( 0.333f, 0.333f, 0.333f ) );
    float sun = saturate( dot( normalize( SQ_LightDirectionVS ), normal ) * shadow );

    // pow(0, 0) is NaN on the GPU (exp2(-inf * 0)); spec power 0 is real (grass, FX maps), so a zero lobe stays zero.
    spec = ( spec > 0.0f ? pow( spec, specPower ) : 0.0f ) * specIntensity * SQ_SunSpecularEnabled;
    float3 specBare = spec * lightColor.rgb * sun;
    float3 specColored = saturate( lerp( specBare, specBare * diffuseColor, specMod ) );

    float shadowAO = lerp( 1.0f, vertLighting, SQ_ShadowAOStrength );
    float worldAO = lerp( 1.0f, vertLighting, SQ_WorldAOStrength );

    float3 litPixel;
    [branch]
    if ( SQ_MoonLight.w > 0.5f )
    {
        // Night base unchanged; the moon only adds light (PS_DS_AtmosphericScattering does the same)
        litPixel = diffuseColor * SQ_ShadowStrength * sunStrength * shadowAO * ssao
                 + ( diffuseColor * worldAO + spec * 0.25f ) * SQ_MoonLight.rgb * sun;
    }
    else
    {
        litPixel = lerp( diffuseColor * SQ_ShadowStrength * sunStrength * shadowAO * ssao,
                         diffuseColor * lightColor.rgb * lightColor.a * worldAO, sun )
                 + specColored;
    }

    float fresnel = pow( 1.0f - saturate( dot( normal, V ) ), 10.0f );
    litPixel += lerp( fresnel * litPixel * 0.5f, 0.0f, sun );
    litPixel += diffuseColor * SQ_NightFill.rgb * worldAO;

    // _SUB fog zones take sun, sky and night light away; point lights are added separately and stay
    return litPixel * FOG_SUB_LIGHT( SQ_FogSubCenterAmount, SQ_FogSubInvRadiusInner, wsPosition );
}

#endif // FORWARD_PLUS_LIGHTING_H
