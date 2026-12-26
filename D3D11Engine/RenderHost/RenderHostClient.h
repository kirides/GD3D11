#pragma once
#include "../RHI/Rhi.h"
#include <wrl/client.h>
#include <string>
#include "../D3D12Engine/DirectStorageQueue.h"

/** Prototype (-GRENDERHOST): the D3D12 RHI implemented by a 64-bit process, so neither the D3D12 runtime nor the driver
    is loaded into the game. RenderHostProtocol.h is the wire format, RenderHost/ the other side. */
namespace RenderHostClient {
    /** -GRENDERHOST on the command line. */
    bool Switch();
    /** The 64-bit renderer package is installed and belongs to this ddraw.dll (GD3D11\RenderHost\enabled.txt names this
        build): D3D12 then runs in the 64-bit process without a switch. */
    bool Installed();
    /** Logs what an installed package does, or why it does nothing. */
    void LogInstalled( bool d3d12 );
    /** This run renders in the 64-bit process. */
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
    /** The game thread waits in this scope; LogStats reports it per frame. */
    enum Wait { WAIT_GPU, WAIT_SWAPCHAIN, WAIT_COUNT };
    class WaitScope {
    public:
        explicit WaitScope( Wait kind );
        ~WaitScope();
        WaitScope( const WaitScope& ) = delete;
        WaitScope& operator=( const WaitScope& ) = delete;
    private:
        Wait m_Kind;
        int64_t m_Start;
    };
    /** Right before the game reads its input. First waits for AMD's or NVIDIA's driver, never longer than 100 ms, if `lowLatency`
        (1 on, 2 Reflex with boost) or `always`: Reflex wants to be asked while it is off, too. */
    void BeforeInput( uint32_t lowLatency, bool always );
    /** How many pictures DLSS can generate per rendered one (at least 1), and whether it can choose that itself. */
    void DlssFrameGenerationLimits( uint32_t& most, bool& dynamic );
    uint32_t ShownPictures();
    /** The game starts drawing the world, after it read the input (a marker for Reflex). */
    void RenderStart();
    /** Once per frame: transport counters to the log every 5 seconds. */
    void LogStats();
}
