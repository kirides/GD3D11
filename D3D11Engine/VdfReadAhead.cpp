#include "pch.h"
#include "VdfReadAhead.h"
#include "Logger.h"
#include "RHI/GpuDebug.h"
#include "Detours/detours.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace VdfReadAhead {
    namespace {
        using FRead = long( __cdecl* )( long, void*, long );
        using FSeek = long( __cdecl* )( long, long );
        using FTell = long( __cdecl* )( long );
        using FClose = long( __cdecl* )( long );
        using FGetHandle = long( __cdecl* )( long, long );

        FRead g_fread = nullptr;
        FSeek g_fseek = nullptr;
        FTell g_ftell = nullptr;
        FClose g_fclose = nullptr;
        FGetHandle g_getfilehandle = nullptr;
        bool g_verify = false;

        constexpr long kBlock = 64 * 1024;
        constexpr long kSmallRead = kBlock / 4;   // reads from this size on go straight to vdfs
        constexpr long kSlots = 4096;             // vdfs handles are small numbers; others stay unbuffered

        /** One per vdfs handle value. The hot path (a few bytes from the buffer) costs one uncontended
            interlocked exchange: the game reads ~25 million times per Gothic2NB load. */
        struct Slot {
            std::atomic<long> Lock{ 0 };
            bool Active = false;     // position known (set on the first small read)
            long Pos = 0;            // logical position: what ftell would say without the buffer
            long RealPos = 0;        // where vdfs's own position is
            long BufStart = 0;
            long BufLen = 0;
            char* Buf = nullptr;
        };
        Slot g_slots[kSlots];

        struct SlotLock {
            Slot& S;
            explicit SlotLock( Slot& s ) : S( s ) {
                while ( S.Lock.exchange( 1, std::memory_order_acquire ) )
                    while ( S.Lock.load( std::memory_order_relaxed ) ) YieldProcessor();
            }
            ~SlotLock() { S.Lock.store( 0, std::memory_order_release ); }
        };

        // 64 KiB buffers are reused: same-size blocks, no churn in the 32-bit address space
        std::mutex g_poolMutex;
        std::vector<char*> g_pool;

        char* TakeBuffer() {
            {
                std::scoped_lock lock( g_poolMutex );
                if ( !g_pool.empty() ) { char* b = g_pool.back(); g_pool.pop_back(); return b; }
            }
            return new char[kBlock];
        }

        void Release( Slot& s ) {
            s.Active = false;
            s.BufLen = 0;
            if ( char* b = s.Buf ) {
                s.Buf = nullptr;
                std::scoped_lock lock( g_poolMutex );
                if ( g_pool.size() < 64 ) g_pool.push_back( b ); else delete[] b;
            }
        }

        Slot* SlotFor( long h ) { return h >= 0 && h < kSlots ? &g_slots[h] : nullptr; }

        /** vdfs's position back to the logical one, for calls that use it directly */
        bool SyncReal( Slot& s, long h ) {
            if ( s.RealPos == s.Pos ) return true;
            if ( g_fseek( h, s.Pos ) < 0 ) return false;
            s.RealPos = s.Pos;
            return true;
        }

        long CopyFromBuffer( Slot& s, char* dst, long size ) {
            const long off = s.Pos - s.BufStart;
            if ( off < 0 || off >= s.BufLen ) return 0;
            const long n = std::min( size, s.BufLen - off );
            memcpy( dst, s.Buf + off, n );
            s.Pos += n;
            return n;
        }

        long ReadBuffered( Slot& s, long h, char* dst, long size ) {
            long done = CopyFromBuffer( s, dst, size );
            while ( done < size ) {
                if ( !SyncReal( s, h ) ) return done > 0 ? done : -1;
                if ( !s.Buf ) s.Buf = TakeBuffer();
                const long got = g_fread( h, s.Buf, kBlock );
                if ( got <= 0 ) {
                    s.BufLen = 0;
                    return done > 0 ? done : got;   // end of file or error, as vdfs reports it
                }
                s.BufStart = s.Pos;
                s.BufLen = got;
                s.RealPos = s.Pos + got;
                done += CopyFromBuffer( s, dst + done, size - done );
            }
            return done;
        }

        void Verify( Slot& s, long h, long start, const void* buffer, long size, long got ) {
            // The same request straight from vdfs at the same position: same count, same bytes
            static std::atomic<long> s_reads{ 0 }, s_mismatches{ 0 };
            std::vector<char> ref( size );
            long refGot = -1;
            // vdfs refuses a seek to the end of the file (-1) but stays there: a read at the end is still a fair reference
            if ( g_fseek( h, start ) >= 0 || g_ftell( h ) == start ) refGot = g_fread( h, ref.data(), size );
            s.RealPos = start + std::max( refGot, 0L );
            const long reads = ++s_reads;
            if ( refGot != got || ( got > 0 && memcmp( ref.data(), buffer, got ) != 0 ) ) {
                if ( ++s_mismatches <= 5 )
                    Logging::Wrn( "VdfVerify: handle {} read of {} at {} gave {} instead of {}", h, size, start, got, refGot );
            }
            if ( reads % 200000 == 0 )
                Logging::Inf( "VdfVerify: {} reads compared, {} differ", reads, s_mismatches.load() );
        }

        long __cdecl HookedRead( long h, void* buffer, long size ) {
            Slot* sp = SlotFor( h );
            if ( !sp && g_verify ) {
                static std::atomic<bool> s_logged{ false };
                if ( !s_logged.exchange( true ) ) Logging::Wrn( "VdfVerify: handle {} is out of range, read unbuffered", h );
            }
            if ( !sp || size <= 0 || !buffer ) return g_fread( h, buffer, size );
            Slot& s = *sp;
            SlotLock lock( s );
            if ( size >= kSmallRead ) {
                if ( !s.Active ) return g_fread( h, buffer, size );
                // What the buffer still holds, then the rest straight from vdfs at the logical position
                const long start = s.Pos;
                char* dst = static_cast<char*>( buffer );
                const long done = CopyFromBuffer( s, dst, size );
                if ( !SyncReal( s, h ) ) { Release( s ); return done > 0 ? done : g_fread( h, buffer, size ); }
                const long got = g_fread( h, dst + done, size - done );
                if ( got > 0 ) s.Pos = s.RealPos = s.Pos + got;
                const long total = got > 0 ? done + got : ( done > 0 ? done : got );
                if ( g_verify ) Verify( s, h, start, buffer, size, total );
                return total;
            }
            if ( !s.Active ) {
                const long pos = g_ftell( h );
                if ( pos < 0 ) return g_fread( h, buffer, size );
                s.Active = true;
                s.Pos = s.RealPos = pos;
                s.BufLen = 0;
            }
            const long start = s.Pos;
            const long got = ReadBuffered( s, h, static_cast<char*>( buffer ), size );
            if ( g_verify ) Verify( s, h, start, buffer, size, got );
            return got;
        }

        long __cdecl HookedSeek( long h, long pos ) {
            Slot* sp = SlotFor( h );
            if ( !sp ) return g_fseek( h, pos );
            SlotLock lock( *sp );
            const long result = g_fseek( h, pos );   // vdfs decides what a valid position is and what to return
            if ( sp->Active ) {
                const long real = g_ftell( h );
                if ( real < 0 ) Release( *sp );
                else sp->Pos = sp->RealPos = real;   // the buffer stays: a seek back into it reads no file
            }
            return result;
        }

        long __cdecl HookedTell( long h ) {
            Slot* sp = SlotFor( h );
            if ( !sp ) return g_ftell( h );
            SlotLock lock( *sp );
            return sp->Active ? sp->Pos : g_ftell( h );
        }

        long __cdecl HookedClose( long h ) {
            if ( Slot* sp = SlotFor( h ) ) {
                SlotLock lock( *sp );
                Release( *sp );
                return g_fclose( h );
            }
            return g_fclose( h );
        }

        long __cdecl HookedGetFileHandle( long h, long arg ) {
            if ( Slot* sp = SlotFor( h ) ) {
                // Whoever reads the OS handle directly expects vdfs's position to be the logical one
                SlotLock lock( *sp );
                if ( sp->Active ) SyncReal( *sp, h );
                Release( *sp );
            }
            return g_getfilehandle( h, arg );
        }
    }

    void Install() {
        HMODULE vdfs = GetModuleHandleA( "vdfs32g.dll" );
        if ( !vdfs ) return;
        g_fread = reinterpret_cast<FRead>( GetProcAddress( vdfs, "vdf_fread" ) );
        g_fseek = reinterpret_cast<FSeek>( GetProcAddress( vdfs, "vdf_fseek" ) );
        g_ftell = reinterpret_cast<FTell>( GetProcAddress( vdfs, "vdf_ftell" ) );
        g_fclose = reinterpret_cast<FClose>( GetProcAddress( vdfs, "vdf_fclose" ) );
        g_getfilehandle = reinterpret_cast<FGetHandle>( GetProcAddress( vdfs, "vdf_getfilehandle" ) );
        if ( !g_fread || !g_fseek || !g_ftell || !g_fclose || !g_getfilehandle ) return;
        if ( GpuDebug::CommandLineHas( "-GNOVDFREADAHEAD" ) ) return;
        g_verify = GpuDebug::CommandLineHas( "-GVDFVERIFY" );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fread ), reinterpret_cast<PVOID>( &HookedRead ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fseek ), reinterpret_cast<PVOID>( &HookedSeek ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_ftell ), reinterpret_cast<PVOID>( &HookedTell ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fclose ), reinterpret_cast<PVOID>( &HookedClose ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_getfilehandle ), reinterpret_cast<PVOID>( &HookedGetFileHandle ) );
        Logging::Inf( "vdfs read-ahead: reads under {} KiB served from a per-file buffer{}", kSmallRead / 1024,
            g_verify ? " (verifying every read)" : "" );
    }
}
