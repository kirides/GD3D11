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
        &Fixes::ArchiveNameLookup,
        &Fixes::SaveObjectLookup,
        &Fixes::VdfReadAhead,
        &Fixes::OctreeBuild,
        &Fixes::NpcCleanUpModel,
        &Fixes::HeroFloorReset,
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
        &Fixes::FloorCeilSSE,
        &Fixes::UnpackQuatSSE,
        &Fixes::WaypointLookup,
        &Fixes::VobNameLookup,
        &Fixes::RayCacheRemove,
        &Fixes::AniNameLookup,
        &Fixes::VarReferenceReset,
    };

    bool g_active[std::size( kFixes )] = {};
    std::once_flag g_initOnce;
    std::atomic<int> g_activeCount{ 0 };

    std::string IniComment( const FixDef& fix ) {
        return std::string( "; " ) + fix.Description + ( fix.HasFast ? " (0, 1, 2/fast)\r\n" : " (0, 1)\r\n" );
    }

    /** Writes [Fixes] with every fix's default and a comment line per fix when the ini is missing. */
    void WriteDefaultIni( const std::string& path ) {
        FILE* f = nullptr;
        if ( fopen_s( &f, path.c_str(), "wb" ) != 0 || !f ) return;
        fputs( "; GDX_Fixes.dll: 0/off/false, 1/on/true, 2/fast (approximating variant, where offered). Restart the game "
               "after a change.\r\n[Fixes]\r\n", f );
        for ( const FixDef* fix : kFixes ) {
            if ( !fix ) continue;
            fprintf( f, "%s%s=%d\r\n", IniComment( *fix ).c_str(), fix->Id, fix->DefaultOn ? 1 : 0 );
        }
        fclose( f );
    }

    /** Adds a fix that is newer than the ini, with its default and the same comment line a new ini gets. */
    void AddToIni( const std::string& path, const FixDef& fix ) {
        const std::string entry = std::string( fix.Id ) + ( fix.DefaultOn ? "=1" : "=0" );
        if ( !WritePrivateProfileStringA( "Fixes", fix.Id, fix.DefaultOn ? "1" : "0", path.c_str() ) ) return;

        // The profile API can't write comments, so put it in front of the line it just wrote.
        FILE* f = nullptr;
        if ( fopen_s( &f, path.c_str(), "rb" ) != 0 || !f ) return;
        std::string text;
        char chunk[4096];
        while ( const size_t n = fread( chunk, 1, sizeof( chunk ), f ) ) text.append( chunk, n );
        const bool readAll = !ferror( f );
        fclose( f );
        const size_t line = text.find( "\n" + entry );
        if ( !readAll || line == std::string::npos ) return;
        text.insert( line + 1, IniComment( fix ) );
        if ( fopen_s( &f, path.c_str(), "wb" ) != 0 || !f ) return;
        fwrite( text.data(), 1, text.size(), f );
        fclose( f );
    }

    int g_level = 1;

    /** -1 if the key is missing, else 0 (0/off/false), 1 (1/on/true) or 2 (2/fast); -2 if unreadable. */
    int ReadIni( const std::string& path, const char* id ) {
        char value[16] = {};
        GetPrivateProfileStringA( "Fixes", id, "", value, sizeof( value ), path.c_str() );
        if ( !value[0] ) return -1;
        for ( const auto& [text, level] : { std::pair{ "0", 0 }, { "off", 0 }, { "false", 0 }, { "1", 1 }, { "on", 1 },
                                            { "true", 1 }, { "2", 2 }, { "fast", 2 } } )
            if ( _stricmp( value, text ) == 0 ) return level;
        return -2;
    }

    /** -GDXFIXESPATCHTEST (testing only): writes, before anyone patches, one of GD3D11's patches as GD3D11 would
        (it must log "already patched"), one with a different but equivalent byte (it must skip and log a
        collision) and one of our own (our install must log "already holds this patch"). */
    void PrePatchForTest( Game game ) {
        const bool g2 = game == GameG2_26;
        const uintptr_t same = g2 ? 0x005C6E30 : 0x005A4FE0, other = g2 ? 0x00571256 : 0x0055848A, ours = g2 ? 0x006265AE : 0x005F7F7C;
        const std::string_view sameBytes = g2 ? "\xC3\x90\x90\x90\x90\x90"sv : "\xC3\x90\x90"sv;
        const std::string_view otherBytes = g2 ? "\xE9\xC6\x02\x00\x00\xCC"sv : "\xE9\xE2\x01\x00\x00\xCC"sv;
        WriteBytes( same, sameBytes.data(), sameBytes.size() );
        WriteBytes( other, otherBytes.data(), otherBytes.size() );
        WriteBytes( ours, "\x1F", 1 );
        Wrn( "-GDXFIXESPATCHTEST: pre-patched 0x{:08X} (as GD3D11 does), 0x{:08X} (differently) and 0x{:08X} (ours)", same, other, ours );
    }

    void InitOnce() {
        // A second copy of the DLL from another folder (ddraw.dll's and a plugin loader's) must not patch again
        char name[64];
        sprintf_s( name, "Local\\GDX_Fixes.%lu", GetCurrentProcessId() );
        if ( CreateMutexA( nullptr, FALSE, name ) && GetLastError() == ERROR_ALREADY_EXISTS ) {
            OutputDebugStringA( "GDX_Fixes: another copy is already active in this process, this one does nothing\n" );
            return;
        }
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

        if ( CommandLineHas( "-GDXFIXESPATCHTEST" ) ) PrePatchForTest( game );

        for ( size_t i = 0; i < std::size( kFixes ); ++i ) {
            if ( !kFixes[i] ) continue;
            const FixDef& fix = *kFixes[i];
            if ( !( fix.Games & game ) ) continue;   // nothing to do on this game: not listed
            int enabled = ReadIni( ini, fix.Id );
            if ( enabled == -1 ) {   // a fix newer than the ini: add its default
                enabled = fix.DefaultOn ? 1 : 0;
                AddToIni( ini, fix );
            }
            if ( enabled == -2 ) {
                enabled = fix.DefaultOn ? 1 : 0;
                Wrn( "{}: unknown value in GDX_Fixes.ini (use 0/off/false, 1/on/true or 2/fast), using {}", fix.Id, enabled );
            }
            if ( enabled == 2 && !fix.HasFast ) {
                Inf( "{}: has no fast variant, 2/fast runs it as 1", fix.Id );
                enabled = 1;
            }
            if ( !enabled ) {
                Inf( "{}: disabled by GDX_Fixes.ini", fix.Id );
                continue;
            }
            if ( fix.OptOutFlag && CommandLineHas( fix.OptOutFlag ) ) {
                Inf( "{}: disabled by {}", fix.Id, fix.OptOutFlag );
                continue;
            }
            g_level = enabled;
            const FixResult result = fix.Install( game );
            if ( result.Applied ) {
                g_active[i] = true;
                ++g_activeCount;
                Inf( "{}: applied{} ({})", fix.Id, enabled == 2 ? ", fast" : "", fix.Description );
            } else {
                Wrn( "{}: skipped, {}", fix.Id, result.Reason );
            }
        }
        Inf( "{} fixes active", g_activeCount.load() );
        AuditStart();
        ProfilerStart();
    }
}

namespace Gdx {
    int FixLevel() { return g_level; }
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
