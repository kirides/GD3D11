#include "GdxSettings.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "GothicGraphicsState.h"
#include "BaseGraphicsEngine.h"
#include "D3D11ShadowMap.h"
#include "ImGuiSettingsWindow.h"
#include "WorldObjects.h"
#include "Logging.h"
#include "zCParser.h"
#include "zSTRING.h"

#include <atomic>
#include <charconv>
#include <cmath>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using Type = GdxSettingsValueType;
using Result = GdxSettingsResult;
using Acc = GdxSettingsAccessor;

// ---------------------------------------------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------------------------------------------

Acc MakeInt( Acc a, Acc::GetIntFn get, Acc::SetIntFn set ) {
    a.type = Type::Int; a.getInt = get; a.setInt = set;
    return a;
}
Acc MakeFloat( Acc a, Acc::GetFloatFn get, Acc::SetFloatFn set ) {
    a.type = Type::Float; a.getFloat = get; a.setFloat = set;
    return a;
}
Acc MakeString( Acc a, Acc::GetStringFn get, Acc::SetStringFn set, uint32_t maxLength ) {
    a.type = Type::String; a.getString = get; a.setString = set; a.maxLength = maxLength;
    return a;
}

void ApplyCaps( GothicRendererState& s ) {
    if ( Engine::GraphicsEngine ) {
        s.RendererSettings.ApplyDeviceCapabilities( Engine::GraphicsEngine->GetDeviceCapabilities() );
    }
}

template <class T>
T SnapPow2( T v ) { return static_cast<T>( std::bit_floor( static_cast<unsigned>( std::max<T>( v, 1 ) ) ) ); }

bool IsWorldInfoValid() {
    const WorldInfo* wi = Engine::GAPI ? Engine::GAPI->GetLoadedWorldInfo() : nullptr;
    return wi && !wi->WorldName.empty();
}

// Keys are the member paths of GothicRendererSettings, stringized.
#define GDX_KEY( k ) Acc( k, CIStringID( k ) )
#define GDX_SETTING_T( m ) std::remove_reference_t<decltype( s.RendererSettings.m )>

#define GDX_BOOL_K( k, m ) r.Add( MakeInt( GDX_KEY( k ), \
    []( const GothicRendererState& s ) -> int32_t { return s.RendererSettings.m ? 1 : 0; }, \
    []( GothicRendererState& s, int32_t v ) { s.RendererSettings.m = v != 0; } ) )
#define GDX_INT_K( k, m ) r.Add( MakeInt( GDX_KEY( k ), \
    []( const GothicRendererState& s ) -> int32_t { return static_cast<int32_t>( s.RendererSettings.m ); }, \
    []( GothicRendererState& s, int32_t v ) { s.RendererSettings.m = static_cast<GDX_SETTING_T( m )>( v ); } ) )
#define GDX_FLOAT_K( k, m ) r.Add( MakeFloat( GDX_KEY( k ), \
    []( const GothicRendererState& s ) -> float { return s.RendererSettings.m; }, \
    []( GothicRendererState& s, float v ) { s.RendererSettings.m = v; } ) )

#define GDX_BOOL( m ) GDX_BOOL_K( #m, m )
#define GDX_INT( m ) GDX_INT_K( #m, m )
#define GDX_ENUM( m, lo, hi ) GDX_INT_K( #m, m ).Values( lo, hi )
#define GDX_FLOAT( m ) GDX_FLOAT_K( #m, m )
#define GDX_FLOAT3( m ) GDX_FLOAT_K( #m ".x", m.x ); GDX_FLOAT_K( #m ".y", m.y ); GDX_FLOAT_K( #m ".z", m.z )
#define GDX_FLOAT3_RANGE( m, lo, hi ) GDX_FLOAT_K( #m ".x", m.x ).Range( lo, hi ); \
    GDX_FLOAT_K( #m ".y", m.y ).Range( lo, hi ); GDX_FLOAT_K( #m ".z", m.z ).Range( lo, hi )
#define GDX_CHARS( m ) r.Add( MakeString( GDX_KEY( #m ), \
    []( const GothicRendererState& s ) { return std::string_view( s.RendererSettings.m, strnlen( s.RendererSettings.m, sizeof( s.RendererSettings.m ) ) ); }, \
    []( GothicRendererState& s, std::string_view v ) { GothicRendererSettings::SetIdentifierList( s.RendererSettings.m, v ); }, \
    static_cast<uint32_t>( sizeof( GothicRendererSettings::m ) - 1 ) ) )
#define GDX_OVERRIDE( m ) GDX_ENUM( m, GothicRendererSettings::FEATURE_AUTO, GothicRendererSettings::FEATURE_FORCE_ON ).OnWrite( ApplyCaps )

class Registry {
public:
    Registry() {
        m_accessors.reserve( 512 );
        RegisterAll( *this );
        m_index.reserve( m_accessors.size() );
        for ( uint32_t i = 0; i < m_accessors.size(); ++i ) {
            auto [it, inserted] = m_index.emplace( m_accessors[i].keyId, i );
            if ( !inserted ) {
                Logging::Err( "GdxSettings: key '{}' collides with '{}'", m_accessors[i].key, m_accessors[it->second].key );
            }
        }
    }

    Acc& Add( const Acc& a ) { return m_accessors.emplace_back( a ); }

    uint32_t Find( std::string_view key ) const {
        auto it = m_index.find( CIStringID::make( key ) );
        if ( it == m_index.end() ) return GDX_SETTINGS_INVALID_INDEX;
        // The hash alone could match an unknown key; confirm the name.
        const char* name = m_accessors[it->second].key;
        if ( strlen( name ) != key.size() || _strnicmp( name, key.data(), key.size() ) != 0 ) return GDX_SETTINGS_INVALID_INDEX;
        return it->second;
    }

    const Acc* Get( uint32_t index ) const { return index < m_accessors.size() ? &m_accessors[index] : nullptr; }
    uint32_t Count() const { return static_cast<uint32_t>( m_accessors.size() ); }

private:
    static void RegisterAll( Registry& r );

    std::vector<Acc> m_accessors;
    std::unordered_map<CIStringID, uint32_t> m_index;
};

void Registry::RegisterAll( Registry& r ) {
    using RS = GothicRendererSettings;
    constexpr auto LS = ShaderCategory::LightsAndShadows;

    // Runtime info, read only
    r.Add( MakeInt( GDX_KEY( "GraphicsBackend" ),
        []( const GothicRendererState& ) -> int32_t { return Engine::IsVulkanBackend ? RS::GRAPHICS_API_VULKAN : Engine::IsD3D12Backend ? RS::GRAPHICS_API_D3D12 : RS::GRAPHICS_API_D3D11; },
        nullptr ) ).ReadOnly();
    r.Add( MakeFloat( GDX_KEY( "World.HighestVertex" ),
        []( const GothicRendererState& ) { return Engine::GAPI->GetLoadedWorldInfo()->HighestVertex; }, nullptr ) ).ReadOnly().RequiresWorld();
    r.Add( MakeFloat( GDX_KEY( "World.LowestVertex" ),
        []( const GothicRendererState& ) { return Engine::GAPI->GetLoadedWorldInfo()->LowestVertex; }, nullptr ) ).ReadOnly().RequiresWorld();
    r.Add( MakeFloat( GDX_KEY( "World.MidPoint.x" ),
        []( const GothicRendererState& ) { return Engine::GAPI->GetLoadedWorldInfo()->MidPoint.x; }, nullptr ) ).ReadOnly().RequiresWorld();
    r.Add( MakeFloat( GDX_KEY( "World.MidPoint.y" ),
        []( const GothicRendererState& ) { return Engine::GAPI->GetLoadedWorldInfo()->MidPoint.y; }, nullptr ) ).ReadOnly().RequiresWorld();
    GDX_INT( LoadedResolution.x ).ReadOnly();
    GDX_INT( LoadedResolution.y ).ReadOnly();

    // Presets
    GDX_ENUM( GraphicsPreset, RS::GRAPHICS_CUSTOM, RS::GRAPHICS_ULTRA ).KeepsPreset()
        .OnWrite( []( GothicRendererState& s ) { s.RendererSettings.ApplyGraphicsPreset(); } )
        .Reload( ShaderCategory::All ).RefreshTextures();
    GDX_ENUM( ShadowQuality, RS::GRAPHICS_CUSTOM, RS::GRAPHICS_VERY_HIGH )
        .OnWrite( []( GothicRendererState& s ) { s.RendererSettings.ApplyShadowPreset(); } ).Reload( LS );

    // General rendering
    GDX_INT( FpsLimit ).Range( 0, 1000 );
    GDX_INT( PausedFpsLimit ).Range( RS::PausedFpsLimitMin, RS::PausedFpsLimitMax );
    GDX_ENUM( FpsDisplay, RS::FPS_DISPLAY_OFF, RS::FPS_DISPLAY_GRAPH );
    GDX_INT( FpsDisplayX ).Range( 0, RS::FpsDisplayPosMax );
    GDX_INT( FpsDisplayY ).Range( 0, RS::FpsDisplayPosMax );
    GDX_BOOL( FpsDisplayLocked );
    GDX_BOOL( DrawVOBs );
    GDX_BOOL( DrawDynamicVOBs );
    GDX_INT( DrawWorldMesh ).Range( 0, 3 );
    GDX_BOOL( DrawSkeletalMeshes );
    GDX_BOOL( UseReimplementedMorphBlend );
    GDX_BOOL( VerifyMorphBlend );
    GDX_BOOL( UseGpuMorphFold );
    GDX_BOOL( DrawMobs );
    GDX_BOOL( DrawParticleEffects );
    GDX_BOOL( DrawSky );
    GDX_BOOL( DrawFog ).ReloadD3D11( ShaderCategory::Other );
    GDX_BOOL( EnableLowClouds );
    GDX_FLOAT( LowCloudDensity ).Range( 0.0f, 4.0f );
    GDX_FLOAT( LowCloudScale ).Range( 0.35f, 4.0f );
    GDX_FLOAT( LowCloudHeight ).Range( 0.35f, 4.0f );
    GDX_FLOAT( LowCloudDistance ).Range( 0.45f, 4.0f );
    GDX_FLOAT( LowCloudSpeed ).Range( 0.0f, 10.0f );
    GDX_FLOAT( LowCloudSunLight ).Range( 0.0f, 4.0f );
    GDX_BOOL( EnableFogZoneVolumes );
    GDX_FLOAT( FogZoneDensity ).Range( 0.0f, 4.0f );
    GDX_FLOAT( FogZoneSpeed ).Range( 0.0f, 10.0f );
    GDX_FLOAT( FogZoneDistance ).Range( 5000.0f, 150000.0f );
    GDX_FLOAT( FogZoneAbsorption ).Range( 0.0f, 1.0f );
    GDX_FLOAT3( LowCloudDayColor );
    GDX_BOOL( DynamicWeather );
    GDX_FLOAT( WeatherVariety ).Range( 0.0f, 1.0f );
    GDX_FLOAT( WeatherBias ).Range( -1.0f, 1.0f );
    GDX_FLOAT( TimeOfDayColor ).Range( 0.0f, 2.0f );
    GDX_FLOAT( SkyCoupling ).Range( 0.0f, 1.0f );
    GDX_FLOAT( SunExtinction );
    GDX_FLOAT( FogRange );
    GDX_ENUM( WindQuality, RS::WIND_QUALITY_NONE, RS::WIND_QUALITY_ADVANCED ).Reload( ShaderCategory::Other );
    GDX_BOOL( HeroAffectsObjects ).Reload( ShaderCategory::Other );
    GDX_BOOL( BacklitVegetation );
    GDX_BOOL( SortedTransparency );
    GDX_BOOL( DrawG1ForestPortals );
    GDX_BOOL( G1HighlightInteractiveFocus );
    GDX_BOOL( DrawRainThroughTransformFeedback );
    GDX_BOOL( EnableHDR ).ReloadD3D11( ShaderCategory::Tonemapping );
    GDX_ENUM( HDRToneMap, RS::ToneMap_jafEq4, RS::AgXTonemap ).ReloadD3D11( ShaderCategory::Tonemapping );
    GDX_BOOL( EnableVSync );
    GDX_BOOL( FastShadows );
    GDX_BOOL( ReplaceSunDirection );
    GDX_BOOL( AtmosphericScattering );
    GDX_BOOL( ShowSkeletalVertexNormals );
    GDX_BOOL( EnableDynamicLighting );
    GDX_BOOL( WireframeWorld );
    GDX_BOOL( WireframeVobs );
    GDX_ENUM( ShadowFilterMode, RS::SHADOW_FILTER_DISABLED, RS::SHADOW_FILTER_PCSS ).ReloadD3D11( LS ).ShadowPresetValue();
    GDX_BOOL( EnableShadows ).Reload( LS );
    GDX_BOOL( ThreadedShadowCulling );
    GDX_BOOL( SynchronousMeshExtraction );
    GDX_BOOL( GpuVobCulling );
    GDX_BOOL( GpuVobOcclusionCulling );
    GDX_BOOL( GpuScene );
    GDX_BOOL( GpuWorld );
    GDX_BOOL( GpuWorldOcclusion );
    GDX_BOOL( GpuWorldConeCulling );
    GDX_BOOL( ShadowTriangleCulling );
    GDX_BOOL( UseGpuUploadRings );
    GDX_BOOL( TextureStreaming );
    GDX_INT( TextureStreamingThreads ).Range( 1, 8 );
    GDX_INT( ZstdTextures ).Range( 0, 2 );
    GDX_INT( TextureStreamingBudgetMB ).Range( 0, 4096 );
    GDX_BOOL( TextureStreamingTiles );
    GDX_BOOL( TextureLoadNearFirst );
    GDX_FLOAT( TextureLoadBudgetMs ).Range( 0.0f, 100.0f );
    GDX_BOOL( UseGpuUploadConstants );
    GDX_BOOL( UseGpuUploadVertices );
    GDX_BOOL( UseGpuUploadDrawArgs );
    GDX_BOOL( VulkanNoNvPresentLayer );
    GDX_BOOL( UseUmaDirectBufferWrites );
    GDX_INT( ShadowCascadePCFLimit ).Range( 1, MAX_CSM_CASCADES ).ReloadD3D11( LS );
    GDX_ENUM( ShadowFrustumCullingMode, RS::SHD_FRUSTUM_CULLING_DISABLED, RS::SHD_FRUSTUM_CULLING_CONSERVATIVE );
    GDX_BOOL( DrawShadowGeometry );
    GDX_BOOL( VegetationAlphaToCoverage );
    GDX_BOOL( DisableWatermark );
    GDX_BOOL( DisableRendering );
    GDX_BOOL( DisableDrawcalls );
    GDX_BOOL( EnableEditorPanel );
    GDX_BOOL( DoZPrepass );
    GDX_BOOL( EnableAutoupdates );
    GDX_BOOL( EnableOcclusionCulling );
    GDX_BOOL( EnablePortalCulling );
    GDX_FLOAT( PortalCullingNearRadius ).Range( 0.0f, 100000.0f );
    GDX_BOOL( EnablePortalShadowSkip );
    GDX_BOOL( SkipFarCascadeIndoors );
    GDX_BOOL( SortRenderQueue );
    GDX_BOOL( DrawThreaded );
    GDX_BOOL( EnableMeshOptimization );
    GDX_BOOL( EnableShadowIndexBuffers );
    GDX_INT( MeshOptimizeCacheFlags ).Range( RS::MOC_OFF, RS::MOC_DISK | RS::MOC_MEMORY );
    GDX_BOOL( WorldMeshCache );
    GDX_BOOL( CreateMissingMips );

    // Lights and shadows
    GDX_ENUM( EnablePointlightShadows, RS::PLS_DISABLED, RS::PLS_FULL );
    GDX_ENUM( PointlightShadowQuality, RS::PLSQ_LOW, RS::PLSQ_HIGH ).ReloadD3D11( LS );   // D3D12 reloads by its settings key
    GDX_ENUM( RayTracedSunShadows, RS::RT_SHADOWS_OFF, RS::RT_SHADOWS_ULTRA );
    GDX_FLOAT( RayTracedSunShadowDistance ).Range( 0.0f, 1000000.0f );
    GDX_ENUM( RayTracedPointShadows, RS::RT_SHADOWS_OFF, RS::RT_SHADOWS_ULTRA );
    GDX_BOOL( RayTracedContactShadows );
    GDX_BOOL( RayTracedMoonShadows );
    GDX_FLOAT( MinLightShadowUpdateRange );
    GDX_BOOL( PartialDynamicShadowUpdates );
    GDX_BOOL( EnableTiledLighting );
    GDX_ENUM( RendererMode, RS::RM_Deferred, RS::RM_ForwardPlus );
    GDX_ENUM( GraphicsAPI, RS::GRAPHICS_API_D3D11, RS::GRAPHICS_API_VULKAN );   // applies after a restart
    GDX_INT( MSAASamples ).Range( 1, 8 ).OnWrite( []( GothicRendererState& s ) { s.RendererSettings.MSAASamples = SnapPow2( s.RendererSettings.MSAASamples ); } );
    GDX_BOOL( DrawSectionIntersections );
    GDX_INT( MaxNumFaces ).Range( 0, INT32_MAX );
    GDX_FLOAT( SharpenFactor );

    // Draw distances
    GDX_INT( SectionDrawRadius ).Range( 0, 20 );
    GDX_FLOAT( IndoorVobDrawRadius ).Range( 0.0f, 1000000.0f );
    GDX_FLOAT( OutdoorVobDrawRadius ).Range( 0.0f, 1000000.0f );
    GDX_FLOAT( SkeletalMeshDrawRadius ).Range( 0.0f, 1000000.0f );
    GDX_FLOAT( OutdoorSmallVobDrawRadius ).Range( 0.0f, 1000000.0f );
    GDX_FLOAT( VisualFXDrawRadius ).Range( 0.0f, 1000000.0f );
    GDX_FLOAT( VobLodDrawRadius ).Range( 0.0f, 1000000.0f );
    GDX_FLOAT( SmallVobSize );
    GDX_FLOAT( WorldShadowRangeScale ).Range( 0.1f, 16.0f );
    GDX_INT( NumShadowCascades ).Range( 1, MAX_CSM_CASCADES ).ReloadD3D11( LS ).ShadowPresetValue().OnWrite( []( GothicRendererState& s ) {
        auto& rs = s.RendererSettings;
        rs.DebugSettings.ShadowCascades.Lambda = D3D11ShadowMap::lambdaBiasTable[rs.NumShadowCascades].lambda;
        rs.DebugSettings.ShadowCascades.Bias = D3D11ShadowMap::lambdaBiasTable[rs.NumShadowCascades].bias;
    } );
    GDX_FLOAT( GammaValue );
    GDX_FLOAT( BrightnessValue );
    GDX_INT( ShadowMapSize ).Range( 512, 8192 ).ReloadD3D11( LS ).ShadowPresetValue()
        .OnWrite( []( GothicRendererState& s ) { s.RendererSettings.ShadowMapSize = SnapPow2( s.RendererSettings.ShadowMapSize ); } );
    GDX_INT( textureMaxSize ).Range( static_cast<int32_t>( RS::TX_QUALITY::VeryLow ), static_cast<int32_t>( RS::TX_QUALITY::MAX ) ).RefreshTextures();
    GDX_INT( AnisotropicFiltering ).Range( 1, 16 )
        .OnWrite( []( GothicRendererState& s ) { s.RendererSettings.AnisotropicFiltering = SnapPow2( s.RendererSettings.AnisotropicFiltering ); } );

    // Fog, sun, wind
    GDX_FLOAT( GlobalWindStrength );
    GDX_FLOAT( FogGlobalDensity );
    GDX_FLOAT( FogHeightFalloff );
    GDX_FLOAT( FogHeight );
    GDX_FLOAT3( FogColorMod );
    GDX_FLOAT3( SunLightColor );
    GDX_FLOAT( SunLightStrength );
    GDX_INT( ResolutionScalePercent ).Range( 25, 200 );
    GDX_ENUM( Upscaler, RS::UPSCALER_DEFAULT, RS::UPSCALER_DLSS );
    GDX_ENUM( FrameGeneration, RS::FRAME_GENERATION_OFF, RS::FRAME_GENERATION_DLSS );
    GDX_INT( DlssFrameMultiplier ).Range( 0, 6 );
    GDX_BOOL( AntiLag2 );
    GDX_ENUM( Reflex, RS::REFLEX_OFF, RS::REFLEX_BOOST );

    // HDR and exposure
    GDX_FLOAT( TesselationFactor );
    GDX_FLOAT( TesselationRange );
    GDX_FLOAT( HDRLumWhite );
    GDX_FLOAT( HDRMiddleGray );
    GDX_FLOAT( Exposure );
    GDX_FLOAT( AutoExposureMiddleGray );
    GDX_FLOAT( AutoExposureStrength ).Range( 0.0f, 1.0f );
    GDX_FLOAT( AutoExposureMin ).Range( 0.0f, 8.0f );
    GDX_FLOAT( AutoExposureMax ).Range( 0.0f, 8.0f );
    GDX_FLOAT( AutoExposureDarkCap ).Range( 1.0f, 16.0f );
    GDX_FLOAT( AutoExposureSpeed );
    GDX_FLOAT( BloomThreshold );
    GDX_FLOAT( BloomStrength );
    GDX_BOOL( EnableBloom );
    GDX_FLOAT( BloomKnee );
    GDX_FLOAT( BloomRadius );
    GDX_FLOAT( GothicUIScale ).Range( 0.01f, 20.0f );
    GDX_FLOAT( FOVHoriz ).Range( 1.0f, 179.0f );
    GDX_FLOAT( FOVVert ).Range( 1.0f, 179.0f );

    GDX_FLOAT( ShadowStrength );
    GDX_FLOAT( ShadowAOStrength );
    GDX_FLOAT( WorldAOStrength );
    GDX_FLOAT( ShadowSoftness );
    GDX_FLOAT( PCSSLightSize );
    GDX_FLOAT( SkyIblIntensity );
    GDX_FLOAT( SkyOcclusionStrength );
    GDX_FLOAT( SkyIblNightFloor );
    GDX_FLOAT( DefaultMaterialRoughness ).Range( DefaultRoughness::kMin, DefaultRoughness::kMax ).OnWrite( []( GothicRendererState& s ) {
        s.RendererSettings.DefaultMaterialRoughness = DefaultRoughness::ForStep( DefaultRoughness::StepFor( s.RendererSettings.DefaultMaterialRoughness ) );
    } );

    GDX_FLOAT( GodRayDecay );
    GDX_FLOAT( GodRayWeight );
    GDX_FLOAT( GodRayDensity );
    GDX_FLOAT3( GodRayColorMod );
    GDX_BOOL( EnableGodRays ).ReloadD3D11( ShaderCategory::Other );

    GDX_BOOL( EnableDoF );
    GDX_BOOL( DoFGaussBlur );
    GDX_FLOAT( DoFFocusDistance );
    GDX_FLOAT( DoFFocusRange );
    GDX_FLOAT( DoFBokehRadius );
    GDX_FLOAT( DoFMaxBlur );

    // Ambient occlusion and GI
    GDX_FLOAT( HbaoSettings.Bias ).Range( 0.0f, 0.5f );
    GDX_FLOAT( HbaoSettings.PowerExponent ).Range( 1.0f, 4.0f );
    GDX_FLOAT( HbaoSettings.BlurSharpness );
    GDX_FLOAT( HbaoSettings.Radius );
    GDX_FLOAT( HbaoSettings.MetersToViewSpaceUnits );
    GDX_ENUM( HbaoSettings.BlendMode, 0, 1 );   // GFSDK_SSAO_BlendMode without CUSTOM_BLEND
    GDX_BOOL( HbaoSettings.Enabled );
    GDX_BOOL( HbaoSettings.EnableDualLayerAO );
    GDX_BOOL( HbaoSettings.EnableBlur );
    GDX_ENUM( HbaoSettings.SsaoBlurRadius, 0, 1 );   // GFSDK_SSAO_BLUR_RADIUS_2/4
    GDX_ENUM( HbaoSettings.SsaoStepCount, 0, 1 );    // GFSDK_SSAO_STEP_COUNT_4/8

    GDX_FLOAT( SaoSettings.Radius );
    GDX_FLOAT( SaoSettings.Bias );
    GDX_FLOAT( SaoSettings.Intensity );
    GDX_INT( SaoSettings.NumSamples ).Range( 1, 64 );
    GDX_FLOAT( SaoSettings.BlurSharpness );

    GDX_BOOL( SsgiSettings.Enabled );
    GDX_FLOAT( SsgiSettings.Intensity ).Range( 0.0f, 8.0f );
    GDX_FLOAT( SsgiSettings.Radius ).Range( 0.5f, 30.0f );
    GDX_INT( SsgiSettings.Quality ).Range( 0, 2 );

    GDX_BOOL( DdgiSettings.Enabled );
    GDX_FLOAT( DdgiSettings.Intensity ).Range( 0.0f, 4.0f );
    GDX_FLOAT( DdgiSettings.Spacing ).Range( 1.0f, 10.0f );
    GDX_INT( DdgiSettings.Quality ).Range( 0, 2 );

    GDX_FLOAT( GiLook.Contrast ).Range( 0.0f, 1.0f );
    GDX_FLOAT( GiLook.Saturation ).Range( 0.0f, 2.0f );
    GDX_BOOL( GiLook.EffectLights );
    GDX_FLOAT( GiLook.FogGlow ).Range( 0.0f, 3.0f );

    GDX_FLOAT( AssaoSettings.Radius );
    GDX_FLOAT( AssaoSettings.ShadowMultiplier ).Range( 0.0f, 5.0f );
    GDX_FLOAT( AssaoSettings.ShadowPower ).Range( 0.5f, 5.0f );
    GDX_FLOAT( AssaoSettings.ShadowClamp ).Range( 0.0f, 1.0f );
    GDX_FLOAT( AssaoSettings.HorizonAngleThreshold ).Range( 0.0f, 0.2f );
    GDX_FLOAT( AssaoSettings.FadeOutFrom );
    GDX_FLOAT( AssaoSettings.FadeOutTo );
    GDX_INT( AssaoSettings.QualityLevel ).Range( -1, 3 );
    GDX_FLOAT( AssaoSettings.AdaptiveQualityLimit ).Range( 0.0f, 1.0f );
    GDX_INT( AssaoSettings.BlurPassCount ).Range( 0, 6 );
    GDX_FLOAT( AssaoSettings.Sharpness ).Range( 0.0f, 1.0f );
    GDX_FLOAT( AssaoSettings.TemporalSupersamplingAngleOffset );
    GDX_FLOAT( AssaoSettings.TemporalSupersamplingRadiusOffset );
    GDX_FLOAT( AssaoSettings.DetailShadowStrength ).Range( 0.0f, 5.0f );

    GDX_INT( GtaoSettings.QualityLevel ).Range( 0, 3 );
    GDX_INT( GtaoSettings.DenoisePasses ).Range( 0, 3 );
    GDX_FLOAT( GtaoSettings.Radius );
    GDX_FLOAT( GtaoSettings.RadiusMultiplier ).Range( 0.3f, 3.0f );
    GDX_FLOAT( GtaoSettings.FalloffRange ).Range( 0.0f, 1.0f );
    GDX_FLOAT( GtaoSettings.SampleDistributionPower ).Range( 1.0f, 3.0f );
    GDX_FLOAT( GtaoSettings.ThinOccluderCompensation ).Range( 0.0f, 0.7f );
    GDX_FLOAT( GtaoSettings.FinalValuePower ).Range( 0.5f, 5.0f );
    GDX_FLOAT( GtaoSettings.DepthMIPSamplingOffset ).Range( 2.0f, 6.0f );
    GDX_ENUM( AoMode, static_cast<int32_t>( AOMode::AO_NONE ), static_cast<int32_t>( AOMode::AO_ASSAO ) ).ReloadD3D11( ShaderCategory::Other );
    GDX_ENUM( AoResolution, static_cast<int32_t>( AoResolutionScale::Full ), static_cast<int32_t>( AoResolutionScale::Half ) );

    GDX_BOOL( FixViewFrustum );

    // Rain
    GDX_FLOAT( RainRadiusRange );
    GDX_FLOAT( RainHeightRange );
    GDX_INT( RainNumParticles ).Range( 0, 200000 );
    GDX_BOOL( RainMoveParticles );
    GDX_BOOL( RainUseInitialSet );
    GDX_FLOAT3( RainGlobalVelocity );
    GDX_FLOAT( RainSceneWettness );
    GDX_FLOAT( RainWetLightReflections ).Range( 0.0f, 4.0f );
    GDX_FLOAT( RainSunLightStrength );
    GDX_FLOAT3( RainFogColor );
    GDX_FLOAT( RainFogDensity );
    GDX_BOOL( EnableRain );
    GDX_BOOL( EnableRainEffects );

    // Snow (ini names match)
    GDX_BOOL( RainAsSnow );
    GDX_BOOL( GroundSnow );
    GDX_FLOAT( GroundSnowStrength ).Range( 0.0f, 1.0f );
    GDX_FLOAT( GroundSnowDepth ).Range( 0.0f, 30.0f );
    GDX_BOOL( SnowFootprints );
    GDX_BOOL( ActorSnow );
    GDX_BOOL( SnowGeometry );
    GDX_FLOAT( SnowGeometryDepth ).Range( 0.0f, 150.0f );
    GDX_BOOL( SnowFootsteps );

    // Materials
    GDX_BOOL( LimitLightIntesity );
    GDX_INT( AllowNormalmaps ).Range( 0, 2 ).ReloadD3D11( ShaderCategory::All ).RefreshTextures();
    GDX_BOOL( EnvMapping );
    GDX_FLOAT( EnvMappingStrength ).Range( 0.0f, 2.0f );
    GDX_ENUM( MetalReflections, RS::METAL_REFLECTIONS_ORIGINAL, RS::METAL_REFLECTIONS_RAY_TRACED );
    GDX_BOOL( DetailTextures );
    GDX_BOOL( MaterialLayers );

    // UI, display, system
    GDX_BOOL( AllowNumpadKeys );
    GDX_BOOL( EnableDebugLog );
    GDX_BOOL( EnableCustomFontRendering );
    GDX_BOOL( NativeUIRenderer );
    GDX_BOOL( FastInventoryRendering );
    GDX_ENUM( InventoryRenderMode, RS::INVENTORY_RENDER_ORIGINAL, RS::INVENTORY_RENDER_FULL );
    GDX_BOOL( ForceFOV );
    GDX_BOOL( DisplayFlip );
    GDX_BOOL( LowLatency );
    GDX_BOOL( HDR_Monitor );
    GDX_BOOL( HDR_AutoMaxBrightness );
    GDX_FLOAT( HDR_MaxBrightness ).Range( 100.0f, 10000.0f );
    GDX_FLOAT( HDR_PaperWhite ).Range( 50.0f, 1000.0f );
    GDX_BOOL( StretchWindow );
    GDX_ENUM( ChangeWindowPreset, WINDOW_MODE_FULLSCREEN_EXCLUSIVE, WINDOW_MODE_WINDOWED );
    GDX_BOOL( SmoothShadowCameraUpdate );
    GDX_FLOAT( SmoothShadowFrequency ).Range( 1.0f, 20000.0f );
    GDX_BOOL( EnableInactiveFpsLock );
    GDX_BOOL( MTResoureceManager );
    GDX_BOOL( CompressBackBuffer );
    GDX_BOOL( AnimateStaticVobs );
    GDX_BOOL( RunInSpacerNet ).ReadOnly();     // runtime state, set by the engine
    GDX_BOOL( BinkVideoRunning ).ReadOnly();

    // Water, tessellation, height maps
    GDX_ENUM( WaterWaves, RS::WATER_WAVES_OFF, RS::WATER_WAVES_D3D11 ).ReloadD3D11( ShaderCategory::Water );
    GDX_BOOL( ObjectMaterialWaves );
    GDX_BOOL( SoftAlphaEdges );
    GDX_ENUM( WaterSimulation, RS::WATER_SIM_OFF, RS::WATER_SIM_HIGH );
    GDX_BOOL( WaterTessellation );
    GDX_INT( WaterTessellationMaxFactor ).Range( 4, 64 );
    GDX_BOOL( WorldTessellation );
    GDX_INT( WorldTessellationMaxFactor ).Range( 1, 16 );
    GDX_FLOAT( WorldTessellationRange ).Range( 500.0f, 20000.0f );
    GDX_FLOAT( WorldTessellationStrength ).Range( 0.0f, 1.0f );
    GDX_BOOL( VisibilityBuffer );
    GDX_BOOL( AccurateNormals );
    GDX_BOOL( VisBufferResolve );
    GDX_BOOL( HeightMapShading );
    GDX_FLOAT( HeightMapDepth ).Range( 0.0f, 50.0f );
    GDX_INT( HeightMapShadowSteps ).Range( 0, 32 );
    GDX_FLOAT( HeightMapRange ).Range( 2000.0f, 20000.0f );
    GDX_BOOL( HeightMapPom );
    GDX_INT( HeightMapPomSteps ).Range( 8, 64 );
    GDX_BOOL( HeightMapSilhouettes );
    GDX_FLOAT( WaterSeaState ).Range( 0.0f, 3.0f );
    GDX_FLOAT( WaterWaveScale ).Range( 0.0f, 3.0f );
    GDX_FLOAT( WaterChoppiness ).Range( 0.0f, 2.0f );
    GDX_FLOAT( WaterWindAngle ).Range( -360.0f, 360.0f );
    GDX_BOOL( WaterWindDrift );
    GDX_ENUM( WaterSSRQuality, RS::WATER_SSR_DISABLED, RS::WATER_SSR_ULTRA ).Reload( ShaderCategory::Water );
    GDX_ENUM( OpaqueSSRQuality, RS::WATER_SSR_DISABLED, RS::WATER_SSR_ULTRA );
    GDX_ENUM( WaterReflectionMode, RS::WATER_REFLECTION_GEOMETRY, RS::WATER_REFLECTION_GEOMETRY_SKY );
    GDX_BOOL( WaterSSPR );
    GDX_ENUM( WaterRayTracing, RS::WATER_RT_OFF, RS::WATER_RT_ULTRA );
    GDX_BOOL( WaterRayTracingScreenSpace );
    GDX_FLOAT( WaterRayTracingLightGain ).Range( 0.0f, 16.0f );
    GDX_ENUM( OceanColor, RS::OCEAN_COLOR_NATURAL, RS::OCEAN_COLOR_CUSTOM );
    GDX_FLOAT3_RANGE( OceanCustomColor, 0.0f, 1.0f );
    GDX_FLOAT( OceanCustomColorStrength ).Range( 0.0f, 1.0f );
    GDX_FLOAT( OceanCustomClarity ).Range( 0.0f, 1.0f );
    GDX_FLOAT( OceanCustomTexture ).Range( 0.0f, 1.0f );
    GDX_ENUM( WaterShoreFoam, RS::WATER_FOAM_OFF, RS::WATER_FOAM_ALL );
    GDX_ENUM( WaterShoreFoamStyle, RS::WATER_FOAM_STYLE_SIMPLE, RS::WATER_FOAM_STYLE_COAST );
    GDX_CHARS( OceanIdentifiers );
    GDX_CHARS( FloatingPlantIdentifiers );

    // Anti-aliasing, point lights, specular
    GDX_ENUM( AntiAliasingMode, RS::AA_NONE, RS::AA_FSR );
    GDX_ENUM( SharpeningMode, RS::SHARPEN_NONE, RS::SHARPEN_CAS );
    GDX_BOOL( CompressedNormalsSupport ).Reload( ShaderCategory::All );
    GDX_BOOL( AllowSelfShadowingPointlights );
    GDX_INT( PointlightShadowCasterFlags ).Range( RS::PLSC_NONE, RS::PLSC_DYNAMIC_LIGHTS | RS::PLSC_STATIC_LIGHTS | RS::PLSC_PARTICLE_FX );
    GDX_INT( PointlightShadowStaticCubes ).Range( 0, 1020 );
    GDX_INT( PointlightShadowDynamicCubes ).Range( 0, 252 );
    GDX_BOOL( DisableStaticPointlights );
    GDX_BOOL( UnshadowedPointlightsBleed );
    GDX_BOOL( StaticLightFarField );
    GDX_FLOAT( StaticLightNearRadius ).Range( 500.0f, 20000.0f );
    GDX_FLOAT( StaticLightFadeWidth ).Range( 100.0f, 10000.0f );
    GDX_BOOL( StaticLightBakedOnly );
    GDX_INT( SpecularHighlightsFlags ).Range( RS::SH_NONE, RS::SH_SUN | RS::SH_POINTLIGHTS | RS::SH_ATMOSPHERIC );

    // Debug
    GDX_BOOL( DebugSettings.TAA.DepthMotionVectors );
    GDX_BOOL( DebugSettings.TAA.DisplayVelocity );
    GDX_BOOL( DebugSettings.TAA.DisplayNormals );
    GDX_INT( DebugSettings.TAA.DisplayVisBuffer ).Range( 0, 3 );
    GDX_BOOL( DebugSettings.ShadowCascades.LazyCascadeUpdate );
    GDX_FLOAT( DebugSettings.ShadowCascades.ExtendBack );
    GDX_FLOAT( DebugSettings.ShadowCascades.ExtendFront );
    GDX_FLOAT( DebugSettings.ShadowCascades.ExtendSide );
    GDX_FLOAT( DebugSettings.ShadowCascades.Lambda );
    GDX_FLOAT( DebugSettings.ShadowCascades.Bias );
    GDX_FLOAT( DebugSettings.ShadowCascades.ShadowDepthSlopeBias );
    GDX_INT( DebugSettings.ShadowCascades.FirstLodCascade ).Range( -1, MAX_CSM_CASCADES );
    GDX_FLOAT( DebugSettings.ShadowCascades.CasterMinTexels ).Range( 0.0f, 32.0f );
    GDX_BOOL( DebugSettings.Culling.CullVobs );
    GDX_BOOL( DebugSettings.Culling.CullBspSections );
    GDX_INT( DebugSettings.RtShadowDebugFlags ).Range( 0, 15 );
    // The effective capability bools follow their *Override; write the override.
    GDX_BOOL( DebugSettings.FeatureSet.EnableDriverExtensions ).ReadOnly();
    GDX_BOOL( DebugSettings.FeatureSet.UseMDI ).ReadOnly();
    GDX_BOOL( DebugSettings.FeatureSet.UseLayeredRendering ).ReadOnly();
    GDX_BOOL( DebugSettings.FeatureSet.UseTransientAliasing ).ReadOnly();
    GDX_BOOL( DebugSettings.FeatureSet.IntegratedGpuTuning ).ReadOnly();
    GDX_OVERRIDE( DebugSettings.FeatureSet.IntegratedGpuTuningOverride ).Reload( ShaderCategory::All );
    GDX_BOOL( DebugSettings.FeatureSet.HalfResFog ).ReadOnly();
    GDX_OVERRIDE( DebugSettings.FeatureSet.HalfResFogOverride );
    GDX_BOOL( DebugSettings.FeatureSet.ReducedSmaa ).ReadOnly();
    GDX_OVERRIDE( DebugSettings.FeatureSet.ReducedSmaaOverride );
    GDX_BOOL( DebugSettings.FeatureSet.QuarterResBloom ).ReadOnly();
    GDX_OVERRIDE( DebugSettings.FeatureSet.QuarterResBloomOverride );
    GDX_OVERRIDE( DebugSettings.FeatureSet.EnableDriverExtensionsOverride );
    GDX_OVERRIDE( DebugSettings.FeatureSet.UseMDIOverride );
    GDX_OVERRIDE( DebugSettings.FeatureSet.UseLayeredRenderingOverride );
    GDX_OVERRIDE( DebugSettings.FeatureSet.UseTransientAliasingOverride );
    GDX_BOOL( DebugSettings.FeatureSet.UseWorldSectionBVH ).Reload( ShaderCategory::All );
    GDX_BOOL( DebugSettings.FeatureSet.UseShadowAtlas ).Reload( LS );
    GDX_BOOL( DebugSettings.FeatureSet.UseScreenSpaceShadowMask ).Reload( LS );
    GDX_BOOL( DebugSettings.FeatureSet.GenerateAONormalsFromDepth );
    GDX_BOOL( DebugSettings.FeatureSet.ForceFeatureLevel10 );
    GDX_BOOL( DebugSettings.PointLightDebug.Enabled );
    GDX_BOOL( DebugSettings.WaterDebug.ShowShoreField );
}

#undef GDX_KEY
#undef GDX_SETTING_T
#undef GDX_BOOL_K
#undef GDX_INT_K
#undef GDX_FLOAT_K
#undef GDX_BOOL
#undef GDX_INT
#undef GDX_ENUM
#undef GDX_FLOAT
#undef GDX_FLOAT3
#undef GDX_FLOAT3_RANGE
#undef GDX_CHARS
#undef GDX_OVERRIDE

const Registry& GetRegistry() {
    static const Registry registry;
    return registry;
}

// ---------------------------------------------------------------------------------------------------------------
// Write queue: any thread enqueues, the frame thread applies in BeginScene.
// ---------------------------------------------------------------------------------------------------------------

enum class PresetId : int32_t { Graphics, Shadows, Assao, WorldOld, WorldNew, WorldAddon, Defaults };

struct PendingWrite {
    enum class Kind : uint8_t { Int, Float, String, Preset } kind;
    uint32_t index;     // accessor index, or the PresetId
    int32_t i = 0;      // int value, or the preset parameter
    float f = 0.0f;
    std::string str;    // owns string values until the frame applies them
};

std::mutex g_PendingMutex;
std::vector<PendingWrite> g_Pending;
std::atomic<bool> g_WorldLoaded = false;

struct ApplyEffects;
// Set on the frame thread while frame callbacks run; writes from that thread then apply directly.
thread_local ApplyEffects* t_ScopeEffects = nullptr;

constexpr uint32_t kMaxFrameCallbacks = 32;
constexpr uint32_t kGenerationMask = 0x00FFFFFFu;   // handle = generation << 8 | (slot + 1)

struct FrameCallbackSlot {
    std::atomic<GdxSettingsFrameCallback> fn = nullptr;
    std::atomic<void*> user = nullptr;
    std::atomic<uint32_t> generation = 0;
};

FrameCallbackSlot g_FrameCallbacks[kMaxFrameCallbacks];
std::mutex g_FrameCallbackRegMutex;          // register/unregister only, never taken by the frame loop
std::atomic<uint32_t> g_FrameCallbackCount = 0;
std::atomic<int32_t> g_RunningSlot = -1;     // slot the frame thread is calling, -1 outside the loop

Result Enqueue( PendingWrite&& w ) {
    std::scoped_lock lock( g_PendingMutex );
    if ( g_Pending.size() >= 4096 ) {
        // A caller writing without frames in between; the newest write would be stale anyway.
        Logging::Wrn( "GdxSettings: write queue full, dropping a write" );
        return Result::NotAvailable;
    }
    g_Pending.push_back( std::move( w ) );
    return Result::Success;
}

bool IsAvailable( const Acc& a ) {
    if ( !Engine::GAPI ) return false;
    return !( a.flags & Acc::F_RequiresWorld ) || g_WorldLoaded.load( std::memory_order_relaxed );
}

Result CheckWritable( const Acc* a ) {
    if ( !a ) return Result::UnknownKey;
    if ( a->flags & Acc::F_ReadOnly ) return Result::ReadOnly;
    if ( !IsAvailable( *a ) ) return Result::NotAvailable;
    return Result::Success;
}

bool ParseInt( std::string_view str, int32_t& out ) {
    while ( !str.empty() && str.front() == ' ' ) str.remove_prefix( 1 );
    while ( !str.empty() && str.back() == ' ' ) str.remove_suffix( 1 );
    if ( str.size() == 4 && _strnicmp( str.data(), "true", 4 ) == 0 ) { out = 1; return true; }
    if ( str.size() == 5 && _strnicmp( str.data(), "false", 5 ) == 0 ) { out = 0; return true; }
    auto [ptr, ec] = std::from_chars( str.data(), str.data() + str.size(), out );
    return ec == std::errc() && ptr == str.data() + str.size();
}

bool ParseFloat( std::string_view str, float& out ) {
    while ( !str.empty() && str.front() == ' ' ) str.remove_prefix( 1 );
    while ( !str.empty() && str.back() == ' ' ) str.remove_suffix( 1 );
    auto [ptr, ec] = std::from_chars( str.data(), str.data() + str.size(), out );
    return ec == std::errc() && ptr == str.data() + str.size();
}

/** Formats any key as text; returns the length. buf must hold 32 chars for numeric keys. */
std::string_view FormatValue( const Acc& a, const GothicRendererState& state, char ( &buf )[32] ) {
    switch ( a.type ) {
    case Type::Int: {
        auto [ptr, ec] = std::to_chars( buf, buf + sizeof( buf ), a.getInt( state ) );
        return std::string_view( buf, ptr - buf );
    }
    case Type::Float: {
        auto [ptr, ec] = std::to_chars( buf, buf + sizeof( buf ), a.getFloat( state ) );
        return std::string_view( buf, ptr - buf );
    }
    case Type::String:
        return a.getString( state );
    default:
        return {};
    }
}

std::string_view KeyView( const char* key, DWORD len ) {
    if ( !key ) return {};
    return len ? std::string_view( key, len ) : std::string_view( key );
}

// ---------------------------------------------------------------------------------------------------------------
// Reads (calling thread)
// ---------------------------------------------------------------------------------------------------------------

DWORD GetTypeAt( uint32_t index ) {
    const Acc* a = GetRegistry().Get( index );
    return static_cast<DWORD>( a ? a->type : Type::Unknown );
}

DWORD GetDwordAt( uint32_t index ) {
    const Acc* a = GetRegistry().Get( index );
    if ( !a || !IsAvailable( *a ) ) return 0;
    const auto& state = Engine::GAPI->GetRendererState();
    switch ( a->type ) {
    case Type::Int: return static_cast<DWORD>( a->getInt( state ) );
    case Type::Float: {
        // Clamped first: a float outside the int32 range has no defined conversion.
        const float v = std::clamp( a->getFloat( state ), -2147483520.0f, 2147483520.0f );
        return static_cast<DWORD>( static_cast<int32_t>( v ) );
    }
    default: return 0;
    }
}

float GetFloatAt( uint32_t index ) {
    const Acc* a = GetRegistry().Get( index );
    if ( !a || !IsAvailable( *a ) ) return 0.0f;
    const auto& state = Engine::GAPI->GetRendererState();
    switch ( a->type ) {
    case Type::Int: return static_cast<float>( a->getInt( state ) );
    case Type::Float: return a->getFloat( state );
    default: return 0.0f;
    }
}

DWORD GetStringLengthAt( uint32_t index ) {
    const Acc* a = GetRegistry().Get( index );
    if ( !a || !IsAvailable( *a ) ) return 0;
    char buf[32];
    return static_cast<DWORD>( FormatValue( *a, Engine::GAPI->GetRendererState(), buf ).size() );
}

DWORD GetStringIntoAt( uint32_t index, DWORD outSize, char* outBuf ) {
    if ( !outBuf || outSize == 0 ) return 0;
    outBuf[0] = '\0';
    const Acc* a = GetRegistry().Get( index );
    if ( !a || !IsAvailable( *a ) ) return 0;
    char buf[32];
    const std::string_view v = FormatValue( *a, Engine::GAPI->GetRendererState(), buf );
    const size_t n = std::min<size_t>( v.size(), outSize - 1 );
    memcpy( outBuf, v.data(), n );
    outBuf[n] = '\0';
    return static_cast<DWORD>( n );
}

// ---------------------------------------------------------------------------------------------------------------
// Apply (frame thread)
// ---------------------------------------------------------------------------------------------------------------

struct ApplyEffects {
    ShaderCategory reload = ShaderCategory::None;
    ShaderCategory reloadD3D11 = ShaderCategory::None;
    bool refreshTextures = false;
    bool changed = false;
};

void ApplyValue( const Acc& a, int32_t i, float f, std::string_view str, GothicRendererState& state, ApplyEffects& fx ) {
    if ( ( a.flags & Acc::F_RequiresWorld ) && !IsWorldInfoValid() ) {
        Logging::Wrn( "GdxSettings: dropped write to '{}', no world loaded", a.key );
        return;
    }

    bool changed = false;
    switch ( a.type ) {
    case Type::Int: {
        int32_t v = i;
        if ( a.flags & Acc::F_ClampRange ) v = std::clamp( v, a.minInt, a.maxInt );
        const int32_t before = a.getInt( state );
        a.setInt( state, v );
        changed = a.getInt( state ) != before;
        break;
    }
    case Type::Float: {
        float v = f;
        if ( a.flags & Acc::F_ClampRange ) v = std::clamp( v, a.minFloat, a.maxFloat );
        const float before = a.getFloat( state );
        a.setFloat( state, v );
        changed = std::bit_cast<uint32_t>( a.getFloat( state ) ) != std::bit_cast<uint32_t>( before );
        break;
    }
    case Type::String:
        changed = a.getString( state ) != str;
        if ( changed ) a.setString( state, str );
        break;
    default:
        return;
    }
    if ( !changed ) return;

    fx.changed = true;
    if ( a.onWrite ) a.onWrite( state );
    // Like the settings window: a hand-edited value makes the presets it belongs to "Custom".
    if ( !( a.flags & Acc::F_KeepsPreset ) ) {
        state.RendererSettings.GraphicsPreset = GothicRendererSettings::GRAPHICS_CUSTOM;
    }
    if ( a.flags & Acc::F_ShadowPresetValue ) {
        state.RendererSettings.ShadowQuality = GothicRendererSettings::GRAPHICS_CUSTOM;
    }
    if ( a.flags & Acc::F_ReloadD3D11Only ) fx.reloadD3D11 |= a.reloadShaders;
    else fx.reload |= a.reloadShaders;
    fx.refreshTextures |= ( a.flags & Acc::F_RefreshTextures ) != 0;
}

void ApplyPreset( PresetId id, int32_t p0, GothicRendererState& state, ApplyEffects& fx ) {
    auto& s = state.RendererSettings;
    fx.changed = true;
    switch ( id ) {
    case PresetId::Graphics:
        s.GraphicsPreset = static_cast<GothicRendererSettings::E_GraphicsPreset>( p0 );
        s.ApplyGraphicsPreset();
        fx.reload |= ShaderCategory::All;
        fx.refreshTextures = true;
        break;
    case PresetId::Shadows:
        s.ShadowQuality = static_cast<GothicRendererSettings::E_GraphicsPreset>( p0 );
        s.ApplyShadowPreset();
        s.GraphicsPreset = GothicRendererSettings::GRAPHICS_CUSTOM;
        fx.reload |= ShaderCategory::LightsAndShadows;
        break;
    case PresetId::Assao:
        s.ApplyAssaoPreset( p0 );
        s.GraphicsPreset = GothicRendererSettings::GRAPHICS_CUSTOM;
        break;
    case PresetId::WorldOld: s.SetupOldWorldSpecificValues(); break;
    case PresetId::WorldNew: s.SetupNewWorldSpecificValues(); break;
    case PresetId::WorldAddon: s.SetupAddonWorldSpecificValues(); break;
    case PresetId::Defaults:
        s.ResetToDeviceDefaults();
        fx.reload |= ShaderCategory::All;
        fx.refreshTextures = true;
        break;
    }
}

void RunFrameCallbacks( ApplyEffects& fx ) {
    t_ScopeEffects = &fx;
    for ( uint32_t i = 0; i < kMaxFrameCallbacks; ++i ) {
        // seq_cst store before the fn load pairs with Unregister's clear-then-check.
        g_RunningSlot.store( static_cast<int32_t>( i ) );
        if ( const GdxSettingsFrameCallback fn = g_FrameCallbacks[i].fn.load() ) {
            fn( g_FrameCallbacks[i].user.load( std::memory_order_relaxed ) );
        }
    }
    g_RunningSlot.store( -1 );
    t_ScopeEffects = nullptr;
}

struct PresetInfo {
    const char* name;
    CIStringID id;
    PresetId preset;
    int32_t minP0, maxP0;
};

const PresetInfo kPresets[] = {
    { "Graphics", CIStringID( "Graphics" ), PresetId::Graphics, GothicRendererSettings::GRAPHICS_VERY_LOW, GothicRendererSettings::GRAPHICS_ULTRA },
    { "Shadows", CIStringID( "Shadows" ), PresetId::Shadows, GothicRendererSettings::GRAPHICS_VERY_LOW, GothicRendererSettings::GRAPHICS_VERY_HIGH },
    { "ASSAO", CIStringID( "ASSAO" ), PresetId::Assao, 0, 3 },
    { "WORLD:OldWorld", CIStringID( "WORLD:OldWorld" ), PresetId::WorldOld, INT32_MIN, INT32_MAX },
    { "WORLD:NewWorld", CIStringID( "WORLD:NewWorld" ), PresetId::WorldNew, INT32_MIN, INT32_MAX },
    { "WORLD:AddonWorld", CIStringID( "WORLD:AddonWorld" ), PresetId::WorldAddon, INT32_MIN, INT32_MAX },
    { "Defaults", CIStringID( "Defaults" ), PresetId::Defaults, INT32_MIN, INT32_MAX },
};

// ---------------------------------------------------------------------------------------------------------------
// Daedalus externals (game thread)
// ---------------------------------------------------------------------------------------------------------------

uint32_t PopKeyIndex( zCParser* parser ) {
    zSTRING key;
    parser->GetParameter( key );
    return GdxSettings::FindIndex( key.ToView() );
}

int Ext_GetType() {
    auto parser = zCParser::GetParser();
    parser->SetReturn( static_cast<int>( GetTypeAt( PopKeyIndex( parser ) ) ) );
    return 0;
}

int Ext_GetInt() {
    auto parser = zCParser::GetParser();
    parser->SetReturn( static_cast<int>( GetDwordAt( PopKeyIndex( parser ) ) ) );
    return 0;
}

int Ext_GetFloat() {
    auto parser = zCParser::GetParser();
    parser->SetReturn( GetFloatAt( PopKeyIndex( parser ) ) );
    return 0;
}

void ReturnString( zCParser* parser, uint32_t index ) {
    // The parser keeps a pointer to the returned string, so it has to outlive this call.
    static zSTRING result;
    const Acc* a = GetRegistry().Get( index );
    if ( a && IsAvailable( *a ) ) {
        char buf[32];
        result = std::string( FormatValue( *a, Engine::GAPI->GetRendererState(), buf ) ).c_str();
    } else {
        result = "";
    }
    parser->SetReturn( result );
}

int Ext_GetString() {
    auto parser = zCParser::GetParser();
    ReturnString( parser, PopKeyIndex( parser ) );
    return 0;
}

int Ext_GetStringIndexed() {
    auto parser = zCParser::GetParser();
    int index;
    parser->GetParameter( index );
    ReturnString( parser, static_cast<uint32_t>( index ) );
    return 0;
}

int Ext_SetInt() {
    auto parser = zCParser::GetParser();
    int value;
    parser->GetParameter( value );
    const uint32_t index = PopKeyIndex( parser );
    parser->SetReturn( static_cast<int>( GdxSettings::SetInt( index, value ) ) );
    return 0;
}

int Ext_SetFloat() {
    auto parser = zCParser::GetParser();
    float value;
    parser->GetParameter( value );
    const uint32_t index = PopKeyIndex( parser );
    parser->SetReturn( static_cast<int>( GdxSettings::SetFloat( index, value ) ) );
    return 0;
}

int Ext_SetString() {
    auto parser = zCParser::GetParser();
    zSTRING value;
    parser->GetParameter( value );
    const uint32_t index = PopKeyIndex( parser );
    parser->SetReturn( static_cast<int>( GdxSettings::SetString( index, value.ToView() ) ) );
    return 0;
}

int Ext_SetStringIndexed() {
    auto parser = zCParser::GetParser();
    zSTRING value;
    int index;
    parser->GetParameter( value );
    parser->GetParameter( index );
    parser->SetReturn( static_cast<int>( GdxSettings::SetString( static_cast<uint32_t>( index ), value.ToView() ) ) );
    return 0;
}

int Ext_ApplyPreset() {
    auto parser = zCParser::GetParser();
    int p0;
    zSTRING preset;
    parser->GetParameter( p0 );
    parser->GetParameter( preset );
    parser->SetReturn( static_cast<int>( GdxSettings::ApplyPreset( preset.ToView(), p0 ) ) );
    return 0;
}

int Ext_GetKeyIndex() {
    auto parser = zCParser::GetParser();
    parser->SetReturn( static_cast<int>( PopKeyIndex( parser ) ) );
    return 0;
}

int Ext_GetIntIndexed() {
    auto parser = zCParser::GetParser();
    int index;
    parser->GetParameter( index );
    parser->SetReturn( static_cast<int>( GetDwordAt( static_cast<uint32_t>( index ) ) ) );
    return 0;
}

int Ext_GetFloatIndexed() {
    auto parser = zCParser::GetParser();
    int index;
    parser->GetParameter( index );
    parser->SetReturn( GetFloatAt( static_cast<uint32_t>( index ) ) );
    return 0;
}

int Ext_SetIntIndexed() {
    auto parser = zCParser::GetParser();
    int value, index;
    parser->GetParameter( value );
    parser->GetParameter( index );
    parser->SetReturn( static_cast<int>( GdxSettings::SetInt( static_cast<uint32_t>( index ), value ) ) );
    return 0;
}

int Ext_SetFloatIndexed() {
    auto parser = zCParser::GetParser();
    float value;
    int index;
    parser->GetParameter( value );
    parser->GetParameter( index );
    parser->SetReturn( static_cast<int>( GdxSettings::SetFloat( static_cast<uint32_t>( index ), value ) ) );
    return 0;
}

} // namespace

// -------------------------------------------------------------------------------------------------------------------
// C++ API
// -------------------------------------------------------------------------------------------------------------------

uint32_t GdxSettings::FindIndex( std::string_view key ) { return GetRegistry().Find( key ); }
uint32_t GdxSettings::Count() { return GetRegistry().Count(); }
const GdxSettingsAccessor* GdxSettings::Get( uint32_t index ) { return GetRegistry().Get( index ); }

GdxSettingsResult GdxSettings::SetInt( uint32_t index, int32_t value ) {
    const Acc* a = GetRegistry().Get( index );
    if ( Result r = CheckWritable( a ); r != Result::Success ) return r;
    if ( a->type != Type::Int ) return Result::TypeMismatch;
    if ( ( a->flags & Acc::F_RejectRange ) && ( value < a->minInt || value > a->maxInt ) ) return Result::InvalidValue;
    if ( ApplyEffects* fx = t_ScopeEffects ) {
        ApplyValue( *a, value, 0.0f, {}, Engine::GAPI->GetRendererState(), *fx );
        return Result::Success;
    }
    return Enqueue( { PendingWrite::Kind::Int, index, value } );
}

GdxSettingsResult GdxSettings::SetFloat( uint32_t index, float value ) {
    const Acc* a = GetRegistry().Get( index );
    if ( Result r = CheckWritable( a ); r != Result::Success ) return r;
    if ( a->type != Type::Float ) return Result::TypeMismatch;
    if ( !std::isfinite( value ) ) return Result::InvalidValue;
    if ( ApplyEffects* fx = t_ScopeEffects ) {
        ApplyValue( *a, 0, value, {}, Engine::GAPI->GetRendererState(), *fx );
        return Result::Success;
    }
    return Enqueue( { PendingWrite::Kind::Float, index, 0, value } );
}

GdxSettingsResult GdxSettings::SetString( uint32_t index, std::string_view value ) {
    const Acc* a = GetRegistry().Get( index );
    if ( Result r = CheckWritable( a ); r != Result::Success ) return r;
    switch ( a->type ) {
    case Type::Int: {
        int32_t v;
        if ( !ParseInt( value, v ) ) return Result::InvalidValue;
        return SetInt( index, v );
    }
    case Type::Float: {
        float v;
        if ( !ParseFloat( value, v ) ) return Result::InvalidValue;
        return SetFloat( index, v );
    }
    case Type::String:
        if ( value.size() > a->maxLength ) return Result::InvalidValue;
        if ( ApplyEffects* fx = t_ScopeEffects ) {
            ApplyValue( *a, 0, 0.0f, value, Engine::GAPI->GetRendererState(), *fx );
            return Result::Success;
        }
        return Enqueue( { PendingWrite::Kind::String, index, 0, 0.0f, std::string( value ) } );
    default:
        return Result::TypeMismatch;
    }
}

GdxSettingsResult GdxSettings::ApplyPreset( std::string_view presetKey, int32_t p0 ) {
    if ( !Engine::GAPI ) return Result::NotAvailable;
    const CIStringID id = CIStringID::make( presetKey );
    for ( const PresetInfo& p : kPresets ) {
        if ( p.id != id || strlen( p.name ) != presetKey.size() || _strnicmp( p.name, presetKey.data(), presetKey.size() ) != 0 ) continue;
        if ( p0 < p.minP0 || p0 > p.maxP0 ) return Result::InvalidValue;
        if ( ApplyEffects* fx = t_ScopeEffects ) {
            ::ApplyPreset( p.preset, p0, Engine::GAPI->GetRendererState(), *fx );
            return Result::Success;
        }
        return Enqueue( { PendingWrite::Kind::Preset, static_cast<uint32_t>( p.preset ), p0 } );
    }
    return Result::UnknownPreset;
}

void GdxSettings::ApplyPendingChanges() {
    if ( !Engine::GAPI ) return;
    g_WorldLoaded.store( IsWorldInfoValid(), std::memory_order_relaxed );

    // Swapped with the shared queue, so both keep their capacity across frames.
    static std::vector<PendingWrite> work;
    {
        std::scoped_lock lock( g_PendingMutex );
        if ( !g_Pending.empty() ) work.swap( g_Pending );
    }
    const bool haveCallbacks = g_FrameCallbackCount.load() != 0;
    if ( work.empty() && !haveCallbacks ) return;

    ZoneScopedN( "GdxSettings::ApplyPendingChanges" );
    GothicRendererState& state = Engine::GAPI->GetRendererState();
    const Registry& registry = GetRegistry();
    ApplyEffects fx;
    for ( const PendingWrite& w : work ) {
        if ( w.kind == PendingWrite::Kind::Preset ) {
            ApplyPreset( static_cast<PresetId>( w.index ), w.i, state, fx );
        } else if ( const Acc* a = registry.Get( w.index ) ) {
            ApplyValue( *a, w.i, w.f, w.str, state, fx );
        }
    }
    work.clear();

    // After the queue, so callbacks see queued values and have the last word.
    if ( haveCallbacks ) RunFrameCallbacks( fx );
    if ( !fx.changed ) return;

    ImGuiSettings::FixupSettings( state.RendererSettings );
    if ( FeatureLevel10Compatibility ) {
        state.RendererSettings.ApplyFeatureLevel10Downgrades();
    }

    if ( Engine::GraphicsEngine ) {
        if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
            fx.reload |= fx.reloadD3D11;
        }
        if ( fx.reload != ShaderCategory::None ) {
            Engine::GraphicsEngine->ReloadShaders( fx.reload );
        }
    }
    if ( fx.refreshTextures ) {
        Engine::GAPI->UpdateTextureMaxSize();
    }
}

uint32_t GdxSettings::RegisterFrameCallback( GdxSettingsFrameCallback fn, void* user ) {
    if ( !fn ) return 0;
    std::scoped_lock lock( g_FrameCallbackRegMutex );
    for ( uint32_t i = 0; i < kMaxFrameCallbacks; ++i ) {
        FrameCallbackSlot& slot = g_FrameCallbacks[i];
        // A slot the frame thread is still calling may hold the old fn; reusing it would pair that fn with the new user.
        if ( slot.fn.load() || g_RunningSlot.load() == static_cast<int32_t>( i ) ) continue;
        slot.user.store( user, std::memory_order_relaxed );
        const uint32_t generation = slot.generation.load( std::memory_order_relaxed ) & kGenerationMask;
        slot.fn.store( fn );   // publishes user
        g_FrameCallbackCount.fetch_add( 1 );
        return ( generation << 8 ) | ( i + 1 );
    }
    Logging::Wrn( "GdxSettings: all {} frame callback slots are in use", kMaxFrameCallbacks );
    return 0;
}

GdxSettingsResult GdxSettings::UnregisterFrameCallback( uint32_t handle ) {
    const uint32_t slotIndex = ( handle & 0xFFu ) - 1;
    if ( ( handle & 0xFFu ) == 0 || slotIndex >= kMaxFrameCallbacks ) return Result::InvalidHandle;
    {
        std::scoped_lock lock( g_FrameCallbackRegMutex );
        FrameCallbackSlot& slot = g_FrameCallbacks[slotIndex];
        const uint32_t generation = slot.generation.load( std::memory_order_relaxed ) & kGenerationMask;
        if ( !slot.fn.load() || generation != ( handle >> 8 ) ) return Result::InvalidHandle;
        slot.fn.store( nullptr );
        slot.generation.store( ( generation + 1 ) & kGenerationMask, std::memory_order_relaxed );
        g_FrameCallbackCount.fetch_sub( 1 );
    }
    // Wait out a call in flight so the caller may unload its code; inside a callback the frame thread is us.
    if ( !t_ScopeEffects ) {
        while ( g_RunningSlot.load() == static_cast<int32_t>( slotIndex ) ) {
            std::this_thread::yield();
        }
    }
    return Result::Success;
}

void GdxSettings::DefineExternals( zCParser* parser ) {
    parser->DefineExternal( zSTRING( "GDX_Settings_GetType" ), Ext_GetType, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_GetInt" ), Ext_GetInt, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_GetFloat" ), Ext_GetFloat, zPAR_TYPE_FLOAT, zPAR_TYPE_STRING, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_GetString" ), Ext_GetString, zPAR_TYPE_STRING, zPAR_TYPE_STRING, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_SetInt" ), Ext_SetInt, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_INT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_SetFloat" ), Ext_SetFloat, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_FLOAT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_SetString" ), Ext_SetString, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_STRING, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_ApplyPreset" ), Ext_ApplyPreset, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_INT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_GetKeyIndex" ), Ext_GetKeyIndex, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_GetIntIndexed" ), Ext_GetIntIndexed, zPAR_TYPE_INT, zPAR_TYPE_INT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_GetFloatIndexed" ), Ext_GetFloatIndexed, zPAR_TYPE_FLOAT, zPAR_TYPE_INT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_SetIntIndexed" ), Ext_SetIntIndexed, zPAR_TYPE_INT, zPAR_TYPE_INT, zPAR_TYPE_INT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_SetFloatIndexed" ), Ext_SetFloatIndexed, zPAR_TYPE_INT, zPAR_TYPE_INT, zPAR_TYPE_FLOAT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_GetStringIndexed" ), Ext_GetStringIndexed, zPAR_TYPE_STRING, zPAR_TYPE_INT, zPAR_TYPE_VOID );
    parser->DefineExternal( zSTRING( "GDX_Settings_SetStringIndexed" ), Ext_SetStringIndexed, zPAR_TYPE_INT, zPAR_TYPE_INT, zPAR_TYPE_STRING, zPAR_TYPE_VOID );
}

// -------------------------------------------------------------------------------------------------------------------
// C exports
// -------------------------------------------------------------------------------------------------------------------

extern "C" {

__declspec(dllexport) DWORD __cdecl GDX_Settings_ApplyPreset( const char* presetKey, DWORD p0 ) {
    return static_cast<DWORD>( GdxSettings::ApplyPreset( KeyView( presetKey, 0 ), static_cast<int32_t>( p0 ) ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetType( const char* key ) {
    return GetTypeAt( GdxSettings::FindIndex( KeyView( key, 0 ) ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetDword( const char* key ) {
    return GetDwordAt( GdxSettings::FindIndex( KeyView( key, 0 ) ) );
}

__declspec(dllexport) float __cdecl GDX_Settings_GetFloat( const char* key ) {
    return GetFloatAt( GdxSettings::FindIndex( KeyView( key, 0 ) ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringLength( const char* key ) {
    return GetStringLengthAt( GdxSettings::FindIndex( KeyView( key, 0 ) ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringInto( const char* key, DWORD outSize, char* outBuf ) {
    return GetStringIntoAt( GdxSettings::FindIndex( KeyView( key, 0 ) ), outSize, outBuf );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_SetDword( const char* key, DWORD value ) {
    return static_cast<DWORD>( GdxSettings::SetInt( GdxSettings::FindIndex( KeyView( key, 0 ) ), static_cast<int32_t>( value ) ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_SetFloat( const char* key, float value ) {
    return static_cast<DWORD>( GdxSettings::SetFloat( GdxSettings::FindIndex( KeyView( key, 0 ) ), value ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_SetString( const char* key, const char* valueStr, DWORD strLen ) {
    if ( !valueStr ) return static_cast<DWORD>( GdxSettingsResult::InvalidValue );
    return static_cast<DWORD>( GdxSettings::SetString( GdxSettings::FindIndex( KeyView( key, 0 ) ), KeyView( valueStr, strLen ) ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_RegisterFrameCallback( GdxSettingsFrameCallback fn, void* user ) {
    return GdxSettings::RegisterFrameCallback( fn, user );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_UnregisterFrameCallback( DWORD handle ) {
    return static_cast<DWORD>( GdxSettings::UnregisterFrameCallback( handle ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetKeyIndex( const char* key ) {
    return GdxSettings::FindIndex( KeyView( key, 0 ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetKeyCount() {
    return GdxSettings::Count();
}

__declspec(dllexport) const char* __cdecl GDX_Settings_GetKeyNameIndexed( DWORD keyIndex ) {
    const GdxSettingsAccessor* a = GdxSettings::Get( keyIndex );
    return a ? a->key : nullptr;
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetTypeIndexed( DWORD keyIndex ) { return GetTypeAt( keyIndex ); }
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetDwordIndexed( DWORD keyIndex ) { return GetDwordAt( keyIndex ); }
__declspec(dllexport) float __cdecl GDX_Settings_GetFloatIndexed( DWORD keyIndex ) { return GetFloatAt( keyIndex ); }
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringLengthIndexed( DWORD keyIndex ) { return GetStringLengthAt( keyIndex ); }

__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringIntoIndexed( DWORD keyIndex, DWORD outSize, char* outBuf ) {
    return GetStringIntoAt( keyIndex, outSize, outBuf );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_SetDwordIndexed( DWORD keyIndex, DWORD value ) {
    return static_cast<DWORD>( GdxSettings::SetInt( keyIndex, static_cast<int32_t>( value ) ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_SetFloatIndexed( DWORD keyIndex, float value ) {
    return static_cast<DWORD>( GdxSettings::SetFloat( keyIndex, value ) );
}

__declspec(dllexport) DWORD __cdecl GDX_Settings_SetStringIndexed( DWORD keyIndex, const char* valueStr, DWORD strLen ) {
    if ( !valueStr ) return static_cast<DWORD>( GdxSettingsResult::InvalidValue );
    return static_cast<DWORD>( GdxSettings::SetString( keyIndex, KeyView( valueStr, strLen ) ) );
}

}
