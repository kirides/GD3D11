/*  -GDXFIXESAUDIT: proves that GDX_Fixes and other modules (GD3D11's ddraw.dll, Union.patch, other plugins) don't
    write the same bytes of the game exe. Every byte we write is remembered with its value; 20 s after start a
    thread checks that each still holds it, then diffs the exe's read-only sections in memory against the file on
    disk and writes every changed range, ours or not, to System\GDX_Fixes_audit.txt.  */
#include "GdxCore.h"

#include <mutex>

namespace Gdx {
    namespace {
        struct Range { uintptr_t Address; std::vector<uint8_t> Bytes; bool Hook; };
        std::mutex g_lock;
        std::vector<Range> g_ours;

        bool Ours( uintptr_t a ) {
            for ( const Range& r : g_ours )
                if ( a >= r.Address && a < r.Address + r.Bytes.size() ) return true;
            return false;
        }

        std::string ModuleOf( uintptr_t address ) {
            HMODULE module = nullptr;
            if ( !GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      reinterpret_cast<LPCSTR>( address ), &module ) ) return "?";
            char path[MAX_PATH] = {};
            GetModuleFileNameA( module, path, MAX_PATH );
            const char* name = strrchr( path, '\\' );
            return name ? name + 1 : path;
        }

        /** Where a JMP/CALL rel32 at a changed range goes, for the report. */
        std::string Describe( uintptr_t address, size_t size ) {
            const auto* code = reinterpret_cast<const uint8_t*>( address );
            if ( size >= 5 && ( code[0] == 0xE9 || code[0] == 0xE8 ) ) {
                const uintptr_t to = address + 5 + *reinterpret_cast<const int32_t*>( code + 1 );
                return std::format( "{} 0x{:08X} ({})", code[0] == 0xE9 ? "jmp" : "call", to, ModuleOf( to ) );
            }
            return {};
        }

        void Run() {
            Sleep( 20000 );
            std::scoped_lock lock( g_lock );
            int overwritten = 0;
            for ( const Range& r : g_ours ) {
                if ( memcmp( reinterpret_cast<const void*>( r.Address ), r.Bytes.data(), r.Bytes.size() ) == 0 ) continue;
                const auto* live = reinterpret_cast<const uint8_t*>( r.Address );
                if ( r.Hook && live[0] == 0xE9 ) {   // a later hook on the same function: Detours chains it onto ours
                    Inf( "Audit: our hook at 0x{:08X} is chained by a later hook ({})", r.Address, Describe( r.Address, 5 ) );
                    continue;
                }
                ++overwritten;
                Err( "Audit: our bytes at 0x{:08X} ({} B) were overwritten by another module ({})", r.Address, r.Bytes.size(), Describe( r.Address, 5 ) );
            }

            const auto base = reinterpret_cast<uintptr_t>( GetModuleHandleA( nullptr ) );
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>( base + reinterpret_cast<const IMAGE_DOS_HEADER*>( base )->e_lfanew );
            const auto& iat = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT];
            char exe[MAX_PATH] = {};
            GetModuleFileNameA( nullptr, exe, MAX_PATH );
            HANDLE file = CreateFileA( exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr );
            if ( file == INVALID_HANDLE_VALUE ) { Wrn( "Audit: cannot read {}", exe ); return; }

            std::string report;
            int ranges = 0, ourRanges = 0, foreign = 0, collisions = 0;
            const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION( nt );
            for ( WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++s ) {
                if ( s->Characteristics & IMAGE_SCN_MEM_WRITE ) continue;   // .data changes at run time anyway
                const size_t size = std::min<size_t>( s->SizeOfRawData, s->Misc.VirtualSize );
                std::vector<uint8_t> disk( size );
                LARGE_INTEGER offset; offset.QuadPart = s->PointerToRawData;
                DWORD read = 0;
                if ( !SetFilePointerEx( file, offset, nullptr, FILE_BEGIN ) || !ReadFile( file, disk.data(), static_cast<DWORD>( size ), &read, nullptr ) ) continue;
                const auto* mem = reinterpret_cast<const uint8_t*>( base + s->VirtualAddress );
                for ( size_t k = 0; k < read; ) {
                    if ( mem[k] == disk[k] ) { ++k; continue; }
                    size_t end = k + 1, gap = 0;
                    while ( end < read && gap < 8 ) { gap = mem[end] == disk[end] ? gap + 1 : 0; ++end; }
                    end -= gap;
                    const uintptr_t a = base + s->VirtualAddress + k;
                    const uintptr_t rva = s->VirtualAddress + k;
                    k = end;
                    if ( rva >= iat.VirtualAddress && rva < iat.VirtualAddress + iat.Size ) continue;   // import table
                    size_t mine = 0;
                    for ( uintptr_t b = a; b < base + s->VirtualAddress + end; ++b ) mine += Ours( b );
                    const size_t len = base + s->VirtualAddress + end - a;
                    bool chained = false;
                    for ( const Range& r : g_ours )
                        chained |= r.Hook && a <= r.Address && r.Address < a + len && *reinterpret_cast<const uint8_t*>( r.Address ) == 0xE9
                                    && memcmp( reinterpret_cast<const void*>( r.Address ), r.Bytes.data(), r.Bytes.size() ) != 0;
                    if ( chained ) mine = 0;
                    const char* owner = chained ? "chained" : mine == len ? "GDX_Fixes" : mine ? "COLLISION" : "other";
                    ++ranges;
                    if ( chained ) ++ourRanges; else if ( mine == len ) ++ourRanges; else if ( mine ) ++collisions; else ++foreign;
                    report += std::format( "0x{:08X} {:5} {:9} {}\r\n", a, len, owner, Describe( a, len ) );
                    if ( mine && mine != len ) Err( "Audit: 0x{:08X} ({} B) holds bytes of ours and of another module", a, len );
                }
            }
            CloseHandle( file );
            const std::string path = ConfigPath().substr( 0, ConfigPath().size() - 4 ) + "_audit.txt";
            HANDLE out = CreateFileA( path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr );
            if ( out != INVALID_HANDLE_VALUE ) {
                DWORD written;
                WriteFile( out, report.data(), static_cast<DWORD>( report.size() ), &written, nullptr );
                CloseHandle( out );
            }
            Inf( "Audit: {} changed ranges in the exe: {} ours, {} by other modules, {} shared (collisions); {} of our ranges overwritten. List: {}",
                ranges, ourRanges, foreign, collisions, overwritten, path );
        }
    }

    bool AuditEnabled() {
        static const bool on = CommandLineHas( "-GDXFIXESAUDIT" );
        return on;
    }

    void AuditRecord( uintptr_t address, size_t size, bool hook ) {
        if ( !AuditEnabled() ) return;
        std::scoped_lock lock( g_lock );
        const auto* p = reinterpret_cast<const uint8_t*>( address );
        g_ours.push_back( { address, std::vector<uint8_t>( p, p + size ), hook } );
    }

    void AuditStart() {
        if ( !AuditEnabled() ) return;
        Inf( "Audit: -GDXFIXESAUDIT, checking patch sites in 20 s" );
        if ( HANDLE t = CreateThread( nullptr, 0, []( void* ) -> DWORD { Run(); return 0; }, nullptr, 0, nullptr ) ) CloseHandle( t );
    }
}
