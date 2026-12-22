#pragma once
#include <string>

/** Every live D3D12 resource and heap by name (-D3D12MEMLOG), for the 'gpumem' automation command. */
namespace GpuMemoryReport {
    /** Writes a tab-separated table to `path`; returns "OK <totals>" or "ERR <reason>". */
    std::string Write( const char* path );
}
