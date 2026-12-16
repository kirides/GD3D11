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
    constexpr UINT kThreads = 8;                // == SnowTracks.hlsl's [numthreads(8,8,1)] (CSClearRect, CSStamp, CSRebase)
    constexpr UINT kProbeThreads = 64;          // == CSProbe's [numthreads(64,1,1)]
    constexpr UINT kStampTexels = 64;           // CSStamp's window per print: 1.6 m, a 95 cm deep-snow sole and its rim at any heading
    constexpr UINT kStampFloat4s = 3;   // SnowTracks.hlsl CSStamp: position, heading/size, shape/depth
    constexpr UINT kItemFloat4s = static_cast<UINT>( SnowTracks::kMaxStamps ) * kStampFloat4s + static_cast<UINT>( SnowTracks::kMaxProbes );
    constexpr UINT kItemBytes = kItemFloat4s * 4 * sizeof( float );
    constexpr UINT kProbeBytes = static_cast<UINT>( SnowTracks::kMaxProbes ) * sizeof( float );
    constexpr double kRebaseStep = 2.0;         // fill clock units moved into the base per rebase pass
    constexpr uint32_t kReleaseIdleFrames = 1800;   // ~30 s at 60 fps without any snow: give the 16 MiB back

    bool Skipped( const char* why ) {
        static const char* last = nullptr;
        if ( last != why ) { last = why; Logging::Wrn( "D3D12 snow tracks skipped: {}", why ); }
        return false;
    }
}


D3D12SnowTracks::ShadeConstants D3D12SnowTracks::Shading() const {
    ShadeConstants c;
    if ( !m_HaveMap || !m_MapCleared || !m_MapInSrvState ) return c;
    c.index = m_SlotMapSrv;
    c.fill = m_ShadeFill;
    c.originTexel[0] = m_Origin[0];
    c.originTexel[1] = m_Origin[1];
    return c;
}


void D3D12SnowTracks::ReleaseMap() {
    if ( m_Map ) m_E->QueueResourceForRelease( std::move( m_Map ) );
    m_Map.Reset();
    m_HaveMap = false;
    m_MapInSrvState = false;
    m_MapCleared = false;
    m_IdleFrames = 0;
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
        s.Buffer.NumElements = kItemFloat4s;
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
    m_MapCleared = false;   // fresh texture holds garbage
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
    std::vector<uint64_t>& keys = m_ProbeKeys[frame];
    const float* values = m_ReadbackMapped[frame];
    if ( values ) {
        for ( size_t i = 0; i < keys.size() && i < SnowTracks::kMaxProbes; ++i ) SnowTracks::ReportExposure( keys[i], values[i] );
    }
    keys.clear();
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
    if ( !settings.GroundSnow || !settings.SnowFootprints ) {
        if ( m_HaveMap ) ReleaseMap();
        m_MapFailed = false;
        return;
    }
    const bool active = SnowTracks::FootprintsActive();
    if ( !m_HaveMap ) {
        if ( !active || m_MapFailed ) return;   // created on the first frame with snow on the ground
        m_MapFailed = !CreateUploads() || !CreateMap();
        if ( m_MapFailed ) { Skipped( "resource creation failed" ); return; }
    } else if ( !active && Engine::GAPI->GetSnowCover() <= 0.0f ) {
        if ( ++m_IdleFrames > kReleaseIdleFrames ) { ReleaseMap(); return; }
    } else {
        m_IdleFrames = 0;
    }

    const auto& pp = m_E->m_Pipelines.SnowTracks;
    const DirectX::XMFLOAT3 camera = Engine::GAPI->GetCameraPosition();
    if ( !std::isfinite( camera.x ) || !std::isfinite( camera.z ) ) { Skipped( "camera position is not finite" ); return; }
    const int32_t origin[2] = {
        static_cast<int32_t>( std::floor( camera.x / kTexel ) ) - kSize / 2,
        static_cast<int32_t>( std::floor( camera.z / kTexel ) ) - kSize / 2 };
    const double fillClock = SnowTracks::FillClock();
    bool fullClear = !m_MapCleared;
    if ( SnowTracks::Generation() != m_Generation ) {   // another world, or the vobs were reset
        m_Generation = SnowTracks::Generation();
        fullClear = true;
    }
    if ( std::abs( origin[0] - m_Origin[0] ) >= kSize || std::abs( origin[1] - m_Origin[1] ) >= kSize ) fullClear = true;   // teleport
    const int32_t dx = fullClear ? 0 : origin[0] - m_Origin[0];
    const int32_t dz = fullClear ? 0 : origin[1] - m_Origin[1];
    if ( fullClear ) m_FillBase = fillClock;   // nothing stored is relative to the old base any more
    double rebase = 0.0;
    if ( fillClock - m_FillBase >= kRebaseStep ) rebase = std::floor( ( fillClock - m_FillBase ) / kRebaseStep ) * kRebaseStep;
    const std::vector<SnowTracks::Stamp>& stamps = SnowTracks::Stamps();

    if ( !fullClear && dx == 0 && dz == 0 && rebase == 0.0 && stamps.empty() ) {   // nothing changes on the map
        m_ShadeFill = static_cast<float>( fillClock - m_FillBase );
        return;
    }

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
    c.origin[0] = origin[0];
    c.origin[1] = origin[1];
    bool wrote = false;
    auto clearRect = [&]( int32_t x0, int32_t z0, int32_t w, int32_t h ) {
        if ( w <= 0 || h <= 0 ) return;
        c.rect0[0] = x0; c.rect0[1] = z0;
        c.rectSize[0] = w; c.rectSize[1] = h;
        if ( wrote ) cmd->UAVBarriers( { m_Map.Get() } );
        run( pp.ClearRect, c, ( static_cast<UINT>( w ) + kThreads - 1 ) / kThreads, ( static_cast<UINT>( h ) + kThreads - 1 ) / kThreads, 1 );
        wrote = true;
    };
    if ( fullClear ) {
        clearRect( origin[0], origin[1], kSize, kSize );
        m_MapCleared = true;
    } else {
        // The columns and rows that came into the window hold prints from the other side of it (toroidal addressing)
        if ( dx > 0 ) clearRect( m_Origin[0] + kSize, origin[1], dx, kSize );
        else if ( dx < 0 ) clearRect( origin[0], origin[1], -dx, kSize );
        if ( dz > 0 ) clearRect( origin[0], m_Origin[1] + kSize, kSize, dz );
        else if ( dz < 0 ) clearRect( origin[0], origin[1], kSize, -dz );
    }
    if ( rebase > 0.0 ) {
        c.rebase = static_cast<float>( rebase );
        if ( wrote ) cmd->UAVBarriers( { m_Map.Get() } );
        run( pp.Rebase, c, kSize / kThreads, kSize / kThreads, 1 );
        wrote = true;
        m_FillBase += rebase;
    }
    m_Origin[0] = origin[0];
    m_Origin[1] = origin[1];
    m_ShadeFill = static_cast<float>( fillClock - m_FillBase );

    if ( !stamps.empty() && m_UploadMapped[frame] ) {
        float* out = m_UploadMapped[frame];
        UINT count = 0;
        for ( const SnowTracks::Stamp& s : stamps ) {
            if ( count >= SnowTracks::kMaxStamps ) break;
            float* d = out + count * kStampFloat4s * 4;
            d[0] = s.x; d[1] = s.z; d[2] = s.floorY; d[3] = s.side;
            d[4] = s.dirX; d[5] = s.dirZ; d[6] = s.length; d[7] = s.width;
            d[8] = static_cast<float>( static_cast<uint32_t>( s.shape ) ); d[9] = s.depth; d[10] = 0.0f; d[11] = 0.0f;
            ++count;
        }
        c.items = m_SlotUpload[frame];
        c.count = count;
        c.first = 0;
        c.fill = m_ShadeFill;
        if ( wrote ) cmd->UAVBarriers( { m_Map.Get() } );
        // Prints of one frame do not overlap in practice (two feet, different characters); where they do, one wins
        run( pp.Stamp, c, kStampTexels / kThreads, kStampTexels / kThreads, count );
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

    const UINT first = static_cast<UINT>( SnowTracks::kMaxStamps ) * kStampFloat4s;
    float* out = m_UploadMapped[frame] + first * 4;
    UINT count = 0;
    std::vector<uint64_t>& keys = m_ProbeKeys[frame];
    keys.clear();
    for ( const SnowTracks::Probe& p : probes ) {
        if ( count >= SnowTracks::kMaxProbes ) break;
        out[count * 4 + 0] = p.x; out[count * 4 + 1] = p.y; out[count * 4 + 2] = p.z; out[count * 4 + 3] = p.radius;
        keys.push_back( p.key );
        ++count;
    }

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
