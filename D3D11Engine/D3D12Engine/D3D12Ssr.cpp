// D3D12GraphicsEngine — opaque-surface SSR temporal history capture.
//
// See the header comment on m_SsrPrevColor/m_SsrPrevDepth (D3D12GraphicsEngine.h) for why this is a
// TEMPORAL capture (previous frame, not this frame) rather than the same-frame copy trick D3D12Water.cpp
// uses: reflecting on-screen opaque geometry from INSIDE the Forward+ opaque pass cannot read this same
// frame's still-being-rasterized color/depth, so the source has to be one frame old.
//
// This file currently only builds and fills the two history textures — nothing reads them yet. The
// consumer (a screen-space ray march in World.hlsl/Vob.hlsl/Skeletal.hlsl, reprojected through
// m_PrevViewProjUnjittered) is the next increment; see D3D12_SSR_WET_SURFACES_PLAN.md (repo root).
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"
#include "../RHI/GpuDebug.h"

/** (Re)creates the two persistent history textures. Called from the same resize path as the motion/TAA
    resources (CreateFrameResources); heap slots persist across resizes, only the resources and views are
    rebuilt. */
bool D3D12GraphicsEngine::CreateSsrHistoryResources( INT2 size ) {
    m_SsrHistoryValid = false;   // stale after any resize — last frame's buffer covered a different resolution
    if ( size.x < 4 || size.y < 4 ) return false;
    Rhi::Device* device = m_Rhi.Get();
    if ( !device ) return false;

    D3D12MA::ALLOCATION_DESC heapDefault = {};
    heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

    // Color: same format as the scene color, so the eventual march's hit sample needs no conversion.
    {
        D3D12_RESOURCE_DESC dd = {};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = static_cast<UINT64>( size.x );
        dd.Height = static_cast<UINT>( size.y );
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.Format = kSceneColorFormat;
        dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;   // the gated copy (SsrGate.hlsl CSCopy) writes it
        if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &dd, kSsrPrevReadState, nullptr, m_SsrPrevColor.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
            Logging::Wrn( "D3D12: failed to create the SSR previous-frame color history ({}x{}).", size.x, size.y );
            return false;
        }
        m_SsrPrevColor->SetName( L"SsrPrevColor" );
    }

    // Depth: plain R32_FLOAT, not R32_TYPELESS+ALLOW_DEPTH_STENCIL — this is never bound as a real depth
    // target, only ever CopyResource's destination and an SRV source. Same reasoning as D3D12Water.cpp's
    // WaterDepthCopy: CopyResource only needs format-FAMILY compatibility with m_DepthBuffer's typeless
    // resource, not matching resource flags.
    {
        D3D12_RESOURCE_DESC dd = {};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = static_cast<UINT64>( size.x );
        dd.Height = static_cast<UINT>( size.y );
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.Format = DXGI_FORMAT_R32_FLOAT;
        dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &dd, kSsrPrevReadState, nullptr, m_SsrPrevDepth.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
            Logging::Wrn( "D3D12: failed to create the SSR previous-frame depth history ({}x{}).", size.x, size.y );
            return false;
        }
        m_SsrPrevDepth->SetName( L"SsrPrevDepth" );
    }

    auto ensureSlot = [&]( UINT& slot ) -> bool {
        if ( slot == UINT_MAX ) slot = AllocateSrvSlot();
        return slot != UINT_MAX;
        };
    if ( !ensureSlot( m_SsrPrevColorSrvSlot ) || !ensureSlot( m_SsrPrevDepthSrvSlot ) ) return false;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = kSceneColorFormat;
    device->CreateShaderResourceView( m_SsrPrevColor.Get(), &srv, GetSrvCpuHandle( m_SsrPrevColorSrvSlot ) );
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    device->CreateShaderResourceView( m_SsrPrevDepth.Get(), &srv, GetSrvCpuHandle( m_SsrPrevDepthSrvSlot ) );

    // The GPU gate (Shaders/D3D12/SsrGate.hlsl). Optional: without it the snapshot is copied whenever SSR is on.
    m_SsrGateResetPending = true;
    if ( ensureSlot( m_SsrPrevColorUavSlot ) && ensureSlot( m_SsrPrevDepthUavSlot ) ) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uav.Format = kSceneColorFormat;
        device->CreateUnorderedAccessView( m_SsrPrevColor.Get(), nullptr, &uav, GetSrvCpuHandle( m_SsrPrevColorUavSlot ) );
        uav.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateUnorderedAccessView( m_SsrPrevDepth.Get(), nullptr, &uav, GetSrvCpuHandle( m_SsrPrevDepthUavSlot ) );
    }
    if ( !m_SsrGate && ensureSlot( m_SsrGateUavSlot ) ) {
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 64;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if ( SUCCEEDED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            m_SsrGate.ReleaseAndGetAddressOf() ) ) ) {
            m_SsrGate->SetName( L"SsrGate" );
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
            uav.Format = DXGI_FORMAT_R32_TYPELESS;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = 16;
            uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            device->CreateUnorderedAccessView( m_SsrGate.Get(), nullptr, &uav, GetSrvCpuHandle( m_SsrGateUavSlot ) );
        } else {
            m_SsrGate.Reset();
        }
    }
    if ( !m_SsrGateDispatchSig ) {
        D3D12_INDIRECT_ARGUMENT_DESC arg = {};
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sig = {};
        sig.ByteStride = sizeof( D3D12_DISPATCH_ARGUMENTS );
        sig.NumArgumentDescs = 1;
        sig.pArgumentDescs = &arg;
        if ( FAILED( m_Rhi->CreateCommandSignature( &sig, nullptr, m_SsrGateDispatchSig.ReleaseAndGetAddressOf() ) ) )
            m_SsrGateDispatchSig.Reset();
    }
    return true;
}

bool D3D12GraphicsEngine::SsrGateReady() const {
    return m_SsrGate && m_SsrGateDispatchSig && m_Pipelines.SsrGate.CopyPSO && m_SsrGateUavSlot != UINT_MAX
        && m_SsrPrevColorUavSlot != UINT_MAX && m_SsrPrevDepthUavSlot != UINT_MAX
        && m_SceneColorSrvSlot != UINT_MAX && m_DepthSrvSlot != UINT_MAX && !GpuDebug::NoSsrGate();
}

void D3D12GraphicsEngine::RunSsrGate( Rhi::PipelineState* pso, UINT mode ) {
    const UINT c[8] = { m_SsrGateUavSlot, mode, m_SceneColorSrvSlot, m_DepthSrvSlot, m_SsrPrevColorUavSlot, m_SsrPrevDepthUavSlot,
        static_cast<UINT>( m_Resolution.x ), static_cast<UINT>( m_Resolution.y ) };
    m_CmdList->UAVBarrier( m_SsrGate.Get() );   // the lit shaders' flag writes, or the previous gate pass
    m_CmdList->SetPipelineState( pso );
    m_CmdList->SetComputeRootSignature( m_Pipelines.SsrGate.RootSig.Get() );
    m_CmdList->SetComputeRoot32BitConstants( 0, 8, c, 0 );
    m_CmdList->Dispatch( 1, 1, 1 );
    m_CmdList->UAVBarrier( m_SsrGate.Get() );
}

/** Clears this frame's "a pixel wants SSR" flag and carries "last frame took a snapshot" into the word the march reads. */
void D3D12GraphicsEngine::BeginSsrGateFrame() {
    if ( !m_FrameOpen || !m_CmdList || !SsrGateReady() ) return;
    if ( const std::string skips = std::exchange( GpuDebug::PendingGbvSkips(), {} ); !skips.empty() ) {
        const std::string scope = "-GBVSKIP=" + skips;
        const std::wstring wide( scope.begin(), scope.end() );
        m_CmdList.Get()->BeginEvent( wide.c_str(), static_cast<UINT>( wide.size() ), scope.c_str() );
        m_CmdList.Get()->EndEvent();
    }
    if ( m_Pipelines.SsrGate.SelfTestPSO && GpuDebug::GbvPlantError().exchange( false ) ) {
        Logging::Wrn( "D3D12: -GBVSELFTEST: planting one descriptor type error." );
        {   // the first dispatch: with -GBVSKIP=water only the second one may be reported
            DX_ZONE( m_CmdList.Get(), "Water self-test" );
            RunSsrGate( m_Pipelines.SsrGate.SelfTestPSO.Get(), 0u );
        }
        RunSsrGate( m_Pipelines.SsrGate.SelfTestPSO.Get(), 0u );
    }
    RunSsrGate( m_Pipelines.SsrGate.BeginPSO.Get(), m_SsrGateResetPending ? 1u : 0u );
    m_SsrGateResetPending = false;
}

/** Snapshots the just-finished OPAQUE scene (color + depth) into the SSR history textures, for next frame's
    reflection march to read. Called once per frame, after the last opaque draw (including opaque decals) and
    BEFORE water/transparents — mirrors D3D12Water.cpp's own scene/depth copy timing, except this copy is kept
    across the frame boundary instead of being consumed the same frame. Deliberately excludes water and
    transparents: the SSR plan only ever needs to reflect opaque wet/glossy surfaces, and capturing after
    them would mean fighting water's own Z-prepass and alpha-blended overdraw for no benefit yet.

    Single buffer, not ping-ponged, deliberately: mirrors D3D12Taa.cpp's m_TaaPrevDepth reasoning exactly — a
    read of this frame's history (once a consumer exists) is always ordered, in the command stream, before
    this frame's own capture below, and the whole frame executes in submission order on one direct queue, so
    there is no cross-frame hazard from reusing a single resource. */
void D3D12GraphicsEngine::CaptureSsrOpaqueHistory() {
    if ( !m_FrameOpen || !m_CmdList || !m_SceneColor || !m_DepthBuffer ) return;
    if ( !m_SsrPrevColor || !m_SsrPrevDepth ) return;

    // Only when something reads it: opaque SSR and SSGI next frame, water this frame. The transparent passes'
    // gamma-space add takes its own post-fog copy instead when this one is skipped (D3D12Scene.cpp).
    UINT ssrSteps = 0, ssrRefine = 0;
    SsrStepsForQuality( Engine::GAPI->GetRendererState().RendererSettings.OpaqueSSRQuality, ssrSteps, ssrRefine );
    const bool gate = SsrGateReady();
    // Water tested on the GPU (DrawWaterVisibility) sets the gate flag only where it is actually visible.
    const bool waterReads = m_Pipelines.Water.PSO && !FrameWaterSurfacesEmpty() && !( gate && m_WaterVisibilityTested );
    // Readers the CPU knows about this frame take the plain copy; opaque SSR alone leaves it to the GPU gate.
    const bool cpuNeeds = IsSsgiEnabled() || waterReads || ( ssrSteps > 0 && !gate );
    if ( !cpuNeeds ) {
        m_SsrHistoryValid = false;   // next frame must not read an old snapshot if SSR/SSGI gets switched on
        if ( gate ) {
            m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
            const bool gated = ssrSteps > 0 || m_WaterVisibilityTested;
            UINT mode = gated ? 2u : 0u;
            // Water-only frames: copy the rows down to the lowest visible water pixel plus a margin (SsrGate.hlsl
            // [36]). Its reflection march runs up the screen from the water, unless the camera looks steeply down.
            if ( gated && GpuDebug::SsrCopyRows() ) {
                const XMMATRIX invView = XMMatrixInverse( nullptr, XMMatrixTranspose( Engine::GAPI->GetViewMatrixXM() ) );
                const float forwardY = XMVectorGetY( XMVector3Normalize( XMVector3TransformNormal( XMVectorSet( 0, 0, 1, 0 ), invView ) ) );
                if ( forwardY > -0.64f ) {   // pitched down less than ~40 degrees
                    const UINT margin = std::max<UINT>( 32u, static_cast<UINT>( m_Resolution.y ) / 8u );
                    mode |= 16u | ( margin << 8 );
                }
            }
            RunSsrGate( m_Pipelines.SsrGate.ArgsPSO.Get(), mode );
            if ( gated ) CopySsrHistoryGated();
            m_SsrGatedThisFrame = gated;
            BindSceneColorTarget();
        }
        return;
    }

    DX_ZONE( m_CmdList.Get(), "SSR history capture" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "SSR history capture" );

    m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );

    Rhi::ResourceTransition pre[4];
    UINT preCount = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_COPY_SOURCE, pre[preCount] ) ) ++preCount;
    pre[preCount++] = { m_SsrPrevColor.Get(), kSsrPrevReadState, D3D12_RESOURCE_STATE_COPY_DEST };
    pre[preCount++] = { m_SsrPrevDepth.Get(), kSsrPrevReadState, D3D12_RESOURCE_STATE_COPY_DEST };
    if ( SceneDepthTransition( D3D12_RESOURCE_STATE_COPY_SOURCE, pre[preCount] ) ) ++preCount;
    m_CmdList->TransitionBarriers( pre, preCount );

    m_CmdList->CopyResource( m_SsrPrevColor.Get(), m_SceneColor.Get() );
    m_CmdList->CopyResource( m_SsrPrevDepth.Get(), m_DepthBuffer.Get() );

    // The depth stays readable: the low-cloud march and the water copy read it next.
    Rhi::ResourceTransition post[3];
    UINT postCount = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_RENDER_TARGET, post[postCount] ) ) ++postCount;
    post[postCount++] = { m_SsrPrevColor.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kSsrPrevReadState };
    post[postCount++] = { m_SsrPrevDepth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kSsrPrevReadState };
    m_CmdList->TransitionBarriers( post, postCount );

    // Next frame's march may read it (SsrGate.hlsl: "this frame took the snapshot").
    if ( gate ) RunSsrGate( m_Pipelines.SsrGate.ArgsPSO.Get(), 1u );

    BindSceneColorTarget();
    m_SsrHistoryValid = true;
    m_OpaqueSceneCapturedThisFrame = true;
}

/** The snapshot as a compute copy whose dispatch size CSArgs wrote: zero groups when no pixel wanted SSR this frame. */
void D3D12GraphicsEngine::CopySsrHistoryGated() {
    DX_ZONE( m_CmdList.Get(), "SSR history capture (gated)" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "SSR history capture (gated)" );
    Rhi::ResourceTransition pre[5];
    UINT n = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, pre[n] ) ) ++n;
    if ( SceneDepthTransition( D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, pre[n] ) ) ++n;
    pre[n++] = { m_SsrPrevColor.Get(), kSsrPrevReadState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    pre[n++] = { m_SsrPrevDepth.Get(), kSsrPrevReadState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    pre[n++] = { m_SsrGate.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT };
    m_CmdList->TransitionBarriers( pre, n );

    const UINT c[8] = { m_SsrGateUavSlot, 0u, m_SceneColorSrvSlot, m_DepthSrvSlot, m_SsrPrevColorUavSlot, m_SsrPrevDepthUavSlot,
        static_cast<UINT>( m_Resolution.x ), static_cast<UINT>( m_Resolution.y ) };
    m_CmdList->SetPipelineState( m_Pipelines.SsrGate.CopyPSO.Get() );
    m_CmdList->SetComputeRootSignature( m_Pipelines.SsrGate.RootSig.Get() );
    m_CmdList->SetComputeRoot32BitConstants( 0, 8, c, 0 );
    m_CmdList->ExecuteIndirect( m_SsrGateDispatchSig.Get(), 1, m_SsrGate.Get(), kSsrGateArgsOffset, nullptr, 0 );

    Rhi::ResourceTransition post[4];
    n = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_RENDER_TARGET, post[n] ) ) ++n;
    post[n++] = { m_SsrPrevColor.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSsrPrevReadState };
    post[n++] = { m_SsrPrevDepth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSsrPrevReadState };
    post[n++] = { m_SsrGate.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    m_CmdList->TransitionBarriers( post, n );
}

UINT D3D12GraphicsEngine::GetOpaqueSceneSrvIndex() {
    if ( m_OpaqueSceneCapturedThisFrame && m_SsrPrevColorSrvSlot != UINT_MAX ) {
        return m_SsrPrevColorSrvSlot;
    }
    static bool s_Warned = false;
    if ( !s_Warned ) {
        s_Warned = true;
        Logging::Wrn( "D3D12: opaque scene copy not captured this frame - additive transparency falls back to linear-space adds (fainter than D3D11)." );
    }
    return 0xFFFFFFFFu;
}
