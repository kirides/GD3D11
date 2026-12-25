#pragma once
#include "../RHI/Rhi.h"
#include <wrl/client.h>
#include <string>

/** Prototype (-GRENDERHOST): the D3D12 RHI implemented by a 64-bit process, so neither the D3D12 runtime nor the driver
    is loaded into the game. RenderHostProtocol.h is the wire format, RenderHost/ the other side. */
namespace RenderHostClient {
    /** -GRENDERHOST on the command line. */
    bool Requested();
    /** Starts the host and its device. A host that can't start ends the game with a message (no other renderer). */
    Microsoft::WRL::ComPtr<Rhi::Device> CreateDevice();
    /** Ends the game with a message: there is no other renderer to fall back to. */
    [[noreturn]] void Fatal( const char* what );
    /** Once per frame: transport counters to the log every 5 seconds. */
    void LogStats();
}
