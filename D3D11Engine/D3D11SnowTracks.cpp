// D3D11 footprint map and actor-weather probes; see D3D11SnowTracks.h.
#include "pch.h"
#include "D3D11SnowTracks.h"
#include "D3D11GraphicsEngine.h"
#include "D3D11CShader.h"
#include "D3D11ShaderManager.h"
#include "D3D11_Helpers.h"
#include "GothicGraphicsState.h"
#include "SnowTracks.h"

using Microsoft::WRL::ComPtr;

namespace {
    // == CS_SnowTracks.hlsl SnowTracksCB
    struct alignas( 16 ) TracksCB {
        int32_t rect0[2];
        int32_t rectSize[2];
        int32_t origin[2];
        uint32_t count;
        uint32_t first;
        float fill;
        float rebase;
        float pad[2];
        DirectX::XMFLOAT4X4 rainViewProj;
    };
    static_assert( sizeof( TracksCB ) == 112, "CS_SnowTracks.hlsl SnowTracksCB" );

    bool Skipped( const char* why ) {
        static const char* last = nullptr;
        if ( last != why ) { last = why; Logging::Wrn( "D3D11 snow tracks skipped: {}", why ); }
        return false;
    }
}

void D3D11SnowTracks::ReleaseMap() {
    m_Map.Reset();
    m_MapUav.Reset();
    m_MapSrv.Reset();
    m_Plan.OnMapReleased();
}

void D3D11SnowTracks::ReleaseProbes() {
    m_Exposure.Reset();
    m_ExposureUav.Reset();
    for ( uint32_t i = 0; i < kReadbackFrames; ++i ) {
        m_Readback[i].Reset();
        m_ProbeKeys[i].clear();
    }
}

void D3D11SnowTracks::Release() {
    ReleaseMap();
    ReleaseProbes();
    m_ItemBuffer.Reset();
    m_ItemSrv.Reset();
}

bool D3D11SnowTracks::CreateItems( ID3D11Device* device ) {
    if ( m_ItemBuffer ) return true;
    m_Items.assign( SnowTrackMap::kItemFloat4s * 4, 0.0f );
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = SnowTrackMap::kItemFloat4s * 4 * sizeof( float );
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4 * sizeof( float );
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = SnowTrackMap::kItemFloat4s;
    if ( FAILED( device->CreateBuffer( &bd, nullptr, m_ItemBuffer.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateShaderResourceView( m_ItemBuffer.Get(), &sd, m_ItemSrv.ReleaseAndGetAddressOf() ) ) ) {
        m_ItemBuffer.Reset();
        m_ItemSrv.Reset();
        return false;
    }
    SetDebugName( m_ItemBuffer.Get(), "SnowTrackItems" );
    return true;
}

bool D3D11SnowTracks::CreateMap( ID3D11Device* device ) {
    ReleaseMap();
    // R32_UINT: typed UAV loads of it are always supported (the stamp pass keeps the deeper print), as on D3D12
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = SnowTrackMap::kSize;
    td.Height = SnowTrackMap::kSize;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if ( FAILED( device->CreateTexture2D( &td, nullptr, m_Map.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateUnorderedAccessView( m_Map.Get(), nullptr, m_MapUav.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateShaderResourceView( m_Map.Get(), nullptr, m_MapSrv.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D11: failed to create the footprint map." );
        ReleaseMap();
        return false;
    }
    SetDebugName( m_Map.Get(), "SnowFootprintMap" );
    m_Plan.OnMapCreated();   // fresh texture holds garbage
    Logging::Inf( "D3D11: footprint map {}x{} texels of {} world units ({} MiB).", SnowTrackMap::kSize, SnowTrackMap::kSize,
                  SnowTrackMap::kTexel, SnowTrackMap::kSize * SnowTrackMap::kSize * 4 / ( 1024 * 1024 ) );
    return true;
}

bool D3D11SnowTracks::CreateProbes( ID3D11Device* device ) {
    ReleaseProbes();
    const UINT bytes = static_cast<UINT>( SnowTracks::kMaxProbes ) * sizeof( float );
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = bytes;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof( float );
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = static_cast<UINT>( SnowTracks::kMaxProbes );
    bool ok = SUCCEEDED( device->CreateBuffer( &bd, nullptr, m_Exposure.ReleaseAndGetAddressOf() ) )
        && SUCCEEDED( device->CreateUnorderedAccessView( m_Exposure.Get(), &ud, m_ExposureUav.ReleaseAndGetAddressOf() ) );
    D3D11_BUFFER_DESC rd = {};
    rd.ByteWidth = bytes;
    rd.Usage = D3D11_USAGE_STAGING;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for ( uint32_t i = 0; ok && i < kReadbackFrames; ++i ) ok = SUCCEEDED( device->CreateBuffer( &rd, nullptr, m_Readback[i].ReleaseAndGetAddressOf() ) );
    if ( !ok ) {
        Logging::Wrn( "D3D11: failed to create the actor probe buffers." );
        ReleaseProbes();
        return false;
    }
    SetDebugName( m_Exposure.Get(), "SnowActorProbes" );
    return true;
}

bool D3D11SnowTracks::UploadItems( ID3D11DeviceContext* ctx ) {
    D3D11_MAPPED_SUBRESOURCE m;
    if ( FAILED( ctx->Map( m_ItemBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m ) ) ) return false;
    memcpy( m.pData, m_Items.data(), m_Items.size() * sizeof( float ) );
    ctx->Unmap( m_ItemBuffer.Get(), 0 );
    return true;
}

D3D11SnowTracks::ShadeConstants D3D11SnowTracks::Shading() const {
    ShadeConstants c;
    if ( !m_MapSrv || !m_Plan.Cleared() ) return c;
    c.srv = m_MapSrv.Get();
    c.fill = m_Plan.ShadeFill();
    c.originTexel[0] = m_Plan.OriginX();
    c.originTexel[1] = m_Plan.OriginZ();
    return c;
}

void D3D11SnowTracks::Run( D3D11GraphicsEngine& engine, const GothicRendererSettings& settings, ID3D11ShaderResourceView* rainSrv,
                           const DirectX::XMFLOAT4X4& rainViewProj ) {
    auto& sm = engine.GetShaderManager();
    if ( FeatureLevel10Compatibility || !sm.GetCShader( CShaderID::CS_SnowClear ) || !sm.GetCShader( CShaderID::CS_SnowRebase )
        || !sm.GetCShader( CShaderID::CS_SnowStamp ) || !sm.GetCShader( CShaderID::CS_SnowProbe ) ) {
        if ( m_Map || m_Exposure ) Release();
        if ( !FeatureLevel10Compatibility ) Skipped( "compute shaders missing (see CS_SnowTracks.hlsl errors above)" );
        return;
    }
    RunPrints( engine, settings );
    if ( !settings.ActorSnow ) {
        if ( m_Exposure ) ReleaseProbes();
        m_ProbesFailed = false;
    } else {
        RunProbes( engine, rainSrv, rainViewProj );
    }

    ID3D11DeviceContext* ctx = engine.GetContext().Get();
    ID3D11UnorderedAccessView* nullUavs[2] = {};
    ID3D11ShaderResourceView* nullSrvs[2] = {};
    ctx->CSSetUnorderedAccessViews( 0, 2, nullUavs, nullptr );
    ctx->CSSetShaderResources( 0, 2, nullSrvs );
    ctx->CSSetShader( nullptr, nullptr, 0 );
}

void D3D11SnowTracks::RunPrints( D3D11GraphicsEngine& engine, const GothicRendererSettings& settings ) {
    ID3D11Device* device = engine.GetDevice().Get();
    switch ( m_Plan.Decide( settings, m_Map != nullptr, m_MapFailed ) ) {
    case SnowTrackMap::Action::None:
        if ( !settings.GroundSnow || !settings.SnowFootprints ) m_MapFailed = false;
        return;
    case SnowTrackMap::Action::Release:
        ReleaseMap();
        if ( !settings.GroundSnow || !settings.SnowFootprints ) m_MapFailed = false;
        return;
    case SnowTrackMap::Action::Create:
        m_MapFailed = !CreateItems( device ) || !CreateMap( device );
        if ( m_MapFailed ) { Skipped( "resource creation failed" ); return; }
        break;
    case SnowTrackMap::Action::Update:
        break;
    }

    SnowTrackMap::Plan plan;
    if ( !m_Plan.PlanFrame( plan, m_Items.data() ) ) return;   // nothing changes on the map (or no camera)

    auto _scope = engine.RecordGraphicsEvent( GE_NAME( "Snow footprints" ) );
    ID3D11DeviceContext* ctx = engine.GetContext().Get();
    auto& sm = engine.GetShaderManager();
    ID3D11UnorderedAccessView* uavs[1] = { m_MapUav.Get() };
    ctx->CSSetUnorderedAccessViews( 0, 1, uavs, nullptr );
    TracksCB c = {};
    c.origin[0] = plan.origin[0];
    c.origin[1] = plan.origin[1];
    auto run = [&]( CShaderID id, UINT gx, UINT gy, UINT gz ) {
        auto& cs = sm.GetCShader( id );
        cs->Apply();
        cs->UpdateBuffer( "SnowTracksCB", &c, sizeof( c ) );
        ctx->Dispatch( gx, gy, gz );   // D3D11 orders UAV writes between dispatches
    };
    constexpr UINT t = SnowTrackMap::kThreads;
    for ( uint32_t i = 0; i < plan.clearCount; ++i ) {
        const SnowTrackMap::Rect& r = plan.clears[i];
        c.rect0[0] = r.x0; c.rect0[1] = r.z0;
        c.rectSize[0] = r.w; c.rectSize[1] = r.h;
        run( CShaderID::CS_SnowClear, ( static_cast<UINT>( r.w ) + t - 1 ) / t, ( static_cast<UINT>( r.h ) + t - 1 ) / t, 1 );
    }
    if ( plan.rebase > 0.0f ) {
        c.rebase = plan.rebase;
        run( CShaderID::CS_SnowRebase, SnowTrackMap::kSize / t, SnowTrackMap::kSize / t, 1 );
    }
    if ( plan.stampCount > 0 && UploadItems( ctx ) ) {
        ID3D11ShaderResourceView* srvs[1] = { m_ItemSrv.Get() };
        ctx->CSSetShaderResources( 0, 1, srvs );
        c.count = plan.stampCount;
        c.first = 0;
        c.fill = plan.fill;
        // Prints of one frame do not overlap in practice (two feet, different characters); where they do, one wins
        run( CShaderID::CS_SnowStamp, SnowTrackMap::kStampTexels / t, SnowTrackMap::kStampTexels / t, plan.stampCount );
    }
    ID3D11UnorderedAccessView* nullUav[1] = {};
    ctx->CSSetUnorderedAccessViews( 0, 1, nullUav, nullptr );
}

void D3D11SnowTracks::RunProbes( D3D11GraphicsEngine& engine, ID3D11ShaderResourceView* rainSrv, const DirectX::XMFLOAT4X4& rainViewProj ) {
    ID3D11DeviceContext* ctx = engine.GetContext().Get();
    ID3D11Device* device = engine.GetDevice().Get();
    if ( m_ProbesFailed ) return;
    if ( !m_Exposure ) {
        m_ProbesFailed = !CreateItems( device ) || !CreateProbes( device );
        if ( m_ProbesFailed ) { Skipped( "probe resource creation failed" ); return; }
    }
    // The oldest copy: kReadbackFrames frames old, done on the GPU by now in practice; never wait for it
    const uint32_t slot = m_ReadbackNext;
    if ( !m_ProbeKeys[slot].empty() ) {
        D3D11_MAPPED_SUBRESOURCE m;
        const HRESULT hr = ctx->Map( m_Readback[slot].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m );
        if ( hr == DXGI_ERROR_WAS_STILL_DRAWING ) return;   // keep the slot; try again next frame
        if ( SUCCEEDED( hr ) ) {
            SnowTrackMap::ReportProbes( m_ProbeKeys[slot], static_cast<const float*>( m.pData ) );
            ctx->Unmap( m_Readback[slot].Get(), 0 );
        } else {
            m_ProbeKeys[slot].clear();
        }
    }
    // The rain map this frame drew; none: keep the old answers
    if ( SnowTracks::Probes().empty() || !rainSrv ) return;

    const uint32_t count = SnowTrackMap::PackProbes( m_Items.data(), m_ProbeKeys[slot] );
    // A fresh upload either way: the stamps' copy (if any) was already consumed by their dispatch
    if ( count == 0 || !UploadItems( ctx ) ) {
        m_ProbeKeys[slot].clear();
        return;
    }
    auto _scope = engine.RecordGraphicsEvent( GE_NAME( "Snow actor probes" ) );
    TracksCB c = {};
    c.count = count;
    c.first = SnowTrackMap::kProbeFirst;
    c.rainViewProj = rainViewProj;
    ID3D11UnorderedAccessView* uavs[2] = { nullptr, m_ExposureUav.Get() };
    ctx->CSSetUnorderedAccessViews( 0, 2, uavs, nullptr );
    ID3D11ShaderResourceView* srvs[2] = { m_ItemSrv.Get(), rainSrv };
    ctx->CSSetShaderResources( 0, 2, srvs );
    auto& cs = engine.GetShaderManager().GetCShader( CShaderID::CS_SnowProbe );
    cs->Apply();
    cs->UpdateBuffer( "SnowTracksCB", &c, sizeof( c ) );
    ctx->Dispatch( ( count + SnowTrackMap::kProbeThreads - 1 ) / SnowTrackMap::kProbeThreads, 1, 1 );
    D3D11_BOX box = { 0, 0, 0, count * static_cast<UINT>( sizeof( float ) ), 1, 1 };
    ctx->CopySubresourceRegion( m_Readback[slot].Get(), 0, 0, 0, 0, m_Exposure.Get(), 0, &box );
    m_ReadbackNext = ( slot + 1 ) % kReadbackFrames;
}
