#include "../pch.h"
#include "RenderHostClient.h"
#include "RenderHostProtocol.h"
#include "RenderHostBuildId.h"
#include "../AutomationInput.h"
#include "../Engine.h"
#include "../RHI/GpuDebug.h"
#include "../RHI/ShaderNames.h"
// The project targets Windows 7; DirectComposition (loaded at run time) needs the Windows 8 declarations.
#pragma push_macro( "NTDDI_VERSION" )
#undef NTDDI_VERSION
#define NTDDI_VERSION 0x06030000
#include <dcomp.h>
#pragma pop_macro( "NTDDI_VERSION" )
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>

using Microsoft::WRL::ComPtr;
using namespace RenderHostWire;

namespace {
    constexpr uint32_t kSrvHandleBase = 0x00100000u;    // slot 0 of the first shader-visible heap
    constexpr uint32_t kViewHandleBase = 0x80000000u;   // RTV/DSV handles: an index into g_ViewIds
    constexpr uint32_t kMaxViewSlots = 65536;
    constexpr uint64_t kViewRetireFrames = 8;

    uint32_t U32( HANDLE h ) { return static_cast<uint32_t>( HandleToULong( h ) ); }
    /** The host's clock: kernel32's QueryPerformanceCounter is replaced in the game and counts from another start. */
    int64_t Qpc() {
        using Fn = BOOL( WINAPI* )( LARGE_INTEGER* );
        static const Fn s_query = reinterpret_cast<Fn>( GetProcAddress( GetModuleHandleA( "ntdll.dll" ), "RtlQueryPerformanceCounter" ) );
        LARGE_INTEGER t = {};
        if ( s_query ) s_query( &t ); else QueryPerformanceCounter( &t );
        return t.QuadPart;
    }

    struct Stats {
        std::atomic<uint64_t> StreamBytes{ 0 }, Messages{ 0 }, Commands{ 0 }, Presents{ 0 };
        std::atomic<uint64_t> Calls{ 0 }, OrderedCalls{ 0 }, CallTicks{ 0 }, RingFullTicks{ 0 };
        std::atomic<uint64_t> SharedBuffers{ 0 }, SharedBytes{ 0 }, MappedBytes{ 0 };
        std::atomic<uint64_t> KindCount[40] = {};
    };
    Stats g_Stats;

    // ---- Connection -------------------------------------------------------------------------------

    class Connection {
    public:
        bool Start( std::string& error );

        /** Ends the game: the picture lives in a process that is gone. */
        [[noreturn]] void Fatal( const char* what ) {
            static std::atomic<bool> s_once{ false };
            if ( s_once.exchange( true ) ) Sleep( INFINITE );
            DWORD code = 0;
            GetExitCodeProcess( m_Process, &code );
            ForwardLog();
            Logging::Err( "Render host: {} (exit code 0x{:08X}). See System\\GD3D11\\RenderHost\\RenderHost.log.", what, static_cast<uint32_t>( code ) );
            Logging::Shutdown();
            if ( !AutomationInput::IsActive() )
                MessageBoxA( nullptr, ( std::string( "The 64-bit render process stopped: " ) + what
                    + ".\n\nSee System\\GD3D11\\RenderHost\\RenderHost.log.\nThe game will now close." ).c_str(), "GD3D11", MB_OK | MB_ICONERROR | MB_TOPMOST );
            TerminateProcess( GetCurrentProcess(), 4 );
            Sleep( INFINITE );
        }

        /** Copies new warnings and errors of RenderHost.log (debug layer, GPU-based validation) into Log.txt. */
        void ForwardLog() {
            std::lock_guard<std::mutex> lock( m_LogMutex );
            FILE* file = m_LogPath.empty() ? nullptr : _fsopen( m_LogPath.c_str(), "rb", _SH_DENYNO );
            if ( !file ) return;
            fseek( file, m_LogRead, SEEK_SET );
            char buffer[4096];
            while ( const size_t n = fread( buffer, 1, sizeof( buffer ), file ) ) {
                m_LogRead += static_cast<long>( n );
                m_LogRest.append( buffer, n );
            }
            fclose( file );
            size_t at = 0;
            for ( size_t end; ( end = m_LogRest.find( '\n', at ) ) != std::string::npos; at = end + 1 ) {
                const std::string_view line( m_LogRest.data() + at, end - at );
                if ( line.find( "] Error: " ) < 20 ) { m_LogAsError = true; Logging::Err( "Host {}", line ); }
                else if ( line.find( "] Warning: " ) < 20 ) { m_LogAsError = false; Logging::Wrn( "Host {}", line ); }
                else if ( !line.starts_with( "[" ) && m_LogAsError ) Logging::Err( "Host   {}", line );   // a message of several lines
                else m_LogAsError = false;
            }
            m_LogRest.erase( 0, at );
        }

        // --- Stream ---

        /** One message with `extra` bytes after T; `fill` writes it in place, zeroed fields are not guaranteed. */
        template <typename T, typename F>
        void Send( Op op, uint32_t extra, F&& fill ) {
            const uint32_t bytes = ( static_cast<uint32_t>( sizeof( T ) ) + extra + 7u ) & ~7u;
            std::lock_guard<std::mutex> lock( m_StreamMutex );
            uint8_t* p = Reserve( bytes );
            T* msg = reinterpret_cast<T*>( p );
            fill( *msg, p + sizeof( T ) );
            msg->H = { bytes, op };
            Publish( bytes );
        }

        uint32_t NewId() { return m_NextId.fetch_add( 1, std::memory_order_relaxed ); }

        // --- Calls ---

        /** Holds one answer slot; the payload is written before Run() and read after it. */
        template <typename T>
        class Call {
        public:
            Call( Connection& c, CallKind kind ) : m_C( c ), m_Index( c.AcquireSlot() ), m_Slot( c.S->Slots[m_Index] ) {
                static_assert( sizeof( T ) <= kCallBytes );
                m_Slot.Kind = kind;
                memset( m_Slot.Payload, 0, std::min<size_t>( sizeof( T ), 512 ) );
            }
            ~Call() { m_C.ReleaseSlot( m_Index ); }
            T* operator->() { return reinterpret_cast<T*>( m_Slot.Payload ); }
            T& operator*() { return *reinterpret_cast<T*>( m_Slot.Payload ); }
            /** `ordered`: answered when the stream gets there. `pump`: the host may need this thread's window meanwhile. */
            HRESULT Run( bool ordered = false, bool pump = false ) { return m_C.RunCall( m_Index, ordered, pump ); }
        private:
            Connection& m_C;
            uint32_t m_Index;
            CallSlot& m_Slot;
        };

        Shared* S = nullptr;

    private:
        uint8_t* Reserve( uint32_t bytes ) {
            uint64_t head = m_Head;
            const uint32_t at = static_cast<uint32_t>( head % kRingBytes );
            const uint32_t toEnd = kRingBytes - at;
            const uint32_t need = bytes > toEnd ? bytes + toEnd : bytes;
            if ( head + need - S->Tail.load( std::memory_order_acquire ) > kRingBytes ) WaitForRoom( head + need );
            if ( bytes > toEnd ) {   // messages never wrap
                *reinterpret_cast<MsgHeader*>( S->Ring + at ) = { toEnd, Op::Pad };
                m_Head += toEnd;
                return S->Ring;
            }
            return S->Ring + at;
        }
        void WaitForRoom( uint64_t end ) {
            const int64_t start = Qpc();
            while ( end - S->Tail.load( std::memory_order_acquire ) > kRingBytes ) {
                if ( WaitForSingleObject( m_Process, 0 ) == WAIT_OBJECT_0 ) Fatal( "it ended while the game was sending" );
                SwitchToThread();
            }
            g_Stats.RingFullTicks.fetch_add( Qpc() - start, std::memory_order_relaxed );
        }
        void Publish( uint32_t bytes ) {
            m_Head += bytes;
            S->Head.store( m_Head, std::memory_order_seq_cst );
            if ( S->HostSleeping.load( std::memory_order_seq_cst ) && S->HostSleeping.exchange( 0 ) ) SetEvent( m_RingEvent );
            g_Stats.StreamBytes.fetch_add( bytes, std::memory_order_relaxed );
            g_Stats.Messages.fetch_add( 1, std::memory_order_relaxed );
        }

        uint32_t AcquireSlot() {
            WaitForSingleObject( m_SlotSemaphore, INFINITE );
            std::lock_guard<std::mutex> lock( m_SlotMutex );
            for ( uint32_t i = 0; i < kCallSlots; ++i )
                if ( !( m_SlotsUsed & ( 1u << i ) ) ) { m_SlotsUsed |= 1u << i; return i; }
            Fatal( "no answer slot was free" );
        }
        void ReleaseSlot( uint32_t i ) {
            S->Slots[i].State.store( CALL_IDLE, std::memory_order_relaxed );
            {
                std::lock_guard<std::mutex> lock( m_SlotMutex );
                m_SlotsUsed &= ~( 1u << i );
            }
            ReleaseSemaphore( m_SlotSemaphore, 1, nullptr );
        }
        HRESULT RunCall( uint32_t index, bool ordered, bool pump ) {
            CallSlot& slot = S->Slots[index];
            const int64_t start = Qpc();
            slot.State.store( CALL_REQUESTED, std::memory_order_seq_cst );
            if ( ordered ) {
                Send<MsgCall>( Op::Call, 0, [&]( MsgCall& m, uint8_t* ) { m.Slot = index; } );
                g_Stats.OrderedCalls.fetch_add( 1, std::memory_order_relaxed );
            } else if ( slot.HostSleeping.load( std::memory_order_seq_cst ) && slot.HostSleeping.exchange( 0 ) ) {
                SetEvent( m_RequestEvents[index] );
            }
            for ( int i = 0; i < 2000 && slot.State.load( std::memory_order_acquire ) != CALL_DONE; ++i ) YieldProcessor();
            while ( slot.State.load( std::memory_order_acquire ) != CALL_DONE ) {
                slot.GameSleeping.store( 1, std::memory_order_seq_cst );
                if ( slot.State.load( std::memory_order_seq_cst ) == CALL_DONE ) break;
                const HANDLE handles[] = { m_DoneEvents[index], m_Process };
                const DWORD r = MsgWaitForMultipleObjectsEx( 2, handles, INFINITE, pump ? QS_SENDMESSAGE : 0, 0 );
                if ( r == WAIT_OBJECT_0 + 1 ) Fatal( "it ended while the game waited for an answer" );
                if ( r == WAIT_OBJECT_0 + 2 ) { MSG msg; PeekMessageW( &msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE ); }
            }
            slot.GameSleeping.store( 0, std::memory_order_relaxed );
            g_Stats.Calls.fetch_add( 1, std::memory_order_relaxed );
            g_Stats.KindCount[static_cast<uint32_t>( slot.Kind )].fetch_add( 1, std::memory_order_relaxed );
            g_Stats.CallTicks.fetch_add( Qpc() - start, std::memory_order_relaxed );
            return slot.Result;
        }

        std::mutex m_StreamMutex;
        uint64_t m_Head = 0;                // guarded by m_StreamMutex
        HANDLE m_RingEvent = nullptr;
        HANDLE m_Process = nullptr;
        HANDLE m_Job = nullptr;
        HANDLE m_SlotSemaphore = nullptr;
        HANDLE m_RequestEvents[kCallSlots] = {};
        HANDLE m_DoneEvents[kCallSlots] = {};
        std::mutex m_SlotMutex;
        uint32_t m_SlotsUsed = 0;
        std::atomic<uint32_t> m_NextId{ 1 };
        std::mutex m_LogMutex;
        std::string m_LogPath, m_LogRest;
        long m_LogRead = 0;
        bool m_LogAsError = false;

    public:
        HANDLE Process() const { return m_Process; }
        std::atomic<bool> Closing{ false };
        HANDLE AntiLagAsk = nullptr, AntiLagAnswer = nullptr;
        int64_t InputQpc = 0;               // game thread
        uint32_t Frame = 1;                 // game thread: 1 + Presents so far, as the host counts
    };

    Connection* g_C = nullptr;   // lives until the process ends: late destructors still send through it

    bool Connection::Start( std::string& error ) {
        SECURITY_ATTRIBUTES inherit = { sizeof( inherit ), nullptr, TRUE };
        const HANDLE section = CreateFileMappingW( INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof( Shared ), nullptr );
        S = section ? static_cast<Shared*>( MapViewOfFile( section, FILE_MAP_ALL_ACCESS, 0, 0, 0 ) ) : nullptr;
        if ( !S ) { error = "no shared memory"; return false; }
        S->Magic = kMagic;
        S->Version = kVersion;
        S->Bytes = sizeof( Shared );
        strncpy_s( S->BuildId, RENDER_HOST_BUILD_ID, _TRUNCATE );
        m_RingEvent = CreateEventW( nullptr, FALSE, FALSE, nullptr );
        S->RingEvent = U32( m_RingEvent );
        AntiLagAsk = CreateEventW( nullptr, FALSE, FALSE, nullptr );
        AntiLagAnswer = CreateEventW( nullptr, FALSE, FALSE, nullptr );
        S->AntiLagAskEvent = U32( AntiLagAsk );
        S->AntiLagDoneEvent = U32( AntiLagAnswer );
        m_SlotSemaphore = CreateSemaphoreW( nullptr, kCallSlots, kCallSlots, nullptr );
        for ( uint32_t i = 0; i < kCallSlots; ++i ) {
            m_RequestEvents[i] = CreateEventW( nullptr, FALSE, FALSE, nullptr );
            m_DoneEvents[i] = CreateEventW( nullptr, FALSE, FALSE, nullptr );
            S->Slots[i].RequestEvent = U32( m_RequestEvents[i] );
            S->Slots[i].DoneEvent = U32( m_DoneEvents[i] );
        }

        HANDLE self = nullptr;   // the host duplicates handles from us and reads shader code out of waiting calls
        DuplicateHandle( GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self,
            PROCESS_DUP_HANDLE | PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, TRUE, 0 );

        char exe[MAX_PATH] = {};
        GetModuleFileNameA( nullptr, exe, MAX_PATH );
        std::string path( exe );
        path.erase( path.find_last_of( '\\' ) + 1 );
        path += "GD3D11\\RenderHost\\GD3D11RenderHost64.exe";
        std::string cmd = std::format( "\"{}\" {} {} {} -GRENDERHOST", path, U32( section ), U32( self ), GetCommandLineA() );

        // Only these two handles go to the child, not every inheritable one the game holds.
        SIZE_T size = 0;
        InitializeProcThreadAttributeList( nullptr, 1, 0, &size );
        std::vector<uint8_t> storage( size );
        STARTUPINFOEXA si = {};
        si.StartupInfo.cb = sizeof( si );
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>( storage.data() );
        InitializeProcThreadAttributeList( si.lpAttributeList, 1, 0, &size );
        HANDLE handles[] = { section, self };
        UpdateProcThreadAttribute( si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof( handles ), nullptr, nullptr );
        PROCESS_INFORMATION pi = {};
        const BOOL started = CreateProcessA( path.c_str(), cmd.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi );
        const DWORD startError = GetLastError();
        DeleteProcThreadAttributeList( si.lpAttributeList );
        CloseHandle( self );
        CloseHandle( section );
        if ( !started ) { error = std::format( "{} did not start (error {})", path, startError ); return false; }
        m_Process = pi.hProcess;
        m_Job = CreateJobObjectW( nullptr, nullptr );   // closed with us, and takes the host along
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject( m_Job, JobObjectExtendedLimitInformation, &limits, sizeof( limits ) );
        AssignProcessToJobObject( m_Job, m_Process );
        ResumeThread( pi.hThread );
        CloseHandle( pi.hThread );

        for ( DWORD waited = 0; S->State.load() == HOST_STARTING; waited += 5 ) {
            if ( WaitForSingleObject( m_Process, 5 ) == WAIT_OBJECT_0 ) break;
            if ( waited > 30000 ) { error = "it did not answer within 30 seconds"; return false; }
        }
        if ( S->State.load() == HOST_WRONG_BUILD ) {
            error = "ddraw.dll and GD3D11RenderHost64.exe are from different builds. Install both from the same GD3D11 package";
            return false;
        }
        if ( S->State.load() == HOST_STARTING ) { error = "it ended while starting"; return false; }
        if ( S->State.load() != HOST_READY ) { error = "it could not create a D3D12 device"; return false; }

        m_LogPath = path.substr( 0, path.find_last_of( '\\' ) + 1 ) + "RenderHost.log";   // the host has started it anew

        // Whatever the game is doing when the host dies, including a wait on a fence event, it ends with a message.
        std::thread( [this] {
            while ( WaitForSingleObject( m_Process, 500 ) == WAIT_TIMEOUT ) ForwardLog();
            if ( !Closing.load() ) Fatal( "it ended unexpectedly" );
        } ).detach();
        return true;
    }

    // ---- Descriptor handles -----------------------------------------------------------------------

    /** RTVs and DSVs: D3D12 reads the descriptor when a command is recorded, but the host records later. So every write
        makes a new view on the host, and commands name the view the slot held when the game recorded them. */
    class ViewTable {
    public:
        uint32_t AllocateSlots( uint32_t count ) {
            const uint32_t first = m_Next.fetch_add( count );
            if ( first + count > kMaxViewSlots ) g_C->Fatal( "the game ran out of render target slots" );
            return first;
        }
        uint32_t Lookup( SIZE_T handle ) const {
            const uint32_t slot = static_cast<uint32_t>( handle ) - kViewHandleBase;
            return slot < kMaxViewSlots ? m_Slots[slot].load( std::memory_order_relaxed ) : 0;
        }
        /** A fresh view id (from 1) for the slot; the one it replaces is reused some frames later. */
        uint32_t Write( SIZE_T handle, bool depth ) {
            std::lock_guard<std::mutex> lock( m_Mutex );
            Pool& pool = m_Pools[depth];
            uint32_t id;
            if ( !pool.Retired.empty() && ( pool.Retired.front().first + kViewRetireFrames < m_Frame || pool.Next >= ( depth ? kDsvPool : kRtvPool ) ) ) {
                id = pool.Retired.front().second;
                pool.Retired.pop_front();
            } else {
                id = pool.Next++;
                if ( id >= ( depth ? kDsvPool : kRtvPool ) ) g_C->Fatal( "the game ran out of render target views" );
            }
            const uint32_t old = m_Slots[static_cast<uint32_t>( handle ) - kViewHandleBase].exchange( id, std::memory_order_relaxed );
            if ( old ) pool.Retired.push_back( { m_Frame, old } );
            return id;
        }
        void NextFrame() { std::lock_guard<std::mutex> lock( m_Mutex ); ++m_Frame; }
    private:
        struct Pool { uint32_t Next = 1; std::deque<std::pair<uint64_t, uint32_t>> Retired; };
        std::atomic<uint32_t> m_Next{ 0 };
        std::atomic<uint32_t> m_Slots[kMaxViewSlots] = {};
        std::mutex m_Mutex;
        Pool m_Pools[2];
        uint64_t m_Frame = 0;
    };
    ViewTable g_Views;

    // ---- Objects ----------------------------------------------------------------------------------

    void SendDestroy( uint32_t id ) {
        if ( id ) g_C->Send<MsgObject>( Op::Destroy, 0, [&]( MsgObject& m, uint8_t* ) { m.Object = id; m.Length = 0; } );
    }
    void SendName( uint32_t id, const wchar_t* name, uint32_t length ) {
        length = std::min<uint32_t>( length, 120 );
        g_C->Send<MsgObject>( Op::Name, length * 2, [&]( MsgObject& m, uint8_t* text ) {
            m.Object = id;
            m.Length = length;
            memcpy( text, name, length * 2 );
        } );
    }

    /** A host object: its id, and the message that releases it. */
    template <typename Base>
    class Remote : public Base {
    public:
        explicit Remote( uint32_t id ) : m_Id( id ) {}
        ~Remote() override { SendDestroy( m_Id ); }
        void SetName( LPCWSTR name ) override { if ( name ) SendName( m_Id, name, static_cast<uint32_t>( wcslen( name ) ) ); }
        const uint32_t m_Id;
    };
    using RemoteRootSignature = Remote<Rhi::RootSignature>;
    using RemotePipeline = Remote<Rhi::PipelineState>;
    using RemoteCommandSignature = Remote<Rhi::CommandSignature>;
    using RemoteHeap = Remote<Rhi::Heap>;
    using RemoteQueryHeap = Remote<Rhi::QueryHeap>;
    using RemoteFsrContext = Remote<Rhi::FsrContext>;

    /** What the game wrote to mirrored buffers since the last submit (Rhi::Resource::NoteWrite). */
    class WrittenRanges {
    public:
        void Add( uint32_t resource, uint32_t offset, uint32_t bytes ) {
            std::lock_guard<std::mutex> lock( m_Mutex );
            // Mostly the next piece of a buffer noted just before: extend that range.
            const size_t oldest = m_Ranges.size() > 16 ? m_Ranges.size() - 16 : 0;
            for ( size_t i = m_Ranges.size(); i-- > oldest; ) {
                WireRange& r = m_Ranges[i];
                if ( r.Resource != resource || offset > r.Offset + r.Bytes || r.Offset > offset + bytes ) continue;
                const uint32_t end = std::max( r.Offset + r.Bytes, offset + bytes );
                r.Offset = std::min( r.Offset, offset );
                r.Bytes = end - r.Offset;
                return;
            }
            m_Ranges.push_back( { resource, offset, bytes } );
        }
        void Send() {
            std::lock_guard<std::mutex> lock( m_Mutex );
            constexpr size_t kMax = kMaxMessage / sizeof( WireRange ) / 2;
            for ( size_t at = 0; at < m_Ranges.size(); at += kMax ) {
                const uint32_t n = static_cast<uint32_t>( std::min( m_Ranges.size() - at, kMax ) );
                g_C->Send<MsgWritten>( Op::Written, n * sizeof( WireRange ), [&]( MsgWritten& m, uint8_t* ranges ) {
                    m.Count = n;
                    memcpy( ranges, m_Ranges.data() + at, n * sizeof( WireRange ) );
                } );
            }
            m_Ranges.clear();
        }
    private:
        std::mutex m_Mutex;
        std::vector<WireRange> m_Ranges;   // keeps its capacity
    };
    WrittenRanges g_Written;

    class RemoteResource final : public Remote<Rhi::Resource> {
    public:
        RemoteResource( uint32_t id, const D3D12_RESOURCE_DESC& desc, uint64_t address, HANDLE section = nullptr, bool mirrored = false )
            : Remote( id ), m_Desc( desc ), m_Address( address ), m_Section( section ), m_Mirrored( mirrored ) {}
        ~RemoteResource() override {
            if ( m_View ) UnmapViewOfFile( m_View );
            if ( m_Section ) {
                CloseHandle( m_Section );
                g_Stats.SharedBuffers.fetch_sub( 1, std::memory_order_relaxed );
                g_Stats.SharedBytes.fetch_sub( m_Desc.Width, std::memory_order_relaxed );
                if ( m_View ) g_Stats.MappedBytes.fetch_sub( m_Desc.Width, std::memory_order_relaxed );
            }
        }
        D3D12_RESOURCE_DESC GetDesc() const override { return m_Desc; }
        D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const override { return m_Address; }
        /** Upload and readback buffers are a section both processes see; the view exists only while mapped. */
        HRESULT Map( UINT, const D3D12_RANGE*, void** data ) override {
            if ( !m_Section ) return E_INVALIDARG;
            std::lock_guard<std::mutex> lock( m_MapMutex );
            if ( !m_View ) {
                m_View = MapViewOfFile( m_Section, FILE_MAP_ALL_ACCESS, 0, 0, 0 );
                if ( !m_View ) return E_OUTOFMEMORY;
                g_Stats.MappedBytes.fetch_add( m_Desc.Width, std::memory_order_relaxed );
            }
            ++m_MapCount;
            if ( data ) *data = m_View;
            return S_OK;
        }
        void Unmap( UINT, const D3D12_RANGE* ) override {
            std::lock_guard<std::mutex> lock( m_MapMutex );
            if ( m_MapCount == 0 || --m_MapCount != 0 ) return;
            UnmapViewOfFile( m_View );
            m_View = nullptr;
            g_Stats.MappedBytes.fetch_sub( m_Desc.Width, std::memory_order_relaxed );
        }
        void NoteWrite( UINT64 offset, UINT64 bytes ) override {
            if ( m_Mirrored ) g_Written.Add( m_Id, static_cast<uint32_t>( offset ), static_cast<uint32_t>( bytes ) );
        }
        void SetNameA( const char* name, UINT length ) override {
            wchar_t wide[121];
            length = std::min<UINT>( length, 120 );
            for ( UINT i = 0; i < length; ++i ) wide[i] = static_cast<unsigned char>( name[i] );
            SendName( m_Id, wide, length );
        }
    private:
        D3D12_RESOURCE_DESC m_Desc;
        uint64_t m_Address;
        HANDLE m_Section;
        const bool m_Mirrored;
        std::mutex m_MapMutex;
        void* m_View = nullptr;
        uint32_t m_MapCount = 0;
    };

    template <typename Impl, typename Base>
    uint32_t IdOf( Base* object ) { return object ? static_cast<Impl*>( object )->m_Id : 0; }
    uint32_t Id( Rhi::Resource* r ) { return IdOf<RemoteResource>( r ); }

    /** Shader-visible heaps exist on the host; RTV and DSV heaps only here (ViewTable). */
    class RemoteDescriptorHeap final : public Remote<Rhi::DescriptorHeap> {
    public:
        RemoteDescriptorHeap( uint32_t id, const D3D12_DESCRIPTOR_HEAP_DESC& desc, uint32_t base ) : Remote( id ), m_Desc( desc ), m_Base( base ) {}
        D3D12_DESCRIPTOR_HEAP_DESC GetDesc() const override { return m_Desc; }
        D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandleForHeapStart() const override { return { m_Base }; }
        D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandleForHeapStart() const override {
            return { ( m_Desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ) ? m_Base : 0u };
        }
        void SetName( LPCWSTR name ) override { if ( m_Id ) Remote::SetName( name ); }
    private:
        D3D12_DESCRIPTOR_HEAP_DESC m_Desc;
        uint32_t m_Base;
    };

    class RemoteFence final : public Remote<Rhi::Fence> {
    public:
        RemoteFence( uint32_t id, uint32_t slot ) : Remote( id ), m_Slot( slot ) {}
        UINT64 GetCompletedValue() const override { return g_C->S->Fences[m_Slot].load( std::memory_order_acquire ); }
        HRESULT SetEventOnCompletion( UINT64 value, HANDLE event ) override {
            if ( GetCompletedValue() >= value ) { if ( event ) SetEvent( event ); return S_OK; }
            const HANDLE signalled = event ? event : BlockingEvent();
            g_C->Send<MsgFence>( Op::SetEvent, 0, [&]( MsgFence& m, uint8_t* ) {
                m.Queue = 0;
                m.Fence = m_Id;
                m.Value = value;
                m.Event = U32( signalled );
            } );
            if ( event ) return S_OK;
            while ( GetCompletedValue() < value ) WaitForSingleObject( signalled, 100 );
            return S_OK;
        }
    private:
        static HANDLE BlockingEvent() { thread_local const HANDLE event = CreateEventW( nullptr, FALSE, FALSE, nullptr ); return event; }
        uint32_t m_Slot;
    };

    class RemoteAllocator final : public Remote<Rhi::CommandAllocator> {
    public:
        using Remote::Remote;
        HRESULT Reset() override {
            g_C->Send<MsgAllocator>( Op::AllocatorReset, 0, [&]( MsgAllocator& m, uint8_t* ) { m.Allocator = m_Id; } );
            return S_OK;
        }
    };

    // ---- Command list -----------------------------------------------------------------------------

    WireAsInputs AsInputs( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in ) {
        const bool top = in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        return { static_cast<uint32_t>( in.Type ), static_cast<uint32_t>( in.Flags ), in.NumDescs, 0, top ? in.InstanceDescs : 0 };
    }
    void CopyGeometries( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in, D3D12_RAYTRACING_GEOMETRY_DESC* to ) {
        if ( in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ) { memcpy( to, in.pGeometryDescs, in.NumDescs * sizeof( *to ) ); return; }
        for ( UINT i = 0; i < in.NumDescs; ++i ) to[i] = *in.ppGeometryDescs[i];
    }

    /** Records into its own buffer and passes it on in pieces, so the host replays while the game still records. */
    class RemoteCommandList final : public Remote<Rhi::CommandList> {
    public:
        RemoteCommandList( uint32_t id, bool direct ) : Remote( id ), m_Direct( direct ), m_Data( new uint64_t[kChunk / 8] ), m_Markers( !GpuDebug::CommandLineHas( "-RENDERHOSTNOMARKERS" ) ) {}

        HRESULT Close() override {
            FlushCommands();
            g_C->Send<MsgList>( Op::ListClose, 0, [&]( MsgList& m, uint8_t* ) { m.List = m_Id; } );
            return S_OK;
        }
        HRESULT Reset( Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState ) override {
            m_Used = 0;
            g_C->Send<MsgList>( Op::ListReset, 0, [&]( MsgList& m, uint8_t* ) {
                m.List = m_Id;
                m.Allocator = IdOf<RemoteAllocator>( allocator );
                m.Pso = IdOf<RemotePipeline>( initialState );
            } );
            return S_OK;
        }

        void SetPipelineState( Rhi::PipelineState* pso ) override { Simple( Cmd::SetPipelineState, IdOf<RemotePipeline>( pso ) ); }
        void SetGraphicsRootSignature( Rhi::RootSignature* rs ) override { Simple( Cmd::SetGraphicsRootSignature, IdOf<RemoteRootSignature>( rs ) ); }
        void SetComputeRootSignature( Rhi::RootSignature* rs ) override { Simple( Cmd::SetComputeRootSignature, IdOf<RemoteRootSignature>( rs ) ); }
        void SetDescriptorHeaps( UINT num, Rhi::DescriptorHeap* const* heaps ) override {
            CmdSmall* c = New<CmdSmall>( Cmd::SetDescriptorHeaps, num );
            c->B = num > 0 ? IdOf<RemoteDescriptorHeap>( heaps[0] ) : 0;
            c->C = num > 1 ? IdOf<RemoteDescriptorHeap>( heaps[1] ) : 0;
        }
        void IASetPrimitiveTopology( D3D12_PRIMITIVE_TOPOLOGY topology ) override { Simple( Cmd::Topology, topology ); }
        void RSSetViewports( UINT num, const D3D12_VIEWPORT* v ) override { Array( Cmd::Viewports, num, v, num ); }
        void RSSetScissorRects( UINT num, const D3D12_RECT* r ) override { Array( Cmd::Scissors, num, r, num ); }
        void OMSetRenderTargets( UINT num, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv ) override {
            CmdRenderTargets* c = New<CmdRenderTargets>( Cmd::RenderTargets, num );
            c->Dsv = dsv ? g_Views.Lookup( dsv->ptr ) : 0;
            for ( UINT i = 0; i < num && i < 8; ++i ) c->Rtvs[i] = g_Views.Lookup( single ? rtvs[0].ptr + i : rtvs[i].ptr );
        }
        void IASetIndexBuffer( const D3D12_INDEX_BUFFER_VIEW* view ) override { Array( Cmd::IndexBuffer, view ? 1 : 0, view, view ? 1 : 0 ); }
        void IASetVertexBuffers( UINT start, UINT num, const D3D12_VERTEX_BUFFER_VIEW* views ) override {
            Array( Cmd::VertexBuffers, start | ( num << 8 ) | ( views ? 0x10000u : 0u ), views, views ? num : 0 );
        }

        void SetGraphicsRoot32BitConstants( UINT param, UINT num, const void* data, UINT offset ) override { Constants( Cmd::GraphicsConstants, param, num, data, offset ); }
        void SetComputeRoot32BitConstants( UINT param, UINT num, const void* data, UINT offset ) override { Constants( Cmd::ComputeConstants, param, num, data, offset ); }
        void SetGraphicsRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE h ) override { Address( Cmd::GraphicsTable, param, h.ptr ); }
        void SetComputeRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE h ) override { Address( Cmd::ComputeTable, param, h.ptr ); }
        void SetGraphicsRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { Address( Cmd::GraphicsCbv, param, a ); }
        void SetComputeRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { Address( Cmd::ComputeCbv, param, a ); }
        void SetGraphicsRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { Address( Cmd::GraphicsSrv, param, a ); }
        void SetComputeRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { Address( Cmd::ComputeSrv, param, a ); }
        void SetComputeRootUnorderedAccessView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { Address( Cmd::ComputeUav, param, a ); }

        void TransitionBarriers( const Rhi::ResourceTransition* t, UINT count ) override {
            for ( UINT at = 0; at < count; at += kBatch ) Transitions( Cmd::Transitions, 0, t + at, std::min( count - at, kBatch ) );
        }
        void UAVBarriers( Rhi::Resource* const* resources, UINT count, D3D12_BARRIER_SYNC sync ) override {
            for ( UINT at = 0; at < count; at += kBatch ) {
                const UINT n = std::min( count - at, kBatch );
                CmdSmall* c = New<CmdSmall>( Cmd::UavBarriers, n, n * 4 );
                c->B = static_cast<uint32_t>( sync );
                uint32_t* ids = reinterpret_cast<uint32_t*>( c + 1 );
                for ( UINT i = 0; i < n; ++i ) ids[i] = Id( resources[at + i] );
            }
        }
        void AliasingBarrier( Rhi::Resource* before, D3D12_RESOURCE_STATES state, Rhi::Resource* after ) override {
            CmdSmall* c = New<CmdSmall>( Cmd::Aliasing, Id( before ) );
            c->B = static_cast<uint32_t>( state );
            c->C = Id( after );
        }
        uint32_t BeginTransitions( const Rhi::ResourceTransition* t, UINT count ) override {
            if ( !g_C->S->Caps.FenceBarriers || count == 0 || count > kBatch ) { TransitionBarriers( t, count ); return 0; }
            m_Token = m_Token + 1 ? m_Token + 1 : 1;
            Transitions( Cmd::BeginTransitions, m_Token, t, count );
            return m_Token;
        }
        void FinishTransitions( uint32_t token ) override { if ( token ) Simple( Cmd::FinishTransitions, token ); }

        void DrawInstanced( UINT vertices, UINT instances, UINT startVertex, UINT startInstance ) override { Small( Cmd::Draw, vertices, instances, startVertex, startInstance ); }
        void DrawIndexedInstanced( UINT indices, UINT instances, UINT startIndex, INT baseVertex, UINT startInstance ) override {
            Small( Cmd::DrawIndexed, indices, instances, startIndex, static_cast<uint32_t>( baseVertex ), startInstance );
        }
        void Dispatch( UINT x, UINT y, UINT z ) override { Small( Cmd::Dispatch, x, y, z ); }
        void ExecuteIndirect( Rhi::CommandSignature* sig, UINT maxCount, Rhi::Resource* args, UINT64 argOffset, Rhi::Resource* count, UINT64 countOffset ) override {
            CmdIndirect* c = New<CmdIndirect>( Cmd::ExecuteIndirect, IdOf<RemoteCommandSignature>( sig ) );
            c->MaxCount = maxCount;
            c->Args = Id( args );
            c->Count = Id( count );
            c->ArgOffset = argOffset;
            c->CountOffset = countOffset;
        }

        void ClearRenderTargetView( D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4], UINT num, const D3D12_RECT* rects ) override {
            CmdClearRtv* c = New<CmdClearRtv>( Cmd::ClearRtv, g_Views.Lookup( rtv.ptr ), num * sizeof( D3D12_RECT ) );
            memcpy( c->Color, color, sizeof( c->Color ) );
            c->NumRects = num;
            if ( num ) memcpy( c + 1, rects, num * sizeof( D3D12_RECT ) );
        }
        void ClearDepthStencilView( D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT num, const D3D12_RECT* rects ) override {
            ClearDepth( Cmd::ClearDsv, 0, dsv, flags, depth, stencil, num, rects );
        }
        void ClearBoundRenderTargets( UINT count, const Rhi::BoundRenderTargetClear* clears ) override {
            CmdHeader* c = New<CmdHeader>( Cmd::ClearBoundRtvs, count, count * sizeof( WireBoundClear ) );
            WireBoundClear* w = reinterpret_cast<WireBoundClear*>( c + 1 );
            for ( UINT i = 0; i < count; ++i ) {
                w[i].Slot = clears[i].Slot;
                w[i].Target = Id( clears[i].Target );
                w[i].View = g_Views.Lookup( clears[i].Rtv.ptr );
                w[i].Integer = clears[i].Integer;
                memcpy( w[i].Color, clears[i].Color, sizeof( w[i].Color ) );
            }
        }
        void ClearBoundDepthStencil( Rhi::Resource* target, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth,
            UINT8 stencil, UINT num, const D3D12_BOX* regions ) override {
            UINT at = 0;
            do {   // whole view when num is 0
                const UINT n = std::min( num - at, kBatch );
                ClearDepth( Cmd::ClearBoundDsv, Id( target ), dsv, flags, depth, stencil, n, regions ? regions + at : nullptr );
                at += n;
            } while ( at < num );
        }
        void DiscardResource( Rhi::Resource* r ) override { Simple( Cmd::Discard, Id( r ) ); }
        void CopyResource( Rhi::Resource* dst, Rhi::Resource* src ) override { New<CmdSmall>( Cmd::CopyResource, Id( dst ) )->B = Id( src ); }
        void CopyBufferRegion( Rhi::Resource* dst, UINT64 dstOffset, Rhi::Resource* src, UINT64 srcOffset, UINT64 bytes ) override {
            CmdCopyBuffer* c = New<CmdCopyBuffer>( Cmd::CopyBuffer, Id( dst ) );
            c->Src = Id( src );
            c->DstOffset = dstOffset;
            c->SrcOffset = srcOffset;
            c->Bytes = bytes;
        }
        void CopyTextureRegion( const Rhi::TextureCopyLocation* dst, UINT x, UINT y, UINT z, const Rhi::TextureCopyLocation* src, const D3D12_BOX* box ) override {
            CmdCopyTexture* c = New<CmdCopyTexture>( Cmd::CopyTexture, 0 );
            c->X = x;
            c->Y = y;
            c->Z = z;
            c->HasBox = box != nullptr;
            if ( box ) c->Box = *box;
            auto put = []( WireLocation& w, const Rhi::TextureCopyLocation& l ) {
                w.Resource = Id( l.pResource );
                w.Type = l.Type;
                if ( l.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ) w.Footprint = l.PlacedFootprint;
                else w.Subresource = l.SubresourceIndex;
            };
            put( c->Dst, *dst );
            put( c->Src, *src );
        }
        void BeginEvent( const wchar_t* wide, UINT length, const char* ) override {
            if ( !m_Markers ) return;
            length = std::min<UINT>( length, 120 );
            memcpy( New<CmdHeader>( Cmd::BeginEvent, length, length * 2 ) + 1, wide, length * 2 );
        }
        void EndEvent() override { if ( m_Markers ) Simple( Cmd::EndEvent, 0 ); }
        int32_t DispatchFsr( Rhi::FsrContext* context, const Rhi::FsrDispatch& d ) override {
            CmdFsr* c = New<CmdFsr>( Cmd::Fsr, IdOf<RemoteFsrContext>( context ) );
            c->Color = Id( d.Color );
            c->Depth = Id( d.Depth );
            c->Velocity = Id( d.Velocity );
            c->Reactive = Id( d.Reactive );
            c->Output = Id( d.Output );
            c->RenderWidth = d.RenderWidth;
            c->RenderHeight = d.RenderHeight;
            c->UpscaleWidth = d.UpscaleWidth;
            c->UpscaleHeight = d.UpscaleHeight;
            c->Sharpen = d.Sharpen;
            c->Reset = d.Reset;
            c->JitterX = d.JitterX;
            c->JitterY = d.JitterY;
            c->Sharpness = d.Sharpness;
            c->FrameTimeDelta = d.FrameTimeDelta;
            c->CameraFar = d.CameraFar;
            c->FovY = d.FovY;
            c->Camera = d.Camera;
            return g_C->S->FsrResult.load( std::memory_order_relaxed );   // a frame or two late, but no waiting
        }
        int32_t PrepareFrameGeneration( Rhi::Swapchain* swapchain, Rhi::Resource* depth, Rhi::Resource* velocity, Rhi::Resource* hudless, const Rhi::FrameGenerationView& view ) override {
            CmdFrameGen* c = New<CmdFrameGen>( Cmd::FrameGen, IdOf<Remote<Rhi::Swapchain>>( swapchain ) );
            c->Depth = Id( depth );
            c->Velocity = Id( velocity );
            c->Hudless = Id( hudless );
            c->View = view;
            return S_OK;
        }
        bool IsDirect() const override { return m_Direct; }
        void WriteTimestamp( Rhi::QueryHeap* heap, UINT index ) override { Small( Cmd::Timestamp, IdOf<RemoteQueryHeap>( heap ), index ); }
        void ResolveTimestamps( Rhi::QueryHeap* heap, UINT first, UINT count, Rhi::Resource* dst, UINT64 offset ) override {
            CmdResolveTimestamps* c = New<CmdResolveTimestamps>( Cmd::ResolveTimestamps, IdOf<RemoteQueryHeap>( heap ) );
            c->First = first;
            c->Count = count;
            c->Dst = Id( dst );
            c->Offset = offset;
        }

        void BuildRaytracingAccelerationStructure( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& desc, UINT numPostbuild,
            const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postbuild ) override {
            const bool bottom = desc.Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            const size_t geometries = bottom ? desc.Inputs.NumDescs * sizeof( D3D12_RAYTRACING_GEOMETRY_DESC ) : 0;
            const size_t extra = geometries + numPostbuild * sizeof( *postbuild );
            auto fill = [&]( CmdBuildAs* c ) {
                c->Inputs = AsInputs( desc.Inputs );
                c->Dest = desc.DestAccelerationStructureData;
                c->Source = desc.SourceAccelerationStructureData;
                c->Scratch = desc.ScratchAccelerationStructureData;
                D3D12_RAYTRACING_GEOMETRY_DESC* g = reinterpret_cast<D3D12_RAYTRACING_GEOMETRY_DESC*>( c + 1 );
                if ( bottom ) CopyGeometries( desc.Inputs, g );
                if ( numPostbuild ) memcpy( reinterpret_cast<uint8_t*>( g ) + geometries, postbuild, numPostbuild * sizeof( *postbuild ) );
            };
            const uint32_t bytes = static_cast<uint32_t>( ( sizeof( CmdBuildAs ) + extra + 7 ) & ~size_t( 7 ) );
            if ( bytes <= kChunk ) { fill( New<CmdBuildAs>( Cmd::BuildAs, numPostbuild, extra ) ); return; }
            // The world's structure has more geometries than the buffer holds: a chunk of its own.
            if ( bytes + sizeof( MsgList ) > kMaxMessage ) g_C->Fatal( "an acceleration structure has too many geometries" );
            FlushCommands();
            g_C->Send<MsgList>( Op::ListChunk, bytes, [&]( MsgList& m, uint8_t* body ) {
                m.List = m_Id;
                CmdBuildAs* c = reinterpret_cast<CmdBuildAs*>( body );
                c->H = { Cmd::BuildAs, static_cast<uint16_t>( bytes / 8 ), numPostbuild };
                fill( c );
            } );
        }
        void CopyRaytracingAccelerationStructure( D3D12_GPU_VIRTUAL_ADDRESS dst, D3D12_GPU_VIRTUAL_ADDRESS src, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode ) override {
            CmdCopyAs* c = New<CmdCopyAs>( Cmd::CopyAs, mode );
            c->Dest = dst;
            c->Source = src;
        }
        void AccelerationStructureBarrier() override { Simple( Cmd::AsBarrier, 0 ); }

    private:
        static constexpr uint32_t kChunk = 32u << 10;
        static constexpr UINT kBatch = 64;

        template <typename T>
        T* New( Cmd id, uint32_t a, size_t extra = 0 ) {
            const uint32_t bytes = static_cast<uint32_t>( ( sizeof( T ) + extra + 7 ) & ~size_t( 7 ) );
            if ( bytes > kChunk ) g_C->Fatal( "a recorded command was too large" );
            if ( m_Used + bytes > kChunk ) FlushCommands();
            T* c = reinterpret_cast<T*>( reinterpret_cast<uint8_t*>( m_Data.get() ) + m_Used );
            m_Used += bytes;
            ++m_Count;
            *reinterpret_cast<CmdHeader*>( c ) = { id, static_cast<uint16_t>( bytes / 8 ), a };
            return c;
        }
        void Simple( Cmd id, uint32_t a ) { New<CmdHeader>( id, a ); }
        void Small( Cmd id, uint32_t a, uint32_t b, uint32_t c = 0, uint32_t d = 0, uint32_t e = 0 ) {
            CmdSmall* s = New<CmdSmall>( id, a );
            s->B = b; s->C = c; s->D = d; s->E = e;
        }
        void Address( Cmd id, uint32_t param, uint64_t address ) { New<CmdAddress>( id, param )->Address = address; }
        template <typename T>
        void Array( Cmd id, uint32_t a, const T* items, uint32_t count ) {
            CmdHeader* c = New<CmdHeader>( id, a, count * sizeof( T ) );
            if ( count ) memcpy( c + 1, items, count * sizeof( T ) );
        }
        void Constants( Cmd id, UINT param, UINT num, const void* data, UINT offset ) {
            Array( id, param | ( num << 8 ) | ( offset << 20 ), static_cast<const uint32_t*>( data ), num );
        }
        void Transitions( Cmd id, uint32_t token, const Rhi::ResourceTransition* t, UINT n ) {
            CmdSmall* c = New<CmdSmall>( id, n, n * sizeof( WireTransition ) );
            c->B = token;
            WireTransition* w = reinterpret_cast<WireTransition*>( c + 1 );
            for ( UINT i = 0; i < n; ++i )
                w[i] = { Id( t[i].Resource ), static_cast<uint32_t>( t[i].Before ), static_cast<uint32_t>( t[i].After ), t[i].Subresource,
                    static_cast<uint32_t>( t[i].SyncBefore ), static_cast<uint32_t>( t[i].SyncAfter ) };
        }
        template <typename T>
        void ClearDepth( Cmd id, uint32_t target, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT n, const T* areas ) {
            CmdClearDsv* c = New<CmdClearDsv>( id, g_Views.Lookup( dsv.ptr ), n * sizeof( T ) );
            c->Flags = flags;
            c->Depth = depth;
            c->Stencil = stencil;
            c->Count = n;
            c->Target = target;
            if ( n ) memcpy( c + 1, areas, n * sizeof( T ) );
        }
        void FlushCommands() {
            if ( !m_Used ) return;
            g_C->Send<MsgList>( Op::ListChunk, m_Used, [&]( MsgList& m, uint8_t* body ) {
                m.List = m_Id;
                memcpy( body, m_Data.get(), m_Used );
            } );
            g_Stats.Commands.fetch_add( m_Count, std::memory_order_relaxed );
            m_Used = 0;
            m_Count = 0;
        }

        std::unique_ptr<uint64_t[]> m_Data;
        uint32_t m_Used = 0;
        uint32_t m_Count = 0;
        uint32_t m_Token = 0;
        const bool m_Direct;
        const bool m_Markers;
    };

    // ---- Queue ------------------------------------------------------------------------------------

    class RemoteQueue final : public Rhi::CommandQueue {
    public:
        explicit RemoteQueue( uint32_t index ) : m_Index( index ) {}   // 0 direct, 1 copy
        void ExecuteCommandLists( UINT count, Rhi::CommandList* const* lists ) override { Execute( count, lists, 0, 0 ); }
        HRESULT Signal( Rhi::Fence* fence, UINT64 value ) override { return FenceOp( Op::Signal, fence, value ); }
        HRESULT Wait( Rhi::Fence* fence, UINT64 value ) override { return FenceOp( Op::Wait, fence, value ); }
        HRESULT ExecuteCommandListsAndSignal( UINT count, Rhi::CommandList* const* lists, Rhi::Fence* fence, UINT64 value ) override {
            Execute( count, lists, IdOf<RemoteFence>( fence ), value );
            return g_C->S->RemovedReason.load( std::memory_order_relaxed );
        }
        void UpdateTileMappings( Rhi::Resource* resource, UINT regions, const D3D12_TILED_RESOURCE_COORDINATE* coords, const D3D12_TILE_REGION_SIZE* sizes,
            Rhi::Heap* heap, UINT ranges, const D3D12_TILE_RANGE_FLAGS* flags, const UINT* offsets, const UINT* counts ) override {
            const uint32_t extra = regions * ( sizeof( *coords ) + ( sizes ? sizeof( *sizes ) : 0 ) ) + ranges * 4 * ( 1 + ( flags ? 1 : 0 ) + ( offsets ? 1 : 0 ) );
            if ( extra + sizeof( MsgTileMappings ) + 8 > kMaxMessage ) g_C->Fatal( "a tile mapping was too large" );
            g_C->Send<MsgTileMappings>( Op::TileMappings, extra, [&]( MsgTileMappings& m, uint8_t* to ) {
                m.Queue = m_Index;
                m.Resource = Id( resource );
                m.Heap = IdOf<RemoteHeap>( heap );
                m.Regions = regions;
                m.Ranges = ranges;
                m.HasSizes = sizes != nullptr;
                m.HasFlags = flags != nullptr;
                m.HasOffsets = offsets != nullptr;
                auto put = [&]( const void* from, size_t bytes ) { if ( from ) { memcpy( to, from, bytes ); to += bytes; } };
                put( coords, regions * sizeof( *coords ) );
                put( sizes, regions * sizeof( *sizes ) );
                put( flags, ranges * 4 );
                put( offsets, ranges * 4 );
                put( counts, ranges * 4 );
            } );
        }
    private:
        void Execute( UINT count, Rhi::CommandList* const* lists, uint32_t fence, UINT64 value ) {
            constexpr UINT kMax = 16;
            UINT at = 0;
            if ( m_Index == 0 ) g_Written.Send();   // as late as possible: also what was written after recording
            do {
                const UINT n = std::min( count - at, kMax );
                g_C->Send<MsgExecute>( Op::Execute, 0, [&]( MsgExecute& m, uint8_t* ) {
                    m.Queue = m_Index;
                    m.Fence = at + n >= count ? fence : 0;
                    m.Value = value;
                    m.Count = n;
                    for ( UINT i = 0; i < n; ++i ) m.Lists[i] = IdOf<RemoteCommandList>( lists[at + i] );
                } );
                at += n;
            } while ( at < count );
        }
        HRESULT FenceOp( Op op, Rhi::Fence* fence, UINT64 value ) {
            g_C->Send<MsgFence>( op, 0, [&]( MsgFence& m, uint8_t* ) {
                m.Queue = m_Index;
                m.Fence = IdOf<RemoteFence>( fence );
                m.Value = value;
                m.Event = 0;
            } );
            return g_C->S->RemovedReason.load( std::memory_order_relaxed );
        }
        uint32_t m_Index;
    };

    // ---- Swapchain --------------------------------------------------------------------------------

    /** Shows the host's swapchain: it draws into a DirectComposition surface, and this visual puts it on the game's window.
        Made without a D3D device, so no graphics driver comes with it. */
    struct SurfacePresenter {
        ComPtr<IDCompositionDevice> Device;
        ComPtr<IDCompositionTarget> Target;
        ComPtr<IDCompositionVisual> Visual;
        ComPtr<IUnknown> Surface;
        HRESULT Attach( HWND window, HANDLE surface ) {
            const HMODULE dcomp = LoadLibraryA( "dcomp.dll" );
            const auto create = dcomp ? reinterpret_cast<HRESULT( WINAPI* )( IDXGIDevice*, REFIID, void** )>( GetProcAddress( dcomp, "DCompositionCreateDevice" ) ) : nullptr;
            HRESULT hr = create ? create( nullptr, IID_PPV_ARGS( Device.GetAddressOf() ) ) : E_NOINTERFACE;
            if ( SUCCEEDED( hr ) ) hr = Device->CreateTargetForHwnd( window, FALSE, Target.GetAddressOf() );
            if ( SUCCEEDED( hr ) ) hr = Device->CreateVisual( Visual.GetAddressOf() );
            if ( SUCCEEDED( hr ) ) hr = Device->CreateSurfaceFromHandle( surface, Surface.GetAddressOf() );
            if ( SUCCEEDED( hr ) ) hr = Visual->SetContent( Surface.Get() );
            if ( SUCCEEDED( hr ) ) hr = Target->SetRoot( Visual.Get() );
            if ( SUCCEEDED( hr ) ) hr = Device->Commit();
            CloseHandle( surface );
            return hr;
        }
    };

    class RemoteSwapchain final : public Remote<Rhi::Swapchain> {
    public:
        RemoteSwapchain( const CallSwapchain& c ) : Remote( c.Id ), m_Count( c.BufferCount ), m_Index( c.Index ), m_Waitable( ULongToHandle( c.Waitable ) ) {}
        ~RemoteSwapchain() override {
            if ( m_Waitable ) CloseHandle( m_Waitable );
            m_Surface = {};
            SendDestroy( m_Id );
            Connection::Call<uint32_t>( *g_C, CallKind::Drain ).Run( true, true );   // the caller may destroy the window next
        }
        HRESULT GetBuffer( UINT index, Rhi::Resource** outBuffer ) override {
            Connection::Call<CallSwapchain> call( *g_C, CallKind::SwapchainBuffer );
            call->Id = m_Id;
            call->Index = index;
            call->BufferId = g_C->NewId();
            const HRESULT hr = call.Run( true );
            if ( SUCCEEDED( hr ) ) *outBuffer = new RemoteResource( call->BufferId, call->Desc, 0 );
            return hr;
        }
        UINT GetBufferCount() override { return m_Count; }
        UINT GetCurrentBackBufferIndex() override { return m_Index; }
        /** Not waited for: a flip-model swapchain hands out its images in turn, and the host checks that it did. */
        HRESULT Present( UINT syncInterval, UINT flags ) override {
            m_Index = ( m_Index + 1 ) % m_Count;
            g_C->Send<MsgPresent>( Op::Present, 0, [&]( MsgPresent& m, uint8_t* ) {
                m.Swapchain = m_Id;
                m.SyncInterval = syncInterval;
                m.Flags = flags;
                m.ExpectedNext = m_Index;
                m.Qpc = Qpc();
                m.InputQpc = std::exchange( g_C->InputQpc, 0 );
            } );
            ++g_C->Frame;
            g_Views.NextFrame();
            g_Stats.Presents.fetch_add( 1, std::memory_order_relaxed );
            return g_C->S->PresentResult.load( std::memory_order_relaxed );   // of an earlier frame
        }
        HRESULT ResizeBuffers( UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags ) override {
            Connection::Call<CallSwapchain> call( *g_C, CallKind::SwapchainResize );
            call->Id = m_Id;
            call->BufferCount = count;
            call->Width = width;
            call->Height = height;
            call->Format = format;
            call->Flags = flags;
            const HRESULT hr = call.Run( true, true );
            if ( SUCCEEDED( hr ) ) { m_Count = call->BufferCount; m_Index = call->Index; }
            return hr;
        }
        HANDLE GetFrameLatencyWaitableObject() override {
            HANDLE copy = nullptr;   // the caller closes it
            if ( m_Waitable ) DuplicateHandle( GetCurrentProcess(), m_Waitable, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS );
            return copy;
        }
        HRESULT SetMaximumFrameLatency( UINT maxLatency ) override {
            Connection::Call<CallSwapchain> call( *g_C, CallKind::SwapchainLatency );
            call->Id = m_Id;
            call->MaxLatency = maxLatency;
            return call.Run( true );
        }
        void WaitForFrameLatency( DWORD ) override {}
        bool SetHdr10( const DXGI_HDR_METADATA_HDR10* metadata ) override {
            Connection::Call<CallHdr> call( *g_C, CallKind::SwapchainHdr );
            call->Swapchain = m_Id;
            call->HasMetadata = metadata != nullptr;
            if ( metadata ) call->Metadata = *metadata;
            return SUCCEEDED( call.Run( true ) ) && call->Ok;
        }
        bool GetContainingOutputHdr( float& maxNits, float& minNits, float& maxFullFrameNits ) override {
            Connection::Call<CallHdr> call( *g_C, CallKind::SwapchainOutputHdr );
            call->Swapchain = m_Id;
            if ( FAILED( call.Run( true ) ) || !call->Ok ) return false;
            maxNits = call->MaxNits;
            minNits = call->MinNits;
            maxFullFrameNits = call->MaxFullFrameNits;
            return true;
        }
        SurfacePresenter m_Surface;
    private:
        UINT m_Count;
        UINT m_Index;
        HANDLE m_Waitable;
    };

    // ---- Device -----------------------------------------------------------------------------------

    class RemoteDevice final : public Rhi::Device {
    public:
        RemoteDevice() {
            m_Caps = g_C->S->Caps;
            m_Direct.Attach( new RemoteQueue( 0 ) );
            m_Copy.Attach( new RemoteQueue( 1 ) );
        }
        ~RemoteDevice() override {
            g_C->Closing.store( true );
            g_C->Send<MsgCall>( Op::Bye, 0, []( MsgCall& m, uint8_t* ) { m.Slot = 0; } );
            WaitForSingleObject( g_C->Process(), 5000 );
            g_C->ForwardLog();
        }

        const Rhi::Caps& GetCaps() const override { return m_Caps; }
        const char* GetDescription() const override { return g_C->S->Description; }
        HRESULT GetDeviceRemovedReason() const override { return g_C->S->RemovedReason.load(); }
        bool GetHdrOutput( float& maxNits, float& minNits, float& maxFullFrameNits ) const override {
            Connection::Call<CallHdr> call( *g_C, CallKind::HdrOutput );
            if ( FAILED( call.Run() ) || !call->Ok ) return false;
            maxNits = call->MaxNits;
            minNits = call->MinNits;
            maxFullFrameNits = call->MaxFullFrameNits;
            return true;
        }
        Rhi::CommandQueue* GetDirectQueue() const override { return m_Direct.Get(); }
        Rhi::CommandQueue* GetCopyQueue() const override { return m_Copy.Get(); }
        HRESULT CreateFsrContext( const Rhi::FsrContextDesc& desc, Rhi::FsrContext** out ) override {
            Connection::Call<CallFsr> call( *g_C, CallKind::CreateFsr );
            call->Id = g_C->NewId();
            call->Version = desc.Version;
            call->RenderWidth = desc.RenderWidth;
            call->RenderHeight = desc.RenderHeight;
            call->UpscaleWidth = desc.UpscaleWidth;
            call->UpscaleHeight = desc.UpscaleHeight;
            const HRESULT hr = call.Run( true );   // ordered: after the previous context is gone
            if ( FAILED( hr ) ) return hr;
            *out = new RemoteFsrContext( call->Id );
            return hr;
        }
        HRESULT CreateTimestampHeap( UINT count, Rhi::QueryHeap** out, UINT64* frequency ) override {
            Connection::Call<CallTimestampHeap> call( *g_C, CallKind::CreateTimestampHeap );
            call->Id = g_C->NewId();
            call->Count = count;
            const HRESULT hr = call.Run();
            if ( FAILED( hr ) ) return hr;
            *frequency = call->Frequency;
            *out = new RemoteQueryHeap( call->Id );
            return hr;
        }
        UINT GetSupportedSampleCounts( DXGI_FORMAT format, bool depthStencil ) const override {
            std::atomic<UINT>& known = m_SampleCounts[static_cast<uint32_t>( format ) % 256];   // the engine asks every frame
            if ( const UINT mask = known.load( std::memory_order_relaxed ) ) return mask;
            Connection::Call<CallSampleCounts> call( *g_C, CallKind::SampleCounts );
            call->Format = format;
            call->DepthStencil = depthStencil;
            const UINT mask = SUCCEEDED( call.Run() ) ? call->Mask : 2u;
            known.store( mask, std::memory_order_relaxed );
            return mask;
        }

        HRESULT CreateResource( D3D12_HEAP_TYPE heapType, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
            const D3D12_CLEAR_VALUE* clear, Rhi::Resource** out, uint32_t flags ) override {
            const bool mirror = heapType == D3D12_HEAP_TYPE_GPU_UPLOAD && m_Caps.MirroredReads;
            const bool shared = mirror || heapType == D3D12_HEAP_TYPE_UPLOAD || heapType == D3D12_HEAP_TYPE_READBACK;
            HANDLE section = nullptr;
            Connection::Call<CallResource> call( *g_C, shared ? CallKind::CreateSharedBuffer : CallKind::CreateResource );
            if ( shared ) {
                call->SectionBytes = ( desc->Width + 0xFFFF ) & ~0xFFFFull;
                section = CreateFileMappingW( INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>( call->SectionBytes ), nullptr );
                if ( !section ) return E_OUTOFMEMORY;
                call->Section = U32( section );
            }
            Fill( *call, heapType, desc, state, clear, flags );
            call->Mirror = mirror;
            const HRESULT hr = call.Run();
            if ( FAILED( hr ) ) {
                if ( section ) CloseHandle( section );
                return hr;
            }
            if ( shared ) {
                g_Stats.SharedBuffers.fetch_add( 1, std::memory_order_relaxed );
                g_Stats.SharedBytes.fetch_add( desc->Width, std::memory_order_relaxed );
            }
            *out = new RemoteResource( call->Id, shared ? *desc : call->Desc, call->GpuAddress, section, call->Mirror != 0 );
            return hr;
        }
        HRESULT CreateReservedResource( const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state, Rhi::Resource** out ) override {
            Connection::Call<CallResource> call( *g_C, CallKind::CreateReservedResource );
            Fill( *call, D3D12_HEAP_TYPE_DEFAULT, desc, state, nullptr, 0 );
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteResource( call->Id, call->Desc, call->GpuAddress );
            return hr;
        }
        void GetResourceTiling( Rhi::Resource* resource, UINT* numTiles, D3D12_PACKED_MIP_INFO* packed, D3D12_TILE_SHAPE* shape,
            UINT* numTilings, D3D12_SUBRESOURCE_TILING* tilings ) const override {
            Connection::Call<CallTiling> call( *g_C, CallKind::ResourceTiling );
            call->Resource = Id( resource );
            call->NumTilings = numTilings ? std::min( *numTilings, kMaxTilings ) : 0;
            call.Run();
            if ( numTiles ) *numTiles = call->NumTiles;
            if ( packed ) *packed = call->Packed;
            if ( shape ) *shape = call->Shape;
            if ( numTilings ) {
                *numTilings = call->NumTilings;
                if ( tilings ) memcpy( tilings, call->Tilings, call->NumTilings * sizeof( *tilings ) );
            }
        }
        /** The sizes depend on counts and formats, not on addresses, so a rebuilt animated model asks the host only once. */
        void GetRaytracingAccelerationStructurePrebuildInfo( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO& info ) const override {
            uint64_t key = 14695981039346656037ull;
            auto mix = [&]( uint64_t v ) { key = ( key ^ v ) * 1099511628211ull; key ^= key >> 29; };
            const bool bottom = in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            mix( in.Type ); mix( in.Flags ); mix( in.NumDescs );
            for ( UINT i = 0; bottom && i < in.NumDescs; ++i ) {
                const D3D12_RAYTRACING_GEOMETRY_DESC& g = in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? in.pGeometryDescs[i] : *in.ppGeometryDescs[i];
                mix( g.Type ); mix( g.Flags );
                if ( g.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES ) { mix( g.AABBs.AABBCount ); continue; }
                mix( g.Triangles.Transform3x4 != 0 ); mix( g.Triangles.IndexFormat ); mix( g.Triangles.VertexFormat );
                mix( g.Triangles.IndexCount ); mix( g.Triangles.VertexCount ); mix( g.Triangles.IndexBuffer != 0 );
                mix( g.Triangles.VertexBuffer.StrideInBytes );
            }
            {
                std::lock_guard<std::mutex> lock( m_InfoMutex );
                if ( const auto it = m_Prebuild.find( key ); it != m_Prebuild.end() ) { info = it->second; return; }
            }
            std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries( bottom ? in.NumDescs : 0 );
            if ( bottom ) CopyGeometries( in, geometries.data() );
            Connection::Call<CallPrebuildInfo> call( *g_C, CallKind::PrebuildInfo );
            call->Inputs = AsInputs( in );
            call->Geometries = { U32( geometries.data() ), static_cast<uint32_t>( geometries.size() * sizeof( D3D12_RAYTRACING_GEOMETRY_DESC ) ) };
            info = {};
            if ( FAILED( call.Run() ) ) return;
            info = call->Info;
            std::lock_guard<std::mutex> lock( m_InfoMutex );
            m_Prebuild.emplace( key, info );
        }
        HRESULT CreateHeap( const D3D12_HEAP_DESC* desc, Rhi::Heap** out ) override {
            Connection::Call<CallHeap> call( *g_C, CallKind::CreateHeap );
            call->Id = g_C->NewId();
            call->Desc = *desc;
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteHeap( call->Id );
            return hr;
        }
        HRESULT CreatePlacedRenderTarget( Rhi::Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc, const D3D12_CLEAR_VALUE* clear, Rhi::Resource** out ) override {
            Connection::Call<CallResource> call( *g_C, CallKind::CreatePlacedRenderTarget );
            Fill( *call, D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_RENDER_TARGET, clear, 0 );
            call->Heap = IdOf<RemoteHeap>( heap );
            call->HeapOffset = offset;
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteResource( call->Id, call->Desc, 0 );
            return hr;
        }
        D3D12_RESOURCE_ALLOCATION_INFO GetResourceAllocationInfo( const D3D12_RESOURCE_DESC& desc ) const override {
            {   // the render graph asks for the same few targets every frame
                std::lock_guard<std::mutex> lock( m_InfoMutex );
                for ( const CallAllocationInfo& c : m_Infos ) if ( SameDesc( c.Desc, desc ) ) return c.Info;
            }
            Connection::Call<CallAllocationInfo> call( *g_C, CallKind::AllocationInfo );
            call->Desc = desc;
            if ( FAILED( call.Run() ) ) return call->Info;
            std::lock_guard<std::mutex> lock( m_InfoMutex );
            if ( m_Infos.size() >= 64 ) m_Infos.clear();
            m_Infos.push_back( *call );
            return call->Info;
        }
        void GetCopyableFootprints( const D3D12_RESOURCE_DESC* desc, UINT first, UINT num, UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
            UINT* rows, UINT64* rowSizes, UINT64* total ) const override {
            // The rain drop array has more subresources than one answer holds; each piece goes on where the last one ended.
            UINT64 at = base, end = base;
            for ( UINT done = 0; done < num; done += kMaxFootprints ) {
                const UINT n = std::min( num - done, kMaxFootprints );
                Connection::Call<CallFootprints> call( *g_C, CallKind::Footprints );
                call->Desc = *desc;
                call->First = first + done;
                call->Count = n;
                call->BaseOffset = at;
                call.Run();
                if ( layouts ) memcpy( layouts + done, call->Layouts, n * sizeof( *layouts ) );
                if ( rows ) memcpy( rows + done, call->NumRows, n * sizeof( *rows ) );
                if ( rowSizes ) memcpy( rowSizes + done, call->RowSizes, n * sizeof( *rowSizes ) );
                end = at + call->TotalBytes;
                at = ( end + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1 ) & ~UINT64( D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1 );
            }
            if ( total ) *total = end - base;
        }

        HRESULT CreateDescriptorHeap( const D3D12_DESCRIPTOR_HEAP_DESC* desc, Rhi::DescriptorHeap** out ) override {
            if ( desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV ) {
                *out = new RemoteDescriptorHeap( 0, *desc, kViewHandleBase + g_Views.AllocateSlots( desc->NumDescriptors ) );
                return S_OK;
            }
            Connection::Call<CallDescriptorHeap> call( *g_C, CallKind::CreateDescriptorHeap );
            call->Id = g_C->NewId();
            call->ClientBase = m_NextHandle.fetch_add( desc->NumDescriptors );
            call->Desc = *desc;
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteDescriptorHeap( call->Id, *desc, call->ClientBase );
            return hr;
        }
        UINT GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE ) const override { return 1; }
        void CreateShaderResourceView( Rhi::Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            View<MsgSrv>( Op::Srv, r, desc, [&]( MsgSrv& m ) { m.Dest = static_cast<uint32_t>( dest.ptr ); } );
        }
        void CreateUnorderedAccessView( Rhi::Resource* r, Rhi::Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            View<MsgUav>( Op::Uav, r, desc, [&]( MsgUav& m ) { m.Dest = static_cast<uint32_t>( dest.ptr ); m.Counter = Id( counter ); } );
        }
        void CreateRenderTargetView( Rhi::Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            const uint32_t view = g_Views.Write( dest.ptr, false );
            View<MsgRtv>( Op::Rtv, r, desc, [&]( MsgRtv& m ) { m.View = view; } );
        }
        void CreateDepthStencilView( Rhi::Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            const uint32_t view = g_Views.Write( dest.ptr, true );
            View<MsgDsv>( Op::Dsv, r, desc, [&]( MsgDsv& m ) { m.View = view; } );
        }
        void CreateConstantBufferView( const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            g_C->Send<MsgCbv>( Op::Cbv, 0, [&]( MsgCbv& m, uint8_t* ) {
                m.Dest = static_cast<uint32_t>( dest.ptr );
                m.HasDesc = desc != nullptr;
                if ( desc ) m.Desc = *desc;
            } );
        }

        bool SetMaterialSampler( const D3D12_STATIC_SAMPLER_DESC& desc ) override {
            Connection::Call<D3D12_STATIC_SAMPLER_DESC> call( *g_C, CallKind::MaterialSampler );
            *call = desc;
            return SUCCEEDED( call.Run( true ) );
        }

        HRESULT CreateRootSignature( const D3D12_ROOT_SIGNATURE_DESC1& desc, const char* name, Rhi::RootSignature** out, uint32_t, const uint32_t* ) override {
            Connection::Call<CallRootSignature> call( *g_C, CallKind::CreateRootSignature );
            if ( desc.NumParameters > _countof( call->Parameters ) || desc.NumStaticSamplers > _countof( call->Samplers ) ) return E_INVALIDARG;
            call->Id = g_C->NewId();
            call->Flags = desc.Flags;
            call->NumParameters = desc.NumParameters;
            call->NumSamplers = desc.NumStaticSamplers;
            strncpy_s( call->Name, name ? name : "<unnamed>", _TRUNCATE );
            if ( desc.NumStaticSamplers ) memcpy( call->Samplers, desc.pStaticSamplers, desc.NumStaticSamplers * sizeof( D3D12_STATIC_SAMPLER_DESC ) );
            uint32_t ranges = 0;
            for ( UINT i = 0; i < desc.NumParameters; ++i ) {
                const D3D12_ROOT_PARAMETER1& p = desc.pParameters[i];
                WireRootParameter& w = call->Parameters[i];
                w.Type = p.ParameterType;
                w.Visibility = p.ShaderVisibility;
                if ( p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ) {
                    w.A = p.Constants.ShaderRegister; w.B = p.Constants.RegisterSpace; w.C = p.Constants.Num32BitValues;
                } else if ( p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ) {
                    const UINT n = p.DescriptorTable.NumDescriptorRanges;
                    if ( ranges + n > _countof( call->Ranges ) ) return E_INVALIDARG;
                    w.A = ranges; w.B = n;
                    memcpy( call->Ranges + ranges, p.DescriptorTable.pDescriptorRanges, n * sizeof( D3D12_DESCRIPTOR_RANGE1 ) );
                    ranges += n;
                } else {
                    w.A = p.Descriptor.ShaderRegister; w.B = p.Descriptor.RegisterSpace; w.C = p.Descriptor.Flags;
                }
            }
            call->NumRanges = ranges;
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteRootSignature( call->Id );
            return hr;
        }
        HRESULT CreateGraphicsPipelineState( const Rhi::GraphicsPipelineStateDesc* d, Rhi::PipelineState** out ) override {
            if ( d->InputLayout.NumElements > 32 || d->StreamOutput.NumEntries ) return E_INVALIDARG;
            Connection::Call<CallPipeline> call( *g_C, CallKind::CreateGraphicsPipeline );
            Common( *call, d->pRootSignature, d->NodeMask, d->Flags );
            const D3D12_SHADER_BYTECODE* shaders[] = { &d->VS, &d->PS, &d->DS, &d->HS, &d->GS };
            for ( int i = 0; i < 5; ++i ) call->Shaders[i] = Blob( *shaders[i] );
            call->Blend = d->BlendState;
            call->SampleMask = d->SampleMask;
            call->Rasterizer = d->RasterizerState;
            call->DepthStencil = d->DepthStencilState;
            call->StripCut = d->IBStripCutValue;
            call->TopologyType = d->PrimitiveTopologyType;
            call->NumRenderTargets = d->NumRenderTargets;
            for ( int i = 0; i < 8; ++i ) call->RtvFormats[i] = d->RTVFormats[i];
            call->DsvFormat = d->DSVFormat;
            call->SampleCount = d->SampleDesc.Count;
            call->SampleQuality = d->SampleDesc.Quality;
            call->NumElements = d->InputLayout.NumElements;
            for ( UINT i = 0; i < d->InputLayout.NumElements; ++i ) {
                const D3D12_INPUT_ELEMENT_DESC& e = d->InputLayout.pInputElementDescs[i];
                WireInputElement& w = call->Elements[i];
                strncpy_s( w.Semantic, e.SemanticName, _TRUNCATE );
                w.SemanticIndex = e.SemanticIndex;
                w.Format = e.Format;
                w.InputSlot = e.InputSlot;
                w.Offset = e.AlignedByteOffset;
                w.SlotClass = e.InputSlotClass;
                w.StepRate = e.InstanceDataStepRate;
            }
            strncpy_s( call->Name, ShaderNames::Describe( d->VS.pShaderBytecode, d->VS.BytecodeLength, d->PS.pShaderBytecode, d->PS.BytecodeLength ).c_str(), _TRUNCATE );
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemotePipeline( call->Id );
            else Logging::Wrn( "Render host: pipeline '{}' refused (0x{:08X}).", static_cast<const char*>( call->Name ), static_cast<uint32_t>( hr ) );
            return hr;
        }
        HRESULT CreateComputePipelineState( const Rhi::ComputePipelineStateDesc* d, Rhi::PipelineState** out ) override {
            Connection::Call<CallPipeline> call( *g_C, CallKind::CreateComputePipeline );
            Common( *call, d->pRootSignature, d->NodeMask, d->Flags );
            call->Shaders[0] = Blob( d->CS );
            strncpy_s( call->Name, ShaderNames::Lookup( d->CS.pShaderBytecode, d->CS.BytecodeLength ).c_str(), _TRUNCATE );
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemotePipeline( call->Id );
            else Logging::Wrn( "Render host: pipeline '{}' refused (0x{:08X}).", static_cast<const char*>( call->Name ), static_cast<uint32_t>( hr ) );
            return hr;
        }
        HRESULT CreateCommandSignature( const D3D12_COMMAND_SIGNATURE_DESC* d, Rhi::RootSignature* rs, Rhi::CommandSignature** out ) override {
            Connection::Call<CallCommandSignature> call( *g_C, CallKind::CreateCommandSignature );
            if ( d->NumArgumentDescs > _countof( call->Arguments ) ) return E_INVALIDARG;
            call->Id = g_C->NewId();
            call->RootSignature = IdOf<RemoteRootSignature>( rs );
            call->ByteStride = d->ByteStride;
            call->NumArguments = d->NumArgumentDescs;
            call->NodeMask = d->NodeMask;
            memcpy( call->Arguments, d->pArgumentDescs, d->NumArgumentDescs * sizeof( D3D12_INDIRECT_ARGUMENT_DESC ) );
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteCommandSignature( call->Id );
            return hr;
        }

        HRESULT CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator** out ) override {
            Connection::Call<CallList> call( *g_C, CallKind::CreateAllocator );
            call->Id = g_C->NewId();
            call->Type = type;
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteAllocator( call->Id );
            return hr;
        }
        HRESULT CreateCommandList( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator* allocator, Rhi::PipelineState* pso, Rhi::CommandList** out ) override {
            Connection::Call<CallList> call( *g_C, CallKind::CreateCommandList );
            call->Id = g_C->NewId();
            call->Type = type;
            call->Allocator = IdOf<RemoteAllocator>( allocator );
            call->Pso = IdOf<RemotePipeline>( pso );
            const HRESULT hr = call.Run( true );   // ordered: the Close of the allocator's last list may still be queued
            if ( SUCCEEDED( hr ) ) *out = new RemoteCommandList( call->Id, type == D3D12_COMMAND_LIST_TYPE_DIRECT );
            return hr;
        }
        HRESULT CreateFence( UINT64 initial, Rhi::Fence** out ) override {
            const uint32_t slot = m_NextFence.fetch_add( 1 );
            if ( slot >= kMaxFences ) g_C->Fatal( "the game ran out of fence slots" );
            g_C->S->Fences[slot].store( initial );
            Connection::Call<CallFence> call( *g_C, CallKind::CreateFence );
            call->Id = g_C->NewId();
            call->Slot = slot;
            call->Initial = initial;
            const HRESULT hr = call.Run();
            if ( SUCCEEDED( hr ) ) *out = new RemoteFence( call->Id, slot );
            return hr;
        }
        HRESULT CreateSwapchain( const Rhi::SwapchainDesc& desc, Rhi::Swapchain** out ) override {
            Connection::Call<CallSwapchain> call( *g_C, CallKind::CreateSwapchain );
            call->Id = g_C->NewId();
            call->Window = U32( desc.Window );
            call->Width = desc.Width;
            call->Height = desc.Height;
            call->BufferCount = desc.BufferCount;
            call->Format = desc.Format;
            call->Flags = desc.Flags;
            call->FrameGeneration = static_cast<uint32_t>( desc.FrameGeneration );
            call->OnWindow = GpuDebug::CommandLineHas( "-RENDERHOSTHWND" );   // for comparison only: not a documented route
            HRESULT hr = call.Run( true, true );
            if ( FAILED( hr ) ) return hr;
            ComPtr<RemoteSwapchain> swapchain;
            swapchain.Attach( new RemoteSwapchain( *call ) );
            if ( call->Surface ) {
                hr = swapchain->m_Surface.Attach( desc.Window, ULongToHandle( call->Surface ) );
                Logging::Inf( "Render host: presenting through a DirectComposition surface (0x{:08X}).", static_cast<uint32_t>( hr ) );
                if ( FAILED( hr ) ) return hr;
            }
            *out = swapchain.Detach();
            return S_OK;
        }

    private:
        static bool SameDesc( const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b ) {
            return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width && a.Height == b.Height && a.DepthOrArraySize == b.DepthOrArraySize
                && a.MipLevels == b.MipLevels && a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality
                && a.Layout == b.Layout && a.Flags == b.Flags;
        }
        static void Fill( CallResource& c, D3D12_HEAP_TYPE heap, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, uint32_t flags ) {
            c.Id = g_C->NewId();
            c.HeapType = heap;
            c.InitialState = state;
            c.Flags = flags;
            c.Desc = *desc;
            c.HasClear = clear != nullptr;
            if ( clear ) c.Clear = *clear;
        }
        static void Common( CallPipeline& c, Rhi::RootSignature* rs, UINT nodeMask, D3D12_PIPELINE_STATE_FLAGS flags ) {
            c.Id = g_C->NewId();
            c.RootSignature = IdOf<RemoteRootSignature>( rs );
            c.NodeMask = nodeMask;
            c.Flags = flags;
        }
        static WireBlob Blob( const D3D12_SHADER_BYTECODE& s ) {
            return { static_cast<uint32_t>( reinterpret_cast<uintptr_t>( s.pShaderBytecode ) ), static_cast<uint32_t>( s.BytecodeLength ) };
        }
        template <typename T, typename D, typename F>
        static void View( Op op, Rhi::Resource* r, const D* desc, F&& dest ) {
            g_C->Send<T>( op, 0, [&]( T& m, uint8_t* ) {
                m.Resource = Id( r );
                m.HasDesc = desc != nullptr;
                if ( desc ) m.Desc = *desc;
                dest( m );
            } );
        }

        Rhi::Caps m_Caps;
        mutable std::mutex m_InfoMutex;
        mutable std::vector<CallAllocationInfo> m_Infos;
        mutable std::unordered_map<uint64_t, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO> m_Prebuild;
        mutable std::atomic<UINT> m_SampleCounts[256] = {};
        ComPtr<Rhi::CommandQueue> m_Direct, m_Copy;
        std::atomic<uint32_t> m_NextHandle{ kSrvHandleBase };
        std::atomic<uint32_t> m_NextFence{ 0 };
    };
}

namespace RenderHostClient {
    /** First line of GD3D11\RenderHost\enabled.txt; empty without the package. */
    static const std::string& InstalledBuild() {
        static const std::string s_build = [] {
            char path[MAX_PATH] = {};
            GetModuleFileNameA( nullptr, path, MAX_PATH );
            std::string file( path );
            file.erase( file.find_last_of( '\\' ) + 1 );
            std::ifstream in( file + "GD3D11\\RenderHost\\enabled.txt" );
            std::string line;
            std::getline( in, line );
            while ( !line.empty() && isspace( static_cast<unsigned char>( line.back() ) ) ) line.pop_back();
            return line;
        }();
        return s_build;
    }
    bool Switch() { return GpuDebug::CommandLineHas( "-GRENDERHOST" ); }
    bool Installed() {
#if defined( BUILD_SPACER ) || defined( BUILD_SPACER_NET )
        return false;
#else
        return InstalledBuild() == RENDER_HOST_BUILD_ID;
#endif
    }
    void LogInstalled( bool d3d12 ) {
        if ( Switch() || InstalledBuild().empty() ) return;
        if ( !Installed() )
            Logging::Wrn( "The 64-bit renderer in GD3D11\\RenderHost is build {}, this ddraw.dll is {}: not used. Install the matching "
                "64-bit renderer package, or delete that folder.", InstalledBuild(), RENDER_HOST_BUILD_ID );
        else if ( d3d12 ) Logging::Inf( "64-bit renderer package: Direct3D 12 runs in the 64-bit process." );
        else Logging::Inf( "64-bit renderer package: not used, it needs GraphicsAPI=D3D12 (Settings, Graphics API)." );
    }
    bool Requested() {
        static const bool s = Switch() || ( Installed() && Engine::IsD3D12Requested() );
        return s;
    }

    ComPtr<Rhi::Device> CreateDevice() {
        g_C = new Connection;
        std::string error;
        if ( !g_C->Start( error ) ) g_C->Fatal( error.c_str() );
        ComPtr<Rhi::Device> device;
        device.Attach( new RemoteDevice );
        Logging::Inf( "Render host: 64-bit process {} renders on {}; {} MiB of address space shared.", GetProcessId( g_C->Process() ),
            g_C->S->Description, sizeof( Shared ) >> 20 );
        return device;
    }

    void Fatal( const char* what ) {
        if ( !g_C ) g_C = new Connection;
        g_C->Fatal( what );
    }

    std::string MemoryReport( const char* path ) {
        Connection::Call<CallMemoryReport> call( *g_C, CallKind::MemoryReport );
        GetFullPathNameA( path, _countof( call->Path ), call->Path, nullptr );
        return SUCCEEDED( call.Run() ) ? std::string( call->Result ) : std::string( "ERR no report from the render host" );
    }
    bool StorageInit() { return SUCCEEDED( Connection::Call<uint32_t>( *g_C, CallKind::StorageInit ).Run() ); }
    HRESULT StorageLoad( const wchar_t* path, Rhi::Resource* texture, const DirectStorageQueue::Request* requests, uint32_t count, uint64_t value ) {
        Connection::Call<CallStorageLoad> call( *g_C, CallKind::StorageLoad );
        if ( wcslen( path ) >= _countof( call->Path ) ) return E_INVALIDARG;
        wcscpy_s( call->Path, path );
        call->Value = value;
        call->Resource = Id( texture );
        call->Requests = { static_cast<uint32_t>( reinterpret_cast<uintptr_t>( requests ) ), static_cast<uint32_t>( count * sizeof( *requests ) ) };
        return call.Run();
    }
    void StorageSubmit() { Connection::Call<uint32_t>( *g_C, CallKind::StorageSubmit ).Run(); }
    void StoragePoll( uint64_t oldestPending, DirectStorageQueue::Status& status ) {
        Connection::Call<CallStoragePoll> call( *g_C, CallKind::StoragePoll );
        call->Oldest = oldestPending;
        call.Run();
        status = call->Status;
    }

    static std::atomic<int64_t> s_waitTicks[WAIT_COUNT];
    WaitScope::WaitScope( Wait kind ) : m_Kind( kind ), m_Start( g_C ? Qpc() : 0 ) {}
    WaitScope::~WaitScope() { if ( m_Start ) s_waitTicks[m_Kind].fetch_add( Qpc() - m_Start, std::memory_order_relaxed ); }

    void DlssFrameGenerationLimits( uint32_t& most, bool& dynamic ) {
        const Shared* S = g_C ? g_C->S : nullptr;
        most = std::max( 1u, S ? S->DlssFgMax.load( std::memory_order_relaxed ) : 0u );
        dynamic = S && S->DlssFgDynamic.load( std::memory_order_relaxed );
    }

    uint32_t ShownPictures() {
        const Shared* S = g_C ? g_C->S : nullptr;
        return S ? S->ShownPictures.load( std::memory_order_relaxed ) : 0u;
    }

    void RenderStart() {
        if ( g_C && g_C->S && g_C->S->Caps.Reflex ) g_C->Send<MsgCall>( Op::RenderStart, 0, []( MsgCall& m, uint8_t* ) { m.Slot = 0; } );
    }

    void BeforeInput( uint32_t lowLatency, bool always ) {
        if ( !g_C || !g_C->S ) return;
        Shared* S = g_C->S;
        static uint32_t s_asked = 0;
        static bool s_on = false;
        // Once more with "off" after it was on. An answer that is still missing is not asked for again.
        if ( ( lowLatency || s_on || always ) && S->AntiLagDone.load( std::memory_order_acquire ) == s_asked ) {
            ZoneScopedN( "Low latency wait" );
            s_on = lowLatency != 0;
            S->LowLatency.store( lowLatency, std::memory_order_relaxed );
            S->InputFrame.store( g_C->Frame, std::memory_order_relaxed );
            S->AntiLagAsked.store( ++s_asked, std::memory_order_release );
            SetEvent( g_C->AntiLagAsk );
            const HANDLE handles[] = { g_C->AntiLagAnswer, g_C->Process() };
            const ULONGLONG end = GetTickCount64() + 100;
            while ( S->AntiLagDone.load( std::memory_order_acquire ) != s_asked ) {
                const ULONGLONG now = GetTickCount64();
                if ( now >= end || WaitForMultipleObjects( 2, handles, FALSE, static_cast<DWORD>( end - now ) ) != WAIT_OBJECT_0 ) {
                    static bool s_logged = false;
                    if ( !std::exchange( s_logged, true ) ) Logging::Wrn( "Render host: {} did not answer within 100 ms.", S->Caps.Reflex ? "Reflex" : "Anti-Lag 2" );
                    break;
                }
            }
        }
        g_C->InputQpc = Qpc();
    }

    void LogStats() {
        if ( !g_C || !g_C->S ) return;
        static uint64_t s_last[18] = {};
        static int64_t s_lastQpc = Qpc();
        LARGE_INTEGER freq;
        QueryPerformanceFrequency( &freq );
        const int64_t now = Qpc();
        if ( now - s_lastQpc < 5 * freq.QuadPart ) return;
        auto delta = [&]( int i, uint64_t v ) { const uint64_t d = v - s_last[i]; s_last[i] = v; return d; };
        const double toMs = 1000.0 / freq.QuadPart;
        const uint64_t frames = delta( 0, g_Stats.Presents ), bytes = delta( 1, g_Stats.StreamBytes ), messages = delta( 2, g_Stats.Messages );
        const uint64_t commands = delta( 3, g_Stats.Commands ), calls = delta( 4, g_Stats.Calls ), callTicks = delta( 5, g_Stats.CallTicks );
        const uint64_t full = delta( 6, g_Stats.RingFullTicks ), replay = delta( 7, g_C->S->ReplayTicks ), lag = delta( 8, g_C->S->PresentLagTicks );
        const uint64_t hostPresents = delta( 9, g_C->S->Presents ), wakes = delta( 10, g_C->S->Wakes );
        const uint64_t gpuBusy = delta( 11, g_C->S->GpuBusyTicks ), mirrored = delta( 12, g_C->S->MirrorBytes ), mirrorTicks = delta( 13, g_C->S->MirrorTicks );
        const uint64_t waitGpu = delta( 14, s_waitTicks[WAIT_GPU] ), waitSwap = delta( 15, s_waitTicks[WAIT_SWAPCHAIN] );
        const uint64_t inputLag = delta( 16, g_C->S->InputLagTicks ), inputFrames = delta( 17, g_C->S->InputLagFrames );
        const double perFrame = frames ? 1.0 / frames : 0.0;
        std::string line = std::format( "Render host: {} frames in {:.1f} s | per frame: {:.1f} KiB, {:.0f} messages, {:.0f} commands, host replay {:.3f} ms, "
            "present reaches DXGI {:.3f} ms after the game's call, {:.1f} wakes, GPU busy {:.2f} ms, game waits {:.2f} ms for the GPU and {:.2f} ms for the "
            "swapchain, input to GPU done {:.2f} ms, {:.1f} KiB copied for the GPU ({:.3f} ms) | {} calls ({:.1f} ms), ring full {:.1f} ms | {} shared buffers, {:.1f} MiB, "
            "{:.1f} MiB mapped | index mismatches {}", frames, ( now - s_lastQpc ) * toMs / 1000.0, bytes * perFrame / 1024.0, messages * perFrame, commands * perFrame,
            replay * toMs * perFrame, hostPresents ? lag * toMs / hostPresents : 0.0, wakes * perFrame, gpuBusy * toMs * perFrame, waitGpu * toMs * perFrame, waitSwap * toMs * perFrame, inputFrames ? inputLag * toMs / inputFrames : 0.0,
            mirrored * perFrame / 1024.0, mirrorTicks * toMs * perFrame, calls, callTicks * toMs, full * toMs,
            g_Stats.SharedBuffers.load(), g_Stats.SharedBytes.load() / 1048576.0, g_Stats.MappedBytes.load() / 1048576.0, g_C->S->IndexMismatches.load() );
        s_lastQpc = now;
        if ( calls > 200 ) {
            static constexpr const char* kNames[] = { "resource", "shared buffer", "heap", "placed target", "allocation info", "footprints", "descriptor heap", "root signature",
                "graphics pipeline", "compute pipeline", "command signature", "allocator", "fence", "sample counts", "hdr output", "timestamps", "reserved texture", "tiling", "prebuild info", "storage init", "storage load", "storage submit", "storage poll", "memory report",
                "command list", "swapchain" };
            line += " | calls so far:";
            for ( size_t i = 0; i < _countof( kNames ); ++i )
                if ( const uint64_t n = g_Stats.KindCount[i].load() ) line += std::format( " {} {},", kNames[i], n );
            line.pop_back();
        }
        Logging::Inf( "{}", line );
    }
}
