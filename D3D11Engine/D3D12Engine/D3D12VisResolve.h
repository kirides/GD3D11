#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

class D3D12GraphicsEngine;
struct D3D12VisSources;

/** Visibility-buffer resolve ([Display] VisBufferResolve): shades what the depth prepass already rasterized into the
    visibility buffer instead of rasterizing it a second time in the lit pass. Each pass runs in place of the
    forward draws it replaces: the opaque world mesh (in DrawWorldMesh), the skinned meshes and node attachments
    (in DrawSkeletalColor) and the instanced VOBs (in DrawVobsInstanced). Each bins the 8x8 tiles that hold any
    of its pixels (Shaders/D3D12/VisClassify.hlsl), then one indirect draw puts a quad on each of them and its
    pixel shader rebuilds the pixel's triangle and runs the forward shading with analytic gradients
    (Shaders/D3D12/VisResolve.hlsl, VisResolveVob.hlsl, VisResolveSkel.hlsl). Alpha-tested and height world
    materials, tessellated frames and everything else stay on the forward path. */
class D3D12VisResolve {
public:
    explicit D3D12VisResolve( D3D12GraphicsEngine& engine ) : E( engine ) {}

    /** In DrawWorldMesh, ahead of its opaque run: true when it shaded the opaque world, which the caller then skips.
        Leaves the scene color and depth bound and the caller's root state unset. */
    bool ResolveWorld( const DirectX::XMFLOAT4X4& viewProj );

    /** In DrawVobsInstanced, ahead of its draws: true when it shaded every instanced VOB, which the caller then
        skips; with `attachments`, in DrawSkeletalColor, the node attachments instead. Leaves the scene color and
        depth bound and the caller's root state unset. */
    bool ResolveVobs( const DirectX::XMFLOAT4X4& viewProj, bool attachments );

    /** In DrawSkeletalColor, ahead of its base-mesh draw: true when it shaded the skinned meshes. As above. */
    bool ResolveSkeletal( const DirectX::XMFLOAT4X4& viewProj );

private:
    struct Pass {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> Pso;
        Rhi::RootSignature* BuiltFor = nullptr;   // World.RootSig it was built next to (rebuilt with its samplers)
        bool Failed = false;
    };

    bool Enabled() const;
    bool EnsureShared();
    bool EnsureWorldPipeline();
    bool EnsureVobPipeline();
    bool EnsureSkelPipeline();
    bool EnsureTiles();
    /** Lists the pass's tiles and makes them and `src` readable for the draw. */
    void Classify( const uint32_t* consts, D3D12VisSources& src );
    /** The quads: scene color target, viewport, topology; the caller then binds its root state and calls DrawTiles. */
    void BeginTiles( Pass& pass );
    void DrawTiles( D3D12VisSources& src );

    D3D12GraphicsEngine& E;
    bool m_SharedFailed = false;
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_ClassifyRootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_ResetPso, m_ClassifyPso;
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_DrawSig;
    Pass m_World, m_Vob, m_Skel;
    // DrawInstanced arguments, then the tile list; rests in INDIRECT_ARGUMENT | NON_PIXEL_SHADER_RESOURCE.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Tiles;
    UINT m_TilesFor = 0;   // tile count it was sized for
    bool m_TilesInUav = true;
};
