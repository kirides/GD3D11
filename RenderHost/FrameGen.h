#pragma once
#include "../D3D11Engine/RHI/Rhi.h"

/** AMD frame generation in the render host: a swapchain that shows a generated picture between two rendered ones. */
namespace HostFrameGen {
    /** AMD's signed frame generation DLL is next to the host. */
    bool Available();
    /** On our composition surface, with `desc.Flags` and size as for a plain one; null (logged) on failure. */
    HRESULT CreateSwapchain( Rhi::Device* device, HWND window, HANDLE surface, const DXGI_SWAP_CHAIN_DESC1& desc, Rhi::Swapchain** out );
    /** Pictures that reached the screen so far, over all swapchains. */
    uint32_t Shown();
    /** Records the preparation for the next Present, which then generates a picture; a Present without it does not. */
    void Prepare( Rhi::CommandList* list, Rhi::Swapchain* swapchain, Rhi::Resource* depth, Rhi::Resource* velocity, Rhi::Resource* hudless, const Rhi::FrameGenerationView& view );
}
