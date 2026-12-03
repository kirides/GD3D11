#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>

class D3D12GraphicsEngine;

/** What a visibility-buffer pass reads to rebuild a pixel's triangle: the frame's command lists and index buffers
    as root SRVs t0..t11 (Shaders/D3D12/include/VisTriangle.hlsl), the VIS_SRC_* bits of the lists this frame drew
    from, and the transitions that make the GPU-written ones readable for the dispatch and put them back after. */
struct D3D12VisSources {
    static constexpr UINT kCount = 12;
    enum : uint32_t { kEarly = 1u, kLate = 2u, kVobs = 4u, kScene = 8u, kSkel = 16u, kAttach = 32u };

    D3D12_GPU_VIRTUAL_ADDRESS Srv[kCount] = {};
    uint32_t Flags = 0;
    std::vector<Rhi::ResourceTransition> Pre, Post;

    /** False when the world index buffer or this frame's world list is missing; then nothing may dispatch. `read` is
        the state the GPU-written lists are read in: compute by default, PIXEL_SHADER_RESOURCE for a pixel shader. */
    bool Gather( D3D12GraphicsEngine& E, D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
};

/** With the visibility buffer on, the depth prepass writes neither normals nor (but for grass) velocity: this
    compute pass rebuilds them from every pixel's triangle (Shaders/D3D12/VisGBuffer.hlsl), right after the
    prepass. The normals into m_NormalBuffer, on frames something reads them (XeGTAO, SSGI, the normals debug
    view); the velocity into m_VelocityBuffer, only for pixels whose triangle moved on its own. The rest keep the
    sentinel for FillCameraVelocity. */
class D3D12VisGBuffer {
public:
    explicit D3D12VisGBuffer( D3D12GraphicsEngine& engine ) : E( engine ) {}

    /** After EndMotionGBuffer. Leaves both targets in RENDER_TARGET, where their readers expect them. */
    void Dispatch();

    /** The SRV slot of this frame's debug IDs (R32_UINT, PIXEL_SHADER_RESOURCE) while [Debug] Display Visibility
        Buffer shows draws or triangles, else UINT_MAX. Stable from frame to frame, unlike the draw keys. */
    UINT DebugIdsSrvSlot() const { return m_DebugReady ? m_DebugSrv : UINT_MAX; }

private:
    bool EnsurePipeline();
    bool EnsureDebugIds();

    D3D12GraphicsEngine& E;
    bool m_PipelineFailed = false;
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_RootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_Pso;
    // The debug view's IDs, made the first time it is on; UNORDERED_ACCESS, PIXEL_SHADER_RESOURCE after a dispatch.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_DebugIds;
    UINT m_DebugSrv = UINT_MAX, m_DebugUav = UINT_MAX;
    UINT m_DebugWidth = 0, m_DebugHeight = 0;
    bool m_DebugInPixel = false;
    bool m_DebugReady = false;
};
