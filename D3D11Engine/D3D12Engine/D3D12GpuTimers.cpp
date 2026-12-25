// D3D12GpuTimers — -GPUTIMERS timestamp zones, see the header.
#include "../pch.h"
#include "D3D12GpuTimers.h"
#include "D3D12Rhi.h"
#include "../VulkanEngine/VulkanRhi.h"
#include "../RHI/RhiCmdList.h"
#include "../Logger.h"

#include <algorithm>
#include <array>
#include <format>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace {
    constexpr uint64_t kLogIntervalMs = 5000;
}

D3D12GpuTimers::~D3D12GpuTimers() {
    if ( g_ActiveGpuTimers == this ) g_ActiveGpuTimers = nullptr;
    if ( m_VkPool ) VulkanRhi::DestroyTimestampPool( m_Device, m_VkPool );
}

bool D3D12GpuTimers::Init( Rhi::Device* device, UINT frameSlots, bool vulkan ) {
    if ( vulkan ) {
        if ( !device || frameSlots == 0 ) return false;
        m_VkPool = VulkanRhi::CreateTimestampPool( device, 2 * kMaxZones * frameSlots, m_TicksPerMs );
        if ( !m_VkPool ) return false;
        m_Device = device;
        m_FrameSlots = frameSlots;
        // The GPU copies each frame's { value, availability } pairs here (VulkanRhi::CopyTimestamps), like D3D12's resolve.
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>( 2 * kMaxZones * frameSlots ) * 2 * sizeof( uint64_t );
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* vkMapped = nullptr;
        if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_READBACK, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, m_Readback.ReleaseAndGetAddressOf() ) )
            || FAILED( m_Readback->Map( 0, nullptr, &vkMapped ) ) ) {
            VulkanRhi::DestroyTimestampPool( device, m_VkPool );
            m_VkPool = 0;
            m_Readback.Reset();
            return false;
        }
        std::memset( vkMapped, 0, static_cast<size_t>( rd.Width ) );
        m_ReadbackPtr = static_cast<const uint64_t*>( vkMapped );
        m_Zones.assign( frameSlots, {} );
        m_VkTimes.resize( 2 * kMaxZones );
        m_Paths.assign( 1, Path{ "", 0u, 0.0, 0u } );
        m_LastLog = GetTickCount64();
        g_ActiveGpuTimers = this;
        Logging::Inf( "Vulkan: GPU timers on ({} zones per frame).", kMaxZones );
        return true;
    }
    if ( frameSlots == 0 ) return false;
    const bool isNative = device->GetCaps().NativeAccess;
    ID3D12Device* native = isNative ? D3D12Rhi::NativeDevice( device ) : nullptr;
    ID3D12CommandQueue* queue = isNative ? D3D12Rhi::Native( device->GetDirectQueue() ) : nullptr;
    if ( isNative && ( !native || !queue ) ) return false;
    UINT64 frequency = 0;
    const HRESULT frequencyResult = isNative ? queue->GetTimestampFrequency( &frequency )
        : device->CreateTimestampHeap( 2 * kMaxZones * frameSlots, m_RhiHeap.ReleaseAndGetAddressOf(), &frequency );
    if ( FAILED( frequencyResult ) || frequency == 0 ) return false;
    m_TicksPerMs = static_cast<double>( frequency ) / 1000.0;
    m_FrameSlots = frameSlots;

    D3D12_QUERY_HEAP_DESC qd = {};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = 2 * kMaxZones * frameSlots;
    if ( isNative && FAILED( native->CreateQueryHeap( &qd, IID_PPV_ARGS( m_Heap.ReleaseAndGetAddressOf() ) ) ) ) return false;

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>( qd.Count ) * sizeof( uint64_t );
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_READBACK, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, m_Readback.ReleaseAndGetAddressOf() ) )
        || FAILED( m_Readback->Map( 0, nullptr, &mapped ) ) ) {
        m_Heap.Reset();
        m_RhiHeap.Reset();
        return false;
    }
    m_ReadbackPtr = static_cast<const uint64_t*>( mapped );
    m_Zones.assign( frameSlots, {} );
    m_Paths.assign( 1, Path{ "", 0u, 0.0, 0u } );
    m_LastLog = GetTickCount64();
    g_ActiveGpuTimers = this;
    Logging::Inf( "D3D12: GPU timers on ({} zones per frame).", kMaxZones );
    return true;
}


void D3D12GpuTimers::Add( std::vector<Sum>& sums, const char* name, double value ) {
    for ( Sum& s : sums ) {
        if ( s.Name == name ) { s.Total += value; ++s.Count; return; }
    }
    sums.push_back( { name, value, 1 } );
}


UINT D3D12GpuTimers::PathOf( UINT parent, const char* name ) {
    for ( UINT i = 1; i < m_Paths.size(); ++i ) {
        const Path& p = m_Paths[i];
        if ( p.Parent == parent && p.Name == name ) return i;
    }
    m_Paths.push_back( { name, parent, 0.0, 0 } );
    return static_cast<UINT>( m_Paths.size() - 1 );
}


void D3D12GpuTimers::BeginFrame( UINT frameIndex ) {
    if ( !IsActive() ) return;
    std::lock_guard<std::mutex> lock( m_Mutex );
    m_Frame = frameIndex % m_FrameSlots;
    m_Resolved = false;
    std::vector<Zone>& zones = m_Zones[m_Frame];
    if ( !zones.empty() ) {
        if ( m_VkPool ) {
            // { value, availability } pairs the GPU copied at this slot's Resolve (its frame has retired by now).
            const uint64_t* pairs = m_ReadbackPtr + 2 * ( 2 * kMaxZones * m_Frame );
            const size_t n = zones.size() * 2;
            for ( size_t i = 0; i < n; ++i ) m_VkTimes[i] = pairs[i * 2 + 1] ? pairs[i * 2] : 0;
        }
        const uint64_t* t = m_VkPool ? m_VkTimes.data() : m_ReadbackPtr + 2 * kMaxZones * m_Frame;
        for ( const Zone& z : zones ) {
            const UINT local = z.Query % kMaxZones;
            const uint64_t a = t[local * 2], b = t[local * 2 + 1];
            if ( b <= a ) continue;
            const double ms = static_cast<double>( b - a ) / m_TicksPerMs;
            if ( z.Summary ) Add( m_Times, z.Name, ms );
            if ( z.Path < m_Paths.size() ) {
                m_Paths[z.Path].Total += ms;
                ++m_Paths[z.Path].Count;
            }
        }
        ++m_Frames;
    }
    zones.clear();
    MaybeLog();
}


namespace {
    // The open zones of this thread's recording, innermost last; scopes always begin and end on one thread.
    constexpr UINT kMaxNesting = 64;
    thread_local std::array<UINT, kMaxNesting> t_PathStack;
    thread_local UINT t_PathDepth = 0;
}


UINT D3D12GpuTimers::BeginZone( Rhi::CommandList* cmd, const char* name, bool summary, bool nest ) {
    if ( !cmd || !name || !IsActive() ) return UINT_MAX;
    // Timestamps belong to the direct queue; copy-queue lists are not timed.
    if ( m_VkPool ? !VulkanRhi::IsDirectList( cmd ) : m_RhiHeap ? !cmd->IsDirect() : D3D12Rhi::Native( cmd )->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT )
        return UINT_MAX;
    UINT q, path;
    {
        std::lock_guard<std::mutex> lock( m_Mutex );
        std::vector<Zone>& zones = m_Zones[m_Frame];
        if ( m_Resolved || zones.size() >= kMaxZones ) return UINT_MAX;
        const UINT parent = nest && t_PathDepth > 0 ? t_PathStack[std::min( t_PathDepth, kMaxNesting ) - 1] : 0u;
        path = PathOf( parent, name );
        q = m_Frame * kMaxZones + static_cast<UINT>( zones.size() );
        zones.push_back( { name, q, path, summary } );
    }
    if ( m_VkPool ) VulkanRhi::WriteTimestamp( cmd, m_VkPool, q * 2 );
    else if ( m_RhiHeap ) cmd->WriteTimestamp( m_RhiHeap.Get(), q * 2 );
    else D3D12Rhi::Native( cmd )->EndQuery( m_Heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, q * 2 );
    if ( nest ) {
        if ( t_PathDepth < kMaxNesting ) t_PathStack[t_PathDepth] = path;
        ++t_PathDepth;
    }
    return q;
}


void D3D12GpuTimers::EndZone( Rhi::CommandList* cmd, UINT zone, bool nest ) {
    if ( zone == UINT_MAX || !cmd ) return;
    if ( nest && t_PathDepth > 0 ) --t_PathDepth;
    if ( m_VkPool ) VulkanRhi::WriteTimestamp( cmd, m_VkPool, zone * 2 + 1 );
    else if ( m_RhiHeap ) cmd->WriteTimestamp( m_RhiHeap.Get(), zone * 2 + 1 );
    else D3D12Rhi::Native( cmd )->EndQuery( m_Heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, zone * 2 + 1 );
}


UINT D3D12GpuTimers::Begin( Rhi::CmdList& cmd, const char* name ) { return BeginZone( cmd.Get(), name, true, true ); }
void D3D12GpuTimers::End( Rhi::CmdList& cmd, UINT zone ) { EndZone( cmd.Get(), zone, true ); }
UINT D3D12GpuTimers::BeginRoot( Rhi::CmdList& cmd, const char* name ) { return BeginZone( cmd.Get(), name, true, false ); }
void D3D12GpuTimers::EndRoot( Rhi::CmdList& cmd, UINT zone ) { EndZone( cmd.Get(), zone, false ); }
UINT D3D12GpuTimers::BeginMarker( Rhi::CommandList* cmd, const char* name ) { return BeginZone( cmd, name, false, true ); }
void D3D12GpuTimers::EndMarker( Rhi::CommandList* cmd, UINT zone ) { EndZone( cmd, zone, true ); }


void D3D12GpuTimers::Resolve( Rhi::CmdList& cmd ) {
    if ( !IsActive() ) return;
    UINT n;
    {
        std::lock_guard<std::mutex> lock( m_Mutex );
        m_Resolved = true;
        n = static_cast<UINT>( m_Zones[m_Frame].size() );
    }
    if ( n == 0 ) return;
    const UINT first = m_Frame * kMaxZones * 2;
    if ( m_VkPool ) {
        VulkanRhi::CopyTimestamps( cmd.Get(), m_VkPool, first, n * 2, m_Readback.Get(), static_cast<uint64_t>( first ) * 2 * sizeof( uint64_t ) );
        return;
    }
    if ( m_RhiHeap ) {
        cmd.Get()->ResolveTimestamps( m_RhiHeap.Get(), first, n * 2, m_Readback.Get(), static_cast<UINT64>( first ) * sizeof( uint64_t ) );
        return;
    }
    D3D12Rhi::Native( cmd.Get() )->ResolveQueryData( m_Heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, n * 2,
        D3D12Rhi::Native( m_Readback.Get() ), static_cast<UINT64>( first ) * sizeof( uint64_t ) );
}


void D3D12GpuTimers::Note( const char* name, double value ) {
    if ( !IsActive() ) return;
    std::lock_guard<std::mutex> lock( m_Mutex );
    Add( m_Counters, name, value );
}


void D3D12GpuTimers::NoteCpu( const char* name, double ms ) {
    if ( !IsActive() ) return;
    std::lock_guard<std::mutex> lock( m_Mutex );
    Add( m_CpuTimes, name, ms );
}


void D3D12GpuTimers::LogTree( double frames ) {
    // Children in first-seen order, which follows the recording order of the frame.
    std::vector<std::vector<UINT>> children( m_Paths.size() );
    for ( UINT i = 1; i < m_Paths.size(); ++i ) children[m_Paths[i].Parent].push_back( i );
    std::vector<std::pair<UINT, UINT>> stack;   // node, depth
    for ( auto it = children[0].rbegin(); it != children[0].rend(); ++it ) stack.push_back( { *it, 0u } );
    while ( !stack.empty() ) {
        const auto [node, depth] = stack.back();
        stack.pop_back();
        const Path& p = m_Paths[node];
        if ( p.Count > 0 ) {
            const double ms = p.Total / frames;
            const double calls = p.Count / frames;
            if ( calls > 1.05 || calls < 0.95 )
                Logging::Inf( "GPU zones: {:>8.3f} ms {}{} (x{:.1f})", ms, std::string( depth * 2, ' ' ), p.Name, calls );
            else
                Logging::Inf( "GPU zones: {:>8.3f} ms {}{}", ms, std::string( depth * 2, ' ' ), p.Name );
        }
        for ( auto it = children[node].rbegin(); it != children[node].rend(); ++it ) stack.push_back( { *it, depth + 1 } );
    }
    for ( Path& p : m_Paths ) { p.Total = 0.0; p.Count = 0; }
}


void D3D12GpuTimers::MaybeLog() {
    const uint64_t now = GetTickCount64();
    if ( now - m_LastLog < kLogIntervalMs || m_Frames == 0 ) return;
    const double seconds = ( now - m_LastLog ) / 1000.0;
    std::string line = std::format( "GPU timers ({} frames, ms):", m_Frames );
    for ( const Sum& s : m_Times ) line += std::format( " {}={:.3f}", s.Name, s.Total / m_Frames );
    if ( !m_Counters.empty() ) line += " |";
    for ( const Sum& s : m_Counters ) line += std::format( " {}={:.0f}", s.Name, s.Total / std::max<uint32_t>( 1u, s.Count ) );
    Logging::Inf( "{}", line );
    if ( !m_CpuTimes.empty() ) {
        std::string cpu = "CPU timers (ms per frame):";
        for ( const Sum& s : m_CpuTimes ) cpu += std::format( " {}={:.3f}", s.Name, s.Total / m_Frames );
        Logging::Inf( "{}", cpu );
    }
    Logging::Inf( "GPU zones: {} frames, {:.1f} fps, CPU {:.2f} ms/frame (GPU ms per frame, nested by scope):", m_Frames,
        m_Frames / seconds, seconds * 1000.0 / m_Frames );
    LogTree( static_cast<double>( m_Frames ) );
    m_Times.clear();
    m_Counters.clear();
    m_CpuTimes.clear();
    m_Frames = 0;
    m_LastLog = now;
}
