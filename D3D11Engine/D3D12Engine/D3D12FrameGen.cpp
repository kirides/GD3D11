// Frame generation (64-bit render host only): the engine side. The host's swapchain (RenderHost/FrameGen.cpp) shows a
// picture made from the last two frames before each new one. It needs depth, motion vectors and the finished image
// without the HUD: whatever differs from that image is HUD, which it keeps still instead of moving it with the scene.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../ImGuiShim.h"
#include "../zCCamera.h"
#include "../RenderHost/RenderHostClient.h"

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

bool D3D12GraphicsEngine::SupportsFrameGeneration() const {
    return m_Rhi && m_Rhi->GetCaps().FrameGeneration && !m_FrameGenFailed;
}

Rhi::DlssFgState D3D12GraphicsEngine::GetDlssFrameGenerationState() const {
    if ( !m_Rhi ) return Rhi::DlssFgState::NoDlss;
    const Rhi::DlssFgState state = m_Rhi->GetCaps().DlssFrameGeneration;
    return m_DlssFgFailed && state == Rhi::DlssFgState::Ready ? Rhi::DlssFgState::Failed : state;
}

void D3D12GraphicsEngine::GetDlssFrameGenerationLimits( uint32_t& most, bool& dynamic ) const {
    RenderHostClient::DlssFrameGenerationLimits( most, dynamic );
}

bool D3D12GraphicsEngine::GetShownPictures( uint32_t& soFar ) const {
    soFar = RenderHostClient::ShownPictures();
    return m_FrameGenSwapchain != Rhi::FrameGen::None;
}

bool D3D12GraphicsEngine::SupportsAntiLag2() const {
    return m_Rhi && m_Rhi->GetCaps().AntiLag2;
}

bool D3D12GraphicsEngine::SupportsReflex() const {
    return m_Rhi && m_Rhi->GetCaps().Reflex;
}

/** Anti-Lag 2 or Reflex waits here, so the frame starts from newer input instead of queueing behind the GPU. */
void D3D12GraphicsEngine::OnBeforeInput() {
    if ( !g_MainLoopFramePacingInstalled || m_LastInputTick == g_MainLoopFrameTick || !RenderHostClient::Requested() ) return;
    m_LastInputTick = g_MainLoopFrameTick;   // only the first poll of a frame; nested menu loops don't tick
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    const bool playing = !settings.BinkVideoRunning && !Engine::GAPI->IsInSavingLoadingState() && !Engine::GAPI->IsIngameMenuPaused();
    const uint32_t wanted = SupportsReflex() ? static_cast<uint32_t>( settings.Reflex ) : settings.AntiLag2 && SupportsAntiLag2() ? 1u : 0u;
    const bool dlss = m_FrameGenSwapchain == Rhi::FrameGen::Dlss;   // does not work without Reflex
    RenderHostClient::BeforeInput( dlss ? std::max( wanted, 1u ) : playing ? wanted : 0u, SupportsReflex() );
}

Rhi::FrameGen D3D12GraphicsEngine::FrameGenerationWanted() const {
    switch ( Engine::GAPI->GetRendererState().RendererSettings.FrameGeneration ) {
    case GothicRendererSettings::FRAME_GENERATION_FSR:  return SupportsFrameGeneration() ? Rhi::FrameGen::Fsr : Rhi::FrameGen::None;
    case GothicRendererSettings::FRAME_GENERATION_DLSS: return GetDlssFrameGenerationState() == Rhi::DlssFgState::Ready ? Rhi::FrameGen::Dlss : Rhi::FrameGen::None;
    default:                                            return Rhi::FrameGen::None;
    }
}

Rhi::CameraView D3D12GraphicsEngine::CameraForUpscaling() {
    Rhi::CameraView c;
    const float3 eye = Engine::GAPI->GetCameraPosition();
    XMFLOAT4X4 view;
    XMStoreFloat4x4( &view, Engine::GAPI->GetViewMatrixXM() );   // rows: right, up, forward
    const float position[3] = { eye.x, eye.y, eye.z };
    std::copy_n( position, 3, c.Position );
    std::copy_n( view.m[0], 3, c.Right );
    std::copy_n( view.m[1], 3, c.Up );
    std::copy_n( view.m[2], 3, c.Forward );
    return c;
}

/** From OpenFrame: another kind of swapchain, with the GPU idle. */
void D3D12GraphicsEngine::ApplyPendingFrameGenerationChange() {
    const Rhi::FrameGen wanted = FrameGenerationWanted();
    if ( !m_SwapChainReady || wanted == m_FrameGenSwapchain ) return;
    WaitForGpuIdle();
    m_FrameGenHudless.Reset();
    for ( UINT i = 0; i < kSwapchainImageMax; ++i ) m_BackBuffers[i].Reset();
    if ( !CreateNativeSwapChain( m_BackbufferResolution, wanted ) || !AcquireBackBufferRTVs() ) {
        Logging::ErrBox( "Direct3D 12: switching frame generation failed. The game will now close." );
        Logging::Shutdown();
        TerminateProcess( GetCurrentProcess(), 2 );   // nothing left to draw into
    }
    ApplySwapChainColorSpace();
    constexpr const char* names[] = { "off", "FSR", "DLSS" };
    Logging::Inf( "D3D12: frame generation {}.", names[static_cast<uint32_t>( m_FrameGenSwapchain )] );
}

/** The back buffer's size and format. Rests in COMMON: AMD's code uses legacy barriers, which enhanced ones only mix with there. */
bool D3D12GraphicsEngine::EnsureFrameGenHudless() {
    if ( m_FrameGenHudless ) {
        const D3D12_RESOURCE_DESC have = m_FrameGenHudless->GetDesc();
        if ( have.Width == static_cast<UINT64>( m_BackbufferResolution.x ) && have.Height == static_cast<UINT>( m_BackbufferResolution.y ) ) return true;
        WaitForGpuIdle();
        m_FrameGenHudless.Reset();
    }
    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = static_cast<UINT64>( m_BackbufferResolution.x );
    dd.Height = static_cast<UINT>( m_BackbufferResolution.y );
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = m_Pipelines.SwapchainFormat;
    dd.SampleDesc.Count = 1;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_COMMON, nullptr,
        m_FrameGenHudless.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: no memory for frame generation ({}x{}); it stays off.", dd.Width, dd.Height );
        m_FrameGenHudless.Reset();
        m_FrameGenFailed = m_DlssFgFailed = true;
        return false;
    }
    m_FrameGenHudless->SetName( L"FrameGenHudless" );
    m_FrameGenHudlessRtv = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
    m_FrameGenHudlessRtv.ptr += static_cast<SIZE_T>( kBackBufferMax + 15 ) * m_RtvDescriptorSize;
    m_Rhi->CreateRenderTargetView( m_FrameGenHudless.Get(), nullptr, m_FrameGenHudlessRtv );
    m_CmdList.InvalidateRenderTargets();
    return true;
}

/** End of the world pass: the image is final except for the HUD, and depth and motion vectors are readable. */
void D3D12GraphicsEngine::PrepareFrameGeneration() {
    if ( m_FrameGenSwapchain == Rhi::FrameGen::None || !m_FrameOpen || m_OffFrame || m_FrameGenPrepared || !MotionGBufferActive() || !m_VelocityInPixelState ) return;
    if ( Engine::GAPI->IsIngameMenuPaused() || Engine::GAPI->IsInSavingLoadingState() || ( Engine::ImGuiHandle && Engine::ImGuiHandle->GetIsActive() ) ) return;
    if ( !EnsureFrameGenHudless() ) return;
    DX_ZONE( m_CmdList.Get(), "Frame generation" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Frame generation" );

    Rhi::Resource* hudless = m_FrameGenHudless.Get();
    if ( !m_DrawToCorrectionInput && !m_HdrDisplay ) {
        Rhi::Resource* display = RealDisplayTarget();
        m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
        m_CmdList->TransitionBarriers( { { display, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE },
            { hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST } } );
        m_CmdList->CopyResource( hudless, display );
        m_CmdList->TransitionBarriers( { { display, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET },
            { hudless, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON } } );
    } else {
        // The passes Present runs over the image, or all of it would differ and count as HUD.
        m_CmdList->TransitionBarrier( hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET );
        if ( m_DrawToCorrectionInput ) DrawDisplayGammaCorrection( m_HdrDisplay ? m_HdrDisplayRtv : m_FrameGenHudlessRtv );
        if ( m_HdrDisplay ) EncodeHdrDisplay( m_FrameGenHudlessRtv );
        m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
        m_CmdList->TransitionBarrier( hudless, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON );
    }

    const D3D12_RESOURCE_STATES input = Rhi::FrameGenInputState( m_FrameGenSwapchain );
    TransitionSceneDepth( m_CmdList, input, true );
    constexpr auto kVelocityRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_CmdList->TransitionBarrier( m_VelocityBuffer.Get(), kVelocityRead, input );

    Rhi::FrameGenerationView v;
    v.RenderWidth = static_cast<UINT>( m_Resolution.x );
    v.RenderHeight = static_cast<UINT>( m_Resolution.y );
    v.Reset = m_FrameGenReset;
    v.JitterX = m_TaaJitterPixels.x;
    v.JitterY = m_TaaJitterPixels.y;
    v.FrameTimeDelta = std::max( 1.0f, Engine::GAPI->GetDeltaTime() * 1000.0f );
    float fovH = 90.0f, fovV = 90.0f;
    zCCamera* cam = zCCamera::GetCamera();
    if ( cam ) cam->GetFOV( fovH, fovV );
    v.FovY = XMConvertToRadians( fovV );
    v.CameraFar = std::max( cam ? cam->GetNearPlane() : 0.01f, 0.075f );   // as for the upscaler
    v.Camera = CameraForUpscaling();
    const int times = Engine::GAPI->GetRendererState().RendererSettings.DlssFrameMultiplier;
    v.Generate = times >= 2 ? static_cast<UINT>( times - 1 ) : 0u;
    m_FrameGenPrepared = SUCCEEDED( m_CmdList.Get()->PrepareFrameGeneration( m_SwapChain.Get(), m_DepthBuffer.Get(), m_VelocityBuffer.Get(), hudless, v ) );
    m_FrameGenReset = false;

    // AMD's or NVIDIA's code bound its own pipelines and heaps behind the state cache.
    m_CmdList.InvalidateAll();
    if ( m_SrvHeap ) {
        Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
        m_CmdList->SetDescriptorHeaps( 1, heaps );
    }
    m_CmdList->TransitionBarrier( m_VelocityBuffer.Get(), input, kVelocityRead );
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();
    m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
    m_ColorTargetIsHDR = false;
}
