// DLSS upscaling through NVIDIA Streamline, loaded from files the player adds. Only Streamline's MIT-licensed headers are used.
#include "../D3D11Engine/pch.h"
#include "../D3D11Engine/D3D12Engine/D3D12Rhi.h"
#include "../D3D11Engine/RHI/GpuDebug.h"
#include <Streamline/sl.h>
#include <Streamline/sl_dlss.h>
#include <filesystem>
#include <softpub.h>
#include <wintrust.h>
#include "Dlss.h"
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

using Microsoft::WRL::ComPtr;

namespace {
    constexpr const wchar_t* kFiles[] = { L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss.dll", L"nvngx_dlss.dll" };
    constexpr sl::Feature kFeatures[] = { sl::kFeatureDLSS };
    const sl::ViewportHandle kViewport( 0u );

    struct {
        PFun_slInit* Init;
        PFun_slShutdown* Shutdown;
        PFun_slSetD3DDevice* SetD3DDevice;
        PFun_slIsFeatureSupported* IsFeatureSupported;
        PFun_slGetFeatureFunction* GetFeatureFunction;
        PFun_slGetNewFrameToken* GetNewFrameToken;
        PFun_slSetConstants* SetConstants;
        PFun_slEvaluateFeature* EvaluateFeature;
        PFun_slFreeResources* FreeResources;
        PFun_slUpgradeInterface* UpgradeInterface;
        PFun_slDLSSSetOptions* SetOptions;
        PFun_slDLSSGetOptimalSettings* GetOptimalSettings;
    } g_Sl = {};
    bool g_Ready = false;

    std::string Narrow( const wchar_t* text ) { return std::filesystem::path( text ).string(); }

    void Message( sl::LogType type, const char* message ) {
        std::string_view text = message ? message : "";
        while ( !text.empty() && ( text.back() == '\n' || text.back() == '\r' ) ) text.remove_suffix( 1 );
        if ( type == sl::LogType::eError ) Logging::Err( "Render host: Streamline: {}", text );
        else if ( type == sl::LogType::eWarn ) Logging::Wrn( "Render host: Streamline: {}", text );
        else Logging::Inf( "Render host: Streamline: {}", text );
    }

    /** A valid Windows signature whose certificate was issued to NVIDIA. */
    bool SignedByNvidia( const std::wstring& path, HANDLE file ) {
        WINTRUST_FILE_INFO info = { sizeof( info ) };
        info.pcwszFilePath = path.c_str();
        info.hFile = file;
        WINTRUST_DATA data = { sizeof( data ) };
        data.dwUIChoice = WTD_UI_NONE;
        data.fdwRevocationChecks = WTD_REVOKE_NONE;   // no network access while the game starts
        data.dwUnionChoice = WTD_CHOICE_FILE;
        data.pFile = &info;
        data.dwStateAction = WTD_STATEACTION_VERIFY;
        data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
        GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        const HWND noWindow = static_cast<HWND>( INVALID_HANDLE_VALUE );
        bool ok = WinVerifyTrust( noWindow, &action, &data ) == ERROR_SUCCESS;
        if ( ok ) {
            wchar_t name[256] = {};
            CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData( data.hWVTStateData );
            CRYPT_PROVIDER_SGNR* signer = provider ? WTHelperGetProvSignerFromChain( provider, 0, FALSE, 0 ) : nullptr;
            CRYPT_PROVIDER_CERT* cert = signer ? WTHelperGetProvCertFromChain( signer, 0 ) : nullptr;
            if ( cert ) CertGetNameStringW( cert->pCert, CERT_NAME_ATTR_TYPE, 0, const_cast<char*>( szOID_ORGANIZATION_NAME ), name, static_cast<DWORD>( std::size( name ) ) );
            ok = _wcsicmp( name, L"NVIDIA Corporation" ) == 0;
        }
        data.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust( noWindow, &action, &data );
        return ok;
    }

    template<class T> bool Get( HMODULE dll, const char* name, T*& out ) {
        out = reinterpret_cast<T*>( GetProcAddress( dll, name ) );
        return out != nullptr;
    }

    /** The mode whose range holds this render size; the closest usual scale comes first. */
    sl::DLSSMode FindMode( const Rhi::FsrContextDesc& d ) {
        using M = sl::DLSSMode;
        const float scale = static_cast<float>( d.RenderWidth ) / static_cast<float>( d.UpscaleWidth );
        std::array<std::pair<float, M>, 5> modes = { { { 1.0f, M::eDLAA }, { 0.667f, M::eMaxQuality }, { 0.58f, M::eBalanced }, { 0.5f, M::eMaxPerformance }, { 0.333f, M::eUltraPerformance } } };
        std::ranges::sort( modes, {}, [scale]( const auto& m ) { return std::abs( m.first - scale ); } );
        for ( const auto& [usual, mode] : modes ) {
            if ( mode == M::eDLAA ) {
                if ( d.RenderWidth == d.UpscaleWidth && d.RenderHeight == d.UpscaleHeight ) return mode;
                continue;
            }
            sl::DLSSOptions options;
            options.mode = mode;
            options.outputWidth = d.UpscaleWidth;
            options.outputHeight = d.UpscaleHeight;
            sl::DLSSOptimalSettings s;
            if ( g_Sl.GetOptimalSettings( options, s ) != sl::Result::eOk ) continue;
            const auto fits = []( UINT size, UINT optimal, UINT low, UINT high ) { return size + 1 >= std::min( low ? low : optimal, optimal ) && size <= std::max( high, optimal ) + 1; };
            if ( fits( d.RenderWidth, s.optimalRenderWidth, s.renderWidthMin, s.renderWidthMax ) && fits( d.RenderHeight, s.optimalRenderHeight, s.renderHeightMin, s.renderHeightMax ) ) {
                if ( d.RenderWidth != s.optimalRenderWidth || d.RenderHeight != s.optimalRenderHeight )
                    Logging::Inf( "Render host: DLSS recommends {}x{} here, not {}x{}.", s.optimalRenderWidth, s.optimalRenderHeight, d.RenderWidth, d.RenderHeight );
                return mode;
            }
        }
        return M::eOff;
    }

    class DlssContext final : public Rhi::FsrContext {
    public:
        DlssContext() { s_Current = this; }
        ~DlssContext() override {   // the game waited for the GPU before it let go
            g_Sl.FreeResources( sl::kFeatureDLSS, kViewport );
            s_Current = nullptr;
        }
        inline static DlssContext* s_Current = nullptr;   // the game drops the old upscaler before it makes another
    };

    Rhi::DlssState LoadFrom( const std::filesystem::path& dir, Rhi::Device* device ) {
        std::string missing;
        std::error_code ec;
        for ( const wchar_t* name : kFiles )
            if ( !std::filesystem::exists( dir / name, ec ) ) missing += ( missing.empty() ? "" : ", " ) + Narrow( name );
        if ( !missing.empty() ) {
            Logging::Inf( "Render host: no DLSS: {} not found in {}.", missing, dir.string() );
            return Rhi::DlssState::FilesMissing;
        }
        // Kept open without write sharing, so a checked file cannot be exchanged before it is loaded.
        for ( const wchar_t* name : kFiles ) {
            const std::wstring path = ( dir / name ).wstring();
            const HANDLE file = CreateFileW( path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr );
            if ( file == INVALID_HANDLE_VALUE || !SignedByNvidia( path, file ) ) {
                Logging::Err( "Render host: no DLSS: {} has no valid NVIDIA signature and was not loaded.", Narrow( name ) );
                if ( file != INVALID_HANDLE_VALUE ) CloseHandle( file );
                return Rhi::DlssState::NotSigned;
            }
        }
        const HMODULE dll = LoadLibraryExW( ( dir / kFiles[0] ).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS );
        if ( !dll || !Get( dll, "slInit", g_Sl.Init ) || !Get( dll, "slShutdown", g_Sl.Shutdown ) || !Get( dll, "slSetD3DDevice", g_Sl.SetD3DDevice ) || !Get( dll, "slIsFeatureSupported", g_Sl.IsFeatureSupported )
            || !Get( dll, "slGetFeatureFunction", g_Sl.GetFeatureFunction ) || !Get( dll, "slGetNewFrameToken", g_Sl.GetNewFrameToken )
            || !Get( dll, "slSetConstants", g_Sl.SetConstants ) || !Get( dll, "slEvaluateFeature", g_Sl.EvaluateFeature )
            || !Get( dll, "slFreeResources", g_Sl.FreeResources ) || !Get( dll, "slUpgradeInterface", g_Sl.UpgradeInterface ) ) {
            Logging::Err( "Render host: no DLSS: sl.interposer.dll was not loaded or lacks functions (error {}).", GetLastError() );
            return Rhi::DlssState::Failed;
        }

        const std::wstring folder = dir.wstring();
        const wchar_t* folders[] = { folder.c_str() };
        sl::Preferences pref;
        pref.pathsToPlugins = folders;
        pref.numPathsToPlugins = 1;
        pref.logMessageCallback = &Message;
        // Asks for no updates. The DLSS override in the player's own driver settings can still bring newer NVIDIA files.
        pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking;
        pref.featuresToLoad = kFeatures;
        pref.numFeaturesToLoad = static_cast<uint32_t>( std::size( kFeatures ) );
        pref.engineVersion = "1.0";
        pref.projectId = "6f0c1c5e-0a4b-4c0e-9a57-3b2f7d1e8c46";
        pref.renderAPI = sl::RenderAPI::eD3D12;
        const auto failed = []( const char* step, sl::Result r ) {
            Logging::Err( "Render host: no DLSS: {} failed (Streamline result {}).", step, static_cast<int>( r ) );
            g_Sl.Shutdown();   // nothing of it stays active
            return r == sl::Result::eErrorDriverOutOfDate ? Rhi::DlssState::DriverTooOld
                : r == sl::Result::eErrorNoSupportedAdapterFound || r == sl::Result::eErrorAdapterNotSupported || r == sl::Result::eErrorFeatureNotSupported ? Rhi::DlssState::NoRtxCard
                : Rhi::DlssState::Failed;
        };
        sl::Result r = g_Sl.Init( pref, sl::kSDKVersion );
        if ( r != sl::Result::eOk ) return failed( "slInit", r );
        LUID luid = device->GetCaps().AdapterLuid;
        sl::AdapterInfo adapter;
        adapter.deviceLUID = reinterpret_cast<uint8_t*>( &luid );
        adapter.deviceLUIDSizeInBytes = sizeof( luid );
        r = g_Sl.IsFeatureSupported( sl::kFeatureDLSS, adapter );
        if ( r != sl::Result::eOk ) return failed( "the check of the graphics card", r );
        r = g_Sl.SetD3DDevice( D3D12Rhi::NativeDevice( device ) );
        if ( r != sl::Result::eOk ) return failed( "slSetD3DDevice", r );
        void *setOptions = nullptr, *optimal = nullptr;
        r = g_Sl.GetFeatureFunction( sl::kFeatureDLSS, "slDLSSSetOptions", setOptions );
        if ( r == sl::Result::eOk ) r = g_Sl.GetFeatureFunction( sl::kFeatureDLSS, "slDLSSGetOptimalSettings", optimal );
        if ( r != sl::Result::eOk || !setOptions || !optimal ) return failed( "loading sl.dlss.dll", r );
        g_Sl.SetOptions = reinterpret_cast<PFun_slDLSSSetOptions*>( setOptions );
        g_Sl.GetOptimalSettings = reinterpret_cast<PFun_slDLSSGetOptimalSettings*>( optimal );
        g_Ready = true;
        Logging::Inf( "Render host: DLSS is available." );
        return Rhi::DlssState::Ready;
    }
}

namespace HostDlss {
    Rhi::DlssState Load( Rhi::Device* device ) {
        // -RENDERHOSTDLSSANY: go through the files on other cards too, to test that.
        if ( device->GetCaps().VendorId != 0x10DE && !GpuDebug::CommandLineHas( "-RENDERHOSTDLSSANY" ) ) return Rhi::DlssState::NoRtxCard;
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW( nullptr, exe, MAX_PATH );
        return LoadFrom( std::filesystem::path( exe ).parent_path() / L"DLSS", device );
    }

    ComPtr<IDXGISwapChain3> HookPresent( IDXGISwapChain3* swapchain ) {
        ComPtr<IDXGISwapChain3> result = swapchain;
        void* proxy = swapchain;
        if ( !g_Ready || g_Sl.UpgradeInterface( &proxy ) != sl::Result::eOk || proxy == swapchain ) return result;
        result.Attach( static_cast<IDXGISwapChain3*>( proxy ) );   // holds its own reference to the swapchain
        return result;
    }

    HRESULT Create( const Rhi::FsrContextDesc& desc, Rhi::FsrContext** out ) {
        if ( !g_Ready ) return E_NOTIMPL;
        sl::DLSSOptions options;
        options.mode = FindMode( desc );
        if ( options.mode == sl::DLSSMode::eOff ) {
            Logging::Err( "Render host: DLSS has no mode for {}x{} -> {}x{}.", desc.RenderWidth, desc.RenderHeight, desc.UpscaleWidth, desc.UpscaleHeight );
            return E_INVALIDARG;
        }
        options.outputWidth = desc.UpscaleWidth;
        options.outputHeight = desc.UpscaleHeight;
        options.colorBuffersHDR = sl::Boolean::eTrue;
        options.useAutoExposure = sl::Boolean::eTrue;   // as for FSR
        const sl::Result r = g_Sl.SetOptions( kViewport, options );
        if ( r != sl::Result::eOk ) {
            Logging::Err( "Render host: slDLSSSetOptions failed ({}).", static_cast<int>( r ) );
            return E_FAIL;
        }
        constexpr const char* names[] = { "off", "Performance", "Balanced", "Quality", "Ultra Performance", "Ultra Quality", "DLAA" };
        Logging::Inf( "Render host: DLSS {} ready ({}x{} -> {}x{}).", names[static_cast<uint32_t>( options.mode )], desc.RenderWidth, desc.RenderHeight, desc.UpscaleWidth, desc.UpscaleHeight );
        *out = new DlssContext;
        return S_OK;
    }

    bool Owns( const Rhi::FsrContext* context ) { return context && context == DlssContext::s_Current; }

    int32_t Dispatch( Rhi::CommandList* list, const Rhi::FsrDispatch& d ) {
        sl::FrameToken* frame = nullptr;
        sl::Result r = g_Sl.GetNewFrameToken( frame, nullptr );
        if ( r != sl::Result::eOk ) return static_cast<int32_t>( r );

        // DLSS reads the motion vectors, jitter, reset and depth direction; the camera is only there because Streamline wants it filled in.
        const float aspect = static_cast<float>( d.UpscaleWidth ) / static_cast<float>( d.UpscaleHeight );
        const float y = 1.0f / std::tan( d.FovY * 0.5f ), x = y / aspect, n = d.CameraFar;
        const sl::float4 X( 1, 0, 0, 0 ), Y( 0, 1, 0, 0 ), Z( 0, 0, 1, 0 ), W( 0, 0, 0, 1 );
        sl::Constants c;
        c.cameraViewToClip = { { { x, 0, 0, 0 }, { 0, y, 0, 0 }, { 0, 0, 0, 1 }, { 0, 0, n, 0 } } };
        c.clipToCameraView = { { { 1 / x, 0, 0, 0 }, { 0, 1 / y, 0, 0 }, { 0, 0, 0, 1 / n }, { 0, 0, 1, 0 } } };
        c.clipToPrevClip = { { X, Y, Z, W } };
        c.prevClipToClip = { { X, Y, Z, W } };
        c.jitterOffset = { d.JitterX, d.JitterY };
        c.mvecScale = { 1.0f, 1.0f };   // velocity is in UVs
        c.cameraPinholeOffset = { 0, 0 };
        c.cameraPos = { 0, 0, 0 };
        c.cameraUp = { 0, 1, 0 };
        c.cameraRight = { 1, 0, 0 };
        c.cameraFwd = { 0, 0, 1 };
        c.cameraNear = n;
        c.cameraFar = 1e6f;
        c.cameraFOV = d.FovY;
        c.cameraAspectRatio = aspect;
        c.depthInverted = sl::Boolean::eTrue;
        c.cameraMotionIncluded = sl::Boolean::eTrue;
        c.motionVectors3D = sl::Boolean::eFalse;
        c.reset = d.Reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        r = g_Sl.SetConstants( c, *frame, kViewport );
        if ( r != sl::Result::eOk ) return static_cast<int32_t>( r );

        // The states Streamline asks for itself, so it adds no legacy barriers: the inputs are tracked with enhanced ones.
        constexpr uint32_t kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const auto wrap = []( Rhi::Resource* resource, uint32_t state ) { return sl::Resource( sl::ResourceType::eTex2d, resource ? D3D12Rhi::Native( resource ) : nullptr, state ); };
        sl::Resource color = wrap( d.Color, kRead ), depth = wrap( d.Depth, kRead ), velocity = wrap( d.Velocity, kRead ), reactive = wrap( d.Reactive, kRead ),
            output = wrap( d.Output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        const sl::Extent in = { 0, 0, d.RenderWidth, d.RenderHeight }, out = { 0, 0, d.UpscaleWidth, d.UpscaleHeight };
        constexpr auto kLife = sl::ResourceLifecycle::eValidUntilEvaluate;
        const sl::ResourceTag tags[] = { { &color, sl::kBufferTypeScalingInputColor, kLife, &in }, { &output, sl::kBufferTypeScalingOutputColor, kLife, &out },
            { &depth, sl::kBufferTypeDepth, kLife, &in }, { &velocity, sl::kBufferTypeMotionVectors, kLife, &in }, { &reactive, sl::kBufferTypeBiasCurrentColorHint, kLife, &in } };
        const sl::BaseStructure* inputs[] = { &kViewport, &tags[0], &tags[1], &tags[2], &tags[3], &tags[4] };

        ID3D12GraphicsCommandList* native = D3D12Rhi::Native( list );
        D3D12_RESOURCE_BARRIER b = {};   // legacy, like NVIDIA's own on this texture
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { D3D12Rhi::Native( d.Output ), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
        native->ResourceBarrier( 1, &b );
        r = g_Sl.EvaluateFeature( sl::kFeatureDLSS, *frame, inputs, d.Reactive ? 6 : 5, native );
        std::swap( b.Transition.StateBefore, b.Transition.StateAfter );
        native->ResourceBarrier( 1, &b );
        return r == sl::Result::eWarnOutOfVRAM ? 0 : static_cast<int32_t>( r );
    }
}
