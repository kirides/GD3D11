#include "GdxCore.h"
#include "GdxFixes.h"
#include "../D3D11Engine/Detours/detours.h"

#include <cstring>
#include <intrin.h>
#include <mutex>
#include <vector>

namespace Gdx {
    namespace {
        std::mutex g_logMutex;
        HANDLE g_logFile = INVALID_HANDLE_VALUE;
        bool g_logOpened = false;
        GdxFixesLogCallback g_callback = nullptr;
        std::vector<std::pair<int, std::string>> g_backlog;   // replayed to a callback set later
        constexpr size_t kMaxBacklog = 512;

        std::string ExeDirectory() {
            char path[MAX_PATH] = {};
            const DWORD n = GetModuleFileNameA( nullptr, path, MAX_PATH );
            std::string dir( path, n );
            const size_t slash = dir.find_last_of( "\\/" );
            return slash == std::string::npos ? std::string() : dir.substr( 0, slash + 1 );
        }

        void OpenLogFile() {
            g_logOpened = true;
            const std::string path = ExeDirectory() + "GDX_Fixes.log";
            g_logFile = CreateFileA( path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
        }
    }

    void Write( Level level, std::string_view message ) {
        static constexpr const char* kTags[] = { "DBG", "INF", "WRN", "ERR" };
        std::scoped_lock lock( g_logMutex );
        if ( !g_logOpened ) OpenLogFile();
        if ( g_logFile != INVALID_HANDLE_VALUE ) {
            SYSTEMTIME t;
            GetLocalTime( &t );
            const std::string line = std::format( "{:02}:{:02}:{:02}.{:03} [{}] {}\r\n", t.wHour, t.wMinute, t.wSecond,
                t.wMilliseconds, kTags[static_cast<int>( level )], message );
            DWORD written = 0;
            WriteFile( g_logFile, line.data(), static_cast<DWORD>( line.size() ), &written, nullptr );
        }
        if ( g_callback ) {
            g_callback( static_cast<int>( level ), std::string( message ).c_str() );
        } else if ( g_backlog.size() < kMaxBacklog ) {
            g_backlog.emplace_back( static_cast<int>( level ), std::string( message ) );
        }
    }

    void SetLogCallback( void( __cdecl* callback )( int, const char* ) ) {
        std::scoped_lock lock( g_logMutex );
        g_callback = callback;
        if ( !callback ) return;
        for ( const auto& [level, text] : g_backlog ) callback( level, text.c_str() );
        g_backlog.clear();
        g_backlog.shrink_to_fit();
    }

    std::string ConfigPath() { return ExeDirectory() + "GDX_Fixes.ini"; }

    bool CommandLineHas( const char* flag ) {
        static const std::string s_upper = [] {
            std::string s = GetCommandLineA();
            for ( char& c : s ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
            return s;
        }();
        std::string upper = flag;
        for ( char& c : upper ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
        return s_upper.find( upper ) != std::string::npos;
    }

    Game CurrentGame() {
        const auto* base = reinterpret_cast<const uint8_t*>( GetModuleHandleA( nullptr ) );
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>( base );
        if ( dos->e_magic != IMAGE_DOS_SIGNATURE ) return GameUnknown;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>( base + dos->e_lfanew );
        if ( nt->Signature != IMAGE_NT_SIGNATURE ) return GameUnknown;
        // Link time + image size: unchanged by the 4 GB patch, which rewrites the header checksum
        const DWORD stamp = nt->FileHeader.TimeDateStamp, size = nt->OptionalHeader.SizeOfImage;
        if ( stamp == 0x3F966D87 && size == 0x752000 ) return GameG2_26;
        if ( stamp == 0x3CCE9C48 && size == 0x66F000 ) return GameG1_108k;
        return GameUnknown;
    }

    const char* GameName( Game game ) {
        switch ( game ) {
        case GameG2_26: return "Gothic 2 NotR 2.6 (fix)";
        case GameG1_108k: return "Gothic 1 1.08k";
        default: return "unknown";
        }
    }

    namespace Cpu {
        namespace {
            struct Features { bool Sse41 = false, Avx2 = false, Fma = false; };
            const Features& Get() {
                static const Features f = [] {
                    Features r;
                    int i[4];
                    __cpuid( i, 0 );
                    const int maxLeaf = i[0];
                    __cpuid( i, 1 );
                    r.Sse41 = ( i[2] & ( 1 << 19 ) ) != 0;
                    const bool avx = ( i[2] & ( 1 << 27 ) ) && ( i[2] & ( 1 << 28 ) ) && ( _xgetbv( 0 ) & 6 ) == 6;   // OSXSAVE, AVX, XCR0
                    const bool fma = ( i[2] & ( 1 << 12 ) ) != 0;
                    if ( avx && maxLeaf >= 7 ) {
                        __cpuidex( i, 7, 0 );
                        r.Avx2 = ( i[1] & ( 1 << 5 ) ) != 0;
                        r.Fma = r.Avx2 && fma;
                    }
                    return r;
                }();
                return f;
            }
        }
        bool Sse41() { return Get().Sse41; }
        bool Avx2() { return Get().Avx2; }
        bool Fma() { return Get().Fma; }
    }

    bool UnderUnion() {
        const HMODULE shw32 = GetModuleHandleA( "shw32.dll" );
        return shw32 && GetProcAddress( shw32, "InitPatch" );
    }

    bool BytesAre( uintptr_t address, std::string_view bytes ) {
        return memcmp( reinterpret_cast<const void*>( address ), bytes.data(), bytes.size() ) == 0;
    }

    void WriteBytes( uintptr_t address, const void* data, size_t size ) {
        DWORD protect;
        if ( !VirtualProtect( reinterpret_cast<void*>( address ), size, PAGE_EXECUTE_READWRITE, &protect ) ) return;
        memcpy( reinterpret_cast<void*>( address ), data, size );
        VirtualProtect( reinterpret_cast<void*>( address ), size, protect, &protect );
        FlushInstructionCache( GetCurrentProcess(), reinterpret_cast<void*>( address ), size );
        AuditRecord( address, size );
    }

    FixResult CheckCode( std::span<const Code> code ) {
        for ( const Code& c : code )
            if ( !BytesAre( c.Address, c.Bytes ) )
                return FixResult::Skip( std::format( "code at 0x{:08X} is not the original (another patch?)", c.Address ) );
        return FixResult::Ok();
    }

    FixResult ApplyBytePatches( std::span<const BytePatch> patches ) {
        for ( const BytePatch& p : patches ) {
            if ( p.Expected.size() != p.Replacement.size() )
                return FixResult::Skip( std::format( "internal: patch at 0x{:08X} has mismatched sizes", p.Address ) );
            if ( BytesAre( p.Address, p.Replacement ) ) {   // ours already, or the same patch by another module
                Inf( "0x{:08X} ({} B) already holds this patch, left as is", p.Address, p.Replacement.size() );
                continue;
            }
            if ( !BytesAre( p.Address, p.Expected ) )
                return FixResult::Skip( std::format( "code at 0x{:08X} is not the original (another patch?)", p.Address ) );
        }
        for ( const BytePatch& p : patches ) WriteBytes( p.Address, p.Replacement.data(), p.Replacement.size() );
        return FixResult::Ok();
    }

    bool CallTargetIs( uintptr_t site, uintptr_t target ) {
        return *reinterpret_cast<const uint8_t*>( site ) == 0xE8
            && site + 5 + *reinterpret_cast<const int32_t*>( site + 1 ) == target;
    }

    void WriteCall( uintptr_t site, const void* function ) {
        uint8_t call[5] = { 0xE8 };
        const int32_t rel = static_cast<int32_t>( reinterpret_cast<uintptr_t>( function ) - site - 5 );
        memcpy( call + 1, &rel, 4 );
        WriteBytes( site, call, sizeof( call ) );
    }

    void WriteJump( uintptr_t site, const void* target, size_t size ) {
        uint8_t code[16];
        if ( size < 5 || size > sizeof( code ) ) return;
        memset( code, 0x90, size );
        code[0] = 0xE9;
        const int32_t rel = static_cast<int32_t>( reinterpret_cast<uintptr_t>( target ) - site - 5 );
        memcpy( code + 1, &rel, 4 );
        WriteBytes( site, code, size );
    }

    HookTransaction::HookTransaction( const char* fix ) : m_fix( fix ) {
        m_error = DetourTransactionBegin();
        m_open = m_error == NO_ERROR;
        if ( m_open ) DetourUpdateThread( GetCurrentThread() );
    }

    HookTransaction::~HookTransaction() {
        if ( m_open ) DetourTransactionAbort();
    }

    void HookTransaction::Attach( void** original, void* detour, std::string_view prologue ) {
        if ( m_error != NO_ERROR || !m_mismatch.empty() ) return;
        const auto address = reinterpret_cast<uintptr_t>( *original );
        if ( prologue.empty() || !BytesAre( address, prologue ) ) {
            const auto* code = reinterpret_cast<const uint8_t*>( address );
            if ( code[0] == 0xE9 || code[0] == 0xEB || ( code[0] == 0xFF && code[1] == 0x25 ) ) {
                Wrn( "{}: 0x{:08X} already starts with a jump (another hook), chaining onto it", m_fix, address );
            } else if ( !prologue.empty() ) {
                m_mismatch = std::format( "code at 0x{:08X} is not the original (another patch?)", address );
                return;
            }
        }
        m_targets.push_back( address );
        m_error = DetourAttach( original, detour );
    }

    FixResult HookTransaction::Commit() {
        if ( !m_open ) return FixResult::Skip( std::format( "Detours transaction failed to start ({})", m_error ) );
        if ( !m_mismatch.empty() ) return FixResult::Skip( m_mismatch );
        if ( m_error != NO_ERROR ) return FixResult::Skip( std::format( "Detours attach failed ({})", m_error ) );
        m_open = false;
        const LONG error = DetourTransactionCommit();
        if ( error != NO_ERROR ) return FixResult::Skip( std::format( "Detours commit failed ({})", error ) );
        for ( uintptr_t target : m_targets ) {   // the JMP Detours wrote, plus the INT3 filler of a split instruction
            size_t size = 5;
            while ( size < 16 && *reinterpret_cast<const uint8_t*>( target + size ) == 0xCC ) ++size;
            AuditRecord( target, size, true );
        }
        return FixResult::Ok();
    }
}
