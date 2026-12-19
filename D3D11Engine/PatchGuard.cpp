#include "PatchGuard.h"

#include <mutex>

namespace PatchGuard {
    namespace {
        std::mutex g_lock;
        std::unordered_set<uintptr_t> g_written;   // every exe byte we wrote
        int g_counts[5] = {};

        /** The exe's bytes at address from the file on disk, through its section table. */
        bool OriginalBytes( uintptr_t address, uint8_t* out, size_t size ) {
            const auto base = reinterpret_cast<uintptr_t>( GetModuleHandleW( nullptr ) );
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>( base );
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>( base + dos->e_lfanew );
            const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION( nt );
            // Import table: the loader fills it at start, the file holds only name references
            const auto& iat = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT];
            if ( address >= base + iat.VirtualAddress && address < base + iat.VirtualAddress + iat.Size ) return false;
            for ( WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section ) {
                const uintptr_t start = base + section->VirtualAddress;
                if ( address < start || address + size > start + section->SizeOfRawData ) continue;
                static const std::wstring exe = [] {
                    wchar_t path[MAX_PATH] = {};
                    GetModuleFileNameW( nullptr, path, MAX_PATH );
                    return std::wstring( path );
                }();
                HANDLE file = CreateFileW( exe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr );
                if ( file == INVALID_HANDLE_VALUE ) return false;
                LARGE_INTEGER offset;
                offset.QuadPart = section->PointerToRawData + ( address - start );
                DWORD read = 0;
                const bool ok = SetFilePointerEx( file, offset, nullptr, FILE_BEGIN )
                    && ReadFile( file, out, static_cast<DWORD>( size ), &read, nullptr ) && read == size;
                CloseHandle( file );
                return ok;
            }
            return false;
        }

        std::string ModuleOf( uintptr_t address ) {
            HMODULE module = nullptr;
            wchar_t path[MAX_PATH] = L"?";
            if ( GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     reinterpret_cast<LPCWSTR>( address ), &module ) )
                GetModuleFileNameW( module, path, MAX_PATH );
            return std::filesystem::path( path ).filename().string();
        }

        std::string Hex( const uint8_t* bytes, size_t size ) {
            std::string s;
            for ( size_t i = 0; i < std::min<size_t>( size, 16 ); ++i ) s += std::format( "{:02X}", bytes[i] );
            if ( size > 16 ) s += "..";
            return s;
        }

        void Commit( uintptr_t address, const void* data, size_t size ) {
            DWORD protect;
            if ( !VirtualProtect( reinterpret_cast<void*>( address ), size, PAGE_EXECUTE_READWRITE, &protect ) ) return;
            memcpy( reinterpret_cast<void*>( address ), data, size );
            VirtualProtect( reinterpret_cast<void*>( address ), size, protect, &protect );
            FlushInstructionCache( GetCurrentProcess(), reinterpret_cast<void*>( address ), size );
            for ( size_t i = 0; i < size; ++i ) g_written.insert( address + i );
        }
    }

    Result Write( uintptr_t address, const void* data, size_t size, const char* kind ) {
        std::scoped_lock lock( g_lock );
        const auto* live = reinterpret_cast<const uint8_t*>( address );
        const auto* ours = static_cast<const uint8_t*>( data );
        Result result;
        if ( memcmp( live, ours, size ) == 0 ) {
            bool mine = true;
            for ( size_t i = 0; i < size && mine; ++i ) mine = g_written.contains( address + i );
            if ( !mine ) Logging::Inf( "{} 0x{:08X} ({} B): already patched by another module, left as is", kind, address, size );
            for ( size_t i = 0; i < size; ++i ) g_written.insert( address + i );
            result = Result::AlreadyPatched;
        } else {
            std::vector<uint8_t> original( size );
            if ( !OriginalBytes( address, original.data(), size ) ) {
                Commit( address, data, size );
                result = Result::Unchecked;
            } else {
                bool ok = memcmp( ours, original.data(), size ) == 0;   // restoring the original is always fine
                for ( size_t i = 0; i < size && !ok; ++i ) {
                    if ( live[i] != original[i] && !g_written.contains( address + i ) ) break;
                    if ( i + 1 == size ) ok = true;
                }
                if ( ok ) {
                    Commit( address, data, size );
                    result = Result::Applied;
                } else {
                    std::string owner;
                    if ( size == 4 ) owner = std::format( " (points into {})", ModuleOf( *reinterpret_cast<const uintptr_t*>( live ) ) );
                    else if ( live[0] == 0xE9 || live[0] == 0xE8 )
                        owner = std::format( " (jumps into {})", ModuleOf( address + 5 + *reinterpret_cast<const int32_t*>( live + 1 ) ) );
                    Logging::Wrn( "{} 0x{:08X} ({} B): skipped, another module changed this code{}: live {} original {} ours {}",
                        kind, address, size, owner, Hex( live, size ), Hex( original.data(), size ), Hex( ours, size ) );
                    result = Result::Collision;
                }
            }
        }
        ++g_counts[static_cast<int>( result )];
        return result;
    }

    Result Override( uintptr_t address, const void* data, size_t size, const char* what, const char* why ) {
        std::vector<uint8_t> original( size );
        const auto* live = reinterpret_cast<const uint8_t*>( address );
        const bool foreign = memcmp( live, data, size ) != 0 && OriginalBytes( address, original.data(), size )
                             && memcmp( live, original.data(), size ) != 0;
        if ( !foreign ) return Write( address, data, size, what );
        std::scoped_lock lock( g_lock );
        const std::string owner = size == 4 ? ModuleOf( *reinterpret_cast<const uintptr_t*>( live ) ) : "another module";
        Logging::Wrn( "{} 0x{:08X}: overriding hook from {} ({})", what, address, owner, why );
        Commit( address, data, size );
        ++g_counts[static_cast<int>( Result::Overridden )];
        return Result::Overridden;
    }

    bool CheckHookTarget( const void* target ) {
        const auto* code = static_cast<const uint8_t*>( target );
        uintptr_t dest = 0;
        if ( code[0] == 0xE9 ) dest = reinterpret_cast<uintptr_t>( code ) + 5 + *reinterpret_cast<const int32_t*>( code + 1 );
        else if ( code[0] == 0xFF && code[1] == 0x25 ) dest = **reinterpret_cast<const uintptr_t* const*>( code + 2 );
        if ( !dest ) return true;
        HMODULE owner = nullptr, self = nullptr;
        GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>( dest ), &owner );
        GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>( &CheckHookTarget ), &self );
        wchar_t name[MAX_PATH] = L"?";
        if ( owner ) GetModuleFileNameW( owner, name, MAX_PATH );
        if ( owner && owner == self ) {
            Logging::Wrn( "Hook 0x{:08X}: already hooked by us, not hooking it twice", reinterpret_cast<uintptr_t>( target ) );
            return false;
        }
        Logging::Inf( "Hook 0x{:08X}: already hooked (jump into {}), chaining onto it", reinterpret_cast<uintptr_t>( target ),
            std::filesystem::path( name ).filename().string() );
        return true;
    }

    void LogSummary() {
        std::scoped_lock lock( g_lock );
        Logging::Inf( "Code patches: {} applied, {} already patched, {} unchecked, {} skipped (changed by another module), {} overridden",
            g_counts[0], g_counts[1], g_counts[2], g_counts[3], g_counts[4] );
    }
}
