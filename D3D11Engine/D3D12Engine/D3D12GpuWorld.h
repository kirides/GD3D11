#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <DirectXMath.h>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

class D3D12GraphicsEngine;
namespace Rhi { class CmdList; }
struct MeshKey;
struct WorldMeshInfo;
struct WorldMeshSectionInfo;

/** The world mesh in GPU tables: each view culls its meshes and ~128-triangle clusters and generates the world's
    draw commands on the GPU, instead of collecting sections and resolving materials on the CPU; see GPU_SCENE_PLAN.md. */
class D3D12GpuWorld {
public:
    static constexpr UINT kViewMain = 0;
    static constexpr UINT kViewRain = 4;         // after the three shadow cascades
    static constexpr UINT kViewPointFirst = 5;   // then one per point-light bake of the frame
    static constexpr UINT kPointViews = 16;
    static constexpr UINT kPointCommandCapacity = 4096;   // commands per list (opaque, alpha) per point view
    static constexpr UINT kViewMainLate = kViewPointFirst + kPointViews;   // the main view's second phase
    static constexpr UINT kViews = kViewMainLate + 1;

    enum class Phase : uint8_t { Single, Early, Late };

    /** One view to cull into. */
    struct View {
        DirectX::XMFLOAT4X4 CullViewProj;   // world to D3D clip space (z in [0, w]); transposed like ViewProj
        bool Active;                        // false: neither culled nor drawn this frame
        bool NoFrustum;                     // draw every mesh in range
        bool Sphere = false;                // point-light bake: boxes against Center/Radius, cube commands
        DirectX::XMFLOAT3 Center = {};
        float Radius = 0.0f;
        D3D12_GPU_VIRTUAL_ADDRESS Report = 0;   // sphere view: where it reports materials it left out (u2)
        Phase MainPhase = Phase::Single;        // main view: early draws last frame's visible clusters, late the rest
        bool Cones = false;                     // main view: drop clusters facing away from ConeEye
        DirectX::XMFLOAT3 ConeEye = {};
        DirectX::XMFLOAT4X4 HiZViewProj = {};   // late: the reversed-Z view-proj the Hi-Z was built with (b1 layout)
        UINT HiZIndex = 0, HiZWidth = 0, HiZHeight = 0, HiZMipCount = 0;   // late: 0 mips = no occlusion test
        bool Compact = false;                   // cascade: draw only triangles that can cover a shadow-map texel
        DirectX::XMFLOAT4X4 CompactViewProj = {};   // the cascade's render view-proj (transposed like CullViewProj)
        UINT CompactMapSize = 0;
        DirectX::XMFLOAT3 ReceiverEdge[2] = {};     // D3D12ShadowMap::ReceiverEdges in CompactViewProj's x,y; 0 = none
    };

    /** Water, portals, waterfall foam and alpha-blended meshes: the main view still collects them on the CPU. */
    struct Special {
        WorldMeshSectionInfo* Section;
        WorldMeshInfo* Mesh;
        const MeshKey* Key;
        int GridX, GridY;   // the section's grid cell
    };

    explicit D3D12GpuWorld( D3D12GraphicsEngine& engine );
    ~D3D12GpuWorld();

    /** Drops the tables; the next frame rebuilds them from the world sections. */
    void Reset();
    /** A bindless slot was freed; materials naming it are re-resolved. Any thread. */
    void OnSrvSlotFreed( UINT slot );

    /** Main thread, open frame: builds the tables after a world load, then resolves the materials the feedback
        asks for and records their upload. Returns whether the world draws from the GPU this frame. */
    bool BeginFrame( Rhi::CmdList& cmd );
    /** Culls the world into views [first, first + count) on cmd. The main view also writes the material feedback. */
    bool Cull( Rhi::CmdList& cmd, const View* views, UINT first, UINT count );
    /** WORLD_CMD_STREAM pipelines: binds the view's command list as vertex slot 1 (each command's StartInstanceLocation
        is its own index), so its material reaches the shaders without root constants. Then DrawStream per list. */
    void BindCommandStream( Rhi::CmdList& cmd, UINT view ) const;
    /** A view's opaque or alpha-tested list, GPU-counted, through the draw-only signature (BindCommandStream first; the
        world VB/IB and root state bound). Any thread. */
    void DrawStream( Rhi::CmdList& cmd, UINT view, bool alphaTested ) const;
    /** Where a view's command list rests between culls: drawn indirectly and read as a vertex stream. */
    static constexpr D3D12_RESOURCE_STATES kArgsRestState = static_cast<D3D12_RESOURCE_STATES>(
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER );
    /** A point view's cube commands through `sig` (D3D12PointShadows' draw-only caster signature, CUBE_CMD_STREAM;
        BindCommandStream first), from argOffset (the draw arguments' offset in a cube command). Any thread. */
    void DrawCube( Rhi::CmdList& cmd, UINT view, bool alphaTested, Rhi::CommandSignature* sig, UINT argOffset ) const;
    bool Drawable( UINT view ) const { return m_ArgsDrawable[view]; }
    /** A view's command list (WorldDrawCommand, the alpha list from CommandCapacity on); INDIRECT_ARGUMENT while Drawable. */
    Rhi::Resource* Args( UINT view ) const { return m_Args[view].Get(); }
    /** Commands per list of a view: its alpha-tested list starts at this index of Args. */
    UINT OpaqueCapacity( UINT view ) const { return CommandCapacity( view ); }
    /** The index buffer a view's commands index when Cull compacted it this frame, else nullptr (the world IB). */
    Rhi::Resource* CompactIndices( UINT view ) const { return m_Compacted[view] ? m_Compact[view].Get() : nullptr; }
    /** -GPUTIMERS: copies the drawn index counts of the main and cascade views for the timer log. Main thread, after the lit pass. */
    void RecordStats( Rhi::CmdList& cmd );
    /** Whether a material's texture is resident; if not, it is cached in from the next BeginFrame on. */
    bool RequestResident( uint32_t material );

    const std::vector<Special>& Specials() const { return m_Specials; }
    UINT MeshCount() const { return static_cast<UINT>( m_MeshCount ); }
    UINT ClusterCount() const { return static_cast<UINT>( m_ClusterCount ); }
    UINT MaterialCount() const { return static_cast<UINT>( m_Materials.size() ); }
    /** The mesh, cluster and material tables (WorldCull.hlsl layouts), in NON_PIXEL_SHADER_RESOURCE between culls. */
    struct Tables { Rhi::Resource* Meshes; Rhi::Resource* Clusters; Rhi::Resource* Materials; };
    Tables GetTables() const { return { m_Meshes.Get(), m_Clusters.Get(), m_MaterialBuffer.Get() }; }

private:
    // Mirrors WorldCull.hlsl's WorldMaterial.
    struct MaterialGpu {
        uint32_t Normal, Orm, Diffuse;
        float    NormalStrength;
        uint32_t Flags;
        uint32_t Pad[3];
    };
    struct Material {
        const MeshKey* Key = nullptr;
        MaterialGpu Gpu = {};
        uint32_t LastTouch = 0;
        uint32_t BoxFirst = 0, BoxCount = 0;   // -> m_MaterialBoxes: where the material is drawn
        float LoadKey = 0.0f;    // TextureLoadPriority key while queued and not ready
        bool Ready = false;      // the texture is cached in (or there is none)
        bool Animated = false;   // GetAniTexture moves on over time
        bool Queued = false;
    };

    /** The CPU main view peels these into its transparency lists. */
    static bool IsSpecial( const MeshKey& key );
    UINT CommandCapacity( UINT view ) const;   // per list
    static UINT CommandStride( UINT view );
    static bool IsPointView( UINT view ) { return view >= kViewPointFirst && view < kViewPointFirst + kPointViews; }
    bool Build( Rhi::CmdList& cmd );
    void Resolve( uint32_t m, bool cacheIn );
    void ProcessFeedback();
    void Upload( Rhi::CmdList& cmd );

    D3D12GraphicsEngine& m_E;
    bool m_Built = false;
    bool m_BuildFailed = false;
    uint32_t m_Frame = 0;

    std::vector<Special> m_Specials;
    std::vector<Material> m_Materials;
    std::vector<uint32_t> m_DirtyMaterials;
    std::vector<uint32_t> m_Queue;
    std::vector<uint32_t> m_QueueKeep;
    std::vector<std::pair<DirectX::XMFLOAT3, DirectX::XMFLOAT3>> m_MaterialBoxes;   // mesh bounds, grouped by material
    uint32_t m_RefreshCursor = 0;
    uint32_t m_HeightEpoch = 0;   // D3D12GraphicsEngine::m_HeightPartitionEpoch the materials were last resolved against
    size_t m_MeshCount = 0, m_ClusterCount = 0, m_SectionCount = 0;

    std::mutex m_FreedMutex;
    std::vector<UINT> m_FreedSlots, m_FreedScratch;

    UINT m_Capacity = 0;   // commands per list
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Sections, m_Meshes, m_Clusters, m_MaterialBuffer, m_Seen;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Cones, m_History;   // per cluster: normal cone, main-view visibility
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Args[kViews], m_ArgCount[kViews];
    bool m_ArgsDrawable[kViews] = {};   // Args + ArgCount in INDIRECT_ARGUMENT, else UNORDERED_ACCESS
    bool m_SeenReadable = false;        // m_Seen in COPY_SOURCE, else UNORDERED_ACCESS
    // Per view, created on first use: the compacted indices (world IB size), INDEX_BUFFER once drawable.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Compact[kViews];
    bool m_Compacted[kViews] = {};      // the view's last cull compacted into m_Compact
    bool m_CompactReadable[kViews] = {};

    static constexpr UINT kFrames = 3;   // D3D12GraphicsEngine::kBackBufferMax, asserted in the .cpp
    static constexpr UINT kStagingBytes = 64 * 1024;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Staging[kFrames];
    uint8_t* m_StagingPtr[kFrames] = {};
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Readback[kFrames];
    const uint32_t* m_ReadbackPtr[kFrames] = {};
    // Zero = empty. A save thumbnail can render the world again before this frame is submitted.
    uint64_t m_ReadbackOrdinal[kFrames] = {};
    // b1 per view and frame slot, and the stats readback (main, late, three cascades: 16 B each).
    static constexpr UINT kExtCbStride = 256;
    static constexpr UINT kStatViews = 5;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_ExtCb[kFrames], m_Stats[kFrames];
    uint8_t* m_ExtCbPtr[kFrames] = {};
    const uint32_t* m_StatsPtr[kFrames] = {};
    uint64_t m_StatsOrdinal[kFrames] = {};
};
