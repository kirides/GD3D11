// DLSS upscaling, DLSS frame generation and Reflex through NVIDIA Streamline, loaded from files the player adds. Only Streamline's MIT-licensed headers are used.
#include "../D3D11Engine/pch.h"
#include "../D3D11Engine/D3D12Engine/D3D12Rhi.h"
#include "../D3D11Engine/RHI/GpuDebug.h"
#include <Streamline/sl.h>
#include <Streamline/sl_dlss.h>
#include <Streamline/sl_dlss_g.h>
#include <Streamline/sl_reflex.h>
#include <filesystem>
#include <softpub.h>
#include <wintrust.h>
#include "Dlss.h"
#include "SurfaceFactory.h"
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

using Microsoft::WRL::ComPtr;

namespace {
    constexpr const wchar_t* kFiles[] = { L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss.dll", L"nvngx_dlss.dll" };
    constexpr const wchar_t* kReflexFiles[] = { L"sl.reflex.dll", L"sl.pcl.dll" };   // optional
    constexpr const wchar_t* kFrameGenFiles[] = { L"sl.dlss_g.dll", L"nvngx_dlssg.dll" };   // optional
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
        PFun_slSetFeatureLoaded* SetFeatureLoaded;
        PFun_slSetTagForFrame* SetTagForFrame;
        PFun_slDLSSGSetOptions* FgSetOptions;
        PFun_slDLSSGGetState* FgGetState;
        PFun_slReflexGetState* ReflexGetState;
        PFun_slReflexSetOptions* ReflexSetOptions;
        PFun_slReflexSleep* ReflexSleep;
        PFun_slPCLSetMarker* SetMarker;
    } g_Sl = {};
    bool g_Ready = false, g_Reflex = false;

    /** Streamline's token of a frame. Asked for once per frame: Streamline keeps only the last six. */
    const sl::FrameToken* Token( uint32_t frame ) {
        struct Entry { uint32_t Frame; sl::FrameToken* Token; };
        static std::mutex s_lock;
        static Entry s_tokens[sl::MAX_FRAMES_IN_FLIGHT] = {};
        std::lock_guard lock( s_lock );
        Entry& t = s_tokens[frame % std::size( s_tokens )];
        if ( t.Frame != frame || !t.Token ) {
            t = { frame, nullptr };
            if ( g_Sl.GetNewFrameToken( t.Token, &frame ) != sl::Result::eOk ) t.Token = nullptr;
        }
        return t.Token;
    }

    /** Camera and motion data of a frame. Streamline takes them once per frame, so the upscaler and frame generation share them. */
    sl::Result SetFrameConstants( const sl::FrameToken& token, uint32_t frame, const Rhi::CameraView& camera, float fovY, float nearPlane, float aspect, const sl::float2& jitter, bool reset ) {
        static uint32_t s_frame = 0;
        static Rhi::CameraView s_camera;
        static XMFLOAT4X4 s_viewToClip;
        if ( s_frame == frame ) return sl::Result::eOk;   // also a second picture before the Present
        const float y = 1.0f / std::tan( fovY * 0.5f ), x = y / aspect, n = nearPlane;
        const XMFLOAT4X4 viewToClip( x, 0, 0, 0,  0, y, 0, 0,  0, 0, 0, 1,  0, 0, n, 0 );   // inverted depth, infinite far plane
        const XMFLOAT4X4 clipToView( 1 / x, 0, 0, 0,  0, 1 / y, 0, 0,  0, 0, 0, 1 / n,  0, 0, 1, 0 );
        if ( !s_frame ) { s_camera = camera; s_viewToClip = viewToClip; }
        // Around the current camera: world coordinates are too large for exact floats.
        const auto toWorld = [&camera]( const Rhi::CameraView& c ) {
            return XMMATRIX( c.Right[0], c.Right[1], c.Right[2], 0, c.Up[0], c.Up[1], c.Up[2], 0, c.Forward[0], c.Forward[1], c.Forward[2], 0,
                c.Position[0] - camera.Position[0], c.Position[1] - camera.Position[1], c.Position[2] - camera.Position[2], 1 );
        };
        const XMMATRIX viewToPrevious = toWorld( camera ) * XMMatrixInverse( nullptr, toWorld( s_camera ) );
        const XMMATRIX clipToPrevious = XMLoadFloat4x4( &clipToView ) * viewToPrevious * XMLoadFloat4x4( &s_viewToClip );
        const auto store = []( sl::float4x4& out, FXMMATRIX m ) { static_assert( sizeof( out ) == sizeof( XMFLOAT4X4 ) ); XMStoreFloat4x4( reinterpret_cast<XMFLOAT4X4*>( &out ), m ); };
        const auto vec = []( const float( &v )[3] ) { return sl::float3( v[0], v[1], v[2] ); };
        sl::Constants c;
        store( c.cameraViewToClip, XMLoadFloat4x4( &viewToClip ) );
        store( c.clipToCameraView, XMLoadFloat4x4( &clipToView ) );
        store( c.clipToPrevClip, clipToPrevious );
        store( c.prevClipToClip, XMMatrixInverse( nullptr, clipToPrevious ) );
        c.jitterOffset = jitter;
        c.mvecScale = { 1.0f, 1.0f };   // velocity is in UVs
        c.cameraPinholeOffset = { 0, 0 };
        c.cameraPos = vec( camera.Position );
        c.cameraUp = vec( camera.Up );
        c.cameraRight = vec( camera.Right );
        c.cameraFwd = vec( camera.Forward );
        c.cameraNear = n;
        c.cameraFar = 1e6f;
        c.cameraFOV = fovY;
        c.cameraAspectRatio = aspect;
        c.depthInverted = sl::Boolean::eTrue;
        c.cameraMotionIncluded = sl::Boolean::eTrue;
        c.motionVectors3D = sl::Boolean::eFalse;
        c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        const sl::Result r = g_Sl.SetConstants( c, token, kViewport );
        if ( r == sl::Result::eOk ) { s_frame = frame; s_camera = camera; s_viewToClip = viewToClip; }
        return r;
    }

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

    template<class T> bool GetFrom( sl::Feature feature, const char* name, T*& out ) {
        void* function = nullptr;
        if ( g_Sl.GetFeatureFunction( feature, name, function ) != sl::Result::eOk ) function = nullptr;
        out = reinterpret_cast<T*>( function );
        return out != nullptr;
    }

    sl::ReflexState g_ReflexState;   // large; the start, then the input thread

    void LoadReflex( const sl::AdapterInfo& adapter ) {
        const sl::Result r = g_Sl.IsFeatureSupported( sl::kFeatureReflex, adapter );
        if ( r != sl::Result::eOk ) { Logging::Wrn( "Render host: no Reflex: the check of the graphics card failed (Streamline result {}).", static_cast<int>( r ) ); return; }
        if ( !GetFrom( sl::kFeatureReflex, "slReflexGetState", g_Sl.ReflexGetState ) || !GetFrom( sl::kFeatureReflex, "slReflexSetOptions", g_Sl.ReflexSetOptions )
            || !GetFrom( sl::kFeatureReflex, "slReflexSleep", g_Sl.ReflexSleep ) || !GetFrom( sl::kFeaturePCL, "slPCLSetMarker", g_Sl.SetMarker ) ) {
            Logging::Wrn( "Render host: no Reflex: sl.reflex.dll or sl.pcl.dll did not load." );
            return;
        }
        const sl::Result options = g_Sl.ReflexSetOptions( sl::ReflexOptions{} );   // wanted once even if it stays off
        const sl::Result state = g_Sl.ReflexGetState( g_ReflexState );
        g_Reflex = options == sl::Result::eOk && state == sl::Result::eOk && g_ReflexState.lowLatencyAvailable;
        Logging::Inf( "Render host: Reflex {} (options {}, state {}, low latency {}).", g_Reflex ? "is available" : "is not available", static_cast<int>( options ),
            static_cast<int>( state ), g_ReflexState.lowLatencyAvailable );
    }

    // ---- Frame generation -------------------------------------------------------------------------

    Rhi::DlssFgState g_FgState = Rhi::DlssFgState::NoDlss;
    uint32_t g_FgMax = 0, g_FgDynamic = 0, g_FgShown = 0;

    void LoadFrameGeneration( const sl::AdapterInfo& adapter ) {
        using S = Rhi::DlssFgState;
        const sl::Result r = g_Sl.IsFeatureSupported( sl::kFeatureDLSS_G, adapter );
        if ( r != sl::Result::eOk ) {
            g_FgState = r == sl::Result::eErrorOSDisabledHWS ? S::SchedulingOff : r == sl::Result::eErrorOSOutOfDate ? S::WindowsTooOld
                : r == sl::Result::eErrorDriverOutOfDate ? S::DriverTooOld
                : r == sl::Result::eErrorNoSupportedAdapterFound || r == sl::Result::eErrorAdapterNotSupported || r == sl::Result::eErrorFeatureNotSupported ? S::CardTooOld : S::Failed;
            Logging::Wrn( "Render host: no DLSS frame generation: the check of the system failed (Streamline result {}).", static_cast<int>( r ) );
            return;
        }
        if ( !g_Reflex ) { g_FgState = S::NoReflex; Logging::Wrn( "Render host: no DLSS frame generation: it needs Reflex." ); return; }
        if ( !GetFrom( sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_Sl.FgSetOptions ) || !GetFrom( sl::kFeatureDLSS_G, "slDLSSGGetState", g_Sl.FgGetState ) ) {
            g_FgState = S::Failed;
            Logging::Wrn( "Render host: no DLSS frame generation: sl.dlss_g.dll did not load." );
            return;
        }
        sl::DLSSGState state;
        const sl::Result asked = g_Sl.FgGetState( kViewport, state, nullptr );
        if ( asked == sl::Result::eOk ) { g_FgMax = state.numFramesToGenerateMax; g_FgDynamic = state.bIsDynamicMFGSupported == sl::Boolean::eTrue; }
        g_FgState = S::Ready;
        Logging::Inf( "Render host: DLSS frame generation is available (state {}: up to {} generated pictures per frame, dynamic {}, V-Sync {}).", static_cast<int>( asked ),
            state.numFramesToGenerateMax, static_cast<int>( state.bIsDynamicMFGSupported ), static_cast<int>( state.bIsVsyncSupportAvailable ) );
    }

    std::atomic<HRESULT> g_FgError = S_OK;
    void OnPresentError( const sl::APIError& e ) { g_FgError = e.hres; }

    class DlssFgSwapchain;
    DlssFgSwapchain* g_FgCurrent = nullptr;   // replay thread only

    /** Streamline's swapchain waits on the frame latency object itself, so the game must not get it; Reflex paces the game. */
    class DlssFgSwapchain final : public Rhi::Swapchain {
    public:
        DlssFgSwapchain( ID3D12Device* device, const DXGI_SWAP_CHAIN_DESC1& desc ) : m_Device( device ), m_Width( desc.Width ), m_Height( desc.Height ) {}
        ~DlssFgSwapchain() override {   // the game waited for the GPU
            if ( g_FgCurrent == this ) g_FgCurrent = nullptr;
            if ( m_Inner ) {
                SetMode( 0, false );
                if ( const sl::FrameToken* token = m_TaggedFrame ? Token( m_TaggedFrame ) : nullptr ) {
                    const sl::ResourceTag none[] = { { nullptr, sl::kBufferTypeDepth, kLife }, { nullptr, sl::kBufferTypeMotionVectors, kLife }, { nullptr, sl::kBufferTypeHUDLessColor, kLife } };
                    g_Sl.SetTagForFrame( *token, kViewport, none, static_cast<uint32_t>( std::size( none ) ), nullptr );
                }
                g_Sl.FreeResources( sl::kFeatureDLSS_G, kViewport );
            }
            m_Inner.Reset();
            g_Sl.SetFeatureLoaded( sl::kFeatureDLSS_G, false );   // it slows down every Present while it is loaded
            Logging::Inf( "Render host: DLSS frame generation: {} pictures shown for {} frames, {} of them with generated ones, {} errors.", m_Shown, m_Frames, m_Generated, m_Errors );
        }
        HRESULT Init( ID3D12CommandQueue* queue, HWND window, HANDLE surface, DXGI_SWAP_CHAIN_DESC1 desc, bool& usedSurface ) {
            sl::Result r = g_Sl.SetFeatureLoaded( sl::kFeatureDLSS_G, true );
            if ( r != sl::Result::eOk ) { Logging::Err( "Render host: DLSS frame generation did not load (Streamline result {}).", static_cast<int>( r ) ); return E_FAIL; }
            ComPtr<SurfaceFactory> own;
            ComPtr<IDXGIFactory2> plain, proxy;
            HRESULT hr = surface ? SurfaceFactory::Create( surface, own.GetAddressOf() ) : CreateDXGIFactory1( IID_PPV_ARGS( plain.GetAddressOf() ) );
            if ( FAILED( hr ) ) return hr;
            IDXGIFactory2* base = surface ? static_cast<IDXGIFactory2*>( own.Get() ) : plain.Get();
            void* upgraded = base;
            r = g_Sl.UpgradeInterface( &upgraded );
            if ( r != sl::Result::eOk || upgraded == base ) { Logging::Err( "Render host: Streamline did not take the DXGI factory ({}).", static_cast<int>( r ) ); return E_FAIL; }
            ComPtr<IUnknown> wrapped;
            wrapped.Attach( static_cast<IUnknown*>( upgraded ) );
            hr = wrapped.As( &proxy );   // Streamline's wrapper forwards only the interfaces it was asked for
            if ( FAILED( hr ) ) return hr;
            desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            ComPtr<IDXGISwapChain1> swapchain1;
            ComPtr<IDXGISwapChain3> swapchain3;
            hr = proxy->CreateSwapChainForHwnd( queue, window, &desc, nullptr, nullptr, swapchain1.GetAddressOf() );
            if ( SUCCEEDED( hr ) ) hr = swapchain1.As( &swapchain3 );
            usedSurface = own && own->Created.BufferCount != 0;
            Logging::Inf( "Render host: DLSS frame generation swapchain: 0x{:08X}, {}.", static_cast<uint32_t>( hr ), usedSurface
                ? std::format( "on our composition surface ({} buffers, format {}, flags 0x{:x})", own->Created.BufferCount, static_cast<int>( own->Created.Format ), own->Created.Flags )
                : surface ? "NVIDIA's code went past our factory, so it is on the game's window" : "on the game's window" );
            if ( FAILED( hr ) ) return hr;
            m_Inner = D3D12Rhi::WrapSwapchain( swapchain3.Get() );
            return S_OK;
        }

        HRESULT GetBuffer( UINT index, Rhi::Resource** out ) override { return m_Inner->GetBuffer( index, out ); }
        UINT GetBufferCount() override { return m_Inner->GetBufferCount(); }
        UINT GetCurrentBackBufferIndex() override { return m_Inner->GetCurrentBackBufferIndex(); }
        HRESULT Present( UINT syncInterval, UINT flags ) override {
            const bool on = std::exchange( m_Prepared, false );
            SetMode( on ? m_Wanted : 0, on && m_Dynamic );
            const HRESULT hr = m_Inner->Present( syncInterval, flags );
            ++m_Frames;
            m_Generated += on;
            ReadState( on );
            return hr;
        }
        HRESULT ResizeBuffers( UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags ) override {
            m_Prepared = false;
            SetMode( 0, false );
            const HRESULT hr = m_Inner->ResizeBuffers( count, width, height, format, flags & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT );
            if ( SUCCEEDED( hr ) ) { m_Width = width; m_Height = height; }
            return hr;
        }
        HANDLE GetFrameLatencyWaitableObject() override { return nullptr; }
        HRESULT SetMaximumFrameLatency( UINT ) override { return S_OK; }
        void WaitForFrameLatency( DWORD ) override {}
        bool SetHdr10( const DXGI_HDR_METADATA_HDR10* metadata ) override { return m_Inner->SetHdr10( metadata ); }
        bool GetContainingOutputHdr( float&, float&, float& ) override { return false; }

        void Prepare( ID3D12GraphicsCommandList* list, ID3D12Resource* depth, ID3D12Resource* velocity, ID3D12Resource* hudless, const Rhi::FrameGenerationView& v, uint32_t frame ) {
            const sl::FrameToken* token = m_Prepared ? nullptr : Token( frame );
            if ( !token ) return;
            // Copies, because the originals are in use again before the Present.
            if ( !Copy( list, depth, m_Depth, L"DLSS-G depth" ) || !Copy( list, velocity, m_Velocity, L"DLSS-G velocity" ) ) return;
            sl::Result r = SetFrameConstants( *token, frame, v.Camera, v.FovY, v.CameraFar, static_cast<float>( m_Width ) / static_cast<float>( m_Height ), { v.JitterX, v.JitterY }, v.Reset != 0 );
            const auto wrap = []( ID3D12Resource* resource ) { return sl::Resource( sl::ResourceType::eTex2d, resource, D3D12_RESOURCE_STATE_COMMON ); };
            sl::Resource d = wrap( m_Depth.Get() ), m = wrap( m_Velocity.Get() ), h = wrap( hudless );
            const sl::Extent in = { 0, 0, v.RenderWidth, v.RenderHeight }, out = { 0, 0, m_Width, m_Height };
            const sl::ResourceTag tags[] = { { &d, sl::kBufferTypeDepth, kLife, &in }, { &m, sl::kBufferTypeMotionVectors, kLife, &in }, { &h, sl::kBufferTypeHUDLessColor, kLife, &out } };
            if ( r == sl::Result::eOk ) r = g_Sl.SetTagForFrame( *token, kViewport, tags, static_cast<uint32_t>( std::size( tags ) ), list );
            if ( r != sl::Result::eOk ) {
                if ( !m_Errors++ ) Logging::Err( "Render host: preparing DLSS frame generation failed ({}).", static_cast<int>( r ) );
                return;
            }
            m_TaggedFrame = frame;
            m_Dynamic = v.Generate == 0 && g_FgDynamic;
            m_Wanted = std::clamp( v.Generate, 1u, std::max( 1u, g_FgMax ) );
            m_Prepared = true;
        }

    private:
        static constexpr auto kLife = sl::ResourceLifecycle::eValidUntilPresent;

        /** `original` in COPY_SOURCE; the copy rests in COMMON. */
        bool Copy( ID3D12GraphicsCommandList* list, ID3D12Resource* original, ComPtr<ID3D12Resource>& copy, const wchar_t* name ) {
            D3D12_RESOURCE_DESC desc = original->GetDesc();
            if ( desc.Format == DXGI_FORMAT_R32_TYPELESS ) desc.Format = DXGI_FORMAT_R32_FLOAT;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            const D3D12_RESOURCE_DESC have = copy ? copy->GetDesc() : D3D12_RESOURCE_DESC{};
            if ( have.Width != desc.Width || have.Height != desc.Height || have.Format != desc.Format ) {   // the game waited for the GPU to change its size
                const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
                const HRESULT hr = m_Device->CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS( copy.ReleaseAndGetAddressOf() ) );
                if ( FAILED( hr ) ) {
                    if ( !m_Errors++ ) Logging::Err( "Render host: no memory for DLSS frame generation (0x{:08X}).", static_cast<uint32_t>( hr ) );
                    return false;
                }
                copy->SetName( name );
            }
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { copy.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            list->ResourceBarrier( 1, &b );
            list->CopyResource( copy.Get(), original );
            std::swap( b.Transition.StateBefore, b.Transition.StateAfter );
            list->ResourceBarrier( 1, &b );
            return true;
        }

        void SetMode( uint32_t generate, bool dynamic ) {
            if ( generate == m_Mode && dynamic == m_ModeDynamic ) return;
            sl::DLSSGOptions o;
            o.mode = !generate ? sl::DLSSGMode::eOff : dynamic ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn;
            o.numFramesToGenerate = std::max( 1u, generate );
            o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;   // it goes off for every menu
            if ( m_OnlyGenerated ) o.flags |= sl::DLSSGFlags::eShowOnlyInterpolatedFrame;
            o.onErrorCallback = &OnPresentError;
            const sl::Result r = g_Sl.FgSetOptions( kViewport, o );
            if ( r != sl::Result::eOk && !m_Errors++ ) Logging::Err( "Render host: slDLSSGSetOptions failed ({}).", static_cast<int>( r ) );
            if ( generate && ( generate != m_LoggedMode || dynamic != m_ModeDynamic ) )
                Logging::Inf( "Render host: DLSS frame generation {} (Streamline result {}).", dynamic ? std::string( "dynamic" ) : std::format( "{}x", generate + 1 ), static_cast<int>( r ) );
            if ( generate ) m_LoggedMode = generate;
            m_Mode = generate;
            m_ModeDynamic = dynamic;
        }

        void ReadState( bool on ) {
            sl::DLSSGState s;
            const sl::Result r = g_Sl.FgGetState( kViewport, s, nullptr );
            if ( r != sl::Result::eOk ) { if ( !m_Errors++ ) Logging::Err( "Render host: slDLSSGGetState failed ({}).", static_cast<int>( r ) ); return; }
            if ( const HRESULT hr = g_FgError.exchange( S_OK ); FAILED( hr ) && m_Errors++ < 5 ) Logging::Err( "Render host: NVIDIA's presenter reports 0x{:08X}.", static_cast<uint32_t>( hr ) );
            if ( s.numFramesToGenerateMax != g_FgMax || ( s.bIsDynamicMFGSupported == sl::Boolean::eTrue ) != ( g_FgDynamic != 0 ) ) {
                g_FgMax = s.numFramesToGenerateMax;
                g_FgDynamic = s.bIsDynamicMFGSupported == sl::Boolean::eTrue;
                Logging::Inf( "Render host: DLSS frame generation: up to {} generated pictures per frame, dynamic {}, V-Sync {}.", g_FgMax, g_FgDynamic, static_cast<int>( s.bIsVsyncSupportAvailable ) );
            }
            if ( on && s.status != m_Status ) {
                m_Status = s.status;
                if ( m_Status != sl::DLSSGStatus::eOk ) ++m_Errors;
                Logging::Inf( "Render host: DLSS frame generation status {} (0 is fine, 1 = picture below {} pixels, 2 = Reflex missing, 4 = HDR format, 8 = camera data, 16 = buffer index).",
                    static_cast<uint32_t>( m_Status ), s.minWidthOrHeight );
            }
            m_Shown += s.numFramesActuallyPresented;
            g_FgShown += s.numFramesActuallyPresented;
            m_ShownSince += s.numFramesActuallyPresented;
            m_FramesSince += on;
            const ULONGLONG now = GetTickCount64();
            if ( !on ) { m_Since = 0; return; }
            if ( !m_Since ) { m_Since = now; m_ShownSince = m_FramesSince = 0; return; }
            if ( now - m_Since < 5000 ) return;
            const double seconds = ( now - m_Since ) / 1000.0;
            Logging::Inf( "Render host: DLSS frame generation: {:.1f} rendered, {:.1f} shown pictures per second.", m_FramesSince / seconds, m_ShownSince / seconds );
            m_Since = now;
            m_ShownSince = m_FramesSince = 0;
        }

        ID3D12Device* m_Device;
        ComPtr<Rhi::Swapchain> m_Inner;
        ComPtr<ID3D12Resource> m_Depth, m_Velocity;
        UINT m_Width, m_Height;
        uint32_t m_Wanted = 0, m_Mode = 0, m_LoggedMode = 0, m_TaggedFrame = 0;
        bool m_Prepared = false, m_Dynamic = false, m_ModeDynamic = false;
        sl::DLSSGStatus m_Status = sl::DLSSGStatus::eOk;
        uint64_t m_Frames = 0, m_Generated = 0, m_Shown = 0, m_Errors = 0, m_ShownSince = 0, m_FramesSince = 0;
        ULONGLONG m_Since = 0;
        const bool m_OnlyGenerated = GpuDebug::CommandLineHas( "-RENDERHOSTFGONLY" );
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
        const auto there = [&]( const wchar_t* name ) { return std::filesystem::exists( dir / name, ec ); };
        const bool wantReflex = std::ranges::all_of( kReflexFiles, there );
        if ( !wantReflex ) Logging::Inf( "Render host: no Reflex: it needs sl.reflex.dll and sl.pcl.dll next to the DLSS files." );
        const bool wantFrameGen = wantReflex && std::ranges::all_of( kFrameGenFiles, there );
        g_FgState = Rhi::DlssFgState::FilesMissing;
        if ( !wantFrameGen ) Logging::Inf( "Render host: no DLSS frame generation: it needs sl.dlss_g.dll and nvngx_dlssg.dll next to those of Reflex." );
        // Every DLL in the folder, since Streamline looks for plugins there itself. Kept open without write sharing, so a
        // checked file cannot be exchanged before it is loaded.
        for ( const auto& entry : std::filesystem::directory_iterator( dir, ec ) ) {
            if ( _wcsicmp( entry.path().extension().c_str(), L".dll" ) != 0 ) continue;
            const std::wstring path = entry.path().wstring(), name = entry.path().filename().wstring();
            const HANDLE file = CreateFileW( path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr );
            if ( file == INVALID_HANDLE_VALUE || !SignedByNvidia( path, file ) ) {
                Logging::Err( "Render host: no DLSS: {} has no valid NVIDIA signature and was not loaded.", Narrow( name.c_str() ) );
                if ( file != INVALID_HANDLE_VALUE ) CloseHandle( file );
                return Rhi::DlssState::NotSigned;
            }
        }
        const HMODULE dll = LoadLibraryExW( ( dir / kFiles[0] ).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS );
        if ( !dll || !Get( dll, "slInit", g_Sl.Init ) || !Get( dll, "slShutdown", g_Sl.Shutdown ) || !Get( dll, "slSetD3DDevice", g_Sl.SetD3DDevice ) || !Get( dll, "slIsFeatureSupported", g_Sl.IsFeatureSupported )
            || !Get( dll, "slGetFeatureFunction", g_Sl.GetFeatureFunction ) || !Get( dll, "slGetNewFrameToken", g_Sl.GetNewFrameToken )
            || !Get( dll, "slSetConstants", g_Sl.SetConstants ) || !Get( dll, "slEvaluateFeature", g_Sl.EvaluateFeature )
            || !Get( dll, "slFreeResources", g_Sl.FreeResources ) || !Get( dll, "slUpgradeInterface", g_Sl.UpgradeInterface )
            || !Get( dll, "slSetFeatureLoaded", g_Sl.SetFeatureLoaded ) || !Get( dll, "slSetTagForFrame", g_Sl.SetTagForFrame ) ) {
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
        pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        const sl::Feature features[] = { sl::kFeatureDLSS, sl::kFeatureReflex, sl::kFeatureDLSS_G };
        pref.featuresToLoad = features;
        pref.numFeaturesToLoad = wantFrameGen ? 3 : wantReflex ? 2 : 1;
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
        if ( !GetFrom( sl::kFeatureDLSS, "slDLSSSetOptions", g_Sl.SetOptions ) || !GetFrom( sl::kFeatureDLSS, "slDLSSGetOptimalSettings", g_Sl.GetOptimalSettings ) )
            return failed( "loading sl.dlss.dll", sl::Result::eErrorMissingOrInvalidAPI );
        g_Ready = true;
        Logging::Inf( "Render host: DLSS is available." );
        if ( wantReflex ) LoadReflex( adapter );
        if ( wantFrameGen ) {
            LoadFrameGeneration( adapter );
            g_Sl.SetFeatureLoaded( sl::kFeatureDLSS_G, false );   // back with its swapchain
        }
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

    int32_t Dispatch( Rhi::CommandList* list, const Rhi::FsrDispatch& d, uint32_t frame ) {
        const sl::FrameToken* token = Token( frame );
        if ( !token ) return static_cast<int32_t>( sl::Result::eErrorInvalidState );

        sl::Result r = SetFrameConstants( *token, frame, d.Camera, d.FovY, d.CameraFar, static_cast<float>( d.UpscaleWidth ) / static_cast<float>( d.UpscaleHeight ),
            { d.JitterX, d.JitterY }, d.Reset != 0 );
        if ( r != sl::Result::eOk ) return static_cast<int32_t>( r );

        // The states Streamline asks for itself, so it adds no legacy barriers: the inputs are tracked with enhanced ones.
        constexpr uint32_t kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const auto wrap = []( Rhi::Resource* resource, uint32_t state ) { return sl::Resource( sl::ResourceType::eTex2d, resource ? D3D12Rhi::Native( resource ) : nullptr, state ); };
        sl::Resource color = wrap( d.Color, kRead ), depth = wrap( d.Depth, kRead ), velocity = wrap( d.Velocity, kRead ), reactive = wrap( d.Reactive, kRead ),
            output = wrap( d.Output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        const sl::Extent in = { 0, 0, d.RenderWidth, d.RenderHeight }, out = { 0, 0, d.UpscaleWidth, d.UpscaleHeight };
        constexpr auto kLife = sl::ResourceLifecycle::eValidUntilPresent;   // or Streamline copies them for frame generation, too
        const sl::ResourceTag tags[] = { { &color, sl::kBufferTypeScalingInputColor, kLife, &in }, { &output, sl::kBufferTypeScalingOutputColor, kLife, &out },
            { &depth, sl::kBufferTypeDepth, kLife, &in }, { &velocity, sl::kBufferTypeMotionVectors, kLife, &in }, { &reactive, sl::kBufferTypeBiasCurrentColorHint, kLife, &in } };
        const sl::BaseStructure* inputs[] = { &kViewport, &tags[0], &tags[1], &tags[2], &tags[3], &tags[4] };

        ID3D12GraphicsCommandList* native = D3D12Rhi::Native( list );
        D3D12_RESOURCE_BARRIER b = {};   // legacy, like NVIDIA's own on this texture
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { D3D12Rhi::Native( d.Output ), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
        native->ResourceBarrier( 1, &b );
        r = g_Sl.EvaluateFeature( sl::kFeatureDLSS, *token, inputs, d.Reactive ? 6 : 5, native );
        std::swap( b.Transition.StateBefore, b.Transition.StateAfter );
        native->ResourceBarrier( 1, &b );
        return r == sl::Result::eWarnOutOfVRAM ? 0 : static_cast<int32_t>( r );
    }
}

namespace HostDlssFg {
    Rhi::DlssFgState State() { return g_FgState; }

    HRESULT CreateSwapchain( Rhi::Device* device, HWND window, HANDLE surface, DXGI_SWAP_CHAIN_DESC1 desc, Rhi::Swapchain** out, bool& usedSurface ) {
        if ( g_FgState != Rhi::DlssFgState::Ready ) return E_NOTIMPL;
        ComPtr<DlssFgSwapchain> swapchain;
        swapchain.Attach( new DlssFgSwapchain( D3D12Rhi::NativeDevice( device ), desc ) );
        const HRESULT hr = swapchain->Init( D3D12Rhi::Native( device->GetDirectQueue() ), window, surface, desc, usedSurface );
        if ( FAILED( hr ) ) return hr;
        g_FgCurrent = swapchain.Get();
        *out = swapchain.Detach();
        return S_OK;
    }

    bool Owns( const Rhi::Swapchain* swapchain ) { return swapchain && swapchain == g_FgCurrent; }

    void Prepare( Rhi::CommandList* list, Rhi::Resource* depth, Rhi::Resource* velocity, Rhi::Resource* hudless, const Rhi::FrameGenerationView& view, uint32_t frame ) {
        if ( g_FgCurrent ) g_FgCurrent->Prepare( D3D12Rhi::Native( list ), D3D12Rhi::Native( depth ), D3D12Rhi::Native( velocity ), D3D12Rhi::Native( hudless ), view, frame );
    }

    void Limits( uint32_t& most, uint32_t& dynamic ) { most = g_FgMax; dynamic = g_FgDynamic; }
    uint32_t Shown() { return g_FgShown; }
}

namespace HostReflex {
    static void Mark( uint32_t frame, std::initializer_list<sl::PCLMarker> markers ) {
        const sl::FrameToken* token = g_Reflex ? Token( frame ) : nullptr;
        if ( !token ) return;
        for ( const sl::PCLMarker m : markers ) g_Sl.SetMarker( m, *token );
    }

    /** The driver's own measurement of the last frames, every ten seconds. */
    static void LogLatency( const char* mode ) {
        static ULONGLONG s_next = GetTickCount64() + 10000;
        if ( GetTickCount64() < s_next ) return;
        s_next = GetTickCount64() + 10000;
        if ( g_Sl.ReflexGetState( g_ReflexState ) != sl::Result::eOk || !g_ReflexState.latencyReportAvailable ) return;
        uint64_t sum = 0, frames = 0;
        for ( const sl::ReflexReport& f : g_ReflexState.frameReport )
            if ( f.simStartTime && f.gpuRenderEndTime > f.simStartTime ) { sum += f.gpuRenderEndTime - f.simStartTime; ++frames; }
        if ( frames ) Logging::Inf( "Render host: Reflex {}: {:.1f} ms from reading the input to the finished picture (the driver's report on {} frames).", mode, sum / 1000.0 / frames, frames );
    }

    bool Available() { return g_Reflex; }

    void BeforeInput( uint32_t mode, uint32_t frame ) {
        const sl::FrameToken* token = Token( frame );
        if ( !token ) return;
        constexpr sl::ReflexMode kModes[] = { sl::ReflexMode::eOff, sl::ReflexMode::eLowLatency, sl::ReflexMode::eLowLatencyWithBoost };
        constexpr const char* kNames[] = { "off", "on", "on + boost" };
        static uint32_t s_mode = 0;
        mode = std::min<uint32_t>( mode, 2 );
        if ( mode != s_mode ) {
            s_mode = mode;
            sl::ReflexOptions options;
            options.mode = kModes[mode];
            const sl::Result r = g_Sl.ReflexSetOptions( options );
            Logging::Inf( "Render host: Reflex {} (Streamline result {}).", kNames[mode], static_cast<int>( r ) );
        }
        const sl::Result r = g_Sl.ReflexSleep( *token );
        static bool s_logged = false;
        if ( r != sl::Result::eOk && !std::exchange( s_logged, true ) ) Logging::Wrn( "Render host: slReflexSleep failed ({}).", static_cast<int>( r ) );
        Mark( frame, { sl::PCLMarker::eSimulationStart } );
        LogLatency( kNames[mode] );
    }

    static uint32_t s_started = 0;   // the frame whose drawing was marked
    void RenderStart( uint32_t frame ) {
        if ( std::exchange( s_started, frame ) != frame ) Mark( frame, { sl::PCLMarker::eSimulationEnd, sl::PCLMarker::eRenderSubmitStart } );
    }
    void BeforePresent( uint32_t frame ) {
        RenderStart( frame );
        Mark( frame, { sl::PCLMarker::eRenderSubmitEnd, sl::PCLMarker::ePresentStart } );
    }
    void AfterPresent( uint32_t frame ) { Mark( frame, { sl::PCLMarker::ePresentEnd } ); }
}
