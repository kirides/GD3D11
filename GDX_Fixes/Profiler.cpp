/*  -GDXPROFILE (testing only): samples the game's main thread at ~1 kHz and appends, every 2 s, each sample's time,
    EIP and the first return addresses found by walking EBP to System\GDX_Fixes_profile.bin; module ranges go to
    GDX_Fixes_profile_modules.txt. tools/gdx_profile.py attributes the samples to ZenGin functions.  */
#include "GdxCore.h"

#include <tlhelp32.h>
#include <thread>

namespace Gdx {
    namespace {
        struct Sample { uint32_t TimeMs, Eip, Ret[3]; };

        std::string g_dir;

        bool Readable( uintptr_t p ) { return p >= 0x10000 && p < 0x7FFF0000 && ( p & 3 ) == 0; }

        void WriteModules() {
            FILE* f = nullptr;
            if ( fopen_s( &f, ( g_dir + "GDX_Fixes_profile_modules.txt" ).c_str(), "w" ) || !f ) return;
            HANDLE snap = CreateToolhelp32Snapshot( TH32CS_SNAPMODULE, GetCurrentProcessId() );
            MODULEENTRY32 me{ sizeof( me ) };
            for ( BOOL ok = Module32First( snap, &me ); ok; ok = Module32Next( snap, &me ) )
                fprintf( f, "%08X %08X %s\n", static_cast<unsigned>( reinterpret_cast<uintptr_t>( me.modBaseAddr ) ), me.modBaseSize, me.szModule );
            CloseHandle( snap );
            fclose( f );
        }

        void Run( DWORD mainThread ) {
            HANDLE thread = OpenThread( THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, mainThread );
            if ( !thread ) return;
            HANDLE timer = CreateWaitableTimerExW( nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS );
            SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL );
            FILE* f = nullptr;
            if ( fopen_s( &f, ( g_dir + "GDX_Fixes_profile.bin" ).c_str(), "wb" ) || !f ) return;
            std::vector<Sample> batch;
            const DWORD start = GetTickCount();
            DWORD lastFlush = start, lastModules = 0;
            for ( ;; ) {
                if ( timer ) {
                    LARGE_INTEGER due; due.QuadPart = -10000;   // 1 ms
                    SetWaitableTimer( timer, &due, 0, nullptr, nullptr, FALSE );
                    WaitForSingleObject( timer, INFINITE );
                } else Sleep( 1 );
                if ( SuspendThread( thread ) == static_cast<DWORD>( -1 ) ) break;
                CONTEXT c{};
                c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                Sample s{};
                if ( GetThreadContext( thread, &c ) ) {
                    s.Eip = c.Eip;
                    uintptr_t ebp = c.Ebp;
                    for ( int i = 0; i < 3 && Readable( ebp ) && !IsBadReadPtr( reinterpret_cast<void*>( ebp ), 8 ); ++i ) {
                        s.Ret[i] = reinterpret_cast<const uint32_t*>( ebp )[1];
                        const uintptr_t next = reinterpret_cast<const uint32_t*>( ebp )[0];
                        if ( next <= ebp ) break;
                        ebp = next;
                    }
                }
                ResumeThread( thread );
                s.TimeMs = GetTickCount() - start;
                batch.push_back( s );
                const DWORD now = GetTickCount();
                if ( now - lastFlush >= 2000 ) {
                    fwrite( batch.data(), sizeof( Sample ), batch.size(), f );
                    fflush( f );
                    batch.clear();
                    lastFlush = now;
                    if ( now - lastModules >= 20000 ) { WriteModules(); lastModules = now; }
                }
            }
        }
    }

    void ProfilerStart() {
        if ( !CommandLineHas( "-GDXPROFILE" ) ) return;
        char exe[MAX_PATH] = {};
        GetModuleFileNameA( nullptr, exe, MAX_PATH );
        g_dir = exe;
        g_dir.resize( g_dir.find_last_of( '\\' ) + 1 );
        Inf( "-GDXPROFILE: sampling the main thread into GDX_Fixes_profile.bin" );
        std::thread( Run, GetCurrentThreadId() ).detach();
    }
}
