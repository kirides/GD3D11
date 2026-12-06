#pragma once
#include "../RHI/RhiCmdList.h"
#include <cstdint>
#include <vector>

/** Texture mip feedback. The main color passes (World/Vob/Skeletal shading, forward and visibility-buffer resolve)
    write, per diffuse heap slot, log2 + 1 of the texture size at which one texel covers one pixel (MipFeedback() in
    Shaders/D3D12/include/MaterialFx.hlsl). Each frame the buffer is copied to a readback slot and cleared; the copy is
    read when that frame slot comes round again and handed to the texture streamer. */
class D3D12MipFeedback {
public:
    static constexpr UINT kSlot = 65530;          // RWByteAddressBuffer; MaterialFx.hlsl kMipFeedbackSlot
    static constexpr UINT kSlots = 65536;         // one uint per heap slot
    static constexpr UINT kBytes = kSlots * 4;

    bool Init( Rhi::Device* device, D3D12_CPU_DESCRIPTOR_HANDLE uav, UINT frameSlots );

    /** Hands the readback of the frame that last used `frameIndex` to the streamer, then captures and clears. */
    void BeginFrame( Rhi::CmdList& cmd, UINT frameIndex, bool consume );

private:
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Zero;       // UPLOAD, kBytes of zeros
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Buffer;     // DEFAULT, UAV
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Readback;   // READBACK, one copy per frame slot
    std::vector<bool> m_Captured;
    bool m_Cleared = false;
};
