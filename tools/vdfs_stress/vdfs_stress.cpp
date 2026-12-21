// Runs the real Vdfs32g.dll outside the game, plain or with GDX_Fixes' VdfReadAhead on it. Built and started by run.py.
//   vdfs_stress diff                                  random calls: every result must equal the plain dll's
//   vdfs_stress raw|fix|lock own|same THREADS SECONDS CHUNK
// raw = plain dll, fix = VdfReadAhead, lock = plain dll with one global lock around every call. own = each thread has
// its own files, same = all threads share 8. CHUNK = bytes per read, 0 = only open and close.
// Exit code: 0 ok, 1 wrong results, 2 setup failed, 3 crashed.
#include <climits>
#include <fstream>
#include <thread>

#include "GDX_Fixes/Fixes.h"

namespace {
    using FInitAll = long( __cdecl* )( long, char*, long* );
    using FOpen = long( __cdecl* )( const char*, long );
    using FHandle = long( __cdecl* )( long );
    using FRead = long( __cdecl* )( long, void*, long );
    using FSeek = long( __cdecl* )( long, long );

    FOpen vdfOpen;
    FHandle vdfClose, vdfSize, vdfTell;
    FRead vdfRead;
    FSeek vdfSeek;

    std::vector<std::string> g_names, g_contents;
    std::mutex g_globalLock;

    [[noreturn]] void Quit( int code ) {
        fflush( stdout );
        TerminateProcess( GetCurrentProcess(), code );   // no vdfs or Union shutdown code
        __assume( 0 );
    }

    LONG WINAPI OnCrash( EXCEPTION_POINTERS* info ) {
        printf( "CRASH %08lX at %p\n", info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress );
        Quit( 3 );
    }

    bool LoadVdfs() {
        HMODULE vdfs = LoadLibraryA( "vdfs32g.dll" );
        if ( !vdfs ) { printf( "vdfs32g.dll not loaded, error %lu\n", GetLastError() ); return false; }
        auto get = [&]( auto& f, const char* name ) { f = reinterpret_cast<std::remove_reference_t<decltype( f )>>( GetProcAddress( vdfs, name ) ); };
        FInitAll init;
        get( init, "vdf_initall" );
        get( vdfOpen, "vdf_fopen" );
        get( vdfClose, "vdf_fclose" );
        get( vdfSize, "vdf_ffilesize" );
        get( vdfTell, "vdf_ftell" );
        get( vdfRead, "vdf_fread" );
        get( vdfSeek, "vdf_fseek" );
        char config[MAX_PATH] = "vdfs.cfg";
        long volumes = 0;
        init( 0, config, &volumes );

        std::ifstream list( "files.txt" );
        for ( std::string name; std::getline( list, name ); ) {
            const long h = vdfOpen( name.c_str(), 0 );
            if ( h < 0 ) continue;
            std::string data( vdfSize( h ), '\0' );
            if ( vdfRead( h, data.data(), static_cast<long>( data.size() ) ) == static_cast<long>( data.size() ) ) {
                g_names.push_back( name );
                g_contents.push_back( std::move( data ) );
            }
            vdfClose( h );
        }
        printf( "%zu files\n", g_names.size() );
        return g_names.size() >= 64;
    }

    bool InstallFix() {
        // Its byte patches of the game's exe find no game code here and are skipped
        const Gdx::FixResult result = Gdx::Fixes::VdfReadAhead.Install( Gdx::GameG2_26 );
        if ( !result.Applied ) printf( "VdfReadAhead skipped: %s\n", result.Reason.c_str() );
        return result.Applied;
    }

    std::vector<long> RandomCalls() {
        uint32_t state = 12345;
        auto next = [&] { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; };
        static constexpr long kSizes[] = { 0, 1, 2, 4, 17, 700, 16383, 16384, 32768, 32769, 65536, 450000 };
        std::vector<unsigned char> buffer( 500000 );
        std::vector<long> results;
        for ( int file = 0; file < 4000; ++file ) {
            const long h = vdfOpen( g_names[next() % g_names.size()].c_str(), 0 );
            const long size = vdfSize( h );
            results.push_back( size );
            const long oddSeeks[] = { 0, size - 1, size, size + 1, size + 100000, -1, -5000, LONG_MIN };
            for ( int call = 0; call < 60; ++call ) {
                switch ( next() % 8 ) {
                case 0: results.push_back( vdfSeek( h, static_cast<long>( next() % ( size + 1 ) ) ) ); break;
                case 1: results.push_back( vdfSeek( h, oddSeeks[next() % std::size( oddSeeks )] ) ); break;
                case 2: results.push_back( vdfTell( h ) ); break;
                default:
                    const long got = vdfRead( h, buffer.data(), kSizes[next() % std::size( kSizes )] );
                    uint32_t hash = 2166136261u;
                    for ( long i = 0; i < got; ++i ) hash = ( hash ^ buffer[i] ) * 16777619u;
                    results.push_back( got );
                    results.push_back( static_cast<long>( hash ) );
                }
            }
            vdfClose( h );
        }
        return results;
    }

    int Diff() {
        const std::vector<long> plain = RandomCalls();
        if ( !InstallFix() ) return 2;
        const std::vector<long> fixed = RandomCalls();
        size_t differ = 0;
        for ( size_t i = 0; i < std::min( plain.size(), fixed.size() ); ++i ) {
            if ( plain[i] == fixed[i] ) continue;
            if ( differ++ == 0 ) printf( "first difference at %zu: %ld instead of %ld\n", i, fixed[i], plain[i] );
        }
        printf( "%zu results, %zu differ\n", plain.size(), differ );
        return differ || plain.size() != fixed.size() ? 1 : 0;
    }

    int Threads( bool lockAll, bool sameFiles, int threads, int seconds, long chunk ) {
        std::atomic<long long> opens{ 0 }, failed{ 0 }, wrong{ 0 };
        std::atomic<bool> stop{ false };
        auto locked = [&]( auto&& call ) {
            std::unique_lock lock( g_globalLock, std::defer_lock );
            if ( lockAll ) lock.lock();
            return call();
        };
        std::vector<std::thread> pool;
        for ( int t = 0; t < threads; ++t ) pool.emplace_back( [&, t] {
            std::vector<char> buffer;
            for ( size_t i = t; !stop; i = sameFiles ? ( i + 1 ) % 8 : i + threads < g_names.size() ? i + threads : t ) {
                const std::string& data = g_contents[i];
                const long h = locked( [&] { return vdfOpen( g_names[i].c_str(), 0 ); } );
                ++opens;
                if ( h < 0 ) { ++failed; continue; }
                if ( chunk > 0 ) {
                    buffer.assign( data.size(), 0 );
                    size_t at = 0;
                    while ( at < data.size() ) {
                        const long size = static_cast<long>( std::min<size_t>( chunk, data.size() - at ) );
                        const long got = locked( [&] { return vdfRead( h, buffer.data() + at, size ); } );
                        if ( got <= 0 ) break;
                        at += got;
                    }
                    if ( at != data.size() || memcmp( buffer.data(), data.data(), at ) != 0 ) ++wrong;
                }
                locked( [&] { return vdfClose( h ); } );
            }
        } );
        Sleep( seconds * 1000 );
        stop = true;
        for ( std::thread& t : pool ) t.join();
        const bool heapOk = HeapValidate( GetProcessHeap(), 0, nullptr );
        printf( "%lld files, %lld not opened, %lld wrong, heap %s\n", opens.load(), failed.load(), wrong.load(), heapOk ? "ok" : "CORRUPT" );
        return failed || wrong || !heapOk ? 1 : 0;
    }
}

int main( int argc, char** argv ) {
    SetErrorMode( SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX );
    const std::string mode = argc > 1 ? argv[1] : "";
    if ( mode != "diff" && argc < 6 ) { printf( "see run.py\n" ); return 2; }
    if ( !LoadVdfs() ) Quit( 2 );
    SetUnhandledExceptionFilter( &OnCrash );
    if ( mode == "diff" ) Quit( Diff() );
    if ( mode == "fix" && !InstallFix() ) Quit( 2 );
    Quit( Threads( mode == "lock", argv[2] == std::string( "same" ), atoi( argv[3] ), atoi( argv[4] ), atol( argv[5] ) ) );
}
