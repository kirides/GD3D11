#include "pch.h"
#include "LoadProfiler.h"
#include "Logging.h"
#include "RHI/GpuDebug.h"
#include <psapi.h>

namespace LoadProfiler {
    namespace {
        struct Phase { const char* Name; double Ms; unsigned Count; };
        struct Module { uintptr_t Base, End; std::string Path; };
        constexpr int kMaxFrames = 48;
        constexpr size_t kMaxSamples = 60000;   // one minute at 1 kHz
        constexpr size_t kStackCopy = 64 * 1024;
        struct Sample { uint32_t Count; uint32_t Frames[kMaxFrames]; };

        std::mutex g_Mutex;
        std::vector<Phase> g_Phases;
        std::atomic<bool> g_Active{ false };
        long long g_Start = 0;
        int g_Slot = -1;
        int g_LoadIndex = 0;

        HANDLE g_MainThread = nullptr;
        uintptr_t g_StackBase = 0;
        std::thread g_Sampler;
        std::atomic<bool> g_Stop{ false };
        std::vector<Sample> g_Samples;
        std::vector<Module> g_Modules;   // sorted by base
        uintptr_t g_MinBase = 0, g_MaxEnd = 0;

        int g_FramesLeft = 0;
        long long g_LastFrame = 0;
        long long g_LoadEnd = 0;
        std::vector<float> g_FrameMs;

        long long Now() { LARGE_INTEGER t; QueryPerformanceCounter( &t ); return t.QuadPart; }
        double ToMs( long long ticks ) {
            static const double freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency( &f ); return double( f.QuadPart ); }();
            return double( ticks ) * 1000.0 / freq;
        }

        const Module* FindModule( uintptr_t a ) {
            if ( a < g_MinBase || a >= g_MaxEnd ) return nullptr;
            auto it = std::upper_bound( g_Modules.begin(), g_Modules.end(), a,
                []( uintptr_t v, const Module& m ) { return v < m.Base; } );
            if ( it == g_Modules.begin() ) return nullptr;
            --it;
            return a < it->End ? &*it : nullptr;
        }

        // True when a call instruction ends at p (E8 rel32, FF /2 forms). The bytes may be unreadable.
        __declspec(noinline) bool HasCallBytesBefore( const uint8_t* p ) {
            if ( p[-5] == 0xE8 ) return true;
            if ( p[-6] == 0xFF && ( ( p[-5] >> 3 ) & 7 ) == 2 ) return true;   // FF 15 / FF 9x disp32
            if ( p[-3] == 0xFF && ( ( p[-2] >> 3 ) & 7 ) == 2 && ( p[-2] >> 6 ) == 1 ) return true;   // disp8
            if ( p[-2] == 0xFF && ( ( p[-1] >> 3 ) & 7 ) == 2 && ( ( p[-1] >> 6 ) == 3 || ( p[-1] >> 6 ) == 0 ) ) return true;
            if ( p[-7] == 0xFF && ( ( p[-6] >> 3 ) & 7 ) == 2 && ( p[-6] >> 6 ) == 2 ) return true;   // disp32 + SIB
            return p[-4] == 0xFF && ( ( p[-3] >> 3 ) & 7 ) == 2 && ( p[-3] >> 6 ) == 1;   // disp8 + SIB
        }

        // The bytes are read in a function of their own because Clang's __try only catches faults in called functions.
        bool IsCallPreceded( uintptr_t a, const Module& m ) {
            if ( a < m.Base + 8 ) return false;
            __try {
                return HasCallBytesBefore( reinterpret_cast<const uint8_t*>( a ) );
            } __except ( EXCEPTION_EXECUTE_HANDLER ) {
                return false;
            }
        }

        void SnapshotModules() {
            g_Modules.clear();
            HMODULE mods[1024];
            DWORD needed = 0;
            if ( !K32EnumProcessModules( GetCurrentProcess(), mods, sizeof( mods ), &needed ) ) return;
            for ( DWORD i = 0; i < std::min<DWORD>( needed / sizeof( HMODULE ), 1024 ); ++i ) {
                MODULEINFO mi{};
                char path[MAX_PATH] = {};
                if ( !K32GetModuleInformation( GetCurrentProcess(), mods[i], &mi, sizeof( mi ) ) ) continue;
                GetModuleFileNameA( mods[i], path, MAX_PATH );
                const uintptr_t base = reinterpret_cast<uintptr_t>( mi.lpBaseOfDll );
                g_Modules.push_back( { base, base + mi.SizeOfImage, path } );
            }
            std::sort( g_Modules.begin(), g_Modules.end(), []( const Module& a, const Module& b ) { return a.Base < b.Base; } );
            g_MinBase = g_Modules.empty() ? 0 : g_Modules.front().Base;
            g_MaxEnd = 0;
            for ( const Module& m : g_Modules ) g_MaxEnd = std::max( g_MaxEnd, m.End );
        }

        void SamplerLoop() {
            HANDLE timer = CreateWaitableTimerExW( nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS );
            std::vector<uint8_t> stack( kStackCopy );
            while ( !g_Stop.load( std::memory_order_relaxed ) && g_Samples.size() < kMaxSamples ) {
                if ( timer ) {
                    LARGE_INTEGER due; due.QuadPart = -10000;   // 1 ms
                    SetWaitableTimer( timer, &due, 0, nullptr, nullptr, FALSE );
                    WaitForSingleObject( timer, 100 );
                } else {
                    Sleep( 1 );
                }
                if ( SuspendThread( g_MainThread ) == DWORD( -1 ) ) continue;
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                size_t copied = 0;
                if ( GetThreadContext( g_MainThread, &ctx ) && ctx.Esp < g_StackBase ) {
                    copied = std::min<size_t>( g_StackBase - ctx.Esp, kStackCopy );
                    // ESP may be on another stack (plugins switch stacks). Copy only committed pages without
                    // PAGE_GUARD: touching a guard page here raises 0x80000001 in this thread and strips the
                    // guard the owner's stack needs to grow.
                    for ( uintptr_t at = ctx.Esp, end = ctx.Esp + copied; at < end; ) {
                        MEMORY_BASIC_INFORMATION mbi{};
                        if ( !VirtualQuery( reinterpret_cast<const void*>( at ), &mbi, sizeof( mbi ) ) || mbi.State != MEM_COMMIT
                            || ( mbi.Protect & ( PAGE_GUARD | PAGE_NOACCESS ) ) ) {
                            end = at;
                        } else {
                            at = std::min<uintptr_t>( end, reinterpret_cast<uintptr_t>( mbi.BaseAddress ) + mbi.RegionSize );
                            continue;
                        }
                        copied = end - ctx.Esp;
                    }
                    if ( copied ) memcpy( stack.data(), reinterpret_cast<const void*>( ctx.Esp ), copied );
                }
                ResumeThread( g_MainThread );
                if ( !copied ) continue;

                Sample s{};
                s.Frames[s.Count++] = ctx.Eip;
                const uint32_t* words = reinterpret_cast<const uint32_t*>( stack.data() );
                for ( size_t i = 0; i < copied / 4 && s.Count < kMaxFrames; ++i ) {
                    const uintptr_t v = words[i];
                    const Module* m = FindModule( v );
                    if ( m && IsCallPreceded( v, *m ) ) s.Frames[s.Count++] = uint32_t( v );
                }
                g_Samples.push_back( s );
            }
            if ( timer ) CloseHandle( timer );
        }

        void WriteSamples() {
            const std::string path = std::format( "system\\GD3D11\\loadprofile_{}.txt", g_LoadIndex );
            FILE* f = fopen( path.c_str(), "wb" );
            if ( !f ) return;
            fprintf( f, "slot %d\n", g_Slot );
            for ( const Module& m : g_Modules ) fprintf( f, "module %08X %08X %s\n", unsigned( m.Base ), unsigned( m.End ), m.Path.c_str() );
            for ( const Sample& s : g_Samples ) {
                fputs( "s", f );
                for ( uint32_t i = 0; i < s.Count; ++i ) fprintf( f, " %X", s.Frames[i] );
                fputs( "\n", f );
            }
            fclose( f );
            Logging::Inf( "LoadProfile: {} samples written to {}", g_Samples.size(), path );
        }
    }

    bool Enabled() {
        static const bool s = GpuDebug::CommandLineHas( "-GLOADPROFILE" );
        return s;
    }

    bool Active() { return g_Active.load( std::memory_order_relaxed ); }

    void BeginLoad( int slot ) {
        if ( !Enabled() || Active() ) return;
        {
            std::lock_guard lock( g_Mutex );
            g_Phases.clear();
        }
        g_Slot = slot;
        ++g_LoadIndex;
        g_FramesLeft = 0;

        NT_TIB* tib = reinterpret_cast<NT_TIB*>( NtCurrentTeb() );
        g_StackBase = reinterpret_cast<uintptr_t>( tib->StackBase );
        DuplicateHandle( GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_MainThread,
            THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0 );
        SnapshotModules();
        g_Samples.clear();
        g_Samples.reserve( kMaxSamples );
        g_Stop = false;
        g_Active = true;
        g_Start = Now();
        g_Sampler = std::thread( SamplerLoop );
        Logging::Inf( "LoadProfile: load {} of slot {} started", g_LoadIndex, slot );
    }

    void EndLoad() {
        if ( !Active() ) return;
        const double total = ToMs( Now() - g_Start );
        g_Stop = true;
        if ( g_Sampler.joinable() ) g_Sampler.join();
        g_Active = false;
        if ( g_MainThread ) { CloseHandle( g_MainThread ); g_MainThread = nullptr; }

        Logging::Inf( "LoadProfile: load {} of slot {} took {:.1f} ms", g_LoadIndex, g_Slot, total );
        {
            std::lock_guard lock( g_Mutex );
            for ( const Phase& p : g_Phases ) {
                Logging::Inf( "LoadProfile:   {:<40} {:9.1f} ms  x{}", p.Name, p.Ms, p.Count );
            }
        }
        WriteSamples();
        g_Samples = {};

        g_FrameMs.clear();
        g_FrameMs.reserve( 300 );
        g_FramesLeft = 300;
        g_LoadEnd = g_LastFrame = Now();
    }

    void OnFrame() {
        if ( g_FramesLeft <= 0 ) return;
        const long long now = Now();
        g_FrameMs.push_back( float( ToMs( now - g_LastFrame ) ) );
        g_LastFrame = now;
        if ( --g_FramesLeft > 0 ) return;
        float maxMs = 0;
        int over33 = 0;
        for ( float ms : g_FrameMs ) { maxMs = std::max( maxMs, ms ); over33 += ms > 33.3f; }
        Logging::Inf( "LoadProfile: first frame {:.1f} ms after the load, 300 frames in {:.1f} ms, max {:.1f} ms, {} over 33 ms",
            g_FrameMs.front(), ToMs( now - g_LoadEnd ), maxMs, over33 );
        std::string top;
        for ( size_t i = 0; i < std::min<size_t>( 12, g_FrameMs.size() ); ++i ) top += std::format( " {:.0f}", g_FrameMs[i] );
        Logging::Inf( "LoadProfile: first frames (ms):{}", top );
    }

    Scope::Scope( const char* name ) : m_Name( name ), m_Start( Active() ? Now() : 0 ) {}

    Scope::~Scope() {
        if ( !m_Start || !Active() ) return;
        const double ms = ToMs( Now() - m_Start );
        std::lock_guard lock( g_Mutex );
        for ( Phase& p : g_Phases ) {
            if ( p.Name == m_Name || strcmp( p.Name, m_Name ) == 0 ) { p.Ms += ms; ++p.Count; return; }
        }
        g_Phases.push_back( { m_Name, ms, 1 } );
    }
}
