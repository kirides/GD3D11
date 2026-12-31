#include "pch.h"
#include "VdfsLock.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "D3D11GraphicsEngine.h"
#include "HookExceptionFilter.h"
#include "LifetimeDebug.h"
#include "EngineLifetime.h"
#include "ThreadPool.h"
#include "ImGuiShim.h"
#include "D3D12Engine/D3D12Device.h"
#include "D3D12Engine/D3D12GraphicsEngine.h"
#include "SqliteBlobStore.h"
#include "Toolbox.h"
#include "AutomationInput.h"
#include "D3D7/MyDirectDrawSurface7.h"
#include "D3D7/MyDirect3DVertexBuffer7.h"

#include <algorithm>
#include <map>
#include <utility>
#include "ReplacementTextures.h"
#include "TextureStreamer.h"
#include "TextureMipCache.h"
#include "TextureZstdLoader.h"

//#define TESTING

namespace Engine {

    /** Reads the requested graphics backend before the full settings load runs.
        INI: [Display] GraphicsAPI=D3D11|D3D12|Vulkan (absent -> D3D11). CLI: -GD3D12 / -GD3D11 / -GVULKAN override. */
    /** UserSettings.ini resolved from the exe (<game>\System\Gothic2.exe -> <game>\), since the CWD isn't the game root yet. */
    static std::string MenuSettingsIniPath() {
        std::string ini( MAX_PATH, '\0' );
        ini.resize( GetModuleFileNameA( nullptr, ini.data(), MAX_PATH ) );
        for ( int i = 0; i < 2; ++i ) { // strip exe name, then the System folder
            const auto sep = ini.find_last_of( "\\/" );
            ini.erase( sep == std::string::npos ? 0 : sep );
        }
        if ( !ini.empty() ) {
            ini.append( "\\" ).append( MENU_SETTINGS_FILE );
        }
        return ini;
    }

    /** Every "section, key" -> value of an ini file */
    using IniValues = std::map<std::pair<std::string, std::string>, std::string>;
    static IniValues s_SavedUserSettings;

    static IniValues ReadIniValues( const std::string& ini ) {
        IniValues values;
        std::vector<char> names( 1 << 16 ), lines( 1 << 16 );   // both hold null-separated strings
        GetPrivateProfileSectionNamesA( names.data(), static_cast<DWORD>( names.size() ), ini.c_str() );
        for ( const char* section = names.data(); *section; section += strlen( section ) + 1 ) {
            GetPrivateProfileSectionA( section, lines.data(), static_cast<DWORD>( lines.size() ), ini.c_str() );
            for ( const char* line = lines.data(); *line; line += strlen( line ) + 1 ) {
                if ( const char* eq = strchr( line, '=' ) )
                    values.try_emplace( { section, std::string( line, eq ) }, eq + 1 );
            }
        }
        return values;
    }

    void RememberUserSettings() {
        if ( const std::string ini = MenuSettingsIniPath(); !ini.empty() ) s_SavedUserSettings = ReadIniValues( ini );
    }

    void RestoreUserSettings() {
        const IniValues saved = std::exchange( s_SavedUserSettings, {} );
        if ( saved.empty() ) return;

        const std::string ini = MenuSettingsIniPath();
        for ( const auto& [name, value] : ReadIniValues( ini ) ) {
            const auto it = saved.find( name );
            if ( it == saved.end() || it->second == value ) continue;   // not saved by the player: the plugin's value stays
            const auto& [section, key] = name;
            if ( WritePrivateProfileStringA( section.c_str(), key.c_str(), it->second.c_str(), ini.c_str() ) )
                Logging::Inf( "UserSettings: a plugin or mod set [{}] {}={} at startup, restored the saved {}", section, key, value, it->second );
            else
                Logging::Wrn( "UserSettings: could not restore [{}] {}={} (error {})", section, key, it->second, GetLastError() );
        }
    }

    static GothicRendererSettings::E_GraphicsAPI ReadRequestedGraphicsAPI() {
        auto requested = GothicRendererSettings::GRAPHICS_API_D3D11;

        if ( const std::string ini = MenuSettingsIniPath(); !ini.empty() ) {
            char apiBuf[64] = {};
            ::GetPrivateProfileStringA( "Display", "GraphicsAPI", "D3D11", apiBuf, sizeof( apiBuf ), ini.c_str() );
            requested = GothicRendererSettings::ParseGraphicsAPI( apiBuf );
        }

        // CLI override (parity with the other -G* switches). Uppercase-normalized substring match.
        if ( const char* cmdLine = GetCommandLineA() ) {
            std::string upper = cmdLine;
            std::transform( upper.begin(), upper.end(), upper.begin(), ::toupper );
            if ( upper.find( "-GVULKAN" ) != std::string::npos )
                requested = GothicRendererSettings::GRAPHICS_API_VULKAN;
            else if ( upper.find( "-GD3D12" ) != std::string::npos )
                requested = GothicRendererSettings::GRAPHICS_API_D3D12;
            else if ( upper.find( "-GD3D11" ) != std::string::npos )
                requested = GothicRendererSettings::GRAPHICS_API_D3D11;
        }

        // For implementation purposes force dx12
        // requested = GothicRendererSettings::GRAPHICS_API_D3D12;
        
        return requested;
    }

    bool IsD3D12Requested() {
        return ReadRequestedGraphicsAPI() == GothicRendererSettings::GRAPHICS_API_D3D12;
    }

    bool IsVulkanRequested() {
        return ReadRequestedGraphicsAPI() == GothicRendererSettings::GRAPHICS_API_VULKAN;
    }

    /** The graphics engine's EngineLifetime listener (see CreateGraphicsEngine). */
    static uint64_t s_GraphicsEngineLifetimeSub = 0;

    /** Creates main graphics engine */
    void CreateGraphicsEngine() {
        Logging::Inf( "Creating Main graphics engine" );
        VdfsLock::Install();   // something may have cleared the engine's since DLL load (Archolos)
        VdfsLock::LogState();
        AutomationInput::Init();

        // Backend selection. D3D11 is the default and the fallback for both D3D12 and Vulkan.
        GraphicsEngine = nullptr;
        IsD3D12Backend = false;
        IsVulkanBackend = false;
        bool initialized = false;   // set when the chosen backend's Init() has already run below
        const auto requestedApi = ReadRequestedGraphicsAPI();

        // First run (no ini yet): the modern renderer starts from the same defaults its reset button gives.
        auto& settings = GAPI->GetRendererState().RendererSettings;
        const bool freshSettings = !Toolbox::FileExists( MenuSettingsIniPath() );
        const GothicRendererSettings loadedSettings = settings;
        auto initModernBackend = [&] {
            if ( freshSettings ) settings.ApplyDx12Defaults();
            if ( GraphicsEngine->Init() == XRESULT::XR_SUCCESS ) return true;
            settings = loadedSettings; // the D3D11 fallback must not inherit the modern defaults
            return false;
        };

        if ( requestedApi == GothicRendererSettings::GRAPHICS_API_VULKAN ) {
            settings.GraphicsAPI = GothicRendererSettings::GRAPHICS_API_VULKAN;
            GraphicsEngine = new D3D12GraphicsEngine( Rhi::Backend::Vulkan );
            if ( initModernBackend() ) {
                initialized = true;
                IsVulkanBackend = true;
            } else {
                // VulkanDevice::Init / the engine have already logged the reason.
                SAFE_DELETE( GraphicsEngine );
                Logging::Wrn( "The Vulkan backend failed to initialize. Falling back to Direct3D 11." );
            }
        } else if ( requestedApi == GothicRendererSettings::GRAPHICS_API_D3D12 ) {
            settings.GraphicsAPI = GothicRendererSettings::GRAPHICS_API_D3D12;
            GraphicsEngine = new D3D12GraphicsEngine;
            if ( initModernBackend() ) {
                initialized = true;
                IsD3D12Backend = true;
            } else {
                SAFE_DELETE( GraphicsEngine );
                
                Logging::Wrn( "The Direct3D 12 backend failed to initialize. Falling back to Direct3D 11." );
                
                std::string deviceDesc, reason;
                if (!D3D12Device::IsAvailable( &deviceDesc, &reason ))
                {
                    Logging::Wrn( "Direct3D 12 was requested but is unavailable: {}. Using Direct3D 11. GPU: {}", reason, deviceDesc );
                }
            }
        }

        if ( !GraphicsEngine ) {
            settings.GraphicsAPI = GothicRendererSettings::GRAPHICS_API_D3D11;
            GraphicsEngine = new D3D11GraphicsEngine;
        }

        if ( !GraphicsEngine ) {
            Logging::ErrBox( "Failed to create GraphicsEngine! Out of memory!" );
            exit( 0 );
        }

        ImGuiHandle = new ImGuiShim;

        if ( !initialized ) {
            XLE( GraphicsEngine->Init() );
        }

        // Backstop for every backend cache keyed by a vob's address (point-light slots, baked shadow casters, the
        // GPU scene table, the editor selection): whatever GothicAPI decided about the vob's world, a vob the
        // engine destroys is dropped from all of them. OnVobRemovedFromWorld matches by pointer only and is
        // idempotent, so the usual call from GothicAPI before this one is harmless.
        s_GraphicsEngineLifetimeSub = EngineLifetime::Subscribe( EngineLifetime::Kind::Vob, 100, "GraphicsEngine",
            []( EngineLifetime::Event event, void* object, EngineLifetime::Handle, void* ) {
                if ( event == EngineLifetime::Event::Destroyed && GraphicsEngine )
                    GraphicsEngine->OnVobRemovedFromWorld( static_cast<zCVob*>( object ) );
            } );

        // Create threadpool
        RenderingThreadPool = new ThreadPool(L"GD3D11-Render");
        WorkerThreadPool = new ThreadPool(L"GD3D11-Worker");
        ReplacementTextures::StartListing( GAPI->GetStartDirectory(), GAPI->GetGameName() );
    }

    /** Creates the Global GAPI-Object */
    void CreateGothicAPI() {
        Logging::Inf( "GD3D11 {}", VERSION_STRING );

        Logging::Inf( "Loading modules for stacktracer" );
        InitCrashStackWalker();
        LifetimeDebug::LogActiveSwitches();

        Logging::Inf( "Initializing GothicAPI" );

        GAPI = new GothicAPI;
        if ( !GAPI ) {
            Logging::ErrBox( "Failed to create GothicAPI!" );
            exit( 0 );
        }
    }

    /** Closes the blob stores and drains the log. Runs once. */
    static void FlushPersistentState() {
        static std::atomic_bool s_flushed;
        if ( s_flushed.exchange( true ) ) return;

        // Closing the last WAL connection checkpoints and deletes the -wal/-shm files. See SqliteBlobStore::CloseAll().
        SqliteBlobStore::CloseAll();

        // Drains the async log queue on this thread; never joins the worker (may be under the loader lock).
        Logging::Shutdown();
    }

    /** Kills the process if it still runs `timeoutMs` from now; ExitProcess ends this thread once the exit succeeds. */
    static void StartShutdownWatchdog( UINT exitCode, DWORD timeoutMs, const char* stage ) {
        std::thread( [exitCode, timeoutMs, stage] {
            Sleep( timeoutMs );
            Logging::Err( "{} did not finish within {} seconds, terminating the process.", stage, timeoutMs / 1000 );
            // On its own thread: closing the blob stores can wait on a running compaction or on the hung thread
            std::thread( FlushPersistentState ).detach();
            Sleep( 1000 );
            Logging::Shutdown();
            TerminateProcess( GetCurrentProcess(), exitCode );
        } ).detach();
    }

    /** Deletes the backend; on D3D12 logs device references that outlive it (leaked objects keep the device alive). */
    static void DeleteGraphicsEngine() {
        Microsoft::WRL::ComPtr<ID3D12Device> d3d12Device;
        if ( IsD3D12Backend ) {
            d3d12Device = static_cast<D3D12GraphicsEngine*>( GraphicsEngine )->GetD3DDevice();
        }

        EngineLifetime::Unsubscribe( s_GraphicsEngineLifetimeSub );
        s_GraphicsEngineLifetimeSub = 0;
        SAFE_DELETE( GraphicsEngine );

        if ( d3d12Device ) {
            Microsoft::WRL::ComPtr<ID3D12DebugDevice> debugDevice;
            if ( SUCCEEDED( d3d12Device.As( &debugDevice ) ) ) {
                debugDevice->ReportLiveDeviceObjects( D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL );
                debugDevice.Reset();
            }
            if ( const ULONG refs = d3d12Device.Reset() ) {
                Logging::Wrn( "D3D12 device still has {} references after shutdown", refs );
            }
        }
    }

    /** Ends everything that reads game files on another thread. */
    static void StopBackgroundLoads() {
        if ( WorkerThreadPool ) WorkerThreadPool->clearAndFlush();
        if ( RenderingThreadPool ) RenderingThreadPool->clearAndFlush();
        TextureMipCache::Shutdown();
        TextureStreamer::Shutdown();
    }

    /** Ordered teardown: world, worker jobs, UI, Gothic's leaked D3D7 objects, GAPI, backend, pools. */
    static void ShutDownEngine( UINT exitCode ) {
        StartShutdownWatchdog( exitCode, 5000, "Shutdown" );
        Logging::Inf( "Shutting down..." );

        if ( GraphicsEngine ) {
            GAPI->PrepareShutdown();
        }
        StopBackgroundLoads();
        TextureZstdLoader::LogSummary( "shutdown" );

        // Shader compiles read the settings from GAPI
        if ( GraphicsEngine && IsModernBackend() ) static_cast<D3D12GraphicsEngine*>( GraphicsEngine )->FinishPipelineBuilds();

        // The ImGui DX12/Vulkan backends destroy their pipelines immediately; the last frame may still use them.
        if ( GraphicsEngine ) GraphicsEngine->WaitForGpuIdle();
        SAFE_DELETE( ImGuiHandle );
        if ( GraphicsEngine ) {
            MyDirectDrawSurface7::ReleaseAllEngineTextures();
            MyDirect3DVertexBuffer7::ReleaseAllEngineBuffers();
        }
        SAFE_DELETE( GAPI );
        DeleteGraphicsEngine();
        SAFE_DELETE( RenderingThreadPool );
        SAFE_DELETE( WorkerThreadPool );

        Logging::Inf( "Shutdown complete." );
        FlushPersistentState();
    }

    void OnGameManagerDone() {
        static std::atomic_bool s_released;
        if ( s_released.exchange( true ) ) return;
        // Also covers the game's and the plugins' exit code, which runs between here and our ExitProcess hook
        StartShutdownWatchdog( 0, 15000, "Game exit" );

        if ( !GAPI || !GraphicsEngine || GetCurrentThreadId() != GAPI->GetMainThreadID() ) return;

        // A zCObject whose last reference is ours gets deleted right here, while its class-def still exists.
        Logging::Inf( "Releasing engine objects before the game exits" );
        GAPI->PrepareShutdown();
        // The exit code of the C runtime closes the archives before our ExitProcess hook runs
        StopBackgroundLoads();
    }

    void OnProcessExit( UINT exitCode ) {
        // exit() has already run the game's static destructors: whatever references are still held (Done
        // never ran, a worker called exit, objects the D3D12 point shadows hold) must not be released now.
        zCObject_DisableReleasesForExit();

        static std::atomic_bool s_exiting;
        if ( s_exiting.exchange( true ) ) return;

        // A crash handler or worker calling exit gets the minimal path: the main thread may be mid-frame.
        if ( GAPI && GetCurrentThreadId() == GAPI->GetMainThreadID() ) {
            ShutDownEngine( exitCode );
        } else {
            StartShutdownWatchdog( exitCode, 5000, "Exit from a worker thread" );
            FlushPersistentState();
        }
    }

    void OnProcessDetach() {
        FlushPersistentState();
    }

};
