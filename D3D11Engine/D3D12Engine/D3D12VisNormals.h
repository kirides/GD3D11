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

    /** False when the world index buffer or this frame's world list is missing; then nothing may dispatch. */
    bool Gather( D3D12GraphicsEngine& E );
};

/** With the visibility buffer on, the depth prepass no longer writes normals: this compute pass rebuilds the
    interpolated vertex normal of every pixel's triangle into m_NormalBuffer (Shaders/D3D12/VisNormals.hlsl),
    right after the prepass and only on frames something reads them (XeGTAO, SSGI, the normals debug view). */
class D3D12VisNormals {
public:
    explicit D3D12VisNormals( D3D12GraphicsEngine& engine ) : E( engine ) {}

    /** After EndMotionGBuffer. Leaves the normal target in RENDER_TARGET, where its readers expect it. */
    void Dispatch();

private:
    bool EnsurePipeline();

    D3D12GraphicsEngine& E;
    bool m_PipelineFailed = false;
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_RootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_Pso;
};
