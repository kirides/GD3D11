#pragma once
#pragma warning( push )
#pragma warning( disable : 26495 )

#include "pch.h"
#include "BasePipelineStates.h"
#include "GraphicsDeviceCapabilities.h"
#include <ASSAO/ASSAO.h>

/** Struct handling all the graphical states set by the game. Can be used as Constantbuffer */
const int GSWITCH_FOG = 1;
const int GSWITCH_ALPHAREF = 2;
const int GSWITCH_LIGHING = 4;
const int GSWITCH_REFLECTIONS = 8;
// A point-light shadow cube is being rendered: casters keep the rasterizer's own (hyperbolic) depth and
// only alpha-test, so the pass wants PS_CubeShadow rather than a G-buffer pixel shader. Not read by any
// shader, unlike the switches above.
const int GSWITCH_CUBE_SHADOW = 16;
// Forward+ with hardware MSAA active: alpha-tested pixel shaders sharpen their alpha test into a
// per-pixel coverage value instead of a hard binary clip, so the MSAA alpha-to-coverage blend mode
// can dither an anti-aliased cutout edge across subsamples.
const int GSWITCH_MSAA_ALPHATOCOVERAGE = 32;

enum RenderStage {
    STAGE_DRAW_UNKNOWN = 0,
    _STAGE_DRAW_DX11_START,
    STAGE_DRAW_WORLD,
    STAGE_DRAW_SKELETAL,
    STAGE_DRAW_SKY,
    _STAGE_DRAW_DX11_END,
    STAGE_DRAW_HUD,
    STAGE_DRAW_SHADOWS,
    STAGE_DRAW_PRESENT = 0xFFFF,
};

/** A single fixed function stage */
struct FixedFunctionStage {
    enum EColorOp {
        CO_DISABLE = 1,
        CO_SELECTARG1 = 2,
        CO_SELECTART2 = 3,

        CO_MODULATE = 4,
        CO_MODULATE2X = 5,
        CO_MODULATE4X = 6,

        CO_ADD = 7,
        CO_SUBTRACT = 10
    };

    enum ETextureArg {
        TA_DIFFUSE = 0,
        TA_CURRENT = 1,
        TA_TEXTURE = 2,
        TA_TFACTOR = 3
    };

    /** Sets the default values for this struct */
    void SetDefault() {}

    EColorOp ColorOp = {};
    ETextureArg ColorArg1 = {};
    ETextureArg ColorArg2 = {};

    EColorOp AlphaOp = {};
    ETextureArg AlphaArg1 = {};
    ETextureArg AlphaArg2 = {};

    int FFS_Pad1 = 0;
    int FFS_Pad2 = 0;
};

struct GothicGraphicsState {
    /** Sets the default values for this struct */
    void SetDefault() {
        FF_FogWeight = 0.0f;
        FF_FogColor = float3( 1.0f, 1.0f, 1.0f );
        FF_FogNear = 1.0f;
        FF_FogFar = 10000.0f;

        FF_AmbientLighting = float3( 1.0f, 1.0f, 1.0f );
        FF_TextureFactor = float4( 1.0f, 1.0f, 1.0f, 1.0f );

        FF_AlphaRef = 170.0f / 255.0f;

        FF_GSwitches = 0;

        FF_Stages[0].ColorOp = FixedFunctionStage::EColorOp::CO_MODULATE;
        FF_Stages[1].ColorOp = FixedFunctionStage::EColorOp::CO_DISABLE;
        FF_Stages[0].ColorArg1 = FixedFunctionStage::ETextureArg::TA_TEXTURE;
        FF_Stages[0].ColorArg2 = FixedFunctionStage::ETextureArg::TA_DIFFUSE;
    }

    /** Sets one of the GraphicsFlags */
    void SetGraphicsSwitch( int flag, bool enabled ) {
        if ( enabled )
            FF_GSwitches |= flag;
        else
            FF_GSwitches &= ~flag;
    }

    /** Fog section */
    float FF_FogWeight;
    float3 FF_FogColor;

    float FF_FogNear;
    float FF_FogFar;
    float FF_zNear = 0.0f;
    float FF_zFar = 0.0f;

    /** Lighting section */
    float3 FF_AmbientLighting;
    float FF_Time = 0.0f;

    /** Texture factor section */
    float4 FF_TextureFactor;

    /** Alpha ref section
        G2: zRnd_D3D uses 0xb0 = 170 as default alpha ref
            and combines this with calculated per-vob distance-calculated alpha values.
    */
    float FF_AlphaRef;

    /** Graphical Switches (Takes GSWITCH_*) */
    unsigned int FF_GSwitches;
    float2 ggs_Pad3;

    FixedFunctionStage FF_Stages[2];
};

__declspec(align(4)) struct GothicPipelineState {
    /** Sets this state dirty, which means that it will be updated before next rendering */
    void SetDirty() {
        StateDirty = true;
        HashThis( reinterpret_cast<char*>(this), StructSize );
    }

    /** Hashes the whole struct */
    void HashThis( char* data, int size ) {
        Hash = 0;

        // Start hashing at the data of the other structs, skip the data of this one
        for ( int i = sizeof( GothicPipelineState ); i < size; i += 4 ) {
            DWORD d;
            memcpy( &d, data + i, 4 );

            Toolbox::hash_combine( Hash, d );
        }
    }

    bool operator==( const GothicPipelineState& o ) const {
        return Hash == o.Hash;
    }

    bool StateDirty;
    size_t Hash;
    int StructSize;
};

struct GothicPipelineKeyHasher {
    std::size_t operator()( const GothicPipelineState& k ) const {
        return k.Hash;
    }
};

/** Depth buffer state information */
class BaseDepthBufferState;

struct GothicDepthBufferStateInfo : public GothicPipelineState {
    GothicDepthBufferStateInfo() {
        StructSize = sizeof( GothicDepthBufferStateInfo );
        Padding0 = Padding1 = false;
    }

    /** Layed out for D3D11 */
    enum ECompareFunc {
        CF_COMPARISON_NEVER = 1,
        CF_COMPARISON_LESS = 2,
        CF_COMPARISON_EQUAL = 3,
        CF_COMPARISON_LESS_EQUAL = 4,
        CF_COMPARISON_GREATER = 5,
        CF_COMPARISON_NOT_EQUAL = 6,
        CF_COMPARISON_GREATER_EQUAL = 7,
        CF_COMPARISON_ALWAYS = 8
    };

    static const ECompareFunc DEFAULT_DEPTH_COMP_STATE = CF_COMPARISON_GREATER_EQUAL;

    /** Sets the default values for this struct */
    void SetDefault() {
        DepthBufferEnabled = true;
        DepthWriteEnabled = true;
        DepthBufferCompareFunc = DEFAULT_DEPTH_COMP_STATE;
        Padding0 = false;
        Padding1 = false;
    }

    /** Depthbuffer settings */
    bool DepthBufferEnabled;
    bool DepthWriteEnabled;
    bool Padding0;
    bool Padding1;
    ECompareFunc DepthBufferCompareFunc;

    /** Deletes all cached states */
    static void DeleteCachedObjects();

    GothicDepthBufferStateInfo Clone() {
        GothicDepthBufferStateInfo c;
        c.DepthBufferEnabled = DepthBufferEnabled;
        c.DepthWriteEnabled = DepthWriteEnabled;
        c.DepthBufferCompareFunc = DepthBufferCompareFunc;

        c.StateDirty = StateDirty;
        c.Hash = Hash;
        c.StructSize = StructSize;
        return c;
    }

    void ApplyTo( GothicDepthBufferStateInfo& c ) {
        c.DepthBufferEnabled = DepthBufferEnabled;
        c.DepthWriteEnabled = DepthWriteEnabled;
        c.DepthBufferCompareFunc = DepthBufferCompareFunc;

        c.StructSize = StructSize;
        c.SetDirty();
    }
};

/** Blend state information */
class BaseBlendStateInfo;

struct GothicBlendStateInfo : public GothicPipelineState {
    GothicBlendStateInfo() {
        StructSize = sizeof( GothicBlendStateInfo );
        Padding = false;
    }

    /** Layed out for D3D11 */
    enum EBlendFunc {
        BF_ZERO = 1,
        BF_ONE = 2,
        BF_SRC_COLOR = 3,
        BF_INV_SRC_COLOR = 4,
        BF_SRC_ALPHA = 5,
        BF_INV_SRC_ALPHA = 6,
        BF_DEST_ALPHA = 7,
        BF_INV_DEST_ALPHA = 8,
        BF_DEST_COLOR = 9,
        BF_INV_DEST_COLOR = 10,
        BF_SRC_ALPHA_SAT = 11,
        BF_BLEND_FACTOR = 14,
        BF_INV_BLEND_FACTOR = 15,
        BF_SRC1_COLOR = 16,
        BF_INV_SRC1_COLOR = 17,
        BF_SRC1_ALPHA = 18,
        BF_INV_SRC1_ALPHA = 19
    };

    /** Layed out for D3D11 */
    enum EBlendOp {
        BO_BLEND_OP_ADD = 1,
        BO_BLEND_OP_SUBTRACT = 2,
        BO_BLEND_OP_REV_SUBTRACT = 3,
        BO_BLEND_OP_MIN = 4,
        BO_BLEND_OP_MAX = 5
    };

    /** Sets the default values for this struct */
    void SetDefault() {
        SrcBlend = BF_SRC_ALPHA;
        DestBlend = BF_INV_SRC_ALPHA;
        BlendOp = BO_BLEND_OP_ADD;
        SrcBlendAlpha = BF_ONE;
        DestBlendAlpha = BF_ZERO;
        BlendOpAlpha = BO_BLEND_OP_ADD;
        BlendEnabled = false;
        AlphaToCoverage = false;
        ColorWritesEnabled = true;
    }

    /** Sets up alphablending */
    void SetAlphaBlending() {
        SrcBlend = BF_SRC_ALPHA;
        DestBlend = BF_INV_SRC_ALPHA;
        BlendOp = BO_BLEND_OP_ADD;
        SrcBlendAlpha = BF_ONE;
        DestBlendAlpha = BF_ZERO;
        BlendOpAlpha = BO_BLEND_OP_ADD;
        BlendEnabled = true;
        AlphaToCoverage = false;
        ColorWritesEnabled = true;
    }

    /** Sets up additive blending */
    void SetAdditiveBlending() {
        SrcBlend = BF_SRC_ALPHA;
        DestBlend = BF_ONE;
        BlendOp = BO_BLEND_OP_ADD;
        SrcBlendAlpha = BF_ONE;
        DestBlendAlpha = BF_ZERO;
        BlendOpAlpha = BO_BLEND_OP_ADD;
        BlendEnabled = true;
        AlphaToCoverage = false;
        ColorWritesEnabled = true;
    }

    /** Sets up modualte blending */
    void SetModulateBlending() {
        SrcBlend = BF_DEST_COLOR;
        DestBlend = BF_ZERO;
        BlendOp = BO_BLEND_OP_ADD;
        SrcBlendAlpha = BF_ONE;
        DestBlendAlpha = BF_ZERO;
        BlendOpAlpha = BO_BLEND_OP_ADD;
        BlendEnabled = true;
        AlphaToCoverage = false;
        ColorWritesEnabled = true;
    }

    /** Sets up modualte blending */
    void SetModulate2Blending() {
        SrcBlend = BF_DEST_COLOR;
        DestBlend = BF_SRC_COLOR;
        BlendOp = BO_BLEND_OP_ADD;
        SrcBlendAlpha = BF_ONE;
        DestBlendAlpha = BF_ZERO;
        BlendOpAlpha = BO_BLEND_OP_ADD;
        BlendEnabled = true;
        AlphaToCoverage = false;
        ColorWritesEnabled = true;
    }

    EBlendFunc SrcBlend;
    EBlendFunc DestBlend;
    EBlendOp BlendOp;
    EBlendFunc SrcBlendAlpha;
    EBlendFunc DestBlendAlpha;
    EBlendOp BlendOpAlpha;
    bool BlendEnabled;
    bool AlphaToCoverage;
    bool ColorWritesEnabled;
    bool Padding;

    /** Deletes all cached states */
    static void DeleteCachedObjects();

    GothicBlendStateInfo Clone() {
        GothicBlendStateInfo c;
        c.SrcBlend = SrcBlend;
        c.DestBlend = DestBlend;
        c.BlendOp = BlendOp;
        c.SrcBlendAlpha = SrcBlendAlpha;
        c.DestBlendAlpha = DestBlendAlpha;
        c.BlendOpAlpha = BlendOpAlpha;
        c.BlendEnabled = BlendEnabled;
        c.AlphaToCoverage = AlphaToCoverage;
        c.ColorWritesEnabled = ColorWritesEnabled;

        c.StateDirty = StateDirty;
        c.Hash = Hash;
        c.StructSize = StructSize;
        return c;
    }

    void ApplyTo( GothicBlendStateInfo& c ) {
        c.SrcBlend = SrcBlend;
        c.DestBlend = DestBlend;
        c.BlendOp = BlendOp;
        c.SrcBlendAlpha = SrcBlendAlpha;
        c.DestBlendAlpha = DestBlendAlpha;
        c.BlendOpAlpha = BlendOpAlpha;
        c.BlendEnabled = BlendEnabled;
        c.AlphaToCoverage = AlphaToCoverage;
        c.ColorWritesEnabled = ColorWritesEnabled;

        c.StructSize = StructSize;
        c.SetDirty();
    }
};

/** Blend state information */
class BaseRasterizerStateInfo;

struct GothicRasterizerStateInfo : public GothicPipelineState {
    GothicRasterizerStateInfo() {
        StructSize = sizeof( GothicRasterizerStateInfo );
        Padding = false;
    }

    /** Layed out for D3D11 */
    enum ECullMode {
        CM_CULL_NONE = 1,
        CM_CULL_FRONT = 2,
        CM_CULL_BACK = 3
    };

    /** Sets the default values for this struct */
    void SetDefault() {
        CullMode = CM_CULL_BACK;
        ZBias = 0;
        SlopeScaledDepthBias = 0.0f;
        FrontCounterClockwise = false;
        Wireframe = false;
        DepthClipEnable = false;
    }

    ECullMode CullMode;
    bool FrontCounterClockwise;
    bool DepthClipEnable;
    bool Wireframe;
    bool Padding;
    int ZBias;
    float SlopeScaledDepthBias;

    /** Deletes all cached states */
    static void DeleteCachedObjects();
};

class zCVob;
struct ParticleRenderInfo {
    GothicBlendStateInfo BlendState;
    int BlendMode;
    /** This frame's emitters in the bucket: { vob, first instance, end instance } into FrameParticles[texture] (D3D12
        backdrop-reader test, never kept past the frame) */
    struct EmitterRange { zCVob* Vob; uint32_t Begin, End; };
    std::vector<EmitterRange> Emitters;
};

/** Sampler state information */
struct GothicSamplerStateInfo : public GothicPipelineState {
    GothicSamplerStateInfo() {
        StructSize = sizeof( GothicSamplerStateInfo );
    }

    /** Layed out for D3D11 */
    enum ETextureAddress {
        TA_WRAP = 1,
        TA_MIRROR = 2,
        TA_CLAMP = 3,
        TA_BORDER = 4,
        TA_MIRROR_ONCE = 5
    };

    /** Sets the default values for this struct */
    void SetDefault() {
        AddressU = TA_WRAP;
        AddressV = TA_WRAP;
    }

    ETextureAddress AddressU;
    ETextureAddress AddressV;
};

/** Transforms set by gothic. All of these must be transposed before sent to a shader! */
struct GothicTransformInfo {
    /** Sets the default values for this struct */
    void SetDefault() {
        XMMATRIX const& idMatrix = XMMatrixIdentity();
        XMStoreFloat4x4( &TransformWorld, idMatrix );
        XMStoreFloat4x4( &TransformView, idMatrix );
        XMStoreFloat4x4( &TransformProj, idMatrix );
    }

    /** This is actually world * view. Gothic never sets the view matrix */
    XMFLOAT4X4 TransformWorld;

    /** Though never really set by Gothic, it's listed here for completeness sake */
    XMFLOAT4X4 TransformView;

    /** Projectionmatrix */
    XMFLOAT4X4 TransformProj;
    XMFLOAT4X4 TransformProjUnjittered;
};

struct HBAOSettings {
    HBAOSettings() {
        MetersToViewSpaceUnits = 100.0f;
        Radius = 1.00f;
        Bias = 0.5f;
        PowerExponent = 3.0f;
        BlurSharpness = 4.0f;
        BlendMode = 1;
        Enabled = true;
        EnableDualLayerAO = false;
        EnableBlur = true;
        SsaoBlurRadius = 1; // GFSDK_SSAO_BlurRadius::GFSDK_SSAO_BLUR_RADIUS_4;
        SsaoStepCount = 0; // GFSDK_SSAO_StepCount::GFSDK_SSAO_STEP_COUNT_4;
    }

    float Bias;
    float PowerExponent;
    float BlurSharpness;
    float Radius;
    float MetersToViewSpaceUnits;
    int BlendMode;
    bool Enabled;
    bool EnableDualLayerAO;
    bool EnableBlur;
    int SsaoBlurRadius;
    int SsaoStepCount;
};

enum class AOMode : int {
    AO_NONE = 0,
    AO_HBAO = 1,
    AO_SAO = 2,
    AO_ASSAO = 3,
};

// D3D12 only: resolution the AO compute chain (simple SSAO or XeGTAO) runs at, relative to the render
// resolution. D3D11's AO modes are untouched. The lit shaders need no changes to consume a lower-res
// mask - include/ScreenSpaceAO.hlsl already samples it through a bilinear CLAMP upsample.
enum class AoResolutionScale : int {
    Full = 0,
    Half = 1,
};

struct SAOSettings {
    SAOSettings() {
        Radius = 1.5f;
        Bias = 0.02f;
        Intensity = 3.0f;
        NumSamples = 16;
        BlurSharpness = 1.0f;
    }

    float Radius;
    float Bias;
    float Intensity;
    int NumSamples;
    float BlurSharpness;
};

// Screen-space global illumination: one diffuse bounce traced against last frame's lit image.
struct SSGISettings {
    bool Enabled = false;
    float Intensity = 3.0f;   // scales the bounced light; 1 is physical, which hardly shows against Gothic's ambient
    float Radius = 6.0f;      // ray length in metres (x100 world units)
    int Quality = 1;          // 0 = low, 1 = medium, 2 = high (rays per pixel and march steps)
};

// Ray-traced probe-volume GI (DDGI) around the camera; D3D12 with ray queries only.
struct DDGISettings {
    bool Enabled = false;
    float Intensity = 1.0f;   // scales the probe irradiance
    float Spacing = 4.0f;     // metres between probes (x100 world units)
    int Quality = 1;          // 0 = low, 1 = medium, 2 = high (probe count and rays per probe)
};

// The look of the bounced light, shared by SSGI and DDGI
struct GILookSettings {
    float Contrast = 0.35f;   // how much darker than the flat ambient the probes may make a surface, 0..1
    float Saturation = 1.25f; // colour of the bounce: 0 = grey, 1 = as traced, 2 = twice as vivid
    bool EffectLights = true; // glowing spell particles light their surroundings (D3D12/Vulkan)
    float FogGlow = 1.0f;     // how strongly fog picks up the probes' local light (DDGI only), 0..3
};

// Intel XeGTAO. D3D12 ONLY — it is what AOMode::AO_ASSAO selects on that backend (D3D11 keeps its own ASSAO
// port, which reads AssaoSettings). Mirrors XeGTAO::GTAOSettings field-for-field except that Radius is in
// GOTHIC WORLD UNITS rather than metres: Intel's default of 0.5 m becomes 50 here, since 1 m == 100 units
// (cf. HBAOSettings::MetersToViewSpaceUnits). The remaining values are Intel's auto-tuned defaults, exposed
// because XE_GTAO_USE_DEFAULT_CONSTANTS is 0 in our shader so they can be tuned live.
struct GTAOSettings {
    GTAOSettings() {
        QualityLevel = 2;
        DenoisePasses = 1;
        Radius = 50.0f;
        RadiusMultiplier = 1.457f;
        FalloffRange = 0.615f;
        SampleDistributionPower = 2.0f;
        ThinOccluderCompensation = 0.0f;
        FinalValuePower = 2.2f;
        DepthMIPSamplingOffset = 3.30f;
    }

    int QualityLevel;                   // 0 low, 1 medium, 2 high, 3 ultra — picks the main-pass entry point
    int DenoisePasses;                  // 0 disabled, 1 sharp, 2 medium, 3 soft
    float Radius;                       // view-space radius of the occlusion sphere, in Gothic units
    float RadiusMultiplier;             // [0.3, 3.0] counters screen-space bias; Intel's auto-tune result
    float FalloffRange;                 // [0.0, 1.0] fades sample impact towards the radius edge
    float SampleDistributionPower;      // [1.0, 3.0] >1 concentrates samples near the centre (crevices)
    float ThinOccluderCompensation;     // [0.0, 0.7] discards samples behind the centre sooner
    float FinalValuePower;              // [0.5, 5.0] occlusion = pow( occlusion, this )
    float DepthMIPSamplingOffset;       // [2.0, 6.0] bandwidth/quality trade-off in the MIP selection
};

/** D3D12 only: the discrete roughness values a material with no _FX/_ORM map can use (global default and
    per-material override). The shader gets a bindless 1x1 ORM texture, so every value needs its own texture
    up front (D3D12GraphicsEngine::m_DefaultOrmTextures). Kept here so ImGui can use it without the D3D12 headers. */
namespace DefaultRoughness {
    constexpr float kMin  = 0.05f;
    constexpr float kStep = 0.05f;
    constexpr int   kNumSteps = 18;                         // 0.05 0.10 ... 0.90
    constexpr float kMax = kMin + kStep * ( kNumSteps - 1 );

    /** Roughness for step index i (clamped). */
    inline float ForStep( int i ) {
        if ( i < 0 ) i = 0;
        if ( i >= kNumSteps ) i = kNumSteps - 1;
        return kMin + kStep * static_cast<float>( i );
    }
    /** Nearest step index for an arbitrary roughness — the ini is free text, so this also sanitizes it. */
    inline int StepFor( float roughness ) {
        const int i = static_cast<int>( ( roughness - kMin ) / kStep + 0.5f );
        return i < 0 ? 0 : ( i >= kNumSteps ? kNumSteps - 1 : i );
    }
}

struct GothicRendererSettings {
    enum EPointLightShadowMode {
        PLS_DISABLED = 0,
        PLS_STATIC_ONLY = 1,
        PLS_UPDATE_DYNAMIC = 2,
        PLS_FULL = 3,
        _PLS_NUM_SETTINGS
    };
    /** Filter taps per point-light shadow lookup. D3D11: 5 / 8 / 16; D3D12/Vulkan: 2 on LOW, else 4. */
    enum E_PointlightShadowQuality {
        PLSQ_LOW = 0,
        PLSQ_MEDIUM = 1,
        PLSQ_HIGH = 2,
    };
    /** D3D12 inline ray-traced shadows; the value is the rays per light per pixel, except SMOOTH. */
    enum E_RayTracedShadows {
        RT_SHADOWS_OFF    = 0,
        RT_SHADOWS_HARD   = 1,   // one ray: sharp edges
        RT_SHADOWS_SOFT   = 2,   // two jittered rays; smooth with TAA/FSR
        RT_SHADOWS_SMOOTH = 3,   // one ray, blurred by the blocker distance (contact hardening)
        RT_SHADOWS_ULTRA  = 4,   // four jittered rays
    };
    static int RayTracedShadowRays( E_RayTracedShadows m ) { return m == RT_SHADOWS_SMOOTH ? 1 : static_cast<int>( m ); }
    enum E_HDRToneMap {
        ToneMap_jafEq4,
        Uncharted2Tonemap,
        ACESFilmTonemap,
        PerceptualQuantizerTonemap,
        ToneMap_Simple,
        ACESFittedTonemap,
        AgXTonemap,
    };
    enum EWindQuality {
        WIND_QUALITY_NONE = 0,
        WIND_QUALITY_ADVANCED,
    };

    enum E_ShadowFrustumCulling {
        SHD_FRUSTUM_CULLING_DISABLED = 0,
        SHD_FRUSTUM_CULLING_AGGRESSIVE = 1,
        SHD_FRUSTUM_CULLING_CONSERVATIVE = 2,
    };

    enum E_AntiAliasingMode {
        AA_NONE = 0,
        AA_SMAA = 1,
        AA_TAA = 2,
        AA_FSR = 3,
        _AA_NUM_MODES
    };

    // SMAA quality: selects SMAA_PRESET_* in Shaders/SMAA_Wrapper.hlsl (D3D11) and Shaders/D3D12/SMAA.hlsl.
    enum E_SmaaQuality {
        SMAA_QUALITY_LOW = 0,
        SMAA_QUALITY_MEDIUM = 1,
        SMAA_QUALITY_HIGH = 2,
        SMAA_QUALITY_ULTRA = 3,
    };

    enum E_SharpeningMode {
        SHARPEN_NONE = 0,
        SHARPEN_SIMPLE = 1,
        SHARPEN_CAS = 2,
        _SHARPEN_NUM_MODES
    };

    enum E_GraphicsPreset {
        GRAPHICS_CUSTOM,
        GRAPHICS_VERY_LOW,
        GRAPHICS_LOW,
        GRAPHICS_MEDIUM,
        GRAPHICS_HIGH,
        GRAPHICS_VERY_HIGH,
        GRAPHICS_ULTRA
    };

    enum E_FpsDisplay {
        FPS_DISPLAY_OFF = 0,
        FPS_DISPLAY_NUMBERS = 1,
        FPS_DISPLAY_GRAPH = 2,
    };

    enum E_Upscaler {
        UPSCALER_DEFAULT = 0,
        UPSCALER_FSR_1 = 1,
        UPSCALER_FSR_2 = 2,
        UPSCALER_FSR_3 = 3,
        UPSCALER_DLSS = 4,   // 64-bit render host with NVIDIA's files (BaseGraphicsEngine::GetDlssState); FSR 3 everywhere else
        _UPSCALER_NUM_MODES
    };

    enum E_FrameGeneration { FRAME_GENERATION_OFF = 0, FRAME_GENERATION_FSR = 1, FRAME_GENERATION_DLSS = 2 };
    enum E_Reflex { REFLEX_OFF = 0, REFLEX_ON = 1, REFLEX_BOOST = 2 };

    enum E_ShadowFilterMode {
        SHADOW_FILTER_DISABLED = 0,
        SHADOW_FILTER_SIMPLE = 1,
        SHADOW_FILTER_PCSS = 2,
    };

    enum E_RendererMode {
        RM_Deferred = 0,
        RM_ForwardPlus = 1,
    };

    /** How inventory item previews are drawn. Full (reimplemented container layout) is not built yet. */
    enum E_InventoryRenderMode {
        INVENTORY_RENDER_ORIGINAL = 0,
        INVENTORY_RENDER_RENDERITEM = 1,
        INVENTORY_RENDER_FULL = 2,
    };

    /** Selects which graphics backend the engine creates on startup. Read very early
        (before the full settings load) in Engine::CreateGraphicsEngine(). D3D12 and Vulkan
        fall back to D3D11 when their device can't be created. */
    enum E_GraphicsAPI {
        GRAPHICS_API_D3D11 = 0,
        GRAPHICS_API_D3D12 = 1,
        GRAPHICS_API_VULKAN = 2,
    };

    /** The UserSettings.ini spelling of a backend ([Display] GraphicsAPI). */
    static const char* GraphicsAPIName( E_GraphicsAPI api ) {
        switch ( api ) {
        case GRAPHICS_API_D3D12: return "D3D12";
        case GRAPHICS_API_VULKAN: return "Vulkan";
        default: return "D3D11";
        }
    }
    /** Case-insensitive inverse of GraphicsAPIName; anything unknown is D3D11. */
    static E_GraphicsAPI ParseGraphicsAPI( const char* name ) {
        if ( name && _stricmp( name, "D3D12" ) == 0 ) return GRAPHICS_API_D3D12;
        if ( name && _stricmp( name, "Vulkan" ) == 0 ) return GRAPHICS_API_VULKAN;
        return GRAPHICS_API_D3D11;
    }

    enum E_WaterSSRQuality {
        WATER_SSR_DISABLED = 0,
        WATER_SSR_LOW      = 1,
        WATER_SSR_MEDIUM   = 2,
        WATER_SSR_HIGH     = 3,
        WATER_SSR_ULTRA    = 4,
    };

    /** D3D12 inline ray-traced water reflections; replaces the SSR geometry march when not OFF. */
    enum E_WaterRayTracing {
        WATER_RT_OFF    = 0,
        WATER_RT_LOW    = 1,   // half res, one ray, untextured silhouettes
        WATER_RT_MEDIUM = 2,   // half res, one ray, textured + alpha-tested
        WATER_RT_HIGH   = 3,   // half res, a ray per covered full-res pixel
        WATER_RT_ULTRA  = 4,   // full res, four rays per pixel
    };

    /** What environmentalMapping surfaces (armor, iron, ice) mirror. The last two are D3D12/Vulkan only and for objects;
        D3D11 and the world mesh draw ORIGINAL for them. */
    enum E_MetalReflections {
        METAL_REFLECTIONS_ORIGINAL     = 0,   // ZenGin's overlay with the env textures Gothic.ini names
        METAL_REFLECTIONS_SKY_PICTURE  = 1,   // the same overlay with reflect_cube.dds, fixed in the world
        METAL_REFLECTIONS_SCREEN_SPACE = 2,   // the live sky plus last frame's screen
        METAL_REFLECTIONS_RAY_TRACED   = 3,   // the ray-traced scene; needs ray queries, else as SCREEN_SPACE
    };

    enum E_WaterReflectionMode {
        WATER_REFLECTION_GEOMETRY     = 0,   // SSR geometry hits, the reflection cube elsewhere
        WATER_REFLECTION_GEOMETRY_SKY = 1,   // plus the screen-space sky march
    };

    /** Vertex waves on water materials with a wave mode; values match WATER_WAVES_* in WaterVertexWaves.hlsl. */
    enum E_WaterWaves {
        WATER_WAVES_OFF      = 0,
        WATER_WAVES_ORIGINAL = 1,   // ZenGin's per-vertex FFT bobbing on the material's wave grid
        WATER_WAVES_D3D11    = 2,   // Gerstner swell
    };

    /** Optional FFT ocean on MT_Ocean water (tessellated); the tier picks the cascade count and tile resolution. */
    enum E_WaterSimulation {
        WATER_SIM_OFF    = 0,
        WATER_SIM_LOW    = 1,   // 3 cascades of 128^2
        WATER_SIM_MEDIUM = 2,   // 4 cascades of 256^2
        WATER_SIM_HIGH   = 3,   // 4 cascades of 512^2 (D3D12/Vulkan only, D3D11 clamps to Medium)
    };

    /** Foam along shores; 0/1/2 is what Water.hlsl and PS_Water read as WaterFrame::shoreFoam. */
    enum E_WaterShoreFoam {
        WATER_FOAM_OFF   = 0,
        WATER_FOAM_OCEAN = 1,   // MT_Ocean water only (IsOceanWaterMaterial)
        WATER_FOAM_ALL   = 2,   // lakes and rivers too, gentler
    };

    enum E_WaterShoreFoamStyle {
        WATER_FOAM_STYLE_SIMPLE = 0,   // foam bands from the depth under each pixel
        WATER_FOAM_STYLE_COAST  = 1,   // waves from the baked ShoreField break and carry the foam
    };

    enum E_OceanColor {
        OCEAN_COLOR_NATURAL   = 0,   // the coastal Khorinis sea in every world
        OCEAN_COLOR_PER_WORLD = 1,   // Jharkendar gets the clear turquoise sea
        OCEAN_COLOR_TROPICAL  = 2,   // clear turquoise sea everywhere
        OCEAN_COLOR_CUSTOM    = 3,   // OceanCustomColor/Strength/Clarity
    };

    enum class TX_QUALITY : uint16_t {
        VeryLow = 128,
        Low = 256,
        Medium = 512,
        High = 1024,
        VeryHigh = 2048,
        MAX = 16384,
    };

    /** Copies `identifiers` into an identifier list member, zero-filled; false when it had to be truncated. */
    template <size_t N>
    static bool SetIdentifierList( char ( &list )[N], std::string_view identifiers ) {
        memset( list, 0, N );
        const size_t count = std::min( identifiers.size(), N - 1 );
        memcpy( list, identifiers.data(), count );
        return count == identifiers.size();
    }
    bool SetOceanIdentifiers( std::string_view identifiers ) { return SetIdentifierList( OceanIdentifiers, identifiers ); }
    bool SetFloatingPlantIdentifiers( std::string_view identifiers ) { return SetIdentifierList( FloatingPlantIdentifiers, identifiers ); }

    /** Sets the default values for this struct */
    void SetDefault() {
        SectionDrawRadius = 4;

        FpsLimit = 0;
        PausedFpsLimit = 30;
        FpsDisplay = FPS_DISPLAY_OFF;
        FpsDisplayX = 32;
        FpsDisplayY = 160;
        FpsDisplayLocked = true;
        DrawVOBs = true;
        DrawWorldMesh = 3;
        DrawSkeletalMeshes = true;
        // Off by default: ZENGIN's own deform stays the shipping path until the reimplementation has been
        // verified on real hardware. VerifyMorphBlend runs both and reports the difference.
        UseReimplementedMorphBlend = false;
        VerifyMorphBlend = false;
        // On where the backend has a working fold pipeline (D3D12 today): it is what removed the per-frame
        // CPU deform AND the per-instance CPU-writable vertex buffers those needed. Read exactly once, at
        // the first MorphGpu::IsActive() - see the comment on the member.
        UseGpuMorphFold = true;
        DrawMobs = true;
        DrawDynamicVOBs = true;

        DrawParticleEffects = true;

        DrawSky = true;
        DrawFog = true;
        EnableLowClouds = false;
        LowCloudDensity = 1.0f;
        LowCloudScale = 1.0f;
        LowCloudHeight = 1.0f;
        LowCloudDistance = 1.0f;
        LowCloudSpeed = 1.0f;
        LowCloudSunLight = 1.0f;
        EnableFogZoneVolumes = true;
        SettingsVersion = 0;
        FogZoneDensity = 1.0f;
        FogZoneSpeed = 1.0f;
        FogZoneDistance = 40000.0f;
        FogZoneAbsorption = 0.25f;
        LowCloudDayColor = SwitchG1G2( XMFLOAT3( 0.90f, 0.80f, 0.65f ), XMFLOAT3( 1.05f, 1.15f, 1.15f ) );
        DynamicWeather = true;
        TimeOfDayColor = 1.0f;
        SkyCoupling = 1.0f;
        SunExtinction = 3.0f;
        WeatherVariety = 1.0f;
        WeatherBias = 0.0f;
        FogRange = SwitchG1G2(1.0f, 3.0f);
        EnableHDR = false;
        HDRToneMap = E_HDRToneMap::ToneMap_Simple;
        ReplaceSunDirection = false;
        AtmosphericScattering = true; // Use original sky
        ShowSkeletalVertexNormals = false;
        EnableDynamicLighting = true;

        SortedTransparency = true;      // one back-to-front pass instead of one fixed pass per category

        DrawG1ForestPortals = false;    //enables the textures around forests and some doors to darken them
                                        //these are only applicable to G1, they don't appear to have been used in G2
        G1HighlightInteractiveFocus = true; // G1 only: toggles the interactive focus which brightens up focus vobs/mobs
        DrawRainThroughTransformFeedback = false; // Default to compute shaders

        FastShadows = false;
        MaxNumFaces = 0;
        IndoorVobDrawRadius = 5000.0f;
        OutdoorVobDrawRadius = 30000.0f;
        SkeletalMeshDrawRadius = 6000.0f;
        VisualFXDrawRadius = 10000.0f;
        // Past readable-silhouette range, but well inside OutdoorVobDrawRadius so it covers most of the
        // visible VOB population.
        VobLodDrawRadius = 8000.0f;

#if BUILD_SPACER_NET
        VisualFXDrawRadius = 16000.0f;
#endif

        OutdoorSmallVobDrawRadius = 10000.0f;
        SmallVobSize = 1500.0f;


#ifdef  BUILD_SPACER_NET
        OutdoorSmallVobDrawRadius = 30000.0f;
        IndoorVobDrawRadius = 10000.0f;
        SectionDrawRadius = 8;
#endif //  BUILD_SPACER_NET


#ifdef BUILD_GOTHIC_1_08k
        SetupOldWorldSpecificValues();
#else
        SetupNewWorldSpecificValues();
#endif

        SunLightColor = float3::FromColor( 255, 255, 255 );
        SunLightStrength = 1.5f;

        HDRLumWhite = 11.2f;
        HDRMiddleGray = 0.8f;
        BloomThreshold = 0.9f;
        Exposure = 1.0f;

        AutoExposureMiddleGray = 0.18f;
        AutoExposureStrength = 0.65f;
        AutoExposureMin = 0.5f;
        AutoExposureMax = 2.0f;
        AutoExposureDarkCap = 2.0f;
        AutoExposureSpeed = 0.5f;

        WireframeVobs = false;
        WireframeWorld = false;
        DrawShadowGeometry = true;
        FixViewFrustum = false;
        DisableWatermark = true;
        DisableRendering = false;
        DisableDrawcalls = false;

#ifdef BUILD_SPACER
        EnableEditorPanel = true;
#else
        EnableEditorPanel = false;
#endif
        AntiAliasingMode = E_AntiAliasingMode::AA_SMAA;
        SmaaQuality = E_SmaaQuality::SMAA_QUALITY_ULTRA;

        TesselationFactor = 20.0f;
        TesselationRange = 8.0f;

        textureMaxSize = 16384;
        AnisotropicFiltering = 16;
        ShadowMapSize = 2048;
        WorldShadowRangeScale = 1.0f;
        NumShadowCascades = 3; // looks OK and performance friendly
        ShadowCascadePCFLimit = 1;
        ShadowFrustumCullingMode = E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_CONSERVATIVE;

        ShadowStrength = 0.40f;
        ShadowAOStrength = 0.50f;
        WorldAOStrength = 0.50f;
        ShadowSoftness = 1.0f; // 1.0 = default softness, higher = softer shadows
        PCSSLightSize = 0.140f; // Shadow-UV light radius used by PCSS blocker search

        SkyIblIntensity = 1.0f; // D3D12 only: scales the sky image-based indirect light (0 = flat ambient only)
        SkyOcclusionStrength = 1.0f; // D3D12 only: how far baked vertex light caps sky visibility on top of the occlusion map
        SkyIblNightFloor = 0.10f; // D3D12 only: minimum night sky radiance for the IBL (see D3D12SkyIbl.cpp)
        DefaultMaterialRoughness = 0.65f; // D3D12 only: roughness for materials with no _FX/_ORM map

        BloomStrength = 1.0f;
        EnableBloom = false;
        BloomKnee = 0.5f;
        BloomRadius = 1.0f;
        GlobalWindStrength = 1.0f;
        VegetationAlphaToCoverage = true;

        BrightnessValue = 1.0f;
        GammaValue = 1.0f;

        EnableOcclusionCulling = false;
        EnablePortalCulling = true;
        PortalCullingNearRadius = 1500.0f;
        EnablePortalShadowSkip = false;
        SkipFarCascadeIndoors = false;
        ShadowFilterMode = E_ShadowFilterMode::SHADOW_FILTER_SIMPLE;

        EnableShadows = true;
        ThreadedShadowCulling = false;
        SynchronousMeshExtraction = false;
        GpuVobCulling = true;
        GpuVobOcclusionCulling = true;
        GpuScene = true;
        GpuWorld = true;
        GpuWorldOcclusion = true;
        GpuWorldConeCulling = true;
        ShadowTriangleCulling = true;
        UseGpuUploadRings = false;
        TextureStreaming = false;
        TextureStreamingThreads = 3;
        ZstdTextures = 2;
        TextureStreamingBudgetMB = 1536;
        TextureStreamingTiles = true;
        TextureLoadNearFirst = true;
        TextureLoadBudgetMs = 0.0f;   // ZENGIN loads stay as fast as before; only their order changes
        UseGpuUploadConstants = false;
        UseGpuUploadVertices = false;
        UseGpuUploadDrawArgs = false;
        VulkanNoNvPresentLayer = false;
        UseUmaDirectBufferWrites = false;
        EnableVSync = true;
        DoZPrepass = false;
        SortRenderQueue = false;
        DrawThreaded = false;
        EnableMeshOptimization = true;
        EnableShadowIndexBuffers = true;
        MeshOptimizeCacheFlags = MOC_DISK | MOC_MEMORY;
        WorldMeshCache = true;
        CreateMissingMips = true;

        WindQuality = WIND_QUALITY_ADVANCED;
        HeroAffectsObjects = true;
        BacklitVegetation = true;
        EnablePointlightShadows = PLS_UPDATE_DYNAMIC;
        PointlightShadowQuality = PLSQ_HIGH;
        RayTracedSunShadows = RT_SHADOWS_OFF;
        RayTracedSunShadowDistance = 8000.0f;
        RayTracedPointShadows = RT_SHADOWS_OFF;
        RayTracedContactShadows = true;
        RayTracedMoonShadows = false;
        MinLightShadowUpdateRange = 300.0f;
        PartialDynamicShadowUpdates = true;
        EnableTiledLighting = true;
        RendererMode = RM_Deferred;
        GraphicsAPI = GRAPHICS_API_D3D11;
        MSAASamples = 1;
        DrawSectionIntersections = true;

        EnableGodRays = true;

        FOVHoriz = 90.0f;
        FOVVert = 90.0f;

        SharpeningMode = E_SharpeningMode::SHARPEN_CAS;
        SharpenFactor = 0.2f;

        RainRadiusRange = 5000.0f;
        RainHeightRange = 1000.0f;
        RainNumParticles = 50000;
        RainMoveParticles = true;
        RainGlobalVelocity = XMFLOAT3( 250, -1000, 0 );
        RainUseInitialSet = false;
        RainSceneWettness = 0.0f;
        RainWetLightReflections = 1.0f;
        RainSunLightStrength = 0.50f;
        RainFogColor = XMFLOAT3( 0.28f, 0.28f, 0.28f );
        RainFogDensity = 0.00050f;

        EnableRain = true;
        EnableRainEffects = true;

        GodRayDecay = 0.97f;
        GodRayWeight = 0.85f;
        GodRayDensity = 0.70f;
        GodRayColorMod = float3( 1.0f, 0.8f, 0.6f );

        EnableDoF = false;
        DoFGaussBlur = false;
        DoFFocusDistance = 5000.0f;
        DoFFocusRange = 8000.0f;
        DoFBokehRadius = 8.0f;
        DoFMaxBlur = 12.0f;

        AoMode = AOMode::AO_HBAO;

        RECT desktopRect;
        GetClientRect( GetDesktopWindow(), &desktopRect );

        // Match the resolution with the current desktop resolution
        LoadedResolution = INT2( desktopRect.right, desktopRect.bottom );

        ResolutionScalePercent = 100;
        Upscaler = E_Upscaler::UPSCALER_FSR_1;
        FrameGeneration = FRAME_GENERATION_OFF;
        DlssFrameMultiplier = 2;
        AntiLag2 = false;
        Reflex = REFLEX_OFF;

        GothicUIScale = 1.0f;
        //DisableEverything();

        LimitLightIntesity = true;
        AllowNormalmaps = 1;
        EnvMapping = true;
        EnvMappingStrength = 1.0f;
        MetalReflections = METAL_REFLECTIONS_ORIGINAL;
        DetailTextures = true;
        MaterialLayers = true;
        CompressedNormalsSupport = true;

        AllowNumpadKeys = false;
        EnableDebugLog = false;
        EnableCustomFontRendering = true;
        NativeUIRenderer = true;
        FastInventoryRendering = true;
        InventoryRenderMode = INVENTORY_RENDER_ORIGINAL;

        ForceFOV = false;

        ChangeWindowPreset = 2; // WINDOW_MODE_FULLSCREEN_BORDERLESS;
        StretchWindow = true;
        SmoothShadowCameraUpdate = true;
        SmoothShadowFrequency = 500.0f;
        DisplayFlip = true;
        LowLatency = false;
        HDR_Monitor = false;
        HDR_AutoMaxBrightness = true;
        HDR_MaxBrightness = 1000.0f;
        HDR_PaperWhite = 200.0f;
        EnableInactiveFpsLock = false;
        MTResoureceManager = false;
        CompressBackBuffer = false;
        AnimateStaticVobs = true;
        RunInSpacerNet = false;
        BinkVideoRunning = false;
        WaterWaves = WATER_WAVES_ORIGINAL;
        ObjectMaterialWaves = false;
        SoftAlphaEdges = true;
        WaterSimulation = WATER_SIM_OFF;
        WaterTessellation = false;
        WaterTessellationMaxFactor = 64;
        WorldTessellation = false;
        WorldTessellationMaxFactor = 8;
        WorldTessellationRange = 4000.0f;
        WorldTessellationStrength = 1.0f;
        VisibilityBuffer = false;
        AccurateNormals = true;
        VisBufferResolve = false;
#ifdef PUBLIC_RELEASE
        HeightMapShading = false;   // hidden in public builds
        HeightMapPom = false;
#else
        HeightMapShading = true;
        HeightMapPom = true;
#endif
        HeightMapDepth = 10.0f;
        HeightMapShadowSteps = 12;
        HeightMapRange = 8000.0f;
        HeightMapPomSteps = 24;
        HeightMapSilhouettes = true;
        WaterSeaState = 0.0f;
        WaterWaveScale = 1.0f;
        WaterChoppiness = 1.0f;
        WaterWindAngle = 0.0f;
        WaterWindDrift = true;
        WaterSSRQuality = WATER_SSR_MEDIUM;
        OpaqueSSRQuality = WATER_SSR_MEDIUM;   // D3D12 only — temporal SSR on wet/glossy opaque surfaces
        WaterReflectionMode = WATER_REFLECTION_GEOMETRY_SKY;
        WaterSSPR = true;
        WaterRayTracing = WATER_RT_OFF;
        WaterRayTracingScreenSpace = true;
        WaterRayTracingLightGain = 12.0f;   // night water reflects so little that 1 barely shows
        OceanColor = OCEAN_COLOR_NATURAL;
        OceanCustomColor = float3( 0.85f, 0.975f, 1.0f );
        OceanCustomColorStrength = 0.18f;
        OceanCustomClarity = 0.0f;
#ifdef PUBLIC_RELEASE
        WaterWakes = false;   // public builds: off, see GothicAPI::LoadMenuSettings
        GroundSnow = false;   // public builds: off by default, players switch it on (settings window, Effects)
#else
        WaterWakes = true;
        GroundSnow = true;
#endif
        RainAsSnow = false;
        GroundSnowStrength = 1.0f;
        GroundSnowDebugCover = -1.0f;
        WorldTessDebug = 0;
        GroundSnowDepth = 12.0f;
#ifdef PUBLIC_RELEASE
        SnowFootprints = false;   // public builds: off by default
        ActorSnow = false;
        SnowFootsteps = false;
#else
        SnowFootprints = true;
        ActorSnow = true;
        SnowFootsteps = true;
#endif
        SnowGeometry = false;   // off by default in every build
        SnowGeometryDepth = 40.0f;
        OceanCustomTexture = 1.0f;
#ifdef BUILD_GOTHIC_1_08k
        WaterShoreFoam = WATER_FOAM_OFF;     // Gothic 1's sea has no NW_WATER_LAKE textures
#else
        WaterShoreFoam = WATER_FOAM_OCEAN;
#endif
        WaterShoreFoamStyle = WATER_FOAM_STYLE_COAST;
        SetOceanIdentifiers( "NW_WATER_LAKE*|*OCEAN*" );
        SetFloatingPlantIdentifiers( "*DUCKWEED*|*SEEROSE*" );

        GraphicsPreset = E_GraphicsPreset::GRAPHICS_HIGH;
        ShadowQuality = E_GraphicsPreset::GRAPHICS_HIGH;
        AllowSelfShadowingPointlights = true;
        PointlightShadowCasterFlags = PLSC_DYNAMIC_LIGHTS;
        PointlightShadowStaticCubes = 0;
        PointlightShadowDynamicCubes = 0;
        DisableStaticPointlights = false;
        UnshadowedPointlightsBleed = false;
        StaticLightFarField = true; // default to baked static lights
        StaticLightNearRadius = 2500.0f;
        StaticLightFadeWidth = 1000.0f;
        StaticLightBakedOnly = false;
        SpecularHighlightsFlags = SH_SUN | SH_POINTLIGHTS;

        ApplyGraphicsPreset();
        ApplyAssaoPreset(1);
        ApplyShadowPreset();

        ResetDebugSettings();
    }

    void ApplyDx12Defaults()
    {
        EnableHDR = true;
        HDRToneMap = ACESFittedTonemap;
        ThreadedShadowCulling = true;
        SunLightStrength = 2.0f;
        ShadowStrength = 0.15f;
        
        EnableBloom = true;
    }

    /** Resolves the capability-driven FeatureSet entries: FEATURE_AUTO takes the device's answer, a
        forced override wins. Called by every backend at the end of device init and by the settings
        window's reset button, so a reset lands back on what the hardware actually supports. */
    void ApplyDeviceCapabilities( const GraphicsDeviceCapabilities& caps );

    /** Reset buttons: defaults resolved against the live device and backend, like device init does.
        Keeps the requested GraphicsAPI so a reset doesn't switch backends on the next start. */
    void ResetToDeviceDefaults();
    /** Runs the numbered migration steps above SettingsVersion against the live device (end of device init, reset
        buttons) and advances SettingsVersion. Steps that need D3D12/Vulkan stop the run on D3D11 until it switches.
        `iniFile`: write what the steps changed there right away (device init; a reset only counts once saved). */
    void MigrateSettings( const GraphicsDeviceCapabilities& caps, bool modernBackend, const char* iniFile = nullptr );
    /** ResetDebugSettings(), then re-resolves the capability-driven FeatureSet entries it cleared. */
    void ResetDebugSettingsToDeviceDefaults();

    void ApplyGraphicsPreset();
    /** Applies just the shadow values of the ShadowQuality preset. */
    void ApplyShadowPreset();
    void ApplyFeatureLevel10Downgrades();

    void ApplyAssaoPreset( int preset ) {
        AssaoSettings = ASSAO_Settings();
        // personal taste.
        AssaoSettings.ShadowPower = 1.0f; // i feel defaults are too dark
        AssaoSettings.HorizonAngleThreshold = 0.2f; // way too harsh shadowing otherwise

        if ( preset <= 0 ) {
            // default
        } else if ( preset == 1 ) {
            // higher quality but still default look
            AssaoSettings.QualityLevel = 3;
            AssaoSettings.AdaptiveQualityLimit = 0.6f;
        } else if ( preset == 2 ) {
            // Fake HBAO+ look, dark punchy shadowing
            AssaoSettings.Radius = 1.0f;
            AssaoSettings.ShadowMultiplier = 1.3f;
            AssaoSettings.ShadowPower = 1.5f;
            AssaoSettings.ShadowClamp = 1.0f;
            AssaoSettings.HorizonAngleThreshold = 0.200f;
            AssaoSettings.QualityLevel = 3;
            AssaoSettings.AdaptiveQualityLimit = 0.6f;

            AssaoSettings.BlurPassCount = 4;
            AssaoSettings.Sharpness = 1.0f;
            AssaoSettings.DetailShadowStrength = 0.5f;
        } else if ( preset >= 3 ) {
            // Fake GTAO look, broader radius, more details
            AssaoSettings.Radius = 1.6f;
            AssaoSettings.ShadowPower = 1.3f;
            AssaoSettings.ShadowClamp = 0.95f;
            AssaoSettings.HorizonAngleThreshold = 0.150f;
            AssaoSettings.QualityLevel = 3;
            AssaoSettings.AdaptiveQualityLimit = 0.6f;
            AssaoSettings.DetailShadowStrength = 2.5f;
        }
    }
    
    void ResetDebugSettings() {
        DebugSettings = {};
        DebugSettings.Culling.CullBspSections = true;
        DebugSettings.Culling.CullVobs = true;
        DebugSettings.ShadowCascades.LazyCascadeUpdate = true;
        DebugSettings.ShadowCascades.ShadowDepthSlopeBias = 0.0f;
        DebugSettings.ShadowCascades.FirstLodCascade = -1; // auto
        // Deliberately conservative: at 2 texels only props that resolve to a smudge get dropped. Raise it
        // against a capture - this is the one lever left on VOB casters dominating the shadow pass.
        DebugSettings.ShadowCascades.CasterMinTexels = 2.0f;
        // Capability-driven: AUTO everywhere, then resolved against the device by ApplyDeviceCapabilities().
        DebugSettings.FeatureSet.EnableDriverExtensionsOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.UseMDIOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.UseLayeredRenderingOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.UseTransientAliasingOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.IntegratedGpuTuningOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.IntegratedGpuTuning = false;
        DebugSettings.FeatureSet.HalfResFogOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.HalfResFog = false;
        DebugSettings.FeatureSet.ReducedSmaaOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.ReducedSmaa = false;
        DebugSettings.FeatureSet.QuarterResBloomOverride = FEATURE_AUTO;
        DebugSettings.FeatureSet.QuarterResBloom = false;
        DebugSettings.FeatureSet.EnableDriverExtensions = true;
        DebugSettings.FeatureSet.UseWorldSectionBVH = true;
        DebugSettings.FeatureSet.UseScreenSpaceShadowMask = false;
        DebugSettings.FeatureSet.GenerateAONormalsFromDepth = true;
    }

    void SetupOldWorldSpecificValues() {
        FogGlobalDensity = 0.00002f;
        FogHeightFalloff = 0.00018f;
        FogColorMod = float3::FromColor( 189, 146, 107 );
        FogHeight = 4000;
        LowCloudDayColor = XMFLOAT3( 0.90f, 0.80f, 0.65f );
    }

    void SetupNewWorldSpecificValues() {
        FogGlobalDensity = 0.00004f;
        FogHeightFalloff = 0.0005f;
        FogColorMod = float3::FromColor( 180, 180, 255 );
        FogHeight = 800;
        LowCloudDayColor = XMFLOAT3( 1.05f, 1.15f, 1.15f );
    }

    void SetupAddonWorldSpecificValues() {
        FogGlobalDensity = 0.00004f;
        FogHeightFalloff = 0.0005f;
        FogColorMod = float3::FromColor( 128, 173, 239 );
        FogHeight = 0;
        LowCloudDayColor = XMFLOAT3( 1.05f, 1.15f, 1.15f );
    }

    void DisableEverything() {}

    bool IsShadowFrustumCullingEnabled() { return ShadowFrustumCullingMode != SHD_FRUSTUM_CULLING_DISABLED && NumShadowCascades > 1; }

    /** Rendering options */
    int FpsLimit;
    /** Cap applied on top of FpsLimit while an in-game menu holds the game paused. ZENGIN renders
        those frames from a nested loop it never throttles in-game, which lets an idle menu reach
        thousands of FPS and has been seen to crash drivers - so this cap is mandatory and only
        its value is configurable, clamped to [PausedFpsLimitMin, PausedFpsLimitMax]. */
    int PausedFpsLimit;
    static constexpr int PausedFpsLimitMin = 10;
    static constexpr int PausedFpsLimitMax = 100;
    /** Fps display (ImGuiFpsOverlay.cpp). The position is on a 4096 x 4096 grid over the screen; the display always stays
        inside, so 4096 is flush right or bottom. Unlocked, the mouse can drag it while a settings window is open. */
    E_FpsDisplay FpsDisplay;
    int FpsDisplayX;
    int FpsDisplayY;
    bool FpsDisplayLocked;
    static constexpr int FpsDisplayPosMax = 4096;
    bool DrawVOBs;
    bool DrawDynamicVOBs;
    int DrawWorldMesh;
    bool DrawSkeletalMeshes;
    /** Morph attachments (heads, bow/crossbow draw meshes) fold their blend shapes with our own
        reimplementation (MorphBlend) instead of calling ZENGIN's CalcVertPositions. Same result, but the
        state it captures is what a GPU deform would consume - this is the A/B switch for that port.
        AdvanceAnis still runs either way; it is game state, not geometry. */
    bool UseReimplementedMorphBlend;
    /** Every morph update also runs ZENGIN's deform and logs the worst per-component deviation from ours.
        Diagnostic only - it does BOTH deforms, so it is slower than either path. */
    bool VerifyMorphBlend;
    /** Fold morph attachments in a compute shader (MorphGpu / Shaders/D3D12/MorphFold.hlsl) instead of
        deforming them on the CPU and re-uploading the vertex stream every animation frame. Ignored by a
        backend that has no fold pipeline, which keeps the CPU deform.
        NOT a live toggle: MorphGpu::IsActive() reads it once and freezes the answer, because it also decides
        how morph vertex buffers are CREATED (a GPU-written DEFAULT+UAV buffer vs a CPU-writable DYNAMIC one).
        Changing it in the ImGui window therefore takes effect on the next restart. */
    bool UseGpuMorphFold;
    bool DrawMobs;
    bool DrawParticleEffects;
    bool DrawSky;
    bool DrawFog;
    bool EnableLowClouds;       // ray-marched cloud banks above the fog height (both backends)
    float LowCloudDensity;
    float LowCloudScale;        // horizontal size of the cloud islands
    float LowCloudHeight;       // vertical extent of the cloud band
    float LowCloudDistance;     // how far out the clouds start and end
    float LowCloudSpeed;
    float LowCloudSunLight;     // sun glow on cloud tops and through thin cloud
    bool EnableFogZoneVolumes;  // Gothic's fog zones as drifting volumetric mist, visible from outside
    // [General] SettingsVersion: the last MigrateSettings() step this ini went through (0 = none / new ini).
    int SettingsVersion;
    float FogZoneDensity;
    float FogZoneSpeed;         // drift and churn of the mist clumps
    float FogZoneDistance;      // world units: how far away a zone is still drawn
    float FogZoneAbsorption;    // share of the light the mist swallows instead of scattering back (1 - albedo)
    XMFLOAT3 LowCloudDayColor;  // per world, not persisted (SetupXWorldSpecificValues)
    bool DynamicWeather;        // each day gets clear, cloudy or overcast weather (needs AtmosphericScattering)
    float WeatherVariety;       // 0..1: how far the daily weather can range
    float WeatherBias;          // -1..1: shifts the overcast estimate (+ = gloomier)
    float TimeOfDayColor;       // D3D12/Vulkan: 0..2 strength of the warm dawn/dusk and cool blue-hour grade
    float SkyCoupling;          // D3D12/Vulkan: 0..1 how far sun, haze, sky light and water follow the scattering sky
    float SunExtinction;        // D3D12/Vulkan (advanced, not saved): air-mass multiplier for the sun's transmittance
    float FogRange;
    int WindQuality;
    bool HeroAffectsObjects;
    bool BacklitVegetation;   // D3D12: sun/moon light shines through leaves and thin plants
    bool SortedTransparency;
    bool DrawG1ForestPortals;
    bool G1HighlightInteractiveFocus;
    bool DrawRainThroughTransformFeedback;
    bool EnableHDR;
    E_HDRToneMap HDRToneMap;
    bool EnableVSync;
    bool FastShadows;
    bool ReplaceSunDirection;
    bool AtmosphericScattering;
    bool ShowSkeletalVertexNormals;
    bool EnableDynamicLighting;
    bool WireframeWorld;
    bool WireframeVobs;
    E_ShadowFilterMode ShadowFilterMode;
    bool EnableShadows;
    bool ThreadedShadowCulling;
    // Debug: run every async mesh extraction (VOBs, attachments, skeletal, world load) inline on the calling thread.
    bool SynchronousMeshExtraction;
    // GPU-driven static-VOB culling (D3D12 only; D3D11 ignores both). GpuVobCulling replaces the CPU per-VOB
    // frustum test with a distance-only collection plus a compute frustum cull that compacts the instance
    // stream and rewrites the ExecuteIndirect instance counts. GpuVobOcclusionCulling additionally rejects
    // instances hidden behind the world mesh, using a Hi-Z pyramid built from the world depth prepass — split
    // out as its own toggle because it is the part that can wrongly hide geometry.
    bool GpuVobCulling;
    bool GpuVobOcclusionCulling;
    // D3D12: static VOBs live in a persistent GPU table; the main view culls them and generates their draw
    // commands on the GPU instead of walking the BSP leaves (GPU_SCENE_PLAN.md). Implies GpuVobCulling.
    bool GpuScene;
    // D3D12: the world mesh's clusters are culled per view on the GPU, which also writes its draw commands;
    // water, portals and blended surfaces stay CPU-collected (GPU_SCENE_PLAN.md).
    bool GpuWorld;
    // GPU world culling stages (CULLING_PLAN.md), each a live A/B toggle: two-phase Hi-Z occlusion of the main view's
    // clusters and normal-cone backface rejection.
    bool GpuWorldOcclusion;
    bool GpuWorldConeCulling;
    // Stage 4: the cascades draw only the world triangles that can cover a shadow-map texel.
    bool ShadowTriangleCulling;
    // D3D12/Vulkan: the light, skeletal and VOB/shadow instance rings live in CPU-writable VRAM (GPU_UPLOAD /
    // ReBAR) instead of system memory. Read when the rings are created, so it takes effect after a restart.
    bool UseGpuUploadRings;
    /** D3D12/Vulkan: load world/vob/skeletal textures ourselves on worker threads (TextureStreamer). */
    bool TextureStreaming;
    int TextureStreamingThreads;
    /** GZTX .ZTX replacement maps: 0 = ignored (DDS only), 1 = CPU decode, 2 = DirectStorage on D3D12 (else CPU). */
    int ZstdTextures;
    int TextureStreamingBudgetMB;
    bool TextureStreamingTiles;   // full chains >= 1024 as tiled textures (D3D12 tier 2+)
    /** D3D12/Vulkan: textures nearest to the camera load first (TextureLoadPriority). */
    bool TextureLoadNearFirst;
    /** D3D12/Vulkan: synchronous texture loading a frame may do before the rest waits for the next frame (0 = no cap). */
    float TextureLoadBudgetMs;
    // Same switch for the other per-frame ring classes (see GpuRing in D3D12GraphicsEngine.h): root constant
    // buffers, the UI/FX/line vertex streams, and the ExecuteIndirect argument rings (D3D12 only). Read at startup.
    bool UseGpuUploadConstants;
    bool UseGpuUploadVertices;
    bool UseGpuUploadDrawArgs;
    // Vulkan on NVIDIA: keep the implicit VK_LAYER_NV_present ("present method: layered on DXGI") out of the
    // process. It presents through its own D3D device, which costs 32-bit address space. Read at startup.
    bool VulkanNoNvPresentLayer;
    // D3D12/Vulkan, integrated GPUs only: static vertex/index buffers (D3D12VertexBuffer's static path and the
    // skeletal/attachment mesh arenas) live in CPU-writable GPU memory (GPU_UPLOAD) and are filled with a memcpy,
    // skipping the staging buffer and the copy-queue round trip. Off by default until measured on an iGPU. Read at startup.
    bool UseUmaDirectBufferWrites;
    int ShadowCascadePCFLimit;
    E_ShadowFrustumCulling ShadowFrustumCullingMode;
    bool DrawShadowGeometry;
    bool VegetationAlphaToCoverage;
    bool DisableWatermark;
    bool DisableRendering;
    bool DisableDrawcalls;
    bool EnableEditorPanel;
    // deferred render pass geometry Z-Prepass.
    // doesn't help much if at all.
    bool DoZPrepass;
    bool EnableAutoupdates = false;
    bool EnableOcclusionCulling;
    /** Skip VOBs of rooms the camera cannot see into through any chain of portals.
        Only applies to portal-compiled outdoor worlds; see BspPortalCuller. */
    bool EnablePortalCulling;
    /** Rooms within this distance of the camera are never portal-culled (Gothic units, 100 = 1m).
        Raise it if interiors pop while standing near a doorway. */
    float PortalCullingNearRadius;
    /** Skip the sun-shadow cascades while the view is fully enclosed by sectors, clearing the slices to
        "shadowed" instead. Requires EnablePortalCulling; see BspPortalCuller::IsOutdoorVisible.
        Off by default: a false "enclosed" verdict drops every sun shadow, which is very visible. */
    bool EnablePortalShadowSkip;
    /** D3D12/Vulkan with three cascades: fade the far one into the baked light and stop drawing it while camera and
        player are in a room (BspPortalCuller::IsViewerIndoors). Requires EnablePortalCulling. */
    bool SkipFarCascadeIndoors;
    bool SortRenderQueue;
    bool DrawThreaded;
    /** Run meshoptimizer's vertex-cache/fetch reorder (+ face reorder) on world sections and VOB
        sub-meshes at load time. This is most of what makes big worlds slow to load; off leaves geometry
        in its as-authored order (correct, just worse GPU vertex-cache/fetch locality at runtime). Also
        gates shadow-index welding and LOD simplification, both byproducts of the same pass - see
        EnableShadowIndexBuffers. A world/VOB set already optimized this session is memoized regardless
        (MeshOptimizeCache.h), so this only controls whether the FIRST load in a session pays for it. */
    bool EnableMeshOptimization;
    /** Build the separate welded shadow index buffer (MeshShadowIndexBuilder.h) when
        EnableMeshOptimization is on. Off falls back to the render index buffer for shadow passes
        (slightly more shadow-map vertex work, no alpha-test capability loss - see
        MeshShadowIndexBuilder.h) in exchange for skipping the weld and one buffer per sub-mesh. */
    bool EnableShadowIndexBuffers;
    // Which tiers of the mesh-optimize cache (MeshOptimizeCache.h) may serve/store a hit, as an OR of
    // flags. MOC_MEMORY is only ever armed for one world load regardless of this flag - see MeshOptimizeCache.h.
    enum EMeshOptimizeCacheFlags : int {
        MOC_OFF = 0,
        MOC_DISK = 1 << 0,
        MOC_MEMORY = 1 << 1,
    };
    int MeshOptimizeCacheFlags;
    /** Keep the finished world-section meshes in cache\worldmesh_<mod>.db (WorldMeshCache.h), so a world loaded
        before skips welding, tangents, optimizing and clustering. */
    bool WorldMeshCache;
    /** Create the mips that large single-mip textures lack, in the background (TextureMipCache.h). */
    bool CreateMissingMips;
    EPointLightShadowMode EnablePointlightShadows;
    E_PointlightShadowQuality PointlightShadowQuality;
    E_RayTracedShadows RayTracedSunShadows;     // D3D12 with ray queries only; the CSM takes over past the distance
    float RayTracedSunShadowDistance;           // world units
    E_RayTracedShadows RayTracedPointShadows;   // D3D12 with ray queries only; replaces the shadow cubes
    bool RayTracedContactShadows;               // screen-space march next to the rays: grass and other casters the TLAS lacks
    bool RayTracedMoonShadows;                  // off: with the sun down the moon shades from the shadow maps, untraced
    float MinLightShadowUpdateRange;
    bool PartialDynamicShadowUpdates;
    bool EnableTiledLighting;
    E_RendererMode RendererMode;
    /** Requested graphics backend (see E_GraphicsAPI); what actually initialized is Engine::GraphicsEngine. */
    E_GraphicsAPI GraphicsAPI;
    /** Hardware MSAA sample count (1/2/4/8). Only applied by the Forward+ renderer; Deferred always stays single-sample. */
    int MSAASamples;
    bool DrawSectionIntersections;

    int MaxNumFaces;

    float SharpenFactor;

    int SectionDrawRadius;
    float IndoorVobDrawRadius;
    float OutdoorVobDrawRadius;
    float SkeletalMeshDrawRadius;
    float OutdoorSmallVobDrawRadius;
    float VisualFXDrawRadius;
    // Distance past which an instanced VOB draws its reduced index buffer (D3D12 main view; cascades pick
    // LOD by cascade index). 0 = off. Bucketed per INSTANCE in CSCull - Gothic reuses visuals map-wide.
    float VobLodDrawRadius;
    float SmallVobSize;
    float WorldShadowRangeScale;
    int NumShadowCascades;
    float GammaValue;
    float BrightnessValue;
    int ShadowMapSize;
    int textureMaxSize;
    // Max anisotropy of the material texture sampler: 1 (plain trilinear), 2, 4, 8 or 16.
    int AnisotropicFiltering;

    float GlobalWindStrength;
    float FogGlobalDensity = 0.0f;
    float FogHeightFalloff = 0.0f;
    float FogHeight = 0.0f;
    float3 FogColorMod;
    float3 SunLightColor;
    float SunLightStrength;
    INT2 LoadedResolution;
    int ResolutionScalePercent;
    E_Upscaler Upscaler;
    /** 64-bit render host only (BaseGraphicsEngine::SupportsFrameGeneration, GetDlssFrameGenerationState). */
    E_FrameGeneration FrameGeneration;
    /** DLSS: pictures shown per rendered one, 2 to 6 as the card allows; 0 = DLSS chooses. */
    int DlssFrameMultiplier;
    /** AMD Anti-Lag 2, 64-bit render host only (BaseGraphicsEngine::SupportsAntiLag2). */
    bool AntiLag2;
    /** NVIDIA Reflex, 64-bit render host only (BaseGraphicsEngine::SupportsReflex). */
    E_Reflex Reflex;

    float TesselationFactor;
    float TesselationRange;
    float HDRLumWhite;
    float HDRMiddleGray;
    float Exposure;

    // --- Dynamic exposure (D3D12 only; the D3D11 HDR path uses HDRMiddleGray/Exposure alone) ------------------
    // CS_LumReduce/CS_LumAdapt meter the finished HDR scene and Tonemap.hlsl divides by the result, so the
    // renderer's default behaviour is to drive EVERY scene to the same average brightness. That is wrong for
    // Gothic: an unlit cave is meant to read as dark, not to be normalized up to the same level as open daylight.
    // These five knobs are what bound that. See PSTonemap for the exact formula.
    //
    // Metering target in linear luminance - the average the auto-exposure aims the scene at. The classic
    // photographic 0.18; raise for a brighter overall image, lower for a darker one. NOT HDRMiddleGray, which is
    // calibrated for D3D11's own compressed tonemap curves and would overexpose by ~4.4x here.
    float AutoExposureMiddleGray;
    // How much of the full normalization to apply, 0..1, as an exponent on the exposure factor. 1 = classic
    // "every scene becomes middle gray" (bright caves, the reason this knob exists); 0 = auto-exposure off, the
    // manual Exposure multiplier alone. In between, a scene that meters darker than the target still ends up
    // darker than the target, just less so - which is what keeps interiors and nights readable but still dim.
    float AutoExposureStrength;
    // Hard limits on the resulting exposure multiplier, applied after Strength. These, not the luminance floor
    // in CS_LumReduce, are what cap how far a dark scene can be lifted (or a bright one pulled down).
    float AutoExposureMin;
    float AutoExposureMax;
    // A scene metering darker than the target by more than this factor is not brightened any further, so unlit
    // places stay dark (Shaders/include/AutoExposure.h, D3D12 and D3D11 HDR). _SUB fog zones are never re-brightened.
    float AutoExposureDarkCap;
    // Adaptation rate (Pattanaik tau) used by CS_LumAdapt's exponential blend toward the new measurement.
    // Higher = the eye adjusts faster; lower = a longer, more cinematic transition walking into a cave.
    float AutoExposureSpeed;

    float BloomThreshold;
    float BloomStrength;
    bool EnableBloom;
    float BloomKnee;
    float BloomRadius;
    float GothicUIScale;
    float FOVHoriz;
    float FOVVert;

    float ShadowStrength;
    float ShadowAOStrength;
    float WorldAOStrength;
    float ShadowSoftness;
    float PCSSLightSize;
    // D3D12 only (the D3D11 backend has no PBR path): scale on the sky-IBL indirect term that replaced the
    // flat ambient floor in Shaders/D3D12/include/PBRLighting.hlsl. 0 falls back to that flat term entirely.
    float SkyIblIntensity;
    // D3D12 only: how strongly Gothic's baked vertex light gates the sky-IBL indirect term — see
    // Shaders/D3D12/include/PBRLighting.hlsl ComputeSunLightingPBR. The IBL is the OPEN SKY's radiance, and
    // without this it is added with no visibility term at all, so caves and portal rooms read as sunlit at
    // noon and only go dark at night. ShadowAOStrength cannot do this job: it floors at 1-ShadowAOStrength
    // (0.5 by default), which still let a pitch-black cave catch half the daytime sky. 0 = off (the old
    // behaviour); 1 = interiors receive no sky ambient at all. The default leaves a small floor so cave
    // ceilings keep a trace of bounce light rather than crushing to black. Applies ONLY to the IBL branch —
    // the flat ambient fallback already carries vertLighting through shadowAO and matches D3D11 verbatim.
    float SkyOcclusionStrength;
    // D3D12 only: minimum LINEAR sky radiance (green channel; R/B follow a fixed blue-weighted ratio) used as a
    // night floor for the sky IBL. Gothic's night is not physically lit — zCSkyState's night fogColor is
    // (5,5,20), i.e. ~0.002 linear — so a faithful IBL leaves horizontal/downward normals with nothing. This is
    // the deliberate non-physical fill that Gothic itself applies; D3D11's atmospheric scattering hardcodes the
    // equivalent (AtmosphericScattering.h: nightColor = (0.2,0.2,0.4) * NIGHT_BRIGHTNESS). 0 disables the floor.
    float SkyIblNightFloor;
    // D3D12 only: the roughness handed to materials Gothic ships with no _FX/_ORM map, which is most of them.
    // Snapped to one of the DefaultRoughness:: steps on load and on every ImGui edit, because the backend can
    // only serve values it built a 1x1 ORM texture for at startup. AO stays 1 and metallic 0 for these.
    float DefaultMaterialRoughness;

    float GodRayDecay;
    float GodRayWeight;
    float GodRayDensity;
    float3 GodRayColorMod;
    bool EnableGodRays;

    bool EnableDoF;
    bool DoFGaussBlur;
    float DoFFocusDistance;
    float DoFFocusRange;
    float DoFBokehRadius;
    float DoFMaxBlur;

    HBAOSettings HbaoSettings;
    SAOSettings SaoSettings;
    SSGISettings SsgiSettings;
    DDGISettings DdgiSettings;
    GILookSettings GiLook;
    ASSAO_Settings AssaoSettings;
    GTAOSettings GtaoSettings;   // D3D12's AO_ASSAO implementation — see the struct comment
    AOMode AoMode;
    AoResolutionScale AoResolution = AoResolutionScale::Full;   // D3D12 only — see the enum's comment

    bool FixViewFrustum;

    float RainRadiusRange;
    float RainHeightRange;
    UINT RainNumParticles;
    bool RainMoveParticles;
    bool RainUseInitialSet;
    XMFLOAT3 RainGlobalVelocity;
    float RainSceneWettness;
    // Strength of the point-light reflection streaks on wet ground (0 = off, the old dull look).
    float RainWetLightReflections;

    float RainSunLightStrength;
    XMFLOAT3 RainFogColor;
    float RainFogDensity;

    bool EnableRain;
    bool EnableRainEffects;

    bool LimitLightIntesity;
    int AllowNormalmaps;
    // ZenGin material stages: the environmentalMapping overlay (scaled by EnvMappingStrength) and detail textures
    bool EnvMapping;
    float EnvMappingStrength;
    E_MetalReflections MetalReflections;   // needs EnvMapping
    bool DetailTextures;
    bool MaterialLayers;   // materials with system\GD3D11\Materials\<name>.json blend a layer by its mask (MaterialLayers.h)

    bool AllowNumpadKeys;
    bool EnableDebugLog;

    bool EnableCustomFontRendering;
    /** Records ZenGin's 2D UI into UIRenderer2D instead of the fixed-function emulation. */
    bool NativeUIRenderer;
    /** Skips ZenGin's per-inventory-slot pseudo-world render (see zCWorld::hooked_Render). Off = fall back to
        the original oCItem::RenderItem path, for comparing against vanilla behavior. */
    bool FastInventoryRendering;
    /** RenderItem = batched item previews through UIRenderer2D (InventoryRenderer.cpp). Original leaves ZenGin in charge. */
    E_InventoryRenderMode InventoryRenderMode;
    bool ForceFOV;
    bool DisplayFlip;
    bool LowLatency;
    bool HDR_Monitor;
    /** Real HDR scanout (D3D12 only, requires HDR_Monitor). Monitor HDR metadata is frequently wrong, so the
        peak the tonemapper rolls off to is user-overridable: HDR_AutoMaxBrightness takes DXGI's reported
        DXGI_OUTPUT_DESC1::MaxLuminance, otherwise HDR_MaxBrightness (nits) is used verbatim. HDR_PaperWhite is
        the nit level that "SDR white" maps to — it sets the brightness of the UI/HUD and of diffuse-white
        surfaces, and is the reference the highlight headroom is measured against. */
    bool HDR_AutoMaxBrightness;
    float HDR_MaxBrightness;
    float HDR_PaperWhite;
    bool StretchWindow;
    int ChangeWindowPreset;
    bool SmoothShadowCameraUpdate;
    float SmoothShadowFrequency;
    bool EnableInactiveFpsLock;
    bool MTResoureceManager;
    bool CompressBackBuffer;
    bool AnimateStaticVobs;
    bool RunInSpacerNet;
    bool BinkVideoRunning;
    E_WaterWaves WaterWaves;
    bool SoftAlphaEdges;                 // blend the texels just below the alpha-test cutoff (leaves, reeds, fences) instead of a 1-bit edge
    bool ObjectMaterialWaves;            // waveMode on static VOB meshes too; ZenGin only waves world polygons
    E_WaterSimulation WaterSimulation;   // FFT ocean on MT_Ocean; overrides WaterWaves there. Quality change reallocates.
    bool WaterTessellation;              // D3D12/Vulkan: distance-adaptive tessellation of water in the DX11 wave mode; presplit needs a world reload
    int WaterTessellationMaxFactor;      // hull-shader cap, 4..64
    bool WorldTessellation;              // D3D12/Vulkan: PN-smoothed main-view world mesh
    int WorldTessellationMaxFactor;      // hull-shader cap, 1..16
    float WorldTessellationRange;        // world units; smoothing fades out over the last 25%, no tessellation beyond
    float WorldTessellationStrength;     // global roundness scale, 0..1
    bool VisibilityBuffer;               // D3D12/Vulkan: per-pixel draw/triangle IDs from the prepass (editor picking); read at startup
    bool AccurateNormals;                // D3D12/Vulkan: normal target RG16F (on) or RG8 SNORM (off, iGPU bandwidth); read at startup
    bool VisBufferResolve;               // D3D12/Vulkan, needs VisibilityBuffer: opaque world shaded from it instead of a second raster pass
    bool HeightMapShading;               // D3D12/Vulkan: per-pixel micro shadows, cavity AO and normals from _HEIGHT.DDS maps
    float HeightMapDepth;                // height-map peak-to-peak range in cm, 0..50; shading and tessellation displacement (0 = off)
    int HeightMapShadowSteps;            // micro-shadow ray steps, 0..32 (0 = no micro shadows)
    float HeightMapRange;                // world units: how far height shading/POM reaches (full to 75%), 2000..20000
    bool HeightMapPom;                   // parallax occlusion mapping beyond the tessellation range (everywhere without tessellation)
    int HeightMapPomSteps;               // POM linear-search steps, 8..64
    bool HeightMapSilhouettes;           // curved silhouettes cut by the POM ray (needs HeightMapPom)
    float WaterSeaState;                 // 0 calm .. 3 storm (interpolated)
    float WaterWaveScale;                // amplitude multiplier
    float WaterChoppiness;               // horizontal displacement multiplier
    float WaterWindAngle;                // degrees, direction the wind blows towards
    bool WaterWindDrift;                 // the wind direction wanders over the game days around WaterWindAngle
    E_WaterSSRQuality WaterSSRQuality;
    // D3D12 only: temporal SSR on opaque wet/glossy surfaces (D3D12Ssr.cpp's history + the Forward+ PS
    // marcher). Reuses E_WaterSSRQuality's step-count tiers/DISABLED value rather than a parallel enum —
    // same quality/cost tradeoff, different geometry class. See D3D12_SSR_WET_SURFACES_PLAN.md.
    E_WaterSSRQuality OpaqueSSRQuality;
    E_WaterReflectionMode WaterReflectionMode;   // sky march needs WaterSSRQuality != DISABLED (or ray tracing)
    bool WaterSSPR;   // D3D12/Vulkan: flat water reads a screen-space planar mirror first, the SSR march fills its holes
    E_WaterRayTracing WaterRayTracing;           // D3D12 with ray queries only; otherwise ignored
    bool WaterRayTracingScreenSpace;             // Medium+: shade hits the camera sees from the scene image
    float WaterRayTracingLightGain;              // scales torch/spell light at ray-traced hits off screen; 1 = as the lit pass
    E_OceanColor OceanColor;
    float3 OceanCustomColor;          // hue only; the shader keeps the water's brightness
    float OceanCustomColorStrength;
    float OceanCustomClarity;         // 0 = dense coastal water, 1 = clear tropical water
    float OceanCustomTexture;         // water texture over the body; 1 = classic GD3D11 amount
    E_WaterShoreFoam WaterShoreFoam;
    E_WaterShoreFoamStyle WaterShoreFoamStyle;
    // D3D12/Vulkan: wading and swimming characters ripple the water (WaterWakes.h, D3D12WaterRipples.h)
    bool WaterWakes;
    // All renderers: snow settles on open, up-facing ground while it snows and melts after (GothicAPI::GetSnowCover,
    // Shaders/include/SnowSurface.hlsl). Strength scales the cover the shaders see, 0..1 (SnowTracks::ShadedCover).
    bool GroundSnow;
    // Gothic 1 (and any build): the renderer shows snow wherever Gothic's weather is rain, falling flakes and, with
    // GroundSnow, settled cover. Gothic 1 has no snow weather of its own (GothicAPI::IsSnowingWeather).
    bool RainAsSnow;
    float GroundSnowStrength;
    // Test override, read from the ini only and never written: 0..1 forces that snow cover, negative = simulated.
    float GroundSnowDebugCover;
    // Test override, read from the ini only and never written: 1 colours the tessellated world by how each corner may
    // move (green free, blue crease, yellow material/UV boundary, red pinned open edge) with its base triangles outlined;
    // 2 draws the tessellated opaque world with GREATER_EQUAL instead of depth EQUAL against the prepass.
    int WorldTessDebug;
    // All renderers: how deep full snow is, in world units (cm): characters standing in it sink this far, and a footprint
    // presses down about as much (SnowTracks::ActorSink, SnowTrackMap::PrintDepth). 0 = flat snow, no sinking.
    float GroundSnowDepth;
    // Experimental: the ground snow as real geometry, a shell lifted up to SnowGeometryDepth world units (cm) over open
    // ground near the camera (D3D12SnowShell.h; D3D11SnowShell.h with the deferred renderer at feature level 11).
    // Characters then stand in it instead of sinking.
    bool SnowGeometry;
    float SnowGeometryDepth;
    // All renderers: characters leave footprints in the ground snow that fill in while it snows (SnowTracks.h,
    // SnowTrackMap.h). Needs GroundSnow; FL10 D3D11 has none (no compute).
    bool SnowFootprints;
    // All renderers: characters gather snow while they stand in the snowfall and get wet in the rain (D3D11: snow
    // only), keep it a while under a roof and lose it slowly (SnowTracks.h). Off: the per-frame dusting from the rain
    // map, as before.
    bool ActorSnow;
    // Gothic 2: footsteps in the ground snow crunch (SnowTracks::StepSound swaps the engine's ground sound; the WAVs
    // come from Data\GD3D11_Snow.vdf). Needs GroundSnow.
    bool SnowFootsteps;
    // Water materials or textures that are sea: '|'-separated, case-insensitive; X* prefix, *X suffix, *X* contains,
    // X exact. Zero-filled so the per-frame memcmp stays stable. Read at world load (IsOceanWaterMaterial).
    char OceanIdentifiers[256];
    // Plant vobs (visual or vob name, same syntax) that ride the water's vertex waves when resting on its surface.
    // Read when a vob is added (FloatingVobs.cpp).
    char FloatingPlantIdentifiers[128];
    E_AntiAliasingMode AntiAliasingMode;
    E_SmaaQuality SmaaQuality;
    E_SharpeningMode SharpeningMode;
    E_GraphicsPreset GraphicsPreset;
    // Which preset's shadow values are in effect. The graphics presets set it along the way; the
    // settings window uses it as the single shadow-quality knob (see ApplyShadowPreset).
    E_GraphicsPreset ShadowQuality;
    bool CompressedNormalsSupport;
    bool AllowSelfShadowingPointlights;
    // Which categories of point light are allowed to cast shadows from VOBs/NPCs (not just the world mesh),
    // as an OR of flags - on both backends (see D3D11PointLight::RenderStaticShadowPass/RenderFullCubemap/
    // GetCurrentShadowMode and D3D12PointShadows::SelectShadowedLights/Prepare). A light whose category bit
    // is unset here is restricted to world-mesh-only casters:
    //   - PLSC_STATIC_LIGHTS off (the default) keeps every IsStatic() light on the cheap world-only/
    //     PLS_STATIC_ONLY path Gothic's 10-30-per-room atmospheric fill lights would otherwise cost.
    //   - PLSC_PARTICLE_FX off (the default) protects PFX-driven lights (torches/campfires/spell effects):
    //     their vob-tree parent chain doesn't reliably resolve to a single origin item, so the usual
    //     self-shadow exclusion can't be trusted and a carried/attached PFX light could throw a large shadow
    //     off its own carrier. Enabling it accepts that risk for the extra shadow detail.
    //   - PLSC_DYNAMIC_LIGHTS covers every other point light (the common case) and is on by default.
    // A light matches at most one category - PFX takes precedence over Static when a light is both (see the
    // category-resolution comment at each use site).
    enum EPointlightShadowCasterFlags : int {
        PLSC_NONE = 0,
        PLSC_DYNAMIC_LIGHTS = 1 << 0,
        PLSC_STATIC_LIGHTS = 1 << 1,
        PLSC_PARTICLE_FX = 1 << 2,
    };
    int PointlightShadowCasterFlags;
    // D3D12/Vulkan point-shadow atlas sizes in cubes (D3D12PointShadows): how many lights keep a baked static cube,
    // and how many carry a moving-caster overlay. 0 = by GPU class (integrated, VRAM).
    int PointlightShadowStaticCubes;
    int PointlightShadowDynamicCubes;
    // Drop every zCVobLight with IsStatic() from the frame's point-light set. Gothic lights its rooms and caves
    // with 10-30 co-located "atmospheric" static fill lights that exist only to raise the ambient level; under
    // an HDR pipeline they stack into a badly over-bright interior. D3D12 backend only (see BuildFrameLightBuffer).
    bool DisableStaticPointlights;
    // Lights without a shadow map yet keep their full range (unshadowed, may bleed through walls) instead of
    // being range-clamped until their cube bakes. Trades wall bleed for no light pop-in. All backends.
    bool UnshadowedPointlightsBleed;
    // Static point lights beyond StaticLightNearRadius come from a load-time bake (per world vertex and static
    // VOB, occluded) instead of real lights, crossfaded over StaticLightFadeWidth. See StaticLightFarField.h.
    bool StaticLightFarField;
    float StaticLightNearRadius;
    float StaticLightFadeWidth;
    bool StaticLightBakedOnly;   // low-end: the bake at every distance, baked lights get no shadow cubes
    // Which lights are allowed to produce a specular highlight, as an OR of flags. Some players find specular
    // highlights visually distracting (torches/spell-light glints on every surface) and want them gone without
    // losing diffuse lighting entirely. Reuses the existing "isStatic -> Color.w=0" suppression D3D11/D3D12
    // already apply to atmospheric fill lights (see BuildFrameLightBuffer / D3D11TiledDeferredShading) - that
    // trick just becomes flag-driven instead of hardcoded, and the sun gets the same treatment via a new
    // SQ_SunSpecularEnabled / SunSpecularEnabled constant (see D3D11ShadowMap::Upload*Constants / D3D12ShadowMap::
    // UploadSamplingConstants). Both backends.
    enum ESpecularHighlights : int {
        SH_NONE = 0,
        SH_SUN = 1 << 0,
        SH_POINTLIGHTS = 1 << 1,
        SH_ATMOSPHERIC = 1 << 2,
    };
    int SpecularHighlightsFlags;

    /** Tri-state for the settings that follow the device's capabilities. FEATURE_AUTO takes whatever
        the backend reported; a forced value lets a player override a bad or unlucky driver report. */
    enum E_FeatureOverride : int {
        FEATURE_AUTO = -1,
        FEATURE_FORCE_OFF = 0,
        FEATURE_FORCE_ON = 1,
    };

    struct {
        struct {
            bool DepthMotionVectors;
            bool DisplayVelocity;
            // D3D12 only: overlays the octahedral normal G-buffer the depth prepass writes (the XeGTAO input).
            // D3D11 has no such buffer — it reconstructs normals from depth — so its renderer ignores this.
            bool DisplayNormals;
            // D3D12/Vulkan visibility buffer overlay: 0 off, 1 by draw, 2 by triangle, 3 by kind.
            int DisplayVisBuffer;
        } TAA;
        struct {
            bool LazyCascadeUpdate;
            float ExtendBack;
            float ExtendFront;
            float ExtendSide;
            float Lambda;
            float Bias;
            float ShadowDepthSlopeBias;
            // First shadow cascade allowed to draw the baked progressive-mesh LOD index buffer.
            // -1 = auto (D3D11: last cascade, but never below SHADOW_LOD_FIRST_CASCADE; D3D12:
            // SHADOW_LOD_FIRST_CASCADE). A value >= NumShadowCascades disables the LOD entirely.
            // Cascades below SHADOW_LOD_FIRST_CASCADE are biased tighter than the deviation an edge
            // collapse introduces, so they self-shadow the full-detail surface black - see WorldConverter.h.
            int FirstLodCascade;
            // Drop a VOB caster from a cascade when its bounding-box diagonal covers fewer than this many
            // texels OF THAT CASCADE. Scaled per cascade by D3D12ShadowMap::m_CascadeTexelWorld, so the near
            // cascade (fine texels) drops almost nothing and only the coarse far ones prune hard, where a
            // prop resolves to a pixel or two of shadow but still costs its full vertex + raster work.
            // 0 disables it entirely.
            float CasterMinTexels;
        } ShadowCascades;
        struct {
            bool CullVobs;
            bool CullBspSections;
        } Culling;
        // D3D12 RT shadow cost probes, not persisted ([Debug] RtShadowDebugFlags): 1 = opaque rays (no alpha test),
        // 2 = sun rays end at the sun distance, 4 = the filter blurs every tile, 8 = trace back-facing point lights
        int RtShadowDebugFlags;
        struct {
            // The three entries below are resolved from the device capabilities and the matching
            // *Override tri-state by ApplyDeviceCapabilities(); renderer code reads these, only the
            // overrides are persisted.
            bool EnableDriverExtensions;
            bool UseMDI;
            bool UseLayeredRendering;
            // D3D12/Vulkan: render-graph scratch textures placed in one aliased heap instead of committed.
            bool UseTransientAliasing;
            // Shader permutations tuned for GPUs that share system memory (cheaper shadow/sky-visibility
            // sampling, fewer registers). Feeds the IGPU_TUNING shader macro; changing it recompiles shaders.
            bool IntegratedGpuTuning;
            // D3D12/Vulkan: height fog evaluated at half resolution with a depth-aware upsample (HeightFog.hlsl).
            // Auto follows IntegratedGpuTuning.
            bool HalfResFog;
            // D3D12/Vulkan: SMAA's edge and blend-weight passes capped at the MEDIUM preset (D3D12PostFX.cpp
            // UseReducedSmaa). Auto follows IntegratedGpuTuning; SmaaQuality itself is not changed.
            bool ReducedSmaa;
            // D3D12/Vulkan: the bloom pyramid starts at quarter resolution (D3D12PostFX.cpp RenderBloom). Auto follows
            // IntegratedGpuTuning.
            bool QuarterResBloom;

            E_FeatureOverride IntegratedGpuTuningOverride;
            E_FeatureOverride HalfResFogOverride;
            E_FeatureOverride ReducedSmaaOverride;
            E_FeatureOverride QuarterResBloomOverride;
            E_FeatureOverride EnableDriverExtensionsOverride;
            E_FeatureOverride UseMDIOverride;
            E_FeatureOverride UseLayeredRenderingOverride;
            E_FeatureOverride UseTransientAliasingOverride;

            // EnableDriverExtensions can only be resolved once the device is up, but the init path has
            // to decide whether to even load NVAPI/AGS - so it asks the override instead.
            bool WantsDriverExtensions() const { return EnableDriverExtensionsOverride != FEATURE_FORCE_OFF; }

            bool UseWorldSectionBVH;
            bool UseShadowAtlas;
            bool UseScreenSpaceShadowMask;
            bool GenerateAONormalsFromDepth; // Forward+: build smooth normals from depth for SAO/ASSAO
            bool ForceFeatureLevel10;
        } FeatureSet;
        struct {
            // Draws a wireframe range-sphere at every active point light and opens an ImGui window with
            // stats + the raw shadow-cube faces (unwrapped as a cross) for whichever light is nearest the
            // camera. See ImGuiShim::RenderPointLightShadowDebugWindow.
            bool Enabled;
        } PointLightDebug;
        struct {
            bool ShowShoreField;   // paints the baked shoreline field over the water
        } WaterDebug;
    } DebugSettings;

    // TAA stores its accumulated weight in the history alpha, which R11G11B10 lacks. The integrated-GPU tuning
    // compresses the scene colour too (half the bytes in every post pass); the format is fixed at startup.
    // taaNeedsAlpha = false: D3D12 keeps its TAA history in its own RGBA16F pair, so TAA no longer blocks it there.
    bool GetUseCompressedBackBuffer( bool taaNeedsAlpha = true ) const {
        return ( CompressBackBuffer || DebugSettings.FeatureSet.IntegratedGpuTuning )
            && ( !taaNeedsAlpha || AntiAliasingMode != E_AntiAliasingMode::AA_TAA );
    }

    // FSR 2/3 and DLSS are temporal: they replace the TAA resolve and need AA_FSR. FSR 1 is spatial.
    static bool IsTemporalUpscaler( E_Upscaler upscaler ) {
        return upscaler == E_Upscaler::UPSCALER_FSR_2 || upscaler == E_Upscaler::UPSCALER_FSR_3 || upscaler == E_Upscaler::UPSCALER_DLSS;
    }

    bool GetIsTAAEnabled() const {
        return AntiAliasingMode == E_AntiAliasingMode::AA_TAA
            || AntiAliasingMode == E_AntiAliasingMode::AA_FSR;
    }

    // Specular scale (0/1) for a point light's Color.w, per SpecularHighlightsFlags. Static lights are Gothic's
    // "atmospheric" fill lights; everything else is a regular dynamic/static point light.
    float PointLightSpecularScale( bool isStatic ) const {
        const int flag = isStatic ? SH_ATMOSPHERIC : SH_POINTLIGHTS;
        return ( SpecularHighlightsFlags & flag ) ? 1.0f : 0.0f;
    }

    // Wet-ground reflection scale (0/1). Not tied to material highlights: real light sources always reflect in
    // rain; static fill lights still follow SH_ATMOSPHERIC so they don't reflect as phantom lamps.
    float PointLightWetReflectionScale( bool isStatic ) const {
        return ( !isStatic || ( SpecularHighlightsFlags & SH_ATMOSPHERIC ) ) ? 1.0f : 0.0f;
    }
};

/** Event rate over a SLIDING one-second window, as ten 100 ms buckets that PerSecond() sums - a tumbling
    window would read 0 for the whole time the events are happening and report them afterwards. The buckets
    advance inside both Note() and PerSecond(), so nothing needs a per-frame tick.

    MAIN THREAD ONLY - the bucket rotation is not synchronized. */
class RollingSecondCounter {
public:
    void Note( unsigned int n = 1 ) {
        Advance();
        m_Buckets[m_Head] += n;
        m_Total += n;
    }

    /** Events in the last second, including the bucket still being filled. */
    unsigned int PerSecond() {
        Advance();
        unsigned int sum = 0;
        for ( unsigned int b : m_Buckets ) sum += b;
        return sum;
    }

    /** Every event since startup. Unwindowed, so it separates "nothing is happening" from "the window
        already let it go". */
    unsigned long long Total() const { return m_Total; }

private:
    static const size_t NUM_BUCKETS = 10;
    static const long long BUCKET_MS = 100;   // NUM_BUCKETS * BUCKET_MS = the window length

    void Advance() {
        const auto now = std::chrono::steady_clock::now();
        const long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>( now - m_BucketStart ).count();
        if ( elapsed < BUCKET_MS ) return;

        const long long steps = elapsed / BUCKET_MS;
        if ( steps >= static_cast<long long>( NUM_BUCKETS ) ) {
            // Idle (or paused) for longer than the whole window - everything in it has expired.
            m_Buckets.fill( 0 );
            m_Head = 0;
            m_BucketStart = now;
            return;
        }
        // Keep the phase rather than restarting from `now`, so buckets stay on a fixed 100 ms grid.
        m_BucketStart += std::chrono::milliseconds( BUCKET_MS * steps );
        for ( long long i = 0; i < steps; ++i ) {
            m_Head = ( m_Head + 1 ) % NUM_BUCKETS;
            m_Buckets[m_Head] = 0;
        }
    }

    std::chrono::steady_clock::time_point m_BucketStart = std::chrono::steady_clock::now();
    std::array<unsigned int, NUM_BUCKETS> m_Buckets = {};
    size_t m_Head = 0;
    unsigned long long m_Total = 0;
};

/** Why a cached static point-light cube had to be thrown away and re-rendered. One counter per cause, so
    the ImGui overlay can name what is costing the frames instead of only reporting that something is.
    Shared by both backends - the causes live in PointLightSlotSelector, which both drive. */
enum EPointLightRebakeCause {
    PLR_VOB_ADDED,      // a caster appeared, or moved into a baked light's range
    PLR_VOB_REMOVED,    // a caster the bake covered was destroyed, or started moving
    PLR_SLOT_TAKEN,     // the slot changed hands - a nearer light evicted the owner
    PLR_SLOT_AGED,      // the owner left the deactivation dome, so its slots went back to the pool
    PLR_LIGHT_MOVED,    // the cube's origin moved
    PLR_RANGE_CHANGED,  // the cube's range changed - see D3D11PointLight::UpdateShadowRange
    PLR_MODE_CHANGED,   // the global point-light shadow mode changed under this light
    PLR_ASIDE_BUFFER,   // legacy composited path: the aside cube was re-allocated or given back
    PLR_NO_CACHE,       // PLS_FULL drops the bake every frame by design - not a fault
    PLR_BUDGET_DEFER,   // a wanted re-bake was postponed by the per-frame light budget
    PLR_TEXTURES_LOADED,   // the last bake left casters out whose textures were not resident; now they are
    PLR_NUM_CAUSES
};

inline const char* PointLightRebakeCauseName( EPointLightRebakeCause c ) {
    switch ( c ) {
    case PLR_VOB_ADDED:     return "Caster added/moved in";
    case PLR_VOB_REMOVED:   return "Baked caster removed";
    case PLR_SLOT_TAKEN:    return "Slot changed hands";
    case PLR_SLOT_AGED:     return "Owner left the dome";
    case PLR_LIGHT_MOVED:   return "Light moved";
    case PLR_RANGE_CHANGED: return "Light range changed";
    case PLR_MODE_CHANGED:  return "Shadow mode changed";
    case PLR_ASIDE_BUFFER:  return "Aside cube re-allocated";
    case PLR_NO_CACHE:      return "PLS_FULL (no caching)";
    case PLR_BUDGET_DEFER:  return "Deferred by budget";
    case PLR_TEXTURES_LOADED: return "Missing textures loaded";
    default:                return "?";
    }
}

struct GothicRendererInfo {
    GothicRendererInfo() {
        VOBVerticesDataSize = 0;
        SkeletalVerticesDataSize = 0;
        Reset();
    }

    void Reset() {
        FrameDrawnTriangles = 0;
        FrameDrawnVobs = 0;
        FPS = 0;
        FrameVobUpdates = 0;
        FrameNumSectionsDrawn = 0;

        FarPlane = 0;
        NearPlane = 0;
        FrameDrawnLights = 0;
        WorldMeshDrawCalls = 0;
        PointLightStaticRendersWanted = 0;
        PointLightRendersGranted = 0;
        FramePipelineStates = 0;

        StateChanges = 0;
        memset( StateChangesByState, 0, sizeof( StateChangesByState ) );
        RenderStage = STAGE_DRAW_UNKNOWN;
    }

    enum EStateChange {
        SC_TX,
        SC_GS,
        SC_RTVDSV,
        SC_DS,
        SC_HS,
        SC_PS,
        SC_IL,
        SC_VS,
        SC_IB,
        SC_VB,
        SC_RS,
        SC_CB,
        SC_DSS,
        SC_SMPL,
        SC_BS,
        SC_NUM_STATES // Total number of states we have
    };

    unsigned int StateChanges;
    unsigned int StateChangesByState[SC_NUM_STATES];
    unsigned int FramePipelineStates;

    int FrameDrawnTriangles;
    int FrameDrawnVobs;
    int FrameVobUpdates;
    int FrameNumSectionsDrawn;
    int FPS;
    float FarPlane;
    float NearPlane;
    int FrameDrawnLights;
    int WorldMeshDrawCalls;

    // Lights asking for shadow work this frame (a static bake, an overlay refresh or both) and how many of
    // them the per-frame budget actually served. Per-frame, unlike the rolling counters below: they say how
    // often bakes are being invalidated, these say how deep the backlog is right now.
    unsigned int PointLightStaticRendersWanted;
    unsigned int PointLightRendersGranted;

    // Cached static point-light shadows dropped per second, split by cause (see EPointLightRebakeCause).
    // Own their own window, so they are not reset per frame. A steady non-zero rate means cubes are being
    // re-baked continuously instead of cached; the breakdown says which of the causes is doing it.
    RollingSecondCounter PointLightStaticInvalidations[PLR_NUM_CAUSES];

    void NotePointLightRebake( EPointLightRebakeCause cause ) {
        PointLightStaticInvalidations[cause].Note();
    }

    /** Everything except PLR_BUDGET_DEFER, which postpones a re-bake rather than causing one. */
    unsigned int PointLightRebakesPerSecond() {
        unsigned int sum = 0;
        for ( int c = 0; c < PLR_NUM_CAUSES; ++c )
            if ( c != PLR_BUDGET_DEFER ) sum += PointLightStaticInvalidations[c].PerSecond();
        return sum;
    }
    unsigned long long PointLightRebakesTotal() const {
        unsigned long long sum = 0;
        for ( int c = 0; c < PLR_NUM_CAUSES; ++c )
            if ( c != PLR_BUDGET_DEFER ) sum += PointLightStaticInvalidations[c].Total();
        return sum;
    }

    // Point-light shadow-cube slot occupancy per tier, as of the last frame's selection. `Starved` counts
    // lights that wanted a cube and could not be given one because their tier was full at comparable
    // distance - which is what separates "the tier is too small" from "slot assignment is broken".
    unsigned int PointLightSlotsUsed = 0;
    unsigned int PointLightSlotsMax = 0;
    unsigned int PointLightStaticSlotsUsed = 0;
    unsigned int PointLightStaticSlotsMax = 0;
    unsigned int PointLightSlotsStarved = 0;
    // Visible point lights that did not fit in the per-frame light buffer (kMaxFrameLights). Not shaded at
    // all rather than merely unshadowed, though it looks the same in game.
    unsigned int PointLightsDropped = 0;
    // Ray-traced point shadows (D3D12): shadow slots per pixel, read back a few frames late.
    bool RtPointShadowStatsValid = false;
    unsigned int RtPointShadowSlotCap = 0;
    unsigned int RtPointShadowMostSlots = 0;       // most slots any pixel's light cluster wanted
    unsigned int RtPointShadowOverflowPixels = 0;  // pixels that wanted more than the cap
    unsigned int RtPointShadowPixels = 0;          // pixels with at least one ray-traced light

    unsigned int VOBVerticesDataSize;
    // Skeletal meshes can be extracted (and their SkeletalMeshInfo destroyed) from background
    // worker threads (see GothicAPI::LoadzCModelData), so this counter needs to be atomic.
    std::atomic<unsigned int> SkeletalVerticesDataSize;
    RenderStage RenderStage;
    
    bool IsRenderStageDx11() const {
        return RenderStage > _STAGE_DRAW_DX11_START && RenderStage < _STAGE_DRAW_DX11_END;
    }
};

/** This handles more device specific settings */
struct GothicRendererState {
    GothicRendererState() {
        DepthState.SetDefault();
        BlendState.SetDefault();
        RasterizerState.SetDefault();
        GraphicsState.SetDefault();
        SamplerState.SetDefault();
        TransformState.SetDefault();
        RendererSettings.SetDefault();

        DepthState.SetDirty();
        BlendState.SetDirty();
        RasterizerState.SetDirty();
        SamplerState.SetDirty();
    }

    GothicDepthBufferStateInfo DepthState;

    GothicBlendStateInfo BlendState;

    GothicRasterizerStateInfo RasterizerState;

    GothicSamplerStateInfo SamplerState;

    GothicGraphicsState GraphicsState;
    GothicTransformInfo TransformState;
    GothicRendererSettings RendererSettings;
    GothicRendererInfo RendererInfo;
};
#pragma warning( pop )
