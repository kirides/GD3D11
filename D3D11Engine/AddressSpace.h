#pragma once
#include <Windows.h>
#include <cstdint>

/** The game is a 32-bit process: its 4 GB of virtual address space (with Large Address Aware) is shared by the game,
    ZenGin's texture cache, our CPU-side data and the graphics driver, which maps upload memory and keeps its own
    allocations there. When it runs out inside the driver, the driver may not report an error: the device is lost
    later or the process dies. These helpers let the log show how close a session came. */
namespace AddressSpace {

    struct Usage {
        uint64_t FreeBytes = 0;      // all free (unreserved) address space
        uint64_t LargestFree = 0;    // the largest free region: what one large allocation can still get
        uint64_t TotalBytes = 0;     // user-mode address space (4 GB with Large Address Aware, else 2 GB)
    };

    /** Walks the address space with VirtualQuery. Allocation-free, so it is safe in a crash handler.
        Costs a few hundred microseconds with many regions: don't call it every frame. */
    inline Usage Query() {
        Usage u;
        SYSTEM_INFO si = {};
        GetSystemInfo( &si );
        auto p = static_cast<const uint8_t*>( si.lpMinimumApplicationAddress );
        const auto end = static_cast<const uint8_t*>( si.lpMaximumApplicationAddress );
        // Not end - p: on 32-bit that is a signed 32-bit difference, negative past 2 GB with Large Address Aware.
        u.TotalBytes = static_cast<uint64_t>( reinterpret_cast<uintptr_t>( end ) - reinterpret_cast<uintptr_t>( p ) ) + 1;
        MEMORY_BASIC_INFORMATION mbi = {};
        while ( p < end && VirtualQuery( p, &mbi, sizeof( mbi ) ) == sizeof( mbi ) ) {
            if ( mbi.State == MEM_FREE ) {
                u.FreeBytes += mbi.RegionSize;
                if ( mbi.RegionSize > u.LargestFree ) u.LargestFree = mbi.RegionSize;
            }
            const uint8_t* next = static_cast<const uint8_t*>( mbi.BaseAddress ) + mbi.RegionSize;
            if ( next <= p ) break;   // wrapped at the top of the address space
            p = next;
        }
        return u;
    }

    /** Free address space only, without the walk: cheap enough to poll. */
    inline uint64_t FreeBytesCheap() {
        MEMORYSTATUSEX status = { sizeof( status ) };
        return GlobalMemoryStatusEx( &status ) ? status.ullAvailVirtual : 0;
    }

    /** True when the exe lacks the Large Address Aware flag: half the address space, whatever RAM the PC has. */
    inline bool IsLimitedTo2GB() {
        SYSTEM_INFO si = {};
        GetSystemInfo( &si );
        return reinterpret_cast<uintptr_t>( si.lpMaximumApplicationAddress ) < 0x80000000u;
    }

    inline unsigned Mib( uint64_t bytes ) { return static_cast<unsigned>( bytes >> 20 ); }

    /** Threads created without an explicit stack size reserve the exe's SizeOfStackReserve, which Windows reads
        from the in-memory PE header at every thread creation. Gothic2.exe asks for 8 MiB, so each of the ~60
        threads (ours, the driver's, Bink, VDFS, BASS, Union plugins...) held 8 MiB of address space for a few KiB
        of committed stack: 464 MiB in a 4K Vulkan session. Lowers the default for threads created from now on;
        the main thread keeps its stack. Returns the previous reserve, 0 if nothing was changed. */
    inline SIZE_T SetDefaultThreadStackReserve( SIZE_T reserve ) {
        auto* base = reinterpret_cast<uint8_t*>( GetModuleHandleW( nullptr ) );
        if ( !base ) return 0;
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>( base );
        if ( dos->e_magic != IMAGE_DOS_SIGNATURE ) return 0;
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>( base + dos->e_lfanew );
        if ( nt->Signature != IMAGE_NT_SIGNATURE ) return 0;
        auto& opt = nt->OptionalHeader;
        const SIZE_T previous = opt.SizeOfStackReserve;
        if ( previous <= reserve ) return 0;
        DWORD oldProtect = 0;
        if ( !VirtualProtect( &opt.SizeOfStackReserve, sizeof( opt.SizeOfStackReserve ), PAGE_READWRITE, &oldProtect ) ) return 0;
        opt.SizeOfStackReserve = reserve;
        if ( opt.SizeOfStackCommit > reserve ) opt.SizeOfStackCommit = reserve;
        VirtualProtect( &opt.SizeOfStackReserve, sizeof( opt.SizeOfStackReserve ), oldProtect, &oldProtect );
        return previous;
    }
}
