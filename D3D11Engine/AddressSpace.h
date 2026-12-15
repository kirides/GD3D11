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

    inline unsigned Mib( uint64_t bytes ) { return static_cast<unsigned>( bytes >> 20 ); }
}
