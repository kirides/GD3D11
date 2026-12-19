#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Gdx {
    using namespace std::string_view_literals;

    enum class Level { Debug = 0, Info = 1, Warn = 2, Error = 3 };

    void Write( Level level, std::string_view message );

    template<class... Args> void Inf( std::format_string<Args...> fmt, Args&&... args ) { Write( Level::Info, std::format( fmt, std::forward<Args>( args )... ) ); }
    template<class... Args> void Wrn( std::format_string<Args...> fmt, Args&&... args ) { Write( Level::Warn, std::format( fmt, std::forward<Args>( args )... ) ); }
    template<class... Args> void Err( std::format_string<Args...> fmt, Args&&... args ) { Write( Level::Error, std::format( fmt, std::forward<Args>( args )... ) ); }

    void SetLogCallback( void( __cdecl* callback )( int, const char* ) );
    /** System\GDX_Fixes.ini, beside the game exe. */
    std::string ConfigPath();

    /** Case-insensitive search of the process command line, e.g. "-GNOSAVEBUFFER". */
    bool CommandLineHas( const char* flag );

    /** Games with addresses in the fixes, told apart by the exe's link timestamp and image size. */
    enum Game : uint32_t {
        GameUnknown = 0,
        GameG2_26 = 1u << 0,     // Gothic2.exe 2.6 (fix), with or without the 4 GB patch
        GameG1_108k = 1u << 1,   // GothicMod.exe 1.08k (unpacked), with or without the 4 GB patch
        GameAny = GameG2_26 | GameG1_108k,
    };
    Game CurrentGame();
    const char* GameName( Game game );
    /** CPU features, checked once (cpuid plus OS YMM support for the AVX ones). SSE2 is the baseline. */
    namespace Cpu {
        bool Sse41();
        bool Avx2();
        bool Fma();   // FMA3 together with AVX2
    }
    /** Runs with shw32.dll (Union / SystemPack) in the process. */
    bool UnderUnion();

    /** What a fix's Install returns: applied, or skipped with a reason for the log. */
    struct FixResult {
        bool Applied = false;
        std::string Reason;
        static FixResult Ok() { return { true, {} }; }
        static FixResult Skip( std::string reason ) { return { false, std::move( reason ) }; }
    };

    /** One fix: its ini id, the games it has addresses for, and how to install it on one of them. */
    struct FixDef {
        const char* Id;
        const char* Description;
        bool DefaultOn;
        uint32_t Games;
        FixResult( *Install )( Game game );
        const char* OptOutFlag;   // command-line switch that also turns it off, or nullptr
        bool HasFast = false;     // ini value 2/fast selects an approximating variant
    };

    /** Ini level of the fix being installed: 1 = on, 2 = fast (only for fixes with HasFast). */
    int FixLevel();

    /** Bytes the unpatched exe has at an address (a byte patch's original, a hook's prologue, a call site). */
    struct Code {
        uintptr_t Address;
        std::string_view Bytes;
    };

    /** One byte patch: what the unpatched exe has there, and what we write. */
    struct BytePatch {
        uintptr_t Address;
        std::string_view Expected;
        std::string_view Replacement;
    };

    /** The G2 or the G1 table of a fix. */
    template<class T, size_t N2, size_t N1>
    std::span<const T> PerGame( Game game, const T( &g2 )[N2], const T( &g1 )[N1] ) {
        return game == GameG2_26 ? std::span<const T>( g2 ) : std::span<const T>( g1 );
    }

    bool BytesAre( uintptr_t address, std::string_view bytes );
    void WriteBytes( uintptr_t address, const void* data, size_t size );
    /** Skip result naming the first address whose code is not the expected one, or Ok. */
    FixResult CheckCode( std::span<const Code> code );
    /** Writes all patches if every one finds its original (or our) bytes, else none. */
    FixResult ApplyBytePatches( std::span<const BytePatch> patches );

    /** True if site holds a CALL rel32 to target. */
    bool CallTargetIs( uintptr_t site, uintptr_t target );
    void WriteCall( uintptr_t site, const void* function );
    /** JMP rel32 at site, the rest of size filled with NOPs. */
    void WriteJump( uintptr_t site, const void* target, size_t size );

    /** -GDXFIXESAUDIT: remembers every byte we write, then (20 s after start) checks that each still holds our
        bytes and diffs the loaded exe against the file on disk, listing every range another module changed. */
    void AuditRecord( uintptr_t address, size_t size, bool hook = false );
    void AuditStart();
    void ProfilerStart();
    bool AuditEnabled();

    /** One Detours transaction per fix: a failed attach aborts only that fix. */
    class HookTransaction {
    public:
        explicit HookTransaction( const char* fix );
        ~HookTransaction();
        /** prologue: the target's original first bytes. A jump there (another hook) is chained onto with a
            warning; any other difference skips the fix. Empty: only the jump check (exports of a DLL). */
        void Attach( void** original, void* detour, std::string_view prologue );
        FixResult Commit();
    private:
        const char* m_fix;
        LONG m_error = 0;
        bool m_open = false;
        std::string m_mismatch;
        std::vector<uintptr_t> m_targets;
    };
}
