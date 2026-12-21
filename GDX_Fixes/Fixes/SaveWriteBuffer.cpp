/*  SaveWriteBuffer: savegame files are written from memory when the game closes them.

    What: Detours hooks on zFILE_FILE::Create (G2 2.6 0x004439F0, G1 1.08k 0x0043FAE0) and on the exe's static
    CRT fwrite, fputs, fseek, ftell, fflush, fclose, fread and fgets (G2 0x007D1DA3..0x007D23EF, G1
    0x00778405..0x00778A51: the same CRT, the same code). A FILE* that Create opened for a
    path under Saves\ or a mod's saves_<name>\ is kept as a list of pooled 64 KiB blocks; at fclose the blocks go
    out in large writes before the real fclose. A file that starts with a write of 1 MiB or more is left alone: a mod
    that builds the whole file in memory itself (Archolos' KmLib.dll) gains nothing from a second copy.
    Every other FILE* passes straight through (one lock-free compare).

    Why it is safe: the file's bytes are the same: writes, seeks (also past the end, filled with zeros) and ftell
    are replayed on memory exactly as the CRT would, and the data is on disk before fclose returns. A read on a
    file being written, or a file over 64 MiB, hands it back to the CRT at the logical position. -GSAVEVERIFY
    replays every call through the game's own CRT into "<file>.verify" and compares both at close (0 of 101
    files differed over three G2 saves). -GNOSAVEBUFFER or SaveWriteBuffer=0 turn it off.

    Why it helps: zCArchiverGeneric writes each chunk and then patches its length in (ftell, fseek back, write
    4 bytes, fseek forward); every fseek flushes the CRT buffer, so a save is several kernel calls per object,
    ~90% of the time a save takes (G2 save: 440 -> 84 ms).  */
#include "../Fixes.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace Gdx::Fixes {
    namespace {
        // The exe's static CRT and zFILE_FILE (set by Install from the game's table)
        using FWrite = size_t( __cdecl* )( const void*, size_t, size_t, FILE* );
        using FSeek = int( __cdecl* )( FILE*, long, int );
        using FTell = long( __cdecl* )( FILE* );
        using FFlush = int( __cdecl* )( FILE* );
        using FClose = int( __cdecl* )( FILE* );
        using FPuts = int( __cdecl* )( const char*, FILE* );
        using FRead = size_t( __cdecl* )( void*, size_t, size_t, FILE* );
        using FGets = char* ( __cdecl* )( char*, int, FILE* );
        using FOpen = FILE* ( __cdecl* )( const char*, const char* );
        using FileCreate = int( __fastcall* )( void* file, void* edx );

        FWrite g_fwrite;
        FSeek g_fseek;
        FTell g_ftell;
        FFlush g_fflush;
        FClose g_fclose;
        FPuts g_fputs;
        FRead g_fread;
        FGets g_fgets;
        FOpen g_fopen;
        FileCreate g_create;         // zFILE_FILE::Create()
        uintptr_t g_getFullPath;     // zSTRING zFILE_FILE::GetFullPath()
        uintptr_t g_zStringDtor;     // zSTRING::~zSTRING()
        constexpr size_t kFileHandle = 0x8C;   // zFILE_FILE::file_handle, G2 and G1

        constexpr size_t kBlock = 64 * 1024;
        constexpr size_t kMaxFile = 64u << 20;   // above this a file goes back to the plain CRT path
        constexpr size_t kWholeFile = 1u << 20;  // a first write this big is the caller's own buffer: pass it on
        constexpr int kMaxOpen = 8;
        bool g_verify = false;

        struct Op { uint8_t Kind; long Value; std::string Data; };   // verify: 0 write, 1 seek

        struct File {
            FILE* Stream = nullptr;
            std::vector<char*> Blocks;
            size_t Size = 0, Pos = 0;
            std::string Path;
            std::vector<Op> Ops;         // verify only
        };

        std::atomic<FILE*> g_streams[kMaxOpen];   // lock-free check on every CRT call of the game
        File* g_files[kMaxOpen] = {};             // main thread only: the game saves there
        std::atomic<int> g_open{ 0 };

        std::mutex g_poolMutex;
        std::vector<char*> g_pool;

        char* TakeBlock() {
            {
                std::scoped_lock lock( g_poolMutex );
                if ( !g_pool.empty() ) { char* b = g_pool.back(); g_pool.pop_back(); return b; }
            }
            return new char[kBlock];
        }

        void ReturnBlocks( std::vector<char*>& blocks ) {
            std::scoped_lock lock( g_poolMutex );
            for ( char* b : blocks ) g_pool.push_back( b );
            blocks.clear();
            // Between saves keep enough for a typical save file; the rest goes back to the heap
            while ( g_pool.size() > 64 ) { delete[] g_pool.back(); g_pool.pop_back(); }
        }

        int Find( FILE* f ) {
            if ( !f || g_open.load( std::memory_order_relaxed ) == 0 ) return -1;
            for ( int i = 0; i < kMaxOpen; ++i ) if ( g_streams[i].load( std::memory_order_relaxed ) == f ) return i;
            return -1;
        }

        void Forget( int i ) {
            g_streams[i].store( nullptr );
            delete g_files[i];
            g_files[i] = nullptr;
            --g_open;
        }

        /** Writes the blocks to the real stream: large writes go straight to the OS through the CRT. */
        bool WriteOut( File& file ) {
            if ( g_fseek( file.Stream, 0, SEEK_SET ) != 0 ) return false;
            for ( size_t off = 0, b = 0; off < file.Size; off += kBlock, ++b ) {
                const size_t n = std::min( kBlock, file.Size - off );
                if ( g_fwrite( file.Blocks[b], 1, n, file.Stream ) != n ) return false;
            }
            return true;
        }

        /** Too big or an unexpected call: hand the file back to the CRT at the logical position. */
        void Detach( int i, const char* why ) {
            File& file = *g_files[i];
            const bool ok = WriteOut( file ) && g_fseek( file.Stream, static_cast<long>( file.Pos ), SEEK_SET ) == 0;
            Wrn( "SaveWriteBuffer: {} ({} bytes) back to direct writes: {}{}", file.Path.empty() ? "file" : file.Path,
                file.Size, why, ok ? "" : " - writing what was buffered failed" );
            ReturnBlocks( file.Blocks );
            Forget( i );
        }

        bool Store( File& file, const void* src, size_t bytes ) {
            const size_t end = file.Pos + bytes;
            if ( end > kMaxFile ) return false;
            while ( file.Blocks.size() * kBlock < end ) file.Blocks.push_back( TakeBlock() );
            if ( file.Pos > file.Size ) {   // a seek past the end: the gap reads as zeros, as on disk
                for ( size_t p = file.Size; p < file.Pos; ) {
                    const size_t n = std::min( kBlock - p % kBlock, file.Pos - p );
                    memset( file.Blocks[p / kBlock] + p % kBlock, 0, n );
                    p += n;
                }
            }
            const char* s = static_cast<const char*>( src );
            for ( size_t p = file.Pos; p < end; ) {
                const size_t n = std::min( kBlock - p % kBlock, end - p );
                memcpy( file.Blocks[p / kBlock] + p % kBlock, s + ( p - file.Pos ), n );
                p += n;
            }
            if ( g_verify ) file.Ops.push_back( { 0, 0, std::string( s, bytes ) } );
            file.Pos = end;
            file.Size = std::max( file.Size, end );
            return true;
        }

        size_t __cdecl HookedWrite( const void* src, size_t size, size_t count, FILE* f ) {
            const int i = Find( f );
            if ( i < 0 ) return g_fwrite( src, size, count, f );
            if ( size == 0 || count == 0 ) return 0;
            if ( g_files[i]->Size == 0 && g_files[i]->Pos == 0 && size * count >= kWholeFile ) {
                Forget( i );
                return g_fwrite( src, size, count, f );
            }
            if ( !Store( *g_files[i], src, size * count ) ) {
                Detach( i, "over the in-memory limit" );
                return g_fwrite( src, size, count, f );
            }
            return count;
        }

        int __cdecl HookedPuts( const char* s, FILE* f ) {
            const int i = Find( f );
            if ( i < 0 ) return g_fputs( s, f );
            if ( !Store( *g_files[i], s, strlen( s ) ) ) {
                Detach( i, "over the in-memory limit" );
                return g_fputs( s, f );
            }
            return 0;
        }

        int __cdecl HookedSeek( FILE* f, long offset, int origin ) {
            const int i = Find( f );
            if ( i < 0 ) return g_fseek( f, offset, origin );
            File& file = *g_files[i];
            const long long base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? static_cast<long long>( file.Pos )
                : origin == SEEK_END ? static_cast<long long>( file.Size ) : -1;
            const long long target = base + offset;
            if ( base < 0 || target < 0 ) return -1;   // as the CRT: EINVAL, position unchanged
            file.Pos = static_cast<size_t>( target );
            if ( g_verify ) file.Ops.push_back( { 1, static_cast<long>( target ), {} } );
            return 0;
        }

        long __cdecl HookedTell( FILE* f ) {
            const int i = Find( f );
            if ( i < 0 ) return g_ftell( f );
            return static_cast<long>( g_files[i]->Pos );
        }

        int __cdecl HookedFlush( FILE* f ) {
            if ( Find( f ) < 0 ) return g_fflush( f );
            return 0;   // the data reaches the file at fclose, before it returns
        }

        size_t __cdecl HookedRead( void* dst, size_t size, size_t count, FILE* f ) {
            const int i = Find( f );
            if ( i >= 0 ) Detach( i, "read on a file being written" );
            return g_fread( dst, size, count, f );
        }

        char* __cdecl HookedGets( char* dst, int n, FILE* f ) {
            const int i = Find( f );
            if ( i >= 0 ) Detach( i, "read on a file being written" );
            return g_fgets( dst, n, f );
        }

        bool SameFile( const std::string& a, const std::string& b, size_t& at ) {
            FILE* fa = fopen( a.c_str(), "rb" );
            FILE* fb = fopen( b.c_str(), "rb" );
            bool same = fa && fb;
            std::vector<char> ba( kBlock ), bb( kBlock );
            at = 0;
            while ( same ) {
                const size_t na = fread( ba.data(), 1, kBlock, fa ), nb = fread( bb.data(), 1, kBlock, fb );
                if ( na != nb || memcmp( ba.data(), bb.data(), na ) != 0 ) {
                    same = false;
                    for ( size_t k = 0; k < std::min( na, nb ); ++k ) if ( ba[k] != bb[k] ) { at += k; break; }
                    break;
                }
                at += na;
                if ( na < kBlock ) break;
            }
            if ( fa ) fclose( fa );
            if ( fb ) fclose( fb );
            return same;
        }

        int __cdecl HookedClose( FILE* f ) {
            const int i = Find( f );
            if ( i < 0 ) return g_fclose( f );
            File& file = *g_files[i];
            const bool ok = WriteOut( file );
            if ( !ok ) Wrn( "SaveWriteBuffer: writing {} ({} bytes) failed", file.Path, file.Size );
            const int result = g_fclose( f );

            if ( g_verify && !file.Path.empty() ) {
                // The game's own calls once more, through its CRT, into a second file
                const std::string ref = file.Path + ".verify";
                if ( FILE* v = g_fopen( ref.c_str(), "w+b" ) ) {
                    for ( const Op& op : file.Ops ) {
                        if ( op.Kind == 0 ) g_fwrite( op.Data.data(), op.Data.size(), 1, v );
                        else g_fseek( v, op.Value, SEEK_SET );
                    }
                    g_fclose( v );
                    size_t at = 0;
                    static int s_files = 0, s_differ = 0;
                    ++s_files;
                    if ( SameFile( file.Path, ref, at ) ) DeleteFileA( ref.c_str() );
                    else if ( ++s_differ <= 5 ) Wrn( "SaveVerify: {} differs from the direct write at byte {}", file.Path, at );
                    Inf( "SaveVerify: {} files compared, {} differ", s_files, s_differ );
                }
            }
            ReturnBlocks( file.Blocks );
            Forget( i );
            return result;
        }

        /** A folder named Saves (the game) or saves_<mod> (a mod's own) in an upper-case path. */
        bool InSaveFolder( std::string_view upper ) {
            constexpr std::string_view kSaves = "SAVES";
            for ( size_t at = upper.find( kSaves ); at != upper.npos; at = upper.find( kSaves, at + 1 ) ) {
                const size_t end = at + kSaves.size();
                if ( at == 0 || end >= upper.size() || ( upper[at - 1] != '\\' && upper[at - 1] != '/' ) ) continue;
                if ( upper[end] == '\\' || upper[end] == '/' ) return true;
                if ( upper[end] == '_' && upper.find_first_of( "\\/", end ) != upper.npos ) return true;
            }
            return false;
        }

        int __fastcall HookedCreate( void* zfile, void* edx ) {
            const int result = g_create( zfile, edx );
            FILE* f = *reinterpret_cast<FILE**>( reinterpret_cast<char*>( zfile ) + kFileHandle );
            if ( !f || Find( f ) >= 0 ) return result;
            // Only savegame files: logs and other files the game keeps open must reach the disk as they are written
            std::string fullPath;
            {
                alignas( 4 ) char storage[20];   // zSTRING: text pointer +8, length +0xC
                auto* path = reinterpret_cast<char*( __fastcall* )( void*, void*, void* )>( g_getFullPath )( zfile, nullptr, storage );
                if ( const char* text = *reinterpret_cast<const char**>( path + 8 ) ) fullPath = text;
                reinterpret_cast<void( __fastcall* )( void* )>( g_zStringDtor )( path );
            }
            std::string upper = fullPath;
            for ( char& ch : upper ) ch = static_cast<char>( toupper( static_cast<unsigned char>( ch ) ) );
            if ( !InSaveFolder( upper ) ) return result;
            for ( int i = 0; i < kMaxOpen; ++i ) {
                if ( g_streams[i].load() ) continue;
                auto* file = new File;
                file->Stream = f;
                file->Path = std::move( fullPath );
                g_files[i] = file;
                ++g_open;
                g_streams[i].store( f );
                return result;
            }
            return result;   // more than kMaxOpen files at once: this one writes directly
        }

        // Original prologues of zFILE_FILE::Create and the CRT functions we hook, in the order they are attached
        constexpr Code kHooks_G2[] = {
            { 0x004439F0, "\x6A\xFF\x68\xBE\xD0\x7E"sv },   // zFILE_FILE::Create
            { 0x007D2023, "\x55\x8B\xEC\x56\xFF\x75"sv },   // fwrite
            { 0x007D233F, "\x55\x8B\xEC\x53\x56\x57"sv },   // fputs
            { 0x007D1F26, "\x55\x8B\xEC\x56\xFF\x75"sv },   // fseek
            { 0x007D1DA3, "\x56\x8B\x74\x24\x08\x57"sv },   // ftell
            { 0x007D21D9, "\x56\x8B\x74\x24\x08\x85"sv },   // fflush
            { 0x007D215C, "\x56\x8B\x74\x24\x08\x57"sv },   // fclose
            { 0x007D23EF, "\x55\x8B\xEC\x56\xFF\x75"sv },   // fread
            { 0x007D238D, "\x55\x8B\xEC\x83\x7D\x0C"sv },   // fgets
        };
        constexpr Code kHooks_G1[] = {
            { 0x0043FAE0, "\x6A\xFF\x68\xE6\x30\x79"sv },   // zFILE_FILE::Create
            { 0x00778685, "\x55\x8B\xEC\x56\xFF\x75"sv },   // fwrite
            { 0x007789A1, "\x55\x8B\xEC\x53\x56\x57"sv },   // fputs
            { 0x00778588, "\x55\x8B\xEC\x56\xFF\x75"sv },   // fseek
            { 0x00778405, "\x56\x8B\x74\x24\x08\x57"sv },   // ftell
            { 0x0077883B, "\x56\x8B\x74\x24\x08\x85"sv },   // fflush
            { 0x007787BE, "\x56\x8B\x74\x24\x08\x57"sv },   // fclose
            { 0x00778A51, "\x55\x8B\xEC\x56\xFF\x75"sv },   // fread
            { 0x007789EF, "\x55\x8B\xEC\x83\x7D\x0C"sv },   // fgets
        };
        // Called, not hooked: fopen (verify copies), zFILE_FILE::GetFullPath, zSTRING::~zSTRING
        constexpr Code kCalls_G2[] = {
            { 0x007D2010, "\x6A\x40\xFF\x74\x24\x0C"sv },
            { 0x00446360, "\x6A\xFF\x68\x97\xD4\x7E\x00"sv },
            { 0x00401160, "\x56\x8B\xF1\xC7\x06"sv },
        };
        constexpr Code kCalls_G1[] = {
            { 0x00778672, "\x6A\x40\xFF\x74\x24\x0C"sv },
            { 0x00442400, "\x6A\xFF\x68\x97\x34\x79\x00"sv },
            { 0x00401260, "\x56\x8B\xF1\xC7\x06"sv },
        };

        FixResult Install( Game game ) {
            const auto hooks = PerGame( game, kHooks_G2, kHooks_G1 );
            const auto calls = PerGame( game, kCalls_G2, kCalls_G1 );
            if ( FixResult check = CheckCode( calls ); !check.Applied ) return check;
            g_create = reinterpret_cast<FileCreate>( hooks[0].Address );
            g_fwrite = reinterpret_cast<FWrite>( hooks[1].Address );
            g_fputs = reinterpret_cast<FPuts>( hooks[2].Address );
            g_fseek = reinterpret_cast<FSeek>( hooks[3].Address );
            g_ftell = reinterpret_cast<FTell>( hooks[4].Address );
            g_fflush = reinterpret_cast<FFlush>( hooks[5].Address );
            g_fclose = reinterpret_cast<FClose>( hooks[6].Address );
            g_fread = reinterpret_cast<FRead>( hooks[7].Address );
            g_fgets = reinterpret_cast<FGets>( hooks[8].Address );
            g_fopen = reinterpret_cast<FOpen>( calls[0].Address );
            g_getFullPath = calls[1].Address;
            g_zStringDtor = calls[2].Address;
            g_verify = CommandLineHas( "-GSAVEVERIFY" );
            HookTransaction tx( "SaveWriteBuffer" );
            tx.Attach( reinterpret_cast<void**>( &g_create ), reinterpret_cast<void*>( &HookedCreate ), hooks[0].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_fwrite ), reinterpret_cast<void*>( &HookedWrite ), hooks[1].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_fputs ), reinterpret_cast<void*>( &HookedPuts ), hooks[2].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_fseek ), reinterpret_cast<void*>( &HookedSeek ), hooks[3].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_ftell ), reinterpret_cast<void*>( &HookedTell ), hooks[4].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_fflush ), reinterpret_cast<void*>( &HookedFlush ), hooks[5].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_fclose ), reinterpret_cast<void*>( &HookedClose ), hooks[6].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_fread ), reinterpret_cast<void*>( &HookedRead ), hooks[7].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_fgets ), reinterpret_cast<void*>( &HookedGets ), hooks[8].Bytes );
            FixResult result = tx.Commit();
            if ( result.Applied && g_verify ) Inf( "SaveWriteBuffer: verifying every file (-GSAVEVERIFY)" );
            return result;
        }
    }

    extern const FixDef SaveWriteBuffer = {
        "SaveWriteBuffer", "Savegames: write files from memory at close instead of thousands of small writes and seeks",
        true, GameG2_26 | GameG1_108k, &Install, "-GNOSAVEBUFFER" };
}
