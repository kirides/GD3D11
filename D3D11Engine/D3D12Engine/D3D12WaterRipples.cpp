// D3D12/Vulkan water wake ripples; see D3D12WaterRipples.h.
#include "../pch.h"
#include "D3D12WaterRipples.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../GothicGraphicsState.h"
#include "../WaterWakes.h"

#include <chrono>

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

namespace {
    constexpr UINT kThreads = 8;                // == WaterRipples.hlsl's [numthreads(8,8,1)]
    constexpr float kStepHz = 60.0f;
    constexpr UINT kMaxStepsPerFrame = 4;
    // Wave speed 2 m/s: slower than a running character, so a moving source trails a V-shaped wake.
    // c^2 dt^2 / dx^2 = (200 / 60 / 25)^2; stable up to 0.5.
    constexpr float kWave = ( 200.0f / kStepHz / D3D12WaterRipples::kTexel ) * ( 200.0f / kStepHz / D3D12WaterRipples::kTexel );
    constexpr float kHalfLifeSeconds = 1.2f;    // ripples fade to half in this time
    constexpr float kPush = 0.6f;               // world units pushed down per step at full speed
    constexpr float kPulse = 12.0f;             // world units of the entry ring's depression
    constexpr float kSlopeGain = 2.0f;          // the water shading's tilt per unit of field slope
    constexpr float kIdleSeconds = 6.0f;        // ~5 half-lives without a source: the field is calm, stop stepping
    constexpr int64_t kStaleGapMs = 500;        // no update for this long (water off screen): start calm
    constexpr UINT kMaxGpuSources = 48;         // this frame's sources + pending entry rings
    constexpr UINT kSourceBytes = kMaxGpuSources * 2 * sizeof( DirectX::XMFLOAT4 );

    int64_t NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now().time_since_epoch() ).count();
    }

    bool Skipped( const char* why ) {
        static const char* last = nullptr;
        if ( last != why ) { last = why; Logging::Wrn( "D3D12 water ripples skipped: {}", why ); }
        return false;
    }

    // Entry rings land on the next step; at high frame rates most frames have none.
    struct PendingPulse { float x, z, radius, pulse; };
    std::vector<PendingPulse> g_PendingPulses;
}

DirectX::XMFLOAT4 D3D12WaterRipples::Mapping() const {
    return DirectX::XMFLOAT4( m_Origin[0] * kTexel, m_Origin[1] * kTexel, 1.0f / ( kSize * kTexel ), kSlopeGain );
}


void D3D12WaterRipples::Release() {
    // Slots stay allocated (bounded, reused when the setting comes back); descriptors are rewritten by CreateResources
    for ( auto* r : { std::addressof( m_State[0] ), std::addressof( m_State[1] ), std::addressof( m_Slope ) } ) {
        if ( *r ) m_E->QueueResourceForRelease( std::move( *r ) );
        r->Reset();
    }
    for ( UINT i = 0; i < kMaxFrames; ++i ) {
        if ( m_Sources[i] ) m_E->QueueResourceForRelease( std::move( m_Sources[i] ) );   // unmapped with the resource
        m_Sources[i].Reset();
        m_SourcesMapped[i] = nullptr;
    }
    m_HaveResources = false;
    m_SlopeInSrvState = false;
    m_NeedClear = true;
    m_Ready = false;
    g_PendingPulses.clear();
}


bool D3D12WaterRipples::CreateResources() {
    static_assert( D3D12GraphicsEngine::kBackBufferMax <= kMaxFrames, "a source buffer per frame in flight" );
    Release();
    if ( !m_SlotsAllocated ) {
        auto alloc = [&]( UINT& s ) { s = m_E->AllocateSrvSlot(); return s != UINT_MAX; };
        bool ok = alloc( m_SlotState[0] ) && alloc( m_SlotState[1] ) && alloc( m_SlotSlopeUav ) && alloc( m_SlotSlopeSrv );
        for ( UINT i = 0; ok && i < kMaxFrames; ++i ) ok = alloc( m_SlotSources[i] );
        if ( !ok ) {
            Logging::Wrn( "D3D12: no descriptor slots left for the water ripples." );
            return false;
        }
        m_SlotsAllocated = true;   // never freed: 8 slots
    }
    Rhi::Device* device = m_E->m_Rhi.Get();
    constexpr UINT texels = kSize * kSize;

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = texels * 2 * sizeof( float );   // float2 (height, previous height)
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for ( UINT i = 0; i < 2; ++i ) {
        if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, m_State[i].ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: failed to create the water ripple state buffers." );
            Release();
            return false;
        }
        m_State[i]->SetName( i == 0 ? L"WaterRippleStateA" : L"WaterRippleStateB" );
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
        u.Format = DXGI_FORMAT_UNKNOWN;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = texels;
        u.Buffer.StructureByteStride = 2 * sizeof( float );
        device->CreateUnorderedAccessView( m_State[i].Get(), nullptr, &u, m_E->GetSrvCpuHandle( m_SlotState[i] ) );
    }

    // Typed UAV store only (R16G16_FLOAT stores need no optional format support); read through the SRV
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = kSize;
    td.Height = kSize;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
        m_Slope.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the water ripple slope texture." );
        Release();
        return false;
    }
    m_Slope->SetName( L"WaterRippleSlope" );
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
        u.Format = DXGI_FORMAT_R16G16_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView( m_Slope.Get(), nullptr, &u, m_E->GetSrvCpuHandle( m_SlotSlopeUav ) );
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format = DXGI_FORMAT_R16G16_FLOAT;
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView( m_Slope.Get(), &s, m_E->GetSrvCpuHandle( m_SlotSlopeSrv ) );
    }
    m_SlopeInSrvState = false;

    D3D12_RESOURCE_DESC sd = bd;
    sd.Width = kSourceBytes;
    sd.Flags = D3D12_RESOURCE_FLAG_NONE;
    for ( UINT i = 0; i < kMaxFrames; ++i ) {
        void* mapped = nullptr;
        D3D12_RANGE noRead = { 0, 0 };
        if ( FAILED( m_E->CreateGpuReadRing( sd, m_Sources[i], GpuRing::Constants ) ) || FAILED( m_Sources[i]->Map( 0, &noRead, &mapped ) ) ) {
            Logging::Wrn( "D3D12: failed to create the water ripple source buffers." );
            Release();
            return false;
        }
        m_Sources[i]->SetName( L"WaterRippleSources" );
        m_SourcesMapped[i] = static_cast<DirectX::XMFLOAT4*>( mapped );
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format = DXGI_FORMAT_UNKNOWN;
        s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Buffer.NumElements = kMaxGpuSources * 2;
        s.Buffer.StructureByteStride = sizeof( DirectX::XMFLOAT4 );
        device->CreateShaderResourceView( m_Sources[i].Get(), &s, m_E->GetSrvCpuHandle( m_SlotSources[i] ) );
    }

    m_HaveResources = true;
    m_NeedClear = true;   // fresh buffers hold garbage
    Logging::Inf( "D3D12: water ripples {}x{} texels of {} world units.", kSize, kSize, kTexel );
    return true;
}


bool D3D12WaterRipples::Update( const GothicRendererSettings& settings ) {
    m_Ready = false;
    if ( !settings.WaterWakes ) {
        if ( m_HaveResources ) Release();
        m_Failed = false;
        return false;
    }
    if ( !m_E->m_FrameOpen ) return Skipped( "no open frame" );
    const auto& pp = m_E->m_Pipelines.WaterRipples;
    if ( !pp.Step.PSO || !pp.Slope.PSO || !pp.Clear.PSO ) return Skipped( "compute pipelines missing (see WaterRipples.hlsl errors above)" );
    if ( m_Failed ) return false;
    if ( !m_HaveResources ) {
        m_Failed = !CreateResources();
        if ( m_Failed ) return Skipped( "resource creation failed" );
    }

    const std::vector<WaterWakes::Source>& sources = WaterWakes::Sources();
    for ( const WaterWakes::Source& s : sources )
        if ( s.pulse > 0.0f && g_PendingPulses.size() < kMaxGpuSources / 2 ) g_PendingPulses.push_back( { s.x, s.z, s.radius * 1.5f, s.pulse } );

    const uint32_t generation = WaterWakes::Generation();
    if ( generation != m_Generation ) {   // another world, or the vobs were reset
        m_Generation = generation;
        m_NeedClear = true;
        g_PendingPulses.clear();
    }
    const int64_t now = NowMs();
    if ( m_LastRunMs != 0 && now - m_LastRunMs > kStaleGapMs ) m_NeedClear = true;   // what is left is from another moment
    if ( sources.empty() && g_PendingPulses.empty() && ( m_NeedClear || WaterWakes::SecondsSinceLastSource() > kIdleSeconds ) ) {
        // Calm: nothing to step and nothing to show. The next disturbance starts from a cleared field.
        m_NeedClear = true;
        m_LastRunMs = 0;
        m_Accumulator = 0.0f;
        return false;
    }
    m_LastRunMs = now;

    // Fixed 60 Hz steps; a long frame drops the time it cannot catch up
    const float dt = std::clamp( Engine::GAPI->GetPreviousFrameTimeSec(), 0.0f, 0.1f );
    m_Accumulator += std::isfinite( dt ) ? dt : 0.0f;
    UINT steps = static_cast<UINT>( m_Accumulator * kStepHz );
    if ( steps > kMaxStepsPerFrame ) { steps = kMaxStepsPerFrame; m_Accumulator = 0.0f; }
    else m_Accumulator -= steps / kStepHz;

    // The map follows the camera in whole texels
    const DirectX::XMFLOAT3 camera = Engine::GAPI->GetCameraPosition();
    const int32_t origin[2] = {
        static_cast<int32_t>( std::floor( camera.x / kTexel ) ) - kSize / 2,
        static_cast<int32_t>( std::floor( camera.z / kTexel ) ) - kSize / 2 };
    if ( !std::isfinite( camera.x ) || !std::isfinite( camera.z ) ) return Skipped( "camera position is not finite" );
    if ( std::abs( origin[0] - m_Origin[0] ) >= kSize || std::abs( origin[1] - m_Origin[1] ) >= kSize ) m_NeedClear = true;

    DX_ZONE( m_E->m_CmdList.Get(), "Water ripples" );
    D3D12CmdList& cmd = m_E->m_CmdList;
    const UINT groups = kSize / kThreads;
    const D3D12_RESOURCE_STATES srvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if ( m_SlopeInSrvState ) {
        cmd->TransitionBarriers( { { m_Slope.Get(), srvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } } );
        m_SlopeInSrvState = false;
    }
    auto run = [&]( const D3D12PipelineState::ComputePipeline& pipe, const Consts& c ) {
        cmd->SetPipelineState( pipe.PSO.Get() );
        cmd->SetComputeRootSignature( pipe.RootSig.Get() );
        cmd->SetComputeRoot32BitConstants( 0, sizeof( Consts ) / 4, &c, 0 );
        cmd->Dispatch( groups, groups, 1 );
    };
    Consts c = {};
    c.wave = kWave;
    c.damping = std::pow( 0.5f, 1.0f / ( kHalfLifeSeconds * kStepHz ) );
    c.slope = m_SlotSlopeUav;
    c.texel = kTexel;

    if ( m_NeedClear ) {
        c.src = m_SlotState[0];
        c.dst = m_SlotState[1];
        run( pp.Clear, c );
        cmd->UAVBarriers( { m_State[0].Get(), m_State[1].Get() } );
        m_NeedClear = false;
        m_Origin[0] = origin[0];
        m_Origin[1] = origin[1];
    }

    if ( steps > 0 ) {
        // This frame's sources in texels of the new origin: (x, z, radius, strength), (pulse, -, -, -)
        const UINT frame = m_E->m_FrameIndex % kMaxFrames;
        DirectX::XMFLOAT4* out = m_SourcesMapped[frame];
        UINT count = 0;
        auto put = [&]( float x, float z, float radius, float strength, float pulse ) {
            if ( count >= kMaxGpuSources ) return;
            out[count * 2] = DirectX::XMFLOAT4( x / kTexel - origin[0], z / kTexel - origin[1], std::max( radius / kTexel, 0.5f ), strength );
            out[count * 2 + 1] = DirectX::XMFLOAT4( pulse, 0.0f, 0.0f, 0.0f );
            ++count;
        };
        for ( const WaterWakes::Source& s : sources ) put( s.x, s.z, s.radius, s.strength, 0.0f );
        for ( const PendingPulse& p : g_PendingPulses ) put( p.x, p.z, p.radius, 0.0f, p.pulse );
        g_PendingPulses.clear();

        c.sources = m_SlotSources[frame];
        c.sourceCount = count;
        for ( UINT s = 0; s < steps; ++s ) {
            c.shift[0] = s == 0 ? origin[0] - m_Origin[0] : 0;
            c.shift[1] = s == 0 ? origin[1] - m_Origin[1] : 0;
            c.src = m_SlotState[m_Current];
            c.dst = m_SlotState[1 - m_Current];
            c.push = kPush;
            c.pulse = s == 0 ? kPulse : 0.0f;   // a ring is one impulse
            run( pp.Step, c );
            cmd->UAVBarriers( { m_State[0].Get(), m_State[1].Get() } );
            m_Current = 1 - m_Current;
        }
        m_Origin[0] = origin[0];
        m_Origin[1] = origin[1];
    }

    // Slope of the latest field, for the water pixel shader
    c.shift[0] = c.shift[1] = 0;
    c.src = m_SlotState[m_Current];
    c.dst = m_SlotState[m_Current];
    run( pp.Slope, c );
    cmd->TransitionBarriers( { { m_Slope.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srvState } } );
    m_SlopeInSrvState = true;
    m_Ready = true;
    return true;
}
