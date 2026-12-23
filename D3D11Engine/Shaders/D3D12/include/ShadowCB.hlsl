// Per-frame CSM sun-shadow + scene-wetness + AO/SSR-reprojection + sky-IBL constants — ONE 512-byte
// buffer shared by World/Vob/Skeletal/Vegetation/Decal.hlsl, and the single source of truth for its
// HLSL layout (used to be five hand-synced copies, one per shader). Register differs per shader (each
// root sig has different b-slot occupancy) — #define SHADOWCB_REGISTER before including this file.
//
// The buffer is written by several disjoint CPU-side passes at fixed byte offsets, not as one struct:
//   [0,   256) D3D12ShadowMap::Prepare       — CSM cascades + sun dir/color/ambient (head, below)
//   [256, 352) UploadWetnessConstants        — WetnessCBData (D3D12GraphicsEngine.h)
//   [352, 432) UploadAoScreenConstants       — AoScreenCBData (kAoReprojCbOffset = 352)
//   [432, 448) UploadSkyIblConstants         — SkyIblCBData   (kSkyIblCbOffset  = 432)
//   [448, 500) UploadWetnessConstants        — WetSkyCBData   (kWetSkyCbOffset  = 448)
//   [500, 512) UploadRtSunConstants          — RtSunCBData    (kRtSunCbOffset   = 500)
//   [512, 528) UploadFarFieldConstants       — FarFieldCBData (kFarFieldCbOffset = 512)
//   [528, 560) UploadSsgiConstants           — SsgiCBData     (kSsgiCbOffset     = 528)
//   [560, 624) UploadDdgiConstants           — DdgiCBData     (kDdgiCbOffset     = 560)
//   [624, 656) UploadWetnessConstants        — SnowCBData     (kSnowCbOffset     = 624)
//   [656, 752) UploadFogSubConstants         — FogSubCBData   (kFogSubCbOffset   = 656)
// Vegetation.hlsl applies no wetness/SSR and reads no ShadowMap.hlsl helpers for those fields, but must
// still declare them so its copy of this same 512-byte resource keeps the sky-IBL tail at the right
// offset — three (four, with Decal) disjoint writers into one layout.
#ifndef D3D12_SHADOWCB_HLSL
#define D3D12_SHADOWCB_HLSL

#include "../../include/FogZoneSub.h"

#ifndef SHADOWCB_REGISTER
#define SHADOWCB_REGISTER b3
#endif

cbuffer ShadowCB : register(SHADOWCB_REGISTER)
{
    float4x4 CascadeViewProj[NUM_CSM_CASCADES];
    float3   SunDirWS;          float ShadowMapSize;    // dir TOWARD sun; shadow-map resolution
    float3   SunColor;          float SunIntensity;     // sun color (sRGB) + strength (0 when sun below horizon)
    float3   CascadeTexelWorld; float AmbientStrength;  // world units/texel; SQ_ShadowStrength (ambient/sky term)
    float    ShadowAOStrength;  float WorldAOStrength;   // vertLighting -> AO modulation weights
    // How much baked vertex light caps sky visibility on top of the occlusion map (ComputeSunLightingPBR).
    float    SkyOccStrength;    float SunSpecularEnabled;
    // --- Scene wetness (rain) tail, uploaded separately by UploadWetnessConstants after the rain shadow
    // pass has computed this frame's rain camera. RainShadowIndex/DistortionIndex are 0xFFFFFFFF when the
    // rain shadowmap / distortion2.dds isn't available, which disables the effect entirely. The rain map
    // doubles as the sky-visibility map (SampleSkyVisibility) and is kept fresh while dry for it.
    float4x4 RainViewProj;
    float    SceneWetness;      float RainFxWeight;     float RainTime;   uint RainShadowIndex;
    uint     DistortionIndex;   float RainShadowMapSize; float WetLightReflections; float IndoorAmbientStrength;
    // --- Screen-space AO / opaque-SSR-reprojection block, 80 bytes, written by UploadAoScreenConstants
    // (kAoReprojCbOffset). AoInvRes: 1/screen-size, which SampleScreenSpaceAO turns SV_Position into a mask
    // UV with. SsrPrevColorIndex/SsrPrevDepthIndex + SsrPrevViewProj: the previous-frame opaque scene
    // color/depth (D3D12Ssr.cpp's m_SsrPrevColor/m_SsrPrevDepth) and the view-proj to reproject into their
    // UV space — see PBRLighting.hlsl's opaque-SSR march and D3D12_SSR_WET_SURFACES_PLAN.md. Each index's
    // low 24 bits are the bindless SRV slot, top 8 bits the step count for that pass (MaxSteps/RefineSteps);
    // MaxSteps == 0 means SSR is off. This block must stay exactly 80 bytes — the sky-IBL tail below relies
    // on it landing at kSkyIblCbOffset = 432.
    float2   AoInvRes;          uint SsrPrevColorIndex; uint SsrPrevDepthIndex;
    float4x4 SsrPrevViewProj;
    // --- Sky IBL tail, uploaded by UploadSkyIblConstants (kSkyIblCbOffset = 432). The bindless indices of the
    // sky irradiance + prefiltered-specular cubes built by Shaders/D3D12/SkyIbl.hlsl. Both are 0xFFFFFFFF when
    // the IBL is unavailable or switched off, which makes EvaluateSkyIBL fall back to the flat ambient term.
    // NOTE: SkyIblIntensity is the COMPLETE ambient scale for the IBL path (user knob x radiance
    // normalization x an UNHALVED ShadowStrength), premultiplied by UploadSkyIblConstants. The IBL branch
    // must not also apply AmbientStrength — that one still belongs to the flat fallback branch only.
    uint     SkyIrradianceIndex; uint  SkySpecularIndex;  float SkySpecularMips; float SkyIblIntensity;
    // --- Wet-sky block (kWetSkyCbOffset = 448): height-fog tint wet ground reflects (sRGB) + AC_LightPos.y,
    // and the world-space moon direction + above-horizon fade for the night glint.
    float3   WetSkyTint;         float WetSunHeight;
    float3   WetMoonDir;         float WetMoonFade;
    float3   NightFill;          float MoonMainLight;  // gamma-space night fill; 1 while the moon is the directional light
    float    BacklitStrength;                          // 0 when backlit vegetation is off
    // --- Inline sun ray of the blended surfaces (RtSunInline.hlsl): RtScene heap base + 1 (0 = CSM only)
    uint     RtSunSceneIndex;    float RtSunDistance;   float RtSunFadeBand;
    // --- Static-light far field (kFarFieldCbOffset = 512), UploadFarFieldConstants. Enabled 0 = no bake.
    // SsrGateIndex: the SSR copy gate's UAV slot + 1 (Shaders/D3D12/SsrGate.hlsl), 0 = no gate.
    float    FarFieldNear;       float FarFieldInvFade; uint FarFieldEnabled;   uint SsrGateIndex;
    // --- Screen-space GI (kSsgiCbOffset = 528), UploadSsgiConstants. SsgiIndex = SRV slot + 1, 0 = GI off.
    uint     SsgiIndex;          float SsgiIntensity;   float2 SsgiHalfRes;
    float    SsgiProjA;          float SsgiProjB;       float SsgiSaturation;  float GiFogGlow;   // GiFogGlow: DDGI fog
    // --- Probe-volume GI (kDdgiCbOffset = 560), UploadDdgiConstants. Indices = SRV slot + 1, 0 = DDGI off.
    int3     DdgiOrigin;         uint  DdgiIrradianceIndex;
    int3     DdgiCounts;         uint  DdgiDistanceIndex;
    float    DdgiSpacing;        float DdgiIntensity;   float DdgiMaxDarkening; float DdgiSaturation;
    float2   DdgiIrrInvSize;     float2 DdgiDistInvSize;
    // --- Ground snow (kSnowCbOffset = 624), UploadWetnessConstants. SnowCover 0 = no snow (include/Snow.hlsl).
    // The footprint map (D3D12SnowTracks, include/SnowPrints.hlsl): SnowPrintIndex ~0 = none.
    float    SnowCover;          uint  SnowPrintIndex;  float SnowPrintFill;   float SnowPrintDepth;
    int2     SnowPrintOrigin;    float MetalStrength;     uint MetalRtLights;   // MetalReflection.hlsl
    // --- Darkening fog zones (kFogSubCbOffset = 656), UploadFogSubConstants: sun, sky and night light left = FOG_SUB_LIGHT
    float4   FogSubCenterAmount[FOG_SUB_MAX];
    float4   FogSubInvRadiusInner[FOG_SUB_MAX];
    float4   ShadowCbTessGap[7];   // 752..864: the world tessellation block (b11, WorldTessCB.hlsl) lives here
    // --- Fires melting the snow (kSnowHeatCbOffset = 864), UploadWetnessConstants: SnowTracks::HeatSources, w = radius
    float4   SnowHeat[8];          // SNOW_HEAT_MAX
    // --- The camera's right and up in world space (kViewAxesCbOffset = 992), PrepareMetalReflections: ZenGinEnvUv
    // FarCascadeFade: 0..1, how far the last cascade has faded into the baked light (SkipFarCascadeIndoors)
    float3   ViewAxisX;            float FarCascadeFade;   float4 ViewAxisY;
};

#endif // D3D12_SHADOWCB_HLSL
