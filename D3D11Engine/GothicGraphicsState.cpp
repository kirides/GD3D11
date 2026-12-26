#include "GothicGraphicsState.h"
#include "GothicStateCache.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "GSky.h"
#include "D3D11ShadowMap.h"
#include "BaseGraphicsEngine.h"
#include "RHI/GpuDebug.h"
#include <vector>

static void ApplyFeatureLevel10Downgrades( GothicRendererSettings& s ) {
    // one 4k texture, 1/2 2k textures max.
    s.NumShadowCascades = std::min( s.NumShadowCascades, MAX_CSM_CASCADES );

    if ( s.NumShadowCascades >= 2 ) {
        s.DebugSettings.ShadowCascades.Lambda = D3D11ShadowMap::lambdaBiasTable[s.NumShadowCascades].lambda;
        s.DebugSettings.ShadowCascades.Bias = D3D11ShadowMap::lambdaBiasTable[s.NumShadowCascades].bias;
    }
}

// The shadow half of a graphics preset, split out so the settings window can offer a single shadow
// quality knob without duplicating the numbers.
static void ApplyShadowPresets( GothicRendererSettings& s, GothicRendererSettings::E_GraphicsPreset preset ) {
    s.DebugSettings.FeatureSet.UseShadowAtlas = false; // default atlas to OFF. only use if FL_10 is required. 

    switch ( preset ) {
    case GothicRendererSettings::GRAPHICS_VERY_LOW:
    case GothicRendererSettings::GRAPHICS_LOW:
        s.WorldShadowRangeScale = 1.0f;
        s.NumShadowCascades = 2;
        s.ShadowMapSize = preset == GothicRendererSettings::GRAPHICS_VERY_LOW ? 512 : 1024;
        s.ShadowFrustumCullingMode = GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_AGGRESSIVE;
        s.ShadowSoftness = 2.00f;
        s.SmoothShadowCameraUpdate = true;
        s.SmoothShadowFrequency = 500;
        s.ShadowFilterMode = GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_SIMPLE;
        break;
    case GothicRendererSettings::GRAPHICS_MEDIUM:
        s.WorldShadowRangeScale = 1.0f;
        s.NumShadowCascades = 3;
        s.ShadowMapSize = 2048;
        s.ShadowFrustumCullingMode = GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_CONSERVATIVE;
        s.ShadowSoftness = 2.00f;
        s.SmoothShadowCameraUpdate = true;
        s.SmoothShadowFrequency = 1000;
        s.ShadowFilterMode = GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_SIMPLE;
        break;
    case GothicRendererSettings::GRAPHICS_HIGH:
        s.WorldShadowRangeScale = 1.0f;
        s.NumShadowCascades = 3;
        s.ShadowMapSize = 4096;
        s.ShadowFrustumCullingMode = GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_CONSERVATIVE;
        s.ShadowSoftness = 2.00f;
        s.SmoothShadowCameraUpdate = false;
        s.SmoothShadowFrequency = 1000;
        s.ShadowFilterMode = GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_SIMPLE;
        break;
    case GothicRendererSettings::GRAPHICS_VERY_HIGH:
        s.WorldShadowRangeScale = 1.0f;
        s.NumShadowCascades = 4;
        s.ShadowMapSize = 4096;
        s.ShadowFrustumCullingMode = GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_CONSERVATIVE;
        s.ShadowSoftness = 1.0f;
        s.SmoothShadowCameraUpdate = false;
        s.SmoothShadowFrequency = 1000;
        s.ShadowFilterMode = GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_PCSS;
        break;
    default:
        return;
    }
    s.ShadowQuality = preset;
}

static void ApplyGraphicsPresets( GothicRendererSettings& s ) {
    const auto preset = s.GraphicsPreset;
    if ( preset == GothicRendererSettings::E_GraphicsPreset::GRAPHICS_CUSTOM ) {
        return;
    }

    switch ( preset ) {
    case GothicRendererSettings::GRAPHICS_VERY_LOW:
    case GothicRendererSettings::GRAPHICS_LOW:
    {
        s.ChangeWindowPreset = WINDOW_MODE_FULLSCREEN_BORDERLESS;

        s.CompressBackBuffer = true;
        ApplyShadowPresets( s, preset );

        s.EnableDynamicLighting = false;
        s.EnablePointlightShadows = GothicRendererSettings::EPointLightShadowMode::PLS_DISABLED;
        s.PointlightShadowQuality = GothicRendererSettings::E_PointlightShadowQuality::PLSQ_LOW;

        s.AoMode = AOMode::AO_NONE;

        s.textureMaxSize = static_cast<int>(GothicRendererSettings::TX_QUALITY::Medium);
        s.AnisotropicFiltering = 4;

        s.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_NONE;
        s.SectionDrawRadius = 2;
        s.VisualFXDrawRadius = 5'000;
        s.OutdoorVobDrawRadius = 30'000;
        s.OutdoorSmallVobDrawRadius = 10'000;
        s.IndoorVobDrawRadius = 10'000;

        s.WindQuality = GothicRendererSettings::EWindQuality::WIND_QUALITY_NONE;
        s.HeroAffectsObjects = 0;
        s.SoftAlphaEdges = false;

        s.EnableGodRays = false;
    }
    break;
    case GothicRendererSettings::GRAPHICS_MEDIUM:
    {
        s.ChangeWindowPreset = WINDOW_MODE_FULLSCREEN_BORDERLESS;

        s.CompressBackBuffer = true;
        ApplyShadowPresets( s, preset );

        s.EnableDynamicLighting = true;
        s.EnablePointlightShadows = GothicRendererSettings::EPointLightShadowMode::PLS_STATIC_ONLY;
        s.PointlightShadowQuality = GothicRendererSettings::E_PointlightShadowQuality::PLSQ_MEDIUM;

        s.AoMode = AOMode::AO_ASSAO;
        s.ApplyAssaoPreset( 0 );

        s.textureMaxSize = static_cast<int>(GothicRendererSettings::TX_QUALITY::Medium);
        s.AnisotropicFiltering = 8;

        s.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_SMAA;
        s.SectionDrawRadius = 4;
        s.VisualFXDrawRadius = 6'000;
        s.OutdoorVobDrawRadius = 30'000;
        s.OutdoorSmallVobDrawRadius = 15'000;
        s.IndoorVobDrawRadius = 15'000;

        s.WindQuality = GothicRendererSettings::EWindQuality::WIND_QUALITY_NONE;
        s.HeroAffectsObjects = 1;
        s.SoftAlphaEdges = false;

        s.EnableGodRays = true;
    }
    break;
    case GothicRendererSettings::GRAPHICS_HIGH:
    {
        s.ChangeWindowPreset = WINDOW_MODE_FULLSCREEN_BORDERLESS;

        s.CompressBackBuffer = false;
        ApplyShadowPresets( s, preset );

        s.EnableDynamicLighting = true;
        s.EnablePointlightShadows = GothicRendererSettings::EPointLightShadowMode::PLS_UPDATE_DYNAMIC;
        s.PointlightShadowQuality = GothicRendererSettings::E_PointlightShadowQuality::PLSQ_HIGH;

        s.AoMode = AOMode::AO_ASSAO;
        s.ApplyAssaoPreset( 1 );

        s.textureMaxSize = static_cast<int>(GothicRendererSettings::TX_QUALITY::High);
        s.AnisotropicFiltering = 16;

        s.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_SMAA;
        s.SectionDrawRadius = 4;
        s.VisualFXDrawRadius = 8'000;
        s.OutdoorVobDrawRadius = 40'000;
        s.OutdoorSmallVobDrawRadius = 25'000;
        s.IndoorVobDrawRadius = 20'000;

        s.WindQuality = GothicRendererSettings::EWindQuality::WIND_QUALITY_ADVANCED;
        s.HeroAffectsObjects = 1;
        s.SoftAlphaEdges = true;

        s.EnableGodRays = true;
    }
    break;
    case GothicRendererSettings::GRAPHICS_VERY_HIGH:
    {
        s.ChangeWindowPreset = WINDOW_MODE_FULLSCREEN_BORDERLESS;

        s.CompressBackBuffer = false;
        ApplyShadowPresets( s, preset );

        s.EnableDynamicLighting = true;
        s.EnablePointlightShadows = GothicRendererSettings::EPointLightShadowMode::PLS_UPDATE_DYNAMIC;
        s.PointlightShadowQuality = GothicRendererSettings::E_PointlightShadowQuality::PLSQ_HIGH;

        s.AoMode = AOMode::AO_ASSAO;
        s.ApplyAssaoPreset( 1 );

        s.textureMaxSize = static_cast<int>(GothicRendererSettings::TX_QUALITY::VeryHigh);
        s.AnisotropicFiltering = 16;

        s.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_SMAA;
        s.SectionDrawRadius = 5;
        s.VisualFXDrawRadius = 10'000;
        s.OutdoorVobDrawRadius = 40'000;
        s.OutdoorSmallVobDrawRadius = 25'000;
        s.IndoorVobDrawRadius = 20'000;

        s.WindQuality = GothicRendererSettings::EWindQuality::WIND_QUALITY_ADVANCED;
        s.HeroAffectsObjects = 1;
        s.SoftAlphaEdges = true;

        s.EnableGodRays = true;
    }
    break;
    default:
        return;
    }

    if ( FeatureLevel10Compatibility ) {
        s.ApplyFeatureLevel10Downgrades();
    }
    // SetDefault() also runs on temporary objects that only supply default values; those must not reload anything.
    if ( !Engine::GAPI || &s != &Engine::GAPI->GetRendererState().RendererSettings ) return;
    Engine::GAPI->UpdateTextureMaxSize();
    if ( Engine::GraphicsEngine ) Engine::GraphicsEngine->ReloadShaders();
    Engine::GAPI->UpdateCompressBackBuffer();
}

void GothicRendererSettings::ApplyDeviceCapabilities( const GraphicsDeviceCapabilities& caps )
{
    auto resolve = []( E_FeatureOverride ov, bool supported ) {
        return ov == FEATURE_AUTO ? supported : ov == FEATURE_FORCE_ON;
    };

    auto& fs = DebugSettings.FeatureSet;
    fs.EnableDriverExtensions = resolve( fs.EnableDriverExtensionsOverride, caps.DriverExtensions );
    fs.UseMDI = resolve( fs.UseMDIOverride, caps.MultiDrawIndirect );
    fs.UseLayeredRendering = resolve( fs.UseLayeredRenderingOverride, caps.LayeredRendering );
    fs.UseTransientAliasing = resolve( fs.UseTransientAliasingOverride, caps.TransientAliasing );
    fs.IntegratedGpuTuning = resolve( fs.IntegratedGpuTuningOverride, caps.IntegratedGpu );
    // Integrated-GPU follow-ups: Auto follows the tuning above, not the device directly.
    fs.HalfResFog = resolve( fs.HalfResFogOverride, fs.IntegratedGpuTuning );
    fs.ReducedSmaa = resolve( fs.ReducedSmaaOverride, fs.IntegratedGpuTuning );
    fs.QuarterResBloom = resolve( fs.QuarterResBloomOverride, fs.IntegratedGpuTuning );
}

// ResetDebugSettings() zeroes the capability bools and the FL10 cascade Lambda/Bias; restore both.
static void ApplyLiveDeviceState( GothicRendererSettings& s )
{
    if ( Engine::GraphicsEngine ) {
        s.ApplyDeviceCapabilities( Engine::GraphicsEngine->GetDeviceCapabilities() );
    }
    if ( FeatureLevel10Compatibility ) {
        s.ApplyFeatureLevel10Downgrades();
    }
}

void GothicRendererSettings::ResetToDeviceDefaults()
{
    const E_GraphicsAPI requestedApi = GraphicsAPI;
    SetDefault();
    if ( GSky* sky = Engine::GAPI ? Engine::GAPI->GetSky() : nullptr ) sky->ResetSavedSettings();
    GraphicsAPI = requestedApi;
    if ( Engine::IsModernBackend() ) {
        ApplyDx12Defaults();
    }
    ApplyLiveDeviceState( *this );
    if ( Engine::GraphicsEngine ) {
        MigrateSettings( Engine::GraphicsEngine->GetDeviceCapabilities(), Engine::IsModernBackend() );
    }
}

namespace {
    struct IniChange { const char* section; const char* key; int value; };   // as SaveMenuSettings writes them
    using IniChanges = std::vector<IniChange>;

    struct SettingsMigration {
        int version;
        bool modernOnly; // D3D12/Vulkan only: on D3D11 the run stops before it, so it still runs after a switch
        const char* name;
        void ( *apply )( GothicRendererSettings& s, const GraphicsDeviceCapabilities& caps, IniChanges& changed );
    };

    // Append only; never renumber or reorder. Each ini runs every step above its SettingsVersion once.
    const SettingsMigration kSettingsMigrations[] = {
        // 680M at 1080p: the 2048 shadow map costs ~0.3 ms more than 512, fog zone volumes 0.6-0.8 ms.
        // Only values still at the shipping default move.
        { 1, true, "integrated GPU defaults", []( GothicRendererSettings& s, const GraphicsDeviceCapabilities&, IniChanges& changed ) {
            if ( !s.DebugSettings.FeatureSet.IntegratedGpuTuning ) return;
            GothicRendererSettings shipped{};
            shipped.SetDefault();
            if ( s.ShadowMapSize == shipped.ShadowMapSize ) {
                s.ShadowMapSize = 512;
                changed.push_back( { "Shadows", "ShadowMapSize", 512 } );
            }
            if ( s.EnableFogZoneVolumes == shipped.EnableFogZoneVolumes && s.EnableFogZoneVolumes ) {
                s.EnableFogZoneVolumes = false;
                changed.push_back( { "General", "EnableFogZoneVolumes", 0 } );
            }
        } },
        // Threaded shadow culling crashes D3D12/Vulkan on NVIDIA. A saved 1 is the modern default, so it moves too.
        { 2, true, "NVIDIA defaults", []( GothicRendererSettings& s, const GraphicsDeviceCapabilities& caps, IniChanges& changed ) {
            if ( caps.VendorId != 0x10DE || !s.ThreadedShadowCulling ) return;
            s.ThreadedShadowCulling = false;
            changed.push_back( { "Debug", "ThreadedShadowCulling", 0 } );
        } },
        // The soft foliage edge pass costs 2.8 ms in a forest on the 680M. A saved 1 is the shipping default, so it moves too.
        { 3, true, "integrated GPU soft foliage edges", []( GothicRendererSettings& s, const GraphicsDeviceCapabilities&, IniChanges& changed ) {
            if ( !s.DebugSettings.FeatureSet.IntegratedGpuTuning || !s.SoftAlphaEdges ) return;
            s.SoftAlphaEdges = false;
            changed.push_back( { "Display", "SoftAlphaEdges", 0 } );
        } },
        // Video memory is shared with the CPU: keep large texture packs from filling it. Vanilla scenes stay below 150 MB.
        { 4, true, "integrated GPU texture streaming limit", []( GothicRendererSettings& s, const GraphicsDeviceCapabilities&, IniChanges& changed ) {
            GothicRendererSettings shipped{};
            shipped.SetDefault();
            if ( !s.DebugSettings.FeatureSet.IntegratedGpuTuning || s.TextureStreamingBudgetMB != shipped.TextureStreamingBudgetMB ) return;
            s.TextureStreamingBudgetMB = 256;
            changed.push_back( { "Debug", "TextureStreamingBudgetMB", 256 } );
        } },
        // Saves shared memory. A saved 0 may be the old default or a choice, so it moves once; a 0 set after this step stays.
        { 5, true, "integrated GPU texture streaming", []( GothicRendererSettings& s, const GraphicsDeviceCapabilities&, IniChanges& changed ) {
            if ( !s.DebugSettings.FeatureSet.IntegratedGpuTuning || s.TextureStreaming ) return;
            s.TextureStreaming = true;
            changed.push_back( { "Debug", "TextureStreaming", 1 } );
        } },
    };
}

void GothicRendererSettings::MigrateSettings( const GraphicsDeviceCapabilities& caps, bool modernBackend, const char* iniFile )
{
    // -GPUNOIGPUDEFAULTS: A/B baseline with the ini exactly as written.
    if ( GpuDebug::CommandLineHas( "-GPUNOIGPUDEFAULTS" ) ) return;
    const int startVersion = SettingsVersion;
    IniChanges all;
    for ( const SettingsMigration& m : kSettingsMigrations ) {
        if ( m.version <= SettingsVersion ) continue;
        if ( m.modernOnly && !modernBackend ) break;
        IniChanges changed;
        m.apply( *this, caps, changed );
        SettingsVersion = m.version;
        for ( const IniChange& c : changed ) Logging::Inf( "Settings migration {} ({}): {}={}.", m.version, m.name, c.key, c.value );
        all.insert( all.end(), changed.begin(), changed.end() );
    }
    if ( !iniFile || SettingsVersion == startVersion ) return;

    // Without this the steps run again at the next start, over values set by hand since; so the version is written even if
    // nothing changed. Only the migrated keys: the other live settings may come from the command line.
    all.push_back( { "General", "SettingsVersion", SettingsVersion } );
    char dir[MAX_PATH];
    const std::string ini = std::string( dir, GetCurrentDirectoryA( MAX_PATH, dir ) ) + "\\" + iniFile;
    bool ok = true;
    for ( const IniChange& c : all ) ok &= WritePrivateProfileStringA( c.section, c.key, std::to_string( c.value ).c_str(), ini.c_str() ) != FALSE;
    if ( !ok ) Logging::Wrn( "Settings migration: could not write {}", ini );
}

void GothicRendererSettings::ResetDebugSettingsToDeviceDefaults()
{
    ResetDebugSettings();
    ApplyLiveDeviceState( *this );
}

void GothicRendererSettings::ApplyGraphicsPreset()
{
    ::ApplyGraphicsPresets( *this );
}

void GothicRendererSettings::ApplyShadowPreset()
{
    ::ApplyShadowPresets( *this, ShadowQuality );
    if ( FeatureLevel10Compatibility ) {
        ApplyFeatureLevel10Downgrades();
    }
}

void GothicRendererSettings::ApplyFeatureLevel10Downgrades()
{
    ::ApplyFeatureLevel10Downgrades( *this );
}

namespace GothicStateCache {
    std::unordered_map<GothicDepthBufferStateInfo, BaseDepthBufferState*, GothicPipelineKeyHasher> s_DepthBufferMap;
    std::unordered_map<GothicBlendStateInfo, BaseBlendStateInfo*, GothicPipelineKeyHasher> s_BlendStateMap;
    std::unordered_map<GothicRasterizerStateInfo, BaseRasterizerStateInfo*, GothicPipelineKeyHasher> s_RasterizerStateMap;
}

void GothicDepthBufferStateInfo::DeleteCachedObjects() {
    for ( const auto& [k, state] : GothicStateCache::s_DepthBufferMap ) {
        delete state;
    }
    GothicStateCache::s_DepthBufferMap.clear();
}

void GothicBlendStateInfo::DeleteCachedObjects() {
    for ( const auto& [k, state] : GothicStateCache::s_BlendStateMap ) {
        delete state;
    }
    GothicStateCache::s_BlendStateMap.clear();
}

void GothicRasterizerStateInfo::DeleteCachedObjects() {
    for ( const auto& [k, state] : GothicStateCache::s_RasterizerStateMap ) {
        delete state;
    }
    GothicStateCache::s_RasterizerStateMap.clear();
}
