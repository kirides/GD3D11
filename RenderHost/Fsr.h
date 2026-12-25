#pragma once
#include "../D3D11Engine/RHI/Rhi.h"

/** FSR 2 and 3 in the render host. All calls come from the replay thread. */
namespace HostFsr {
    HRESULT Create( Rhi::Device* device, const Rhi::FsrContextDesc& desc, Rhi::FsrContext** out );
    /** Returns the FidelityFX API return code. Output: PIXEL_SHADER_RESOURCE before and after. */
    int32_t Dispatch( Rhi::CommandList* list, Rhi::FsrContext* context, const Rhi::FsrDispatch& d );
}
