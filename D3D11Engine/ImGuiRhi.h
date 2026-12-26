#pragma once
#include "RHI/Rhi.h"
#include "D3D12Engine/D3D12RootLayout.h"
#include <wrl/client.h>
#include <vector>

class D3D12GraphicsEngine;
namespace Rhi { class CmdList; }
struct ImDrawData;
struct ImTextureData;

/** ImGui renderer backend on the RHI, for a device without native access (-GRENDERHOST). An ImTextureID is a GPU
    descriptor handle of the engine's SRV heap, as with imgui_impl_dx12. */
class ImGuiRhi {
public:
    /** After ImGui::CreateContext. False (logged) without shaders or pipelines; ImGui must not render then. */
    bool Init( D3D12GraphicsEngine* engine, Rhi::Device* device, UINT framesInFlight, DXGI_FORMAT rtvFormat );
    /** With the GPU idle, before ImGui::DestroyContext. */
    void Shutdown();
    /** Records on `cmd`, with the SRV heap and the render target bound. Call once per frame. */
    void Render( ImDrawData* drawData, Rhi::CmdList& cmd );

private:
    struct Buffer {
        Microsoft::WRL::ComPtr<Rhi::Resource> Resource;
        uint8_t* Mapped = nullptr;
        UINT Bytes = 0;
    };
    struct Frame { Buffer Vertices, Indices, Texels; };
    struct Texture { Microsoft::WRL::ComPtr<Rhi::Resource> Resource; UINT Slot = UINT_MAX; };

    bool Reserve( Buffer& buffer, UINT bytes, UINT extra, D3D12_HEAP_TYPE heap );
    void UploadTextures( ImDrawData* drawData, Rhi::CmdList& cmd, Frame& frame );
    void DestroyTexture( ImTextureData* tex );
    void Bind( const ImDrawData* drawData, Rhi::CmdList& cmd, const Frame& frame );
    void BindSampler( Rhi::CmdList& cmd, bool nearest );

    D3D12GraphicsEngine* m_Engine = nullptr;
    Rhi::Device* m_Device = nullptr;
    D3D12RootLayout m_Layouts[2];   // linear, nearest
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_Pipelines[2];
    std::vector<Frame> m_Frames;
    uint64_t m_FrameNumber = 0;
    float m_Constants[4] = {};
};
