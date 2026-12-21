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

    Threads: vdf_fopen, vdf_fclose and vdf_fexists share one lock. Union's vdfs32g corrupts the heap when two threads
    open or close at once: close frees the handle number before it looks up the file, the free-handle list has no
    atomic count, and every open reallocates one static name buffer. Archolos clears the engine's zFILE_VDFS lock, and
    its KmLib.dll calls vdf_* past that lock anyway.

    Direct handles: all files of an archive share one FILE*, so two threads refilling from it get each other's data.
    With Union's vdfs32g 1.0.0.1 plain archive files are therefore read at their own offset through a second OS handle
    per archive: reads, seeks and tells take no lock but the handle's own and never enter vdfs. Loose, zipped and
    encrypted files still go through vdf_fread, under the open/close lock. With that, zFILE_VDFS::Read, Seek, Pos and
    Size no longer need the engine's global lock and skip it (byte patches); its other calls keep it.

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
#include <cstddef>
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
        using FExitAll = long( __cdecl* )();

        FRead g_fread = nullptr;
        FSeek g_fseek = nullptr;
        FTell g_ftell = nullptr;
        FClose g_fclose = nullptr;
        FGetHandle g_getfilehandle = nullptr;
        FOpen g_fopen = nullptr;
        FExists g_fexists = nullptr;
        FExitAll g_exitall = nullptr;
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
            // Direct handles only: Pos is vdf_ftell's position, StreamPos where the next read starts after a failed seek
            HANDLE Archive = nullptr;
            uint32_t Base = 0, Size = 0, StreamPos = 0;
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

        /** Around vdfs's open, close and exists, and reads of handles that are not direct. Taken after a slot's lock (close), never before one. */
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

        /** For handles that are not direct: vdfs moves a position other handles may share, then reads. */
        long ReadLocked( long h, void* buffer, long size ) {
            OpenCloseLock lock;
            return g_fread( h, buffer, size );
        }

        /** Union's vdfs32g 1.0.0.1, the build whose file objects we know. */
        struct UnionVdfs {
            static constexpr DWORD kTimeStamp = 0x62B75999, kImageSize = 0x5A000;
            static constexpr uintptr_t kHandleTable = 0x53310;    // Entry*[500]
            static constexpr uintptr_t kVirtualVtable = 0x4E074;  // CFileVirtual: a plain file in an archive
            static constexpr size_t kIsEncryptedSlot = 9;

            struct VirtualFile {
                void** Vtable;
                void* Archive;       // msvcr100 FILE*, shared by all files of the archive
                char Unknown[0x58];
                uint32_t Base;
                uint32_t Pos;
                uint32_t Size;
            };
            struct Entry { VirtualFile* File; long Pos; };
        };
        static_assert( offsetof( UnionVdfs::VirtualFile, Base ) == 0x60 && offsetof( UnionVdfs::VirtualFile, Size ) == 0x68 );

        uintptr_t g_union = 0;   // vdfs32g's base if it is that build
        using FFileNo = int( __cdecl* )( void* );
        using FGetOsHandle = intptr_t( __cdecl* )( int );
        FFileNo g_fileno = nullptr;
        FGetOsHandle g_getOsHandle = nullptr;

        struct ArchiveHandle { void* Stream; HANDLE Handle; };
        std::vector<ArchiveHandle> g_archives;   // under g_openCloseLock; closed with the process

        bool FindUnionVdfs( HMODULE vdfs ) {
            const auto base = reinterpret_cast<uintptr_t>( vdfs );
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>( base + reinterpret_cast<const IMAGE_DOS_HEADER*>( base )->e_lfanew );
            if ( nt->FileHeader.TimeDateStamp != UnionVdfs::kTimeStamp || nt->OptionalHeader.SizeOfImage != UnionVdfs::kImageSize ) return false;
            HMODULE crt = GetModuleHandleA( "msvcr100.dll" );
            if ( !crt ) return false;
            g_fileno = reinterpret_cast<FFileNo>( GetProcAddress( crt, "_fileno" ) );
            g_getOsHandle = reinterpret_cast<FGetOsHandle>( GetProcAddress( crt, "_get_osfhandle" ) );
            if ( !g_fileno || !g_getOsHandle ) return false;
            g_union = base;
            return true;
        }

        /** Our own OS handle on an archive, with its own file position; nullptr if it can't be reopened. */
        HANDLE ReopenArchive( void* stream ) {
            for ( const ArchiveHandle& a : g_archives ) if ( a.Stream == stream ) return a.Handle;
            HANDLE own = ReOpenFile( reinterpret_cast<HANDLE>( g_getOsHandle( g_fileno( stream ) ) ), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_FLAG_OVERLAPPED );
            if ( own == INVALID_HANDLE_VALUE ) {
                Wrn( "VdfReadAhead: can't reopen an archive (error {}), its files are read under a lock", GetLastError() );
                own = nullptr;
            }
            g_archives.push_back( { stream, own } );
            return own;
        }

        /** Where a freshly opened handle's data is, if it is a plain archive file. Under g_openCloseLock. */
        bool FindDirect( long h, HANDLE& archive, uint32_t& base, uint32_t& size ) {
            if ( !g_union || h < 0 || h >= 500 ) return false;
            const auto* entry = reinterpret_cast<UnionVdfs::Entry* const*>( g_union + UnionVdfs::kHandleTable )[h];
            UnionVdfs::VirtualFile* file = entry ? entry->File : nullptr;
            if ( !file || reinterpret_cast<uintptr_t>( file->Vtable ) != g_union + UnionVdfs::kVirtualVtable || !file->Archive ) return false;
            if ( reinterpret_cast<int( __thiscall* )( void* )>( file->Vtable[UnionVdfs::kIsEncryptedSlot] )( file ) ) return false;
            archive = ReopenArchive( file->Archive );
            base = file->Base;
            size = file->Size;
            return archive != nullptr;
        }

        struct ReadEvent {
            HANDLE Handle = CreateEventA( nullptr, TRUE, FALSE, nullptr );
            ~ReadEvent() { if ( Handle ) CloseHandle( Handle ); }
        };

        bool ReadAt( HANDLE file, uint64_t offset, void* dst, uint32_t size ) {
            thread_local ReadEvent event;
            if ( !event.Handle ) return false;
            OVERLAPPED at = {};
            at.Offset = static_cast<DWORD>( offset );
            at.OffsetHigh = static_cast<DWORD>( offset >> 32 );
            at.hEvent = event.Handle;
            DWORD got = 0;
            if ( !ReadFile( file, dst, size, nullptr, &at ) && GetLastError() != ERROR_IO_PENDING ) return false;
            return GetOverlappedResult( file, &at, &got, TRUE ) && got == size;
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

        /** vdf_fread on a direct handle: same count and positions as vdfs, which returns 0 for a failed read. */
        long ReadDirect( Slot& s, char* dst, uint32_t size ) {
            if ( static_cast<uint32_t>( s.Pos ) < s.Size ) s.StreamPos = s.Pos;
            if ( s.StreamPos >= s.Size ) return 0;
            const uint32_t total = std::min( size, s.Size - s.StreamPos );
            for ( uint32_t done = 0; done < total; ) {
                const uint32_t at = s.StreamPos + done, left = total - done;
                const uint32_t bufStart = s.BufStart, bufLen = s.BufLen;
                if ( at >= bufStart && at - bufStart < bufLen ) {
                    const uint32_t n = std::min( left, bufLen - ( at - bufStart ) );
                    memcpy( dst + done, s.Buf + ( at - bufStart ), n );
                    done += n;
                    continue;
                }
                const bool whole = left >= static_cast<uint32_t>( kSmallRead );   // big: straight into the caller's memory
                const uint32_t n = whole ? left : std::min<uint32_t>( kBlock, s.Size - at );
                if ( !whole ) {
                    if ( !s.Buf ) s.Buf = TakeBuffer();
                    s.BufLen = 0;
                }
                if ( !ReadAt( s.Archive, uint64_t( s.Base ) + at, whole ? dst + done : s.Buf, n ) ) {
                    Wrn( "VdfReadAhead: reading {} bytes at {} of '{}' failed (error {})", n, at, s.Name, GetLastError() );
                    return 0;
                }
                if ( whole ) { done += n; continue; }
                s.BufStart = at;
                s.BufLen = n;
            }
            s.StreamPos += total;
            s.Pos += total;
            return total;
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
                const long got = ReadLocked( h, s.Buf, kBlock );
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
            if ( g_fseek( h, start ) >= 0 || g_ftell( h ) == start ) refGot = ReadLocked( h, ref.data(), size );
            s.RealPos = start + std::max( refGot, 0L );
            const long reads = ++s_reads;
            if ( refGot != got || ( got > 0 && memcmp( ref.data(), buffer, got ) != 0 ) ) {
                if ( ++s_mismatches <= 5 )
                    Wrn( "VdfVerify: handle {} read of {} at {} gave {} instead of {}", h, size, start, got, refGot );
            }
            if ( reads % 200000 == 0 )
                Inf( "VdfVerify: {} reads compared, {} differ", reads, s_mismatches.load() );
        }

        void VerifyDirect( Slot& s, long h, const void* buffer, long size, long got ) {
            // vdfs's own answer; no other vdf_fread runs meanwhile, so its shared FILE* is ours
            static std::atomic<long> s_reads{ 0 }, s_mismatches{ 0 };
            const long start = static_cast<long>( s.StreamPos ) - got;
            std::vector<char> ref( size );
            const long refGot = g_fseek( h, start ) >= 0 ? ReadLocked( h, ref.data(), size ) : 0;
            const long reads = ++s_reads;
            if ( ( refGot != got || memcmp( ref.data(), buffer, got ) != 0 ) && ++s_mismatches <= 5 )
                Wrn( "VdfVerify: direct read of {} at {} of '{}' gave {} instead of {}", size, start, s.Name, got, refGot );
            if ( reads % 1000000 == 0 )
                Inf( "VdfVerify: {} direct reads compared, {} differ", reads, s_mismatches.load() );
        }

        long __cdecl HookedRead( long h, void* buffer, long size ) {
            Slot* sp = SlotFor( h );
            if ( !sp && g_verify ) {
                static std::atomic<bool> s_logged{ false };
                if ( !s_logged.exchange( true ) ) Wrn( "VdfVerify: handle {} is out of range, read unbuffered", h );
            }
            if ( !sp ) return ReadLocked( h, buffer, size );
            Slot& s = *sp;
            SlotLock lock( s );
            if ( s.Archive ) {   // a 0-byte read too: it moves the stream to the last valid seek
                const long got = ReadDirect( s, static_cast<char*>( buffer ), size );
                if ( g_verify && size > 0 ) VerifyDirect( s, h, buffer, size, got );
                return got;
            }
            if ( s.Bypass || size <= 0 || !buffer ) return ReadLocked( h, buffer, size );
            if ( size >= kSmallRead ) {
                if ( !s.Active ) return ReadLocked( h, buffer, size );
                // What the buffer still holds, then the rest straight from vdfs at the logical position
                const long start = s.Pos;
                char* dst = static_cast<char*>( buffer );
                const long done = CopyFromBuffer( s, dst, size );
                if ( !SyncReal( s, h ) ) { Release( s ); return done > 0 ? done : ReadLocked( h, buffer, size ); }
                const long got = ReadLocked( h, dst + done, size - done );
                if ( got > 0 ) s.Pos = s.RealPos = s.Pos + got;
                const long total = got > 0 ? done + got : ( done > 0 ? done : got );
                if ( g_verify ) Verify( s, h, start, buffer, size, total );
                return total;
            }
            if ( !s.Active ) {
                const long pos = g_ftell( h );
                if ( pos < 0 ) return ReadLocked( h, buffer, size );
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
            if ( s.Archive ) {   // as vdfs: the position is taken either way, outside the file is -1
                s.Pos = pos;
                return static_cast<uint32_t>( pos ) < s.Size ? pos : -1;
            }
            const long result = g_fseek( h, pos );   // vdfs decides what a valid position is and what to return
            if ( result < 0 ) {
                // Leave vdfs as an unbuffered caller would have left it, see the header
                if ( s.Active && !s.Bypass && s.RealPos != s.Pos ) {
                    char none;
                    g_fseek( h, s.Pos );
                    ReadLocked( h, &none, 0 );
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
            if ( sp->Archive ) return sp->Pos;
            return sp->Active && !sp->Bypass ? sp->Pos : g_ftell( h );
        }

        long __cdecl HookedOpen( const char* name, long flags ) {
            long h;
            HANDLE archive = nullptr;
            uint32_t base = 0, size = 0;
            {
                OpenCloseLock lock;
                h = g_fopen( name, flags );
                if ( !FindDirect( h, archive, base, size ) ) archive = nullptr;
            }
            if ( Slot* sp = SlotFor( h ) ) {
                SlotLock lock( *sp );
                sp->Archive = archive;
                sp->Base = base;
                sp->Size = size;
                sp->StreamPos = 0;
                if ( archive ) sp->Pos = 0;
                if ( name ) {
                    const size_t len = strlen( name ), keep = std::min( len, sizeof( sp->Name ) - 1 );
                    memcpy( sp->Name, name + len - keep, keep );
                    sp->Name[keep] = 0;
                }
            }
            return h;
        }

        long __cdecl HookedClose( long h ) {
            if ( Slot* sp = SlotFor( h ) ) {
                SlotLock lock( *sp );
                Release( *sp );
                sp->Bypass = false;
                sp->Archive = nullptr;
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
                if ( sp->Archive ) {   // from here on vdfs has the position, and the handle is an ordinary one
                    g_fseek( h, sp->Pos );
                    sp->Archive = nullptr;
                }
                if ( sp->Active ) SyncReal( *sp, h );
                Release( *sp );
            }
            return g_getfilehandle( h, arg );
        }

        long __cdecl HookedExitAll() {
            OpenCloseLock lock;
            g_archives.clear();   // its FILE*s are gone; our handles stay open, a read may still be running
            return g_exitall();
        }

        // zFILE_VDFS::Size, Seek, Pos, Read( char* ), Read( void*, long ): "no lock object -> skip" becomes always skip,
        // before the vdf_* call (Lock) and after it (Unlock)
        constexpr BytePatch kSkipLock_G2[] = {
            { 0x0044942C, "\x85\xC9\x74\x07"sv, "\x85\xC9\xEB\x07"sv },
            { 0x00449453, "\x85\xC9\x74\x05"sv, "\x85\xC9\xEB\x05"sv },
            { 0x004494CF, "\x85\xC9\x74\x07"sv, "\x85\xC9\xEB\x07"sv },
            { 0x00449835, "\x85\xC9\x5B\x74\x05"sv, "\x85\xC9\x5B\xEB\x05"sv },
            { 0x00449A6C, "\x85\xC9\x74\x07"sv, "\x85\xC9\xEB\x07"sv },
            { 0x00449A93, "\x85\xC9\x74\x05"sv, "\x85\xC9\xEB\x05"sv },
            { 0x0044A937, "\x3B\xCB\x74\x07"sv, "\x3B\xCB\xEB\x07"sv },
            { 0x0044A95F, "\x3B\xCB\x8B\xF8\x74\x05"sv, "\x3B\xCB\x8B\xF8\xEB\x05"sv },
            { 0x0044AC41, "\x3B\xCB\x74\x07"sv, "\x3B\xCB\xEB\x07"sv },
            { 0x0044AC73, "\x3B\xCB\x74\x05"sv, "\x3B\xCB\xEB\x05"sv },
        };
        constexpr BytePatch kSkipLock_G1[] = {
            { 0x0044539C, "\x85\xC9\x74\x07"sv, "\x85\xC9\xEB\x07"sv },
            { 0x004453C3, "\x85\xC9\x74\x05"sv, "\x85\xC9\xEB\x05"sv },
            { 0x0044543F, "\x85\xC9\x74\x07"sv, "\x85\xC9\xEB\x07"sv },
            { 0x004456E9, "\x85\xC9\x5B\x74\x05"sv, "\x85\xC9\x5B\xEB\x05"sv },
            { 0x0044573C, "\x85\xC9\x74\x07"sv, "\x85\xC9\xEB\x07"sv },
            { 0x00445763, "\x85\xC9\x74\x05"sv, "\x85\xC9\xEB\x05"sv },
            { 0x00446607, "\x3B\xCB\x74\x07"sv, "\x3B\xCB\xEB\x07"sv },
            { 0x0044662F, "\x3B\xCB\x8B\xF8\x74\x05"sv, "\x3B\xCB\x8B\xF8\xEB\x05"sv },
            { 0x00446911, "\x3B\xCB\x74\x07"sv, "\x3B\xCB\xEB\x07"sv },
            { 0x00446943, "\x3B\xCB\x74\x05"sv, "\x3B\xCB\xEB\x05"sv },
        };

        FixResult Install( Game game ) {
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
            g_exitall = reinterpret_cast<FExitAll>( GetProcAddress( vdfs, "vdf_exitall" ) );
            if ( !g_exitall ) return FixResult::Skip( "vdfs32g.dll lacks vdf_exitall" );
            const bool direct = FindUnionVdfs( vdfs );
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
            tx.Attach( reinterpret_cast<void**>( &g_exitall ), reinterpret_cast<void*>( &HookedExitAll ), {} );
            FixResult result = tx.Commit();
            if ( result.Applied && direct ) {
                const FixResult skip = ApplyBytePatches( PerGame( game, kSkipLock_G2, kSkipLock_G1 ) );
                Inf( "VdfReadAhead: archive files are read at their own offset, zFILE_VDFS reads {}",
                    skip.Applied ? "skip the engine's lock" : "keep the engine's lock: " + skip.Reason );
            } else if ( result.Applied ) {
                Inf( "VdfReadAhead: unknown vdfs32g.dll, reads go through it and keep the engine's lock" );
            }
            if ( result.Applied && g_verify ) Inf( "VdfReadAhead: verifying every read (-GVDFVERIFY)" );
            return result;
        }
    }

    extern const FixDef VdfReadAhead = {
        "VdfReadAhead", "VDF reads: serve the game's small reads from a 64 KiB buffer per file",
        true, GameAny, &Install, "-GNOVDFREADAHEAD" };
}
