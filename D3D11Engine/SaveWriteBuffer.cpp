#include "pch.h"
#include "SaveWriteBuffer.h"
#include "Logger.h"
#include "RHI/GpuDebug.h"
#include "Detours/detours.h"
#include "zSTRING.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace SaveWriteBuffer {
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER)
    namespace {
        // Gothic2.exe's static CRT and zFILE_FILE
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

        FWrite g_fwrite = reinterpret_cast<FWrite>( 0x007D2023 );
        FSeek g_fseek = reinterpret_cast<FSeek>( 0x007D1F26 );
        FTell g_ftell = reinterpret_cast<FTell>( 0x007D1DA3 );
        FFlush g_fflush = reinterpret_cast<FFlush>( 0x007D21D9 );
        FClose g_fclose = reinterpret_cast<FClose>( 0x007D215C );
        FPuts g_fputs = reinterpret_cast<FPuts>( 0x007D233F );
        FRead g_fread = reinterpret_cast<FRead>( 0x007D23EF );
        FGets g_fgets = reinterpret_cast<FGets>( 0x007D238D );
        const FOpen g_fopen = reinterpret_cast<FOpen>( 0x007D2010 );
        FileCreate g_create = reinterpret_cast<FileCreate>( 0x004439F0 );   // zFILE_FILE::Create()
        constexpr uintptr_t kGetFullPath = 0x00446360;                     // zSTRING zFILE_FILE::GetFullPath()
        constexpr size_t kFileHandle = 0x8C;                                // zFILE_FILE::file_handle

        constexpr size_t kBlock = 64 * 1024;
        constexpr size_t kMaxFile = 64u << 20;   // above this a file goes back to the plain CRT path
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
            Logging::Wrn( "SaveWriteBuffer: {} ({} bytes) back to direct writes: {}{}", file.Path.empty() ? "file" : file.Path,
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
            if ( !ok ) Logging::Wrn( "SaveWriteBuffer: writing {} ({} bytes) failed", file.Path, file.Size );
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
                    else if ( ++s_differ <= 5 ) Logging::Wrn( "SaveVerify: {} differs from the direct write at byte {}", file.Path, at );
                    Logging::Inf( "SaveVerify: {} files compared, {} differ", s_files, s_differ );
                }
            }
            ReturnBlocks( file.Blocks );
            Forget( i );
            return result;
        }

        int __fastcall HookedCreate( void* zfile, void* edx ) {
            const int result = g_create( zfile, edx );
            FILE* f = *reinterpret_cast<FILE**>( reinterpret_cast<char*>( zfile ) + kFileHandle );
            if ( !f || Find( f ) >= 0 ) return result;
            // Only savegame files: logs and other files the game keeps open must reach the disk as they are written
            std::string fullPath;
            {
                alignas( 4 ) char storage[sizeof( zSTRING )];
                auto* path = reinterpret_cast<zSTRING*( __fastcall* )( void*, void*, void* )>( kGetFullPath )( zfile, nullptr, storage );
                fullPath = path->ToChar();
                path->~zSTRING();
            }
            std::string upper = fullPath;
            for ( char& ch : upper ) ch = static_cast<char>( toupper( static_cast<unsigned char>( ch ) ) );
            if ( upper.find( "\\SAVES\\" ) == std::string::npos && upper.find( "/SAVES/" ) == std::string::npos ) return result;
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
    }
#endif

    void Install() {
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER)
        if ( GpuDebug::CommandLineHas( "-GNOSAVEBUFFER" ) ) return;
        // Only on the exe whose CRT and zFILE_FILE these addresses are: check the first bytes
        static const uint8_t kCreate[] = { 0x6A, 0xFF };
        static const uint8_t kTell[] = { 0x56, 0x8B, 0x74, 0x24, 0x08 };
        if ( memcmp( reinterpret_cast<const void*>( 0x004439F0 ), kCreate, sizeof( kCreate ) ) != 0
            || memcmp( reinterpret_cast<const void*>( 0x007D1DA3 ), kTell, sizeof( kTell ) ) != 0 ) {
            Logging::Wrn( "SaveWriteBuffer: unexpected code at zFILE_FILE::Create or ftell, savegames write directly" );
            return;
        }
        g_verify = GpuDebug::CommandLineHas( "-GSAVEVERIFY" );
        DetourAttach( reinterpret_cast<PVOID*>( &g_create ), reinterpret_cast<PVOID>( &HookedCreate ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fwrite ), reinterpret_cast<PVOID>( &HookedWrite ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fputs ), reinterpret_cast<PVOID>( &HookedPuts ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fseek ), reinterpret_cast<PVOID>( &HookedSeek ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_ftell ), reinterpret_cast<PVOID>( &HookedTell ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fflush ), reinterpret_cast<PVOID>( &HookedFlush ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fclose ), reinterpret_cast<PVOID>( &HookedClose ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fread ), reinterpret_cast<PVOID>( &HookedRead ) );
        DetourAttach( reinterpret_cast<PVOID*>( &g_fgets ), reinterpret_cast<PVOID>( &HookedGets ) );
        Logging::Inf( "SaveWriteBuffer: files the game creates are written from memory at close{}",
            g_verify ? " (verifying every file)" : "" );
#endif
    }
}
