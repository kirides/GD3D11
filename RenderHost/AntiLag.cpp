#include "../D3D11Engine/pch.h"
#include <d3d12.h>
#include <dxgi.h>
#include <AntiLag2/ffx_antilag2_dx12.h>
#include "AntiLag.h"

namespace AL2 = AMD::AntiLag2DX12;

namespace {
    AL2::Context g_Context = {};
    std::atomic<bool> g_On = false;

    // What AMD's frame generation looks for on its swapchain (Anti-Lag 2 SDK readme).
    constexpr GUID kFrameGenerationData = { 0x5083ae5b, 0x8070, 0x4fca, { 0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13 } };
    struct FrameGenerationData { AL2::Context* Context; bool Enabled; };
}

namespace HostAntiLag {
    bool Init( ID3D12Device* device ) {
        const HRESULT hr = AL2::Initialize( &g_Context, device );
        Logging::Inf( "Render host: Anti-Lag 2 {} (0x{:08X}).", hr == S_OK ? "is available" : "is not available", static_cast<uint32_t>( hr ) );
        return hr == S_OK;
    }

    void BeforeInput( bool on ) {
        const HRESULT hr = AL2::Update( &g_Context, on, 0 );
        static bool s_logged = false;
        if ( FAILED( hr ) && !std::exchange( s_logged, true ) ) Logging::Wrn( "Render host: Anti-Lag 2 failed (0x{:08X}).", static_cast<uint32_t>( hr ) );
        if ( g_On.exchange( on ) != on ) Logging::Inf( "Render host: Anti-Lag 2 {}.", on ? "on" : "off" );
    }

    void EndOfFrame() { if ( g_On ) AL2::MarkEndOfFrameRendering( &g_Context ); }

    void TellFrameGeneration( IDXGISwapChain* swapchain ) {
        const FrameGenerationData data = { &g_Context, g_On };
        swapchain->SetPrivateData( kFrameGenerationData, sizeof( data ), &data );
    }
}
