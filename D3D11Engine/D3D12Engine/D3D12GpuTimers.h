#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace Rhi { class CmdList; }

/** -GPUTIMERS (D3D12 and Vulkan): timestamp pairs around named passes on the direct queue. Each frame slot's results are
    read when the slot comes round again; averages are logged every few seconds together with Note() counters.

    Two kinds of zone: the hand-placed ones (Begin/End, D3D12GpuTimerScope), logged on the one-line "GPU timers" summary
    as before, and every DX_ZONE / render-graph pass (BeginMarker/EndMarker through DXMarker), which together with the
    hand-placed ones are logged as a tree ("GPU zones") nested by the recording thread's open scopes. */
class D3D12GpuTimers {
public:
    static constexpr UINT kMaxZones = 512;

    bool Init( Rhi::Device* device, UINT frameSlots, bool vulkan = false );
    ~D3D12GpuTimers();
    bool IsActive() const { return m_Heap != nullptr || m_RhiHeap != nullptr || m_VkPool != 0; }

    /** After the slot's fence wait: accumulate what the slot measured last time round. */
    void BeginFrame( UINT frameIndex );
    /** `name` must be a string literal; returns a zone id for End, or UINT_MAX when out of zones. Any thread. */
    UINT Begin( Rhi::CmdList& cmd, const char* name );
    void End( Rhi::CmdList& cmd, UINT zone );
    /** A zone outside the nesting (the whole frame, which opens and closes on different call paths). */
    UINT BeginRoot( Rhi::CmdList& cmd, const char* name );
    void EndRoot( Rhi::CmdList& cmd, UINT zone );
    /** DX_ZONE / render-graph scopes; `name` must outlive the process (literals). */
    UINT BeginMarker( Rhi::CommandList* cmd, const char* name );
    void EndMarker( Rhi::CommandList* cmd, UINT zone );
    /** Before the frame's last Close. Zones opened after it wait for the next frame. */
    void Resolve( Rhi::CmdList& cmd );
    /** A per-frame counter, averaged and logged with the timers. */
    void Note( const char* name, double value );
    /** A CPU time in ms, summed over the frame and logged per frame (main-thread waits and phases). Any thread. */
    void NoteCpu( const char* name, double ms );

private:
    struct Zone { const char* Name; UINT Query; UINT Path; bool Summary; };
    struct Sum { const char* Name; double Total; uint32_t Count; };
    /** One node of the zone tree: a name under a parent node. */
    struct Path { std::string Name; UINT Parent; double Total; uint32_t Count; };
    void Add( std::vector<Sum>& sums, const char* name, double value );
    UINT BeginZone( Rhi::CommandList* cmd, const char* name, bool summary, bool nest );
    void EndZone( Rhi::CommandList* cmd, UINT zone, bool nest );
    UINT PathOf( UINT parent, const char* name );   // under m_Mutex
    void MaybeLog();
    void LogTree( double frames );

    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_Heap;
    Microsoft::WRL::ComPtr<Rhi::QueryHeap> m_RhiHeap;   // instead of m_Heap on a device without native access
    uint64_t m_VkPool = 0;            // Vulkan: VkQueryPool, copied into m_Readback and reset on the GPU
    Rhi::Device* m_Device = nullptr;
    std::vector<uint64_t> m_VkTimes;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Readback;
    const uint64_t* m_ReadbackPtr = nullptr;
    double m_TicksPerMs = 0.0;
    UINT m_FrameSlots = 0;
    UINT m_Frame = 0;
    bool m_Resolved = false;          // this frame's queries are already copied out
    std::vector<std::vector<Zone>> m_Zones;   // per frame slot, recorded this or last time round
    std::vector<Sum> m_Times, m_Counters, m_CpuTimes;
    std::vector<Path> m_Paths;        // index 0 = the root
    uint32_t m_Frames = 0;
    uint64_t m_LastLog = 0;
    std::mutex m_Mutex;   // Begin from the shadow recording jobs
};

/** The live timers when -GPUTIMERS is on (DXMarker reads it); null otherwise. */
inline D3D12GpuTimers* g_ActiveGpuTimers = nullptr;

/** -GPUTIMERS: wall time of a CPU scope, logged per frame as "cpu <name>". A no-op when the timers are off. */
class D3D12CpuTimerScope {
public:
    explicit D3D12CpuTimerScope( const char* name ) : m_Name( g_ActiveGpuTimers ? name : nullptr ) {
        if ( m_Name ) QueryPerformanceCounter( &m_Start );
    }
    ~D3D12CpuTimerScope() {
        if ( !m_Name || !g_ActiveGpuTimers ) return;
        LARGE_INTEGER end, freq;
        QueryPerformanceCounter( &end );
        QueryPerformanceFrequency( &freq );
        g_ActiveGpuTimers->NoteCpu( m_Name, static_cast<double>( end.QuadPart - m_Start.QuadPart ) * 1000.0 / freq.QuadPart );
    }
    D3D12CpuTimerScope( const D3D12CpuTimerScope& ) = delete;
    D3D12CpuTimerScope& operator=( const D3D12CpuTimerScope& ) = delete;
private:
    const char* m_Name;
    LARGE_INTEGER m_Start = {};
};

/** Scoped zone; a no-op when the timers are off. */
class D3D12GpuTimerScope {
public:
    D3D12GpuTimerScope( D3D12GpuTimers* timers, Rhi::CmdList& cmd, const char* name )
        : m_T( timers && timers->IsActive() ? timers : nullptr ), m_Cmd( cmd ), m_Zone( m_T ? m_T->Begin( cmd, name ) : UINT_MAX ) {}
    ~D3D12GpuTimerScope() { if ( m_T ) m_T->End( m_Cmd, m_Zone ); }
    D3D12GpuTimerScope( const D3D12GpuTimerScope& ) = delete;
    D3D12GpuTimerScope& operator=( const D3D12GpuTimerScope& ) = delete;
private:
    D3D12GpuTimers* m_T;
    Rhi::CmdList& m_Cmd;
    UINT m_Zone;
};
