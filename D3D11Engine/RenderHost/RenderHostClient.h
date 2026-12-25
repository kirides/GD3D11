#pragma once
#include "../RHI/Rhi.h"
#include <wrl/client.h>
#include <string>
#include "../D3D12Engine/DirectStorageQueue.h"

/** Prototype (-GRENDERHOST): the D3D12 RHI implemented by a 64-bit process, so neither the D3D12 runtime nor the driver
    is loaded into the game. RenderHostProtocol.h is the wire format, RenderHost/ the other side. */
namespace RenderHostClient {
    /** -GRENDERHOST on the command line. */
    bool Requested();
    /** Starts the host and its device. A host that can't start ends the game with a message (no other renderer). */
    Microsoft::WRL::ComPtr<Rhi::Device> CreateDevice();
    /** Ends the game with a message: there is no other renderer to fall back to. */
    [[noreturn]] void Fatal( const char* what );
    /** GpuMemoryReport::Write in the host, which owns the memory. */
    std::string MemoryReport( const char* path );
    /** The DirectStorageQueue of the host; any thread, one at a time. */
    bool StorageInit();
    HRESULT StorageLoad( const wchar_t* path, Rhi::Resource* texture, const DirectStorageQueue::Request* requests, uint32_t count, uint64_t value );
    void StorageSubmit();
    void StoragePoll( uint64_t oldestPending, DirectStorageQueue::Status& status );
    /** Once per frame: transport counters to the log every 5 seconds. */
    void LogStats();
}
