#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

class D3D12GraphicsEngine;

/** Visibility-buffer world resolve ([Display] VisBufferResolve): shades the opaque world mesh from the visibility
    buffer instead of rasterizing it a second time in the lit pass. A compute pass bins 8x8 tiles that hold any
    such pixel (Shaders/D3D12/VisClassify.hlsl), then one indirect draw puts a quad on each of them and its pixel
    shader rebuilds the pixel's triangle and runs World.hlsl's ShadeWorld with analytic gradients
    (Shaders/D3D12/VisResolve.hlsl). Alpha-tested and height materials, tessellated frames and everything else stay
    on the forward path. */
class D3D12VisResolve {
public:
    explicit D3D12VisResolve( D3D12GraphicsEngine& engine ) : E( engine ) {}

    /** In DrawWorldMesh, ahead of its opaque run: true when it shaded the opaque world, which the caller then skips.
        Leaves the scene color and depth bound and the caller's root state unset. */
    bool ResolveWorld( const DirectX::XMFLOAT4X4& viewProj );

private:
    bool EnsurePipeline();
    bool EnsureTiles();

    D3D12GraphicsEngine& E;
    bool m_PipelineFailed = false;
    Rhi::RootSignature* m_BuiltFor = nullptr;   // World.RootSig the pipeline was built next to (rebuilt with it)
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_ClassifyRootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_ResetPso, m_ClassifyPso;
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_RootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_Pso;
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_DrawSig;
    // DrawInstanced arguments, then the tile list; rests in INDIRECT_ARGUMENT | NON_PIXEL_SHADER_RESOURCE.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Tiles;
    UINT m_TilesFor = 0;   // tile count it was sized for
    bool m_TilesInUav = true;
};
