#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include <chrono>
#include <vector>

namespace Rhi { class CmdList; }

class D3D12GraphicsEngine;
class D3D12ShaderBackend;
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
    /** `samples` > 1: the resolver of the MSAA phase, over the multisampled visibility buffer (D3D12Msaa.cpp). */
    explicit D3D12VisResolve( D3D12GraphicsEngine& engine, UINT samples = 1 ) : E( engine ), m_Samples( samples ) {}

    /** Builds every pipeline up front, to go with `worldRs` (on the MSAA and the reload build thread); false when one failed. */
    bool Prepare( Rhi::RootSignature* worldRs );

    /** In DrawWorldMesh, ahead of its opaque run: true when it shaded the opaque world, which the caller then skips.
        Leaves the scene color and depth bound and the caller's root state unset. */
    bool ResolveWorld( const DirectX::XMFLOAT4X4& viewProj );

    /** In DrawVobsInstanced, ahead of its draws: true when it shaded every instanced VOB, which the caller then
        skips; with `attachments`, in DrawSkeletalColor, the node attachments instead. Leaves the scene color and
        depth bound and the caller's root state unset. */
    bool ResolveVobs( const DirectX::XMFLOAT4X4& viewProj, bool attachments );

    /** In DrawSkeletalColor, ahead of its base-mesh draw: true when it shaded the skinned meshes. As above. */
    bool ResolveSkeletal( const DirectX::XMFLOAT4X4& viewProj );
    /** In the lit pass, in place of the snow sheet's forward draw: true when it shaded the sheet, whose prepass wrote
        kVisKindSnow (D3D12SnowShell::WroteVis); `gridSrv` is the sheet's vertex records. As above. */
    bool ResolveSnow( const DirectX::XMFLOAT4X4& viewProj, UINT gridSrv );

    /** Frame start: -VISMATSTATS reads back and clears the material-per-wave counters (VisResolveCommon.hlsl). */
    void BeginFrame( Rhi::CmdList& cmd, UINT frameIndex );

private:
    struct Pass {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> Pso;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PsoMatLoop;   // VIS_MATERIAL_LOOP=1 (GpuDebug::VisMatLoop)
        Rhi::RootSignature* BuiltFor = nullptr;   // World.RootSig it was built next to (rebuilt with its samplers)
        bool Failed = false;
    };

    bool Enabled() const;
    bool EnsureShared();
    bool EnsureWorldPipeline( Rhi::RootSignature* worldRs );
    bool EnsureVobPipeline( Rhi::RootSignature* worldRs );
    bool EnsureSkelPipeline( Rhi::RootSignature* worldRs );
    bool EnsureTiles();
    /** The pass's pixel shader, and its VIS_MATERIAL_LOOP=1 twin (null when that one fails to compile). */
    bool CompileResolvePs( const char* file, const char* entry, Microsoft::WRL::ComPtr<ID3DBlob>& ps,
                           Microsoft::WRL::ComPtr<ID3DBlob>& psLoop );
    /** The bits the resolve's Flags carry for -VISMATSTATS: the counters' heap slot << 16, or 0. */
    uint32_t StatsFlags() const;
    bool EnsureStats();
    void LogStats( const uint32_t* counters );
    /** Lists the pass's tiles and makes them and `src` readable for the draw. */
    void Classify( const uint32_t* consts, D3D12VisSources& src );
    /** The quads: scene color target, viewport, topology; the caller then binds its root state and calls DrawTiles. */
    void BeginTiles( Pass& pass );
    void DrawTiles( D3D12VisSources& src, UINT constsParam, uint32_t flags, UINT tilesParam );
    /** The world pass's root state (World.hlsl's frame state, the pass constants, its lists and tiles). */
    void BindWorldPass( const DirectX::XMFLOAT4X4& viewProj, const uint32_t* consts, const D3D12VisSources& src );

    D3D12ShaderBackend& Shaders() const;
    UINT VisSlot() const;
    /** Bytes between two ranks' tile lists. */
    UINT TileListStride() const;

    D3D12GraphicsEngine& E;
    const UINT m_Samples;
    bool m_SharedFailed = false;
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_ClassifyRootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_ResetPso, m_ClassifyPso;
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_DrawSig;
    Pass m_World, m_Vob, m_Skel;
    Pass m_Snow;   // the world's root signature, PSResolveSnow; built with m_World
    // DrawInstanced arguments, then the tile list; rests in INDIRECT_ARGUMENT | NON_PIXEL_SHADER_RESOURCE.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Tiles;
    UINT m_TilesFor = 0;   // tile count it was sized for
    bool m_TilesInUav = true;

    // -VISMATSTATS: per pass { waves, lanes, materials summed over waves, mixed waves }, read back per frame slot.
    static constexpr UINT kStatsCounters = 16;
    static constexpr UINT kStatsBytes = kStatsCounters * 4;
    struct Stats {
        Microsoft::WRL::ComPtr<Rhi::Resource> Buffer, Zero, Readback;
        UINT Slot = UINT_MAX;
        std::vector<bool> Captured;
        bool Cleared = false, Failed = false;
        uint64_t Sum[kStatsCounters] = {};
        uint64_t Frames = 0;
        bool Loop = false;
        std::chrono::steady_clock::time_point Since = std::chrono::steady_clock::now();
    } m_Stats;
};
