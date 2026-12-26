#pragma once
#include "../D3D11Engine/RHI/Rhi.h"

/** AMD's FidelityFX API DLLs, shared by the upscaler and frame generation. */
struct ffxFunctions;
namespace HostFfx {
    /** Null when the loader DLL is missing (logged once). */
    const ffxFunctions* Load();
    /** Newest provider of exactly this generation for a context type (0 = none), so a newer one is never picked silently. */
    uint64_t FindVersion( ID3D12Device* device, uint64_t createDescType, uint32_t major );
}

/** FSR 2 and 3 in the render host. All calls come from the replay thread. */
namespace HostFsr {
    HRESULT Create( Rhi::Device* device, const Rhi::FsrContextDesc& desc, Rhi::FsrContext** out );
    /** Returns the FidelityFX API return code. Output: PIXEL_SHADER_RESOURCE before and after. */
    int32_t Dispatch( Rhi::CommandList* list, Rhi::FsrContext* context, const Rhi::FsrDispatch& d );
}
