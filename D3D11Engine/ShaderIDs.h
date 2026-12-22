#pragma once
#include <cstddef>
#include <magic_enum/magic_enum.hpp>

enum class VShaderID : size_t {
    VS_Ex,
    VS_ExNode,
    VS_Decal,
    VS_ExWater,
    VS_OceanTess,
    VS_ParticlePoint,
    VS_ParticlePointShaded,
    VS_ExWS,
    VS_ExSkeletal,
    VS_ExSkeletalVN,
    VS_TransformedEx,
    VS_TransformedEx_MAX_Z,
    VS_ExPointLight,
    VS_XYZRHW_DIF_T1,
    VS_XYZRHW_DIF_T1_MAX_Z,
    VS_ExInstancedObj,
    VS_ExInstanced,
    VS_GrassInstanced,
    VS_GrassInstancedShadow,
    VS_Lines,
    VS_Lines_XYZRHW,
    VS_PFX,
    VS_CinemaScope,
    VS_AdvanceRain,
    VS_ExLayered,
    VS_ExNodeLayered,
    VS_ExSkeletalLayered,
    VS_ExCube,
    VS_ExNodeCube,
    VS_ExSkeletalCube,
    VS_ExNodeInstanced,
    VS_DecalInstanced,
    VS_ExDepth,
    VS_ExPacked,
    VS_ExPackedCube,
    VS_ExPackedLayered,
    // Depth-only variants for the NVIDIA per-face cube-shadow fallback; match GS_Cubemap.hlsl's PS_INPUT
    // layout so they link against PS_CubeShadow without a register mismatch.
    VS_ExCubeFace,
    VS_ExNodeCubeFace,
    VS_ExSkeletalCubeFace,
    VS_UI2D,
    VS_InventoryItem,
    VS_InventoryItemSkinned,
    VS_SnowGrid,          // snow as geometry (D3D11SnowShell)
    VS_SnowGridCaster,
    VS_SnowHeight,
    COUNT
};

enum class PShaderID : size_t {
    PS_Lines,
    PS_LinesSel,
    PS_Simple,
    PS_Simple_FF,
    PS_EnvMap,
    PS_Rain,
    PS_Rain_Snow,
    PS_Transparency,
    PS_TransparencySkel,
    PS_TransparencyLitFP,
    PS_World,
    PS_World_NoMV,
    PS_QuadMarkLit,
    PS_AlphaRim,
    PS_QuadMarkLitFP,
    PS_Water,
    PS_ParticleDistortion,
    PS_ParticleBlend,
    PS_PFX_ApplyParticleDistortion,
    PS_Grass,
    PS_GrassShadow,
    PS_PFX_Simple,
    PS_PFX_Simple_R8,
    PS_PFX_VelocityDebug,
    PS_PFX_GaussBlur,
    PS_PFX_Heightfog,
    PS_PFX_UnderwaterFinal,
    PS_PFX_Alpha_Blend,
    PS_PFX_CinemaScope,
    PS_PFX_DistanceBlur,
    PS_PFX_LumConvert,
    PS_PFX_LumAdapt,
    PS_PFX_HDR,
    PS_PFX_GodRayMask,
    PS_PFX_GodRayZoom,
    PS_PFX_Tonemap,
    PS_AtmosphereGround,
    PS_Atmosphere,
    PS_AtmosphereOuter,
    PS_FixedFunctionPipe,
    PS_Video,
    PS_DS_PointLight,
    PS_DS_PointLightDynShadow,
    PS_DS_AtmosphericScattering,
    PS_Diffuse,
    PS_PortalDiffuse,
    PS_WaterfallFoam,
    PS_DS_AtmosphericScattering_Rain,
    PS_CubeShadow,
    PS_DiffuseNormalmapped,
    PS_DiffuseNormalmappedFxMap,
    PS_DiffuseAlphaTest,
    PS_DiffuseAlphaTestShadows,
    PS_DiffuseNormalmappedAlphaTest,
    PS_DiffuseNormalmappedAlphaTestFxMap,
    PS_Preview_White,
    PS_Preview_Textured,
    PS_Preview_TexturedLit,
    PS_PFX_Sharpen,
    PS_PFX_GammaCorrectInv,
    PS_PFX_DoF_FocusResolve,
    PS_PFX_DoF,
    PS_PFX_DoF_Gauss,
    PS_PFX_DoF_GaussV,
    PS_PFX_DoF_Composite,
    PS_PFX_TAA,
    PS_PFX_Velocity,
    PS_PFX_SkyVelocity,
    PS_PFX_CAS,
    PS_PFX_FSR1_EASU,
    PS_PFX_FSR1_RCAS,
    PS_PFX_Composition,
    PS_PFX_LowClouds,
    PS_PFX_LowCloudComposite,
    PS_PFX_FogZones,
    PS_PFX_FogZoneComposite,
    PS_PFX_BloomComposite,
    PS_FP_Diffuse,
    PS_FP_DiffuseNormalmapped,
    PS_FP_DiffuseNormalmappedFxMap,
    PS_FP_DiffuseAlphaTest,
    PS_FP_DiffuseNormalmappedAlphaTest,
    PS_FP_DiffuseNormalmappedAlphaTestFxMap,
    PS_FP_ShadowMask,
    PS_ResolveDepthMSAA,
    PS_UI2D,
    PS_SnowGrid,          // snow as geometry (D3D11SnowShell)
    PS_SnowHeight,
    COUNT
};

enum class GShaderID : size_t {
    GS_VertexNormals,
    GS_Cubemap,
    GS_ParticleStreamOut,
    COUNT
};

enum class HDShaderID : size_t {
    HD_OceanTess,
    COUNT
};

enum class CShaderID : size_t {
    CS_AdvanceRain,
    CS_LightCulling,
    CS_TiledShading,
    CS_PFX_GodRayMask,
    CS_PFX_GodRayZoom,
    CS_PFX_DoF_FocusResolve,
    CS_PFX_DoF,
    CS_PFX_DoF_Gauss,
    CS_PFX_DoF_GaussV,
    CS_PFX_SAO,
    CS_PFX_SAO_DepthNormals,
    CS_PFX_SAO_Blur,
    CS_PFX_Sharpen,
    CS_PFX_Bloom_Prefilter,
    CS_PFX_Bloom_Downsample,
    CS_PFX_Bloom_Upsample,
    CS_GenerateNormalsFromDepth,
    CS_PFX_TAAResolve,
    CS_WaterSkyAverage,
    CS_LowCloudNoise,
    CS_OceanSpectrum,
    CS_OceanEvolve,
    CS_OceanFFT128,
    CS_OceanFFT256,
    CS_OceanResolve,
    CS_OceanMip,
    CS_SnowClear,
    CS_SnowRebase,
    CS_SnowStamp,
    CS_SnowProbe,
    CS_SnowFieldRaw,      // snow as geometry (D3D11SnowShell, CS_SnowField.hlsl)
    CS_SnowFieldBlurX,
    CS_SnowFieldBlurY,
    CS_SnowPressX,
    CS_SnowPressY,
    CS_SnowPressCoarse,
    CS_SnowGrid,
    COUNT
};

// ShaderRegistry names shaders via magic_enum, which only sees values inside an enum's range. Bound each ID
// enum by its COUNT so the names stay complete however many shaders are added (pch.h keeps the default small).
#define GD3D11_SHADER_ID_RANGE( E ) \
    template <> struct magic_enum::customize::enum_range<E> { \
        static constexpr int min = 0; \
        static constexpr int max = static_cast<int>( E::COUNT ); \
    };
GD3D11_SHADER_ID_RANGE( VShaderID )
GD3D11_SHADER_ID_RANGE( PShaderID )
GD3D11_SHADER_ID_RANGE( GShaderID )
GD3D11_SHADER_ID_RANGE( HDShaderID )
GD3D11_SHADER_ID_RANGE( CShaderID )
#undef GD3D11_SHADER_ID_RANGE
