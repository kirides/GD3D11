#pragma once
#include "../D3D11Engine/RHI/Rhi.h"
#include <dxgi1_5.h>
#include <wrl/client.h>

/** DLSS upscaling through NVIDIA Streamline. We ship no NVIDIA file: the player puts four of Streamline's into the DLSS folder
    next to the host. All calls come from the replay thread, Load from the start. */
namespace HostDlss {
    /** Checks the card, the files and their signatures, then loads them. */
    Rhi::DlssState Load( Rhi::Device* device );
    /** Streamline has to see every Present: returns its proxy of the swapchain, or the swapchain itself when DLSS is not there. */
    Microsoft::WRL::ComPtr<IDXGISwapChain3> HookPresent( IDXGISwapChain3* swapchain );
    HRESULT Create( const Rhi::FsrContextDesc& desc, Rhi::FsrContext** out );
    /** The context is DLSS's, not FSR's. */
    bool Owns( const Rhi::FsrContext* context );
    /** 0 or Streamline's error code. Output: PIXEL_SHADER_RESOURCE before and after. */
    int32_t Dispatch( Rhi::CommandList* list, const Rhi::FsrDispatch& d );
}
