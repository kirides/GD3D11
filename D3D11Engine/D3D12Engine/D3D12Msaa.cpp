// Multisampled opaque scene of the clustered Forward+ renderer (RendererSettings.MSAASamples).
//
// The single-sample depth prepass and everything that reads it (light cull, AO, GI, ray tracing, Hi-Z, water, fog) stay as
// they are. After them, BeginMsaaPhase lays the same draws into a multisampled depth buffer, the sky and the lit passes
// shade against that EQUAL per sample, and EndMsaaPhase resolves the colour into m_SceneColor. ScenePipes() hands the
// draw functions the multisampled twin of their pipelines meanwhile. Water reads that resolve and is then drawn into the
// multisampled targets as well (BeginMsaaWater), so that an edge in front of it mixes with water, not with what lies behind.
//
// With [Display] VisBufferResolve that prepass also writes a multisampled visibility buffer, and a second D3D12VisResolve
// shades from it: every pixel once per triangle it sees (Shaders/D3D12/include/VisMsaa.hlsl).
#include "D3D12GraphicsEngine.h"
#include "D3D12SnowShell.h"
#include "D3D12VisResolve.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../Logger.h"

using Microsoft::WRL::ComPtr;
using namespace DirectX;

static constexpr UINT kMsaaDsvSlot = 3;    // see CreateDepthBuffer
static constexpr UINT kMsaaRtvOffset = 12, kMsaaVisRtvOffset = 13; // past kBackBufferMax, see CreateFrameResources

/** The highest supported sample count at or below `wanted` (1 = MSAA off). */
UINT D3D12GraphicsEngine::SupportedMsaaSamples( UINT wanted ) const {
    const UINT mask = m_Rhi->GetSupportedSampleCounts( kSceneColorFormat, false ) & m_Rhi->GetSupportedSampleCounts( DXGI_FORMAT_D32_FLOAT, true );
    UINT samples = 1;
    for ( UINT n = 2; n <= 8 && n <= wanted; n *= 2 )
        if ( mask & ( 1u << n ) ) samples = n;
    return samples;
}

bool D3D12GraphicsEngine::CreateMsaaTargets( INT2 size, UINT samples, bool vis ) {
    ReleaseMsaaTargets();
    if ( samples <= 1 || size.x <= 0 || size.y <= 0 || !m_RtvHeap || !m_DsvHeap ) return false;

    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = static_cast<UINT64>( size.x );
    dd.Height = static_cast<UINT>( size.y );
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.SampleDesc.Count = samples;
    dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    dd.Format = kSceneColorFormat;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    HRESULT hr = m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
        m_MsaaColor.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT );

    if ( vis && SUCCEEDED( hr ) ) {
        dd.Format = kVisBufferFormat;
        D3D12_CLEAR_VALUE none = {};
        none.Format = kVisBufferFormat;
        hr = m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, &none,
            m_MsaaVis.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT );
        if ( m_MsaaVisSrvSlot == UINT_MAX ) m_MsaaVisSrvSlot = AllocateSrvSlot();
        if ( m_MsaaVisSrvSlot == UINT_MAX ) hr = E_FAIL;
    }

    dd.Format = DXGI_FORMAT_R32_TYPELESS;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = DXGI_FORMAT_D32_FLOAT;   // reversed-Z: cleared to 0
    if ( SUCCEEDED( hr ) )
        hr = m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
            m_MsaaDepth.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT );
    if ( m_MsaaColorSrvSlot == UINT_MAX ) m_MsaaColorSrvSlot = AllocateSrvSlot();
    if ( m_MsaaDepthSrvSlot == UINT_MAX ) m_MsaaDepthSrvSlot = AllocateSrvSlot();
    if ( FAILED( hr ) || m_MsaaColorSrvSlot == UINT_MAX || m_MsaaDepthSrvSlot == UINT_MAX ) {
        Logging::Wrn( "D3D12: failed to create the {}x MSAA targets ({}x{}).", samples, size.x, size.y );
        ReleaseMsaaTargets();
        return false;
    }
    m_MsaaColor->SetName( L"SceneColorMSAA" );
    m_MsaaDepth->SetName( L"DepthBufferMSAA" );
    m_MsaaReadable = m_MsaaVisReadable = false;

    m_MsaaRtv = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
    m_MsaaRtv.ptr += static_cast<SIZE_T>( kBackBufferMax + kMsaaRtvOffset ) * m_RtvDescriptorSize;
    m_Rhi->CreateRenderTargetView( m_MsaaColor.Get(), nullptr, m_MsaaRtv );
    m_MsaaDsv = m_DsvHeap->GetCPUDescriptorHandleForHeapStart();
    m_MsaaDsv.ptr += static_cast<SIZE_T>( kMsaaDsvSlot ) * m_DsvDescriptorSize;
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
    m_Rhi->CreateDepthStencilView( m_MsaaDepth.Get(), &dsv, m_MsaaDsv );
    m_CmdList.InvalidateRenderTargets();   // descriptors written in place, see D3D12StateCache.h

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = kSceneColorFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    m_Rhi->CreateShaderResourceView( m_MsaaColor.Get(), &srv, GetSrvCpuHandle( m_MsaaColorSrvSlot ) );
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    m_Rhi->CreateShaderResourceView( m_MsaaDepth.Get(), &srv, GetSrvCpuHandle( m_MsaaDepthSrvSlot ) );
    if ( vis ) {
        m_MsaaVis->SetName( L"VisibilityBufferMSAA" );
        m_MsaaVisRtv = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
        m_MsaaVisRtv.ptr += static_cast<SIZE_T>( kBackBufferMax + kMsaaVisRtvOffset ) * m_RtvDescriptorSize;
        m_Rhi->CreateRenderTargetView( m_MsaaVis.Get(), nullptr, m_MsaaVisRtv );
        srv.Format = kVisBufferFormat;
        m_Rhi->CreateShaderResourceView( m_MsaaVis.Get(), &srv, GetSrvCpuHandle( m_MsaaVisSrvSlot ) );
    }
    return true;
}

/** The GPU must be idle. */
void D3D12GraphicsEngine::ReleaseMsaaTargets() {
    m_MsaaColor.Reset();
    m_MsaaDepth.Reset();
    m_MsaaVis.Reset();
}

/** Frame start: follows RendererSettings.MSAASamples. The pipelines are built on a thread while the frames go on without
    MSAA; the targets and the set are swapped in once they are complete. */
void D3D12GraphicsEngine::ApplyPendingMsaaChange() {
    if ( !m_SwapChainReady || !m_SceneEnabled ) return;

    if ( m_MsaaBuildSamples ) {
        if ( !m_MsaaBuildDone.load( std::memory_order_acquire ) ) return;
        if ( m_MsaaBuildThread.joinable() ) m_MsaaBuildThread.join();
        D3D12ShaderBackend::StopPrecompile();
        D3D12ShaderBackend::HoldSources( false );
        std::unique_ptr<D3D12PipelineState> built = std::move( m_MsaaPending );
        std::unique_ptr<D3D12VisResolve> resolve = std::move( m_MsaaVisResolvePending );
        const UINT samples = std::exchange( m_MsaaBuildSamples, 0u );
        m_MsaaApplied = samples;
        WaitForGpuIdle();
        if ( m_MsaaBuildOk && CreateMsaaTargets( m_Resolution, samples, built->MsaaVis ) ) {
            m_MsaaPipelines = std::move( built );
            m_MsaaVisResolve = m_MsaaPipelines->MsaaVis ? std::move( resolve ) : nullptr;
            D3D12ShaderBackend::SaveManifest();
            Logging::Inf( "D3D12 MSAA -> {}x ({}x{}){}.", samples, m_Resolution.x, m_Resolution.y, m_MsaaVis ? ", visibility buffer" : "" );
        } else {
            Logging::Wrn( "D3D12: {}x MSAA is unavailable, the scene stays single-sampled.", samples );
        }
        return;
    }

    auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
    const UINT wanted = static_cast<UINT>( std::max( rs.MSAASamples, 1 ) );
    const UINT samples = SupportedMsaaSamples( wanted );
    if ( samples != wanted ) {
        Logging::Wrn( "D3D12: {}x MSAA is not supported here, using {}x.", wanted, samples );
        rs.MSAASamples = static_cast<int>( samples );
    }
    const bool vis = rs.VisBufferResolve && m_Pipelines.VisBuffer && ( m_Rhi->GetSupportedSampleCounts( kVisBufferFormat, false ) & ( 1u << samples ) );
    if ( samples == m_MsaaApplied && ( samples == 1 || vis == m_MsaaVisApplied ) ) return;
    if ( samples == 1 ) {
        WaitForGpuIdle();
        m_MsaaPipelines.reset();
        m_MsaaVisResolve.reset();
        ReleaseMsaaTargets();
        m_MsaaApplied = 1;
        D3D12ShaderBackend::SetMsaaReplay( 1 );
        Logging::Inf( "D3D12 MSAA -> off." );
        return;
    }
    // One shader batch at a time: the startup precompile and a reload come first
    if ( m_ReloadStage != ReloadStage::Idle || m_PendingShaderReload != ShaderCategory::None || D3D12ShaderBackend::GetPrecompileStatus().Active ) return;

    m_MsaaShaderBackend.SetTarget( m_ShaderBackend.GetTarget() );
    m_MsaaShaderBackend.SetMsaaSamples( samples );
    m_MsaaShaderBackend.AddMsaaVariants( samples, vis );
    D3D12ShaderBackend::SetMsaaReplay( samples );
    m_MsaaPending = std::make_unique<D3D12PipelineState>();
    m_MsaaPending->Init( m_Rhi.Get(), &m_MsaaShaderBackend );
    m_MsaaPending->VisBuffer = m_Pipelines.VisBuffer;
    m_MsaaPending->NormalFormat = m_Pipelines.NormalFormat;
    m_MsaaPending->DisplayFormat = m_Pipelines.DisplayFormat;
    m_MsaaPending->SwapchainFormat = m_Pipelines.SwapchainFormat;
    m_MsaaPending->SampleCount = samples;
    m_MsaaPending->MsaaVis = m_MsaaVisApplied = vis;
    m_MsaaVisResolvePending = vis ? std::make_unique<D3D12VisResolve>( *this, samples ) : nullptr;
    m_MsaaBuildSamples = samples;
    m_MsaaBuildOk = false;
    m_MsaaBuildDone = false;
    auto build = [this] {
        m_MsaaBuildOk = m_MsaaPending->CreateMsaaSet();
        // Without its resolves the set still shades forward
        if ( m_MsaaBuildOk && m_MsaaPending->MsaaVis ) m_MsaaPending->MsaaVis = m_MsaaVisResolvePending->Prepare( m_Pipelines.World.RootSig.Get() );
        m_MsaaBuildDone.store( true, std::memory_order_release );
    };
    // The batch reads every source up front; a thread must not go to VDFS itself
    D3D12ShaderBackend::HoldSources( true );
    if ( !m_ShaderBackend.StartPrecompile( "MSAA", true, D3D12ShaderBackend::CompiledSettingsKey() ) ) {
        build();
        return;
    }
    try {
        m_MsaaBuildThread = std::thread( build );
    } catch ( const std::system_error& ) {
        build();
    }
}

/** The world pipelines were rebuilt (reload, sampler change): the multisampled set follows, MSAA pauses until it has. */
void D3D12GraphicsEngine::InvalidateMsaaPipelines() {
    m_MsaaPipelines.reset();
    m_MsaaVisResolve.reset();
    if ( m_MsaaApplied > 1 ) m_MsaaApplied = 0;
}

/** Binds and fills the multisampled targets. False: MSAA is off, the frame goes on single-sampled. */
bool D3D12GraphicsEngine::BeginMsaaPhase() {
    if ( !m_FrameOpen || !m_MsaaPipelines || !m_MsaaColor || !m_MsaaDepth ) return false;
    DX_ZONE( m_CmdList.Get(), "MSAA depth prepass" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "MSAA depth prepass" );
    const D3D12GpuTimerScope timer( m_GpuTimers.get(), m_CmdList, "msaa prepass" );
    if ( m_MsaaReadable ) {
        m_CmdList->TransitionBarrier( m_MsaaColor.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET );
        m_CmdList->TransitionBarrier( m_MsaaDepth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE );
        m_MsaaReadable = false;
    }
    m_MsaaPhase = true;
    BindSceneColorTarget();
    m_MsaaVisPhase = m_MsaaVis && m_MsaaVisResolve && VisBufferActive() && GetMotionCbAddress()
        && Engine::GAPI->GetRendererState().RendererSettings.VisBufferResolve;
    m_CmdList->ClearRenderTargetView( m_MsaaRtv, m_SceneFill, 0, nullptr );
    m_CmdList->ClearDepthStencilView( m_MsaaDsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr );
    if ( m_MsaaVisPhase ) {
        if ( m_MsaaVisReadable )
            m_CmdList->TransitionBarrier( m_MsaaVis.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_RENDER_TARGET );
        m_CmdList->OMSetRenderTargets( 1, &m_MsaaVisRtv, FALSE, &m_MsaaDsv );
        const float none[4] = {};
        m_CmdList->ClearRenderTargetView( m_MsaaVisRtv, none, 0, nullptr );
    }

    // What the single-sample prepass recorded about the visibility buffer stays valid for its readers
    const bool vob = m_VobPrepassVis, skel = m_SkelPrepassVis, attach = m_AttachPrepassVis;
    DrawDepthPrepass();
    if ( m_GpuWorldTwoPhase ) DrawDepthPrepass( true );
    if ( m_SnowShell && m_SnowShell->Active() ) {
        const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
        XMFLOAT4X4 viewProj;
        XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &Engine::GAPI->GetProjectionMatrix() ), XMLoadFloat4x4( &viewM ) ) );
        m_SnowShell->DrawDepth( viewProj, m_MsaaVisPhase );
    }
    DrawVobDepthPrepass();
    DrawSkeletalDepthPrepass();
    DrawVegetationDepthPrepass();
    m_VobPrepassVis = vob;
    m_SkelPrepassVis = skel;
    m_AttachPrepassVis = attach;
    if ( m_MsaaVisPhase ) {
        m_CmdList->TransitionBarrier( m_MsaaVis.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
        m_MsaaVisReadable = true;
        BindSceneColorTarget();
    }
    return true;
}

/** Resolves the lit opaque scene into m_SceneColor and goes back to the single-sample targets. */
void D3D12GraphicsEngine::EndMsaaPhase() {
    m_MsaaPhase = m_MsaaVisPhase = false;
    {
        DX_ZONE( m_CmdList.Get(), "MSAA resolve" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "MSAA resolve" );
        const D3D12GpuTimerScope timer( m_GpuTimers.get(), m_CmdList, "msaa resolve" );
        m_CmdList->TransitionBarrier( m_MsaaColor.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        m_CmdList->TransitionBarrier( m_MsaaDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        m_MsaaReadable = m_MsaaSceneReady = true;
        DrawMsaaResolve( m_MsaaPipelines->MsaaResolve.PSO.Get(), { m_MsaaColorSrvSlot } );
    }
    BindSceneColorTarget();
    // The lit grass pass usually writes the depth of the boxes past the prepass range; it wrote the multisampled one.
    DrawVegetationDepthPrepass( true );
}

/** One fullscreen pass of MsaaResolve.hlsl into m_SceneColor; `consts` is its MsaaResolveCB. */
void D3D12GraphicsEngine::DrawMsaaResolve( Rhi::PipelineState* pso, const std::array<UINT, 5>& consts ) {
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->OMSetRenderTargets( 1, &m_SceneColorRtv, FALSE, nullptr );
    m_CmdList->SetPipelineState( pso );
    m_CmdList->SetGraphicsRootSignature( m_MsaaPipelines->MsaaResolve.RootSig.Get() );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, static_cast<UINT>( consts.size() ), consts.data(), 0 );
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    m_CmdList->DrawInstanced( 3, 1, 0, 0 );
}

void D3D12GraphicsEngine::BeginMsaaWater() {
    m_CmdList->TransitionBarrier( m_MsaaColor.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET );
    m_CmdList->TransitionBarrier( m_MsaaDepth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE );
    m_CmdList->OMSetRenderTargets( 1, &m_MsaaRtv, FALSE, &m_MsaaDsv );
}

/** `opaqueDepthSrvSlot`: the scene depth from before the water, which the refraction reads too. */
void D3D12GraphicsEngine::EndMsaaWater( UINT opaqueDepthSrvSlot ) {
    DX_ZONE( m_CmdList.Get(), "MSAA water resolve" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "MSAA water resolve" );
    const D3D12GpuTimerScope timer( m_GpuTimers.get(), m_CmdList, "msaa water resolve" );
    m_CmdList->TransitionBarrier( m_MsaaColor.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
    m_CmdList->TransitionBarrier( m_MsaaDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
    const bool gated = m_SsrGatedThisFrame && opaqueDepthSrvSlot == m_SsrPrevDepthSrvSlot;
    DrawMsaaResolve( m_MsaaPipelines->MsaaResolve.WaterPSO.Get(),
        { m_MsaaColorSrvSlot, m_MsaaDepthSrvSlot, m_DepthSrvSlot, opaqueDepthSrvSlot, gated ? m_SsrGateUavSlot + 1u : 0u } );
    BindSceneColorTarget();
}
