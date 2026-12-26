// The 64-bit side of -GRENDERHOST: replays the game's RHI stream on the renderer's own D3D12 RHI (D3D12Rhi.cpp).
// Started by D3D11Engine/RenderHost/RenderHostClient.cpp as "GD3D11RenderHost64.exe <section> <game process> <game command line>".
#include "../D3D11Engine/pch.h"
#include "../D3D11Engine/D3D12Engine/D3D12Rhi.h"
#include "../D3D11Engine/D3D12Engine/GpuMemoryReport.h"
#include "../D3D11Engine/RHI/GpuDebug.h"
#include "../D3D11Engine/RHI/ShaderNames.h"
#include "../D3D11Engine/RenderHost/RenderHostProtocol.h"
#include "../D3D11Engine/RenderHost/RenderHostBuildId.h"
#include "AntiLag.h"
#include "Dlss.h"
#include "FrameGen.h"
#include "Fsr.h"
#include <dcomp.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace RenderHostWire;

namespace {
    Shared* S = nullptr;
    HANDLE g_Game = nullptr;
    ComPtr<Rhi::Device> g_Device;
    ID3D12Device* g_Native = nullptr;
    uint32_t g_Frame = 1;   // replay thread: goes up with each Present, as the game's own count does

    int64_t Qpc() { LARGE_INTEGER t; QueryPerformanceCounter( &t ); return t.QuadPart; }

    [[noreturn]] void Fail( const std::string& what ) {
        Logging::Err( "Render host stops: {}", what );
        Logging::Shutdown();
        if ( S ) S->State.store( HOST_FAILED );
        TerminateProcess( GetCurrentProcess(), 3 );
        for ( ;; ) Sleep( INFINITE );
    }

    HANDLE FromGame( uint32_t handle ) {
        HANDLE local = nullptr;
        DuplicateHandle( g_Game, ULongToHandle( handle ), GetCurrentProcess(), &local, 0, FALSE, DUPLICATE_SAME_ACCESS );
        return local;
    }
    uint32_t ToGame( HANDLE handle ) {
        HANDLE remote = nullptr;
        DuplicateHandle( GetCurrentProcess(), handle, g_Game, &remote, 0, FALSE, DUPLICATE_SAME_ACCESS );
        return static_cast<uint32_t>( HandleToULong( remote ) );
    }

    // ---- Objects by id: the game counts up and never reuses one -----------------------------------

    class Objects {
    public:
        void Set( uint32_t id, Rhi::Object* object ) { *At( id, true ) = object; m_Live.fetch_add( 1 ); }
        template <typename T>
        T* Get( uint32_t id ) {
            if ( !id ) return nullptr;
            std::atomic<Rhi::Object*>* slot = At( id, false );
            Rhi::Object* object = slot ? slot->load( std::memory_order_acquire ) : nullptr;
            if ( !object ) Fail( std::format( "object {} does not exist", id ) );
            return static_cast<T*>( object );
        }
        void Release( uint32_t id ) {
            std::atomic<Rhi::Object*>* slot = At( id, false );
            if ( Rhi::Object* object = slot ? slot->exchange( nullptr ) : nullptr ) {
                object->Release();
                m_Live.fetch_sub( 1 );
            }
        }
        int Live() const { return m_Live.load(); }
    private:
        static constexpr uint32_t kPage = 4096, kPages = 65536;   // 268 million objects
        std::atomic<Rhi::Object*>* At( uint32_t id, bool create ) {
            if ( id / kPage >= kPages ) Fail( "out of object ids" );
            std::atomic<std::atomic<Rhi::Object*>*>& page = m_Pages[id / kPage];
            std::atomic<Rhi::Object*>* p = page.load( std::memory_order_acquire );
            if ( !p && create ) {
                auto* fresh = new std::atomic<Rhi::Object*>[kPage]();
                if ( page.compare_exchange_strong( p, fresh ) ) p = fresh;
                else delete[] fresh;
            }
            return p ? p + id % kPage : nullptr;
        }
        std::atomic<std::atomic<Rhi::Object*>*> m_Pages[kPages] = {};
        std::atomic<int> m_Live{ 0 };
    };
    Objects g_Objects;

    Rhi::Resource* Res( uint32_t id ) { return g_Objects.Get<Rhi::Resource>( id ); }

    // ---- Descriptors ------------------------------------------------------------------------------

    /** Shader-visible (and staging) heaps: the game's 32-bit handles are one descriptor apart. */
    struct HeapRange { uint32_t Base, Count, Increment; SIZE_T Cpu; UINT64 Gpu; };
    HeapRange g_Ranges[256];
    std::atomic<uint32_t> g_RangeCount{ 0 };
    std::mutex g_RangeMutex;

    const HeapRange& RangeOf( uint32_t handle ) {
        const uint32_t count = g_RangeCount.load( std::memory_order_acquire );
        for ( uint32_t i = 0; i < count; ++i )
            if ( handle - g_Ranges[i].Base < g_Ranges[i].Count ) return g_Ranges[i];
        Fail( std::format( "descriptor handle 0x{:08X} is in no heap", handle ) );
    }
    D3D12_CPU_DESCRIPTOR_HANDLE Cpu( uint32_t handle ) {
        const HeapRange& r = RangeOf( handle );
        return { r.Cpu + static_cast<SIZE_T>( handle - r.Base ) * r.Increment };
    }
    D3D12_GPU_DESCRIPTOR_HANDLE Gpu( uint64_t handle ) {
        const HeapRange& r = RangeOf( static_cast<uint32_t>( handle ) );
        return { r.Gpu + static_cast<UINT64>( static_cast<uint32_t>( handle ) - r.Base ) * r.Increment };
    }

    struct ViewPool {
        ComPtr<Rhi::DescriptorHeap> Heap;
        SIZE_T Start = 0;
        UINT Increment = 0;
        void Init( D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count ) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc = { type, count };
            if ( FAILED( g_Device->CreateDescriptorHeap( &desc, Heap.GetAddressOf() ) ) ) Fail( "no render target view heap" );
            Start = Heap->GetCPUDescriptorHandleForHeapStart().ptr;
            Increment = g_Device->GetDescriptorHandleIncrementSize( type );
        }
        D3D12_CPU_DESCRIPTOR_HANDLE At( uint32_t view ) const { return { Start + static_cast<SIZE_T>( view ) * Increment }; }
    };
    ViewPool g_Rtvs, g_Dsvs;   // view 0 stays unused

    // The scope names of each list's latest recordings, for LogBreadcrumbs: only with -D3D12GBV. DRED gives no names for legacy events.
    std::mutex g_ScopeNamesLock;
    std::unordered_map<const void*, std::vector<std::string>> g_ScopeNames;

    /** The scopes open at breadcrumb `at` of a list that recorded the same scopes last time. */
    std::string OpenScopes( const D3D12_AUTO_BREADCRUMB_NODE1& n, UINT at ) {
        std::lock_guard lock( g_ScopeNamesLock );
        // DRED's list pointer is the one behind the debug layer's: take the recording with as many scopes instead
        const size_t scopes = std::count( n.pCommandHistory, n.pCommandHistory + n.BreadcrumbCount, D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT );
        std::vector<std::string> names;
        for ( const auto& [list, recorded] : g_ScopeNames )
            if ( recorded.size() == scopes ) names = recorded;
        std::vector<size_t> open;
        size_t next = 0;
        for ( UINT i = 0; i < at && i < n.BreadcrumbCount; ++i ) {
            if ( n.pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT ) open.push_back( next++ );
            else if ( n.pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_ENDEVENT && !open.empty() ) open.pop_back();
        }
        std::string text;
        for ( const size_t i : open ) text += ( text.empty() ? "" : " > " ) + ( i < names.size() ? names[i] : std::string( "?" ) );
        return text;
    }

    /** The unfinished command lists and the faulting address, after a removed device. */
    void LogBreadcrumbs() {
        ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs = {};
        D3D12_DRED_PAGE_FAULT_OUTPUT1 fault = {};
        if ( FAILED( g_Native->QueryInterface( IID_PPV_ARGS( dred.GetAddressOf() ) ) ) ) return;
        if ( SUCCEEDED( dred->GetAutoBreadcrumbsOutput1( &crumbs ) ) )
            for ( const D3D12_AUTO_BREADCRUMB_NODE1* n = crumbs.pHeadAutoBreadcrumbNode; n; n = n->pNext ) {
                const UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
                if ( done == 0 || done >= n->BreadcrumbCount ) continue;   // not started, or finished
                const std::wstring list = n->pCommandListDebugNameW ? n->pCommandListDebugNameW : L"?";
                std::string operations;   // the ones around the stop; the GPU may still be busy with earlier draws at a barrier
                for ( UINT i = done > 12 ? done - 12 : 0; i < std::min( done + 6, n->BreadcrumbCount ); ++i )
                    operations += std::format( "{}{}{}", i ? " " : "", i == done ? ">" : "", static_cast<int>( n->pCommandHistory[i] ) );
                Logging::Err( "Render host: list '{}' stopped at command {} of {} in scope '{}', operations: {}.", std::string( list.begin(), list.end() ),
                    done, n->BreadcrumbCount, OpenScopes( *n, done ), operations );
            }
        if ( FAILED( dred->GetPageFaultAllocationOutput1( &fault ) ) || !fault.PageFaultVA ) return;
        Logging::Err( "Render host: page fault at 0x{:x}.", fault.PageFaultVA );
        auto list = []( const char* what, const D3D12_DRED_ALLOCATION_NODE1* n ) {
            for ( int i = 0; n && i < 16; ++i, n = n->pNext ) {
                const std::wstring name = n->ObjectNameW ? n->ObjectNameW : L"?";
                Logging::Err( "Render host:   {} there: '{}' (type {}).", what, std::string( name.begin(), name.end() ), static_cast<int>( n->AllocationType ) );
            }
        };
        list( "alive", fault.pHeadExistingAllocationNode );
        list( "recently freed", fault.pHeadRecentFreedAllocationNode );
    }

    // ---- The host's own copies of the buffers the game writes every frame --------------------------
    // Shared memory is a cross-adapter heap to D3D12, which a driver may make slow for the GPU to read. A mirrored buffer
    // (CallResource::Mirror) is therefore two: the game writes the shared one, every command and address means the host's
    // own UPLOAD one, and each submit first moves the written bytes over. That late, so writes after a list was recorded
    // are in it. -RENDERHOSTVRAM: the own buffer is in video memory, filled by a copy list in front of the submit.

    struct Mirror {
        ComPtr<Rhi::Resource> Shared, Own;   // Shared only with -RENDERHOSTVRAM
        uint8_t* Mapped = nullptr;         // Own, unless in video memory
        const uint8_t* View = nullptr;
        uint32_t Bytes = 0;
        bool Fresh = true;                 // nothing copied yet
        bool Noted = false;                // the game names its writes; until it does, Last finds them
        std::vector<uint8_t> Last;         // what the GPU's copy holds; kept for noted buffers only with -RENDERHOSTVERIFY
        uint32_t SuspectAt = UINT32_MAX;   // -RENDERHOSTVERIFY: an unnamed write
        int SuspectAge = 0;                // submits since it was seen
        uint64_t Copied = 0;               // in all, for the -RENDERHOSTVERIFY list
        std::string Name;
        ~Mirror() { if ( View ) UnmapViewOfFile( View ); }
    };
    std::mutex g_MirrorMutex;
    std::unordered_map<uint32_t, std::unique_ptr<Mirror>> g_Mirrors;
    bool g_VerifyMirrors = false, g_VideoCopies = false;

    // Replay thread only.
    struct CopyRange { Mirror* Target; uint32_t Offset, Bytes; };
    struct CopyAllocator { ComPtr<Rhi::CommandAllocator> Allocator; ComPtr<Rhi::Fence> Fence; uint64_t Value = 0; };
    std::vector<WireRange> g_WrittenRanges;
    std::vector<CopyRange> g_Copies;
    std::vector<Rhi::ResourceTransition> g_CopyBarriers;
    std::vector<CopyAllocator> g_CopyAllocators;
    ComPtr<Rhi::CommandList> g_CopyList;
    ComPtr<Rhi::Fence> g_CopyFence;
    uint64_t g_CopyFenceValue = 0;

    /** First and last block of a buffer that differ from `last`; false when nothing does. */
    bool ChangedBytes( const Mirror& m, uint32_t& first, uint32_t& end ) {
        constexpr uint32_t kBlock = 256;
        const uint8_t* now = m.View;
        const uint8_t* last = m.Last.data();
        first = 0;
        while ( first < m.Bytes && memcmp( now + first, last + first, std::min( kBlock, m.Bytes - first ) ) == 0 ) first += kBlock;
        if ( first >= m.Bytes ) return false;
        end = m.Bytes;
        for ( uint32_t at = ( m.Bytes - 1 ) / kBlock * kBlock; at > first && memcmp( now + at, last + at, end - at ) == 0; at -= kBlock ) end = at;
        return true;
    }

    /** -RENDERHOSTVERIFY: the game writes ahead of what is replayed here, so a write is a missing NoteWrite only when nothing
        names that byte for some submits. */
    void VerifyMirror( Mirror& m ) {
        if ( m.SuspectAt == UINT32_MAX ) {
            uint32_t first, end;
            if ( !ChangedBytes( m, first, end ) ) return;
            while ( first < m.Bytes && m.View[first] == m.Last[first] ) ++first;
            if ( first >= m.Bytes ) return;
            m.SuspectAt = first;
            m.SuspectAge = 0;
        } else if ( ++m.SuspectAge >= 30 ) {
            static int s_logged = 0;
            if ( ++s_logged <= 20 ) Logging::Err( "Render host: buffer '{}' ({} bytes) was written at {} without NoteWrite.", m.Name, m.Bytes, m.SuspectAt );
            memcpy( m.Last.data(), m.View, m.Bytes );
            m.SuspectAt = UINT32_MAX;
        }
    }

    /** -RENDERHOSTVERIFY: what the copies are made of, once. */
    void LogMirrors() {
        std::map<std::string, std::array<uint64_t, 4>> byName;
        for ( const auto& [id, m] : g_Mirrors ) {
            auto& sum = byName[m->Name];
            sum[0] += 1; sum[1] += m->Bytes; sum[2] += m->Copied; sum[3] += m->Noted ? 0 : m->Bytes;
        }
        for ( const auto& [name, sum] : byName )
            Logging::Inf( "Render host: own buffers '{}': {}, {} bytes, {} copied so far, {} bytes compared at each submit.", name, sum[0], sum[1], sum[2], sum[3] );
    }

    /** Moves everything written since the last submit; with -RENDERHOSTVRAM the closed copy list to run first, else null. */
    Rhi::CommandList* UpdateMirrors( Rhi::Fence* fence, uint64_t value ) {
        const int64_t start = Qpc();
        std::lock_guard<std::mutex> lock( g_MirrorMutex );
        g_Copies.clear();
        uint64_t bytes = 0;
        auto add = [&]( Mirror& m, uint32_t offset, uint32_t count ) {
            if ( offset >= m.Bytes ) return;
            count = std::min( count, m.Bytes - offset );
            if ( !count ) return;
            m.Copied += count;
            if ( m.SuspectAt >= offset && m.SuspectAt - offset < count ) m.SuspectAt = UINT32_MAX;
            if ( !m.Last.empty() ) memcpy( m.Last.data() + offset, m.View + offset, count );
            if ( m.Mapped ) memcpy( m.Mapped + offset, m.View + offset, count );
            else g_Copies.push_back( { &m, offset, count } );
            bytes += count;
        };
        for ( const WireRange& r : g_WrittenRanges ) {
            const auto it = g_Mirrors.find( r.Resource );
            if ( it == g_Mirrors.end() ) continue;   // destroyed since
            Mirror& m = *it->second;
            if ( !m.Noted ) {
                m.Noted = true;
                if ( !g_VerifyMirrors ) { m.Last.clear(); m.Last.shrink_to_fit(); }
            }
            if ( !m.Fresh ) add( m, r.Offset, r.Bytes );
        }
        g_WrittenRanges.clear();
        static int s_submits = 0;
        if ( g_VerifyMirrors && ++s_submits == 1200 ) LogMirrors();
        for ( auto& [id, mirror] : g_Mirrors ) {
            Mirror& m = *mirror;
            uint32_t first = 0, end = m.Bytes;
            if ( m.Fresh ) { m.Fresh = false; add( m, 0, m.Bytes ); }
            else if ( !m.Noted ) { if ( ChangedBytes( m, first, end ) ) add( m, first, end - first ); }
            else if ( g_VerifyMirrors ) VerifyMirror( m );
        }
        S->MirrorBytes.fetch_add( bytes, std::memory_order_relaxed );
        if ( g_Copies.empty() ) { S->MirrorTicks.fetch_add( Qpc() - start, std::memory_order_relaxed ); return nullptr; }

        CopyAllocator* allocator = nullptr;
        for ( CopyAllocator& a : g_CopyAllocators ) if ( a.Fence->GetCompletedValue() >= a.Value ) { allocator = &a; break; }
        if ( allocator ) allocator->Allocator->Reset();
        else {
            allocator = &g_CopyAllocators.emplace_back();   // a handful at the start, then they go round
            if ( FAILED( g_Device->CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE_DIRECT, allocator->Allocator.GetAddressOf() ) ) ) Fail( "no allocator for the video memory copies" );
        }
        allocator->Fence = fence;
        allocator->Value = value;
        HRESULT hr = S_OK;
        if ( g_CopyList ) hr = g_CopyList->Reset( allocator->Allocator.Get(), nullptr );
        else {
            hr = g_Device->CreateCommandList( D3D12_COMMAND_LIST_TYPE_DIRECT, allocator->Allocator.Get(), nullptr, g_CopyList.GetAddressOf() );
            if ( SUCCEEDED( hr ) ) g_CopyList->SetName( L"RenderHostCopies" );
        }
        if ( FAILED( hr ) ) Fail( std::format( "the video memory copies can't be recorded (0x{:08X})", static_cast<uint32_t>( hr ) ) );
        // Every submit starts with buffers in COMMON, which promotes to COPY_DEST; the lists behind this one read.
        std::sort( g_Copies.begin(), g_Copies.end(), []( const CopyRange& a, const CopyRange& b ) { return a.Target != b.Target ? a.Target < b.Target : a.Offset < b.Offset; } );
        g_CopyBarriers.clear();
        for ( const CopyRange& c : g_Copies ) {
            g_CopyList->CopyBufferRegion( c.Target->Own.Get(), c.Offset, c.Target->Shared.Get(), c.Offset, c.Bytes );
            if ( g_CopyBarriers.empty() || g_CopyBarriers.back().Resource != c.Target->Own.Get() )
                g_CopyBarriers.push_back( { c.Target->Own.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ } );
        }
        g_CopyList->TransitionBarriers( g_CopyBarriers.data(), static_cast<UINT>( g_CopyBarriers.size() ) );
        hr = g_CopyList->Close();
        if ( FAILED( hr ) ) Logging::Err( "Render host: the video memory copies failed to record (0x{:08X}).", static_cast<uint32_t>( hr ) );
        S->MirrorTicks.fetch_add( Qpc() - start, std::memory_order_relaxed );
        return SUCCEEDED( hr ) ? g_CopyList.Get() : nullptr;
    }

    // ---- Fences -----------------------------------------------------------------------------------

    struct PendingEvent { uint32_t Slot; uint64_t Value; HANDLE Event; };
    HANDLE g_FenceEvent = nullptr;
    std::mutex g_FenceMutex;
    ComPtr<Rhi::Fence> g_Fences[kMaxFences];
    uint32_t g_FenceCount = 0;
    std::vector<PendingEvent> g_Pending;
    struct Submit { ComPtr<Rhi::Fence> Fence; uint64_t Value; int64_t Start; };
    std::vector<Submit> g_Submits;         // on the direct queue, not finished yet, oldest first
    struct InputLag { ComPtr<Rhi::Fence> Fence; uint64_t Value; int64_t Input; };
    std::vector<InputLag> g_InputLags;     // presented frames the GPU still works on
    InputLag g_LastSubmit = {};
    int64_t g_LastGpuDone = 0;

    /** Publishes completed values to the game first, then wakes whoever waits for them. */
    void WatchFences() {
        SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_HIGHEST );
        for ( ;; ) {
            WaitForSingleObject( g_FenceEvent, 250 );
            std::lock_guard<std::mutex> lock( g_FenceMutex );
            for ( uint32_t i = 0; i < g_FenceCount; ++i ) if ( g_Fences[i] ) S->Fences[i].store( g_Fences[i]->GetCompletedValue(), std::memory_order_release );
            for ( size_t i = 0; i < g_Pending.size(); ) {
                const PendingEvent p = g_Pending[i];
                if ( S->Fences[p.Slot].load( std::memory_order_relaxed ) < p.Value ) { ++i; continue; }
                SetEvent( p.Event );
                CloseHandle( p.Event );
                g_Pending[i] = g_Pending.back();
                g_Pending.pop_back();
            }
            std::erase_if( g_InputLags, []( const InputLag& l ) {
                if ( l.Fence->GetCompletedValue() < l.Value ) return false;
                S->InputLagTicks.fetch_add( Qpc() - l.Input, std::memory_order_relaxed );
                S->InputLagFrames.fetch_add( 1, std::memory_order_relaxed );
                return true;
            } );
            // GPU time without timestamps: from the submit, or the end of the one before, to its fence.
            size_t done = 0;
            for ( const int64_t now = Qpc(); done < g_Submits.size() && g_Submits[done].Fence->GetCompletedValue() >= g_Submits[done].Value; ++done ) {
                S->GpuBusyTicks.fetch_add( now - std::max( g_Submits[done].Start, std::min( g_LastGpuDone, now ) ), std::memory_order_relaxed );
                g_LastGpuDone = now;
            }
            g_Submits.erase( g_Submits.begin(), g_Submits.begin() + done );
            const HRESULT removed = g_Device->GetDeviceRemovedReason();
            if ( FAILED( removed ) && S->RemovedReason.load() == S_OK ) {
                Logging::Err( "Render host: the device was removed (0x{:08X}).", static_cast<uint32_t>( removed ) );
                LogBreadcrumbs();
                S->RemovedReason.store( removed );   // last: the game may end us as soon as it sees this
            }
        }
    }
    void WatchValue( Rhi::Fence* fence, uint64_t value ) { fence->SetEventOnCompletion( value, g_FenceEvent ); }

    // ---- Command replay ---------------------------------------------------------------------------

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS AsInputs( const WireAsInputs& w, const D3D12_RAYTRACING_GEOMETRY_DESC* geometries ) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = {};
        in.Type = static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE>( w.Type );
        in.Flags = static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS>( w.Flags );
        in.NumDescs = w.NumDescs;
        in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        if ( in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL ) in.InstanceDescs = w.InstanceDescs;
        else in.pGeometryDescs = geometries;
        return in;
    }

    struct SplitToken { uint32_t List, Game, Host; };
    std::vector<SplitToken> g_Tokens;   // replay thread only

    void ReadTransitions( const void* data, UINT count, Rhi::ResourceTransition* out ) {
        const WireTransition* w = static_cast<const WireTransition*>( data );
        for ( UINT i = 0; i < count; ++i )
            out[i] = { Res( w[i].Resource ), static_cast<D3D12_RESOURCE_STATES>( w[i].Before ), static_cast<D3D12_RESOURCE_STATES>( w[i].After ), w[i].Subresource,
                static_cast<D3D12_BARRIER_SYNC>( w[i].SyncBefore ), static_cast<D3D12_BARRIER_SYNC>( w[i].SyncAfter ) };
    }

    void Replay( uint32_t listId, const uint8_t* p, const uint8_t* end ) {
        Rhi::CommandList* list = g_Objects.Get<Rhi::CommandList>( listId );
        while ( p < end ) {
            const CmdHeader& h = *reinterpret_cast<const CmdHeader*>( p );
            const uint8_t* next = p + h.Units * 8u;
            const CmdSmall& s = *reinterpret_cast<const CmdSmall*>( p );
            const uint64_t address = reinterpret_cast<const CmdAddress*>( p )->Address;   // only used by commands that have one
            switch ( h.Id ) {
            case Cmd::SetPipelineState: list->SetPipelineState( g_Objects.Get<Rhi::PipelineState>( h.A ) ); break;
            case Cmd::SetGraphicsRootSignature: list->SetGraphicsRootSignature( g_Objects.Get<Rhi::RootSignature>( h.A ) ); break;
            case Cmd::SetComputeRootSignature: list->SetComputeRootSignature( g_Objects.Get<Rhi::RootSignature>( h.A ) ); break;
            case Cmd::SetDescriptorHeaps: {
                Rhi::DescriptorHeap* heaps[] = { g_Objects.Get<Rhi::DescriptorHeap>( s.B ), g_Objects.Get<Rhi::DescriptorHeap>( s.C ) };
                list->SetDescriptorHeaps( h.A, heaps );
                break;
            }
            case Cmd::Topology: list->IASetPrimitiveTopology( static_cast<D3D12_PRIMITIVE_TOPOLOGY>( h.A ) ); break;
            case Cmd::Viewports: list->RSSetViewports( h.A, reinterpret_cast<const D3D12_VIEWPORT*>( &h + 1 ) ); break;
            case Cmd::Scissors: list->RSSetScissorRects( h.A, reinterpret_cast<const D3D12_RECT*>( &h + 1 ) ); break;
            case Cmd::RenderTargets: {
                const CmdRenderTargets& c = *reinterpret_cast<const CmdRenderTargets*>( p );
                D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8], dsv = g_Dsvs.At( c.Dsv );
                const UINT n = std::min<UINT>( h.A, 8 );
                for ( UINT i = 0; i < n; ++i ) rtvs[i] = g_Rtvs.At( c.Rtvs[i] );
                list->OMSetRenderTargets( n, n ? rtvs : nullptr, FALSE, c.Dsv ? &dsv : nullptr );
                break;
            }
            case Cmd::IndexBuffer: list->IASetIndexBuffer( h.A ? reinterpret_cast<const D3D12_INDEX_BUFFER_VIEW*>( &h + 1 ) : nullptr ); break;
            case Cmd::VertexBuffers:
                list->IASetVertexBuffers( h.A & 0xFF, ( h.A >> 8 ) & 0xFF, ( h.A & 0x10000u ) ? reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW*>( &h + 1 ) : nullptr );
                break;
            case Cmd::GraphicsConstants: list->SetGraphicsRoot32BitConstants( h.A & 0xFF, ( h.A >> 8 ) & 0xFFF, &h + 1, h.A >> 20 ); break;
            case Cmd::ComputeConstants: list->SetComputeRoot32BitConstants( h.A & 0xFF, ( h.A >> 8 ) & 0xFFF, &h + 1, h.A >> 20 ); break;
            case Cmd::GraphicsTable: list->SetGraphicsRootDescriptorTable( h.A, Gpu( address ) ); break;
            case Cmd::ComputeTable: list->SetComputeRootDescriptorTable( h.A, Gpu( address ) ); break;
            case Cmd::GraphicsCbv: list->SetGraphicsRootConstantBufferView( h.A, address ); break;
            case Cmd::ComputeCbv: list->SetComputeRootConstantBufferView( h.A, address ); break;
            case Cmd::GraphicsSrv: list->SetGraphicsRootShaderResourceView( h.A, address ); break;
            case Cmd::ComputeSrv: list->SetComputeRootShaderResourceView( h.A, address ); break;
            case Cmd::ComputeUav: list->SetComputeRootUnorderedAccessView( h.A, address ); break;
            case Cmd::Transitions:
            case Cmd::BeginTransitions: {
                Rhi::ResourceTransition t[64];
                ReadTransitions( &s + 1, h.A, t );
                if ( h.Id == Cmd::Transitions ) { list->TransitionBarriers( t, h.A ); break; }
                if ( const uint32_t token = list->BeginTransitions( t, h.A ) ) g_Tokens.push_back( { listId, s.B, token } );
                break;
            }
            case Cmd::FinishTransitions:
                for ( size_t i = 0; i < g_Tokens.size(); ++i ) {
                    if ( g_Tokens[i].List != listId || g_Tokens[i].Game != h.A ) continue;
                    list->FinishTransitions( g_Tokens[i].Host );
                    g_Tokens[i] = g_Tokens.back();
                    g_Tokens.pop_back();
                    break;
                }
                break;
            case Cmd::UavBarriers: {
                Rhi::Resource* resources[64];
                const uint32_t* ids = reinterpret_cast<const uint32_t*>( &s + 1 );
                for ( uint32_t i = 0; i < h.A; ++i ) resources[i] = Res( ids[i] );
                list->UAVBarriers( resources, h.A, static_cast<D3D12_BARRIER_SYNC>( s.B ) );
                break;
            }
            case Cmd::Aliasing: list->AliasingBarrier( Res( h.A ), static_cast<D3D12_RESOURCE_STATES>( s.B ), Res( s.C ) ); break;
            case Cmd::Draw: list->DrawInstanced( h.A, s.B, s.C, s.D ); break;
            case Cmd::DrawIndexed: list->DrawIndexedInstanced( h.A, s.B, s.C, static_cast<INT>( s.D ), s.E ); break;
            case Cmd::Dispatch: list->Dispatch( h.A, s.B, s.C ); break;
            case Cmd::ExecuteIndirect: {
                const CmdIndirect& c = *reinterpret_cast<const CmdIndirect*>( p );
                list->ExecuteIndirect( g_Objects.Get<Rhi::CommandSignature>( h.A ), c.MaxCount, Res( c.Args ), c.ArgOffset, Res( c.Count ), c.CountOffset );
                break;
            }
            case Cmd::ClearRtv: {
                const CmdClearRtv& c = *reinterpret_cast<const CmdClearRtv*>( p );
                list->ClearRenderTargetView( g_Rtvs.At( h.A ), c.Color, c.NumRects, c.NumRects ? reinterpret_cast<const D3D12_RECT*>( &c + 1 ) : nullptr );
                break;
            }
            case Cmd::ClearDsv:
            case Cmd::ClearBoundDsv: {
                const CmdClearDsv& c = *reinterpret_cast<const CmdClearDsv*>( p );
                const D3D12_CLEAR_FLAGS flags = static_cast<D3D12_CLEAR_FLAGS>( c.Flags );
                const void* areas = c.Count ? &c + 1 : nullptr;
                if ( h.Id == Cmd::ClearDsv )
                    list->ClearDepthStencilView( g_Dsvs.At( h.A ), flags, c.Depth, static_cast<UINT8>( c.Stencil ), c.Count, static_cast<const D3D12_RECT*>( areas ) );
                else
                    list->ClearBoundDepthStencil( Res( c.Target ), g_Dsvs.At( h.A ), flags, c.Depth, static_cast<UINT8>( c.Stencil ), c.Count, static_cast<const D3D12_BOX*>( areas ) );
                break;
            }
            case Cmd::ClearBoundRtvs: {
                Rhi::BoundRenderTargetClear clears[8];
                const WireBoundClear* w = reinterpret_cast<const WireBoundClear*>( &h + 1 );
                const UINT n = std::min<UINT>( h.A, 8 );
                for ( UINT i = 0; i < n; ++i ) {
                    clears[i] = { w[i].Slot, Res( w[i].Target ), g_Rtvs.At( w[i].View ) };
                    clears[i].Integer = w[i].Integer != 0;
                    memcpy( clears[i].Color, w[i].Color, sizeof( clears[i].Color ) );
                }
                list->ClearBoundRenderTargets( n, clears );
                break;
            }
            case Cmd::Discard: list->DiscardResource( Res( h.A ) ); break;
            case Cmd::CopyResource: list->CopyResource( Res( h.A ), Res( s.B ) ); break;
            case Cmd::CopyBuffer: {
                const CmdCopyBuffer& c = *reinterpret_cast<const CmdCopyBuffer*>( p );
                list->CopyBufferRegion( Res( h.A ), c.DstOffset, Res( c.Src ), c.SrcOffset, c.Bytes );
                break;
            }
            case Cmd::CopyTexture: {
                const CmdCopyTexture& c = *reinterpret_cast<const CmdCopyTexture*>( p );
                auto location = []( const WireLocation& w ) {
                    Rhi::TextureCopyLocation l = {};
                    l.pResource = Res( w.Resource );
                    l.Type = static_cast<D3D12_TEXTURE_COPY_TYPE>( w.Type );
                    if ( l.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ) l.PlacedFootprint = w.Footprint;
                    else l.SubresourceIndex = w.Subresource;
                    return l;
                };
                const Rhi::TextureCopyLocation dst = location( c.Dst ), src = location( c.Src );
                list->CopyTextureRegion( &dst, c.X, c.Y, c.Z, &src, c.HasBox ? &c.Box : nullptr );
                break;
            }
            case Cmd::BeginEvent: {
                const wchar_t* text = reinterpret_cast<const wchar_t*>( &h + 1 );
                char narrow[128] = {};
                wchar_t wide[128] = {};   // D3D12 wants the terminating zero, which is not sent
                memcpy( wide, text, std::min<uint32_t>( h.A, 127 ) * sizeof( wchar_t ) );
                for ( uint32_t i = 0; i < h.A && i < 127; ++i ) narrow[i] = static_cast<char>( text[i] );
                if ( GpuDebug::D3D12Gbv() ) {
                    std::lock_guard lock( g_ScopeNamesLock );
                    g_ScopeNames[D3D12Rhi::Native( list )].push_back( narrow );
                }
                list->BeginEvent( wide, std::min<uint32_t>( h.A, 127 ), narrow );
                break;
            }
            case Cmd::EndEvent: list->EndEvent(); break;
            case Cmd::BuildAs: {
                const CmdBuildAs& c = *reinterpret_cast<const CmdBuildAs*>( p );
                const auto* geometries = reinterpret_cast<const D3D12_RAYTRACING_GEOMETRY_DESC*>( &c + 1 );
                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d = {};
                d.Inputs = AsInputs( c.Inputs, geometries );
                d.DestAccelerationStructureData = c.Dest;
                d.SourceAccelerationStructureData = c.Source;
                d.ScratchAccelerationStructureData = c.Scratch;
                const bool bottom = d.Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                list->BuildRaytracingAccelerationStructure( d, h.A,
                    h.A ? reinterpret_cast<const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*>( geometries + ( bottom ? c.Inputs.NumDescs : 0 ) ) : nullptr );
                break;
            }
            case Cmd::CopyAs: {
                const CmdCopyAs& c = *reinterpret_cast<const CmdCopyAs*>( p );
                list->CopyRaytracingAccelerationStructure( c.Dest, c.Source, static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE>( h.A ) );
                break;
            }
            case Cmd::Fsr: {
                const CmdFsr& c = *reinterpret_cast<const CmdFsr*>( p );
                Rhi::FsrDispatch d;
                d.Color = Res( c.Color );
                d.Depth = Res( c.Depth );
                d.Velocity = Res( c.Velocity );
                d.Reactive = Res( c.Reactive );
                d.Output = Res( c.Output );
                d.RenderWidth = c.RenderWidth;
                d.RenderHeight = c.RenderHeight;
                d.UpscaleWidth = c.UpscaleWidth;
                d.UpscaleHeight = c.UpscaleHeight;
                d.Sharpen = c.Sharpen;
                d.Reset = c.Reset;
                d.JitterX = c.JitterX;
                d.JitterY = c.JitterY;
                d.Sharpness = c.Sharpness;
                d.FrameTimeDelta = c.FrameTimeDelta;
                d.CameraFar = c.CameraFar;
                d.FovY = c.FovY;
                d.Camera = c.Camera;
                Rhi::FsrContext* context = g_Objects.Get<Rhi::FsrContext>( h.A );
                const int32_t result = HostDlss::Owns( context ) ? HostDlss::Dispatch( list, d, g_Frame ) : HostFsr::Dispatch( list, context, d );
                if ( result ) S->FsrResult.store( result, std::memory_order_relaxed );
                break;
            }
            case Cmd::FrameGen: {
                const CmdFrameGen& c = *reinterpret_cast<const CmdFrameGen*>( p );
                Rhi::Swapchain* swapchain = g_Objects.Get<Rhi::Swapchain>( h.A );
                if ( HostDlssFg::Owns( swapchain ) ) HostDlssFg::Prepare( list, Res( c.Depth ), Res( c.Velocity ), Res( c.Hudless ), c.View, g_Frame );
                else HostFrameGen::Prepare( list, swapchain, Res( c.Depth ), Res( c.Velocity ), Res( c.Hudless ), c.View );
                break;
            }
            case Cmd::AsBarrier: list->AccelerationStructureBarrier(); break;
            case Cmd::Timestamp: list->WriteTimestamp( g_Objects.Get<Rhi::QueryHeap>( h.A ), s.B ); break;
            case Cmd::ResolveTimestamps: {
                const CmdResolveTimestamps& c = *reinterpret_cast<const CmdResolveTimestamps*>( p );
                list->ResolveTimestamps( g_Objects.Get<Rhi::QueryHeap>( h.A ), c.First, c.Count, Res( c.Dst ), c.Offset );
                break;
            }
            default: Fail( std::format( "unknown command {}", static_cast<uint32_t>( h.Id ) ) );
            }
            p = next;
        }
    }

    // ---- Calls ------------------------------------------------------------------------------------

    template <typename T>
    HRESULT Keep( HRESULT hr, uint32_t id, T* object ) {
        if ( SUCCEEDED( hr ) ) g_Objects.Set( id, object );
        return hr;
    }

    /** The host's own buffer for a mirrored one; false: the GPU reads the shared memory instead. */
    bool CreateMirror( CallResource& c, HANDLE section, Rhi::Resource* shared ) {
        auto mirror = std::make_unique<Mirror>();
        const D3D12_HEAP_TYPE heap = shared ? D3D12_HEAP_TYPE_DEFAULT : D3D12_HEAP_TYPE_UPLOAD;
        HRESULT hr = g_Device->CreateResource( heap, &c.Desc, shared ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            mirror->Own.GetAddressOf(), 0 );
        const D3D12_RANGE noRead = {};
        if ( SUCCEEDED( hr ) && !shared ) hr = mirror->Own->Map( 0, &noRead, reinterpret_cast<void**>( &mirror->Mapped ) );
        if ( SUCCEEDED( hr ) && !( mirror->View = static_cast<const uint8_t*>( MapViewOfFile( section, FILE_MAP_READ, 0, 0, 0 ) ) ) ) hr = E_OUTOFMEMORY;
        if ( FAILED( hr ) ) {
            Logging::Wrn( "Render host: no own buffer for {} shared bytes (0x{:08X}); the GPU reads them directly.", c.Desc.Width, static_cast<uint32_t>( hr ) );
            return false;
        }
        mirror->Shared = shared;
        mirror->Bytes = static_cast<uint32_t>( c.Desc.Width );
        mirror->Last.resize( mirror->Bytes );
        c.GpuAddress = mirror->Own->GetGPUVirtualAddress();
        g_Objects.Set( c.Id, ComPtr<Rhi::Resource>( mirror->Own ).Detach() );
        std::lock_guard<std::mutex> lock( g_MirrorMutex );
        g_Mirrors.emplace( c.Id, std::move( mirror ) );
        return true;
    }

    /** A committed-size heap over the game's section and one buffer on it: both processes write the same pages. */
    HRESULT CreateSharedBuffer( CallResource& c ) {
        const HANDLE section = FromGame( c.Section );
        if ( !section ) return E_HANDLE;
        if ( c.Mirror && !g_VideoCopies && CreateMirror( c, section, nullptr ) ) { CloseHandle( section ); return S_OK; }
        ComPtr<ID3D12Device3> device3;
        ComPtr<ID3D12Heap> heap;
        HRESULT hr = g_Native->QueryInterface( IID_PPV_ARGS( device3.GetAddressOf() ) );
        if ( SUCCEEDED( hr ) ) hr = device3->OpenExistingHeapFromFileMapping( section, IID_PPV_ARGS( heap.GetAddressOf() ) );
        if ( FAILED( hr ) ) { CloseHandle( section ); Logging::Err( "Render host: OpenExistingHeapFromFileMapping of {} bytes failed (0x{:08X}).", c.SectionBytes, static_cast<uint32_t>( hr ) ); return hr; }
        D3D12_RESOURCE_DESC desc = c.Desc;
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        ComPtr<ID3D12Resource> buffer;
        hr = g_Native->CreatePlacedResource( heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS( buffer.GetAddressOf() ) );
        if ( FAILED( hr ) ) { CloseHandle( section ); Logging::Err( "Render host: a shared buffer of {} bytes was refused (0x{:08X}).", desc.Width, static_cast<uint32_t>( hr ) ); return hr; }
        // The heap lives as long as its buffer.
        static constexpr GUID kHeapGuid = { 0x6f1c2b0e, 0x4a51, 0x4d0f, { 0x9a, 0x35, 0x52, 0x48, 0x36, 0x34, 0x48, 0x50 } };
        buffer->SetPrivateDataInterface( kHeapGuid, heap.Get() );
        ComPtr<Rhi::Resource> shared = D3D12Rhi::WrapResource( buffer.Get() );
        const bool mirrored = c.Mirror && g_VideoCopies && CreateMirror( c, section, shared.Get() );
        CloseHandle( section );
        c.Mirror = mirrored;
        if ( mirrored ) return S_OK;
        c.GpuAddress = buffer->GetGPUVirtualAddress();
        g_Objects.Set( c.Id, shared.Detach() );
        return S_OK;
    }

    std::vector<uint8_t> ReadGame( const WireBlob& blob ) {
        std::vector<uint8_t> data( blob.Bytes );
        SIZE_T read = 0;
        if ( blob.Bytes && ( !ReadProcessMemory( g_Game, ULongToPtr( blob.Address ), data.data(), data.size(), &read ) || read != data.size() ) ) data.clear();
        return data;
    }

    HRESULT CreatePipeline( CallPipeline& c, bool compute ) {
        std::vector<uint8_t> code[5];
        D3D12_SHADER_BYTECODE shaders[5] = {};
        for ( int i = 0; i < 5; ++i ) {
            code[i] = ReadGame( c.Shaders[i] );
            if ( code[i].size() != c.Shaders[i].Bytes ) return E_FAIL;
            if ( !code[i].empty() ) shaders[i] = { code[i].data(), code[i].size() };
        }
        if ( c.Name[0] ) ShaderNames::Register( shaders[0].pShaderBytecode, shaders[0].BytecodeLength, c.Name );
        Rhi::RootSignature* rootSignature = g_Objects.Get<Rhi::RootSignature>( c.RootSignature );
        Rhi::PipelineState* pso = nullptr;
        if ( compute ) {
            Rhi::ComputePipelineStateDesc d = {};
            d.pRootSignature = rootSignature;
            d.CS = shaders[0];
            d.NodeMask = c.NodeMask;
            d.Flags = static_cast<D3D12_PIPELINE_STATE_FLAGS>( c.Flags );
            const HRESULT hr = g_Device->CreateComputePipelineState( &d, &pso );
            return Keep( hr, c.Id, pso );
        }
        D3D12_INPUT_ELEMENT_DESC elements[32];
        for ( uint32_t i = 0; i < c.NumElements; ++i ) {
            const WireInputElement& e = c.Elements[i];
            elements[i] = { e.Semantic, e.SemanticIndex, static_cast<DXGI_FORMAT>( e.Format ), e.InputSlot, e.Offset,
                static_cast<D3D12_INPUT_CLASSIFICATION>( e.SlotClass ), e.StepRate };
        }
        Rhi::GraphicsPipelineStateDesc d = {};
        d.pRootSignature = rootSignature;
        d.VS = shaders[0]; d.PS = shaders[1]; d.DS = shaders[2]; d.HS = shaders[3]; d.GS = shaders[4];
        d.BlendState = c.Blend;
        d.SampleMask = c.SampleMask;
        d.RasterizerState = c.Rasterizer;
        d.DepthStencilState = c.DepthStencil;
        d.InputLayout = { c.NumElements ? elements : nullptr, c.NumElements };
        d.IBStripCutValue = static_cast<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>( c.StripCut );
        d.PrimitiveTopologyType = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>( c.TopologyType );
        d.NumRenderTargets = c.NumRenderTargets;
        for ( int i = 0; i < 8; ++i ) d.RTVFormats[i] = static_cast<DXGI_FORMAT>( c.RtvFormats[i] );
        d.DSVFormat = static_cast<DXGI_FORMAT>( c.DsvFormat );
        d.SampleDesc = { c.SampleCount, c.SampleQuality };
        d.NodeMask = c.NodeMask;
        d.Flags = static_cast<D3D12_PIPELINE_STATE_FLAGS>( c.Flags );
        const HRESULT hr = g_Device->CreateGraphicsPipelineState( &d, &pso );
        return Keep( hr, c.Id, pso );
    }

    HRESULT CreateRootSignature( CallRootSignature& c ) {
        D3D12_ROOT_PARAMETER1 parameters[64] = {};
        for ( uint32_t i = 0; i < c.NumParameters; ++i ) {
            const WireRootParameter& w = c.Parameters[i];
            D3D12_ROOT_PARAMETER1& p = parameters[i];
            p.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>( w.Type );
            p.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>( w.Visibility );
            if ( p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ) p.Constants = { w.A, w.B, w.C };
            else if ( p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ) p.DescriptorTable = { w.B, c.Ranges + w.A };
            else p.Descriptor = { w.A, w.B, static_cast<D3D12_ROOT_DESCRIPTOR_FLAGS>( w.C ) };
        }
        const D3D12_ROOT_SIGNATURE_DESC1 desc = { c.NumParameters, c.NumParameters ? parameters : nullptr, c.NumSamplers, c.NumSamplers ? c.Samplers : nullptr,
            static_cast<D3D12_ROOT_SIGNATURE_FLAGS>( c.Flags ) };
        Rhi::RootSignature* rs = nullptr;
        const HRESULT hr = g_Device->CreateRootSignature( desc, c.Name, &rs, 0, nullptr );
        return Keep( hr, c.Id, rs );
    }

    HWND g_Window = nullptr;   // the game's, for the monitor it is on

    void PublishDlssFgLimits() {
        uint32_t most = 0, dynamic = 0;
        HostDlssFg::Limits( most, dynamic );
        S->DlssFgMax.store( most, std::memory_order_relaxed );
        S->DlssFgDynamic.store( dynamic, std::memory_order_relaxed );
    }

    /** The swapchain draws into a composition surface that the game shows on its window (the documented way across
        processes). -RENDERHOSTHWND presents on the window itself, to compare; neither falls back to the other. */
    HRESULT CreateSwapchain( CallSwapchain& c ) {
        Rhi::SwapchainDesc desc;
        desc.Window = g_Window = static_cast<HWND>( ULongToHandle( c.Window ) );
        desc.Width = c.Width;
        desc.Height = c.Height;
        desc.BufferCount = c.BufferCount;
        desc.Format = static_cast<DXGI_FORMAT>( c.Format );
        desc.Flags = c.Flags;
        Rhi::Swapchain* swapchain = nullptr;
        HRESULT hr = S_OK;
        const auto kind = static_cast<Rhi::FrameGen>( c.FrameGeneration );
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = c.Width;
        sd.Height = c.Height;
        sd.Format = desc.Format;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = c.BufferCount;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sd.Flags = c.Flags;
        bool usedSurface = !c.OnWindow;
        if ( c.OnWindow ) {
            if ( kind == Rhi::FrameGen::Dlss ) hr = HostDlssFg::CreateSwapchain( g_Device.Get(), g_Window, nullptr, sd, &swapchain, usedSurface );
            else hr = g_Device->CreateSwapchain( desc, &swapchain );
            if ( FAILED( hr ) ) { Logging::Err( "Render host: no swapchain on the game's window (0x{:08X}).", static_cast<uint32_t>( hr ) ); return hr; }
        } else {
            HANDLE surface = nullptr;
            ComPtr<IDXGIFactoryMedia> factory;
            ComPtr<IDXGISwapChain1> swapchain1;
            ComPtr<IDXGISwapChain3> swapchain3;
            hr = DCompositionCreateSurfaceHandle( COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &surface );
            if ( SUCCEEDED( hr ) && kind == Rhi::FrameGen::Fsr ) hr = HostFrameGen::CreateSwapchain( g_Device.Get(), g_Window, surface, sd, &swapchain );
            if ( SUCCEEDED( hr ) && kind == Rhi::FrameGen::Dlss ) hr = HostDlssFg::CreateSwapchain( g_Device.Get(), g_Window, surface, sd, &swapchain, usedSurface );
            if ( SUCCEEDED( hr ) && !swapchain ) hr = CreateDXGIFactory1( IID_PPV_ARGS( factory.GetAddressOf() ) );
            if ( SUCCEEDED( hr ) && !swapchain ) hr = factory->CreateSwapChainForCompositionSurfaceHandle( D3D12Rhi::Native( g_Device->GetDirectQueue() ), surface, &sd, nullptr, swapchain1.GetAddressOf() );
            if ( SUCCEEDED( hr ) && !swapchain ) hr = swapchain1.As( &swapchain3 );
            if ( SUCCEEDED( hr ) ) {
                if ( usedSurface ) c.Surface = ToGame( surface );
                if ( !swapchain ) swapchain = D3D12Rhi::WrapSwapchain( HostDlss::HookPresent( swapchain3.Get() ).Get() ).Detach();
            }
            if ( surface ) CloseHandle( surface );
            if ( FAILED( hr ) ) { Logging::Err( "Render host: the composition swapchain failed (0x{:08X}).", static_cast<uint32_t>( hr ) ); return hr; }
        }
        c.BufferCount = swapchain->GetBufferCount();
        c.Index = swapchain->GetCurrentBackBufferIndex();
        if ( const HANDLE waitable = swapchain->GetFrameLatencyWaitableObject() ) {
            c.Waitable = ToGame( waitable );
            CloseHandle( waitable );
        }
        g_Objects.Set( c.Id, swapchain );
        constexpr const char* names[] = { "", " with FSR frame generation", " with DLSS frame generation" };
        Logging::Inf( "Render host: swapchain {}x{}, {} buffers, format {}, flags 0x{:x}, {}{}.", c.Width, c.Height, c.BufferCount, c.Format, c.Flags,
            c.Surface ? "composition surface" : "on the game's window", names[c.FrameGeneration] );
        return S_OK;
    }

    /** A composition swapchain has no containing output: the monitor under the game's window decides. */
    bool WindowOutputHdr( CallHdr& c ) {
        const HMONITOR monitor = MonitorFromWindow( g_Window, MONITOR_DEFAULTTONEAREST );
        ComPtr<IDXGIFactory1> factory;
        if ( FAILED( CreateDXGIFactory1( IID_PPV_ARGS( factory.GetAddressOf() ) ) ) ) return false;
        ComPtr<IDXGIAdapter1> adapter;
        for ( UINT a = 0; factory->EnumAdapters1( a, adapter.ReleaseAndGetAddressOf() ) == S_OK; ++a ) {
            ComPtr<IDXGIOutput> output;
            for ( UINT o = 0; adapter->EnumOutputs( o, output.ReleaseAndGetAddressOf() ) == S_OK; ++o ) {
                ComPtr<IDXGIOutput6> output6;
                DXGI_OUTPUT_DESC1 desc = {};
                if ( FAILED( output.As( &output6 ) ) || FAILED( output6->GetDesc1( &desc ) ) || desc.Monitor != monitor ) continue;
                c.MaxNits = desc.MaxLuminance;
                c.MinNits = desc.MinLuminance;
                c.MaxFullFrameNits = desc.MaxFullFrameLuminance;
                return desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            }
        }
        return false;
    }

    std::mutex g_StorageMutex;
    std::unique_ptr<DirectStorageQueue> g_Storage;

    bool Ordered( CallKind kind ) { return kind >= CallKind::CreateCommandList; }

    HRESULT Answer( CallKind kind, void* payload ) {
        auto swapchainOf = []( uint32_t id ) { return g_Objects.Get<Rhi::Swapchain>( id ); };
        CallResource& resource = *static_cast<CallResource*>( payload );
        CallList& list = *static_cast<CallList*>( payload );
        CallHdr& hdr = *static_cast<CallHdr*>( payload );
        CallSwapchain& chain = *static_cast<CallSwapchain*>( payload );
        switch ( kind ) {
        case CallKind::CreateResource:
        case CallKind::CreatePlacedRenderTarget: {
            Rhi::Resource* r = nullptr;
            const D3D12_CLEAR_VALUE* clear = resource.HasClear ? &resource.Clear : nullptr;
            const HRESULT hr = kind == CallKind::CreateResource
                ? g_Device->CreateResource( static_cast<D3D12_HEAP_TYPE>( resource.HeapType ), &resource.Desc, static_cast<D3D12_RESOURCE_STATES>( resource.InitialState ), clear, &r, resource.Flags )
                : g_Device->CreatePlacedRenderTarget( g_Objects.Get<Rhi::Heap>( resource.Heap ), resource.HeapOffset, &resource.Desc, clear, &r );
            if ( FAILED( hr ) ) return hr;
            resource.Desc = r->GetDesc();
            resource.GpuAddress = resource.Desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? r->GetGPUVirtualAddress() : 0;
            return Keep( hr, resource.Id, r );
        }
        case CallKind::CreateSharedBuffer: return CreateSharedBuffer( resource );
        case CallKind::CreateHeap: {
            CallHeap& c = *static_cast<CallHeap*>( payload );
            Rhi::Heap* heap = nullptr;
            const HRESULT hr = g_Device->CreateHeap( &c.Desc, &heap );
            return Keep( hr, c.Id, heap );
        }
        case CallKind::AllocationInfo: {
            CallAllocationInfo& c = *static_cast<CallAllocationInfo*>( payload );
            c.Info = g_Device->GetResourceAllocationInfo( c.Desc );
            return S_OK;
        }
        case CallKind::Footprints: {
            CallFootprints& c = *static_cast<CallFootprints*>( payload );
            UINT64 total = 0;
            g_Device->GetCopyableFootprints( &c.Desc, c.First, c.Count, c.BaseOffset, c.Layouts, c.NumRows, c.RowSizes, &total );
            c.TotalBytes = total;
            return S_OK;
        }
        case CallKind::CreateDescriptorHeap: {
            CallDescriptorHeap& c = *static_cast<CallDescriptorHeap*>( payload );
            Rhi::DescriptorHeap* heap = nullptr;
            const HRESULT hr = g_Device->CreateDescriptorHeap( &c.Desc, &heap );
            if ( FAILED( hr ) ) return hr;
            std::lock_guard<std::mutex> lock( g_RangeMutex );
            const uint32_t at = g_RangeCount.load();
            if ( at >= _countof( g_Ranges ) ) Fail( "too many descriptor heaps" );
            g_Ranges[at] = { c.ClientBase, c.Desc.NumDescriptors, g_Device->GetDescriptorHandleIncrementSize( c.Desc.Type ),
                heap->GetCPUDescriptorHandleForHeapStart().ptr,
                ( c.Desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ) ? heap->GetGPUDescriptorHandleForHeapStart().ptr : 0 };
            g_RangeCount.store( at + 1, std::memory_order_release );
            return Keep( hr, c.Id, heap );
        }
        case CallKind::CreateRootSignature: return CreateRootSignature( *static_cast<CallRootSignature*>( payload ) );
        case CallKind::CreateGraphicsPipeline: return CreatePipeline( *static_cast<CallPipeline*>( payload ), false );
        case CallKind::CreateComputePipeline: return CreatePipeline( *static_cast<CallPipeline*>( payload ), true );
        case CallKind::CreateCommandSignature: {
            CallCommandSignature& c = *static_cast<CallCommandSignature*>( payload );
            const D3D12_COMMAND_SIGNATURE_DESC desc = { c.ByteStride, c.NumArguments, c.Arguments, c.NodeMask };
            Rhi::CommandSignature* signature = nullptr;
            const HRESULT hr = g_Device->CreateCommandSignature( &desc, g_Objects.Get<Rhi::RootSignature>( c.RootSignature ), &signature );
            return Keep( hr, c.Id, signature );
        }
        case CallKind::CreateAllocator: {
            Rhi::CommandAllocator* allocator = nullptr;
            const HRESULT hr = g_Device->CreateCommandAllocator( static_cast<D3D12_COMMAND_LIST_TYPE>( list.Type ), &allocator );
            return Keep( hr, list.Id, allocator );
        }
        case CallKind::CreateFence: {
            CallFence& c = *static_cast<CallFence*>( payload );
            Rhi::Fence* fence = nullptr;
            const HRESULT hr = g_Device->CreateFence( c.Initial, &fence );
            if ( FAILED( hr ) ) return hr;
            std::lock_guard<std::mutex> lock( g_FenceMutex );
            g_Fences[c.Slot] = fence;
            g_FenceCount = std::max( g_FenceCount, c.Slot + 1 );
            return Keep( hr, c.Id, fence );
        }
        case CallKind::SampleCounts: {
            CallSampleCounts& c = *static_cast<CallSampleCounts*>( payload );
            c.Mask = g_Device->GetSupportedSampleCounts( static_cast<DXGI_FORMAT>( c.Format ), c.DepthStencil != 0 );
            return S_OK;
        }
        case CallKind::CreateTimestampHeap: {
            CallTimestampHeap& c = *static_cast<CallTimestampHeap*>( payload );
            Rhi::QueryHeap* heap = nullptr;
            UINT64 frequency = 0;
            const HRESULT hr = g_Device->CreateTimestampHeap( c.Count, &heap, &frequency );
            c.Frequency = frequency;
            return Keep( hr, c.Id, heap );
        }
        case CallKind::CreateReservedResource: {
            Rhi::Resource* r = nullptr;
            const HRESULT hr = g_Device->CreateReservedResource( &resource.Desc, static_cast<D3D12_RESOURCE_STATES>( resource.InitialState ), &r );
            if ( SUCCEEDED( hr ) ) resource.Desc = r->GetDesc();
            return Keep( hr, resource.Id, r );
        }
        case CallKind::ResourceTiling: {
            CallTiling& c = *static_cast<CallTiling*>( payload );
            g_Device->GetResourceTiling( Res( c.Resource ), &c.NumTiles, &c.Packed, &c.Shape, &c.NumTilings, c.Tilings );
            return S_OK;
        }
        case CallKind::PrebuildInfo: {
            CallPrebuildInfo& c = *static_cast<CallPrebuildInfo*>( payload );
            const std::vector<uint8_t> geometries = ReadGame( c.Geometries );
            if ( geometries.size() != c.Geometries.Bytes ) return E_FAIL;
            g_Device->GetRaytracingAccelerationStructurePrebuildInfo( AsInputs( c.Inputs, reinterpret_cast<const D3D12_RAYTRACING_GEOMETRY_DESC*>( geometries.data() ) ), c.Info );
            return S_OK;
        }
        case CallKind::MemoryReport: {
            CallMemoryReport& c = *static_cast<CallMemoryReport*>( payload );
            strncpy_s( c.Result, GpuMemoryReport::Write( c.Path ).c_str(), _TRUNCATE );
            return S_OK;
        }
        case CallKind::StorageInit: {
            wchar_t exe[MAX_PATH] = {};
            GetModuleFileNameW( nullptr, exe, MAX_PATH );
            const std::wstring path( exe );
            std::lock_guard<std::mutex> lock( g_StorageMutex );
            g_Storage = std::make_unique<DirectStorageQueue>();
            if ( g_Storage->Init( g_Native, path.substr( 0, path.find_last_of( L'\\' ) + 1 ) + L"GD3D11\\DirectStorage\\" ) ) return S_OK;
            g_Storage.reset();
            return E_NOTIMPL;
        }
        case CallKind::StorageLoad: {
            CallStorageLoad& c = *static_cast<CallStorageLoad*>( payload );
            const std::vector<uint8_t> requests = ReadGame( c.Requests );
            if ( requests.size() != c.Requests.Bytes ) return E_FAIL;
            std::lock_guard<std::mutex> lock( g_StorageMutex );
            return g_Storage->Load( c.Path, D3D12Rhi::Native( Res( c.Resource ) ), reinterpret_cast<const DirectStorageQueue::Request*>( requests.data() ),
                static_cast<uint32_t>( requests.size() / sizeof( DirectStorageQueue::Request ) ), c.Value );
        }
        case CallKind::StorageSubmit: {
            std::lock_guard<std::mutex> lock( g_StorageMutex );
            g_Storage->Submit();
            return S_OK;
        }
        case CallKind::StoragePoll: {
            CallStoragePoll& c = *static_cast<CallStoragePoll*>( payload );
            std::lock_guard<std::mutex> lock( g_StorageMutex );
            g_Storage->Poll( c.Oldest, c.Status );
            return S_OK;
        }
        case CallKind::HdrOutput: hdr.Ok = g_Device->GetHdrOutput( hdr.MaxNits, hdr.MinNits, hdr.MaxFullFrameNits ); return S_OK;
        case CallKind::CreateCommandList: {
            Rhi::CommandList* commands = nullptr;
            const HRESULT hr = g_Device->CreateCommandList( static_cast<D3D12_COMMAND_LIST_TYPE>( list.Type ), g_Objects.Get<Rhi::CommandAllocator>( list.Allocator ),
                g_Objects.Get<Rhi::PipelineState>( list.Pso ), &commands );
            return Keep( hr, list.Id, commands );
        }
        case CallKind::CreateSwapchain: return CreateSwapchain( chain );
        case CallKind::SwapchainBuffer: {
            Rhi::Resource* buffer = nullptr;
            const HRESULT hr = swapchainOf( chain.Id )->GetBuffer( chain.Index, &buffer );
            if ( SUCCEEDED( hr ) ) chain.Desc = buffer->GetDesc();
            return Keep( hr, chain.BufferId, buffer );
        }
        case CallKind::SwapchainResize: {
            Rhi::Swapchain* swapchain = swapchainOf( chain.Id );
            const HRESULT hr = swapchain->ResizeBuffers( chain.BufferCount, chain.Width, chain.Height, static_cast<DXGI_FORMAT>( chain.Format ), chain.Flags );
            if ( FAILED( hr ) ) Logging::Err( "Render host: ResizeBuffers {}x{} failed (0x{:08X}).", chain.Width, chain.Height, static_cast<uint32_t>( hr ) );
            chain.BufferCount = swapchain->GetBufferCount();
            chain.Index = swapchain->GetCurrentBackBufferIndex();
            return hr;
        }
        case CallKind::SwapchainLatency: return swapchainOf( chain.Id )->SetMaximumFrameLatency( chain.MaxLatency );
        case CallKind::SwapchainHdr: hdr.Ok = swapchainOf( hdr.Swapchain )->SetHdr10( hdr.HasMetadata ? &hdr.Metadata : nullptr ); return S_OK;
        case CallKind::SwapchainOutputHdr: hdr.Ok = WindowOutputHdr( hdr ); return S_OK;
        case CallKind::Drain: return S_OK;
        case CallKind::MaterialSampler: return g_Device->SetMaterialSampler( *static_cast<const D3D12_STATIC_SAMPLER_DESC*>( payload ) ) ? S_OK : E_FAIL;
        case CallKind::CreateFsr: {
            CallFsr& c = *static_cast<CallFsr*>( payload );
            const Rhi::FsrContextDesc desc = { c.Version, c.RenderWidth, c.RenderHeight, c.UpscaleWidth, c.UpscaleHeight };
            Rhi::FsrContext* context = nullptr;
            const HRESULT hr = desc.Version == Rhi::kDlssVersion ? HostDlss::Create( desc, &context ) : HostFsr::Create( g_Device.Get(), desc, &context );
            S->FsrResult.store( 0 );
            return Keep( hr, c.Id, context );
        }
        }
        Fail( std::format( "unknown call {}", static_cast<uint32_t>( kind ) ) );
    }

    HANDLE g_DoneEvents[kCallSlots], g_RequestEvents[kCallSlots];

    void Serve( uint32_t index ) {
        CallSlot& slot = S->Slots[index];
        slot.Result = Answer( slot.Kind, slot.Payload );
        slot.State.store( CALL_DONE, std::memory_order_seq_cst );
        if ( slot.GameSleeping.load( std::memory_order_seq_cst ) && slot.GameSleeping.exchange( 0 ) ) SetEvent( g_DoneEvents[index] );
    }

    void ServeSlot( uint32_t index ) {
        CallSlot& slot = S->Slots[index];
        auto requested = [&] { return slot.State.load( std::memory_order_seq_cst ) == CALL_REQUESTED && !Ordered( slot.Kind ); };
        for ( ;; ) {
            for ( int i = 0; i < 1000 && !requested(); ++i ) YieldProcessor();
            while ( !requested() ) {
                slot.HostSleeping.store( 1, std::memory_order_seq_cst );
                if ( requested() ) break;
                WaitForSingleObject( g_RequestEvents[index], INFINITE );
            }
            slot.HostSleeping.store( 0, std::memory_order_relaxed );
            Serve( index );
        }
    }

    /** Beside the replay thread, which may still be submitting the frame before. */
    void ServeInputWait() {
        SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_HIGHEST );
        const HANDLE ask = FromGame( S->AntiLagAskEvent ), done = FromGame( S->AntiLagDoneEvent );
        for ( ;; ) {
            WaitForSingleObject( ask, INFINITE );
            const uint32_t asked = S->AntiLagAsked.load( std::memory_order_acquire );
            const uint32_t mode = S->LowLatency.load( std::memory_order_relaxed );
            if ( HostReflex::Available() ) HostReflex::BeforeInput( mode, S->InputFrame.load( std::memory_order_relaxed ) );
            else HostAntiLag::BeforeInput( mode != 0 );
            S->AntiLagDone.store( asked, std::memory_order_release );
            SetEvent( done );
        }
    }

    // ---- The stream -------------------------------------------------------------------------------

    void Handle( const MsgHeader& h ) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>( &h );
        auto queueOf = []( uint32_t index ) { return index ? g_Device->GetCopyQueue() : g_Device->GetDirectQueue(); };
        switch ( h.Id ) {
        case Op::Pad: return;
        case Op::ListChunk: Replay( reinterpret_cast<const MsgList*>( p )->List, p + sizeof( MsgList ), p + h.Bytes ); return;
        case Op::ListReset: {
            const MsgList& m = *reinterpret_cast<const MsgList*>( p );
            std::erase_if( g_Tokens, [&]( const SplitToken& t ) { return t.List == m.List; } );
            if ( GpuDebug::D3D12Gbv() ) {
                std::lock_guard lock( g_ScopeNamesLock );
                g_ScopeNames[D3D12Rhi::Native( g_Objects.Get<Rhi::CommandList>( m.List ) )].clear();
            }
            const HRESULT hr = g_Objects.Get<Rhi::CommandList>( m.List )->Reset( g_Objects.Get<Rhi::CommandAllocator>( m.Allocator ), g_Objects.Get<Rhi::PipelineState>( m.Pso ) );
            if ( FAILED( hr ) ) Logging::Err( "Render host: command list Reset failed (0x{:08X}).", static_cast<uint32_t>( hr ) );
            return;
        }
        case Op::ListClose: {
            const HRESULT hr = g_Objects.Get<Rhi::CommandList>( reinterpret_cast<const MsgList*>( p )->List )->Close();
            if ( FAILED( hr ) ) Logging::Err( "Render host: command list Close failed (0x{:08X}).", static_cast<uint32_t>( hr ) );
            return;
        }
        case Op::AllocatorReset: {
            const HRESULT hr = g_Objects.Get<Rhi::CommandAllocator>( reinterpret_cast<const MsgAllocator*>( p )->Allocator )->Reset();
            if ( FAILED( hr ) ) Logging::Err( "Render host: command allocator Reset failed (0x{:08X}).", static_cast<uint32_t>( hr ) );
            return;
        }
        case Op::Execute: {
            const MsgExecute& m = *reinterpret_cast<const MsgExecute*>( p );
            Rhi::CommandList* lists[18];
            uint32_t count = 0;
            Rhi::Fence* fence = m.Fence ? g_Objects.Get<Rhi::Fence>( m.Fence ) : nullptr;
            const bool mirrored = m.Queue == 0 && S->Caps.MirroredReads;
            const uint64_t copyValue = fence || !mirrored ? m.Value : ++g_CopyFenceValue;
            if ( mirrored )
                if ( Rhi::CommandList* copies = UpdateMirrors( fence ? fence : g_CopyFence.Get(), copyValue ) ) lists[count++] = copies;
            for ( uint32_t i = 0; i < m.Count; ++i ) lists[count++] = g_Objects.Get<Rhi::CommandList>( m.Lists[i] );
            if ( !fence ) {
                queueOf( m.Queue )->ExecuteCommandLists( count, lists );
                if ( mirrored ) queueOf( m.Queue )->Signal( g_CopyFence.Get(), copyValue );
                return;
            }
            if ( m.Queue == 0 ) {
                std::lock_guard<std::mutex> lock( g_FenceMutex );
                g_Submits.push_back( { fence, m.Value, Qpc() } );
                g_LastSubmit = { fence, m.Value, 0 };
            }
            queueOf( m.Queue )->ExecuteCommandListsAndSignal( count, lists, fence, m.Value );
            WatchValue( fence, m.Value );
            return;
        }
        case Op::Written: {
            const MsgWritten& m = *reinterpret_cast<const MsgWritten*>( p );
            const WireRange* ranges = reinterpret_cast<const WireRange*>( &m + 1 );
            g_WrittenRanges.insert( g_WrittenRanges.end(), ranges, ranges + m.Count );
            return;
        }
        case Op::Signal:
        case Op::Wait: {
            const MsgFence& m = *reinterpret_cast<const MsgFence*>( p );
            Rhi::Fence* fence = g_Objects.Get<Rhi::Fence>( m.Fence );
            if ( h.Id == Op::Wait ) { queueOf( m.Queue )->Wait( fence, m.Value ); return; }
            queueOf( m.Queue )->Signal( fence, m.Value );
            WatchValue( fence, m.Value );
            return;
        }
        case Op::SetEvent: {
            const MsgFence& m = *reinterpret_cast<const MsgFence*>( p );
            Rhi::Fence* fence = g_Objects.Get<Rhi::Fence>( m.Fence );
            {
                std::lock_guard<std::mutex> lock( g_FenceMutex );
                uint32_t slot = 0;
                while ( slot < g_FenceCount && g_Fences[slot].Get() != fence ) ++slot;
                if ( const HANDLE event = FromGame( m.Event ) ) g_Pending.push_back( { slot, m.Value, event } );
            }
            WatchValue( fence, m.Value );
            return;
        }
        case Op::Srv: { const MsgSrv& m = *reinterpret_cast<const MsgSrv*>( p ); g_Device->CreateShaderResourceView( Res( m.Resource ), m.HasDesc ? &m.Desc : nullptr, Cpu( m.Dest ) ); return; }
        case Op::Uav: { const MsgUav& m = *reinterpret_cast<const MsgUav*>( p ); g_Device->CreateUnorderedAccessView( Res( m.Resource ), Res( m.Counter ), m.HasDesc ? &m.Desc : nullptr, Cpu( m.Dest ) ); return; }
        case Op::Rtv: { const MsgRtv& m = *reinterpret_cast<const MsgRtv*>( p ); g_Device->CreateRenderTargetView( Res( m.Resource ), m.HasDesc ? &m.Desc : nullptr, g_Rtvs.At( m.View ) ); return; }
        case Op::Dsv: { const MsgDsv& m = *reinterpret_cast<const MsgDsv*>( p ); g_Device->CreateDepthStencilView( Res( m.Resource ), m.HasDesc ? &m.Desc : nullptr, g_Dsvs.At( m.View ) ); return; }
        case Op::Cbv: { const MsgCbv& m = *reinterpret_cast<const MsgCbv*>( p ); g_Device->CreateConstantBufferView( m.HasDesc ? &m.Desc : nullptr, Cpu( m.Dest ) ); return; }
        case Op::Destroy: {
            const uint32_t id = reinterpret_cast<const MsgObject*>( p )->Object;
            {
                std::lock_guard<std::mutex> lock( g_MirrorMutex );
                g_Mirrors.erase( id );
            }
            g_Objects.Release( id );
            return;
        }
        case Op::Name: {
            const MsgObject& m = *reinterpret_cast<const MsgObject*>( p );
            wchar_t name[128] = {};
            memcpy( name, &m + 1, std::min<size_t>( m.Length, 127 ) * sizeof( wchar_t ) );
            g_Objects.Get<Rhi::Object>( m.Object )->SetName( name );
            if ( g_VerifyMirrors ) {
                std::lock_guard<std::mutex> lock( g_MirrorMutex );
                if ( const auto it = g_Mirrors.find( m.Object ); it != g_Mirrors.end() ) it->second->Name.assign( name, name + wcslen( name ) );
            }
            return;
        }
        case Op::Present: {
            const MsgPresent& m = *reinterpret_cast<const MsgPresent*>( p );
            Rhi::Swapchain* swapchain = g_Objects.Get<Rhi::Swapchain>( m.Swapchain );
            S->PresentLagTicks.fetch_add( Qpc() - m.Qpc, std::memory_order_relaxed );
            if ( m.InputQpc ) {
                std::lock_guard<std::mutex> lock( g_FenceMutex );
                if ( g_LastSubmit.Fence ) g_InputLags.push_back( { g_LastSubmit.Fence, g_LastSubmit.Value, m.InputQpc } );
            }
            HostAntiLag::EndOfFrame();
            HostReflex::BeforePresent( g_Frame );
            const HRESULT hr = swapchain->Present( m.SyncInterval, m.Flags );
            HostReflex::AfterPresent( g_Frame++ );
            if ( HostDlssFg::Owns( swapchain ) ) PublishDlssFgLimits();
            S->ShownPictures.store( HostFrameGen::Shown() + HostDlssFg::Shown(), std::memory_order_relaxed );
            S->PresentResult.store( hr );
            S->Presents.fetch_add( 1, std::memory_order_relaxed );
            if ( FAILED( hr ) ) Logging::Err( "Render host: Present failed (0x{:08X}).", static_cast<uint32_t>( hr ) );
            else if ( swapchain->GetCurrentBackBufferIndex() != m.ExpectedNext && S->IndexMismatches.fetch_add( 1 ) < 5 )
                Logging::Err( "Render host: back buffer {} follows, the game expects {}.", swapchain->GetCurrentBackBufferIndex(), m.ExpectedNext );
            return;
        }
        case Op::TileMappings: {
            const MsgTileMappings& m = *reinterpret_cast<const MsgTileMappings*>( p );
            const uint8_t* at = reinterpret_cast<const uint8_t*>( &m + 1 );
            auto take = [&]( bool there, size_t bytes ) { const void* data = there ? at : nullptr; if ( there ) at += bytes; return data; };
            const auto* coords = static_cast<const D3D12_TILED_RESOURCE_COORDINATE*>( take( true, m.Regions * sizeof( D3D12_TILED_RESOURCE_COORDINATE ) ) );
            const auto* sizes = static_cast<const D3D12_TILE_REGION_SIZE*>( take( m.HasSizes, m.Regions * sizeof( D3D12_TILE_REGION_SIZE ) ) );
            const auto* flags = static_cast<const D3D12_TILE_RANGE_FLAGS*>( take( m.HasFlags, m.Ranges * 4 ) );
            const auto* offsets = static_cast<const UINT*>( take( m.HasOffsets, m.Ranges * 4 ) );
            queueOf( m.Queue )->UpdateTileMappings( Res( m.Resource ), m.Regions, coords, sizes, g_Objects.Get<Rhi::Heap>( m.Heap ), m.Ranges, flags, offsets,
                static_cast<const UINT*>( take( true, m.Ranges * 4 ) ) );
            return;
        }
        case Op::RenderStart: HostReflex::RenderStart( g_Frame ); return;
        case Op::Call: Serve( reinterpret_cast<const MsgCall*>( p )->Slot ); return;
        case Op::Bye:
            Logging::Inf( "Render host: the game is done; {} objects were still alive.", g_Objects.Live() );
            Logging::Shutdown();
            TerminateProcess( GetCurrentProcess(), 0 );   // the GPU is idle, and the game waits for this
            return;
        }
        Fail( std::format( "unknown message {}", static_cast<uint32_t>( h.Id ) ) );
    }

    void ReplayStream() {
        SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL );
        const HANDLE ringEvent = FromGame( S->RingEvent );
        LARGE_INTEGER freq;
        QueryPerformanceFrequency( &freq );
        const int64_t spin = freq.QuadPart / 50000;   // 20 us
        uint64_t tail = 0;
        for ( ;; ) {
            if ( S->Head.load( std::memory_order_acquire ) == tail ) {
                const int64_t start = Qpc();
                while ( S->Head.load( std::memory_order_acquire ) == tail && Qpc() - start < spin ) YieldProcessor();
                while ( S->Head.load( std::memory_order_seq_cst ) == tail ) {
                    S->HostSleeping.store( 1, std::memory_order_seq_cst );
                    if ( S->Head.load( std::memory_order_seq_cst ) != tail ) break;
                    WaitForSingleObject( ringEvent, INFINITE );
                    S->Wakes.fetch_add( 1, std::memory_order_relaxed );
                }
                S->HostSleeping.store( 0, std::memory_order_relaxed );
            }
            const int64_t busy = Qpc();
            for ( const uint64_t head = S->Head.load( std::memory_order_acquire ); tail < head; ) {
                const MsgHeader& h = *reinterpret_cast<const MsgHeader*>( S->Ring + tail % kRingBytes );
                const uint32_t bytes = h.Bytes;
                if ( bytes < sizeof( MsgHeader ) || bytes > head - tail ) Fail( "the stream is damaged" );
                Handle( h );
                tail += bytes;
                S->Tail.store( tail, std::memory_order_release );
            }
            S->ReplayTicks.fetch_add( Qpc() - busy, std::memory_order_relaxed );
        }
    }

    LONG WINAPI OnCrash( EXCEPTION_POINTERS* e ) {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCSTR>( e->ExceptionRecord->ExceptionAddress ), &module );
        if ( module ) GetModuleFileNameA( module, name, MAX_PATH );
        Logging::Err( "Render host crashed: 0x{:08X} at {}+0x{:x}.", static_cast<uint32_t>( e->ExceptionRecord->ExceptionCode ), static_cast<const char*>( name ),
            reinterpret_cast<uintptr_t>( e->ExceptionRecord->ExceptionAddress ) - reinterpret_cast<uintptr_t>( module ) );
        Logging::Shutdown();
        TerminateProcess( GetCurrentProcess(), e->ExceptionRecord->ExceptionCode );
        return EXCEPTION_EXECUTE_HANDLER;
    }
}

int main( int argc, char** argv ) {
    SetUnhandledExceptionFilter( OnCrash );
    SetProcessDpiAwarenessContext( DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 );
    Logging::ClearFile();
    if ( argc < 3 ) Fail( "this program is started by the game (-GRENDERHOST)" );
    const HANDLE section = ULongToHandle( strtoul( argv[1], nullptr, 10 ) );
    g_Game = ULongToHandle( strtoul( argv[2], nullptr, 10 ) );
    S = static_cast<Shared*>( MapViewOfFile( section, FILE_MAP_ALL_ACCESS, 0, 0, 0 ) );
    if ( !S ) Fail( "the shared memory can't be mapped" );
    if ( S->Magic != kMagic || S->Version != kVersion || S->Bytes != sizeof( Shared )
        || strncmp( S->BuildId, RENDER_HOST_BUILD_ID, sizeof( S->BuildId ) ) != 0 ) {
        Logging::Err( "Render host stops: it is build {}, ddraw.dll is another one.", RENDER_HOST_BUILD_ID );
        Logging::Shutdown();
        if ( S->Magic == kMagic ) S->State.store( HOST_WRONG_BUILD );   // the fields up to State never move
        return 4;
    }
    std::thread( [] { WaitForSingleObject( g_Game, INFINITE ); Logging::Inf( "Render host: the game ended." ); Logging::Shutdown(); TerminateProcess( GetCurrentProcess(), 0 ); } ).detach();

    g_Device = D3D12Rhi::CreateDevice();
    if ( !g_Device ) Fail( "no D3D12 device" );
    g_Native = D3D12Rhi::NativeDevice( g_Device.Get() );
    g_Rtvs.Init( D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvPool );
    g_Dsvs.Init( D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvPool );
    Rhi::Caps caps = g_Device->GetCaps();
    // -RENDERHOSTSHARED: the GPU reads the shared memory itself, for comparison.
    caps.MirroredReads = !GpuDebug::CommandLineHas( "-RENDERHOSTSHARED" );
    caps.FrameGeneration = HostFrameGen::Available() && !GpuDebug::CommandLineHas( "-RENDERHOSTHWND" );
    caps.Dlss = HostDlss::Load( g_Device.Get() );
    caps.Reflex = HostReflex::Available();
    caps.DlssFrameGeneration = HostDlssFg::State();
    PublishDlssFgLimits();
    caps.AntiLag2 = HostAntiLag::Init( g_Native );
    g_VideoCopies = GpuDebug::CommandLineHas( "-RENDERHOSTVRAM" );
    g_VerifyMirrors = GpuDebug::CommandLineHas( "-RENDERHOSTVERIFY" );
    if ( FAILED( g_Device->CreateFence( 0, g_CopyFence.GetAddressOf() ) ) ) Fail( "no fence" );
    S->Caps = caps;
    Logging::Inf( "Render host: the GPU reads the per-frame buffers {}.", !caps.MirroredReads ? "straight from the memory shared with the game (-RENDERHOSTSHARED)"
        : g_VideoCopies ? "from copies in video memory (-RENDERHOSTVRAM)" : "from the host's own upload buffers (-RENDERHOSTSHARED: from the shared memory)" );
    strncpy_s( S->Description, g_Device->GetDescription(), _TRUNCATE );

    g_FenceEvent = CreateEventW( nullptr, FALSE, FALSE, nullptr );
    std::thread( WatchFences ).detach();
    for ( uint32_t i = 0; i < kCallSlots; ++i ) {
        g_RequestEvents[i] = FromGame( S->Slots[i].RequestEvent );
        g_DoneEvents[i] = FromGame( S->Slots[i].DoneEvent );
        std::thread( ServeSlot, i ).detach();
    }
    if ( caps.AntiLag2 || caps.Reflex ) std::thread( ServeInputWait ).detach();
    Logging::Inf( "Render host ready." );
    S->State.store( HOST_READY );
    ReplayStream();
}
