#pragma once
#include "pch.h"
#include <DirectXMath.h>

#define FFX_CPU
#include "Shaders/FidelityFX/ffx_core.h"

/** ZenGin matrices are column-vector, so the C-array's row 3 is always (0,0,0,1) and can be dropped. */
using Affine3x4 = DirectX::XMFLOAT3X4;

/** A plain copy, not XMStoreFloat3x4 — that transposes, and ZenGin's matrix is already column-vector. */
inline void PackAffine3x4( Affine3x4& dst, const XMFLOAT4X4& src ) {
    memcpy( &dst, &src, sizeof( Affine3x4 ) );
}

/** Actual instance data for a vob. prevWorld sits last so the motion-free upload is a byte prefix of
    this struct — both strides then share one set of field offsets. */
struct VobInstanceInfo {
    Affine3x4 world;             // @0
    DWORD color;                 // @48
    float windStrenth;           // @52
    float canBeAffectedByPlayer; // @56
    // General purpose slot. Used by instanced VOB rendering to store an index
    // into optional per-visual metadata buffers.
    DWORD GP_Slot;               // @60
    Affine3x4 prevWorld;         // @64
};

/** GP_Slot bits 19..27: the original renderer's ambient level for an indoor mover, which ZenGin
    took from its own static-light sample (VobInfo::EngineLight), 0 = none .. 255 = full; point lights stay unscaled. Bit 27 says the level is present;
    without it the vob is lit as before. Vob.hlsl / VisResolveVob.hlsl decode it (EngineLightScale); on D3D11
    VS_ExInstancedObj.hlsl does (FF_EncodeEngineLight). */
inline constexpr DWORD kGpSlotEngineLightFlag = 1u << 27;
inline constexpr DWORD kGpSlotEngineLightShift = 19;
/** GP_Slot bits 16..18: VobInfo::ItemEnv. Decoded by Vob.hlsl (ApplyItemEnv) and VS_ExInstancedObj.hlsl. */
inline constexpr DWORD kGpSlotItemEnvShift = 16;
/** D3D11: GP_Slot bits 0..15 index the per-visual wind metadata (VS_ExInstancedObj.hlsl), below the item bits. */
inline constexpr DWORD kGpSlotWindIndexMask = ( 1u << kGpSlotItemEnvShift ) - 1u;
inline DWORD GpSlotEngineLightBits( uint8_t level ) {
    return level == 255 ? 0u : kGpSlotEngineLightFlag | ( DWORD( level ) << kGpSlotEngineLightShift );
}

/** Upload stride when nothing downstream reads velocity. */
inline constexpr size_t kVobInstanceStrideNoMotion = offsetof( VobInstanceInfo, prevWorld );
static_assert( sizeof( VobInstanceInfo ) == 112, "instance layouts + VobCull.hlsl mirror this" );
static_assert( kVobInstanceStrideNoMotion == 64, "no-motion input layouts mirror this" );

/** Copies `count` instances at `stride`; a stride below sizeof stops before prevWorld. */
inline void CopyVobInstances( uint8_t* dst, const VobInstanceInfo* src, size_t count, size_t stride ) {
    if ( stride == sizeof( VobInstanceInfo ) ) { memcpy( dst, src, count * stride ); return; }
    for ( size_t i = 0; i < count; ++i ) memcpy( dst + i * stride, src + i, stride );
}

struct VobWindMetadata {
    float MinHeight;
    float MaxHeight;
    float2 Padding;
};

/** Per-instance node attachment data (D3D11 only; D3D12 attachments feed VobInstanceInfo). ColorFlags is
    RGB in bytes 0-2 plus flags in byte 3, bound as R8G8B8A8_UINT so the shader can mask it. */
struct NodeAttachmentInstanceData {
    Affine3x4 World;      // @0
    DWORD ColorFlags;     // @48
    Affine3x4 PrevWorld;  // @52
};

inline constexpr DWORD kNodeAttachFocusFlag = 0x80u << 24;   // byte 3, bit 7
inline constexpr DWORD kNodeAttachFarFieldFlag = 0x40u << 24;   // byte 3, bit 6: bytes 0/2/3 carry the far field

/** Byte 0 is RED here, unlike the vob path's GroundColor, which is BGRA and gets swizzled in-shader. */
inline DWORD PackNodeAttachColorFlags( const float4& color, bool focused ) {
    auto b = []( float v ) -> DWORD {
        return static_cast<DWORD>( std::clamp( v, 0.0f, 1.0f ) * 255.0f + 0.5f );
    };
    return b( color.x ) | ( b( color.y ) << 8 ) | ( b( color.z ) << 16 )
        | ( focused ? kNodeAttachFocusFlag : 0u );
}

/** Puts a SkeletalVobInfo::FarFieldColor into the spare bytes: red, (ground light), blue, 5-bit green + compiled bit.
    Compiled light (StaticLightFarField::MoverLight) replaces the ground light with its direction. */
inline DWORD PackNodeAttachFarField( DWORD colorFlags, DWORD farField ) {
    const bool compiled = ( farField >> 30 ) == 1u;
    return ( colorFlags & kNodeAttachFocusFlag ) | ( ( compiled ? farField : colorFlags ) & 0x0000FF00u ) | kNodeAttachFarFieldFlag
        | ( ( farField >> 16 ) & 0xFFu ) | ( ( farField & 0xFFu ) << 16 ) | ( farField & 0x3E000000u ) | ( compiled ? 0x01000000u : 0u );
}

inline constexpr size_t kNodeAttachmentStrideNoMotion = offsetof( NodeAttachmentInstanceData, PrevWorld );
static_assert( sizeof( NodeAttachmentInstanceData ) == 100, "attachment input layouts mirror this" );
static_assert( kNodeAttachmentStrideNoMotion == 52, "no-motion attachment layout mirrors this" );

/** Remap-index for the static vobs */
struct VobInstanceRemapInfo {
    bool operator < ( const VobInstanceRemapInfo& b ) const {
        return InstanceRemapIndex < b.InstanceRemapIndex;
    }

    bool operator == ( const VobInstanceRemapInfo& o ) const {
        return InstanceRemapIndex == o.InstanceRemapIndex;
    }

    DWORD InstanceRemapIndex;
};

#pragma pack (push, 1)	
struct SkyConstantBuffer {
    float SC_TextureWeight;
    float3 SC_pad1;
};

struct GammaCorrectConstantBuffer {
    float G_Gamma;
    float G_Brightness;
    float2 G_pad;
};

struct PfxSharpenConstantBuffer {
    float2 G_TextureSize;
    float G_SharpenStrength;
    float G_pad;
};

struct BlurConstantBuffer {
    float2 B_PixelSize;
    float B_BlurSize;
    float B_Threshold;

    float4 B_ColorMod;
};

struct PerObjectState {
    float3 OS_AmbientColor;
    float OS_Pad;
};

struct PFXVS_ConstantBuffer {
    float4 PFXVS_ProjParams; // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
};

struct HeightfogConstantBuffer {
    float4 HF_ProjParams; // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
    XMFLOAT4X4 InvView;
    float3 CameraPosition;
    float HF_FogHeight;

    float HF_HeightFalloff;
    float HF_GlobalDensity;
    float HF_WeightZNear;
    float HF_WeightZFar;

    float3 HF_FogColorMod;
    float HF_pad2;

    float2 HF_ProjAB;
    float2 HF_JitterOffset;

    float4 HF_SunGlow; // D3D12: rgb = time-of-day haze glow toward a low sun (GSky TimeOfDayGrade), 0 = off
    float4 HF_NightFog; // D3D12: rgb = open-sky night haze colour (day-kind tinted), w = 1 valid / 0 = shader default
    float4 HF_SkyHaze; // D3D12: x = how far the haze takes the scattering sky's colour (0 = off), y = Mie g, z = 1 / dome horizon luma
    float4 HF_Glaze; // D3D12 sky coupling golden glaze: x = azimuth lift, y = gain, z = haze floor start distance, w = floor coverage
};

// Fog constants for transparent surfaces that fog themselves (see Shaders/TransparencyFog.h).
// TF_Mode 0 = off, so an unbound buffer is a no-op.
struct TransparencyFogConstantBuffer {
    XMFLOAT4X4 TF_InvView;

    float3 TF_CameraPosition;
    float TF_FogHeight;

    float TF_HeightFalloff;
    float TF_GlobalDensity;
    float TF_WeightZNear;
    float TF_WeightZFar;

    float3 TF_FogColorMod;
    int TF_Mode;
};

struct LumAdaptConstantBuffer {
    float LC_DeltaTime;
    float3 LC_Pad;
};

struct GodRayZoomConstantBuffer {
    float GR_Decay;
    float GR_Weight;
    float2 GR_Center;

    float GR_Density;
    float3 GR_ColorMod;
};

struct DepthOfFieldConstantBuffer {
    float DoF_FocusDistance;
    float DoF_FocusRange;
    float DoF_BokehRadius;
    float DoF_MaxBlur;

    float4 DoF_ProjParams;
    float DoF_NearPlane;
    float DoF_FarPlane;
    float DoF_Pad;
    float DoF_Pad2;
};

struct SAOConstantBuffer {
    float4 SAO_ProjParams;    // x = 1/P._11, y = 1/P._22, z = P._34, w = P._33
    float  SAO_Radius;        // World-space AO radius
    float  SAO_Bias;          // Normal bias to reduce self-occlusion
    float  SAO_Intensity;     // Darkening strength
    int    SAO_NumSamples;    // Spiral sample count (16-48)
    float2 SAO_InvResolution; // 1/width, 1/height
    float  SAO_BlurSharpness; // Bilateral blur edge preservation
    float  SAO_Pad;
};

struct SAOBlurConstantBuffer {
    float2 SAO_Blur_InvResolution;
    float2 SAO_Blur_Direction;
    float  SAO_Blur_Sharpness;
    float3 SAO_Blur_Pad;
    float4 SAO_Blur_ProjParams;
};

// Used by CS_GenerateNormalsFromDepth (Forward+ optional smooth-normals-from-depth pass)
struct AONormalsConstantBuffer {
    float4 AON_ProjParams;    // x = 1/P._11, y = 1/P._22, z = P._34, w = P._33
    float2 AON_InvResolution; // 1/width, 1/height
    float2 AON_Pad;
};

// Used by PS_PFX_SkyVelocity (the far-plane motion-vector fill run right after DrawSky)
struct SkyVelocityConstantBuffer {
    XMFLOAT4X4 SkyV_InvUnjitteredViewProj;
    XMFLOAT4X4 SkyV_UnjitteredViewProj;
    XMFLOAT4X4 SkyV_PrevViewProj;
    float4 SkyV_CameraPosition;   // xyz = eye; w unused
    float2 SkyV_Resolution;
    float2 SkyV_Pad;
};

struct BloomConstantBuffer {
    float2 B_TexelSize;    // 1 / source dimensions
    float B_Threshold;     // brightness threshold (prefilter)
    float B_Knee;          // soft-knee width (prefilter)
    float B_Intensity;     // composite strength
    float B_FilterRadius;  // upsample tent radius
    float2 B_Pad;
};

struct HDRSettingsConstantBuffer {
    float HDR_MiddleGray;
    float HDR_LumWhite;
    float HDR_Threshold;
    float HDR_BloomStrength;
    float HDR_AutoExposureDarkCap;   // Shaders/include/AutoExposure.h
    float HDR_SubCamera;             // light the _SUB fog zones leave at the camera
    float HDR_Pad[2];
};

struct ViewportInfoConstantBuffer {
    float2 VPI_ViewportSize;
    float2 VPI_pad;
};

struct DS_PointLightConstantBuffer {
    float4 PL_Color;

    float PL_Range;
    float3 Pl_PositionWorld;

    float PL_Outdoor;
    float3 Pl_PositionView;

    float2 PL_ViewportSize;
    float2 PL_JitterOffset;

    float4 PL_ProjParams; // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
    XMFLOAT4X4 PL_InvView;

    float3 PL_LightScreenPos;
    // Cube far-plane basis (far = PL_ShadowRange*2), which PL_Range is NOT: that carries the per-frame light
    // animation and the unshadowed clamp. See D3D11PointLight::GetShadowRange.
    float PL_ShadowRange;

    // Rain wetness (frame-constant, re-sent with every light like PL_InvView above): lets the point-light
    // passes darken/dampen a wet pixel the same way PS_DS_AtmosphericScattering.hlsl's ApplySceneWettness
    // does for the sun/ambient term, instead of adding un-wetted brightness on top of it. See
    // ApplyPointLightWetness (Shaders/include/RainWetnessSample.h).
    XMFLOAT4X4 PL_RainViewProj;
    float PL_SceneWettness;
    float PL_WetLightReflections;
    float PL_RainTime;       // AC_Time: rain ripples and puddle drop rings
    float PL_RainFxWeight;

    float PL_WetCoatScale;   // wet-ground reflection gate; PL_Color.w only gates material highlights
    float3 PL_FarField;      // static-light far field: x = 1 for a baked light, y = near radius, z = 1 / fade width
};
static_assert( sizeof( DS_PointLightConstantBuffer ) == 256,
    "DS_PointLightConstantBuffer (b0) layout must match PS_DS_PointLight.hlsl / PS_DS_PointLightDynShadow.hlsl" );

constexpr int MAX_CSM_CASCADES = 4;

constexpr uint32_t kFogZoneMaxSub = 3;           // FOG_SUB_MAX in Shaders/include/FogZoneSub.h

struct DS_ScreenQuadConstantBuffer {
    float4 SQ_ProjParams; // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
    XMFLOAT4X4 SQ_InvView;
    XMFLOAT4X4 SQ_View;

    XMFLOAT4X4 SQ_RainViewProj;

    float3 SQ_LightDirectionVS;
    float SQ_ShadowmapSize;

    // World-space sun direction, precomputed on CPU (== normalize(AC_LightPos)).
    // Avoids re-deriving it per-pixel via normalize(mul(SQ_LightDirectionVS, SQ_InvView)).
    float3 SQ_LightDirectionWS;
    // 0/1 toggle for the sun's specular highlight (GothicRendererSettings::SH_SUN); was unused padding.
    float SQ_SunSpecularEnabled;

    float4 SQ_LightColor;
    
    // CSM: Cascade 0 (f�r Kompatibilit�t mit bestehenden Shadern)
    XMFLOAT4X4 SQ_ShadowViewProj[MAX_CSM_CASCADES];

    float SQ_ShadowStrength;
    float SQ_ShadowAOStrength;
    float SQ_WorldAOStrength;
    float SQ_ShadowSoftness;
    uint32_t SQ_FrameIndex;
    float SQ_LightSize;
    float2 SQ_JitterOffset;

    // Shadow atlas: per-cascade UV rect (xy = offset, zw = scale)
    // Used when SHADOW_ATLAS is enabled (Feature Level 10 path)
    float4 SQ_CascadeAtlasRect[MAX_CSM_CASCADES];

    // World-space units per texel for each cascade, precomputed on CPU.
    // Packed into a float4 (x=cascade0 ... w=cascade3) to avoid cbuffer array padding.
    // Replaces per-fragment GetCascadeWorldTexelSize() matrix math in shaders.
    float4 SQ_CascadeTexelSize;

    // Rain: rgb = sky tint wet ground reflects (the height-fog color), w = RainWetLightReflections.
    // Only DrawWorldLights fills it; appended last so shorter HLSL declarations of this CB stay valid.
    float4 SQ_WetSky;
    // Rain: xyz = view-space moon direction for the night wet-ground glint, w = above-horizon fade.
    float4 SQ_MoonDir;
    // rgb = direct moonlight, w = 1 while the moon is the main (shadow-casting) light.
    float4 SQ_MoonLight;
    // rgb = indirect night fill, 0 by day and indoors.
    float4 SQ_NightFill;
    // Static-light far field: x = near radius, y = 1 / fade width, z = 1 while a bake is active.
    float4 SQ_FarField;
    // Darkening fog zones (FogZones::FillSubSlots): they take sun, sky and night light away
    XMFLOAT4 SQ_FogSubCenterAmount[kFogZoneMaxSub];
    XMFLOAT4 SQ_FogSubInvRadiusInner[kFogZoneMaxSub];
};

struct CloudConstantBuffer {
    float3 C_LightDirection;
    float C_Pad;

    float3 C_CloudPosition;
    float C_Pad2;
};

struct AdvanceRainConstantBuffer {
    float3 AR_LightPosition;
    float AR_FPS;

    float3 AR_CameraPosition;
    float AR_Radius;

    float AR_Height;
    float3 AR_GlobalVelocity;

    int AR_MoveRainParticles;
    float3 AR_Pad1;
};

struct VS_ExConstantBuffer_PerFrame {
    XMFLOAT4X4 View;
    XMFLOAT4X4 Projection;
    XMFLOAT4X4 ViewProj;           // Jittered for rendering
    XMFLOAT4X4 PrevViewProj;       // Previous frame's unjittered view-projection for motion vectors
    XMFLOAT4X4 UnjitteredViewProj; // Current frame's unjittered view-projection for motion vectors
};

struct VS_ExConstantBuffer_Wind {
    float3 windDir;
    float globalTime;

    float minHeight;
    float maxHeight;
    float prevGlobalTime; // globalTime as of the previous frame, for wind-sway motion vectors
    float padding0;

    float3 playerPos;
    float padding1;
};

struct ParticlePointShadingConstantBuffer {
    XMFLOAT4X4 View;
    XMFLOAT4X4 Projection;
};

struct VS_ExConstantBuffer_PerInstance {
    XMFLOAT4X4 World;
    float4 Color;
};

struct VS_ExConstantBuffer_PerInstanceNode {
    XMFLOAT4X4 World;
    XMFLOAT4X4 PrevWorld; // Added for motion vectors
    float4 Color;
    float Fatness;
    float Scaling;
    float2 Pad1;
};

struct VS_ExConstantBuffer_PerInstanceSkeletal {
    XMFLOAT4X4 World;
    XMFLOAT4X4 PrevWorld; // Added for motion vectors
    float4 PI_ModelColor;
    float PI_ModelFatness;
    // Pad1.x holds flag if this is a focused vob
    float3 PI_Pad1;
};

struct VS_ExConstantBuffer_SkeletalBoneRange {
    unsigned int BoneOffset;
    unsigned int PrevBoneOffset;
    unsigned int BoneCount;
    unsigned int UseStructuredBones;
    unsigned int RestOffset = 0;            // rest pose palette (D3D11SkeletalPoseCache::Pose), VS_ExSkeletal's snow mask
    unsigned int ActorWeather = 0xFFFFFFFFu; // SnowTracks::ActorWeather; ~0 = not simulated
    float RestMinY = 0.0f;                  // RestMaxY > RestMinY when the rest palette is there
    float RestMaxY = 0.0f;
};

struct ScreenFadeConstantBuffer {
    float GA_Alpha;
    float3 GA_Pad;
};

struct GhostAlphaConstantBuffer {
    float2 GA_ViewportSize;
    float GA_Alpha;
    float GA_AlphaRef;      // > 0: clip at this ref, survivors fade by GA_Alpha alone
    float GA_VertLighting;  // ground-poly light, what the instanced vob path feeds as vDiffuse.y
    float3 GA_Pad;
};

struct GrassConstantBuffer {
    float3 G_NormalVS;
    float G_Time;
    float G_WindStrength;
    float G_HeroAffectStrength;
    float G_PrevTime; // G_Time as of the previous frame, for wind-sway motion vectors
    float G_Pad1;
    float3 G_PlayerPosWS;
    // Forward+ with hardware MSAA active: PS_Grass sharpens its alpha test into a per-pixel
    // coverage value instead of a hard binary clip, for the MSAA alpha-to-coverage blend mode.
    uint32_t G_UseAlphaToCoverage;
};

struct DefaultHullShaderConstantBuffer {
    float H_EdgesPerScreenHeight;
    float H_Proj11;
    float H_GlobalTessFactor;
    float H_FarPlane;
    float2 H_ScreenResolution;
    float2 h_pad2;
};

struct CubemapGSConstantBuffer {
    XMFLOAT4X4 PCR_View[6]; // View matrices for cube map rendering
    XMFLOAT4X4 PCR_ViewProj[6];
    // Absolute slice of face 0 when the whole cube array is bound as one DSV; 0 for a 6-slice window view.
    uint32_t PCR_SliceBase;
    // Face the NVIDIA per-face fallback VS draws; the layered VS/GS ignore it.
    uint32_t PCR_Face;
    uint32_t PCR_Pad[2];
};

/** PS_ParticleBlend.hlsl's ParticleWeather (b3): the weather and time of day for alpha-blended particles. */
struct ParticleWeatherConstantBuffer {
    XMFLOAT4X4 PW_RainViewProj;
    float PW_RainFx;
    float PW_Overcast;
    float PW_SunHeight;
    UINT PW_RainMapValid;
    float3 PW_WeatherTint;
    UINT PW_WeatherActive;
};
static_assert( sizeof( ParticleWeatherConstantBuffer ) == 96, "PS_ParticleBlend.hlsl ParticleWeather" );

/** include/SnowD3D11.h's SnowCB (b9): ground snow for PS_Diffuse and PS_Grass (D3D11GraphicsEngine::BindSnowResources). */
struct SnowConstantBuffer {
    XMFLOAT4X4 SN_InvView;
    XMFLOAT4X4 SN_RainViewProj;
    float3 SN_CamPos;
    float SN_Cover;
    float SN_PrintFill;
    float SN_PrintDepth;
    INT32 SN_PrintOrigin[2];
    UINT SN_RainValid;
    UINT SN_PrintValid;
    float SN_Pad[2];
    XMFLOAT4 SN_Heat[8];   // SnowTracks::kMaxHeat
};
static_assert( sizeof( SnowConstantBuffer ) == 304, "include/SnowD3D11.h SnowCB" );

struct ParticleGSInfoConstantBuffer {
    float3 CameraPosition;
    float PGS_RainFxWeight;
    float PGS_RainHeight;
    float PGS_Pad;
    float2 PGS_RainScale;
};

struct PNAENConstantBuffer {
    XMFLOAT4X4    f4x4Projection;           // Projection matrix 
    float4      f4Eye;                    // Eye 
    float4      f4TessFactors;            // Tessellation factors 
                                            // x=Edge  
    float4      f4ViewportScale;          // The X and Y half  
                                            // resolution, 0, 0 
    INT4       adaptive;                 // Should use adaptive  
                                            // tessellation 
    INT4       clipping;                 // Should run clipping  
                                            // tests. 
};

struct RefractionInfoConstantBuffer {
    XMFLOAT4X4 RI_Projection;
    float2 RI_ViewportSize;
    float RI_Time;
    union {
        float RI_Far;
        float RI_CameraUnderwater; // PS_Water: 1 while the camera is below the surface
    };

    float3 RI_CameraPosition;
    float RI_SSREnabled;    // 0 disables the SSR trace at runtime (e.g. camera underwater)

    XMFLOAT4X4 RI_View; // World->view, for screen-space reflection ray marching
};

/** Low cloud passes (Shaders/include/LowClouds.hlsl); filled by GSky::FillLowCloudConstants. */
struct LowCloudConstantBuffer {
    XMFLOAT4X4 LC_InvView;
    XMFLOAT2 LC_InvProj;          float LC_Time;           float LC_NightFogBrightness;
    XMFLOAT3 LC_CameraPos;        float LC_FogHeight;
    XMFLOAT3 LC_FogColor;         float LC_FogOverride;
    XMFLOAT3 LC_DayColor;         float LC_Density;
    XMFLOAT3 LC_RainColor;        float LC_Scale;
    XMFLOAT3 LC_NightColor;       float LC_Speed;
    XMFLOAT3 LC_MoonDir;          float LC_HeightScale;
    float LC_DistanceScale;       float LC_SunLight;       float LC_SunVisibility;  float LC_MoonVisibility;
    XMFLOAT4 LC_SunScreen;        // xy = uv, z = visibility
    XMFLOAT4 LC_MoonScreen;
    float LC_Frame;               // march jitter phase under TAA/FSR, 0 otherwise
    uint32_t LC_NoiseIndex;       // D3D12: bindless SRV of the 3D noise texture
    float LC_Overcast;            // GSky::GetOvercast
    float LC_Pad;
    XMFLOAT3 LC_SunDayColor;      // LC_DayColor graded by the time-of-day sun tint: the direct sun light only
    float LC_SunGraded;           // 1 when LC_SunDayColor carries the time-of-day sun hue (no built-in sunset ramp)
};
static_assert( sizeof( LowCloudConstantBuffer ) == 256 );

/** Fog zone volumes (Shaders/include/FogZones.hlsl b2), all renderers; filled by FogZones::FillConstants. */
constexpr uint32_t kFogZoneMaxVolumes = 16;
struct FogZoneVolume {
    XMFLOAT4 CenterSigma;         // xyz = ellipsoid centre, w = extinction per world unit at density 1
    XMFLOAT4 RadiusInner;         // xyz = ellipsoid radii (the box's half extents), w = innerRangePerc
    XMFLOAT4 ColorFade;           // rgb = fog colour, w = distance fade
    XMFLOAT4 Ground;              // x = ground height, y = 1 / the mist's scale height above it, z = scattering albedo
};
struct FogZoneConstantBuffer {
    XMFLOAT4X4 FZ_InvView;
    XMFLOAT2 FZ_InvProj;          float FZ_Time;           float FZ_Frame;
    XMFLOAT3 FZ_CameraPos;        uint32_t FZ_Count;
    uint32_t FZ_NoiseIndex;       float FZ_Speed;          float FZ_InsideFade;     float FZ_SubCamera;   // light the _SUB zones leave at the camera
    XMFLOAT3 FZ_NightFog;         float FZ_Pad1;
    XMFLOAT3 FZ_SubFogColor;      float FZ_Pad2;           // haze of the _SUB zone around the camera
    FogZoneVolume FZ_Zones[kFogZoneMaxVolumes];
    XMFLOAT4 FZ_SubCenterAmount[kFogZoneMaxSub];      // darkening zones nearest the camera, amount 0 = unused
    XMFLOAT4 FZ_SubInvRadiusInner[kFogZoneMaxSub];
};
static_assert( sizeof( FogZoneConstantBuffer ) == 1264 );

/** OceanTess.hlsl b0 (hull + domain) and PS_Water b4: the tessellated FFT ocean. Mirror of include/OceanTessCB.hlsl. */
struct OceanTessConstants {
    XMFLOAT4X4 ViewProj;
    XMFLOAT4X4 View;
    float Camera[4];
    float Tile[4];      // cascade tile sizes (m), 0 = unused
    float Params[4];    // N, world units per metre, shore field valid, time (s)
    float ShoreMap[4];  // ShoreField::GetMapping
    float Direction[4]; // wind drift (rad), shore swell height (world units), -, -
};
static_assert( sizeof( OceanTessConstants ) == 208 );

/** PS_Water b3: moon glint, ocean look and sky-march gate; WP_IsOcean changes per texture batch. */
struct WaterParamsConstantBuffer {
    XMFLOAT3 WP_MoonDir;
    float WP_MoonGlint;
    XMFLOAT3 WP_OceanTint;
    float WP_OceanTintStrength;
    float WP_OceanClimate;
    float WP_IsOcean;
    float WP_MoonDisc;
    float WP_SkyReflection;
    float WP_OceanTexture;
    float WP_ShoreFoam;          // E_WaterShoreFoam
    float WP_ShoreFieldState;    // WaterShoreFieldState
    float WP_OceanFFT;           // 1 = the sea is simulated and tessellated (OceanTess.hlsl)
    XMFLOAT4 WP_ShoreFieldMapping;   // ShoreField::GetMapping
};
static_assert( sizeof( WaterParamsConstantBuffer ) == 80 );

struct AtmosphereConstantBuffer {
    float AC_Kr4PI;
    float AC_Km4PI;
    float AC_g;
    float AC_KrESun;

    float AC_KmESun;
    float AC_InnerRadius;
    float AC_OuterRadius;
    float AC_Scale;

    float3 AC_Wavelength;
    float AC_RayleighScaleDepth;


    float AC_RayleighOverScaleDepth;
    int AC_nSamples;
    float AC_fSamples;
    float AC_CameraHeight;

    float3 AC_CameraPos;
    float AC_Time;
    float3 AC_LightPos;
    float AC_SceneWettness;

    float3 AC_SpherePosition;
    float AC_RainFXWeight;

    float4 AC_Weather;   // x = overcast, yzw = cloud tint rgb
};
static_assert( sizeof( AtmosphereConstantBuffer ) == 128 );

struct CASConstantBuffer {
    FfxUInt32x4 const0;  // CasSetup output
    FfxUInt32x4 const1;  // CasSetup output
};

struct FSR1EASUConstantBuffer {
    uint32_t Const0[4];  // FsrEasuCon output
    uint32_t Const1[4];  // FsrEasuCon output
    uint32_t Const2[4];  // FsrEasuCon output
    uint32_t Const3[4];  // FsrEasuCon output
};

struct FSR1RCASConstantBuffer {
    uint32_t RCASConst[4];  // FsrRcasCon output (only first element used)
};

struct VelocityDebugConstantBuffer {
    float Amplification;    // Multiplier for velocity values (e.g., 10-100)
    float ShowMagnitude;    // 0 = show direction as RG, 1 = show magnitude as grayscale
    float AbsoluteMode;     // 0 = signed (-1 to 1), 1 = absolute values
    float Padding;
};

#define TILE_SIZE 16
// 64 Tiles seemed enough to fix issues in G1 old camp
#define MAX_LIGHTS_PER_TILE 64

// Matches CS_LightCulling.hlsl's cbuffer. The clustered cull needs no projection matrix and no depth buffer -
// only the two diagonal terms of the projection and the Z range the slices are log-distributed over.
struct LightCullingConstantBuffer {
    float ProjScaleX;
    float ProjScaleY;
    uint32_t ScreenWidth;
    uint32_t ScreenHeight;

    uint32_t TotalLights;
    uint32_t NumTilesX;
    float NearZ;
    float FarZ;
};

struct TiledShadingConstantBuffer {
    float2 ViewportSize;
    float2 JitterOffset;
    float4 ProjParams; // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
    uint32_t LimitLightIntensity;
    uint32_t NumTilesX;
    float ClusterNearZ;   // cluster Z range; must match the CS_LightCulling dispatch
    float ClusterFarZ;
    XMFLOAT4X4 InvView; // For world-space reconstruction (shadow sampling)

    // Rain wetness (frame-constant): lets CS_TiledShading.hlsl darken/dampen a wet pixel once, before its
    // light loop, the same way PS_DS_AtmosphericScattering.hlsl's ApplySceneWettness does for the sun/
    // ambient term. See ApplyPointLightWetness (Shaders/include/RainWetnessSample.h).
    XMFLOAT4X4 RainViewProj;
    float SceneWettness;
    float WetLightReflections;
    float RainTime;       // AC_Time: rain ripples and puddle drop rings
    float RainFxWeight;
    float4 FarField;      // static-light far field: x = near radius, y = 1 / fade width, z = 1 while active
};
static_assert( sizeof( TiledShadingConstantBuffer ) == 208,
    "TiledShadingConstantBuffer (b0) layout must match CS_TiledShading.hlsl" );

struct ForwardPlusTileConstantBuffer {
    float2 ViewportSize;
    uint32_t NumTilesX;
    uint32_t LimitLightIntensity;

    float ClusterNearZ;   // cluster Z range; must match the CS_LightCulling dispatch
    float ClusterFarZ;
    float FarFieldNear;     // static-light far field crossfade; FarFieldInvFade 0 = no bake
    float FarFieldInvFade;
};

struct PsSimpleFFdata {
    float4 textureFactor;
};

/** cbEnvMap of PS_EnvMap.hlsl — the env-map overlay stage (ZenGin zRenderManager.cpp:671-712). */
struct PsEnvMapData {
    XMFLOAT4X4 InvView;     // view -> world, takes the reflection vector into cube space
    float4 Params;          // x = stage alpha (EnvMapStrength * luma(fogColor)), y = 1 / 2: ZenGin's env texture, plain / water
};

/** MoonCB of PS_Atmosphere.hlsl - the moon sprite the atmospheric-scattering sky composites in place of
    zCSkyControler_Outdoor::RenderPlanets. Filled from GSky::ResolveMoonSprite; Moon_Color.w == 0 means the
    moon is not visible this frame and the shader skips it. */
struct MoonCB {
    XMFLOAT2 Moon_CenterPx;     // sprite centre, in pixels of the scaled render target
    XMFLOAT2 Moon_HalfSizePx;   // sprite half-extents, same space
    XMFLOAT4 Moon_Color;        // rgb = planet tint by height, a = accumulated fade (horizon, fog, rain)
    float Moon_RotationAngle;   // radians, clockwise from screen-up - see MoonSpriteInfo::RotationAngle
    XMFLOAT3 Moon_Pad0;
};

#pragma pack (pop)

