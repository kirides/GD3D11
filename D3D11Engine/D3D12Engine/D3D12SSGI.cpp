// D3D12GraphicsEngine — screen-space global illumination (Shaders/D3D12/SSGI.hlsl).
//
// One diffuse bounce at half resolution: rays march this frame's depth prepass, and a hit reads its radiance
// from last frame's opaque scene (m_SsrPrevColor), reprojected through MotionCB's PrevViewProj. A temporal pass
// accumulates into a ping-ponged history and an edge-aware blur produces m_SsgiTextures[SSGI_OUTPUT], which
// the lit passes sample through the shadow CB's SSGI block (include/ScreenSpaceAO.hlsl SampleScreenSpaceGI).
//
// Resting states: TRACE in UNORDERED_ACCESS, both histories in NON_PIXEL_SHADER_RESOURCE, OUTPUT in
// PIXEL_SHADER_RESOURCE. Every pass returns them there.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../RHI/GpuDebug.h"

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

namespace {
    constexpr D3D12_RESOURCE_STATES kSsgiRestState[] = {
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,            // SSGI_TRACE
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,   // SSGI_HISTORY0
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,   // SSGI_HISTORY1
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,       // SSGI_OUTPUT
    };
    constexpr const wchar_t* kSsgiNames[] = { L"SsgiTrace", L"SsgiHistory0", L"SsgiHistory1", L"SsgiOutput" };
    constexpr DXGI_FORMAT kSsgiFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    struct SsgiQuality { UINT Rays; UINT Steps; };
    SsgiQuality SsgiQualityFor( int quality ) {
        switch ( quality ) {
        case 0: return { 1, 10 };
        case 2: return { 4, 16 };
        default: return { 2, 12 };
        }
    }

    struct SsgiRootConstants {
        UINT DepthIndex, NormalIndex, PrevColorIndex, InputIndex, HistoryIndex, OutputIndex;
        UINT FullW, FullH, HalfW, HalfH;
        float ProjA, ProjB, Radius, Thickness;
        UINT RayCount, StepCount, FrameIndex, Flags;
        float BlurStep;
        float Pad0;         // SsgiCB's packing: FogColor (a float3) starts the next 16-byte register
        FogConstants Fog;   // the lit passes' linear distance fog, which the trace takes back out
    };
    static_assert( sizeof( SsgiRootConstants ) == 28 * 4, "SsgiRootConstants must match SsgiCB in SSGI.hlsl" );
    static_assert( offsetof( SsgiRootConstants, Fog ) == 80, "SsgiCB FogColor sits at c5.x" );
}

bool D3D12GraphicsEngine::CreateSsgiResources( INT2 renderSize ) {
    m_SsgiResourcesReady = false;
    m_SsgiHistoryValid = false;
    const INT2 size( std::max( 1, ( renderSize.x + 1 ) / 2 ), std::max( 1, ( renderSize.y + 1 ) / 2 ) );
    if ( renderSize.x < 4 || renderSize.y < 4 ) return false;
    Rhi::Device* device = m_Rhi.Get();
    if ( !device ) return false;

    for ( UINT i = 0; i < SSGI_TEXTURE_COUNT; ++i ) {
        D3D12_RESOURCE_DESC dd = {};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = static_cast<UINT64>( size.x );
        dd.Height = static_cast<UINT>( size.y );
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.Format = kSsgiFormat;
        dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, kSsgiRestState[i], nullptr,
                m_SsgiTextures[i].ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
            Logging::Wrn( "D3D12: failed to create an SSGI texture ({}x{}).", size.x, size.y );
            return false;
        }
        m_SsgiTextures[i]->SetName( kSsgiNames[i] );

        if ( m_SsgiSrvSlots[i] == UINT_MAX ) m_SsgiSrvSlots[i] = AllocateSrvSlot();
        if ( m_SsgiUavSlots[i] == UINT_MAX ) m_SsgiUavSlots[i] = AllocateSrvSlot();
        if ( m_SsgiSrvSlots[i] == UINT_MAX || m_SsgiUavSlots[i] == UINT_MAX ) return false;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Format = kSsgiFormat;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView( m_SsgiTextures[i].Get(), &srv, GetSrvCpuHandle( m_SsgiSrvSlots[i] ) );

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = kSsgiFormat;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView( m_SsgiTextures[i].Get(), nullptr, &uav, GetSrvCpuHandle( m_SsgiUavSlots[i] ) );
    }

    m_SsgiSize = size;
    m_SsgiResourcesReady = true;
    return true;
}

bool D3D12GraphicsEngine::IsSsgiEnabled() const {
    return Engine::GAPI->GetRendererState().RendererSettings.SsgiSettings.Enabled
        && m_SsgiResourcesReady
        && m_Pipelines.Ssgi.TracePSO && m_Pipelines.Ssgi.TemporalPSO && m_Pipelines.Ssgi.BlurPSO
        && m_SsrPrevColor && m_SsrPrevColorSrvSlot != UINT_MAX
        && m_DepthBuffer && m_DepthSrvSlot != UINT_MAX
        && m_NormalBuffer && m_NormalSrvSlot != UINT_MAX
        && MotionGBufferActive() && GetMotionCbAddress() != 0;
}

void D3D12GraphicsEngine::UploadSsgiConstants() {
    if ( !m_ShadowCBMapped[m_FrameIndex] ) return;
    SsgiCBData cb = {};
    cb.Index = m_ActiveSsgiSrvSlot != UINT_MAX ? m_ActiveSsgiSrvSlot + 1 : 0u;   // 0 = off, so a zeroed CB reads as off
    cb.Intensity = Engine::GAPI->GetRendererState().RendererSettings.SsgiSettings.Intensity;
    cb.HalfResX = static_cast<float>( m_SsgiSize.x );
    cb.HalfResY = static_cast<float>( m_SsgiSize.y );
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    cb.ProjA = projM._33;
    cb.ProjB = projM._34;
    cb.Saturation = Engine::GAPI->GetRendererState().RendererSettings.GiLook.Saturation;
    cb.FogGlow = Engine::GAPI->GetRendererState().RendererSettings.GiLook.FogGlow;
    memcpy( m_ShadowCBMapped[m_FrameIndex] + kSsgiCbOffset, &cb, sizeof( cb ) );
}

void D3D12GraphicsEngine::RenderSSGI() {
    // Runs every world frame so the CB block is always current; GI off publishes the 0xFFFFFFFF sentinel.
    m_ActiveSsgiSrvSlot = UINT_MAX;
    ++m_SsgiFrame;

    if ( m_FrameOpen && m_CmdList && IsSsgiEnabled() ) {
        DX_ZONE( m_CmdList.Get(), "SSGI" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "SSGI" );

        const auto& settings = Engine::GAPI->GetRendererState().RendererSettings.SsgiSettings;
        const SsgiQuality quality = SsgiQualityFor( settings.Quality );
        const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();

        // Any skipped frame leaves the history describing an older camera
        const bool historyValid = m_SsgiHistoryValid && m_SsgiLastRenderedFrame + 1 == m_SsgiFrame;
        const bool sourceValid = m_SsrHistoryValid && m_MotionHistoryValid;
        const UINT writeHistory = SSGI_HISTORY0 + m_SsgiHistoryIndex;
        const UINT readHistory = SSGI_HISTORY0 + ( m_SsgiHistoryIndex ^ 1u );

        SsgiRootConstants rc = {};
        rc.DepthIndex = m_DepthSrvSlot;
        rc.NormalIndex = m_NormalSrvSlot;
        rc.PrevColorIndex = m_SsrPrevColorSrvSlot;
        rc.FullW = static_cast<UINT>( m_Resolution.x );
        rc.FullH = static_cast<UINT>( m_Resolution.y );
        rc.HalfW = static_cast<UINT>( m_SsgiSize.x );
        rc.HalfH = static_cast<UINT>( m_SsgiSize.y );
        rc.ProjA = projM._33;
        rc.ProjB = projM._34;
        rc.Radius = std::max( 0.5f, settings.Radius ) * 100.0f;
        rc.Thickness = 50.0f;
        rc.RayCount = quality.Rays;
        rc.StepCount = quality.Steps;
        rc.FrameIndex = m_SsgiFrame;
        // -GISTATICLIGHTS: bounce the static lights too (the old look), for A/B against the baked-light filter
        static const bool s_bounceStatic = GpuDebug::CommandLineHas( "-GISTATICLIGHTS" );
        rc.Flags = ( historyValid ? 1u : 0u ) | ( sourceValid ? 2u : 0u ) | ( s_bounceStatic ? 4u : 0u );
        rc.BlurStep = 1.0f;
        rc.Fog = MakeSceneFogConstants();   // pushed past any view distance while the height fog runs instead

        const UINT gx = ( static_cast<UINT>( m_SsgiSize.x ) + 7 ) / 8;
        const UINT gy = ( static_cast<UINT>( m_SsgiSize.y ) + 7 ) / 8;

        // The prepass depth and normals become shader-readable; the normals go back to RENDER_TARGET at the end.
        TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
        m_CmdList->TransitionBarrier( m_NormalBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );

        m_CmdList->SetComputeRootSignature( m_Pipelines.Ssgi.RootSig.Get() );
        m_CmdList->SetComputeRootConstantBufferView( 0, GetMotionCbAddress() );

        // Trace -> TRACE
        rc.OutputIndex = m_SsgiUavSlots[SSGI_TRACE];
        m_CmdList->SetPipelineState( m_Pipelines.Ssgi.TracePSO.Get() );
        m_CmdList->SetComputeRoot32BitConstants( 1, sizeof( rc ) / 4, &rc, 0 );
        m_CmdList->Dispatch( gx, gy, 1 );

        // Temporal: TRACE + previous history -> this frame's history
        m_CmdList->TransitionBarriers( {
            { m_SsgiTextures[SSGI_TRACE].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { m_SsgiTextures[writeHistory].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
        } );
        rc.InputIndex = m_SsgiSrvSlots[SSGI_TRACE];
        rc.HistoryIndex = m_SsgiSrvSlots[readHistory];
        rc.OutputIndex = m_SsgiUavSlots[writeHistory];
        m_CmdList->SetPipelineState( m_Pipelines.Ssgi.TemporalPSO.Get() );
        m_CmdList->SetComputeRoot32BitConstants( 1, sizeof( rc ) / 4, &rc, 0 );
        m_CmdList->Dispatch( gx, gy, 1 );

        // Blur: this frame's history -> OUTPUT
        m_CmdList->TransitionBarriers( {
            { m_SsgiTextures[writeHistory].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { m_SsgiTextures[SSGI_OUTPUT].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { m_SsgiTextures[SSGI_TRACE].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
        } );
        rc.InputIndex = m_SsgiSrvSlots[writeHistory];
        rc.OutputIndex = m_SsgiUavSlots[SSGI_OUTPUT];
        m_CmdList->SetPipelineState( m_Pipelines.Ssgi.BlurPSO.Get() );
        m_CmdList->SetComputeRoot32BitConstants( 1, sizeof( rc ) / 4, &rc, 0 );
        m_CmdList->Dispatch( gx, gy, 1 );

        m_CmdList->TransitionBarriers( {
            { m_SsgiTextures[SSGI_OUTPUT].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
            { m_NormalBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET },
        } );

        m_SsgiHistoryIndex ^= 1u;
        m_SsgiHistoryValid = true;
        m_SsgiLastRenderedFrame = m_SsgiFrame;
        m_ActiveSsgiSrvSlot = m_SsgiSrvSlots[SSGI_OUTPUT];
    }

    UploadSsgiConstants();
}
