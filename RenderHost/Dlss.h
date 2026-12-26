#pragma once
#include "../D3D11Engine/RHI/Rhi.h"
#include <dxgi1_5.h>
#include <wrl/client.h>

/** DLSS upscaling through NVIDIA Streamline. We ship no NVIDIA file: the player puts four of Streamline's into the DLSS folder
    next to the host, two more for Reflex and two for frame generation. All calls come from the replay thread, Load from the start. A frame is counted by
    its Present, from 1. */
namespace HostDlss {
    /** Checks the card, the files and their signatures, then loads them. */
    Rhi::DlssState Load( Rhi::Device* device );
    /** Streamline has to see every Present: returns its proxy of the swapchain, or the swapchain itself when DLSS is not there. */
    Microsoft::WRL::ComPtr<IDXGISwapChain3> HookPresent( IDXGISwapChain3* swapchain );
    HRESULT Create( const Rhi::FsrContextDesc& desc, Rhi::FsrContext** out );
    /** The context is DLSS's, not FSR's. */
    bool Owns( const Rhi::FsrContext* context );
    /** 0 or Streamline's error code. Output: PIXEL_SHADER_RESOURCE before and after. */
    int32_t Dispatch( Rhi::CommandList* list, const Rhi::FsrDispatch& d, uint32_t frame );
}

/** DLSS frame generation: a swapchain that shows one or more generated pictures between two rendered ones. Needs Reflex. */
namespace HostDlssFg {
    Rhi::DlssFgState State();
    /** On our composition surface, or on the window without one. `usedSurface`: NVIDIA's code went along with that. */
    HRESULT CreateSwapchain( Rhi::Device* device, HWND window, HANDLE surface, DXGI_SWAP_CHAIN_DESC1 desc, Rhi::Swapchain** out, bool& usedSurface );
    bool Owns( const Rhi::Swapchain* swapchain );
    /** The next Present then shows generated pictures; one without it does not. */
    void Prepare( Rhi::CommandList* list, Rhi::Resource* depth, Rhi::Resource* velocity, Rhi::Resource* hudless, const Rhi::FrameGenerationView& view, uint32_t frame );
    /** Generated pictures per rendered one, 0 = not known yet. */
    void Limits( uint32_t& most, uint32_t& dynamic );
    /** Pictures that reached the screen so far, over all swapchains. */
    uint32_t Shown();
}

/** NVIDIA Reflex: delays the game before it reads its input so that frames don't queue. */
namespace HostReflex {
    /** Its files are loaded and the card can do it. The calls below are then wanted every frame, also while it is off. */
    bool Available();
    /** Blocks until the driver finds it time to read input. One thread only. Mode: 0 off, 1 on, 2 on + boost. */
    void BeforeInput( uint32_t mode, uint32_t frame );
    /** Replay thread: the game starts drawing; right before and after Present. */
    void RenderStart( uint32_t frame );
    void BeforePresent( uint32_t frame );
    void AfterPresent( uint32_t frame );
}
