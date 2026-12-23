#include "DriverCache.h"
#include "AddressSpace.h"
#include "Logger.h"

#include <psapi.h>
#include <algorithm>

namespace {
    /** Folder names as they appear in the mapped file's device path, lower case. */
    constexpr struct { const wchar_t* Folder; const char* Vendor; } kCaches[] = {
        { L"\\amd\\dxccache\\", "AMD" },        // D3D12
        { L"\\amd\\dxcache\\", "AMD" },         // D3D11
        { L"\\amd\\vkcache\\", "AMD" },
        { L"\\nvidia\\dxcache\\", "NVIDIA" },
        { L"\\nvidia\\perdriverversion\\dxcache\\", "NVIDIA" },
        { L"\\nvidia\\glcache\\", "NVIDIA" },   // Vulkan too
        { L"\\intel\\shadercache\\", "Intel" },
        { L"\\d3dscache\\", "Windows" },
    };

    /** "\Device\HarddiskVolume3\Users\.." -> "C:\Users\..", empty when no drive letter matches. */
    std::wstring ToDosPath( const std::wstring& devicePath ) {
        wchar_t drives[256] = {};
        if ( !GetLogicalDriveStringsW( _countof( drives ) - 1, drives ) ) return {};
        for ( const wchar_t* d = drives; *d; d += wcslen( d ) + 1 ) {
            const wchar_t letter[3] = { d[0], L':', 0 };
            wchar_t target[MAX_PATH] = {};
            if ( !QueryDosDeviceW( letter, target, _countof( target ) ) ) continue;
            const std::wstring device = std::wstring( target ) + L"\\";
            if ( _wcsnicmp( devicePath.c_str(), device.c_str(), device.size() ) == 0 )
                return std::wstring( letter ) + devicePath.substr( device.size() - 1 );
        }
        return {};
    }
}

DriverCache::Usage DriverCache::Query() {
    struct Found { uint64_t Bytes = 0; unsigned Files = 0; bool SamePrefix = true; std::wstring Prefix, File; };
    Found found[_countof( kCaches )];
    SYSTEM_INFO si = {};
    GetSystemInfo( &si );
    auto p = static_cast<const uint8_t*>( si.lpMinimumApplicationAddress );
    const auto end = static_cast<const uint8_t*>( si.lpMaximumApplicationAddress );
    MEMORY_BASIC_INFORMATION mbi = {};
    const void* allocation = nullptr;   // the mapping the last region belonged to
    Found* current = nullptr;           // and its cache, nullptr for any other file
    while ( p < end && VirtualQuery( p, &mbi, sizeof( mbi ) ) == sizeof( mbi ) ) {
        if ( mbi.State != MEM_FREE && mbi.Type == MEM_MAPPED ) {
            if ( mbi.AllocationBase != allocation ) {
                allocation = mbi.AllocationBase;
                current = nullptr;
                wchar_t name[1024] = {};
                if ( K32GetMappedFileNameW( GetCurrentProcess(), mbi.AllocationBase, name, _countof( name ) ) ) {
                    std::wstring lower = name;
                    std::ranges::transform( lower, lower.begin(), []( wchar_t c ) { return static_cast<wchar_t>( towlower( c ) ); } );
                    for ( size_t i = 0; i < _countof( kCaches ) && !current; ++i )
                        if ( lower.find( kCaches[i].Folder ) != std::wstring::npos ) current = &found[i];
                    if ( current ) {
                        const std::wstring file = lower.substr( lower.find_last_of( L'\\' ) + 1 );
                        const std::wstring head = file.substr( 0, file.find( L'.' ) );
                        if ( !current->Files++ ) { current->File = name; current->Prefix = head; }
                        else if ( head != current->Prefix ) current->SamePrefix = false;
                    }
                }
            }
            if ( current ) current->Bytes += mbi.RegionSize;
        }
        const uint8_t* next = static_cast<const uint8_t*>( mbi.BaseAddress ) + mbi.RegionSize;
        if ( next <= p ) break;   // wrapped at the top of the address space
        p = next;
    }

    const Found* largest = std::ranges::max_element( found, {}, &Found::Bytes );
    Usage u;
    if ( !largest->Files ) return u;
    u.MappedBytes = largest->Bytes;
    u.Files = largest->Files;
    u.Vendor = kCaches[largest - found].Vendor;
    u.Folder = std::filesystem::path( ToDosPath( largest->File ) ).parent_path();
    if ( largest->SamePrefix )
        for ( const wchar_t c : largest->Prefix ) u.FilePrefix += c < 0x80 ? static_cast<char>( c ) : '?';
    return u;
}

void DriverCache::Log( const char* stage ) {
    const Usage u = Query();
    if ( !u.Files ) {
        Logging::Inf( "Driver shader cache {}: no cache files mapped into the game.", stage );
        return;
    }
    // No folder: it holds the Windows user name, and players post their logs.
    if ( u.MappedBytes >= kLargeBytes )
        Logging::Wrn( "Driver shader cache {}: {} takes {} MiB of the game's address space ({} files, \"{}*\"). Deleting them while "
            "the game is closed frees it.", stage, u.Vendor, AddressSpace::Mib( u.MappedBytes ), u.Files, u.FilePrefix );
    else
        Logging::Inf( "Driver shader cache {}: {} takes {} MiB of the game's address space ({} files, \"{}*\").", stage, u.Vendor,
            AddressSpace::Mib( u.MappedBytes ), u.Files, u.FilePrefix );
}
