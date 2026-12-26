#include "ImGuiShim.h"
#include "FogZones.h"
#include "OceanSpectrum.h"
#include "StaticLightFarField.h"
#include "GSky.h"
#include "oCGame.h"
#include "zCSkyController_Outdoor.h"
#include "D3D11PipelineStateCache.h"
#include "D3D12Engine/D3D12GraphicsEngine.h"
#include "VulkanEngine/VulkanDevice.h"
#include "VulkanEngine/VulkanRhi.h"
#define IMGUI_IMPL_VULKAN_USE_VOLK
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_vulkan.h>
#include <ImGuizmo/src/ImGuizmo.h>
#include <VersionHelpers.h>
#include <ShellScalingApi.h>

#include "ImGuiEditorView.h"
#include "ImGuiFpsOverlay.h"
#include "ImGuiRhi.h"
#include "ImGuiSettingsWindow.h"
#include "ImGuiWidgets.h"
#include "MorphGpu.h"
#include "zCParser.h"
#include "D3D11PointLight.h"
#include "BaseLineRenderer.h"
#include "WorldObjects.h"
#include "zCVobLight.h"
#include <sstream>
#include <map>
#include <vector>
#include <algorithm>
#include <chrono>
#include <numeric>
#include <codecvt>
#include "BspPortalCuller.h"
#include "D3D11ShadowMap.h"
#include "D3D11GraphicsEngine.h"
#include "D3D11_Helpers.h"
#include "TextureStreamer.h"
#include "TextureLoadPriority.h"

extern bool FeatureLevel10Compatibility;   // D3D11GraphicsEngine.cpp: below feature level 11 (false on D3D12/Vulkan)

namespace ImGui {
    void TextUnformatted( const wchar_t* text ) {
        char dest[64];
        auto len = WideCharToMultiByte(CP_UTF8, 0, text, -1, dest, sizeof(dest), NULL, NULL);
        dest[std::min(static_cast<size_t>(len), sizeof(dest) - 1)] = '\0';
        ImGui::TextUnformatted( dest );
    }
}

#if defined(BUILD_GOTHIC_1_CLASSIC)
extern bool haveWindAnimations;
#endif
extern bool RequiresNvidiaTiledShadowFaceFallback;
extern bool UseAbsoluteCubeSliceIndexing;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam );
extern float* ShadowMapLambda;
extern float* ShadowMapBias;

int GetDpi( HWND hWnd )
{
    bool v81 = IsWindows8Point1OrGreater();
    bool v10 = IsWindows10OrGreater();

    if ( v81 || v10 ) {

        typedef HRESULT( WINAPI* GetDpiForMonitor_t )(
        HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*);

        HMODULE hShcore = LoadLibraryW( L"Shcore.dll" );
        if ( hShcore ) {
            GetDpiForMonitor_t pGetDpiForMonitor = reinterpret_cast<GetDpiForMonitor_t>(GetProcAddress( hShcore, "GetDpiForMonitor" ));
            if ( pGetDpiForMonitor ) {
                HMONITOR hMonitor = ::MonitorFromWindow( hWnd, MONITOR_DEFAULTTONEAREST );
                UINT xdpi, ydpi;
                LRESULT success = pGetDpiForMonitor( hMonitor, MDT_EFFECTIVE_DPI, &xdpi, &ydpi );
                if ( success == S_OK ) {
                    FreeLibrary( hShcore );
                    return static_cast<int>(ydpi);
                }
            }
            FreeLibrary( hShcore );
        }
    }

    // fallback if not available
    HDC hDC = ::GetDC( hWnd );
    INT ydpi = ::GetDeviceCaps( hDC, LOGPIXELSY );
    ::ReleaseDC( NULL, hDC );

    return ydpi;
}

namespace {

    // SRV-descriptor callbacks for imgui_impl_dx12: it needs to allocate/free shader-visible
    // descriptors for its textures (font atlas + any user textures). We route these through the
    // D3D12GraphicsEngine's shader-visible heap (passed via ImGui_ImplDX12_InitInfo::UserData).
    void ImGuiDX12_SrvAlloc( ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* outCpu, D3D12_GPU_DESCRIPTOR_HANDLE* outGpu ) {
        auto* engine = static_cast<D3D12GraphicsEngine*>( info->UserData );
        const UINT slot = engine->AllocateSrvSlot();
        *outCpu = engine->GetSrvCpuHandle( slot );
        *outGpu = engine->GetSrvGpuHandle( slot );
    }
    // Bump allocator has no free-list yet: freeing is a no-op. ImGui frees are rare (font-atlas
    // recreation on DPI/font change), so leaked slots are bounded — acceptable for now.
    void ImGuiDX12_SrvFree( ImGui_ImplDX12_InitInfo* /*info*/, D3D12_CPU_DESCRIPTOR_HANDLE /*cpu*/, D3D12_GPU_DESCRIPTOR_HANDLE /*gpu*/ ) {
    }

    void ImGuiCollectResolutions( std::vector<std::pair<INT2, std::string>>& resolutions ) {

        std::vector<DisplayModeInfo> modes;
        Engine::GraphicsEngine->GetDisplayModeList( &modes );
        resolutions.clear();

        // Don't offer a resolution bigger than the current desktop resolution of the monitor the game window
        // is on (not the primary one). DXGI's mode list enumerates every mode the OUTPUT hardware supports,
        // which can include entries above the current desktop resolution (e.g. the desktop is running
        // scaled/non-native); picking one of those isn't useful here — the window/swapchain would end up
        // larger than the visible desktop.
        const INT2 monitorSize = Engine::GraphicsEngine->GetOutputMonitorSize();
        const int maxWidth = monitorSize.x;
        const int maxHeight = monitorSize.y;

        for ( auto it = modes.rbegin(); it != modes.rend(); ++it ) {
            if ( maxWidth > 0 && maxHeight > 0 && ( (*it).Width > maxWidth || (*it).Height > maxHeight ) )
                continue;

            std::string s = std::to_string( (*it).Width ) + "x" + std::to_string( (*it).Height )
                // disable Hz display until we implement exclusive fullscreen mode. If we ever do.
                // + " (" + std::to_string( (*it).refreshRateNumerator / std::max<unsigned int>( 1, (*it).refreshRateDenominator ) ) + " Hz)"
                ;
            resolutions.emplace_back( std::make_pair( INT2( (*it).Width, (*it).Height ), s ) );
        }
    }

    // Shared post-backend-init setup (DPI-scaled font, resolution list, editor view). The DX11 and
    // DX12 init paths differ only in which ImGui_ImplXXXX_Init they call; everything else is common.
    void FinishImGuiInit( HWND window, std::vector<std::pair<INT2, std::string>>& resolutions, std::unique_ptr<ImGuiEditorView>& editorView ) {
        const auto actualDPI = GetDpi( window );

        ImGuiCollectResolutions( resolutions );

        ImFontConfig config = {};

        config.MergeMode = true;
        //config.GlyphRanges = euroGlyphRanges;
        const auto path = std::filesystem::current_path();
        std::filesystem::path fonts[] = {
            // path / "system" / "GD3D11" / "Fonts" / "GII_-_Die_Nacht_des_Raben.ttf",
            path / "system" / "GD3D11" / "Fonts" / "Lato-Semibold.ttf",
        };

        bool firstFont = true;
        for ( auto fontpath : fonts ) {
            if ( std::filesystem::exists( fontpath ) ) {
                config.MergeMode = !firstFont;
                const auto font = ImGui::GetIO().Fonts->AddFontFromFileTTF( fontpath.string().c_str(), 20.0f, &config );
                if ( font && firstFont ) {
                    firstFont = false;
                }
            }
        }

        auto dpiScale = actualDPI / 96.0f;
    
        auto& style = ImGui::GetStyle();
        style.FontScaleDpi = dpiScale;

        style.Alpha = 1.0f;
        style.Colors[ImGuiCol_Text] = ImVec4( 1.f, 0.87f, 0.68f, 1.f );
        style.Colors[ImGuiCol_TextDisabled] = ImVec4( 1.f, 0.87f, 0.68f, 0.28f );
        style.Colors[ImGuiCol_Border] = ImVec4( 0.84f, 0.54f, 0.15f, 1.0f );
        style.Colors[ImGuiCol_BorderShadow] = ImVec4( 0.00f, 0.00f, 0.00f, 0.00f );
        
        editorView = std::make_unique<ImGuiEditorView>();
    }
}

void ImGuiShim::Init(
    HWND Window,
    const Microsoft::WRL::ComPtr<ID3D11Device1>& device,
    const Microsoft::WRL::ComPtr<ID3D11DeviceContext1>& context
)
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = NULL;
    io.LogFilename = NULL;
    //io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard; //Not needed and it's annoying.
    OutputWindow = Window;
    ImGui_ImplWin32_Init( OutputWindow );
    ImGui_ImplDX11_Init( device.Get(), context.Get() );
    m_Backend = Backend::D3D11;

    Initiated = true;
    FinishImGuiInit( Window, Resolutions, m_EditorView );
}

void ImGuiShim::InitD3D12(
    HWND Window,
    D3D12GraphicsEngine* engine,
    ID3D12Device* device,
    ID3D12CommandQueue* queue,
    int numFramesInFlight,
    DXGI_FORMAT rtvFormat,
    ID3D12DescriptorHeap* srvHeap
)
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = NULL;
    io.LogFilename = NULL;
    OutputWindow = Window;
    ImGui_ImplWin32_Init( OutputWindow );

    ImGui_ImplDX12_InitInfo initInfo = {};
    initInfo.Device = device;
    initInfo.CommandQueue = queue;
    initInfo.NumFramesInFlight = numFramesInFlight;
    initInfo.RTVFormat = rtvFormat;
    initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
    initInfo.UserData = engine;
    initInfo.SrvDescriptorHeap = srvHeap;
    initInfo.SrvDescriptorAllocFn = &ImGuiDX12_SrvAlloc;
    initInfo.SrvDescriptorFreeFn = &ImGuiDX12_SrvFree;
    ImGui_ImplDX12_Init( &initInfo );
    m_Backend = Backend::D3D12;

    Initiated = true;
    FinishImGuiInit( Window, Resolutions, m_EditorView );
}

void ImGuiShim::InitRhi( HWND Window, D3D12GraphicsEngine* engine, Rhi::Device* device, UINT framesInFlight, DXGI_FORMAT rtvFormat )
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = NULL;
    io.LogFilename = NULL;
    OutputWindow = Window;
    ImGui_ImplWin32_Init( OutputWindow );
    m_Rhi = std::make_unique<ImGuiRhi>();
    if ( !m_Rhi->Init( engine, device, framesInFlight, rtvFormat ) ) {
        m_Rhi.reset();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return;
    }
    m_Backend = Backend::D3D12;

    Initiated = true;
    FinishImGuiInit( Window, Resolutions, m_EditorView );
}

void ImGuiShim::InitVulkan( HWND Window, Rhi::Device* rhi, int colorFormat, uint32_t minImageCount, uint32_t imageCount )
{
    VulkanDevice& device = VulkanRhi::NativeDevice( rhi );
    m_VulkanRhi = rhi;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = NULL;
    io.LogFilename = NULL;
    OutputWindow = Window;
    ImGui_ImplWin32_Init( OutputWindow );

    // The pipeline is built inside ImGui_ImplVulkan_Init; the format array only has to outlive that call.
    static VkFormat s_ColorFormat;
    s_ColorFormat = static_cast<VkFormat>( colorFormat );

    ImGui_ImplVulkan_InitInfo initInfo = {};
    initInfo.ApiVersion = VK_API_VERSION_1_3;
    initInfo.Instance = device.GetInstance();
    initInfo.PhysicalDevice = device.GetPhysicalDevice();
    initInfo.Device = device.GetDevice();
    initInfo.QueueFamily = device.GetGraphicsQueueFamily();
    initInfo.Queue = device.GetGraphicsQueue();
    initInfo.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE + 64;   // font atlas + preview images
    initInfo.MinImageCount = minImageCount;
    initInfo.ImageCount = imageCount;
    initInfo.UseDynamicRendering = true;
    initInfo.PipelineInfoMain.PipelineRenderingCreateInfo = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    initInfo.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    initInfo.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &s_ColorFormat;
    initInfo.CheckVkResultFn = []( VkResult err ) {
        if ( err < 0 ) Logging::Err( "Vulkan: imgui_impl_vulkan call failed ({}).", VkUtil::ResultToString( err ) );
    };
    if ( !ImGui_ImplVulkan_Init( &initInfo ) ) {
        Logging::Err( "Vulkan: ImGui_ImplVulkan_Init failed; the settings overlay is unavailable." );
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return;
    }
    m_Backend = Backend::Vulkan;

    Initiated = true;
    FinishImGuiInit( Window, Resolutions, m_EditorView );
}

void ImGuiShim::SetVulkanMinImageCount( uint32_t minImageCount )
{
    if ( Initiated && m_Backend == Backend::Vulkan ) ImGui_ImplVulkan_SetMinImageCount( minImageCount );
}

ImTextureID ImGuiShim::GetVulkanTextureId( D3D12_GPU_DESCRIPTOR_HANDLE srv )
{
    if ( !Initiated || m_Backend != Backend::Vulkan || !srv.ptr ) return ImTextureID_Invalid;
    Microsoft::WRL::ComPtr<Rhi::Resource> resource;
    uint64_t view = 0;
    int layout = 0;
    if ( !VulkanRhi::SampledImageOf( m_VulkanRhi, srv, resource, view, layout ) ) return ImTextureID_Invalid;
    for ( VulkanUserTexture& t : m_VulkanTextures ) {
        if ( t.View != view ) continue;
        t.Frame = m_VulkanFrame;
        return static_cast<ImTextureID>( t.Set );
    }

    // InitVulkan's pool has 64 sets beyond the font atlas; retired sets still hold theirs.
    constexpr size_t kMaxUserTextures = 56;
    if ( m_VulkanTextures.size() + m_VulkanRetired.size() >= kMaxUserTextures ) {
        static bool s_Warned = false;
        if ( !s_Warned ) Logging::Wrn( "Vulkan: more than {} ImGui textures in use; dropping the rest.", kMaxUserTextures );
        s_Warned = true;
        return ImTextureID_Invalid;
    }
    const VkDescriptorSet set = ImGui_ImplVulkan_AddTexture( (VkImageView)view, static_cast<VkImageLayout>( layout ) );
    if ( set == VK_NULL_HANDLE ) return ImTextureID_Invalid;
    VulkanUserTexture t;
    t.Resource = resource.Detach();
    t.View = view;
    t.Set = VkUtil::HandleToU64( set );
    t.Frame = m_VulkanFrame;
    m_VulkanTextures.push_back( t );
    return static_cast<ImTextureID>( t.Set );
}

void ImGuiShim::CollectVulkanTextures()
{
    constexpr uint64_t kUnusedFrames = 120;
    constexpr uint64_t kRetireFrames = 8;   // more than the frames in flight
    for ( size_t i = 0; i < m_VulkanRetired.size(); ) {
        VulkanUserTexture& t = m_VulkanRetired[i];
        if ( m_VulkanFrame < t.Frame + kRetireFrames ) { ++i; continue; }
        ImGui_ImplVulkan_RemoveTexture( (VkDescriptorSet)t.Set );
        t.Resource->Release();
        t = m_VulkanRetired.back();
        m_VulkanRetired.pop_back();
    }
    for ( size_t i = 0; i < m_VulkanTextures.size(); ) {
        VulkanUserTexture& t = m_VulkanTextures[i];
        if ( m_VulkanFrame < t.Frame + kUnusedFrames ) { ++i; continue; }
        t.Frame = m_VulkanFrame;
        m_VulkanRetired.push_back( t );
        t = m_VulkanTextures.back();
        m_VulkanTextures.pop_back();
    }
}


ImGuiShim::ImGuiShim() = default;

void ImGuiShim::ToggleEditor() { m_EditorView->SetIsEnabled( !m_EditorView->GetIsEnabled() ); }
bool ImGuiShim::GetIsEditorVisible() { return m_EditorView->GetIsEnabled(); }
void ImGuiShim::OnVobRemovedFromWorld( zCVob* vob ) { if ( m_EditorView ) m_EditorView->OnVobRemovedFromWorld( vob ); }
void ImGuiShim::OnVobsReset() { if ( m_EditorView ) m_EditorView->OnVobsReset(); }
void ImGuiShim::OnMaterialDeleted( zCMaterial* mat ) { if ( m_EditorView ) m_EditorView->OnMaterialDeleted( mat ); }
void ImGuiShim::OnMeshInfoDestroyed( const MeshInfo* mesh ) { if ( m_EditorView ) m_EditorView->OnMeshInfoDestroyed( mesh ); }

ImGuiShim::~ImGuiShim()
{
    if ( Initiated ) {
        ImPreview::Reset(); // the preview texture belongs to the graphics engine, which outlives us
        if ( m_Rhi ) {
            m_Rhi->Shutdown();
        } else if ( m_Backend == Backend::D3D12 ) {
            ImGui_ImplDX12_Shutdown();
        } else if ( m_Backend == Backend::Vulkan ) {
            for ( auto* list : { &m_VulkanTextures, &m_VulkanRetired } ) {   // the pool goes with the shutdown
                for ( VulkanUserTexture& t : *list ) t.Resource->Release();
                list->clear();
            }
            ImGui_ImplVulkan_Shutdown();
        } else {
            ImGui_ImplDX11_Shutdown();
        }
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
}

/** Slim, non-interactive progress readout in the top-right corner for the background shader compile and
    pipeline build (D3D12/Vulkan). Stays hidden for the first moments, so a batch that is all cache hits never
    flashes. Does not make the ImGui layer "active": no input is captured. */
static void RenderShaderCompileProgress()
{
    const D3D12ShaderBackend::PrecompileStatus shaders = D3D12ShaderBackend::GetPrecompileStatus();
    const D3D12ShaderBackend::PipelineBuildStatus pipelines = D3D12ShaderBackend::GetPipelineBuildStatus();
    const bool showShaders = shaders.Active && shaders.Total > 0 && shaders.ElapsedMs >= 250;
    const bool showPipelines = pipelines.Active && pipelines.ElapsedMs >= 250;
    if ( !showShaders && !showPipelines ) return;

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin = 10.0f * ImGui::GetIO().FontGlobalScale;
    ImGui::SetNextWindowPos( ImVec2( vp->Pos.x + vp->Size.x - margin, vp->Pos.y + margin ), ImGuiCond_Always, ImVec2( 1.0f, 0.0f ) );
    ImGui::SetNextWindowBgAlpha( 0.5f );
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav
        | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove;
    ImGui::PushStyleVar( ImGuiStyleVar_WindowPadding, ImVec2( margin * 0.6f, margin * 0.5f ) );
    ImGui::PushStyleVar( ImGuiStyleVar_ItemSpacing, ImVec2( 0.0f, margin * 0.25f ) );
    if ( ImGui::Begin( "##ShaderCompileProgress", nullptr, flags ) ) {
        const float scale = ImGui::GetIO().FontGlobalScale;
        const float width = 220.0f * scale;
        auto row = [&]( const char* what, uint32_t done, uint32_t total ) {
            ImGui::Text( "%s  %u / %u", what, done, total );
            ImGui::ProgressBar( static_cast<float>( done ) / static_cast<float>( total ), ImVec2( width, 6.0f * scale ), "" );
        };
        if ( showShaders ) row( "Compiling shaders", shaders.Done, shaders.Total );
        if ( showPipelines ) row( "Building pipelines", pipelines.Done, pipelines.Total );
    }
    ImGui::End();
    ImGui::PopStyleVar( 2 );
}

void ImGuiShim::BuildFrameUI()
{
    // Use the backbuffer resolution here, not GetResolution() - the latter is the (possibly
    // up-/downscaled) render resolution, which must not affect the UI scale.
    const auto bbres = Engine::GraphicsEngine->GetBackbufferResolution();
    ImGui::GetIO().MouseDrawCursor = GetIsActive() && INT2( ImGui::GetMainViewport()->Size.x, ImGui::GetMainViewport()->Size.y ) != bbres;
    ImGui::GetIO().FontGlobalScale = bbres.y < 1080 ? static_cast<float>( bbres.y ) / 1080.0f : 1.0f;

    static zSTRING GDX_IMGUI_BEGINFRAME = "GDX_IMGUI_BEGINFRAME";
    static zSTRING GDX_IMGUI_ENDFRAME = "GDX_IMGUI_ENDFRAME";
    if ( !m_scriptFnsResolved ) {
        m_beginFrameFn = zCParser::GetParser()->GetIndex( GDX_IMGUI_BEGINFRAME );
        m_endFrameFn = zCParser::GetParser()->GetIndex( GDX_IMGUI_ENDFRAME );
        m_scriptFnsResolved = true;
    }
    if ( m_retryFindFuncs > 120 ) {
        if ( m_beginFrameFn == -1 ) { m_beginFrameFn = zCParser::GetParser()->GetIndex( GDX_IMGUI_BEGINFRAME ); }
        if ( m_endFrameFn == -1 ) { m_endFrameFn = zCParser::GetParser()->GetIndex( GDX_IMGUI_ENDFRAME ); }
        m_retryFindFuncs = 0;
    }

    LibShowBlockingThisFrame = false;
    LibShowNonBlockingThisFrame = false;
    if ( m_beginFrameFn != -1 ) {
        zCParser::GetParser()->CallFunc( m_beginFrameFn );
    } else {
        m_retryFindFuncs++;
    }

    auto oldSettings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( SettingsVisible ) {
        if ( UseClassicSettingsWindow ) {
            RenderSettingsWindow();
        } else {
            ImGuiSettings::RenderWindow( *this );
        }
    } else if ( AdvancedSettingsVisible ) {
        RenderAdvancedSettingsWindow();
    } else {
        ImPreview::Reset();
    }

    if (m_EditorView->GetIsEnabled()) {
        m_EditorView->Update(ImGui::GetIO().DeltaTime);
        m_EditorView->Render();
    }

    RenderPointLightShadowDebugWindow();
    RenderShaderCompileProgress();

    if ( memcmp( &oldSettings, &Engine::GAPI->GetRendererState().RendererSettings, sizeof( GothicRendererSettings ) ) != 0 ) {
        if ( oldSettings.GraphicsPreset == Engine::GAPI->GetRendererState().RendererSettings.GraphicsPreset ) {
            Engine::GAPI->GetRendererState().RendererSettings.GraphicsPreset = GothicRendererSettings::E_GraphicsPreset::GRAPHICS_CUSTOM;
        }
        // Editing one of the preset-driven shadow values by hand makes the shadow quality "Custom".
        GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
        if ( oldSettings.ShadowQuality == rs.ShadowQuality
            && ( oldSettings.ShadowMapSize != rs.ShadowMapSize
                || oldSettings.NumShadowCascades != rs.NumShadowCascades
                || oldSettings.ShadowFilterMode != rs.ShadowFilterMode ) ) {
            rs.ShadowQuality = GothicRendererSettings::E_GraphicsPreset::GRAPHICS_CUSTOM;
        }
        if ( FeatureLevel10Compatibility ) {
            Engine::GAPI->GetRendererState().RendererSettings.ApplyFeatureLevel10Downgrades();
        }
    }
    // After the comparison above: dragging it doesn't make the graphics preset "Custom".
    ImGuiFpsOverlay::Render( Engine::GAPI->GetRendererState().RendererSettings, SettingsVisible || AdvancedSettingsVisible );
    //if ( DemoVisible )
    //    ImGui::ShowDemoWindow();

    if ( GetBlockGameInput() != m_lastFrameBlockGameInput ) {
        m_lastFrameBlockGameInput = GetBlockGameInput();
        GothicAPI::UpdateShouldBlockGameInput();
    }
}

void ImGuiShim::CallEndFrameScript()
{
    if ( m_endFrameFn != -1 ) {
        zCParser::GetParser()->CallFunc( m_endFrameFn );
    }
}

namespace {
    // Three orthogonal great-circles (XY/XZ/YZ) - a cheap wireframe approximation of a sphere, good enough
    // to eyeball a light's range/position against the surrounding geometry.
    void AddDebugWireSphere( BaseLineRenderer* lr, const XMFLOAT3& center, float radius, const XMFLOAT4& color, int segments = 32 ) {
        if ( !lr || radius <= 0.0f ) {
            return;
        }
        for ( int plane = 0; plane < 3; ++plane ) {
            XMFLOAT3 prev{};
            for ( int i = 0; i <= segments; ++i ) {
                float t = (XM_2PI * static_cast<float>(i)) / static_cast<float>(segments);
                float c = radius * cosf( t );
                float s = radius * sinf( t );
                XMFLOAT3 p;
                switch ( plane ) {
                case 0: p = XMFLOAT3( center.x + c, center.y + s, center.z ); break; // XY
                case 1: p = XMFLOAT3( center.x + c, center.y, center.z + s ); break; // XZ
                default: p = XMFLOAT3( center.x, center.y + c, center.z + s ); break; // YZ
                }
                if ( i > 0 ) {
                    lr->AddLine( LineVertex( prev, color ), LineVertex( p, color ) );
                }
                prev = p;
            }
        }
    }

    // Kept alive across frames purely so ComPtr::Reset() releases the previous frame's SRVs before we
    // create new ones - these are debug-only, rebuilt every frame the window is open, never bound anywhere
    // else, so there's no lifetime hazard in just recreating them.
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 6> s_pointLightDebugFaceSRVs;

    void RebuildPointLightDebugFaceSRVs( const Microsoft::WRL::ComPtr<ID3D11Device1>& device, ID3D11Texture2D* tex, UINT baseSlice ) {
        for ( UINT face = 0; face < 6; ++face ) {
            D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
            desc.Format = DXGI_FORMAT_R16_UNORM;
            desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray.MostDetailedMip = 0;
            desc.Texture2DArray.MipLevels = 1;
            desc.Texture2DArray.FirstArraySlice = baseSlice + face;
            desc.Texture2DArray.ArraySize = 1;
            s_pointLightDebugFaceSRVs[face].Reset();
            device->CreateShaderResourceView( tex, &desc, s_pointLightDebugFaceSRVs[face].ReleaseAndGetAddressOf() );
        }
    }
}

// What a re-bake cause means, and what a sustained rate of it points at. One entry per
// EPointLightRebakeCause, in the same order.
static const char* PointLightRebakeCauseHelp( EPointLightRebakeCause c ) {
    switch ( c ) {
    case PLR_VOB_ADDED:     return "A vob entered the world, or moved, inside a baked light's reach (the light's\n"
                                   "range plus the caster's extent). A sustained rate means something keeps moving\n"
                                   "next to cached lights: an item that never settles, a door or lid animating, an\n"
                                   "oCMobInter. See PointLightSlotSelector::InvalidateStaticForVobAdded.";
    case PLR_VOB_REMOVED:   return "A vob the bake actually drew (matched by pointer against Slot::bakedVobs) was\n"
                                   "destroyed, or started moving. Pairs with the row above for a MOVE, which is both\n"
                                   "a removal and an addition - one moving caster costs two counts, not one.";
    case PLR_SLOT_TAKEN:    return "The cube slot changed hands: a nearer light evicted the owner. A sustained rate\n"
                                   "is genuine oversubscription - more lights inside the dome than there are static\n"
                                   "slots. Check the starved count below.";
    case PLR_SLOT_AGED:     return "The owner left the DEACTIVATION dome (VisualFXDrawRadius + Config::DomeMargin)\n"
                                   "and its slots went back to the pool. Normal while moving through a level; it\n"
                                   "cannot fire from merely turning away, which is the point of the dome.";
    case PLR_LIGHT_MOVED:   return "The cube's origin moved more than Config::MoveEps. Correct and unavoidable for a\n"
                                   "light that really travels (a carried torch); a rate on lights that should be\n"
                                   "standing still means their vob transform is being rewritten every frame.";
    case PLR_RANGE_CHANGED: return "The cube's far-plane basis changed more than Config::RangeEps. This should sit at\n"
                                   "zero: the cube range is quantized and grow-only (D3D11PointLight::\n"
                                   "UpdateShadowRange) precisely so that zCVobLight::DoAnimation re-animating the\n"
                                   "light's range every frame cannot re-bake the cube. A sustained rate here means a\n"
                                   "path is feeding the selector the live animated range again.";
    case PLR_MODE_CHANGED:  return "The global point-light shadow mode changed under this light, which drops every\n"
                                   "bake at once. Expected exactly once per settings change.";
    case PLR_ASIDE_BUFFER:  return "Legacy composited path only (no tiled cube array): the per-light aside cube was\n"
                                   "re-allocated or handed back to the pool, taking the cached static depth with it.\n"
                                   "Stays zero whenever tiled lighting is on.";
    case PLR_NO_CACHE:      return "PLS_FULL re-renders everything every frame by design - it is the\n"
                                   "no-caching-shortcuts escape hatch. Not a fault, but it is why that mode costs\n"
                                   "what it costs. Zero in every other mode.";
    case PLR_BUDGET_DEFER:  return "NOT an invalidation: a wanted low-tier re-bake that the per-frame budget\n"
                                   "(Config::LowStaticRendersPerFrame) postponed to a later frame, so it is excluded\n"
                                   "from the total above. A steady rate means the queue of wanted bakes is longer\n"
                                   "than the budget drains - look at which cause above is filling it.";
    case PLR_TEXTURES_LOADED: return "The previous bake left casters out because their textures were not resident\n"
                                   "(a cached cube must not hold a caster drawn with a fallback texture: an\n"
                                   "alpha-tested one would stay solid). Once they all loaded, the light re-baked.\n"
                                   "Expected after loads and when walking into new areas, then zero.";
    default:                return "";
    }
}

// Rate at which cached static point-light shadows are being thrown away, split by cause: a cached cube costs
// nothing to keep and a full re-bake to replace, so anything but a brief spike means something is churning it.
static void DrawPointLightInvalidationStat() {
    auto& info = Engine::GAPI->GetRendererState().RendererInfo;
    const unsigned int perSec = info.PointLightRebakesPerSecond();
    const ImVec4 color = perSec == 0 ? ImVec4( 0.6f, 0.6f, 0.6f, 1.0f )
        : perSec < 10 ? ImVec4( 1.0f, 1.0f, 0.2f, 1.0f )
                      : ImVec4( 1.0f, 0.3f, 0.3f, 1.0f );
    // The total sits next to the rate because the rate alone cannot tell "nothing is invalidating" from
    // "it happened and the window has already let it go".
    ImGui::TextColored( color, "Static shadow invalidations: %u / s   (%llu total)", perSec,
        info.PointLightRebakesTotal() );
    ImGui::SetItemTooltip( "Baked static point-light shadows dropped in the last one-second window, across every\n"
        "light and every cause. Steady zero is the healthy state - every light is reusing its cached\n"
        "cube. A sustained non-zero rate means those cubes are being re-rendered instead, which is the\n"
        "exact cost the cache exists to avoid; the breakdown below says which cause is doing it, and\n"
        "every row carries its own explanation.\n"
        "The rate is a sliding one-second window, so it reacts within ~100ms of an event and decays\n"
        "back to 0 over the following second; the total only ever climbs." );

    const ImVec4 wantedColor = info.PointLightStaticRendersWanted == 0 ? ImVec4( 0.6f, 0.6f, 0.6f, 1.0f )
        : info.PointLightStaticRendersWanted < 4 ? ImVec4( 1.0f, 1.0f, 0.2f, 1.0f )
                                                 : ImVec4( 1.0f, 0.3f, 0.3f, 1.0f );
    ImGui::TextColored( wantedColor, "Cubes wanting a re-bake this frame: %u", info.PointLightStaticRendersWanted );
    ImGui::SetItemTooltip( "Winning lights whose cached cube the slot selection considers out of date THIS frame -\n"
        "the cost the causes below add up to. The rate table cannot tell 40 invalidations landing on\n"
        "one light from 40 landing on 40; this can. Each one is a full caster cull plus six faces, and\n"
        "the renderer only drains a handful per frame, so a number that stays high means the queue\n"
        "never empties and the cache is buying nothing." );

    // Every cause, always all of them: a row reading zero rules a suspect out just as usefully as a row
    // reading high names one.
    if ( ImGui::TreeNodeEx( "Invalidation causes", ImGuiTreeNodeFlags_DefaultOpen ) ) {
        if ( ImGui::BeginTable( "plRebakeCauses", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg ) ) {
            ImGui::TableSetupColumn( "Cause", ImGuiTableColumnFlags_WidthStretch );
            ImGui::TableSetupColumn( "/ s" );
            ImGui::TableSetupColumn( "total" );
            ImGui::TableHeadersRow();
            for ( int c = 0; c < PLR_NUM_CAUSES; ++c ) {
                const auto cause = static_cast<EPointLightRebakeCause>( c );
                const unsigned int rate = info.PointLightStaticInvalidations[c].PerSecond();
                const unsigned long long total = info.PointLightStaticInvalidations[c].Total();
                // Deferrals are a queue-depth signal, not a cost - never red, so they can't be mistaken for
                // the thing to go and fix.
                const ImVec4 rowColor = rate == 0 ? ImVec4( 0.55f, 0.55f, 0.55f, 1.0f )
                    : cause == PLR_BUDGET_DEFER ? ImVec4( 0.5f, 0.7f, 1.0f, 1.0f )
                    : rate < 10 ? ImVec4( 1.0f, 1.0f, 0.2f, 1.0f )
                                : ImVec4( 1.0f, 0.3f, 0.3f, 1.0f );
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextColored( rowColor, "%s", PointLightRebakeCauseName( cause ) );
                ImGui::SetItemTooltip( "%s", PointLightRebakeCauseHelp( cause ) );
                ImGui::TableNextColumn();
                ImGui::TextColored( rowColor, "%u", rate );
                ImGui::TableNextColumn();
                ImGui::TextColored( rowColor, "%llu", total );
            }
            ImGui::EndTable();
        }
        ImGui::TreePop();
    }
}

// Shadow-cube slot occupancy per tier, plus the lights that asked for a cube and got none. Zero starved is
// the healthy state; a steady non-zero value means the tier is genuinely too small for the scene.
static void DrawPointLightSlotStat() {
    const auto& info = Engine::GAPI->GetRendererState().RendererInfo;
    if ( info.RtPointShadowStatsValid ) {
        const float overPct = info.RtPointShadowPixels
            ? 100.0f * static_cast<float>( info.RtPointShadowOverflowPixels ) / static_cast<float>( info.RtPointShadowPixels ) : 0.0f;
        ImGui::Text( "Ray-traced shadow slots: most %u of %u per pixel", info.RtPointShadowMostSlots, info.RtPointShadowSlotCap );
        const ImVec4 color = info.RtPointShadowOverflowPixels == 0 ? ImVec4( 0.6f, 0.6f, 0.6f, 1.0f )
                                                                   : ImVec4( 1.0f, 0.3f, 0.3f, 1.0f );
        ImGui::TextColored( color, "Pixels over the slot cap: %u (%.2f%%)", info.RtPointShadowOverflowPixels, overPct );
        ImGui::SetItemTooltip(
            "Each pixel can keep ray-traced shadows for this many lights (stacked lights at one spot share one).\n"
            "Lights past it in a pixel's light cluster shade unshadowed with a shortened range, like a light\n"
            "without a shadow cube. Zero is healthy; the percentage is of the pixels lit by any shadowed light." );
        return;
    }
    if ( info.PointLightSlotsMax == 0 ) return;   // legacy per-light cubemaps: no fixed pools to report on
    ImGui::Text( "Shadow cubes: %u/%u static (core), %u/%u dynamic (overlay)",
        info.PointLightStaticSlotsUsed, info.PointLightStaticSlotsMax,
        info.PointLightSlotsUsed, info.PointLightSlotsMax );
    const ImVec4 color = info.PointLightSlotsStarved == 0 ? ImVec4( 0.6f, 0.6f, 0.6f, 1.0f )
                                                         : ImVec4( 1.0f, 0.3f, 0.3f, 1.0f );
    ImGui::TextColored( color, "Lights starved of a cube: %u", info.PointLightSlotsStarved );
    ImGui::SetItemTooltip(
        "Lights that wanted a shadow cube this frame and could not be given one because their tier was\n"
        "already full of lights at a comparable distance. A starved static light is range-clamped so it\n"
        "cannot bleed through walls, which makes it look switched off - so a sustained non-zero number\n"
        "here is the direct explanation for lights that go dark. Slots are taken from the farthest owner\n"
        "when a much closer light needs one, so this counts genuine oversubscription, not lights waiting." );
    if ( info.PointLightsDropped ) {
        ImGui::TextColored( ImVec4( 1.0f, 0.3f, 0.3f, 1.0f ),
            "Lights dropped from the frame buffer: %u", info.PointLightsDropped );
        ImGui::SetItemTooltip(
            "Visible point lights that did not fit in the per-frame light buffer and are not shaded at all\n"
            "this frame. The buffer keeps the nearest ones, so this is the far end of the light set - but\n"
            "it is a hard cap, and raising the effects draw distance is what pushes a scene into it." );
    }
}

/** Debug-only visualization to help diagnose point-light shadow bugs (light bleed/self-occlusion) without
    guessing blind: draws every active light's range as a wireframe sphere (color-coded by shadow state) and
    shows the raw shadow-cube depth faces for whichever light is nearest the camera, unfolded as a cross. */
void ImGuiShim::RenderPointLightShadowDebugWindow() {
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( !settings.DebugSettings.PointLightDebug.Enabled ) {
        return;
    }

    // The cube visualization below is D3D11-only, but the invalidation rate is backend-neutral - so open the
    // window either way and show what applies.
    if ( Engine::GraphicsEngine->GetBackendAPI() != EGraphicsEngineBackend::D3D11 ) {
        ImGui::SetNextWindowSize( ImVec2( 620, 170 ), ImGuiCond_FirstUseEver );
        if ( ImGui::Begin( "Point Light Shadow Debug" ) ) {
            DrawPointLightInvalidationStat();
            DrawPointLightSlotStat();
            ImGui::TextUnformatted( "Cube visualization is only implemented for the D3D11 backend." );
        }
        ImGui::End();
        return;
    }

    BaseLineRenderer* lr = Engine::GraphicsEngine->GetLineRenderer();
    const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();

    D3D11PointLight* nearest = nullptr;
    VobLightInfo* nearestInfo = nullptr;
    float nearestDistSq = std::numeric_limits<float>::max();

    for ( auto& vobLightPair : Engine::GAPI->GetVobLightMap() ) {
        VobLightInfo* info = vobLightPair.second;
        if ( !info || !info->Vob || !info->LightShadowBuffers ) {
            continue;
        }
        auto* pl = static_cast<D3D11PointLight*>( info->LightShadowBuffers.get() );
        const bool hasMap = pl->HasAnyShadowMap();

        const XMFLOAT3 pos = info->Vob->GetPositionWorld();
        const float range = info->Vob->GetLightRange();

        // Color-codes shadow readiness so a glance shows which lights actually have valid depth data:
        // red = NO shadow map at all (this light can't cast any shadow - unshadowed/full bleed by design,
        // not a bias bug), yellow = has a map but the static pass hasn't baked yet, green = static-ready.
        const XMFLOAT4 color = !hasMap ? XMFLOAT4( 1.0f, 0.2f, 0.2f, 1.0f )
            : pl->IsStaticShadowReady() ? XMFLOAT4( 0.2f, 1.0f, 0.2f, 1.0f )
                                         : XMFLOAT4( 1.0f, 1.0f, 0.2f, 1.0f );
        AddDebugWireSphere( lr, pos, range, color );

        // Nearest-to-camera regardless of shadow-map state: a light without a map is exactly the kind of
        // thing we need to be able to select and report on, not skip past in favor of a farther light that
        // happens to have one.
        const float dx = pos.x - camPos.x, dy = pos.y - camPos.y, dz = pos.z - camPos.z;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if ( distSq < nearestDistSq ) {
            nearestDistSq = distSq;
            nearest = pl;
            nearestInfo = info;
        }
    }

    ImGui::SetNextWindowSize( ImVec2( 620, 620 ), ImGuiCond_FirstUseEver );
    if ( !ImGui::Begin( "Point Light Shadow Debug" ) ) {
        ImGui::End();
        return;
    }

    DrawPointLightInvalidationStat();
    DrawPointLightSlotStat();
    ImGui::Separator();

    if ( !nearest || !nearestInfo ) {
        ImGui::TextUnformatted( "No point light with an allocated shadow map found nearby." );
        ImGui::End();
        return;
    }

    const XMFLOAT3 pos = nearestInfo->Vob->GetPositionWorld();
    const float range = nearestInfo->Vob->GetLightRange();
    const float dist = sqrtf( nearestDistSq );

    ImGui::Text( "Nearest light: pos (%.1f, %.1f, %.1f)  range %.1f  dist-to-cam %.1f", pos.x, pos.y, pos.z, range, dist );
    ImGui::Text( "zNear %.4f   zFar %.1f   ShadowRange %.1f", nearest->GetDebugZNear(), nearest->GetDebugZFar(),
        nearest->GetShadowRange() );
    ImGui::SetItemTooltip( "ShadowRange is the cube's far-plane basis (zFar = ShadowRange*2) and is NOT the light's\n"
        "range printed above: zCVobLight::DoAnimation re-animates that every frame, and feeding it to the\n"
        "selector made every animated light re-bake its whole cube every frame. It is the live range\n"
        "snapped up to a 128-unit quantum and grown-only, so it settles on the animation's peak - see\n"
        "D3D11PointLight::UpdateShadowRange. The shader is given it separately (TiledPointLight::\n"
        "ShadowRange / PL_ShadowRange) so the depth compare uses the far plane the bake actually used." );
    ImGui::Text( "Resolution %d   DrawnOnce %d   StaticReady %d",
        nearest->GetShadowMapResolution(), nearest->NotYetDrawn() ? 0 : 1,
        nearest->IsStaticShadowReady() ? 1 : 0 );
    ImGui::Text( "Static slot %d   Overlay slot %d   Legacy cube: %s", nearest->GetStaticSlot(),
        nearest->GetDynSlot(), nearest->GetShadowCubeTexture() ? "yes" : "no" );
    ImGui::SetItemTooltip( "The two tiers are independent slot spaces: the STATIC cube is this light's core\n"
        "shadow (world mesh + static VOBs + MOBs, baked and cached), the OVERLAY holds only this frame's\n"
        "movers and is much scarcer. -1 means it holds none of that tier. The shader gets them packed\n"
        "HI-LO in one int (PointLightSlotSelector::EncodeIndex), where 0 in a half means no cube." );
    ImGui::Text( "IsPFXVobLight %d   IsStaticVobLight %d", nearestInfo->IsPFXVobLight ? 1 : 0,
        nearestInfo->IsStaticVobLight ? 1 : 0 );
    ImGui::Text( "Vob->IsEnabled %d   VisibleInFrame %d   MissingFrames %d", nearestInfo->Vob->IsEnabled() ? 1 : 0,
        nearestInfo->VisibleInFrame ? 1 : 0, nearest->GetMissingFrames() );
    ImGui::SetItemTooltip( "IsEnabled is zCVobLight's own on/off bit (isTurnedOn) - if this reads 0 while the\n"
        "light visually looks lit, the light vob itself is disabled by game/script state and GD3D11\n"
        "correctly skips it (both lighting and shadowing); the visible glow is coming from something\n"
        "else (a PFX/flame mesh, an unrelated light). MissingFrames counts consecutive frames this\n"
        "light has been absent (disabled or out of VisibleInFrame) since its shadow resources were\n"
        "last held; it only releases its slot past the retention window in DrawPointlightShadows, so a\n"
        "light that blinks on/off keeps its progress instead of restarting its bake every time." );
    // Why THIS light's cube was last thrown away, from both sides: the light drops its own bake for reasons
    // the slot table cannot see (mode change, the light moving), and the slot table decides the rest.
    {
        const EPointLightRebakeCause ownCause = nearest->GetLastRebakeCause();
        const char* ownName = ownCause == PLR_NUM_CAUSES ? "none" : PointLightRebakeCauseName( ownCause );
        const char* slotName = "n/a (no slot)";
        if ( const PointLightSlotSelector* sel = nearest->GetSlotSelector() ) {
            const int slot = nearest->GetStaticSlot();
            if ( slot >= 0 ) {
                const EPointLightRebakeCause slotCause = sel->StaticSlotAt( static_cast<uint32_t>( slot ) ).lastCause;
                slotName = slotCause == PLR_NUM_CAUSES ? "none" : PointLightRebakeCauseName( slotCause );
            }
        }
        ImGui::Text( "Last re-bake cause: light \"%s\"   slot \"%s\"", ownName, slotName );
        ImGui::SetItemTooltip( "The most recent reason each side dropped this light's cached cube - not\n"
            "necessarily this frame, and not cleared once the bake is re-rendered. Read it together with\n"
            "the rate table at the top: that says how often it is happening across all lights, this says\n"
            "what happened to the one you are standing in front of. \"light\" is the light's own bake\n"
            "(mode change, the light itself moving, the legacy aside cube); \"slot\" is the shared slot\n"
            "table's (casters coming and going, slot churn, cube origin/range changes)." );
    }
    ImGui::Text( "LastRenderedPosition (%.1f, %.1f, %.1f)", nearestInfo->LastRenderedPosition.x,
        nearestInfo->LastRenderedPosition.y, nearestInfo->LastRenderedPosition.z );
    ImGui::SetItemTooltip( "Set by D3D11PointLight::RenderCubemap right after a real render - if this stays\n"
        "(0,0,0) while DrawnOnce/StaticReady are true, the light is caching a bake that never actually ran." );

    if ( !nearest->HasAnyShadowMap() ) {
        ImGui::TextColored( ImVec4( 1.0f, 0.3f, 0.3f, 1.0f ),
            "This light has NO shadow map/tiled slot at all - it lights unshadowed by design\n"
            "(no caster geometry was ever tested for it), not because of a bias/leak bug.\n"
            "If this is the light causing the bleed you're chasing, check Vob->IsEnabled above first -\n"
            "a disabled light is correctly skipped, its glow is coming from something else. Otherwise\n"
            "look at why it never got a slot: EnablePointlightShadows mode, tiled-slot budget/eviction,\n"
            "or DrawnOnce never having fired for it yet." );
        ImGui::End();
        return;
    }

    ID3D11Texture2D* cubeTex = nearest->GetShadowCubeTexture();
    UINT baseSlice = 0;
    if ( !cubeTex ) {
        cubeTex = nearest->GetTiledShadowCubeTexture();
        const int tiledBase = nearest->GetTiledFaceBaseSlice();
        baseSlice = tiledBase >= 0 ? static_cast<UINT>(tiledBase) : 0;
    }

    if ( !cubeTex ) {
        ImGui::TextUnformatted( "No cube texture available for this light yet (not rendered this session)." );
        ImGui::End();
        return;
    }

    const auto& device = reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine)->GetDevice();
    RebuildPointLightDebugFaceSRVs( device, cubeTex, baseSlice );

    // Cube faces laid out as an unfolded cross, matching D3D's cubemap face order (+X,-X,+Y,-Y,+Z,-Z).
    //        [ +Y ]
    // [ -X ] [ +Z ] [ +X ] [ -Z ]
    //        [ -Y ]
    const ImVec2 sz( 110.0f, 110.0f );
    const char* faceNames[6] = { "+X", "-X", "+Y", "-Y", "+Z", "-Z" };

    auto imgAt = [&]( int face ) {
        if ( s_pointLightDebugFaceSRVs[face] ) {
            ImGui::Image( (ImTextureID)(intptr_t)s_pointLightDebugFaceSRVs[face].Get(), sz );
        } else {
            ImGui::Dummy( sz );
        }
        ImGui::SetItemTooltip( "Face %s - raw stored hyperbolic z (white = far/unoccluded, black = near/occluded)", faceNames[face] );
    };

    ImGui::Dummy( sz ); ImGui::SameLine();
    imgAt( 2 ); // +Y

    imgAt( 1 ); ImGui::SameLine(); // -X
    imgAt( 4 ); ImGui::SameLine(); // +Z
    imgAt( 0 ); ImGui::SameLine(); // +X
    imgAt( 5 );                    // -Z

    ImGui::Dummy( sz ); ImGui::SameLine();
    imgAt( 3 ); // -Y

    ImGui::TextUnformatted( "White = unoccluded/far (hyperbolic z close to 1.0), black = near/occluded.\n"
        "Non-linear: the near plane eats most of the range, so mid-range depth already reads near-white." );
    ImGui::End();
}

void ImGuiShim::RenderLoop()
{
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    BuildFrameUI();

    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData( ImGui::GetDrawData() );

    // imgui_impl_dx11 binds its own IA/VS/PS state directly on the context (and, though it restores
    // the pre-render state on exit today, that's an implementation detail of the vendored backend, not
    // a contract) -- don't trust our cache's belief about what's bound across it.
    D3D11PipelineStateCache::InvalidateAll();

    CallEndFrameScript();
}

void ImGuiShim::RenderLoopD3D12( ID3D12GraphicsCommandList* commandList )
{
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    BuildFrameUI();

    ImGui::Render();
    ImGui_ImplDX12_RenderDrawData( ImGui::GetDrawData(), commandList );

    CallEndFrameScript();
}

void ImGuiShim::RenderLoopRhi( Rhi::CmdList& commandList )
{
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    BuildFrameUI();

    ImGui::Render();
    m_Rhi->Render( ImGui::GetDrawData(), commandList );

    CallEndFrameScript();
}

void ImGuiShim::RenderLoopVulkan( VkCommandBuffer_T* commandBuffer )
{
    ++m_VulkanFrame;
    CollectVulkanTextures();
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    BuildFrameUI();

    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData( ImGui::GetDrawData(), commandBuffer );

    CallEndFrameScript();
}

bool ImGuiShim::GetIsActive() {
    return Initiated && (
        SettingsVisible
        || AdvancedSettingsVisible 
        || (m_EditorView->GetIsEnabled())
        || LibShowBlockingThisFrame
        || LibShowNonBlockingThisFrame
    );
}

bool ImGuiShim::GetBlockGameInput()
{
    if ( !GetIsActive() ) {
        return false;
    }
    if ( SettingsVisible
        || AdvancedSettingsVisible
        || (m_EditorView->GetBlockGameInput())
        || LibShowBlockingThisFrame ) {
        return true;
        }
    return false;
}

LRESULT ImGuiShim::OnWindowMessage( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
{
    if ( Initiated && GetIsActive() )
    {
        if (m_EditorView->GetIsEnabled()) {
            m_EditorView->OnWindowMessage( hWnd, msg, wParam, lParam );
        }
        return ImGui_ImplWin32_WndProcHandler( hWnd, msg, wParam, lParam );
    }
    return 0;
}

void ImGuiShim::OnResize( INT2 newSize )
{
    CurrentResolution = newSize;

    ImGuiCollectResolutions( Resolutions );
}

// One Auto/Off/On row for a FeatureSet entry that follows the device's capabilities. Only the
// override is stored; picking one re-resolves the effective value against the live device.
static void FeatureOverrideRow( const char* label, GothicRendererSettings& settings,
    GothicRendererSettings::E_FeatureOverride& value, const bool& effective, bool deviceSupports,
    const char* toolTip, ShaderCategory reloadShaders = ShaderCategory::None ) {
    static const ListItem<GothicRendererSettings::E_FeatureOverride> overrides[] = {
        { "Auto",      GothicRendererSettings::FEATURE_AUTO },
        { "Force Off", GothicRendererSettings::FEATURE_FORCE_OFF },
        { "Force On",  GothicRendererSettings::FEATURE_FORCE_ON },
    };

    if ( ImComboBox( label, overrides, &value, [&settings, reloadShaders] {
        settings.ApplyDeviceCapabilities( Engine::GraphicsEngine->GetDeviceCapabilities() );
        if ( reloadShaders != ShaderCategory::None ) Engine::GraphicsEngine->ReloadShaders( reloadShaders );
    } ) ) {
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip( "%s\n\nDevice reports: %s. Currently: %s.", toolTip,
        deviceSupports ? "supported" : "unsupported", effective ? "on" : "off" );
}

// Helper function to edit a direction vector using ImGuizmo::ViewManipulate
// Returns true if the direction was modified
static bool ImGuizmoDirectionEdit( const char* label, XMFLOAT3& direction, float widgetSize = 100.0f )
{
    // Normalize the input direction
    XMVECTOR dirVec = XMLoadFloat3( &direction );
    dirVec = XMVector3Normalize( dirVec );

    // Build a view matrix looking in the direction
    XMFLOAT3 dirNorm;
    XMStoreFloat3( &dirNorm, dirVec );

    XMVECTOR upVec = fabsf( dirNorm.y ) < 0.99f ? XMVectorSet( 0, 1, 0, 0 ) : XMVectorSet( 1, 0, 0, 0 );
    XMVECTOR rightVec = XMVector3Normalize( XMVector3Cross( upVec, dirVec ) );
    upVec = XMVector3Normalize( XMVector3Cross( dirVec, rightVec ) );

    XMFLOAT3 right, up;
    XMStoreFloat3( &right, rightVec );
    XMStoreFloat3( &up, upVec );

    float viewMatrix[16] = {
        right.x,    up.x,    dirNorm.x,  0,
        right.y,    up.y,    dirNorm.y,  0,
        right.z,    up.z,    dirNorm.z,  0,
        0,          0,       0,          1
    };

    // Get current cursor position for the widget placement
    ImVec2 widgetPos = ImGui::GetCursorScreenPos();

    ImGui::Text( "%s", label );
    ImGui::SameLine();

    // Draw the ViewManipulate gizmo
    ImGuizmo::SetDrawlist();
    ImGuizmo::ViewManipulate( viewMatrix, 1.0f, ImVec2( widgetPos.x + 120.0f, widgetPos.y ), ImVec2( widgetSize, widgetSize ), 0x10101010 );

    // Extract the new direction from the view matrix (forward vector / third column)
    XMFLOAT3 newDirection( viewMatrix[2], viewMatrix[6], viewMatrix[10] );

    // Check if direction changed
    bool modified = (newDirection.x != direction.x || newDirection.y != direction.y || newDirection.z != direction.z);
    direction = newDirection;

    // Reserve space for the widget, use InvisibleButton to stop mouse movement from moving the current window
    ImGui::PushID( label );
    ImGui::InvisibleButton( "##invisible", ImVec2( widgetSize + 120.0f, widgetSize ) );

    // Also provide a numeric input for precise control
    modified |= ImGui::DragFloat3( "##values", &direction.x, 0.001f );
    ImGui::PopID();

    return modified;
}


void ImGuiShim::RenderSettingsWindow()
{
    // Autosized settings by child objects & centered
    IM_ASSERT( ImGui::GetCurrentContext() != NULL && "Missing Dear ImGui context!" );
    IMGUI_CHECKVERSION();

    auto windowSize = CurrentResolution;
    // Get the center point of the screen, then shift the window by 50% of its size in both directions.
    // TIP: Don't use ImGui::GetMainViewport for framebuffer sizes since GD3D11 can undersample or oversample the game.
    // Use whatever the resolution is spit out instead.
    ImVec2 buttonWidth( 275, 0 );
    auto& style = ImGui::GetStyle();

    static std::string settingsLabel;
    if ( settingsLabel.empty() && Engine::GraphicsEngine ) {
        switch ( Engine::GraphicsEngine->GetBackendAPI() ) {
        case EGraphicsEngineBackend::D3D12: settingsLabel.append( "D3D12 " ); break;
        case EGraphicsEngineBackend::Vulkan: settingsLabel.append( "Vulkan " ); break;
        default: settingsLabel.append( "D3D11 " ); break;
        }
        settingsLabel.append( VERSION_NUMBER );

#ifdef IS_DEV_BUILD
        settingsLabel.append(" - (").append(BUILD_DATE).append(")");
#endif
    }

    ShaderCategory shadersToReload = ShaderCategory::None;
    ImVec2 anchorMin{}, anchorMax{};

    ImGui::SetNextWindowPos( ImVec2( windowSize.x / 2, windowSize.y / 2 ), ImGuiCond_Appearing, ImVec2( 0.5f, 0.5f ) );
    if ( ImGui::Begin( settingsLabel.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize) ) {
        GothicRendererSettings& settings = Engine::GAPI->GetRendererState().RendererSettings;
        ImGuiSettings::FixupSettings( settings );

        constexpr ListItem<int> graphicsPresets[] = {
            {"Custom", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_CUSTOM},
            {"Very Low", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_VERY_LOW},
            {"Low", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_LOW},
            {"Medium", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_MEDIUM},
            {"High", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_HIGH},
            {"Very High", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_VERY_HIGH},
        };

        ImGui::TextUnformatted("Graphics Preset"); ImGui::SameLine();
        
        ImGui::PushItemWidth( 250 );
        if ( ImComboBox( "##GraphicsPreset", graphicsPresets, (int*)&settings.GraphicsPreset, [&settings]() {
            settings.ApplyGraphicsPreset();
            } ) ) {
            ImGui::EndCombo();
        }
        ImGui::PopItemWidth();
        ImGui::Separator();
        
        {
            ImGui::BeginGroup();
            ImGui::Checkbox( "Vsync", &settings.EnableVSync );
            bool enabled = settings.AllowNormalmaps > 0; 
            if ( ImGui::Checkbox( "NormalMaps", &enabled ) ) {
                if (enabled) {
                    settings.AllowNormalmaps = 1;
                } else {
                    settings.AllowNormalmaps = 0;
                }
                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    Engine::GraphicsEngine->ReloadShaders();
                }
                Engine::GAPI->UpdateTextureMaxSize();
            }

            constexpr ListItem<AOMode> aoModes[] = {
                    {"Disabled", AOMode::AO_NONE, nullptr},
                    {"HBAO+", AOMode::AO_HBAO, "NVIDIA HBAO+ (Horizon-Based Ambient Occlusion Plus)"},
                    {"SAO", AOMode::AO_SAO, nullptr},
                    {"ASSAO / XeGTAO", AOMode::AO_ASSAO, "D3D11: Intel ASSAO (Adaptive Screen Space Ambient Occlusion).\nD3D12: Intel XeGTAO (ground-truth ambient occlusion)."},
            };
            if ( ImComboBox( "AO Mode", aoModes, &settings.AoMode, [] {
                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    Engine::GraphicsEngine->ReloadShaders( ShaderCategory::Other );
                }
                } ) ) {
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip( "Screen-Space ambient occlusion mode.\nChanging this will reload shaders." );

            if ( ImGui::Checkbox( "Godrays", &settings.EnableGodRays ) ) {
                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    Engine::GraphicsEngine->ReloadShaders( ShaderCategory::Other );
                }
            }
            ImGui::SetItemTooltip( "Changing this will reload shaders." );

            ImGui::Checkbox( "Depth of Field", &settings.EnableDoF );
            ImGui::SetItemTooltip( "Enable Depth of Field with bokeh blur." );
            constexpr ListItem<GothicRendererSettings::E_AntiAliasingMode> antiAliasing[] = {
                {"Disabled", GothicRendererSettings::E_AntiAliasingMode::AA_NONE, nullptr },
                {"SMAA", GothicRendererSettings::E_AntiAliasingMode::AA_SMAA, nullptr },
                {"TAA", GothicRendererSettings::E_AntiAliasingMode::AA_TAA, "Temporal Anti-Aliasing" },
                {"FSR", GothicRendererSettings::E_AntiAliasingMode::AA_FSR, "FidelityFX Super Resolution 2 or 3, chosen under Upscaler"},

            };
            {
                ImGui::PushID( "AntiAliasingSettings" );
                auto selectedMode = settings.AntiAliasingMode;
                if ( ImComboBox( "Anti Aliasing", antiAliasing, &selectedMode, [&selectedMode, &settings] {
                    if ( selectedMode == GothicRendererSettings::E_AntiAliasingMode::AA_FSR
                        && !GothicRendererSettings::IsTemporalUpscaler( settings.Upscaler ) ) {
                        settings.Upscaler = GothicRendererSettings::E_Upscaler::UPSCALER_FSR_3;
                    }
                    settings.AntiAliasingMode = selectedMode;
                    } ) ) {
                    ImGui::EndCombo();
                }
                ImGui::PopID();
            }

            if ( settings.RendererMode == GothicRendererSettings::RM_ForwardPlus || Engine::IsModernBackend() ) {
                static const std::vector<ListItem<int>> msaaSamples = {
                    { "Off", 1 },
                    { "2x",  2 },
                    { "4x",  4 },
                    { "8x",  8 },
                };
                if ( ImComboBox( "MSAA", msaaSamples, &settings.MSAASamples ) ) {
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip( "Forward+ only: hardware multisample anti-aliasing for opaque geometry. Mutually exclusive with TAA/FSR." );
            }

            ImGui::Checkbox( "HDR", &settings.EnableHDR );
            if ( ImGui::Checkbox( "Shadows", &settings.EnableShadows ) ) {
                shadersToReload |= ShaderCategory::LightsAndShadows;
            }
            {
                constexpr ListItem<GothicRendererSettings::E_ShadowFilterMode> shadowFilterModes[] = {
                    {"Disabled", GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_DISABLED},
                    {"Simple", GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_SIMPLE},
                    {"PCSS", GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_PCSS},
                };
                if ( ImComboBox( "Shadow filtering", shadowFilterModes, &settings.ShadowFilterMode, [&shadersToReload]() {
                    shadersToReload |= ShaderCategory::LightsAndShadows;
                    } ) ) {
                    ImGui::EndCombo();
                }
            }

            {
                // D3D12 bakes the scene-colour format into every PSO, so it only reads this at startup.
                const bool uavOk = Engine::GraphicsEngine->GetDeviceCapabilities().TypedUAVLoadAdditionalFormats;
                const bool taa = settings.AntiAliasingMode == GothicRendererSettings::AA_TAA;
                ImGui::BeginDisabled( ( Engine::IsModernBackend() && !uavOk ) || taa );
                if ( ImGui::Checkbox( "Compress Backbuffer", &settings.CompressBackBuffer ) ) {
                    Engine::GAPI->UpdateCompressBackBuffer();
                }
                if ( taa && ImGui::IsItemHovered( ImGuiHoveredFlags_AllowWhenDisabled ) ) {
                    ImGui::SetTooltip( "Ignored while TAA is enabled: TAA needs the full-precision backbuffer." );
                } else if ( Engine::IsModernBackend() && ImGui::IsItemHovered() ) {
                    ImGui::SetTooltip( uavOk ? "Takes effect after a restart."
                        : "Unavailable: this device can't use R11G11B10 as a typed UAV." );
                }
                ImGui::EndDisabled();
            }
            ImGui::Checkbox( "Animate Static Vobs", &settings.AnimateStaticVobs );

#if defined(BUILD_GOTHIC_2_6_fix) || defined(BUILD_GOTHIC_1_CLASSIC)
#if defined(BUILD_GOTHIC_1_CLASSIC)
            if ( haveWindAnimations )
#endif
            {
                bool windEffect = settings.WindQuality != GothicRendererSettings::EWindQuality::WIND_QUALITY_NONE;
                if ( ImGui::Checkbox( "Wind effect", &windEffect ) ) {
                    settings.WindQuality = windEffect
                        ? GothicRendererSettings::EWindQuality::WIND_QUALITY_ADVANCED
                        : GothicRendererSettings::EWindQuality::WIND_QUALITY_NONE;
                    shadersToReload |= ShaderCategory::Other;
                }
                ImGui::SetItemTooltip( "Enables trees, grass and wheats to wave with the wind" );

                ImGui::Text( "Wind strength" ); ImGui::SameLine();

                ImGui::BeginDisabled( settings.WindQuality == GothicRendererSettings::EWindQuality::WIND_QUALITY_NONE );
                ImGui::SliderFloat( "##Wind strength", &settings.GlobalWindStrength, 0.1f, 5.0f, "%.2f" );
                ImGui::EndDisabled();
            }

            if ( ImGui::Checkbox( "Hero affects objects", &settings.HeroAffectsObjects ) ) {
                shadersToReload |= ShaderCategory::Other;
            }
            ImGui::SetItemTooltip( "Grass and wheats may move when the player runs through it." );
#endif //BUILD_GOTHIC_2_6_fix

            ImGui::Checkbox( "Enable Rain", &settings.EnableRain );
            ImGui::Checkbox( "Enable Rain Effects", &settings.EnableRainEffects );
            {
                const char* waveModes[] = { "Off", "Original", "DX11" };   // E_WaterWaves
                int waves = settings.WaterWaves;
                if ( ImGui::Combo( "Water waves", &waves, waveModes, IM_ARRAYSIZE( waveModes ) ) ) {
                    settings.WaterWaves = (GothicRendererSettings::E_WaterWaves)waves;
                    shadersToReload |= ShaderCategory::Water;
                }
            }
#ifndef PUBLIC_RELEASE
            ImGui::Checkbox( "Water tessellation (D3D12/Vulkan)", &settings.WaterTessellation );
            ImGui::SetItemTooltip( "Tessellates water in the DX11 wave mode; the edge presplit needs a world reload." );
            ImGui::SliderInt( "Water tess max factor", &settings.WaterTessellationMaxFactor, 4, 64 );
            ImGui::Checkbox( "World tessellation (D3D12/Vulkan)", &settings.WorldTessellation );
            ImGui::SetItemTooltip( "PN-smoothed main-view world mesh; needs Vertex Pulling." );
            ImGui::SliderInt( "World tess max factor", &settings.WorldTessellationMaxFactor, 1, 16 );
            ImGui::SliderFloat( "World tess range", &settings.WorldTessellationRange, 500.0f, 20000.0f, "%.0f" );
            ImGui::SliderFloat( "World tess strength", &settings.WorldTessellationStrength, 0.0f, 1.0f );
            ImGui::Checkbox( "Height map shading (D3D12/Vulkan)", &settings.HeightMapShading );
            ImGui::SetItemTooltip( "Micro shadows, cavity AO and normals from <texture>_HEIGHT.DDS (R channel, 0.5 = rest)." );
            ImGui::SliderFloat( "Height map depth (cm)", &settings.HeightMapDepth, 0.0f, 50.0f, "%.1f" );
            ImGui::SetItemTooltip( "Peak-to-peak range; also the world tessellation displacement." );
            ImGui::SliderInt( "Height map shadow steps", &settings.HeightMapShadowSteps, 0, 32 );
            ImGui::SliderFloat( "Height map range", &settings.HeightMapRange, 2000.0f, 20000.0f, "%.0f" );
            ImGui::SetItemTooltip( "How far height shading/POM reaches; full to 75%." );
            ImGui::Checkbox( "Height map parallax (POM)", &settings.HeightMapPom );
            ImGui::SetItemTooltip( "Parallax occlusion mapping beyond the tessellation range (everywhere when tessellation is off)." );
            ImGui::BeginDisabled( !settings.HeightMapPom );
            ImGui::SliderInt( "Height map POM steps", &settings.HeightMapPomSteps, 8, 64 );
            ImGui::Checkbox( "Height map silhouettes", &settings.HeightMapSilhouettes );
            ImGui::SetItemTooltip( "Curved edges cut out by the parallax ray; needs parallax." );
            ImGui::EndDisabled();
#endif // !PUBLIC_RELEASE
            {
                const char* simLevels[] = { "Off", "Low", "Medium", "High" };   // E_WaterSimulation
                int sim = settings.WaterSimulation;
                if ( ImGui::Combo( "Ocean simulation", &sim, simLevels, IM_ARRAYSIZE( simLevels ) ) )
                    settings.WaterSimulation = (GothicRendererSettings::E_WaterSimulation)sim;
                ImGui::SetItemTooltip( "FFT sea waves on MT_Ocean water; the quality tier reallocates the simulation." );
                ImGui::SliderFloat( "Sea state", &settings.WaterSeaState, 0.0f, 3.0f );
                ImGui::SetItemTooltip( "Minimum; rain raises it towards 2, a thunderstorm towards 3 (weather now: %.2f).",
                    OceanFFT::GetSurface().WeatherSeaState() );
                ImGui::SliderFloat( "Wave height", &settings.WaterWaveScale, 0.0f, 3.0f );
                ImGui::SliderFloat( "Wave choppiness", &settings.WaterChoppiness, 0.0f, 2.0f );
                ImGui::SliderFloat( "Wind direction", &settings.WaterWindAngle, -180.0f, 180.0f );
                ImGui::Checkbox( "Wind drifts with the day", &settings.WaterWindDrift );
            }
            {
                const char* ssrLevels[] = { "Disabled", "Low", "Medium", "High", "Ultra" };
                int ssr = settings.WaterSSRQuality;
                if ( ImGui::Combo( "Water Reflections (SSR)", &ssr, ssrLevels, IM_ARRAYSIZE( ssrLevels ) ) ) {
                    settings.WaterSSRQuality = (GothicRendererSettings::E_WaterSSRQuality)ssr;
                    shadersToReload |= ShaderCategory::Water; // recompile PS_Water with the new SSR_QUALITY
                }
            }
            {
                bool skyReflection = settings.WaterReflectionMode == GothicRendererSettings::WATER_REFLECTION_GEOMETRY_SKY;
                if ( ImGui::Checkbox( "Water Sky Reflections", &skyReflection ) ) {
                    settings.WaterReflectionMode = skyReflection ? GothicRendererSettings::WATER_REFLECTION_GEOMETRY_SKY
                                                                 : GothicRendererSettings::WATER_REFLECTION_GEOMETRY;
                }
                ImGui::SetItemTooltip( "Screen-space sky march on water. Off = geometry hits + reflection cube. Needs water SSR." );
                if ( Engine::IsModernBackend() ) {
                    ImGui::Checkbox( "Water Planar Reflections", &settings.WaterSSPR );
                    ImGui::SetItemTooltip( "Flat water mirrors the screen across its plane (no stepping, clean under boats and creatures); the SSR march fills what the mirror lacks. Needs water SSR." );
                }

                ImGui::BeginDisabled( settings.WaterRayTracing < GothicRendererSettings::WATER_RT_MEDIUM );
                ImGui::SliderFloat( "RT Reflection Light Gain", &settings.WaterRayTracingLightGain, 0.0f, 16.0f, "%.1f" );
                ImGui::SetItemTooltip( "D3D12/Vulkan, water ray tracing Medium+: brightens torch and spell light on reflected\n"
                    "surfaces the camera can't see. 1 = as bright as on screen. Live." );
                ImGui::EndDisabled();

                const char* oceanColors[] = { "Natural", "Per World", "Tropical", "Custom" };
                int oceanColor = settings.OceanColor;
                if ( ImGui::Combo( "Ocean Color", &oceanColor, oceanColors, IM_ARRAYSIZE( oceanColors ) ) ) {
                    settings.OceanColor = (GothicRendererSettings::E_OceanColor)oceanColor;
                }
                ImGui::BeginDisabled( settings.OceanColor != GothicRendererSettings::OCEAN_COLOR_CUSTOM );
                ImGui::ColorEdit3( "Ocean Tint", &settings.OceanCustomColor.x );
                ImGui::SliderFloat( "Ocean Tint Strength", &settings.OceanCustomColorStrength, 0.0f, 1.0f );
                ImGui::SliderFloat( "Ocean Clarity", &settings.OceanCustomClarity, 0.0f, 1.0f );
                ImGui::SliderFloat( "Ocean Texture", &settings.OceanCustomTexture, 0.0f, 1.0f );
                ImGui::EndDisabled();

                const char* shoreFoams[] = { "Off", "Ocean", "All Water" };
                int shoreFoam = settings.WaterShoreFoam;
                if ( ImGui::Combo( "Shore Foam", &shoreFoam, shoreFoams, IM_ARRAYSIZE( shoreFoams ) ) ) {
                    settings.WaterShoreFoam = (GothicRendererSettings::E_WaterShoreFoam)shoreFoam;
                }
                ImGui::SetItemTooltip( "Foam over shallow water along shores. Ocean = water matching [Display] OceanIdentifiers." );
                const char* shoreFoamStyles[] = { "Simple", "Coast Simulation" };
                int shoreFoamStyle = settings.WaterShoreFoamStyle;
                if ( ImGui::Combo( "Shore Foam Style", &shoreFoamStyle, shoreFoamStyles, IM_ARRAYSIZE( shoreFoamStyles ) ) ) {
                    settings.WaterShoreFoamStyle = (GothicRendererSettings::E_WaterShoreFoamStyle)shoreFoamStyle;
                }
                ImGui::SetItemTooltip( "Simple = depth bands per pixel. Coast Simulation = waves from the baked shoreline field." );
                ImGui::Checkbox( "Show Shore Field", &settings.DebugSettings.WaterDebug.ShowShoreField );
                ImGui::SetItemTooltip( "Paints the baked shoreline field over the water: distance bands, depth and the seaward\n"
                    "direction. Coast Simulation only." );
            }
            // D3D12 only, and only meaningful once the temporal SSR marcher (D3D12_SSR_WET_SURFACES_PLAN.md)
            // reads this — no shader-recompile trigger needed either way: D3D12 treats quality as a runtime
            // loop-bound uniform, same as WaterSSRQuality's own D3D12 path (see D3D12Water.cpp).
            if ( Engine::GraphicsEngine && Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D12 ) {
                const char* opaqueSsrLevels[] = { "Disabled", "Low", "Medium", "High", "Ultra" };
                int opaqueSsr = settings.OpaqueSSRQuality;
                if ( ImGui::Combo( "Wet Surface Reflections (SSR)", &opaqueSsr, opaqueSsrLevels, IM_ARRAYSIZE( opaqueSsrLevels ) ) ) {
                    settings.OpaqueSSRQuality = (GothicRendererSettings::E_WaterSSRQuality)opaqueSsr;
                }
                ImGui::SetItemTooltip( "Temporal screen-space reflections on wet/glossy ground and metal. One frame of lag; D3D12 only." );
            }
            ImGui::Checkbox( "Limit Light Intensity", &settings.LimitLightIntesity );
            ImGui::Checkbox( "Draw World Section Intersections", &settings.DrawSectionIntersections );
            ImGui::SetItemTooltip( "This option draws every world chunk that intersect with GD3D11 world draw distance." );

            ImGui::Checkbox( "Occlusion Culling", &settings.EnableOcclusionCulling );
            ImGui::SetItemTooltip( "Hides objects that are not visible by camera. Doesn't work properly, turn off if you don't play on potato." );

            ImGui::EndGroup();
        }
        const float leftColumnHeight = ImGui::GetItemRectSize().y;

        ImGui::SameLine();

        {
            ImGui::BeginGroup();
            const float rightColumnTop = ImGui::GetCursorPosY();
            ImGui::PushItemWidth( 250 );

            for (size_t i = 0; i < Resolutions.size(); ++i){
                if (Resolutions[i].first == CurrentResolution) {
                    ResolutionState = i;
                    break;
                }
            }

            static std::string resolutionLabel = "Resolution";

            if ( settings.ResolutionScalePercent != 100 ) {
                std::stringstream ss;
                ss << "Resolution (scaled: " << (CurrentResolution.x * settings.ResolutionScalePercent / 100)
                    << " x "
                    << (CurrentResolution.y * settings.ResolutionScalePercent / 100)
                    << ")";
                resolutionLabel = ss.str();
            }

            ImText( settings.ResolutionScalePercent != 100 ? resolutionLabel.c_str() : "Resolution", buttonWidth ); ImGui::SameLine();
            if ( ImGui::BeginCombo( "##Resolution", Resolutions[ResolutionState].second.c_str() ) ) {
                for ( size_t i = 0; i < Resolutions.size(); i++ ) {
                    bool isSelected = (ResolutionState == i);

                    if ( ImGui::Selectable( Resolutions[i].second.c_str(), isSelected ) ) {
                        Engine::GraphicsEngine->TriggerResize(Resolutions[i].first);
                    }

                    if ( isSelected ) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            ImText( "Resolution Scale", buttonWidth ); ImGui::SameLine();
            if ( GothicRendererSettings::IsTemporalUpscaler( settings.Upscaler ) ) {
                settings.ResolutionScalePercent = std::clamp( settings.ResolutionScalePercent, 33, 100 );
                // Display "levels" as typical for FSR
                constexpr ListItem<int> fsrLevels[] = {
                    { "Native AA", 100 },
                    { "High Quality", 83 },
                    { "Quality", 75 },
                    { "Balanced", 66 },
                    { "Performance", 50 },
                    { "Ultra Performance", 33 },
                };
                if (ImComboBox( "##ResolutionScalePercent", fsrLevels, &settings.ResolutionScalePercent ) ) {
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip("Effective resolution: %d x %d",
                    CurrentResolution.x * settings.ResolutionScalePercent / 100,
                    CurrentResolution.y * settings.ResolutionScalePercent / 100
                );
            } else {
                auto previousResolutionScale = settings.ResolutionScalePercent;
                if ( ImGui::SliderInt( "##ResolutionScalePercent", &previousResolutionScale, 25, 200, "%d %%" ) ) {
                    settings.ResolutionScalePercent = std::clamp( previousResolutionScale, 25, 200 );
                }
                ImGui::SetItemTooltip("Effective resolution: %d x %d",
                    CurrentResolution.x * settings.ResolutionScalePercent / 100,
                    CurrentResolution.y * settings.ResolutionScalePercent / 100
                );
            }

            ImText( "Upscaler", buttonWidth ); ImGui::SameLine();
            constexpr ListItem<GothicRendererSettings::E_Upscaler> upscalers[] = {
                { "Simple", GothicRendererSettings::E_Upscaler::UPSCALER_DEFAULT },
                { "FSR 1", GothicRendererSettings::E_Upscaler::UPSCALER_FSR_1, "Spatial, very cheap" },
                { "FSR 2", GothicRendererSettings::E_Upscaler::UPSCALER_FSR_2, "Temporal, cheaper than FSR 3" },
                { "FSR 3", GothicRendererSettings::E_Upscaler::UPSCALER_FSR_3, "Temporal, best quality" },
                { "DLSS", GothicRendererSettings::E_Upscaler::UPSCALER_DLSS, "64-bit renderer, RTX card and NVIDIA's files; FSR 3 otherwise" },
            };
            if ( ImComboBox( "##Upscaler", upscalers, &settings.Upscaler, [&settings] {
                if ( GothicRendererSettings::IsTemporalUpscaler( settings.Upscaler ) ) {
                    settings.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_FSR;
                }
                } ) ) {
                ImGui::EndCombo();
            }
            ImGui::BeginDisabled( settings.ResolutionScalePercent >= 100 );
            {
                if ( settings.Upscaler ) {
                    ImText( "Upscaler sharpening", buttonWidth ); ImGui::SameLine();
                    if ( ImGui::SliderFloat( "##Upscale sharpening", &settings.SharpenFactor, 0.0f, 1.0f, "%.3f%" ) ) {
                        settings.SharpenFactor = std::clamp( settings.SharpenFactor, 0.0f, 1.0f );
                    }
                }

                ImGui::EndDisabled();
            }


            ImText( "Texture Quality", buttonWidth ); ImGui::SameLine();
            constexpr ListItem<int> QualityOptions[] = {
                { "Very Low", static_cast<int>(GothicRendererSettings::TX_QUALITY::VeryLow) },
                { "Low", static_cast<int>(GothicRendererSettings::TX_QUALITY::Low) },
                { "Medium", static_cast<int>(GothicRendererSettings::TX_QUALITY::Medium) },
                { "High", static_cast<int>(GothicRendererSettings::TX_QUALITY::High) },
                { "Very High", static_cast<int>(GothicRendererSettings::TX_QUALITY::VeryHigh) },
                { "Extreme", static_cast<int>(GothicRendererSettings::TX_QUALITY::MAX) }, // TODO: this should depend on the GPU capabilities like in the original game
            };
            
            if (settings.textureMaxSize > QualityOptions[std::size(QualityOptions)-1].value) {
                settings.textureMaxSize = QualityOptions[std::size(QualityOptions)-1].value;
                Engine::GAPI->UpdateTextureMaxSize();
            }
            if (settings.textureMaxSize < QualityOptions[0].value) {
                settings.textureMaxSize = QualityOptions[0].value;
                Engine::GAPI->UpdateTextureMaxSize();
            }

            if (ImComboBox("##TextureQuality", QualityOptions, &settings.textureMaxSize, []{
                Engine::GAPI->UpdateTextureMaxSize();
            } ))
            {
                ImGui::EndCombo();
            }

            ImText( "Display Mode [*]", buttonWidth );
            ImGui::SetItemTooltip("some changes may require a restart");
            ImGui::SameLine();

            static auto displayModeState = InterpretWindowMode( settings );
            constexpr ListItem<WindowModes> DisplayEnums[] = {
                { "Fullscreen Borderless", WindowModes::WINDOW_MODE_FULLSCREEN_BORDERLESS, nullptr },
                { "Fullscreen Lowlatency [*]", WindowModes::WINDOW_MODE_FULLSCREEN_LOWLATENCY, "switching requires restarting the game"},
                { "Fullscreen Exclusive [*]", WindowModes::WINDOW_MODE_FULLSCREEN_EXCLUSIVE, "switching requires restarting the game"},
                { "Windowed", WindowModes::WINDOW_MODE_WINDOWED, nullptr},
            };
            
            if ( ImComboBox( "##DisplayMode", DisplayEnums, &displayModeState, [&settings] {
                // selected
                settings.ChangeWindowPreset = displayModeState;
                } ) ) {
                ImGui::EndCombo();
            }

            ImText( "Shadow Quality", buttonWidth ); ImGui::SameLine();

            // Resolutions are restricted to these five power-of-two steps — 8192 is the hard ceiling on both
            // backends/feature levels (a 16384 cascade slice is ~1GB, not worth the VRAM for a shadow map).
            constexpr ListItem<int> shadowMapSizes[] = {
                {"very low", 512},
                {"low", 1024},
                {"medium", 2048},
                {"high", 4096},
                {"very high", 8192},
            };

            if ( ImComboBox( "##ShadowQuality", shadowMapSizes, &settings.ShadowMapSize, [&shadersToReload]{
                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    shadersToReload |= ShaderCategory::LightsAndShadows;
                }
            } ) ) {
                ImGui::EndCombo();
            }

            ImText( "Dynamic Shadows", buttonWidth ); ImGui::SameLine();
            
            constexpr ListItem<GothicRendererSettings::EPointLightShadowMode> dynamicShadowValues[] = {
                { "Off", GothicRendererSettings::EPointLightShadowMode::PLS_DISABLED, nullptr },
                { "Static", GothicRendererSettings::EPointLightShadowMode::PLS_STATIC_ONLY, nullptr },
                { "Dynamic Update", GothicRendererSettings::EPointLightShadowMode::PLS_UPDATE_DYNAMIC, nullptr },
                { "Full", GothicRendererSettings::EPointLightShadowMode::PLS_FULL, "Very expensive. Don't use unless you encounter visual bugs." },
            };

            if ( ImComboBox( "##DynamicShadows", dynamicShadowValues, &settings.EnablePointlightShadows, [] {} ) ) {
                ImGui::EndCombo();
            }

            static bool fpsLimitEnabled = 0;
            fpsLimitEnabled = settings.FpsLimit > 0;

            ImText( "FPS Limit", { buttonWidth.x - ImGui::GetFrameHeight() - style.ItemSpacing.x, buttonWidth.y } ); ImGui::SameLine();
            if ( ImGui::Checkbox( "##Enable FPS Limit", &fpsLimitEnabled ) ) {
                if ( !fpsLimitEnabled ) {
                    settings.FpsLimit = 0;
                } else {
                    settings.FpsLimit = 60;
                }
            }
            ImGui::SameLine();

            ImGui::BeginDisabled( !fpsLimitEnabled );
            ImGui::SliderInt( "##FPSLimit", &settings.FpsLimit, 10, 300 );
            ImGui::EndDisabled();

            // Always on by design - Gothic renders paused frames from its own unthrottled loop, and
            // letting that run free crashes some drivers. Only the value is up to the player.
            ImText( "Paused FPS Limit", buttonWidth );
            if ( ImGui::IsItemHovered() ) {
                ImGui::SetTooltip( "Framerate while an in-game menu has the game paused.\n"
                    "Gothic renders those frames from its own loop without any limit, which can\n"
                    "reach thousands of FPS and crash some drivers, so this cap can't be turned off." );
            }
            ImGui::SameLine();
            ImGui::SliderInt( "##PausedFPSLimit", &settings.PausedFpsLimit,
                GothicRendererSettings::PausedFpsLimitMin, GothicRendererSettings::PausedFpsLimitMax );

            ImText( "Object Draw Distance", buttonWidth ); ImGui::SameLine();
            float objectDrawDistance = settings.OutdoorVobDrawRadius / 1000.0f;
            if ( ImGui::SliderFloat( "##OutdoorVobDrawRadius", &objectDrawDistance, 1.f, 100.0f, "%.0f" ) ) {
                settings.OutdoorVobDrawRadius = static_cast<float>(objectDrawDistance * 1000.0f);
            }

            float smallObjectDrawDistance = settings.OutdoorSmallVobDrawRadius / 1000.0f;
            ImText( "Small Object Draw Distance", buttonWidth ); ImGui::SameLine();
            if ( ImGui::SliderFloat( "##OutdoorSmallVobDrawRadius", &smallObjectDrawDistance, 1.f, 100.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput ) ) {
                settings.OutdoorSmallVobDrawRadius = static_cast<float>(smallObjectDrawDistance * 1000.0f);
            }

            float visualFXDrawDistance = settings.VisualFXDrawRadius / 1000.0f;
            ImText( "VisualFX Draw Distance", buttonWidth ); ImGui::SameLine();
            if ( ImGui::SliderFloat( "##VisualFXDrawRadius", &visualFXDrawDistance, 0.1f, 10.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput ) ) {
                settings.VisualFXDrawRadius = static_cast<float>(visualFXDrawDistance * 1000.0f);
            }
            ImText( "World Draw Distance", buttonWidth ); ImGui::SameLine();
            ImGui::SliderInt( "##SectionDrawRadius", &settings.SectionDrawRadius, 1, 20, "%d", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );

            ImText( "Contrast", buttonWidth ); ImGui::SameLine();
            ImGui::SliderFloat( "##Contrast", &settings.GammaValue, 0.20f, 2.0f, "%.2f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );

            ImText( "Brightness", buttonWidth ); ImGui::SameLine();
            ImGui::SliderFloat( "##Brightness", &settings.BrightnessValue, 0.10f, 3.0f, "%.2f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
            // Right edge of this column, taken from the last widget instead of the window: the window is
            // AlwaysAutoResize, so placing the hint by window size feeds back into it and grows it every frame.
            const float columnRight = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
            ImGui::PopItemWidth();

            static const char* advancedSettingsHint = "Advanced settings: CTRL+F11";
            const ImVec2 textSize = ImGui::CalcTextSize( advancedSettingsHint );
            ImGui::SetCursorPos( ImVec2( columnRight - textSize.x,
                std::max( rightColumnTop + leftColumnHeight - textSize.y, ImGui::GetCursorPosY() ) ) );
            ImGui::TextUnformatted( advancedSettingsHint );

            ImGui::EndGroup();
        }
        
        ImGui::Checkbox( "Classic Settings Window", &UseClassicSettingsWindow );
        ImGui::SetItemTooltip( "Untick to switch to the tabbed settings window." );

        auto saved = ImGui::Button( "Save Settings", ImVec2( ImGui::GetContentRegionAvail().x, 30.f ) );
        auto worldSettingsPath = Engine::GAPI->GetLoadedWorldSettingsPath(false);
        const bool isInWorld = !worldSettingsPath.empty();
        const bool hasWorldSettings = Toolbox::FileExists( worldSettingsPath );
        if ( ( ImGui::GetIO().KeyCtrl || hasWorldSettings ) && isInWorld ) {
            ImGui::SetItemTooltip("Save settings to \"%s\"", worldSettingsPath.c_str());
        } else {
            ImGui::SetItemTooltip("Save settings.\nCTRL+Click to save just for the current world.");
        }
        
        if ( saved ) {
            Engine::GraphicsEngine->OnUIEvent( BaseGraphicsEngine::UI_ClosedSettings );
            if ( (ImGui::GetIO().KeyCtrl || hasWorldSettings) && isInWorld ) {
                Engine::GAPI->SaveRendererWorldSettings( settings );
            } else {
                Engine::GAPI->SaveRendererWorldSettings( settings, MENU_SETTINGS_FILE);
            }
            Engine::GAPI->SaveMenuSettings( MENU_SETTINGS_FILE );
        }

        anchorMin = ImGui::GetWindowPos();
        anchorMax = ImVec2( anchorMin.x + ImGui::GetWindowWidth(), anchorMin.y + ImGui::GetWindowHeight() );
    }
    ImGui::End();

    // Separate window, so it has to come after this one's End().
    ImPreview::DrawPinned( anchorMin, anchorMax );

    if ( shadersToReload != ShaderCategory::None ) {
        Engine::GraphicsEngine->ReloadShaders( shadersToReload );
    }
}

void RenderAdvancedColumn1( GothicRendererSettings& settings, GothicAPI* gapi ) {
    if ( ImGui::Begin( "Sky", nullptr, ImGuiWindowFlags_NoCollapse ) ) {

        ImGui::SeparatorText( "GodRays" );
        {
            ImGui::PushID( "GodRaysSettings" );
            if ( ImGui::Checkbox( "GodRays", &settings.EnableGodRays ) ) {
                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    Engine::GraphicsEngine->ReloadShaders( ShaderCategory::Other );
                }
            }
            ImGui::SetItemTooltip( "Changing this will reload shaders." );
            ImGui::DragFloat( "GodRayDecay", &settings.GodRayDecay, 0.01f );
            ImGui::DragFloat( "GodRayWeight", &settings.GodRayWeight, 0.01f );
            ImGui::ColorEdit3( "GodRayColorMod", &settings.GodRayColorMod.x );
            ImGui::DragFloat( "GodRayDensity", &settings.GodRayDensity, 0.01f );
            ImGui::PopID();
        }

        ImGui::SeparatorText( "Low Clouds" );
        {
            ImGui::PushID( "LowCloudSettings" );
            ImGui::Checkbox( "Low Clouds", &settings.EnableLowClouds );
            ImGui::BeginDisabled( !settings.EnableLowClouds );
            ImGui::SliderFloat( "Density", &settings.LowCloudDensity, 0.0f, 4.0f );
            ImGui::SliderFloat( "Scale", &settings.LowCloudScale, 0.35f, 4.0f );
            ImGui::SetItemTooltip( "Horizontal size of the cloud islands." );
            ImGui::SliderFloat( "Height", &settings.LowCloudHeight, 0.35f, 4.0f );
            ImGui::SetItemTooltip( "Vertical extent of the cloud band above the fog height." );
            ImGui::SliderFloat( "Distance", &settings.LowCloudDistance, 0.45f, 4.0f );
            ImGui::SetItemTooltip( "How far from the camera the clouds start and end." );
            ImGui::SliderFloat( "Speed", &settings.LowCloudSpeed, 0.0f, 10.0f );
            ImGui::SliderFloat( "Sun Light", &settings.LowCloudSunLight, 0.0f, 4.0f );
            ImGui::ColorEdit3( "Day Color", &settings.LowCloudDayColor.x, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR );
            ImGui::SetItemTooltip( "Set per world on load; not saved. Values above 1 brighten the clouds (G2 default 1.05 / 1.15 / 1.15)." );
            ImGui::EndDisabled();
            ImGui::PopID();
        }

        ImGui::SeparatorText( "Fog Zones" );
        {
            ImGui::PushID( "FogZoneSettings" );
            // Switched on and off with "Render FogZones" next to Draw Fog.
            ImGui::BeginDisabled( !settings.EnableFogZoneVolumes || !settings.DrawFog );
            ImGui::SliderFloat( "Density", &settings.FogZoneDensity, 0.0f, 4.0f );
            ImGui::SliderFloat( "Speed", &settings.FogZoneSpeed, 0.0f, 10.0f );
            ImGui::SetItemTooltip( "Drift and churn of the mist clumps." );
            ImGui::SliderFloat( "Distance", &settings.FogZoneDistance, 5000.0f, 150000.0f, "%.0f" );
            ImGui::SetItemTooltip( "How far away a zone is still drawn, in world units." );
            ImGui::SliderFloat( "Absorption", &settings.FogZoneAbsorption, 0.0f, 1.0f );
            ImGui::SetItemTooltip( "How much light the mist swallows: higher makes zones darker, not only hazier." );
            ImGui::Text( "%u zones in this world", static_cast<unsigned>( FogZones::All().size() ) );
            ImGui::EndDisabled();
            ImGui::PopID();
        }

        ImGui::SeparatorText( "Dynamic Weather" );
        {
            ImGui::PushID( "DynamicWeatherSettings" );
            ImGui::Checkbox( "Dynamic Weather", &settings.DynamicWeather );
            ImGui::BeginDisabled( !settings.DynamicWeather );
            ImGui::SliderFloat( "Variety", &settings.WeatherVariety, 0.0f, 1.0f );
            ImGui::SliderFloat( "Bias", &settings.WeatherBias, -1.0f, 1.0f );
            ImGui::SetItemTooltip( "Shifts the overcast estimate: negative is clearer, positive gloomier." );
            ImGui::EndDisabled();

            if ( GSky* sky = Engine::GAPI->GetSky() ) {
                const WeatherDebugInfo info = sky->GetWeatherDebug();
                ImGui::Text( "Active: %s", info.Active ? "yes" : "no" );
                ImGui::Text( "Day counter: %.3f", info.DayCounter );
                ImGui::Text( "Calendar day k: %d", info.K );
                ImGui::Text( "Seed target: %.3f", info.SeedTarget );
                ImGui::Text( "Texture bias: %.3f", info.TextureBias );
                ImGui::Text( "Rain ramp: %.3f", info.RainRamp );
                ImGui::Text( "Overcast raw: %.3f", info.Raw );
                ImGui::Text( "Overcast: %.3f", info.Overcast );

                // UI-only override state, not persisted; pushed to GSky only when edited.
                static bool s_OverrideOn = false;
                static float s_OverrideValue = 0.5f;
                const bool toggled = ImGui::Checkbox( "Override overcast", &s_OverrideOn );
                ImGui::BeginDisabled( !s_OverrideOn );
                const bool moved = ImGui::SliderFloat( "Overcast", &s_OverrideValue, 0.0f, 1.0f );
                ImGui::EndDisabled();
                if ( toggled || moved ) sky->SetWeatherOverride( s_OverrideOn ? s_OverrideValue : -1.0f );
            }

            if ( ImGui::Button( "Next day" ) ) {
                oCGame* game = oCGame::GetGame();
                zCSkyController_Outdoor* sc = ( game && game->_zCSession_world ) ? game->_zCSession_world->GetSkyControllerOutdoor() : nullptr;
                if ( sc ) sc->SetDayCounter( sc->GetDayCounter() + 1.0f );
            }
            ImGui::SetItemTooltip( "Advances Gothic's day counter by one. No effect where the offset is unknown." );
            ImGui::PopID();
        }

        ImGui::SeparatorText( "Time of Day Color (D3D12)##AdvancedTimeOfDay" );
        {
            ImGui::PushID( "TimeOfDayColor" );
            ImGui::SliderFloat( "Strength", &settings.TimeOfDayColor, 0.0f, 2.0f, "%.2f" );
            if ( GSky* sky = Engine::GAPI->GetSky() ) {
                const TimeOfDayGrade& g = sky->GetTimeOfDayGrade();
                ImGui::Text( "Active: %s  (effective %.2f)", g.Active ? "yes" : "no", g.Strength );
                ImGui::Text( "Sun height: %.3f  Sun: %.0f K", g.SunHeight, g.Kelvin );
                ImGui::Text( "Sun tint: %.2f %.2f %.2f  x%.2f", g.SunTint.x, g.SunTint.y, g.SunTint.z, g.SunIntensityScale );
                ImGui::Text( "Haze: %.2f toward %.2f %.2f %.2f", g.FogWeight, g.FogChroma.x, g.FogChroma.y, g.FogChroma.z );
                ImGui::Text( "Sun glow: %.2f %.2f %.2f", g.SunGlow.x, g.SunGlow.y, g.SunGlow.z );
                ImGui::SliderFloat( "Sky coupling", &settings.SkyCoupling, 0.0f, 1.0f, "%.2f" );
                ImGui::SliderFloat( "Sun extinction", &settings.SunExtinction, 0.5f, 8.0f, "%.2f" );
                ImGui::SetItemTooltip( "Air-mass multiplier for the sun's light through the scattering sky (not saved).\n"
                    "Higher = redder, dimmer low sun. 1 = the dome's own optical depth." );
                ImGui::Text( "Sky coupling: %.2f  horizon luma %.3f", sky->GetSkyCoupling(), sky->GetSkyHorizonLuma() );
                ImGui::Text( "Transmittance: %.2f %.2f %.2f  hue weight %.2f  dim x%.2f", g.SkyTransmittance.x, g.SkyTransmittance.y,
                    g.SkyTransmittance.z, g.SkyHueWeight, g.SkyDim );
                ImGui::Text( "Glaze: azimuth lift %.2f  gain x%.2f  floor %.2f from %.0f", g.GlazeLift, g.GlazeGain, g.GlazeFloor,
                    g.GlazeFloorStart );

                // Moddable day kinds (TimeOfDay.ini)
                const auto& kinds = sky->GetDayKinds();
                if ( kinds.empty() ) {
                    ImGui::TextDisabled( "No TimeOfDay.ini day kinds for this world" );
                } else {
                    ImGui::Text( "Day kinds: %d from %s", static_cast<int>( kinds.size() ), sky->GetDayKindSource().c_str() );
                    ImGui::Text( "Today: kind %d, window weight %.2f, strength %.2f, night %.2f", g.DayKind, g.CustomWeight,
                        g.CustomStrength, g.NightTintWeight );
                    if ( g.CustomWeight > 0.0f ) {
                        ImGui::SameLine();
                        ImGui::ColorButton( "##DayKindColor", ImVec4( g.CustomColor.x, g.CustomColor.y, g.CustomColor.z, 1.0f ), ImGuiColorEditFlags_NoTooltip, ImVec2( 14, 14 ) );
                    }
                    int forced = sky->GetDayKindOverride();
                    if ( ImGui::InputInt( "Force day kind", &forced ) ) sky->SetDayKindOverride( forced < 0 ? -1 : forced );
                    ImGui::SetItemTooltip( "-1 = drawn per in-game day. Not saved." );
                }
                if ( ImGui::Button( "Reload TimeOfDay.ini" ) ) gapi->ReloadTimeOfDayTints();
            }
            ImGui::PopID();
        }

        ImGui::SeparatorText( "Depth of Field" );
        {
            ImGui::PushID( "DoFSettings" );
            ImGui::Checkbox( "Enabled", &settings.EnableDoF );
            ImGui::DragFloat( "Focus Range", &settings.DoFFocusRange, 50.0f, 500.0f, 50000.0f, "%.0f" );
            ImGui::SetItemTooltip( "Range around the auto-focus point that remains sharp." );
            const char* bokehOrBlurLabel = settings.DoFGaussBlur ? "Blur Radius" : "Bokeh Radius";
            ImGui::DragFloat( bokehOrBlurLabel, &settings.DoFBokehRadius, 0.5f, 1.0f, 32.0f, "%.1f" );
            ImGui::SetItemTooltip( "Size of the blur disc in pixels." );
            ImGui::DragFloat( "Max Blur", &settings.DoFMaxBlur, 0.5f, 1.0f, 32.0f, "%.1f" );
            ImGui::SetItemTooltip( "Maximum blur radius." );
            ImGui::Checkbox( "Simple Gaussian Blur", &settings.DoFGaussBlur );
            ImGui::SetItemTooltip( "Use a fast Gaussian blur instead of the full bokeh kernel (cheaper, ~3x fewer taps)." );
            ImGui::PopID();
        }

        ImGui::SeparatorText( "SkySettings" );
        auto& atmosphereSettings = gapi->GetSky()->GetAtmoshpereSettings();
        ImGui::DragFloat( "G", &atmosphereSettings.G, 0.01f );
        ImGui::SetItemTooltip( "Size of the Sun" );

        ImGui::DragFloat( "RayleightScaleDepth", &atmosphereSettings.RayleightScaleDepth, 0.01f, 0.1f );
        ImGui::DragFloat( "ESun", &atmosphereSettings.ESun, 0.1f, 0.2f );
        ImGui::SetItemTooltip( "Brightness of the sun" );

        ImGui::DragFloat( "InnerRadius", &atmosphereSettings.InnerRadius, 1.0f, 0.0f, 0.0f, "%.0f" );
        ImGui::SetItemTooltip( "Inner Radius of the fake-planet. This must be greater than SphereOffset.y" );

        ImGui::DragFloat( "OuterRadius", &atmosphereSettings.OuterRadius, 1.0f, 0.0f, 0.0f, "%.0f" );
        ImGui::SetItemTooltip( "Outer Radius of the fake-planet" );

        ImGui::DragFloat( "Km", &atmosphereSettings.Km, 0.0001f, 0.01f );
        ImGui::DragFloat( "Kr", &atmosphereSettings.Kr, 0.0001f, 0.01f );
        ImGui::InputInt( "Samples", &atmosphereSettings.Samples );
        ImGui::DragFloat3( "WaveLengths", &atmosphereSettings.WaveLengths.x, 0.01f );
        ImGui::DragFloat( "SphereOffset.y", &atmosphereSettings.SphereOffsetY, 1.0f, 0.0f, 0.0f, "%.0f" );
        ImGui::Checkbox( "ReplaceSunDirection", &settings.ReplaceSunDirection );
        ImGui::SetItemTooltip( "Outer Radius of the fake-planet" );


        ImGui::BeginDisabled( !settings.ReplaceSunDirection );

        ImGuizmoDirectionEdit( "LightDirection", atmosphereSettings.LightDirection );
        ImGui::SetItemTooltip( "The direction the sun should come from. Only active when ReplaceSunDirection is active.\nAlso useful to fix the sun in one position" );

        ImGui::EndDisabled();

        ImGui::ColorEdit3( "SunLightColor", &settings.SunLightColor.x );
        ImGui::SetItemTooltip( "Color of the sunlight" );

        ImGui::DragFloat( "SunLightStrength", &settings.SunLightStrength, 0.01f );
        ImGui::DragFloat( "SkyTimeScale", &atmosphereSettings.SkyTimeScale, 0.01f );
        ImGui::SetItemTooltip( "This makes the skys time pass slower or faster" );

    }
    ImGui::End();
}


void ImGuiShim::RenderAdvancedColumn2( GothicRendererSettings& settings, GothicAPI* gapi ) {
    if ( ImGui::Begin( "General", nullptr, ImGuiWindowFlags_NoCollapse ) ) {

#ifdef IS_DEV_BUILD
        ImGui::Text( "Version: %s", VERSION_NUMBER " - (" BUILD_DATE ")" );
#else
        ImGui::Text( "Version: %s", VERSION_NUMBER );
#endif
        
        ImGui::Checkbox( "Enable DebugLog", &settings.EnableDebugLog );
        ImGui::Checkbox( "Native UI renderer", &settings.NativeUIRenderer );
        ImGui::SetItemTooltip( "Draws Gothic's 2D UI through the batched native renderer.\nOff = the old fixed-function emulation, for comparison." );
        ImGui::Checkbox( "Toggle frame stats", &m_FrameStatisticsVisible );
        if ( ImGui::Button( "Save ZEN-Resources", ImVec2( ImGui::GetContentRegionAvail().x, 30.f ) ) ) {
            gapi->SaveCustomZENResources();
        }
        if ( ImGui::Button( "Load ZEN-Resources", ImVec2( ImGui::GetContentRegionAvail().x, 30.f ) ) ) {
            gapi->LoadCustomZENResources();
        }
        auto worldSettingsPath = Engine::GAPI->GetLoadedWorldSettingsPath(false);
        if (!worldSettingsPath.empty() && Toolbox::FileExists( worldSettingsPath ) ) {
            const bool shouldDelete = ImGui::Button( "Delete World-Settings", ImVec2( ImGui::GetContentRegionAvail().x, 30.f ) );
            ImGui::SetItemTooltip("Delete the world-settings file for the current world.\nThe current values will be saved into the global settings file.");
            if ( shouldDelete ) {
                std::error_code ec;
                std::filesystem::remove(worldSettingsPath, ec);
                Engine::GAPI->SaveRendererWorldSettings(settings, MENU_SETTINGS_FILE);
            }
        }
        if ( ImGui::Button( "Reset Settings", ImVec2( ImGui::GetContentRegionAvail().x, 30.f ) ) ) {
            settings.ResetToDeviceDefaults();
            Engine::GraphicsEngine->ReloadShaders( ShaderCategory::All );
        }
        ImGui::SetItemTooltip( "Reset all settings to their default values." );
        if ( ImGui::Button( "Reload all Shaders", ImVec2( ImGui::GetContentRegionAvail().x, 30.f ) ) ) {
            Engine::GraphicsEngine->ReloadShaders( ShaderCategory::All );
        }

        ImGui::Separator();
        ImGui::Checkbox( "DisableRendering", &settings.DisableRendering );
        ImGui::SliderInt( "SectionDrawRadius", &settings.SectionDrawRadius, 0, 20, "%d", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        ImGui::SliderInt( "Draw WorldMesh", &settings.DrawWorldMesh, 0, 3 );

        ImGui::Checkbox( "Draw VOBs", &settings.DrawVOBs );
        ImGui::Checkbox( "Draw Dynamic Vobs", &settings.DrawDynamicVOBs );
        ImGui::SliderFloat( "OutdoorVobDrawRadius", &settings.OutdoorVobDrawRadius, 1.0f, 100000.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        ImGui::SliderFloat( "IndoorVobDrawRadius", &settings.IndoorVobDrawRadius, 1.0f, 100000.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        ImGui::SliderFloat( "OutdoorSmallVobRadius", &settings.OutdoorSmallVobDrawRadius, 1.0f, 100000.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );

        ImGui::Checkbox( "Synchronous mesh extraction", &settings.SynchronousMeshExtraction );
        ImGui::SetItemTooltip( "Debug: extract VOB, attachment, skeletal and world meshes on the calling thread\n"
            "instead of worker threads. Causes hitches; use to rule out threading races.\n"
            "Applies to extractions started after the change." );

        ImGui::Checkbox( "Draw Skeletal Meshes", &settings.DrawSkeletalMeshes );
        ImGui::BeginDisabled( !settings.DrawSkeletalMeshes );
        ImGui::SliderFloat( "SkeletalMeshDrawRadius", &settings.SkeletalMeshDrawRadius, 0.0f, 18000.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        ImGui::SetItemTooltip( "Draw distance for NPCs" );
        ImGui::Checkbox( "GPU morph fold", &settings.UseGpuMorphFold );
        ImGui::SetItemTooltip( "Fold morph attachments (heads, bow draw meshes) in a compute shader instead of\n"
            "deforming them on the CPU and re-uploading the vertex stream every animation frame.\n"
            "Takes effect after a restart: it also decides how the morph vertex buffers are created.\n"
            "Ignored on a backend with no fold pipeline (D3D11 today)." );
        ImGui::Checkbox( "GPU upload rings (ReBAR)", &settings.UseGpuUploadRings );
        ImGui::SetItemTooltip( "D3D12/Vulkan: keep the per-frame instance rings (VOB/shadow/particle/decal instances,\n"
            "lights, skinning, cull records) in CPU-writable VRAM (GPU_UPLOAD / ReBAR) so the GPU stops reading\n"
            "them over PCIe. Needs Resizable BAR on D3D12.\n"
            "Takes effect after a restart. See Log.txt for which heap the rings got." );
        ImGui::Indent();
        ImGui::Checkbox( "ReBAR: constant buffers", &settings.UseGpuUploadConstants );
        ImGui::SetItemTooltip( "Same, for the per-frame root constant buffers (shadow, fog, sky, water, motion, lights).\n"
            "Takes effect after a restart." );
        ImGui::Checkbox( "ReBAR: UI/FX/line vertices", &settings.UseGpuUploadVertices );
        ImGui::SetItemTooltip( "Same, for the per-frame UI, effect and line vertex streams.\n"
            "Takes effect after a restart." );
        ImGui::Checkbox( "ReBAR: indirect draw arguments", &settings.UseGpuUploadDrawArgs );
        ImGui::SetItemTooltip( "D3D12 only: same, for the CPU-built ExecuteIndirect argument rings.\n"
            "Ignored on Vulkan, which reads them back on the CPU for replayed draws. Takes effect after a restart." );
        ImGui::Unindent();
        // NVIDIA only: the layer and its address-space cost exist only with NVIDIA's Vulkan driver.
        if ( Engine::GraphicsEngine->GetDeviceCapabilities().VendorId == 0x10DE ) {
            ImGui::Checkbox( "Vulkan: native present (no DXGI layer)", &settings.VulkanNoNvPresentLayer );
            ImGui::SetItemTooltip( "Vulkan on NVIDIA: keeps the driver's \"layered on DXGI\" present layer (VK_LAYER_NV_present)\n"
                "out of the game. That layer presents through its own Direct3D device, which in this 32-bit game\n"
                "also maps the driver's shader cache and can run the game out of memory at high resolutions.\n"
                "Try it if Vulkan crashes; windowed frame pacing may differ. Same as -VKNONVPRESENT.\n"
                "Takes effect after a restart." );
        }
        ImGui::Checkbox( "Direct static buffer writes (iGPU)", &settings.UseUmaDirectBufferWrites );
        ImGui::SetItemTooltip( "D3D12/Vulkan, integrated GPUs only: static mesh buffers are written in place in\n"
            "CPU-visible GPU memory instead of through a staging buffer and a copy-queue upload.\n"
            "Ignored on discrete GPUs. Takes effect after a restart. See Log.txt for whether it is active." );
        if ( ImGui::Checkbox( "Texture streaming", &settings.TextureStreaming ) && !settings.TextureStreaming ) {
            TextureStreamer::Flush();
        }
        ImGui::SetItemTooltip( "D3D12/Vulkan: load world, VOB and NPC textures from the compiled .TEX files on our own\n"
            "worker threads instead of through ZENGIN's texture cache. Small mips first, then the full chain.\n"
            "Live; the thread count applies to a fresh start." );
        if ( settings.TextureStreaming ) {
            ImGui::Indent();
            ImGui::SliderInt( "Streaming threads", &settings.TextureStreamingThreads, 1, 8 );
            ImGui::SliderInt( "Full-res budget (MB)", &settings.TextureStreamingBudgetMB, 64, 8192 );
            ImGui::Checkbox( "Tiled textures (>= 1024)", &settings.TextureStreamingTiles );
            ImGui::SetItemTooltip( "Large textures keep only the mips that are drawn; mips are added or dropped one by one\n"
                "instead of reloading the texture. Applies to textures loaded from now on." );
            const TextureStreamer::Stats st = TextureStreamer::GetStats();
            ImGui::Text( "%u textures, %u full (%.0f MB), %u not ours", st.Entries, st.FullResident, st.FullBytes / 1048576.0, st.Unsupported );
            ImGui::Text( "queued %u low / %u full, loaded %llu low / %llu full (avg %.2f ms), evicted %llu",
                st.QueuedLow, st.QueuedFull, st.LoadedLowTotal, st.LoadedFullTotal, st.AvgFullLoadMs, st.EvictedTotal );
            ImGui::Text( "mip feedback %s: %u textures sized by it, %llu trimmed", st.FeedbackActive ? "on" : "off",
                st.WithFeedback, st.TrimmedTotal );
            ImGui::Text( "tiled: %u textures, %llu grown in place", st.Tiled, st.GrownTotal );
            ImGui::Unindent();
        }
        {
            static const char* const kZstdModes[] = { "Off (DDS only)", "CPU decode", "DirectStorage" };
            ImGui::Combo( "Zstd textures (.ZTX)", &settings.ZstdTextures, kZstdModes, IM_ARRAYSIZE( kZstdModes ) );
            ImGui::SetItemTooltip( "Replacement maps stored as GZTX .ZTX files (TexZstd converter) load instead of the .DDS of the\n"
                "same name. DirectStorage: D3D12 reads loose files with GPU zstd + GACL unshuffle; VDF entries,\n"
                "Vulkan and D3D11 decode on the CPU. Applies to textures loaded from now on. -NOZTX / -NODSTORAGE." );
        }
        ImGui::Checkbox( "Load nearest textures first", &settings.TextureLoadNearFirst );
        ImGui::SetItemTooltip( "D3D12/Vulkan: when many textures are missing at once (after a teleport or loading a game),\n"
            "the ones on the nearest objects load first. Applies to ZENGIN loading and to texture streaming." );
        ImGui::SliderFloat( "Texture loading per frame (ms)", &settings.TextureLoadBudgetMs, 0.0f, 50.0f, "%.1f" );
        ImGui::SetItemTooltip( "D3D12/Vulkan: how long a frame may spend loading new world and VOB textures; the rest waits\n"
            "for the next frames (they draw untextured until then). 0 = no limit. Ignored on save/load screens." );
        if ( const TextureLoadPriority::Stats tl = TextureLoadPriority::GetStats(); tl.LoadedTotal ) {
            ImGui::Text( "texture loads %llu, %u waiting, %.2f ms average", tl.LoadedTotal, tl.DeferredFrame, tl.AvgLoadMs );
        }
        // Both of these only describe the CPU deform, which the fold replaces outright.
        ImGui::BeginDisabled( MorphGpu::IsActive() );
        ImGui::Checkbox( "Reimplemented morph blend", &settings.UseReimplementedMorphBlend );
        ImGui::SetItemTooltip( "Fold morph attachments (heads, bow draw meshes) with our own blend instead of\n"
            "ZENGIN's CalcVertPositions. Same result; this is the A/B for moving it to the GPU.\n"
            "Ignored while 'Verify morph blend' is on, and while the GPU fold is active." );
        ImGui::Checkbox( "Verify morph blend", &settings.VerifyMorphBlend );
        ImGui::SetItemTooltip( "Run BOTH deforms and log the worst deviation every 300 frames.\n"
            "Slower than either path, and always draws the engine's result." );
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::Checkbox( "Draw Mobs", &settings.DrawMobs );

        ImGui::Checkbox( "Draw ParticleEffects", &settings.DrawParticleEffects );
        ImGui::BeginDisabled( !settings.DrawParticleEffects );
        ImGui::SliderFloat( "VisualFXDrawRadius", &settings.VisualFXDrawRadius, 0.0f, 50000.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        ImGui::SetItemTooltip( "Draw distance for Special effects, like torches, spells, campfires..." );
        ImGui::EndDisabled();

        ImGui::SliderFloat( "VobLodDrawRadius", &settings.VobLodDrawRadius, 0.0f, 50000.0f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        ImGui::SetItemTooltip( "D3D12 only. Distance past which static VOBs switch to their reduced\n"
            "progressive-mesh LOD. 0 disables it. Works with GPU VOB culling either way:\n"
            "the per-instance near/far split comes from the cull compute shader when that\n"
            "is on, and from the CPU instance upload when it is off." );

        ImGui::Checkbox( "Optimize meshes on load", &settings.EnableMeshOptimization );
        ImGui::SetItemTooltip( "Reorder world-section and VOB geometry for GPU vertex-cache/fetch locality\n"
            "when it is first converted. This is most of what makes a big world slow to load;\n"
            "turning it off trades some runtime GPU cost for faster loading. Also gates shadow-\n"
            "index and LOD building below, since both ride the same pass. A world/VOB already\n"
            "optimized this session is remembered regardless, so this only affects the FIRST\n"
            "time each one loads. Takes effect on the next world load." );
        ImGui::BeginDisabled( !settings.EnableMeshOptimization );
        ImGui::Checkbox( "Build shadow index buffers", &settings.EnableShadowIndexBuffers );
        ImGui::SetItemTooltip( "Weld a separate, smaller index buffer for shadow passes. Off falls back to\n"
            "the render index buffer for shadows (more vertex work in the shadow pass, no\n"
            "visual change) and skips one buffer per sub-mesh. Takes effect on the next world load." );

        ImGui::CheckboxFlags( "Cache on disk##MeshOptCacheDisk", &settings.MeshOptimizeCacheFlags, GothicRendererSettings::MOC_DISK );
        ImGui::SetItemTooltip( "Remember already-optimized meshes in system\\GD3D11\\cache\\meshes.db so a\n"
            "world/VOB that has been loaded before, even in an earlier session, skips this pass\n"
            "entirely. Off skips reading and writing that file. Takes effect on the next lookup." );
        ImGui::SameLine();
        ImGui::CheckboxFlags( "Cache in memory##MeshOptCacheMemory", &settings.MeshOptimizeCacheFlags, GothicRendererSettings::MOC_MEMORY );
        ImGui::SetItemTooltip( "Also remember already-optimized meshes in RAM for the duration of the current\n"
            "world load, so re-converting the same mesh twice in one load (shared VOB visuals,\n"
            "e.g.) skips the disk read too. Never kept beyond one load regardless of this setting,\n"
            "to avoid growing unbounded over a long play session in this 32-bit process, and capped\n"
            "at a fixed RAM budget even within one load so a single huge world can't do the same.\n"
            "Takes effect on the next world load." );
        ImGui::EndDisabled();

        ImGui::Checkbox( "Cache converted world meshes", &settings.WorldMeshCache );
        ImGui::SetItemTooltip( "Keep the finished world meshes (welded, tangents, optimized, clustered) in\n"
            "system\\GD3D11\\cache\\worldmesh_<mod>.db, one file per mod, so a world loaded before\n"
            "skips that work on later loads. Off neither reads nor writes the file.\n"
            "Takes effect on the next world load." );

        ImGui::Checkbox( "Create missing texture mips", &settings.CreateMissingMips );
        ImGui::SetItemTooltip( "World textures of 512 pixels and more that a mod stores without smaller versions (mips) get\n"
            "them in the background, kept in system\\GD3D11\\cache\\texmips.db (up to 256 MB). Less shimmer and\n"
            "bandwidth, and Texture Quality can shrink them. Applies to textures loaded from now on." );

        // ImGui::Checkbox( "Draw Sky", &settings.DrawSky );
        if ( ImGui::Checkbox( "Draw Fog", &settings.DrawFog ) ) {
            if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                Engine::GraphicsEngine->ReloadShaders( ShaderCategory::Other );
            }
        }
        ImGui::SetItemTooltip( "Changing this will reload shaders." );

        ImGui::BeginDisabled( !settings.DrawFog );
        {
            ImGui::SameLine();
            ImGui::Checkbox( "Render FogZones", &settings.EnableFogZoneVolumes );
            ImGui::SetItemTooltip( "Gothic's fog zones drawn as drifting mist, visible from outside the zone.\n"
                "Density, speed and distance: Sky window, Fog Zones." );

            // caution, FogRange is reduced by 0.5f (secScale - 0.5f) in D3D11PFX_HeightFog
            ImGui::SliderFloat( "Fog Range", &settings.FogRange, 0.50f, 50.0f, "%.2f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "Distance of the height fog, as a multiple of Gothic's fog range.\n"
                "Capped by the section draw radius: the fog never ends beyond the drawn world." );
            ImGui::EndDisabled();
        }

        ImGui::Checkbox( "HDR", &settings.EnableHDR );

        ImGui::DragFloat( "Exposure", &settings.Exposure, 0.01f, 0.0f, 8.0f, "%.2f" );

        constexpr ListItem<int> hdrToneMapValues[] = {
            {"ToneMap_jafEq4", 0},
            {"Uncharted2Tonemap", 1},
            {"ACESFilmTonemap", 2},
            {"PerceptualQuantizerTonemap", 3},
            {"ToneMap_Simple", 4},
            {"ACESFittedTonemap", 5},
            {"AgXTonemap", 6},
        };

        ImGui::BeginDisabled( !settings.EnableHDR );
        if ( ImComboBox( "HDR ToneMap", hdrToneMapValues, reinterpret_cast<int*>(&settings.HDRToneMap), []
        {
            if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                Engine::GraphicsEngine->ReloadShaders( ShaderCategory::Tonemapping );
            }
        } ) ) {
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();

        // --- Dynamic exposure (D3D12 backend only) -----------------------------------------------------
        // The auto-exposure meter (CS_LumReduce/CS_LumAdapt) measures average scene luminance and Tonemap.hlsl
        // divides by it, which on its own normalizes EVERY scene to the same brightness — the reason an unlit
        // cave used to come out as bright as daylight. These knobs bound that.
        ImGui::SeparatorText( "Auto Exposure (D3D12)##AdvancedAutoExposure" );
        ImGui::DragFloat( "AutoExposureStrength", &settings.AutoExposureStrength, 0.01f, 0.0f, 1.0f, "%.2f" );
        ImGui::SetItemTooltip( "D3D12 only. How much of the measured brightness difference the auto-exposure\n"
                               "corrects for.\n"
                               "1 = full normalization: every scene, including a dark cave, is pushed to the\n"
                               "    target brightness.\n"
                               "0 = auto-exposure off; only the manual Exposure slider applies.\n"
                               "In between, dark scenes stay dark - just less extremely so." );
        ImGui::DragFloat( "AutoExposureMiddleGray", &settings.AutoExposureMiddleGray, 0.005f, 0.01f, 1.0f, "%.3f" );
        ImGui::SetItemTooltip( "D3D12 only. The average linear luminance the auto-exposure aims the scene at.\n"
                               "0.18 is the classic photographic value. Higher = brighter overall image.\n"
                               "This is NOT HDRMiddleGray, which is calibrated for the D3D11 tonemap curves." );
        ImGui::DragFloat( "AutoExposureMin", &settings.AutoExposureMin, 0.01f, 0.0f, 8.0f, "%.2f" );
        ImGui::SetItemTooltip( "D3D12 only. Lower limit on the exposure multiplier auto-exposure may apply.\n"
                               "Raise toward 1.0 to stop bright scenes from being darkened." );
        ImGui::DragFloat( "AutoExposureMax", &settings.AutoExposureMax, 0.01f, 0.0f, 8.0f, "%.2f" );
        ImGui::SetItemTooltip( "D3D12 only. Upper limit on the exposure multiplier auto-exposure may apply.\n"
                               "This is the hard cap on how far a dark interior can be brightened; lower it\n"
                               "toward 1.0 if caves and nights still read too bright." );
        ImGui::DragFloat( "AutoExposureDarkCap", &settings.AutoExposureDarkCap, 0.01f, 1.0f, 16.0f, "%.2f" );
        ImGui::SetItemTooltip( "D3D12 and D3D11 HDR. How much darker than the target a scene may meter and still be\n"
                               "brightened by auto-exposure; anything darker stays dark. 1 = never brighten dark\n"
                               "scenes. _SUB fog zones are never brightened back up." );
        ImGui::DragFloat( "AutoExposureSpeed", &settings.AutoExposureSpeed, 0.01f, 0.0f, 8.0f, "%.2f" );
        ImGui::SetItemTooltip( "D3D12 only. How fast the eye adapts to a new brightness (Pattanaik tau).\n"
                               "Higher = snappier, lower = a longer transition when entering a cave." );

        // --- Real HDR display output (ST.2084 scanout; D3D12 backend only) -----------------------------
        ImGui::SeparatorText( "HDR Display Output" );
        if ( ImGui::Checkbox( "HDR Monitor Output", &settings.HDR_Monitor ) ) {
            // The swapchain colour space + the display-buffer format are decided at device/swapchain setup,
            // so this only takes effect on the next launch (same as the GraphicsAPI switch).
        }
        ImGui::SameLine();
        ImGui::TextDisabled( "(restart required)" );

        float detectedMax = 0.0f, detectedMin = 0.0f, detectedMaxFullFrame = 0.0f;
        const bool hdrActive = Engine::GraphicsEngine
            && Engine::GraphicsEngine->GetHdrOutputInfo( detectedMax, detectedMin, detectedMaxFullFrame );
        if ( hdrActive ) {
            ImGui::Text( "Active. Monitor reports %.0f nits peak (%.0f full-frame, %.4f black).",
                detectedMax, detectedMaxFullFrame, detectedMin );
        } else if ( settings.HDR_Monitor ) {
            ImGui::TextDisabled( "Not active (needs the D3D12 backend and an HDR-enabled display in Windows)." );
        } else {
            ImGui::TextDisabled( "Disabled - the SDR tonemapper is in use." );
        }

        ImGui::BeginDisabled( !settings.HDR_Monitor );
        ImGui::Checkbox( "Auto Max Brightness (use monitor metadata)", &settings.HDR_AutoMaxBrightness );
        ImGui::BeginDisabled( settings.HDR_AutoMaxBrightness );
        ImGui::SliderFloat( "HDR Max Brightness", &settings.HDR_MaxBrightness, 400.0f, 2000.0f, "%.0f nits",
            ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        ImGui::EndDisabled();
        if ( ImGui::IsItemHovered() ) {
            ImGui::SetTooltip( "Peak luminance the highlight roll-off targets. Monitor-reported metadata is\n"
                "frequently wrong - lower this until the brightest highlights stop clipping." );
        }
        ImGui::SliderFloat( "Paper White / UI Brightness", &settings.HDR_PaperWhite, 80.0f, 500.0f, "%.0f nits",
            ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
        if ( ImGui::IsItemHovered() ) {
            ImGui::SetTooltip( "Nit level that SDR white maps to. Sets the brightness of the HUD/menus and of\n"
                "diffuse-white surfaces; the headroom above it is what highlights get to use." );
        }
        ImGui::EndDisabled();

        ImGui::Checkbox( "Bloom", &settings.EnableBloom );
        ImGui::BeginDisabled( !settings.EnableBloom );
        {
            ImGui::DragFloat( "Bloom Threshold", &settings.BloomThreshold, 0.01f, 0.0f, 10.0f, "%.2f" );
            ImGui::DragFloat( "Bloom Strength", &settings.BloomStrength, 0.01f, 0.0f, 10.0f, "%.2f" );
            ImGui::DragFloat( "Bloom Knee", &settings.BloomKnee, 0.01f, 0.0f, 1.0f, "%.2f" );
            ImGui::DragFloat( "Bloom Radius", &settings.BloomRadius, 0.01f, 0.0f, 5.0f, "%.2f" );
        }
        ImGui::EndDisabled();

        ImGui::Checkbox( "DynamicLighting", &settings.EnableDynamicLighting );
        ImGui::BeginDisabled( !settings.EnableDynamicLighting );
        {
            constexpr ListItem<GothicRendererSettings::EPointLightShadowMode> dynamicShadowValues[] = {
                { "Off", GothicRendererSettings::EPointLightShadowMode::PLS_DISABLED, nullptr },
                { "Static", GothicRendererSettings::EPointLightShadowMode::PLS_STATIC_ONLY, nullptr },
                { "Dynamic Update", GothicRendererSettings::EPointLightShadowMode::PLS_UPDATE_DYNAMIC, nullptr },
                { "Full", GothicRendererSettings::EPointLightShadowMode::PLS_FULL, "Very expensive. Don't use unless you encounter visual bugs." },
            };

            if ( ImComboBox( "##DynamicShadows", dynamicShadowValues, &settings.EnablePointlightShadows, [] {} ) ) {
                ImGui::EndCombo();
            }

            ImGui::EndDisabled();
        }
        ImGui::Checkbox( "Allow Pointlights self-shadowing", &settings.AllowSelfShadowingPointlights );
        ImGui::SetItemTooltip("Lets things like torches and lights from players also cast shadow for players.");

        ImGui::Text( "Pointlight Shadows From" );
        ImGui::SetItemTooltip("Which categories of point light are allowed to cast shadows from VOBs/NPCs, not\n"
            "just the world mesh. Untick a category to keep it restricted to cheap world-mesh-only\n"
            "shadows (or none, for Particle FX below its default).");
        ImGui::CheckboxFlags( "Dynamic Lights##CasterDynamic", &settings.PointlightShadowCasterFlags, GothicRendererSettings::PLSC_DYNAMIC_LIGHTS );
        ImGui::SameLine();
        ImGui::CheckboxFlags( "Static Lights##CasterStatic", &settings.PointlightShadowCasterFlags, GothicRendererSettings::PLSC_STATIC_LIGHTS );
        ImGui::SetItemTooltip("Lets IsStatic() lights (Gothic's 10-30-per-room atmospheric fill lights included)\n"
            "cast VOB/NPC shadows too, instead of staying on the cheap world-mesh-only/cached path.\n"
            "Can cost noticeably more with many static lights in a scene.");
        ImGui::SameLine();
        ImGui::CheckboxFlags( "Particle FX##CasterPfx", &settings.PointlightShadowCasterFlags, GothicRendererSettings::PLSC_PARTICLE_FX );
        ImGui::SetItemTooltip("Lets torches, campfires and spell-effect lights cast shadows from VOBs/NPCs,\n"
            "not just the world mesh. These lights can't always tell which vob is carrying them, so\n"
            "enabling this may bring back a large self-shadow on whatever an attached light is mounted\n"
            "on (e.g. a belt-worn torch shadowing the player).");

        ImGui::SliderInt( "Static shadow cubes", &settings.PointlightShadowStaticCubes, 0, 1020, settings.PointlightShadowStaticCubes ? "%d" : "Auto" );
        ImGui::SetItemTooltip( "D3D12/Vulkan: how many lights keep a cached shadow of the world and static objects.\n"
            "Auto: 170 on integrated GPUs, 340 below 6 GB of VRAM, 680 below 12 GB, 1020 above.\n"
            "Rounded up to pages of 170 cubes, 8 MB of video memory each." );
        ImGui::SliderInt( "Dynamic shadow cubes", &settings.PointlightShadowDynamicCubes, 0, 252, settings.PointlightShadowDynamicCubes ? "%d" : "Auto" );
        ImGui::SetItemTooltip( "D3D12/Vulkan: how many lights at once also cast shadows of moving characters.\n"
            "Auto: 42 on integrated GPUs, 84 below 12 GB of VRAM, 126 above.\n"
            "Rounded up to pages of 42 cubes, 8 MB of video memory each." );
        ImGui::Checkbox( "Unshadowed lights bleed", &settings.UnshadowedPointlightsBleed );
        ImGui::SetItemTooltip( "Skip the range clamp on lights without a shadow cube: no pop-in, but wall bleed." );

        ImGui::Checkbox( "Static light far field", &settings.StaticLightFarField );
        ImGui::SetItemTooltip( "Static lights beyond the near radius come from the load-time bake (StaticLightFarField)." );
        ImGui::DragFloat( "Far field near radius", &settings.StaticLightNearRadius, 10.0f, 500.0f, 20000.0f, "%.0f" );
        ImGui::DragFloat( "Far field fade width", &settings.StaticLightFadeWidth, 10.0f, 100.0f, 10000.0f, "%.0f" );
        ImGui::Checkbox( "Far field: baked only", &settings.StaticLightBakedOnly );
        ImGui::SetItemTooltip( "Baked lights shade world and static VOBs from the bake at every distance and get no shadow\n"
            "cubes. NPCs, grass and decals keep them as unshadowed lights." );
        if ( ImGui::Button( "Rebake far field (ignore cache)" ) ) GetStaticLightFarField().RequestRebake();

        ImGui::Checkbox( "Disable static Pointlights", &settings.DisableStaticPointlights );
        ImGui::SetItemTooltip("Drops every static light from the scene.\n"
            "Gothic fills rooms and caves with 10-30 co-located 'atmospheric' static lights that only raise the\n"
            "ambient level; with HDR output they stack up and make interiors far too bright.");

        ImGui::Text( "Specular Highlights" );
        ImGui::SetItemTooltip("Some players find specular highlights (bright glints on lit surfaces) visually\n"
            "distracting. Untick a category to keep its diffuse lighting but drop its specular highlight.");
        ImGui::CheckboxFlags( "Sun##SpecSun", &settings.SpecularHighlightsFlags, GothicRendererSettings::SH_SUN );
        ImGui::SameLine();
        ImGui::CheckboxFlags( "Pointlights##SpecPointlights", &settings.SpecularHighlightsFlags, GothicRendererSettings::SH_POINTLIGHTS );
        ImGui::SameLine();
        ImGui::CheckboxFlags( "Atmospheric Lights##SpecAtmospheric", &settings.SpecularHighlightsFlags, GothicRendererSettings::SH_ATMOSPHERIC );
        ImGui::SetItemTooltip("The static, co-located fill lights Gothic pre-places to brighten rooms/caves.");

        // ImGui::Checkbox("FastShadows", &settings.FastShadows );	
        ImGui::Checkbox( "DrawShadowGeometry", &settings.DrawShadowGeometry );
        if ( settings.RendererMode != GothicRendererSettings::RM_ForwardPlus) {
            ImGui::Checkbox( "DoZPrepass", &settings.DoZPrepass );
            ImGui::SetItemTooltip("Perform a lightweight Z Prepass.\nMIGHT improve performance on low bandwidth devices.");
        }
        ImGui::Checkbox( "VSync", &settings.EnableVSync );
        ImGui::Checkbox( "OcclusionCulling", &settings.EnableOcclusionCulling );
        ImGui::Checkbox( "Sort RenderQueue", &settings.SortRenderQueue );
        ImGui::Checkbox( "Draw Threaded", &settings.DrawThreaded );
        ImGui::Checkbox( "AtmosphericScattering", &settings.AtmosphericScattering );
        ImGui::Checkbox( "SkeletalVertexNormals", &settings.ShowSkeletalVertexNormals );

        // Resolutions are restricted to these five power-of-two steps — 8192 is the hard ceiling on both
        // backends/feature levels (a 16384 cascade slice is ~1GB, not worth the VRAM for a shadow map).
        constexpr ListItem<int> shadowMapSizes[] = {
          {"512", 512},
          {"1024", 1024},
          {"2048", 2048},
          {"4096", 4096},
          {"8192", 8192},
        };

        ImGui::Checkbox( "Enable Shadows", &settings.EnableShadows );
        ImGui::BeginDisabled( !settings.EnableShadows );
        { 
            ImGui::Checkbox( "Fast Shadows", &settings.FastShadows );
            ImGui::SetItemTooltip( "Renders only static world meshes" );
            ImGui::Checkbox( "Fixed shadow update", &settings.SmoothShadowCameraUpdate );
            ImGui::SetItemTooltip( "on: Higher values mean more frequent shadow position updates.\noff: real-time shadow updates." );
            ImGui::DragFloat( "Fixed shadow frequency", &settings.SmoothShadowFrequency, 200.0f, 1, 20000.f, "%.0f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "on: Higher values mean more frequent shadow position updates.\noff: real-time shadow updates." );

            if ( ImComboBox( "ShadowmapSize", shadowMapSizes, (int*)(&settings.ShadowMapSize), []() { 
                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    Engine::GraphicsEngine->ReloadShaders( ShaderCategory::LightsAndShadows );
                }
                } ) ) {
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip( "Changing this will reload shaders." );

            ImGui::DragFloat( "Shadow Distance", &settings.WorldShadowRangeScale, 0.01f, 0.00f, 10.0f, "%.2f" );
            ImGui::SetItemTooltip( "Larger values produce less detailed shadows\nEffective Distance: %.0f", 12000 * settings.WorldShadowRangeScale );

            constexpr int max_cascaded_supported = MAX_CSM_CASCADES;

            settings.NumShadowCascades = std::clamp( settings.NumShadowCascades, 1, max_cascaded_supported );
            if ( settings.DebugSettings.ShadowCascades.Lambda < 0.00001f ) {
                settings.DebugSettings.ShadowCascades.Lambda = D3D11ShadowMap::lambdaBiasTable[settings.NumShadowCascades].lambda;
                settings.DebugSettings.ShadowCascades.Bias = D3D11ShadowMap::lambdaBiasTable[settings.NumShadowCascades].bias;
            }
            if ( ImGui::SliderInt( "Shadow Cascade count", &settings.NumShadowCascades, 1, max_cascaded_supported, "%d", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput) ) {
                settings.NumShadowCascades = std::clamp( settings.NumShadowCascades, 1, max_cascaded_supported );
                settings.DebugSettings.ShadowCascades.Lambda = D3D11ShadowMap::lambdaBiasTable[settings.NumShadowCascades].lambda;
                settings.DebugSettings.ShadowCascades.Bias = D3D11ShadowMap::lambdaBiasTable[settings.NumShadowCascades].bias;
                settings.ApplyFeatureLevel10Downgrades();

                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    Engine::GraphicsEngine->ReloadShaders( ShaderCategory::LightsAndShadows );
                }
            }
            ImGui::SetItemTooltip( "Changing this will reload shaders." );

            ImGui::BeginDisabled( settings.NumShadowCascades <= 1 );
            {
                constexpr ListItem<GothicRendererSettings::E_ShadowFrustumCulling> shadowFrustumCullingModes[] = {
                    {"Disabled", GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_DISABLED},
                    {"Conservative", GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_CONSERVATIVE},
                    {"Aggressive", GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_AGGRESSIVE},
                };
                if ( ImComboBox( "Shadow Frustum Culling Mode", shadowFrustumCullingModes, &settings.ShadowFrustumCullingMode ) ) {
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip( "Improve performance by ignoring non-visible models" );
                ImGui::EndDisabled();
            }

            {
                constexpr ListItem<GothicRendererSettings::E_ShadowFilterMode> shadowFilterModes[] = {
                    {"Disabled", GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_DISABLED},
                    {"Simple", GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_SIMPLE},
                    {"PCSS", GothicRendererSettings::E_ShadowFilterMode::SHADOW_FILTER_PCSS},
                };
                if ( ImComboBox( "Shadow filtering", shadowFilterModes, &settings.ShadowFilterMode, []() {
                    if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                        Engine::GraphicsEngine->ReloadShaders( ShaderCategory::LightsAndShadows );
                    }
                    } ) ) {
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip( "Changing this will reload shaders." );
            }
            settings.ShadowCascadePCFLimit = std::clamp( settings.ShadowCascadePCFLimit, 1, settings.NumShadowCascades );
            if ( ImGui::SliderInt( "Soft shadow limit", &settings.ShadowCascadePCFLimit, 1, settings.NumShadowCascades, "%d", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput ) ) {
                settings.ShadowCascadePCFLimit = std::clamp( settings.ShadowCascadePCFLimit, 1, settings.NumShadowCascades );
                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    Engine::GraphicsEngine->ReloadShaders( ShaderCategory::LightsAndShadows );
                }
            }
            ImGui::SetItemTooltip( "Which shadow cascades should be filtered using '16xPCF'.\nChanging this will reload shaders." );
            
            ImGui::DragFloat( "ShadowStrength", &settings.ShadowStrength, 0.01f, 0.01f, 5.0f, "%.2f" );
            ImGui::DragFloat( "ShadowSoftness", &settings.ShadowSoftness, 0.05f, 0.2f, 8.0f, "%.2f" );
            ImGui::SetItemTooltip( "PCF kernel scale (1.0=sharp default, <1.0=sharper, >1.0=softer)" );
            ImGui::DragFloat( "PCSSLightSize", &settings.PCSSLightSize, 0.002f, 0.005f, 0.5f, "%.3f" );
            ImGui::SetItemTooltip( "PCSS light radius in shadow UV space. Higher values increase contact hardening and penumbra growth." );
            ImGui::DragFloat( "ShadowAOStrength", &settings.ShadowAOStrength, 0.01f, -5.0f, 2.0f, "%.2f" );
            ImGui::DragFloat( "WorldAOStrength", &settings.WorldAOStrength, 0.01f, -5.0f, 2.0f, "%.2f" );
            ImGui::EndDisabled();
        }

        // Sky image-based lighting — the D3D12 indirect-light term. Deliberately OUTSIDE the shadow block's
        // BeginDisabled/EndDisabled: it is ambient lighting and stays live with shadows switched off. Sits here
        // rather than under Atmosphere because both knobs act on the same term ShadowStrength scales.
        ImGui::SeparatorText( "Sky Lighting (D3D12)##AdvancedSkyIbl" );
        ImGui::DragFloat( "SkyIblIntensity", &settings.SkyIblIntensity, 0.02f, 0.0f, 5.0f, "%.2f" );
        ImGui::SetItemTooltip( "D3D12 only. Scales the sky image-based indirect light (diffuse irradiance +\n"
            "prefiltered specular) that replaced the flat ambient term. Multiplies with\n"
            "ShadowStrength; 1.0 is neutral. 0 disables the IBL and falls back to the flat\n"
            "ambient, which has no indirect specular at all (metals go black off-sun)." );
        ImGui::DragFloat( "SkyOcclusionStrength", &settings.SkyOcclusionStrength, 0.01f, 0.0f, 1.0f, "%.2f" );
        ImGui::SetItemTooltip( "D3D12 only. Where the sky is blocked the IBL hands over to the flat ambient.\n"
            "Roofs and cave ceilings are found through the rain occlusion map; this knob\n"
            "additionally lets Gothic's baked vertex light mark a surface as enclosed.\n"
            "0 = occlusion map only; 1 = dark baked light fully removes the sky light." );
        ImGui::DragFloat( "SkyIblNightFloor", &settings.SkyIblNightFloor, 0.005f, 0.0f, 0.5f, "%.3f" );
        ImGui::SetItemTooltip( "D3D12 only. Minimum night sky radiance for the IBL, in linear units.\n"
            "Gothic's night is not physically lit - zCSkyState's night fogColor is (5,5,20),\n"
            "so a faithful sky IBL leaves nights nearly black. This is the deliberate fill\n"
            "(D3D11's atmospheric scattering hardcodes the same idea). 0 disables the floor.\n"
            "Blue-weighted, so it reads as moonlight rather than grey underexposure." );

        // Global illumination tuning; the on/off switches and quality presets live in the settings window
        ImGui::SeparatorText( "Global Illumination (D3D12)##AdvancedGi" );
        {
            SSGISettings& ssgi = settings.SsgiSettings;
            DDGISettings& ddgi = settings.DdgiSettings;
            GILookSettings& look = settings.GiLook;
            ImGui::DragFloat( "SsgiIntensity", &ssgi.Intensity, 0.02f, 0.0f, 8.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "Screen-space GI: scales the bounced light. 1 is physical, which hardly\n"
                "shows against Gothic's ambient; the default is 3." );
            ImGui::DragFloat( "SsgiRadius", &ssgi.Radius, 0.1f, 0.5f, 30.0f, "%.1f m", ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "Screen-space GI ray length. Longer rays find more bounce but cost more." );
            ImGui::DragFloat( "DdgiIntensity", &ddgi.Intensity, 0.02f, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "Ray-traced GI: scales the probe lighting." );
            ImGui::DragFloat( "DdgiProbeSpacing", &ddgi.Spacing, 0.1f, 1.0f, 10.0f, "%.1f m", ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "Distance between DDGI probes. Wider spacing covers more of the world\n"
                "in coarser detail. Changing it restarts the probes." );
            ImGui::DragFloat( "GiContrast", &look.Contrast, 0.01f, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "How much darker than the game's flat ambient light the probes may make\n"
                "a surface. Low keeps the original look, high gives deep shadows indoors." );
            ImGui::DragFloat( "GiSaturation", &look.Saturation, 0.01f, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "Colour of the bounced light (SSGI and DDGI). Above 1, torches, spells and\n"
                "coloured walls tint their surroundings more strongly." );
            ImGui::DragFloat( "GiFogGlow", &look.FogGlow, 0.01f, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
            ImGui::SetItemTooltip( "DDGI only. Fog picks up the probes' local light, so haze glows around\n"
                "torches and in a spell's colour. 0 leaves the fog as it was." );
        }

        // Default material roughness — only the discrete values the backend built a 1x1 ORM texture for at
        // startup are reachable, so this is a slider over the step index that displays the roughness itself.
        ImGui::SeparatorText( "Default Material (D3D12)##AdvancedDefaultMaterial" );
        {
            int step = DefaultRoughness::StepFor( settings.DefaultMaterialRoughness );
            char label[16];
            snprintf( label, sizeof( label ), "%.2f", DefaultRoughness::ForStep( step ) );
            if ( ImGui::SliderInt( "Default roughness", &step, 0, DefaultRoughness::kNumSteps - 1, label,
                ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput ) ) {
                settings.DefaultMaterialRoughness = DefaultRoughness::ForStep( step );
            }
            ImGui::SetItemTooltip( "D3D12 only. Roughness used for materials that ship with no _FX/_ORM map,\n"
                "which is most of Gothic's. Lower = glossier (damp stone, worn wood);\n"
                "higher = flatter and chalkier (plaster, cloth). AO stays 1 and metallic 0.\n"
                "Only these fixed steps exist - each one is a 1x1 texture built at startup." );
        }

        ImGui::Separator();

        ImGui::Checkbox( "WireframeWorld", &settings.WireframeWorld );
        ImGui::Checkbox( "WireframeVobs", &settings.WireframeVobs );
        // ImGui::Checkbox("Grass AlphaToCoverage", &settings.VegetationAlphaToCoverage );	

        if ( Engine::GraphicsEngine->GetBackendAPI() != EGraphicsEngineBackend::D3D11 ) {
            ImGui::SeparatorText( "Water (D3D12)##AdvancedWater" );
            ImGui::Checkbox( "Water wakes", &settings.WaterWakes );
            ImGui::SetItemTooltip( "Wading and swimming characters leave ripples on water and sea within ~32 m of the camera." );
        }

        {
            ImGui::SeparatorText( "Snow##AdvancedSnow" );
            // The snow toggles are in the settings window (Effects); these tune them
            ImGui::BeginDisabled( !settings.GroundSnow );
            ImGui::SliderFloat( "Snow strength", &settings.GroundSnowStrength, 0.0f, 1.0f, "%.2f" );
            ImGui::SetItemTooltip( "Scales the settled snow cover. Current cover: %.2f\n"
                "Test: GroundSnowDebugCover=0..1 under [Display] in the ini forces a cover.", Engine::GAPI->GetSnowCover() );
            ImGui::SliderFloat( "Snow depth", &settings.GroundSnowDepth, 0.0f, 30.0f, "%.0f cm" );
            ImGui::SetItemTooltip( "How deep full flat snow is: characters standing in it sink this far and footprints press about as deep.\n"
                "0 = flat snow. Ini: GroundSnowDepth." );
            // Snow as geometry: D3D12/Vulkan, and D3D11 at feature level 11 with the deferred renderer (D3D11SnowShell)
            const bool d3d11 = Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11;
            const bool geometryOk = !d3d11 || ( !FeatureLevel10Compatibility && settings.RendererMode != GothicRendererSettings::RM_ForwardPlus );
            ImGui::BeginDisabled( !geometryOk );
            ImGui::Checkbox( "Snow as geometry", &settings.SnowGeometry );
            ImGui::SetItemTooltip( geometryOk
                ? "Within ~40 m the settled snow is a real layer over the ground that characters wade through. Ini: SnowGeometry."
                : "D3D11: needs feature level 11 and the Deferred renderer. Ini: SnowGeometry." );
            ImGui::BeginDisabled( !settings.SnowGeometry );
            ImGui::SliderFloat( "Snow layer depth", &settings.SnowGeometryDepth, 0.0f, 150.0f, "%.0f cm" );
            ImGui::SetItemTooltip( "How thick full snow is as geometry. Ini: SnowGeometryDepth." );
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::EndDisabled();
        }

        ImGui::SeparatorText("Rain Settings##AdvancedRainSettings");
        ImGui::DragFloat( "RainRadius", &settings.RainRadiusRange, 1.0f, 0.0f, 0.0f, "%.0f" );
        ImGui::DragFloat( "RainHeight", &settings.RainHeightRange, 1.0f, 0.0f, 0.0f, "%.0f" );
        ImGui::DragInt( "NumRainParticles", (int*)&settings.RainNumParticles, 1.0f, 0, 200000 );
        ImGui::Checkbox( "RainMoveParticles", &settings.RainMoveParticles );
        ImGui::Checkbox( "RainUseInitialSet", &settings.RainUseInitialSet );
        ImGui::DragFloat3( "RainGlobalVelocity", &settings.RainGlobalVelocity.x, 1.0f, -5000.0f, 5000.0f, "%.0f" );
        ImGui::DragFloat( "RainSceneWettness", &settings.RainSceneWettness, 0.01f );
        ImGui::SliderFloat( "RainWetLightReflections", &settings.RainWetLightReflections, 0.0f, 4.0f, "%.2f" );
        ImGui::SetItemTooltip( "Strength of point-light reflection streaks on wet ground and puddles. 0 = off." );
        ImGui::DragFloat( "RainSunLightStrength", &settings.RainSunLightStrength, 0.01f, 0.0f, 0.0f, "%.2f" );
        ImGui::DragFloat( "RainFogDensity", &settings.RainFogDensity, 0.001f );
        ImGui::ColorEdit3( "RainFogColor", &settings.RainFogColor.x );
        ImGui::Separator();
        // TwAddVarRW("SmallVobSize", TW_TYPE_FLOAT, &settings.SmallVobSize );
        // ImGui::Checkbox("AtmosphericScattering", &settings.AtmosphericScattering );
        ImGui::SeparatorText("Fog Settings##AdvancedFogSettings");
        ImGui::DragFloat( "FogGlobalDensity", &settings.FogGlobalDensity, 0.00001f, 0, 1.0f, "%.5f" );
        ImGui::DragFloat( "FogHeightFalloff", &settings.FogHeightFalloff, 0.00001f, 0, 1.0f, "%.5f" );
        ImGui::DragFloat( "FogHeight", &settings.FogHeight, 1.0f, 0.0f, 0.0f, "%.0f" );
        ImGui::ColorEdit3( "FogColorMod", &settings.FogColorMod.x );
        ImGui::Separator();

        ImGui::DragFloat( "HDRLumWhite", &settings.HDRLumWhite, 0.01f, 0.0f, 0.0f, "%.2f" );
        ImGui::DragFloat( "HDRMiddleGray", &settings.HDRMiddleGray, 0.01f, 0.0f, 0.0f, "%.2f" );
        ImGui::DragFloat( "BloomThreshold", &settings.BloomThreshold, 0.01f, 0.0f, 0.0f, "%.2f" );
        ImGui::DragFloat( "BloomStrength", &settings.BloomStrength, 0.01f, 0.0f, 0.0f, "%.2f" );

#if defined(BUILD_GOTHIC_2_6_fix) || defined(BUILD_GOTHIC_1_CLASSIC)
#if defined(BUILD_GOTHIC_1_CLASSIC)
        if ( haveWindAnimations )
#endif
        {
            ImGui::DragFloat( "WindStrength", &settings.GlobalWindStrength, 0.01f, 0.0f, 0.0f, "%.2f" );
        }
#endif //BUILD_GOTHIC_2_6_fix

        ImGui::Checkbox( "FixViewFrustum", &settings.FixViewFrustum );
        ImGui::DragFloat( "GothicUIScale", &settings.GothicUIScale, 0.01f, 0.01f, 20.0f, "%.2f" );
        ImGui::DragFloat( "FOVHoriz", &settings.FOVHoriz, 1.0f, 1.0f, 360.0f, "%.0f" );
        ImGui::DragFloat( "FOVVert", &settings.FOVVert, 1.0f, 1.0f, 360.0f, "%.0f" );
        ImGui::Checkbox( "ForceFOV", &settings.ForceFOV );
        ImGui::Checkbox( "Sorted transparency", &settings.SortedTransparency );
        if ( ImGui::IsItemHovered() ) {
            ImGui::SetTooltip( "Draw all alpha-blended geometry in one back-to-front pass.\n"
                "Off: the old fixed per-category pass order (faster to batch, wrong depth order between categories)." );
        }
#ifdef BUILD_GOTHIC_1_08k
        ImGui::Checkbox( "DrawForestPortals", &settings.DrawG1ForestPortals );
        ImGui::Checkbox( "Highlight interactive focus", &settings.G1HighlightInteractiveFocus );
#endif

        ImGui::SeparatorText("Debugging");

        if (ImGui::Button("Reset##ResetDebugValues", ImVec2( 100.0f, 30.f ) )) {
            settings.ResetDebugSettingsToDeviceDefaults();
        }

        if (ImGui::BeginTabBar("#DebugTabs")) {
            if (ImGui::BeginTabItem("TAA Debug", nullptr, ImGuiTabItemFlags_::ImGuiTabItemFlags_NoReorder)) {
                ImGui::Checkbox("Use Depth based Velocity", &settings.DebugSettings.TAA.DepthMotionVectors);
                ImGui::SetItemTooltip("Instead of per-Object");
                ImGui::Checkbox("Display Velocity", &settings.DebugSettings.TAA.DisplayVelocity);
                ImGui::SetItemTooltip("Overlays the motion-vector buffer: red = horizontal motion, green = vertical.\n"
                                      "A still camera on a still scene is black; a walking NPC shows as a coloured silhouette.");
                ImGui::Checkbox("Display Normals (D3D12)", &settings.DebugSettings.TAA.DisplayNormals);
                ImGui::SetItemTooltip("Overlays the octahedral normal G-buffer written by the D3D12 depth prepass\n"
                                      "(the future XeGTAO input). Takes precedence over Display Velocity.\n"
                                      "D3D11 has no such buffer and ignores this.");
                {
                    static const char* visModes[] = { "Off", "By draw", "By triangle", "By kind" };
                    ImGui::Combo("Display Visibility Buffer", &settings.DebugSettings.TAA.DisplayVisBuffer, visModes, IM_ARRAYSIZE(visModes));
                    ImGui::SetItemTooltip("D3D12/Vulkan with the visibility buffer on: colours each pixel by the draw, triangle or\n"
                                          "kind (world, VOB, NPC, attachment, grass) the depth prepass wrote there.");
                }
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Shadows", nullptr, ImGuiTabItemFlags_::ImGuiTabItemFlags_NoReorder)) {
                ImGui::Checkbox("Point light shadow debug (D3D11)", &settings.DebugSettings.PointLightDebug.Enabled );
                ImGui::SetItemTooltip("Draws a wireframe range-sphere at every active point light and opens a window\n"
                                      "showing stats + the raw shadow-cube faces for whichever light is nearest the camera.");

                if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                    ImGui::Checkbox( "NVIDIA tiled shadow face-fallback", &RequiresNvidiaTiledShadowFaceFallback );
                    ImGui::SetItemTooltip(
                        "Auto-detected from the GPU vendor at startup (on = real NVIDIA D3D11 driver, DXVK excluded).\n"
                        "Clears and draws the tiled shadow cubes through single-face views only. With Clustered\n"
                        "Lighting on, force it OFF to reproduce the NVIDIA bug, or ON to verify the fix - on\n"
                        "AMD/Intel/DXVK it should look identical, just slower.\n"
                        "Existing bakes are cached, so toggling this alone won't visibly change anything until a\n"
                        "light re-renders - use the button below, or watch the raw cube faces in the point light\n"
                        "shadow debug window above." );

                    ImGui::Checkbox( "Absolute cube slice indexing", &UseAbsoluteCubeSliceIndexing );
                    ImGui::SetItemTooltip(
                        "Draws through the whole tiled cube array as one FirstArraySlice=0 view with an absolute\n"
                        "slice - one draw per cube instead of one per face. With the face-fallback also on, the\n"
                        "clears stay per face: if NVIDIA looks right that way, only the clear was broken.\n"
                        "Re-bake after toggling." );

                    if ( ImGui::Button( "Force re-bake all point light shadows" ) ) {
                        for ( auto& vobLightPair : Engine::GAPI->GetVobLightMap() ) {
                            VobLightInfo* info = vobLightPair.second;
                            if ( !info || !info->LightShadowBuffers ) {
                                continue;
                            }
                            if ( auto* pl = dynamic_cast<D3D11PointLight*>( info->LightShadowBuffers.get() ) ) {
                                pl->ForceRebake();
                            }
                        }
                    }
                    ImGui::SetItemTooltip( "Drops every point light's cached shadow bake so they all re-render on the\n"
                        "next frame they're visible - use after flipping the fallback checkbox above to force an\n"
                        "immediate, comparable re-bake instead of waiting for lights to move or fall out of range." );
                }

                ImGui::Checkbox("Lazy update", &settings.DebugSettings.ShadowCascades.LazyCascadeUpdate );
                ImGui::SetItemTooltip("Update last cascades less frequently to improve performance, may cause uneven frametimes");

                ImGui::Checkbox("Threaded Culling", &settings.ThreadedShadowCulling );
                ImGui::SetItemTooltip("Perform shadow frustum culling in a separate thread to improve performance");

                ImGui::SliderFloat("Extend Back", &settings.DebugSettings.ShadowCascades.ExtendBack, -10000, 50000, "%.0f");
                ImGui::SliderFloat("Extend Front", &settings.DebugSettings.ShadowCascades.ExtendFront, -10000, 50000, "%.0f");
                ImGui::SliderFloat("Extend Side", &settings.DebugSettings.ShadowCascades.ExtendSide, -10000, 20000, "%.0f");
                ImGui::SliderFloat("Split Lambda", &settings.DebugSettings.ShadowCascades.Lambda, 0.0f, 1.00f, "%.2f");
                ImGui::SliderFloat("Split Bias", &settings.DebugSettings.ShadowCascades.Bias, 0.0f, 10.0f, "%.1f");
                ImGui::SliderFloat("Depth Slope Bias", &settings.DebugSettings.ShadowCascades.ShadowDepthSlopeBias, 0.0f, 8.0f, "%.6f");
                ImGui::SetItemTooltip("Slope-scaled depth bias for the shadow caster pass. Higher removes shadow acne/stepping on thin geometry; too high detaches contact shadows (peter-panning)");

                int& firstLodCascade = settings.DebugSettings.ShadowCascades.FirstLodCascade;
                firstLodCascade = std::clamp( firstLodCascade, -1, MAX_CSM_CASCADES );
                const char* lodFormat = firstLodCascade < 0 ? "Auto"
                    : (firstLodCascade >= settings.NumShadowCascades ? "%d (off)" : "%d");
                if ( ImGui::SliderInt( "First LOD cascade", &firstLodCascade, -1, MAX_CSM_CASCADES, lodFormat, ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput ) ) {
                    firstLodCascade = std::clamp( firstLodCascade, -1, MAX_CSM_CASCADES );
                }
                ImGui::SetItemTooltip("First shadow cascade that draws the baked progressive-mesh LOD instead of the\n"
                                      "full-detail caster geometry. Auto = last cascade on D3D11, cascade %d on D3D12.\n"
                                      "Lower is cheaper but an edge collapse moves the surface: tight cascades then\n"
                                      "self-shadow black (facades darkening as the camera tilts up).\n"
                                      "A value >= the cascade count (%d) disables shadow LOD.",
                                      SHADOW_LOD_FIRST_CASCADE, settings.NumShadowCascades);

                ImGui::SliderFloat( "Caster min texels", &settings.DebugSettings.ShadowCascades.CasterMinTexels,
                    0.0f, 16.0f, "%.1f", ImGuiSliderFlags_::ImGuiSliderFlags_ClampOnInput );
                ImGui::SetItemTooltip("Drop a VOB caster from a cascade when its bounding-box diagonal covers\n"
                                      "fewer than this many texels OF THAT CASCADE (D3D12 only). Scaled per\n"
                                      "cascade by its own world-units-per-texel, so the near cascade drops\n"
                                      "almost nothing and only the coarse far ones prune hard. Raising this is\n"
                                      "the main lever on VOB casters dominating the shadow pass; too high and\n"
                                      "small props visibly stop casting. 0 = off.");
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Culling", nullptr, ImGuiTabItemFlags_::ImGuiTabItemFlags_NoReorder)) {
                ImGui::TextUnformatted("GPU-driven VOB culling (D3D12 only)");
                ImGui::Checkbox("GPU VOB culling", &settings.GpuVobCulling );
                ImGui::SetItemTooltip("Collect static VOBs distance-only on the CPU and frustum-cull them in a compute shader instead. Off = the classic CPU per-VOB frustum test");
                
                ImGui::BeginDisabled( !settings.GpuVobCulling && !settings.GpuScene );
                ImGui::Checkbox("GPU occlusion culling", &settings.GpuVobOcclusionCulling );
                ImGui::SetItemTooltip("Additionally reject VOB instances hidden behind the world mesh, using a Hi-Z pyramid built from the world depth prepass");
                ImGui::EndDisabled();
                ImGui::Checkbox("GPU scene (static VOBs)", &settings.GpuScene );
                ImGui::SetItemTooltip("Static VOBs live in a persistent GPU table: the main view culls them and builds their draw commands\non the GPU instead of walking the BSP leaves every frame. Implies GPU VOB culling");
                ImGui::Checkbox("GPU world mesh", &settings.GpuWorld );
                ImGui::SetItemTooltip("Cull the world mesh's 128-triangle clusters per view on the GPU, which also writes its draw commands.\nWater, portals and blended surfaces stay on the CPU");
                ImGui::BeginDisabled( !settings.GpuWorld );
                ImGui::Checkbox("World occlusion (two-phase Hi-Z)", &settings.GpuWorldOcclusion );
                ImGui::SetItemTooltip("Draw last frame's visible world clusters first, then test the rest against their Hi-Z");
                ImGui::Checkbox("World backface cones", &settings.GpuWorldConeCulling );
                ImGui::SetItemTooltip("Skip world clusters whose triangles all face away from the camera");
                ImGui::Checkbox("Shadow triangle culling", &settings.ShadowTriangleCulling );
                ImGui::SetItemTooltip("The cascades draw only world triangles that can cover a shadow-map texel");
                ImGui::EndDisabled();

                ImGui::Checkbox("BSP Nodes", &settings.DebugSettings.Culling.CullBspSections );
                ImGui::Checkbox("Vobs", &settings.DebugSettings.Culling.CullVobs );

                ImGui::Separator();
                auto& portalCuller = Engine::GAPI->GetPortalCuller();
                if ( ImGui::Checkbox( "Portal culling", &settings.EnablePortalCulling ) ) {
                    portalCuller.SetEnabled( settings.EnablePortalCulling );
                }
                ImGui::SetItemTooltip( "Skip VOBs in rooms the camera cannot see into through any\n"
                                       "chain of portals. Only affects portal-compiled outdoor worlds." );

                ImGui::BeginDisabled( !settings.EnablePortalCulling );
                if ( ImGui::SliderFloat( "Near room radius", &settings.PortalCullingNearRadius, 0.0f, 15000.0f, "%.0f" ) ) {
                    portalCuller.SetNearSectorRadius( settings.PortalCullingNearRadius );
                }
                ImGui::SetItemTooltip( "Rooms closer than this are never culled (100 units = 1m).\n"
                                       "Raise it if interiors pop while standing near a doorway." );
                ImGui::Checkbox( "Skip sun shadows when enclosed", &settings.EnablePortalShadowSkip );
                ImGui::SetItemTooltip( "Skip the sun cascades in rooms with no way out to daylight.\n"
                                       "EXPERIMENTAL: a wrong verdict drops ALL sun shadows." );
                ImGui::Checkbox( "Skip the far shadow cascade indoors", &settings.SkipFarCascadeIndoors );
                ImGui::SetItemTooltip( "While camera and player are inside a room, distant sun shadows fade into the\n"
                                       "baked light and their cascade is not drawn. Seen through a door or window,\n"
                                       "distant shadows are missing. D3D12 and Vulkan, with three or more cascades." );
                ImGui::EndDisabled();

                const auto& ps = portalCuller.GetStats();
                if ( ps.NumSectors == 0 ) {
                    ImGui::TextDisabled( "world has no sector/portal data" );
                } else {
                    ImGui::Text( "sectors: %d active / %d  (portals: %d)",
                        ps.ActiveSectors, ps.NumSectors, ps.NumPortals );
                    ImGui::Text( "camera: %s", ps.CameraOutdoor ? "outdoor" : "in sector" );
                    ImGui::Text( "camera and player in a room: %s", portalCuller.IsViewerIndoors() ? "yes" : "no" );

                    // Broken down so a wrong verdict says which step decided it.
                    if ( ps.EnclosedInSector == BspPortalCuller::SECTOR_OUTDOOR ) {
                        ImGui::TextDisabled( "enclosure: camera not strictly in a room" );
                    } else if ( ps.CameraRoomOpensOutdoor ) {
                        ImGui::TextDisabled( "enclosure: room %u has a door outside", ps.EnclosedInSector );
                    } else if ( ps.OutdoorVisible ) {
                        ImGui::Text( "enclosure: in room %u, outdoor seen from room %u (walked %d)",
                            ps.EnclosedInSector, ps.OutdoorSeenFromSector, ps.EnclosureWalkSectors );
                    } else {
                        ImGui::TextColored( ImVec4( 0.4f, 1.0f, 0.5f, 1.0f ),
                            "view fully enclosed in room %u (walked %d) - sun cascades skipped",
                            ps.EnclosedInSector, ps.EnclosureWalkSectors );
                    }
                    if ( ps.UnreachableSectors > 0 ) {
                        ImGui::TextColored( ImVec4( 1.0f, 0.7f, 0.2f, 1.0f ),
                            "%d sector(s) unreachable from outdoor - never culled", ps.UnreachableSectors );
                    }
                }
                ImGui::EndTabItem();
            }
            
            if (ImGui::BeginTabItem("Featureset", nullptr, ImGuiTabItemFlags_::ImGuiTabItemFlags_NoReorder)) {
                FeatureOverrideRow( "Enable GPU Driver Extensions", settings,
                    settings.DebugSettings.FeatureSet.EnableDriverExtensionsOverride,
                    settings.DebugSettings.FeatureSet.EnableDriverExtensions,
                    Engine::GraphicsEngine->GetDeviceCapabilities().DriverExtensions,
                    "Allow Driver Extensions (AMD, Nvidia, Intel).\nRequires restart." );

                {
                    static const std::vector<ListItem<GothicRendererSettings::E_RendererMode>> rendererModes = {
                        { "Deferred",   GothicRendererSettings::RM_Deferred },
                        { "Forward+",   GothicRendererSettings::RM_ForwardPlus },
                    };
                    if ( ImComboBox( "Renderer Mode", rendererModes, &settings.RendererMode ) ) {
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip( "Deferred: GBuffer + tiled deferred lighting.  Forward+: depth prepass + per-pixel lit geometry pass." );
                }
                if ( settings.RendererMode == GothicRendererSettings::RM_ForwardPlus || Engine::IsModernBackend() ) {
                    static const std::vector<ListItem<int>> msaaSamples = {
                        { "Off", 1 },
                        { "2x",  2 },
                        { "4x",  4 },
                        { "8x",  8 },
                    };
                    if ( ImComboBox( "MSAA", msaaSamples, &settings.MSAASamples ) ) {
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip( "Forward+ only: hardware multisample anti-aliasing for opaque geometry. Falls back to the highest supported level if the requested one isn't available. Mutually exclusive with TAA/FSR." );
                }
                if (!FeatureLevel10Compatibility){
                    FeatureOverrideRow( "Use MDI", settings,
                        settings.DebugSettings.FeatureSet.UseMDIOverride,
                        settings.DebugSettings.FeatureSet.UseMDI,
                        Engine::GraphicsEngine->GetDeviceCapabilities().MultiDrawIndirect,
                        "Support for MultiDrawInstancedIndirect via Driver Extensions (AMD, Nvidia, Intel).\nRequires restart." );

                    FeatureOverrideRow( "Use Layered Drawing", settings,
                        settings.DebugSettings.FeatureSet.UseLayeredRenderingOverride,
                        settings.DebugSettings.FeatureSet.UseLayeredRendering,
                        Engine::GraphicsEngine->GetDeviceCapabilities().LayeredRendering,
                        "Render the shadow cascades in one layered pass instead of one draw per cascade." );

                    if ( Engine::IsModernBackend() ) {
                        FeatureOverrideRow( "Integrated GPU Tuning", settings,
                            settings.DebugSettings.FeatureSet.IntegratedGpuTuningOverride,
                            settings.DebugSettings.FeatureSet.IntegratedGpuTuning,
                            Engine::GraphicsEngine->GetDeviceCapabilities().IntegratedGpu,
                            "D3D12/Vulkan: cheaper shader permutations for GPUs that share system memory (fewer\nsky-visibility and shadow taps, unused features and dry-weather wetness compiled out)\nand a compressed R11G11B10 scene colour (not with TAA). Auto is on for integrated GPUs.\nReloads shaders, once more the first time the scene gets wet; the scene colour format\napplies after a restart.",
                            ShaderCategory::All );

                        FeatureOverrideRow( "Half-Res Fog", settings,
                            settings.DebugSettings.FeatureSet.HalfResFogOverride,
                            settings.DebugSettings.FeatureSet.HalfResFog,
                            settings.DebugSettings.FeatureSet.IntegratedGpuTuning,
                            "D3D12/Vulkan: evaluate the height fog once per 2x2 pixels and blend it in with a\ndepth-aware upsample; edge pixels no neighbour matches borrow the closest-depth one.\nAuto follows Integrated GPU Tuning (\"Device reports\" below means the tuning)." );

                        FeatureOverrideRow( "Reduced SMAA", settings,
                            settings.DebugSettings.FeatureSet.ReducedSmaaOverride,
                            settings.DebugSettings.FeatureSet.ReducedSmaa,
                            settings.DebugSettings.FeatureSet.IntegratedGpuTuning,
                            "D3D12/Vulkan: SMAA's edge and blend-weight passes use at most the Medium preset (no\ndiagonal or corner search, threshold 0.1), whatever SMAA Quality says. Live, no reload.\nAuto follows Integrated GPU Tuning (\"Device reports\" below means the tuning)." );

                        FeatureOverrideRow( "Quarter-Res Bloom", settings,
                            settings.DebugSettings.FeatureSet.QuarterResBloomOverride,
                            settings.DebugSettings.FeatureSet.QuarterResBloom,
                            settings.DebugSettings.FeatureSet.IntegratedGpuTuning,
                            "D3D12/Vulkan: the bloom pyramid starts at quarter resolution (the bright-pass reads the\nfull image, the half-resolution level is skipped). Live, no reload.\nAuto follows Integrated GPU Tuning (\"Device reports\" below means the tuning)." );

                        ImGui::Checkbox( "Visibility Buffer", &settings.VisibilityBuffer );
                        ImGui::SetItemTooltip( "D3D12/Vulkan: the depth prepass also writes each pixel's draw and triangle. The editor\npicks objects with it, and normals and motion vectors come from it.\nRequires restart." );
                        ImGui::BeginDisabled( !settings.VisibilityBuffer );
                        ImGui::Checkbox( "Visibility Buffer Resolve", &settings.VisBufferResolve );
                        ImGui::SetItemTooltip( "Shades the opaque world, VOBs and characters from the visibility buffer instead of\ndrawing them a second time. Alpha-tested and tessellated geometry stays on the forward path." );
                        ImGui::EndDisabled();

                        FeatureOverrideRow( "Alias Transient Textures", settings,
                            settings.DebugSettings.FeatureSet.UseTransientAliasingOverride,
                            settings.DebugSettings.FeatureSet.UseTransientAliasing,
                            Engine::GraphicsEngine->GetDeviceCapabilities().TransientAliasing,
                            "D3D12/Vulkan: place render-graph scratch textures in one aliased heap instead of\ncommitted textures. Auto is off on NVIDIA.\nRequires restart." );
                    }

                    ImGui::Checkbox("Use Tiled Lighting", &settings.EnableTiledLighting );
                    ImGui::SetItemTooltip( "Uses compute shader light culling for point lights. Reduces draw calls and overdraw." );
                }
                if ( ImGui::Checkbox( "Use Shadow Atlas", &settings.DebugSettings.FeatureSet.UseShadowAtlas ) ) {
                    settings.ApplyFeatureLevel10Downgrades();
                }
                ImGui::SetItemTooltip("Enables a less intensive but lower quality shadow solution.");
                if ( ImGui::Checkbox( "Use Screen-Space Shadow Mask", &settings.DebugSettings.FeatureSet.UseScreenSpaceShadowMask ) ) {
                    if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                        Engine::GraphicsEngine->ReloadShaders( ShaderCategory::LightsAndShadows );
                    }
                }
                ImGui::SetItemTooltip( "Forward+ debug option: precompute sun shadows in a separate screen-space pass. Changing this reloads light/shadow shaders." );

                ImGui::Checkbox( "Generate AO Normals From Depth", &settings.DebugSettings.FeatureSet.GenerateAONormalsFromDepth );
                ImGui::SetItemTooltip( "Forward+ only: run a compute pass that builds smooth normals from depth for SAO/ASSAO. Off = depth-only AO fallback." );

                ImGui::Checkbox("Use World Section BVH", &settings.DebugSettings.FeatureSet.UseWorldSectionBVH );
                ImGui::SetItemTooltip("Use Bounding Volume Hierarchy for world sections. Improves culling performance.");

                if (ImGui::Checkbox("Compressed Normalmaps support", &settings.CompressedNormalsSupport )) {
                    if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                        Engine::GraphicsEngine->ReloadShaders();
                    }
                }
                ImGui::SetItemTooltip("Enables support for BC5 compressed Normalmaps.");

                static const std::vector<ListItem<int>> normalMapType = {
                    { "Disabled",   0 },
                    { "OpenGL (Y+)",   1 }, 
                    { "DirectX (Y-)",   2 },
                };
                if ( ImComboBox( "Normalmapping texture mode", normalMapType, &settings.AllowNormalmaps, []
                {
                    if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                        Engine::GraphicsEngine->ReloadShaders();
                    }
                    Engine::GAPI->UpdateTextureMaxSize();
                } ) ) {
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip("Enable Normalmapping.\nIf in doubt ask the creator of the Normalmaps you use.\nRequires Normalmaps with RGB channel layout.");

                ImGui::Checkbox("Force Feature Level 10", &settings.DebugSettings.FeatureSet.ForceFeatureLevel10 );
                ImGui::SetItemTooltip("Force DirectX 10 era feature support. Requires restart.");
                ImGui::EndTabItem();
            }
 
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
}

void RenderAdvancedColumn3( GothicRendererSettings& settings, GothicAPI* gapi ) {
    if ( ImGui::Begin( "FrameStats", nullptr, ImGuiWindowFlags_NoCollapse ) ) {
        ImGui::PushID( "FrameStatsValues" );

        auto& rendererInfo = gapi->GetRendererState().RendererInfo;

        if ( ImGui::BeginTable( "##FrameStats", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp ) ) {
            ImGui::TableSetupColumn( "Label", ImGuiTableColumnFlags_WidthStretch, 0.45f );
            ImGui::TableSetupColumn( "Value", ImGuiTableColumnFlags_WidthStretch, 0.55f );

            static auto addRowLabel = []( const char* label ) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex( 0 );
                ImGui::TextUnformatted( label );
                ImGui::TableSetColumnIndex( 1 );
                };

            static auto addRowInt = []( const char* label, int value ) {
                addRowLabel( label );
                ImGui::Text( "%d", value );
                };

            static auto addRowUInt = []( const char* label, unsigned int value ) {
                addRowLabel( label );
                ImGui::Text( "%u", value );
                };

            static auto addRowFloat = []( const char* label, float value, const char* fmt ) {
                addRowLabel( label );
                ImGui::Text( fmt, value );
                };

            addRowInt( "FPS", rendererInfo.FPS );
            addRowUInt( "StateChanges", rendererInfo.StateChanges );
            addRowInt( "DrawnVobs", rendererInfo.FrameDrawnVobs );
            addRowInt( "DrawnTriangles", rendererInfo.FrameDrawnTriangles );
            addRowInt( "VobUpdates", rendererInfo.FrameVobUpdates );
            addRowInt( "DrawnLights", rendererInfo.FrameDrawnLights );
            addRowInt( "SectionsDrawn", rendererInfo.FrameNumSectionsDrawn );
            addRowInt( "WorldMeshDrawCalls", rendererInfo.WorldMeshDrawCalls );

            // D3D12 VOB submission shape. The VOB passes dominate the frame and the three candidate causes
            // — command count, instance count, triangle count — look identical in a Tracy GPU zone, so they
            // are all listed here. SplitNone/Lod/Alpha say whether the LOD and alpha-prepass sliders are
            // engaged at all: if everything sits in SplitNone, neither can be doing anything.
            if ( auto* d12 = dynamic_cast<D3D12GraphicsEngine*>( Engine::GraphicsEngine ) ) {
                const auto& vs = d12->GetVobFrameStats();
                addRowLabel( "VOB GpuCull" );
                ImGui::Text( vs.GpuCullActive ? "on" : "OFF (splits inert)" );
                addRowUInt( "VOB Commands", vs.Commands );
                addRowUInt( "VOB Cmd opaque", vs.OpaqueCommands );
                addRowUInt( "VOB Instances", vs.Instances );
                addRowUInt( "VOB Visuals", vs.CullVisuals );
                addRowLabel( "VOB Splits none/lod" );
                ImGui::Text( "%u / %u", vs.SplitNone, vs.SplitLod );
                addRowLabel( "GPU scene" );
                if ( vs.SceneActive ) {
                    ImGui::Text( "%u inst, %u/%u visuals ready, %u templates, %u on CPU, casters %s", vs.SceneInstances,
                        vs.SceneReadyVisuals, vs.SceneVisuals, vs.SceneTemplates, vs.SceneCpuVobs,
                        vs.SceneCasters ? "GPU" : "CPU" );
                } else {
                    ImGui::Text( "off" );
                }
            }
            addRowFloat( "FarPlane", rendererInfo.FarPlane, "%.0f" );
            addRowFloat( "NearPlane", rendererInfo.NearPlane, "%.0f" );

            addRowInt( "SC_PipelineStates", rendererInfo.FramePipelineStates );
            addRowInt( "SC_Textures", rendererInfo.StateChangesByState[GothicRendererInfo::SC_TX] );
            addRowInt( "SC_ConstantBuffer", rendererInfo.StateChangesByState[GothicRendererInfo::SC_CB] );
            addRowInt( "SC_GeometryShader", rendererInfo.StateChangesByState[GothicRendererInfo::SC_GS] );
            addRowInt( "SC_RTVDSV", rendererInfo.StateChangesByState[GothicRendererInfo::SC_RTVDSV] );
            addRowInt( "SC_DomainShader", rendererInfo.StateChangesByState[GothicRendererInfo::SC_DS] );
            addRowInt( "SC_HullShader", rendererInfo.StateChangesByState[GothicRendererInfo::SC_HS] );
            addRowInt( "SC_PixelShader", rendererInfo.StateChangesByState[GothicRendererInfo::SC_PS] );
            addRowInt( "SC_InputLayout", rendererInfo.StateChangesByState[GothicRendererInfo::SC_IL] );
            addRowInt( "SC_VertexShader", rendererInfo.StateChangesByState[GothicRendererInfo::SC_VS] );
            addRowInt( "SC_IndexBuffer", rendererInfo.StateChangesByState[GothicRendererInfo::SC_IB] );
            addRowInt( "SC_VertexBuffer", rendererInfo.StateChangesByState[GothicRendererInfo::SC_VB] );
            addRowInt( "SC_RasterizerState", rendererInfo.StateChangesByState[GothicRendererInfo::SC_RS] );
            addRowInt( "SC_DepthStencilState", rendererInfo.StateChangesByState[GothicRendererInfo::SC_DSS] );
            addRowInt( "SC_SamplerState", rendererInfo.StateChangesByState[GothicRendererInfo::SC_SMPL] );
            addRowInt( "SC_BlendState", rendererInfo.StateChangesByState[GothicRendererInfo::SC_BS] );

            ImGui::EndTable();
        }

        ImGui::PopID(); // FrameStatsValues
    }
    ImGui::End();
}

void RenderAdvancedColumn4( GothicRendererSettings& settings, GothicAPI* gapi ) {
    if ( ImGui::Begin( "Post Processing Effects", nullptr, ImGuiWindowFlags_NoCollapse ) ) {
            ImGui::SeparatorText( "Ambient Occlusion" );
            {
                ImGui::PushID( "AOSettings" );
                constexpr ListItem<AOMode> aoModes[] = {
                    {"Disabled", AOMode::AO_NONE, nullptr},
                    {"HBAO+", AOMode::AO_HBAO, "NVIDIA HBAO+ (Horizon-Based Ambient Occlusion Plus)"},
                    {"SAO", AOMode::AO_SAO, nullptr},
                    {"ASSAO / XeGTAO", AOMode::AO_ASSAO, "D3D11: Intel ASSAO (Adaptive Screen Space Ambient Occlusion).\nD3D12: Intel XeGTAO (ground-truth ambient occlusion)."},
                };
                if ( ImComboBox( "AO Mode", aoModes, &settings.AoMode, [] {
                    if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
                        Engine::GraphicsEngine->ReloadShaders( ShaderCategory::Other );
                    }
                    } ) ) {
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip( "Changing this will reload shaders." );

                // D3D12 only; rebuild happens next frame in ApplyPendingAoResolutionChange.
                if ( settings.AoMode != AOMode::AO_NONE
                    && settings.GraphicsAPI == GothicRendererSettings::GRAPHICS_API_D3D12 ) {
                    constexpr ListItem<AoResolutionScale> aoResolutions[] = {
                        { "Full", AoResolutionScale::Full },
                        { "Half", AoResolutionScale::Half },
                    };
                    if ( ImComboBox( "AO Resolution", aoResolutions, &settings.AoResolution ) ) {
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip( "Runs ambient occlusion at a fraction of the render resolution, then upsamples\n"
                        "it back onto the scene. AO is low-frequency and tolerates this well.\n"
                        "Half is roughly 4x cheaper than Full." );
                }

                if ( settings.AoMode == AOMode::AO_HBAO ) {
                    ImGui::SeparatorText( "HBAO+ Settings" );
                    ImGui::DragFloat( "Radius", &settings.HbaoSettings.Radius, 0.01f );
                    ImGui::DragFloat( "MetersToViewSpaceUnits", &settings.HbaoSettings.MetersToViewSpaceUnits, 0.01f );
                    if ( ImGui::DragFloat( "PowerExponent", &settings.HbaoSettings.PowerExponent, 0.01f ) ) {
                        settings.HbaoSettings.PowerExponent = std::clamp( settings.HbaoSettings.PowerExponent, 1.0f, 4.0f );
                    }
                    if ( ImGui::DragFloat( "Bias", &settings.HbaoSettings.Bias, 0.01f ) ) {
                        settings.HbaoSettings.Bias = std::clamp( settings.HbaoSettings.Bias, 0.0f, 0.5f );
                    }

                    ImGui::Checkbox( "Enable Blur", &settings.HbaoSettings.EnableBlur );
                    constexpr ListItem<int> ssaoRadi[] = { {"2", 0}, {"4", 1} };
                    if ( ImComboBox( "SSAO radius", ssaoRadi, &settings.HbaoSettings.SsaoBlurRadius ) ) {
                        ImGui::EndCombo();
                    }
                    ImGui::DragFloat( "BlurSharpness", &settings.HbaoSettings.BlurSharpness, 0.01f );
                    constexpr ListItem<int> blendMode[] = { {"Replace", 0}, {"Multiply", 1} };
                    if ( ImComboBox( "BlendMode", blendMode, &settings.HbaoSettings.BlendMode ) ) {
                        ImGui::EndCombo();
                    }

                    constexpr ListItem<int> stepCount[] = { {"4", 0}, {"8", 1} };
                    if ( ImComboBox( "SSAO steps", stepCount, &settings.HbaoSettings.SsaoStepCount ) ) {
                        ImGui::EndCombo();
                    }
                } else if ( settings.AoMode == AOMode::AO_SAO ) {
                    ImGui::SeparatorText( "SAO Settings" );
                    ImGui::DragFloat( "Radius", &settings.SaoSettings.Radius, 0.01f, 0.1f, 10.0f );
                    ImGui::DragFloat( "Bias", &settings.SaoSettings.Bias, 0.001f, 0.0f, 0.1f );
                    ImGui::DragFloat( "Intensity", &settings.SaoSettings.Intensity, 0.01f, 0.0f, 10.0f );
                    ImGui::SliderInt( "Samples", &settings.SaoSettings.NumSamples, 4, 64 );
                    ImGui::DragFloat( "Blur Sharpness", &settings.SaoSettings.BlurSharpness, 0.01f, 0.0f, 16.0f );
                } else if ( settings.AoMode == AOMode::AO_ASSAO
                            && settings.GraphicsAPI == GothicRendererSettings::GRAPHICS_API_D3D12 ) {
                    // D3D12 implements AO_ASSAO with Intel XeGTAO instead of ASSAO, so it gets its own controls.
                    // Defaults and ranges are Intel's (XeGTAO.h GTAOImGuiSettings); Radius is the one that
                    // differs, being in Gothic world units rather than metres.
                    ImGui::SeparatorText( "XeGTAO Settings (D3D12)" );
                    ImGui::TextUnformatted( "Intel XeGTAO — ground-truth ambient occlusion." );

                    constexpr ListItem<int> gtaoQuality[] = {
                        {"Low", 0}, {"Medium", 1}, {"High", 2}, {"Ultra", 3}
                    };
                    if ( ImComboBox( "Quality Level", gtaoQuality, &settings.GtaoSettings.QualityLevel ) ) {
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip( "Higher levels take more samples per pixel (slices x steps: 1x2, 2x2, 3x3, 9x3)." );

                    constexpr ListItem<int> gtaoDenoise[] = {
                        {"Disabled", 0}, {"Sharp", 1}, {"Medium", 2}, {"Soft", 3}
                    };
                    if ( ImComboBox( "Denoising", gtaoDenoise, &settings.GtaoSettings.DenoisePasses ) ) {
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip( "Number of edge-aware spatial denoise passes.\n'Sharp' is enough with TAA on." );

                    ImGui::DragFloat( "Radius", &settings.GtaoSettings.Radius, 1.0f, 1.0f, 10000.0f, "%.0f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "World-space radius of the occlusion sphere, in GOTHIC UNITS (1 m = 100).\nDefault 50 (0.5 m)." );

                    if ( ImGui::CollapsingHeader( "Auto-tuned settings (heuristics)" ) ) {
                        ImGui::DragFloat( "Radius Multiplier", &settings.GtaoSettings.RadiusMultiplier, 0.01f, 0.3f, 3.0f, "%.3f", ImGuiSliderFlags_ClampOnInput );
                        ImGui::SetItemTooltip( "[0.3, 3.0] Counters inherent screen-space bias. Intel's auto-tune result: 1.457." );
                        ImGui::DragFloat( "Falloff Range", &settings.GtaoSettings.FalloffRange, 0.01f, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_ClampOnInput );
                        ImGui::SetItemTooltip( "[0.0, 1.0] Fades sample impact towards the radius edge. Default 0.615." );
                        ImGui::DragFloat( "Sample Distribution Power", &settings.GtaoSettings.SampleDistributionPower, 0.01f, 1.0f, 3.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                        ImGui::SetItemTooltip( "[1.0, 3.0] >1 focuses samples near the centre (small crevices). Default 2.0." );
                        ImGui::DragFloat( "Thin Occluder Compensation", &settings.GtaoSettings.ThinOccluderCompensation, 0.01f, 0.0f, 0.7f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                        ImGui::SetItemTooltip( "[0.0, 0.7] Discards samples behind the centre sooner, countering depth-only geometry bias. Default 0.0." );
                        ImGui::DragFloat( "Final Power", &settings.GtaoSettings.FinalValuePower, 0.01f, 0.5f, 5.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                        ImGui::SetItemTooltip( "[0.5, 5.0] occlusion = pow( occlusion, this ). Default 2.2 — raise to darken." );
                        ImGui::DragFloat( "Depth MIP Sampling Offset", &settings.GtaoSettings.DepthMIPSamplingOffset, 0.05f, 0.0f, 30.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                        ImGui::SetItemTooltip( "[2.0, 6.0] Bandwidth/quality trade-off. Lower = sharper but less temporally stable. Default 3.30." );
                    }
                } else if ( settings.AoMode == AOMode::AO_ASSAO ) {
                    ImGui::SeparatorText( "ASSAO Settings" );

                    ImGui::TextUnformatted( "Preset" ); ImGui::SameLine();
                    if ( ImGui::Button( "Low" ) ) {
                        settings.ApplyAssaoPreset(0);
                    }
                    ImGui::SameLine();
                    if ( ImGui::Button( "High" ) ) {
                        settings.ApplyAssaoPreset( 1 );
                    }
                    ImGui::SameLine();

                    if ( ImGui::Button( "Dark" ) ) {
                        settings.ApplyAssaoPreset( 2 );
                    }
                    ImGui::SetItemTooltip( "Mimics HBAO+" );
                    ImGui::SameLine();

                    if ( ImGui::Button( "Soft" ) ) {
                        settings.ApplyAssaoPreset( 3 );
                    }
                    ImGui::SetItemTooltip("Mimics GTAO");

                    ImGui::DragFloat( "Radius", &settings.AssaoSettings.Radius, 0.01f, 0.0f, 0.0f, "%.2f" );
                    ImGui::SetItemTooltip( "[0.0, ~] World (view) space size of the occlusion sphere." );
                    ImGui::DragFloat( "Shadow Multiplier", &settings.AssaoSettings.ShadowMultiplier, 0.01f, 0.0f, 5.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "[0.0, 5.0] Effect strength linear multiplier." );
                    ImGui::DragFloat( "Shadow Power", &settings.AssaoSettings.ShadowPower, 0.01f, 0.5f, 5.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "[0.5, 5.0] Effect strength pow modifier." );
                    ImGui::DragFloat( "Shadow Clamp", &settings.AssaoSettings.ShadowClamp, 0.01f, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "[0.0, 1.0] Effect max limit." );
                    ImGui::DragFloat( "Horizon Angle Threshold", &settings.AssaoSettings.HorizonAngleThreshold, 0.001f, 0.0f, 0.2f, "%.3f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "[0.0, 0.2] Limits self-shadowing." );
                    ImGui::DragFloat( "Fade Out From", &settings.AssaoSettings.FadeOutFrom, 1.0f, 0.0f, 0.0f, "%.0f" );
                    ImGui::SetItemTooltip( "[0.0, ~] Distance to start fading out the effect." );
                    ImGui::DragFloat( "Fade Out To", &settings.AssaoSettings.FadeOutTo, 1.0f, 0.0f, 0.0f, "%.0f" );
                    ImGui::SetItemTooltip( "[0.0, ~] Distance at which the effect is fully faded out." );
                    constexpr ListItem<int> assaoQuality[] = {
                        {"Lowest (-1)", -1}, {"Low (0)", 0}, {"Medium (1)", 1}, {"High (2)", 2}, {"Very High/Adaptive (3)", 3}
                    };
                    if ( ImComboBox( "Quality Level", assaoQuality, &settings.AssaoSettings.QualityLevel ) ) {
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip( "[-1, 3] Effect quality. Each level is ~2x more costly than the previous." );
                    ImGui::BeginDisabled( settings.AssaoSettings.QualityLevel != 3 );
                    ImGui::DragFloat( "Adaptive Quality Limit", &settings.AssaoSettings.AdaptiveQualityLimit, 0.01f, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "[0.0, 1.0] Only for Quality Level 3." );
                    ImGui::EndDisabled();
                    ImGui::SliderInt( "Blur Pass Count", &settings.AssaoSettings.BlurPassCount, 0, 6 );
                    ImGui::SetItemTooltip( "[0, 6] Number of edge-sensitive smart blur passes." );
                    ImGui::DragFloat( "Sharpness", &settings.AssaoSettings.Sharpness, 0.01f, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "[0.0, 1.0] How much to bleed over edges." );
                    ImGui::DragFloat( "Detail Shadow Strength", &settings.AssaoSettings.DetailShadowStrength, 0.01f, 0.0f, 5.0f, "%.2f", ImGuiSliderFlags_ClampOnInput );
                    ImGui::SetItemTooltip( "[0.0, 5.0] High-res detail AO; adds detail but reduces temporal stability." );
                }
                ImGui::PopID();
            }

        ImGui::SeparatorText( "Anti Aliasing" );
        {
            ImGui::PushID( "AntiAliasingSettings" );
            constexpr ListItem<GothicRendererSettings::E_AntiAliasingMode> antiAliasing[] = {
                {"Disabled", GothicRendererSettings::E_AntiAliasingMode::AA_NONE},
                {"SMAA", GothicRendererSettings::E_AntiAliasingMode::AA_SMAA},
                {"TAA", GothicRendererSettings::E_AntiAliasingMode::AA_TAA},
                {"FSR", GothicRendererSettings::E_AntiAliasingMode::AA_FSR},
            };
            auto selectedMode = settings.AntiAliasingMode;
            if ( ImComboBox( "Anti Aliasing", antiAliasing, &selectedMode, [&selectedMode, &settings] {
                if ( selectedMode == GothicRendererSettings::E_AntiAliasingMode::AA_FSR
                    && !GothicRendererSettings::IsTemporalUpscaler( settings.Upscaler ) ) {
                    settings.Upscaler = GothicRendererSettings::E_Upscaler::UPSCALER_FSR_3;
                }
                settings.AntiAliasingMode = selectedMode;
                } ) ) {
                ImGui::EndCombo();
            }
            {
                // Compiled into the SMAA shaders: D3D11's SMAA recompiles its own three passes on the next frame, the
                // D3D12 engine sees the shader settings key change and reloads (only SMAA.hlsl takes the macro).
                constexpr ListItem<GothicRendererSettings::E_SmaaQuality> smaaQuality[] = {
                    {"Low", GothicRendererSettings::E_SmaaQuality::SMAA_QUALITY_LOW, "Threshold 0.15, 4 search steps, no diagonal/corner detection"},
                    {"Medium", GothicRendererSettings::E_SmaaQuality::SMAA_QUALITY_MEDIUM, "Threshold 0.1, 8 search steps, no diagonal/corner detection"},
                    {"High", GothicRendererSettings::E_SmaaQuality::SMAA_QUALITY_HIGH, "Threshold 0.1, 16 search steps, 8 diagonal, corner rounding"},
                    {"Ultra", GothicRendererSettings::E_SmaaQuality::SMAA_QUALITY_ULTRA, "Threshold 0.05, 32 search steps, 16 diagonal, corner rounding"},
                };
                ImGui::BeginDisabled( settings.AntiAliasingMode != GothicRendererSettings::E_AntiAliasingMode::AA_SMAA );
                if ( ImComboBox( "SMAA Quality", smaaQuality, &settings.SmaaQuality ) ) {
                    ImGui::EndCombo();
                }
                ImGui::EndDisabled();
                ImGui::SetItemTooltip( "SMAA preset (colour edge detection). Changing this recompiles the SMAA shaders." );
            }
            ImGui::PopID();
        }

        if ( settings.RendererMode == GothicRendererSettings::RM_ForwardPlus || Engine::IsModernBackend() ) {
            static const std::vector<ListItem<int>> msaaSamples = {
                { "Off", 1 },
                { "2x",  2 },
                { "4x",  4 },
                { "8x",  8 },
            };
            if ( ImComboBox( "MSAA", msaaSamples, &settings.MSAASamples ) ) {
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip( "Forward+ only: hardware multisample anti-aliasing for opaque geometry. Mutually exclusive with TAA/FSR." );
        }

        ImGui::SeparatorText( "Sharpening" );
        {
            ImGui::PushID( "SharpeningSettings" );
            constexpr ListItem<GothicRendererSettings::E_SharpeningMode> sharpenModes[] = {
                {"Disabled", GothicRendererSettings::E_SharpeningMode::SHARPEN_NONE},
                {"Simple", GothicRendererSettings::E_SharpeningMode::SHARPEN_SIMPLE},
                {"CAS", GothicRendererSettings::E_SharpeningMode::SHARPEN_CAS},
            };
            if ( ImComboBox( "Mode", sharpenModes, &settings.SharpeningMode ) ) {
                ImGui::EndCombo();
            }
            ImGui::BeginDisabled( !settings.SharpeningMode );
            {
                ImGui::DragFloat( "Factor", &settings.SharpenFactor, 0.001f, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_::ImGuiSliderFlags_AlwaysClamp );
                ImGui::EndDisabled();
            }
            ImGui::PopID();
        }

    }
    ImGui::End();
}

void ImGuiShim::RenderAdvancedSettingsWindow()
{
    // Autosized settings by child objects & centered
    IM_ASSERT( ImGui::GetCurrentContext() != NULL && "Missing Dear ImGui context!" );
    IMGUI_CHECKVERSION();

    auto windowSize = CurrentResolution;
    
    int numCols = m_FrameStatisticsVisible ? 4 : 3;
    auto columnWidth = static_cast<float>(windowSize.x) / numCols;
    auto columnOffset = 0.0f;
    auto columnHeight = std::max( 400.0f, static_cast<float>(windowSize.y) / 2.f );

    GothicRendererSettings& settings = Engine::GAPI->GetRendererState().RendererSettings;
    ImGuiSettings::FixupSettings( settings );

    static bool lastStatisticsVisible = m_FrameStatisticsVisible;
    bool forceReappear = false;
    if ( m_FrameStatisticsVisible != lastStatisticsVisible ) {
        lastStatisticsVisible = m_FrameStatisticsVisible;
        forceReappear = true;
    }
    int ImGuiCond_Appearing_Or_ForceReappear = forceReappear ? ImGuiCond_Always : ImGuiCond_Appearing;
    
    ImGui::SetNextWindowPos( ImVec2( columnOffset, 0.0f ), ImGuiCond_Appearing_Or_ForceReappear, ImVec2( 0, 0 ) );
    ImGui::SetNextWindowSize( ImVec2( columnWidth, columnHeight ), ImGuiCond_Appearing_Or_ForceReappear );
    RenderAdvancedColumn1( settings, Engine::GAPI );
    columnOffset += columnWidth;

    ImGui::SetNextWindowPos( ImVec2( columnOffset, 0.0f ), ImGuiCond_Appearing_Or_ForceReappear, ImVec2( 0, 0 ) );
    ImGui::SetNextWindowSize( ImVec2( columnWidth, columnHeight ), ImGuiCond_Appearing_Or_ForceReappear );
    RenderAdvancedColumn2( settings, Engine::GAPI );
    columnOffset += columnWidth;

    if (m_FrameStatisticsVisible)
    {
        ImGui::SetNextWindowPos( ImVec2( columnOffset, 0.0f ), ImGuiCond_Appearing_Or_ForceReappear, ImVec2( 0, 0 ) );
        ImGui::SetNextWindowSize( ImVec2( columnWidth, columnHeight ), ImGuiCond_Appearing_Or_ForceReappear );
        RenderAdvancedColumn3( settings, Engine::GAPI );
        columnOffset += columnWidth;
    }

    ImGui::SetNextWindowPos( ImVec2( columnOffset, 0.0f ), ImGuiCond_Appearing_Or_ForceReappear, ImVec2( 0, 0 ) );
    ImGui::SetNextWindowSize( ImVec2( columnWidth, columnHeight ), ImGuiCond_Appearing_Or_ForceReappear );
    RenderAdvancedColumn4( settings, Engine::GAPI );

}
