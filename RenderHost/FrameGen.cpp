// FidelityFX frame generation, on our composition surface through SurfaceFactory.
#include "../D3D11Engine/pch.h"
#include "../D3D11Engine/D3D12Engine/D3D12Rhi.h"
#include <FidelityFX/api/include/dx12/ffx_api_dx12.h>
#include <FidelityFX/api/include/ffx_api.h>
#ifndef _WINDOWS
#define _WINDOWS   // the loader header fills in nothing without it
#endif
#include <FidelityFX/api/include/ffx_api_loader.h>
#include <FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h>
#include <FidelityFX/framegeneration/include/ffx_framegeneration.h>
#include <cfloat>
#include <filesystem>
#include "../D3D11Engine/RHI/GpuDebug.h"
#include "AntiLag.h"
#include "Dlss.h"
#include "FrameGen.h"
#include "Fsr.h"
#include "SurfaceFactory.h"

using Microsoft::WRL::ComPtr;

namespace {
    FfxApiResource Input( Rhi::Resource* resource, uint32_t state = FFX_API_RESOURCE_STATE_COMPUTE_READ ) { return ffxApiGetResourceDX12( D3D12Rhi::Native( resource ), state ); }

    /** Runs on AMD's presenter for every generated picture. */
    ffxReturnCode_t Generate( ffxDispatchDescFrameGeneration* params, void* context ) {
        return HostFfx::Load()->Dispatch( static_cast<ffxContext*>( context ), &params->header );
    }

    class FrameGenSwapchain;
    FrameGenSwapchain* g_Current = nullptr;   // replay thread only
    uint32_t g_Shown = 0;                     // replay thread only

    class FrameGenSwapchain final : public Rhi::Swapchain {
    public:
        FrameGenSwapchain( ID3D12Device* device, ID3D12CommandQueue* queue, const DXGI_SWAP_CHAIN_DESC1& desc ) : m_Device( device ), m_Queue( queue ),
            m_Width( desc.Width ), m_Height( desc.Height ), m_Format( desc.Format ) {}
        ~FrameGenSwapchain() override {
            if ( g_Current == this ) g_Current = nullptr;
            DestroyGenerator();
            UINT shown = 0;
            if ( m_Native ) m_Native->GetLastPresentCount( &shown );
            m_Inner.Reset();
            m_Native.Reset();
            if ( m_Chain ) HostFfx::Load()->DestroyContext( &m_Chain, nullptr );
            Logging::Inf( "Render host: frame generation: {} pictures shown for {} frames, {} of them with a generated one, {} errors.", shown, m_Frame, m_Generated, m_Failures );
        }
        HRESULT Init( HWND window, HANDLE surface, DXGI_SWAP_CHAIN_DESC1 desc ) {
            ComPtr<SurfaceFactory> proxy;
            const HRESULT hr = SurfaceFactory::Create( surface, proxy.GetAddressOf() );
            if ( FAILED( hr ) ) return hr;

            ffxCreateBackendDX12Desc backend = {};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device = m_Device;
            ffxCreateContextDescFrameGenerationSwapChainVersionDX12 api = {};
            api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
            api.header.pNext = &backend.header;
            api.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
            ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create = {};
            create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
            create.header.pNext = &api.header;
            create.swapchain = m_Native.GetAddressOf();
            create.hwnd = window;
            create.desc = &desc;
            create.dxgiFactory = proxy.Get();
            create.gameQueue = m_Queue;
            const ffxReturnCode_t err = HostFfx::Load()->CreateContext( &m_Chain, &create.header, nullptr );
            if ( err != FFX_API_RETURN_OK || !m_Native ) {
                Logging::Err( "Render host: AMD's frame generation swapchain failed ({}).", static_cast<int>( err ) );
                return E_FAIL;
            }
            // AMD paces by the average of the last ten frames, which holds the game back: with its default tuning three slow
            // frames halved the frame rate for 3.5 s. This is the second tuning its header suggests against that.
            FfxApiSwapchainFramePacingTuning tuning = { 0.01f, 0.3f, false, 2, false };
            ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 pacing = {};
            pacing.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
            pacing.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
            pacing.ptr = &tuning;
            const ffxReturnCode_t tuned = HostFfx::Load()->Configure( &m_Chain, &pacing.header );
            if ( tuned != FFX_API_RETURN_OK ) Logging::Wrn( "Render host: tuning the frame pacing failed ({}).", static_cast<int>( tuned ) );
            m_Inner = D3D12Rhi::WrapSwapchain( HostDlss::HookPresent( m_Native.Get() ).Get() );
            return S_OK;
        }

        HRESULT GetBuffer( UINT index, Rhi::Resource** out ) override { return m_Inner->GetBuffer( index, out ); }
        UINT GetBufferCount() override { return m_Inner->GetBufferCount(); }
        UINT GetCurrentBackBufferIndex() override { return m_Inner->GetCurrentBackBufferIndex(); }
        HRESULT Present( UINT syncInterval, UINT flags ) override {
            if ( m_Generator ) Configure( m_Prepared );
            m_Generated += m_Prepared;
            m_LastPrepared = std::exchange( m_Prepared, false );
            ++m_Frame;   // must rise by one per frame
            HostAntiLag::TellFrameGeneration( m_Native.Get() );
            const HRESULT hr = m_Inner->Present( syncInterval, flags );
            if ( UINT count = 0; SUCCEEDED( m_Native->GetLastPresentCount( &count ) ) ) g_Shown += count - std::exchange( m_ShownCount, count );
            return hr;
        }
        HRESULT ResizeBuffers( UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags ) override {
            DestroyGenerator();
            const HRESULT hr = m_Inner->ResizeBuffers( count, width, height, format, flags );
            if ( SUCCEEDED( hr ) ) { m_Width = width; m_Height = height; m_Format = format; }
            return hr;
        }
        HANDLE GetFrameLatencyWaitableObject() override { return m_Inner->GetFrameLatencyWaitableObject(); }
        HRESULT SetMaximumFrameLatency( UINT maxLatency ) override { return m_Inner->SetMaximumFrameLatency( maxLatency ); }
        void WaitForFrameLatency( DWORD ) override {}
        bool SetHdr10( const DXGI_HDR_METADATA_HDR10* metadata ) override { return m_Inner->SetHdr10( metadata ); }
        bool GetContainingOutputHdr( float&, float&, float& ) override { return false; }   // a composition swapchain has no output

        void Prepare( ID3D12GraphicsCommandList* list, Rhi::Resource* depth, Rhi::Resource* velocity, Rhi::Resource* hudless, const Rhi::FrameGenerationView& v ) {
            if ( m_Prepared || !EnsureGenerator( v ) ) return;
            ffxDispatchDescFrameGenerationPrepareV2 p = {};
            p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
            p.frameID = m_Frame;
            p.commandList = list;
            p.renderSize = { v.RenderWidth, v.RenderHeight };
            p.jitterOffset = { v.JitterX, v.JitterY };
            p.motionVectorScale = { static_cast<float>( v.RenderWidth ), static_cast<float>( v.RenderHeight ) };   // velocity is in UVs
            p.frameTimeDelta = v.FrameTimeDelta;
            p.reset = v.Reset != 0 || !m_LastPrepared;
            p.cameraNear = FLT_MAX;            // inverted and infinite, as for the upscaler
            p.cameraFar = v.CameraFar;
            p.cameraFovAngleVertical = v.FovY;
            p.viewSpaceToMetersFactor = 0.01f; // world units are centimetres
            p.depth = Input( depth );
            p.motionVectors = Input( velocity );
            std::copy_n( v.Camera.Position, 3, p.cameraPosition );
            std::copy_n( v.Camera.Up, 3, p.cameraUp );
            std::copy_n( v.Camera.Right, 3, p.cameraRight );
            std::copy_n( v.Camera.Forward, 3, p.cameraForward );
            const ffxReturnCode_t err = HostFfx::Load()->Dispatch( &m_Generator, &p.header );
            if ( err != FFX_API_RETURN_OK ) {
                if ( !m_Failures++ ) Logging::Err( "Render host: preparing frame generation failed ({}).", static_cast<int>( err ) );
                return;
            }
            m_Hudless = Input( hudless, FFX_API_RESOURCE_STATE_COMMON );
            m_Prepared = true;
        }

    private:
        void Configure( bool enabled ) {
            ffxConfigureDescFrameGeneration c = {};
            c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            c.swapChain = m_Native.Get();
            c.frameGenerationCallback = &Generate;
            c.frameGenerationCallbackUserContext = &m_Generator;
            c.frameGenerationEnabled = enabled;
            c.onlyPresentGenerated = enabled && m_OnlyGenerated;
            if ( enabled ) c.HUDLessColor = m_Hudless;   // what differs from it is HUD and stays sharp
            c.generationRect = { 0, 0, static_cast<int32_t>( m_Width ), static_cast<int32_t>( m_Height ) };
            c.frameID = m_Frame;
            const ffxReturnCode_t err = HostFfx::Load()->Configure( &m_Generator, &c.header );
            if ( err != FFX_API_RETURN_OK && !m_Failures++ ) Logging::Err( "Render host: configuring frame generation failed ({}).", static_cast<int>( err ) );
        }

        bool EnsureGenerator( const Rhi::FrameGenerationView& v ) {
            if ( m_Generator && v.RenderWidth == m_RenderWidth && v.RenderHeight == m_RenderHeight ) return true;
            if ( m_GeneratorFailed ) return false;
            DestroyGenerator();
            const uint64_t version = HostFfx::FindVersion( m_Device, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, 3 );
            ffxCreateBackendDX12Desc backend = {};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device = m_Device;
            ffxCreateContextDescFrameGenerationVersion api = {};
            api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
            api.header.pNext = &backend.header;
            api.version = FFX_FRAMEGENERATION_VERSION;
            ffxOverrideVersion wanted = {};
            wanted.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
            wanted.header.pNext = &api.header;
            wanted.versionId = version;
            ffxCreateContextDescFrameGeneration create = {};
            create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            create.header.pNext = &wanted.header;
            create.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE
                | ( m_Format != DXGI_FORMAT_R8G8B8A8_UNORM && m_Format != DXGI_FORMAT_B8G8R8A8_UNORM ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0 );
            create.displaySize = { m_Width, m_Height };
            create.maxRenderSize = { v.RenderWidth, v.RenderHeight };
            create.backBufferFormat = ffxApiGetSurfaceFormatDX12( m_Format );
            const ffxReturnCode_t err = version ? HostFfx::Load()->CreateContext( &m_Generator, &create.header, nullptr ) : FFX_API_RETURN_NO_PROVIDER;
            if ( err != FFX_API_RETURN_OK || !m_Generator ) {
                Logging::Err( "Render host: creating the frame generation context failed ({}).", static_cast<int>( err ) );
                m_Generator = nullptr;
                m_GeneratorFailed = true;
                return false;
            }
            m_RenderWidth = v.RenderWidth;
            m_RenderHeight = v.RenderHeight;
            m_LastPrepared = false;
            Logging::Inf( "Render host: frame generation ready ({}x{} -> {}x{}, format {}).", v.RenderWidth, v.RenderHeight, m_Width, m_Height, static_cast<int>( m_Format ) );
            return true;
        }

        /** Its resources are freed at once, so everything AMD queued with them has to be through. */
        void DestroyGenerator() {
            m_Prepared = m_LastPrepared = false;
            if ( !m_Generator ) return;
            Configure( false );
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait = {};
            wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            HostFfx::Load()->Dispatch( &m_Chain, &wait.header );
            ComPtr<ID3D12Fence> fence;
            if ( SUCCEEDED( m_Device->CreateFence( 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS( fence.GetAddressOf() ) ) ) && SUCCEEDED( m_Queue->Signal( fence.Get(), 1 ) ) )
                fence->SetEventOnCompletion( 1, nullptr );
            HostFfx::Load()->DestroyContext( &m_Generator, nullptr );
            m_Generator = nullptr;
        }

        ID3D12Device* m_Device;
        ID3D12CommandQueue* m_Queue;
        ComPtr<IDXGISwapChain4> m_Native;
        ComPtr<Rhi::Swapchain> m_Inner;
        ffxContext m_Chain = nullptr, m_Generator = nullptr;
        FfxApiResource m_Hudless = {};
        UINT m_Width, m_Height, m_RenderWidth = 0, m_RenderHeight = 0;
        DXGI_FORMAT m_Format;
        uint64_t m_Frame = 0, m_Generated = 0, m_Failures = 0;
        UINT m_ShownCount = 0;
        bool m_Prepared = false, m_LastPrepared = false, m_GeneratorFailed = false;
        const bool m_OnlyGenerated = GpuDebug::CommandLineHas( "-RENDERHOSTFGONLY" );   // to look at the generated pictures
    };
}

namespace HostFrameGen {
    uint32_t Shown() { return g_Shown; }

    bool Available() {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW( nullptr, exe, MAX_PATH );
        const std::filesystem::path dir = std::filesystem::path( exe ).parent_path();
        std::error_code ec;
        return std::filesystem::exists( dir / L"amd_fidelityfx_loader_dx12.dll", ec ) && std::filesystem::exists( dir / L"amd_fidelityfx_framegeneration_dx12.dll", ec );
    }

    HRESULT CreateSwapchain( Rhi::Device* device, HWND window, HANDLE surface, const DXGI_SWAP_CHAIN_DESC1& desc, Rhi::Swapchain** out ) {
        if ( !HostFfx::Load() ) return E_NOTIMPL;
        ComPtr<FrameGenSwapchain> swapchain;
        swapchain.Attach( new FrameGenSwapchain( D3D12Rhi::NativeDevice( device ), D3D12Rhi::Native( device->GetDirectQueue() ), desc ) );
        const HRESULT hr = swapchain->Init( window, surface, desc );
        if ( FAILED( hr ) ) return hr;
        g_Current = swapchain.Get();
        *out = swapchain.Detach();
        return S_OK;
    }

    void Prepare( Rhi::CommandList* list, Rhi::Swapchain* swapchain, Rhi::Resource* depth, Rhi::Resource* velocity, Rhi::Resource* hudless, const Rhi::FrameGenerationView& view ) {
        if ( swapchain == g_Current ) g_Current->Prepare( D3D12Rhi::Native( list ), depth, velocity, hudless, view );
    }
}
