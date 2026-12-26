#pragma once
struct ID3D12Device;
struct IDXGISwapChain;

/** AMD Radeon Anti-Lag 2, which is part of the driver: delays the game before it reads its input so that frames don't queue. */
namespace HostAntiLag {
    bool Init( ID3D12Device* device );
    /** Blocks until the driver finds it time to read input. One thread only. */
    void BeforeInput( bool on );
    /** Replay thread: everything of the frame is submitted, Present comes next. */
    void EndOfFrame();
    /** Before each Present of AMD's frame generation swapchain: its presenter then marks the generated pictures itself. */
    void TellFrameGeneration( IDXGISwapChain* swapchain );
}
