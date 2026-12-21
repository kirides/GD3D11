/*  VdfReadAhead: the game's small vdfs reads come from a 64 KiB read-ahead buffer per file.

    What: Detours hooks on the vdfs32g.dll exports vdf_fopen (name for the log), vdf_fread, vdf_fseek, vdf_ftell, vdf_fclose,
    vdf_getfilehandle and vdf_fexists (found by name, so any game and any vdfs32g build). Reads under 16 KiB are served from a
    per-handle buffer; bigger reads take what the buffer holds and the rest straight from vdfs.

    Why it is safe: callers see exactly what vdfs would give them: seeks go to vdfs (which decides validity and
    the return value) and keep the logical position, ftell reports the logical position, and handing out the OS
    handle (vdf_getfilehandle) first moves vdfs to the logical position and drops the buffer. Each handle has its
    own spin lock, so the loader thread and the game thread stay correct. -GVDFVERIFY re-reads every buffered
    request straight from vdfs and compares: 0 of 9.8 million reads differed on G2, 0 of 87 million on Gothic2NB.
    -GNOVDFREADAHEAD or VdfReadAhead=0 turn it off.

    Threads: vdf_fopen, vdf_fclose and vdf_fexists share one lock; reads, seeks and tells never take it. Union's
    vdfs32g corrupts the heap when two threads open or close at once: close frees the handle number before it looks
    up the file, the free-handle list has no atomic count, and every open reallocates one static name buffer. Archolos
    clears the engine's zFILE_VDFS lock, and its KmLib.dll calls vdf_* past that lock anyway.

    Failed seeks: Union's vdfs32g keeps two positions per handle, the one vdf_ftell reports and the stream's own read
    position. A failed vdf_fseek (outside the file, or exactly to its end) moves only the first; the next vdf_fread
    then reads on from where the last read ended. Without the buffer that is the caller's logical position, with it
    it is the end of the last 64 KiB block. So a failed seek replays the seek from vdfs positioned at the logical
    position (seek there, a 0-byte read to move the stream, the failed seek again) and the handle stays unbuffered
    until a seek succeeds. Broken mod files rely on that: Gothic2NB's PC_LOB_SLEEPER3.MRM has a stale archive chunk
    size, zCFileBIN seeks to a negative chunk end, and only the vanilla "read on" behavior gets the mesh loader out
    of its chunk loop (with the buffer it read at the end of the file forever: Oldworld never finished loading).

    The first 10 replayed seeks are logged with the file name, then every 1000th with the count.

    Why it helps: zCArchiver reads every value with its own zFILE::Read, and ASCII archives (savegames of some
    mods) read strings one byte per call, each a locked vdf_fread: ~25 million calls per Gothic2NB load.  */
#include "../Fixes.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace Gdx::Fixes {
    namespace {
        using FRead = long( __cdecl* )( long, void*, long );
        using FSeek = long( __cdecl* )( long, long );
        using FTell = long( __cdecl* )( long );
        using FClose = long( __cdecl* )( long );
        using FGetHandle = long( __cdecl* )( long, long );
        using FOpen = long( __cdecl* )( const char*, long );
        using FExists = long( __cdecl* )( const char*, long );

        FRead g_fread = nullptr;
        FSeek g_fseek = nullptr;
        FTell g_ftell = nullptr;
        FClose g_fclose = nullptr;
        FGetHandle g_getfilehandle = nullptr;
        FOpen g_fopen = nullptr;
        FExists g_fexists = nullptr;
        bool g_verify = false;

        constexpr long kBlock = 64 * 1024;
        constexpr long kSmallRead = kBlock / 4;   // reads from this size on go straight to vdfs
        constexpr long kSlots = 4096;             // vdfs handles are small numbers; others stay unbuffered

        /** One per vdfs handle value. The hot path (a few bytes from the buffer) costs one uncontended
            interlocked exchange: the game reads ~25 million times per Gothic2NB load. */
        struct Slot {
            std::atomic<long> Lock{ 0 };
            bool Active = false;     // position known (set on the first small read)
            bool Bypass = false;     // after a failed seek: everything straight to vdfs until a seek succeeds
            long Pos = 0;            // logical position: what ftell would say without the buffer
            long RealPos = 0;        // where vdfs's own position is
            long BufStart = 0;
            long BufLen = 0;
            char* Buf = nullptr;
            char Name[64] = {};      // tail of the opened name, for the failed-seek log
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

        /** Around vdfs's open, close and exists only. Taken after a slot's lock (close), never before one. */
        CRITICAL_SECTION g_openCloseLock;

        struct OpenCloseLock {
            OpenCloseLock() { EnterCriticalSection( &g_openCloseLock ); }
            ~OpenCloseLock() { LeaveCriticalSection( &g_openCloseLock ); }
            OpenCloseLock( const OpenCloseLock& ) = delete;
            OpenCloseLock& operator=( const OpenCloseLock& ) = delete;
        };

        long CloseLocked( long h ) {
            OpenCloseLock lock;
            return g_fclose( h );
        }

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
                    Wrn( "VdfVerify: handle {} read of {} at {} gave {} instead of {}", h, size, start, got, refGot );
            }
            if ( reads % 200000 == 0 )
                Inf( "VdfVerify: {} reads compared, {} differ", reads, s_mismatches.load() );
        }

        long __cdecl HookedRead( long h, void* buffer, long size ) {
            Slot* sp = SlotFor( h );
            if ( !sp && g_verify ) {
                static std::atomic<bool> s_logged{ false };
                if ( !s_logged.exchange( true ) ) Wrn( "VdfVerify: handle {} is out of range, read unbuffered", h );
            }
            if ( !sp || size <= 0 || !buffer ) return g_fread( h, buffer, size );
            Slot& s = *sp;
            SlotLock lock( s );
            if ( s.Bypass ) return g_fread( h, buffer, size );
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
            Slot& s = *sp;
            SlotLock lock( s );
            const long result = g_fseek( h, pos );   // vdfs decides what a valid position is and what to return
            if ( result < 0 ) {
                // Leave vdfs as an unbuffered caller would have left it, see the header
                if ( s.Active && !s.Bypass && s.RealPos != s.Pos ) {
                    char none;
                    g_fseek( h, s.Pos );
                    g_fread( h, &none, 0 );
                    g_fseek( h, pos );
                    static std::atomic<long> s_replays{ 0 };
                    if ( const long n = ++s_replays; n <= 10 || n % 1000 == 0 )
                        Inf( "VdfReadAhead: failed seek to {} in '{}' (handle {}, at {}, buffered to {}): vdfs moved to {} first, unbuffered until a seek succeeds ({} so far)",
                            pos, s.Name, h, s.Pos, s.RealPos, s.Pos, n );
                }
                Release( s );
                s.Bypass = true;
                return result;
            }
            s.Bypass = false;
            if ( s.Active ) {
                const long real = g_ftell( h );
                if ( real < 0 ) Release( s );
                else s.Pos = s.RealPos = real;   // the buffer stays: a seek back into it reads no file
            }
            return result;
        }

        long __cdecl HookedTell( long h ) {
            Slot* sp = SlotFor( h );
            if ( !sp ) return g_ftell( h );
            SlotLock lock( *sp );
            return sp->Active && !sp->Bypass ? sp->Pos : g_ftell( h );
        }

        long __cdecl HookedOpen( const char* name, long flags ) {
            long h;
            {
                OpenCloseLock lock;
                h = g_fopen( name, flags );
            }
            if ( Slot* sp = SlotFor( h ); sp && name ) {
                SlotLock lock( *sp );
                const size_t len = strlen( name ), keep = std::min( len, sizeof( sp->Name ) - 1 );
                memcpy( sp->Name, name + len - keep, keep );
                sp->Name[keep] = 0;
            }
            return h;
        }

        long __cdecl HookedClose( long h ) {
            if ( Slot* sp = SlotFor( h ) ) {
                SlotLock lock( *sp );
                Release( *sp );
                sp->Bypass = false;
                return CloseLocked( h );
            }
            return CloseLocked( h );
        }

        long __cdecl HookedExists( const char* name, long flags ) {
            OpenCloseLock lock;
            return g_fexists( name, flags );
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

        FixResult Install( Game ) {
            HMODULE vdfs = GetModuleHandleA( "vdfs32g.dll" );
            if ( !vdfs ) return FixResult::Skip( "vdfs32g.dll is not loaded" );
            g_fread = reinterpret_cast<FRead>( GetProcAddress( vdfs, "vdf_fread" ) );
            g_fseek = reinterpret_cast<FSeek>( GetProcAddress( vdfs, "vdf_fseek" ) );
            g_ftell = reinterpret_cast<FTell>( GetProcAddress( vdfs, "vdf_ftell" ) );
            g_fclose = reinterpret_cast<FClose>( GetProcAddress( vdfs, "vdf_fclose" ) );
            g_getfilehandle = reinterpret_cast<FGetHandle>( GetProcAddress( vdfs, "vdf_getfilehandle" ) );
            g_fopen = reinterpret_cast<FOpen>( GetProcAddress( vdfs, "vdf_fopen" ) );
            g_fexists = reinterpret_cast<FExists>( GetProcAddress( vdfs, "vdf_fexists" ) );
            if ( !g_fread || !g_fseek || !g_ftell || !g_fclose || !g_getfilehandle || !g_fopen || !g_fexists )
                return FixResult::Skip( "vdfs32g.dll lacks one of vdf_fopen/fread/fseek/ftell/fclose/getfilehandle/fexists" );
            InitializeCriticalSectionAndSpinCount( &g_openCloseLock, 1000 );
            g_verify = CommandLineHas( "-GVDFVERIFY" );
            // Exports of whichever vdfs32g.dll is installed: no fixed prologue, only the jump check
            HookTransaction tx( "VdfReadAhead" );
            tx.Attach( reinterpret_cast<void**>( &g_fread ), reinterpret_cast<void*>( &HookedRead ), {} );
            tx.Attach( reinterpret_cast<void**>( &g_fseek ), reinterpret_cast<void*>( &HookedSeek ), {} );
            tx.Attach( reinterpret_cast<void**>( &g_ftell ), reinterpret_cast<void*>( &HookedTell ), {} );
            tx.Attach( reinterpret_cast<void**>( &g_fopen ), reinterpret_cast<void*>( &HookedOpen ), {} );
            tx.Attach( reinterpret_cast<void**>( &g_fclose ), reinterpret_cast<void*>( &HookedClose ), {} );
            tx.Attach( reinterpret_cast<void**>( &g_getfilehandle ), reinterpret_cast<void*>( &HookedGetFileHandle ), {} );
            tx.Attach( reinterpret_cast<void**>( &g_fexists ), reinterpret_cast<void*>( &HookedExists ), {} );
            FixResult result = tx.Commit();
            if ( result.Applied && g_verify ) Inf( "VdfReadAhead: verifying every read (-GVDFVERIFY)" );
            return result;
        }
    }

    extern const FixDef VdfReadAhead = {
        "VdfReadAhead", "VDF reads: serve the game's small reads from a 64 KiB buffer per file",
        true, GameAny, &Install, "-GNOVDFREADAHEAD" };
}
