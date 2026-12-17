// D3D12/Vulkan footprint map and actor-weather probes; see D3D12SnowTracks.h.
#include "../pch.h"
#include "D3D12SnowTracks.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../GothicGraphicsState.h"
#include "../SnowTracks.h"

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

namespace {
    constexpr UINT kThreads = SnowTrackMap::kThreads;
    constexpr UINT kProbeThreads = SnowTrackMap::kProbeThreads;
    constexpr UINT kStampTexels = SnowTrackMap::kStampTexels;
    const UINT kItemBytes = SnowTrackMap::kItemFloat4s * 4 * sizeof( float );
    constexpr UINT kProbeBytes = static_cast<UINT>( SnowTracks::kMaxProbes ) * sizeof( float );

    bool Skipped( const char* why ) {
        static const char* last = nullptr;
        if ( last != why ) { last = why; Logging::Wrn( "D3D12 snow tracks skipped: {}", why ); }
        return false;
    }
}


D3D12SnowTracks::ShadeConstants D3D12SnowTracks::Shading() const {
    ShadeConstants c;
    if ( !m_HaveMap || !m_Plan.Cleared() || !m_MapInSrvState ) return c;
    c.index = m_SlotMapSrv;
    c.fill = m_Plan.ShadeFill();
    c.originTexel[0] = m_Plan.OriginX();
    c.originTexel[1] = m_Plan.OriginZ();
    return c;
}


void D3D12SnowTracks::ReleaseMap() {
    if ( m_Map ) m_E->QueueResourceForRelease( std::move( m_Map ) );
    m_Map.Reset();
    m_HaveMap = false;
    m_MapInSrvState = false;
    m_Plan.OnMapReleased();
}


void D3D12SnowTracks::ReleaseProbes() {
    if ( m_Exposure ) m_E->QueueResourceForRelease( std::move( m_Exposure ) );
    m_Exposure.Reset();
    for ( uint32_t i = 0; i < kMaxFrames; ++i ) {
        if ( m_Readback[i] ) m_E->QueueResourceForRelease( std::move( m_Readback[i] ) );
        m_Readback[i].Reset();
        m_ReadbackMapped[i] = nullptr;
        m_ProbeKeys[i].clear();
    }
    m_HaveProbes = false;
    m_ExposureInCopySource = false;
}


void D3D12SnowTracks::Release() {
    ReleaseMap();
    ReleaseProbes();
    for ( uint32_t i = 0; i < kMaxFrames; ++i ) {
        if ( m_Upload[i] ) m_E->QueueResourceForRelease( std::move( m_Upload[i] ) );   // unmapped with the resource
        m_Upload[i].Reset();
        m_UploadMapped[i] = nullptr;
    }
    m_HaveUploads = false;
    // Slots stay allocated (bounded, reused when the settings come back); descriptors are rewritten on creation
}


bool D3D12SnowTracks::CreateUploads() {
    static_assert( D3D12GraphicsEngine::kBackBufferMax <= kMaxFrames, "an upload buffer per frame in flight" );
    if ( m_HaveUploads ) return true;
    if ( !m_SlotsAllocated ) {
        auto alloc = [&]( uint32_t& s ) { s = m_E->AllocateSrvSlot(); return s != UINT_MAX; };
        bool ok = alloc( m_SlotMapUav ) && alloc( m_SlotMapSrv ) && alloc( m_SlotExposure );
        for ( uint32_t i = 0; ok && i < kMaxFrames; ++i ) ok = alloc( m_SlotUpload[i] );
        if ( !ok ) {
            Logging::Wrn( "D3D12: no descriptor slots left for the snow tracks." );
            return false;
        }
        m_SlotsAllocated = true;   // never freed: 7 slots
    }
    Rhi::Device* device = m_E->m_Rhi.Get();
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kItemBytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for ( uint32_t i = 0; i < kMaxFrames; ++i ) {
        void* mapped = nullptr;
        D3D12_RANGE noRead = { 0, 0 };
        if ( FAILED( m_E->CreateGpuReadRing( bd, m_Upload[i], GpuRing::Constants ) ) || FAILED( m_Upload[i]->Map( 0, &noRead, &mapped ) ) ) {
            Logging::Wrn( "D3D12: failed to create the snow track upload buffers." );
            for ( uint32_t k = 0; k <= i; ++k ) {
                if ( m_Upload[k] ) m_E->QueueResourceForRelease( std::move( m_Upload[k] ) );
                m_Upload[k].Reset();
                m_UploadMapped[k] = nullptr;
            }
            return false;
        }
        m_Upload[i]->SetName( L"SnowTrackItems" );
        m_UploadMapped[i] = static_cast<float*>( mapped );
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format = DXGI_FORMAT_UNKNOWN;
        s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Buffer.NumElements = SnowTrackMap::kItemFloat4s;
        s.Buffer.StructureByteStride = 4 * sizeof( float );
        device->CreateShaderResourceView( m_Upload[i].Get(), &s, m_E->GetSrvCpuHandle( m_SlotUpload[i] ) );
    }
    m_HaveUploads = true;
    return true;
}


bool D3D12SnowTracks::CreateMap() {
    ReleaseMap();
    Rhi::Device* device = m_E->m_Rhi.Get();
    // R32_UINT: typed UAV loads of it are always supported (D3D12 and Vulkan r32ui), unlike R16G16_FLOAT, and the
    // stamp pass has to read what is there to keep the deeper print
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = kSize;
    td.Height = kSize;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
        m_Map.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the footprint map." );
        m_Map.Reset();
        return false;
    }
    m_Map->SetName( L"SnowFootprintMap" );
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.Format = DXGI_FORMAT_R32_UINT;
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView( m_Map.Get(), nullptr, &u, m_E->GetSrvCpuHandle( m_SlotMapUav ) );
    D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
    s.Format = DXGI_FORMAT_R32_UINT;
    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView( m_Map.Get(), &s, m_E->GetSrvCpuHandle( m_SlotMapSrv ) );
    m_HaveMap = true;
    m_MapInSrvState = false;
    m_Plan.OnMapCreated();   // fresh texture holds garbage
    Logging::Inf( "D3D12: footprint map {}x{} texels of {} world units ({} MiB).", kSize, kSize, kTexel, kSize * kSize * 4 / ( 1024 * 1024 ) );
    return true;
}


bool D3D12SnowTracks::CreateProbeResources() {
    ReleaseProbes();
    Rhi::Device* device = m_E->m_Rhi.Get();
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kProbeBytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for ( uint32_t i = 0; i < kMaxFrames; ++i ) {
        void* mapped = nullptr;
        if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_READBACK, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, m_Readback[i].ReleaseAndGetAddressOf() ) )
            || FAILED( m_Readback[i]->Map( 0, nullptr, &mapped ) ) ) {
            Logging::Wrn( "D3D12: failed to create the actor probe readback buffers." );
            ReleaseProbes();
            return false;
        }
        m_Readback[i]->SetName( L"SnowActorProbeReadback" );
        m_ReadbackMapped[i] = static_cast<const float*>( mapped );
    }
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, m_Exposure.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: failed to create the actor probe buffer." );
        ReleaseProbes();
        return false;
    }
    m_Exposure->SetName( L"SnowActorProbes" );
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.Format = DXGI_FORMAT_UNKNOWN;
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = static_cast<UINT>( SnowTracks::kMaxProbes );
    u.Buffer.StructureByteStride = sizeof( float );
    device->CreateUnorderedAccessView( m_Exposure.Get(), nullptr, &u, m_E->GetSrvCpuHandle( m_SlotExposure ) );
    m_ExposureInCopySource = false;
    m_HaveProbes = true;
    return true;
}


void D3D12SnowTracks::ConsumeProbes( uint32_t frame ) {
    // This slot's frame finished on the GPU before the slot was reopened, so its copy has landed
    SnowTrackMap::ReportProbes( m_ProbeKeys[frame], m_ReadbackMapped[frame] );
}


void D3D12SnowTracks::Record( const GothicRendererSettings& settings ) {
    if ( !m_E->m_FrameOpen ) return;
    const uint32_t frame = m_E->m_FrameIndex % kMaxFrames;
    if ( m_HaveProbes ) ConsumeProbes( frame );

    const auto& pp = m_E->m_Pipelines.SnowTracks;
    if ( !pp.ClearRect.PSO || !pp.Stamp.PSO || !pp.Rebase.PSO || !pp.Probe.PSO ) {
        if ( m_HaveMap || m_HaveProbes ) Release();
        Skipped( "compute pipelines missing (see SnowTracks.hlsl errors above)" );
        return;
    }
    RecordPrints( settings, frame );

    if ( !settings.ActorSnow ) {
        if ( m_HaveProbes ) ReleaseProbes();
        m_ProbesFailed = false;
        return;
    }
    RecordProbes( frame );
}


void D3D12SnowTracks::RecordPrints( const GothicRendererSettings& settings, uint32_t frame ) {
    switch ( m_Plan.Decide( settings, m_HaveMap, m_MapFailed ) ) {
    case SnowTrackMap::Action::None:
        if ( !settings.GroundSnow || !settings.SnowFootprints ) m_MapFailed = false;
        return;
    case SnowTrackMap::Action::Release:
        ReleaseMap();
        if ( !settings.GroundSnow || !settings.SnowFootprints ) m_MapFailed = false;
        return;
    case SnowTrackMap::Action::Create:
        m_MapFailed = !CreateUploads() || !CreateMap();
        if ( m_MapFailed ) { Skipped( "resource creation failed" ); return; }
        break;
    case SnowTrackMap::Action::Update:
        break;
    }

    SnowTrackMap::Plan plan;
    if ( !m_Plan.PlanFrame( plan, m_UploadMapped[frame] ) ) return;   // nothing changes on the map (or no camera)

    const auto& pp = m_E->m_Pipelines.SnowTracks;
    DX_ZONE( m_E->m_CmdList.Get(), "Snow footprints" );
    D3D12CmdList& cmd = m_E->m_CmdList;
    const D3D12_RESOURCE_STATES srvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if ( m_MapInSrvState ) {
        cmd->TransitionBarriers( { { m_Map.Get(), srvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } } );
        m_MapInSrvState = false;
    }
    auto run = [&]( const D3D12PipelineState::ComputePipeline& pipe, const Consts& c, UINT gx, UINT gy, UINT gz ) {
        cmd->SetPipelineState( pipe.PSO.Get() );
        cmd->SetComputeRootSignature( pipe.RootSig.Get() );
        cmd->SetComputeRoot32BitConstants( 0, sizeof( Consts ) / 4, &c, 0 );
        cmd->Dispatch( gx, gy, gz );
    };
    Consts c = {};
    c.map = m_SlotMapUav;
    c.origin[0] = plan.origin[0];
    c.origin[1] = plan.origin[1];
    bool wrote = false;
    for ( uint32_t i = 0; i < plan.clearCount; ++i ) {
        const SnowTrackMap::Rect& r = plan.clears[i];
        c.rect0[0] = r.x0; c.rect0[1] = r.z0;
        c.rectSize[0] = r.w; c.rectSize[1] = r.h;
        if ( wrote ) cmd->UAVBarriers( { m_Map.Get() } );
        run( pp.ClearRect, c, ( static_cast<UINT>( r.w ) + kThreads - 1 ) / kThreads, ( static_cast<UINT>( r.h ) + kThreads - 1 ) / kThreads, 1 );
        wrote = true;
    }
    if ( plan.rebase > 0.0f ) {
        c.rebase = plan.rebase;
        if ( wrote ) cmd->UAVBarriers( { m_Map.Get() } );
        run( pp.Rebase, c, kSize / kThreads, kSize / kThreads, 1 );
        wrote = true;
    }
    if ( plan.stampCount > 0 ) {
        c.items = m_SlotUpload[frame];
        c.count = plan.stampCount;
        c.first = 0;
        c.fill = plan.fill;
        if ( wrote ) cmd->UAVBarriers( { m_Map.Get() } );
        // Prints of one frame do not overlap in practice (two feet, different characters); where they do, one wins
        run( pp.Stamp, c, kStampTexels / kThreads, kStampTexels / kThreads, plan.stampCount );
    }
    cmd->TransitionBarriers( { { m_Map.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srvState } } );
    m_MapInSrvState = true;
}


void D3D12SnowTracks::RecordProbes( uint32_t frame ) {
    const std::vector<SnowTracks::Probe>& probes = SnowTracks::Probes();
    D3D12GraphicsEngine& e = *m_E;
    // The rain map this frame rendered (B2 order: the lit passes ran after FinishShadowPasses); none: keep the old answers
    if ( probes.empty() || !e.m_RainShadowResourcesReady || !e.m_RainShadowViewProjValid || e.m_RainShadowSrvSlot == UINT_MAX
        || !e.m_RainShadowInReadState )
        return;
    if ( m_ProbesFailed ) return;
    if ( !m_HaveProbes ) {
        m_ProbesFailed = !CreateUploads() || !CreateProbeResources();
        if ( m_ProbesFailed ) { Skipped( "probe resource creation failed" ); return; }
    }
    if ( !m_UploadMapped[frame] || !m_ReadbackMapped[frame] ) return;

    const UINT first = SnowTrackMap::kProbeFirst;
    const UINT count = SnowTrackMap::PackProbes( m_UploadMapped[frame], m_ProbeKeys[frame] );

    DX_ZONE( e.m_CmdList.Get(), "Snow actor probes" );
    D3D12CmdList& cmd = e.m_CmdList;
    if ( m_ExposureInCopySource ) {
        cmd->TransitionBarriers( { { m_Exposure.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } } );
        m_ExposureInCopySource = false;
    }
    Consts c = {};
    c.items = m_SlotUpload[frame];
    c.first = first;
    c.count = count;
    c.rain = e.m_RainShadowSrvSlot;
    c.out = m_SlotExposure;
    static_assert( sizeof( c.rainViewProj ) == sizeof( DirectX::XMFLOAT4X4 ), "the rain camera, as ShadowCB's RainViewProj" );
    memcpy( c.rainViewProj, &e.m_RainShadowViewProj, sizeof( c.rainViewProj ) );
    const auto& pipe = e.m_Pipelines.SnowTracks.Probe;
    cmd->SetPipelineState( pipe.PSO.Get() );
    cmd->SetComputeRootSignature( pipe.RootSig.Get() );
    cmd->SetComputeRoot32BitConstants( 0, sizeof( Consts ) / 4, &c, 0 );
    cmd->Dispatch( ( count + kProbeThreads - 1 ) / kProbeThreads, 1, 1 );
    cmd->TransitionBarriers( { { m_Exposure.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE } } );
    m_ExposureInCopySource = true;
    cmd->CopyBufferRegion( m_Readback[frame].Get(), 0, m_Exposure.Get(), 0, count * sizeof( float ) );
}
