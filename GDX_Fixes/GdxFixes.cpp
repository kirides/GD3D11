#include "GdxCore.h"
#include "GdxFixes.h"
#include "Fixes.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <span>

namespace {
    using namespace Gdx;

    // Order = ini and log order. Each fix lives in Fixes\<Id>.cpp.
    const FixDef* const kFixes[] = {
        &Fixes::ResourceCacheLock,
        &Fixes::PurgeCachesProgress,
        &Fixes::SaveWriteBuffer,
        &Fixes::VdfReadAhead,
        &Fixes::OctreeBuild,
        &Fixes::NpcCleanUpModel,
        &Fixes::ZSpyBroadcast,
        &Fixes::LowFpsNaNCheck,
        &Fixes::IntegerOverflowCrash,
        &Fixes::TextureCacheState,
        &Fixes::FreelookSettings,
        &Fixes::VdfsLaaMessage,
        &Fixes::ProgressThrottle,
        &Fixes::EnterWorldWait,
        &Fixes::RemoveVobFromLeafs,
        &Fixes::RayPolyIntersectionSSE,
        &Fixes::ReleaseVobLightRefsOnce,
    };

    bool g_active[std::size( kFixes )] = {};
    std::once_flag g_initOnce;
    std::atomic<int> g_activeCount{ 0 };

    /** Writes [Fixes] with every fix's default and a comment line per fix when the ini is missing. */
    void WriteDefaultIni( const std::string& path ) {
        FILE* f = nullptr;
        if ( fopen_s( &f, path.c_str(), "wb" ) != 0 || !f ) return;
        fputs( "; GDX_Fixes.dll: 1 = on, 0 = off. Restart the game after a change.\r\n[Fixes]\r\n", f );
        for ( const FixDef* fix : kFixes ) {
            if ( !fix ) continue;
            fprintf( f, "; %s\r\n%s=%d\r\n", fix->Description, fix->Id, fix->DefaultOn ? 1 : 0 );
        }
        fclose( f );
    }

    /** -1 if the key is missing, else its value. */
    int ReadIni( const std::string& path, const char* id ) {
        char value[16] = {};
        GetPrivateProfileStringA( "Fixes", id, "", value, sizeof( value ), path.c_str() );
        if ( !value[0] ) return -1;
        return atoi( value ) != 0 ? 1 : 0;
    }

    void InitOnce() {
        Write( Level::Info, GdxFixes_Version() );
        FILETIME created, exited, kernel, user, now;
        GetProcessTimes( GetCurrentProcess(), &created, &exited, &kernel, &user );
        GetSystemTimeAsFileTime( &now );
        const auto ticks = []( const FILETIME& f ) { return ( uint64_t( f.dwHighDateTime ) << 32 ) | f.dwLowDateTime; };
        Inf( "Loaded {} ms after process start", ( ticks( now ) - ticks( created ) ) / 10000 );   // patches must land before the game runs that code
        const Game game = CurrentGame();
        if ( game == GameUnknown ) {
            Wrn( "Unknown game executable, no fixes applied." );
            return;
        }
        Inf( "Game: {}", GameName( game ) );

        const std::string ini = ConfigPath();
        if ( GetFileAttributesA( ini.c_str() ) == INVALID_FILE_ATTRIBUTES ) {
            WriteDefaultIni( ini );
            Inf( "Wrote {} with the default settings", ini );
        }

        for ( size_t i = 0; i < std::size( kFixes ); ++i ) {
            if ( !kFixes[i] ) continue;
            const FixDef& fix = *kFixes[i];
            if ( !( fix.Games & game ) ) continue;   // nothing to do on this game: not listed
            int enabled = ReadIni( ini, fix.Id );
            if ( enabled < 0 ) {   // a fix newer than the ini: add its default
                enabled = fix.DefaultOn ? 1 : 0;
                WritePrivateProfileStringA( "Fixes", fix.Id, enabled ? "1" : "0", ini.c_str() );
            }
            if ( !enabled ) {
                Inf( "{}: disabled by GDX_Fixes.ini", fix.Id );
                continue;
            }
            if ( fix.OptOutFlag && CommandLineHas( fix.OptOutFlag ) ) {
                Inf( "{}: disabled by {}", fix.Id, fix.OptOutFlag );
                continue;
            }
            const FixResult result = fix.Install( game );
            if ( result.Applied ) {
                g_active[i] = true;
                ++g_activeCount;
                Inf( "{}: applied ({})", fix.Id, fix.Description );
            } else {
                Wrn( "{}: skipped, {}", fix.Id, result.Reason );
            }
        }
        Inf( "{} fixes active", g_activeCount.load() );
    }
}

extern "C" {
    GDX_FIXES_API int __cdecl GdxFixes_Init( void ) {
        std::call_once( g_initOnce, InitOnce );
        return g_activeCount.load();
    }

    GDX_FIXES_API int __cdecl GdxFixes_IsActive( const char* id ) {
        if ( !id ) return 0;
        for ( size_t i = 0; i < std::size( kFixes ); ++i )
            if ( kFixes[i] && _stricmp( kFixes[i]->Id, id ) == 0 ) return g_active[i] ? 1 : 0;
        return 0;
    }

    GDX_FIXES_API void __cdecl GdxFixes_SetLogCallback( GdxFixesLogCallback callback ) {
        SetLogCallback( callback );
    }

    GDX_FIXES_API const char* __cdecl GdxFixes_Version( void ) {
        return "GDX_Fixes 0.1 (" __DATE__ ")";
    }
}

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, LPVOID ) {
    if ( reason == DLL_PROCESS_ATTACH ) {
        DisableThreadLibraryCalls( instance );
        GdxFixes_Init();   // Detours transactions and file IO only: fine under the loader lock
    }
    return TRUE;
}
