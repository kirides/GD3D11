#pragma once
#include "../RHI/Rhi.h"
// Point-light shadow cubes for the D3D12 backend - the resources and the draws only. Every DECISION (which
// lights get cubes, in which slots, what is re-rendered this frame, what is sampleable) belongs to
// PointLightSlotSelector, shared verbatim with D3D11 - see POINTLIGHT_TWO_TIER_PLAN.md.
//
// TWO INDEPENDENT TIERS, two independent slot spaces. A light's depth lives in a STATIC core cube (world mesh
// + static VOBs + static MOBs, baked once and cached) and, when it holds one of the much scarcer overlay
// slots, in a DYNAMIC cube (only this frame's movers); the lit pass mins the two, which is "occluded by
// either". NORMAL-Z (clear 1.0, LESS_EQUAL) like the CSM. Faces render single-pass via an instanced layered VS
// (6 instances -> the 6 faces via SV_RenderTargetArrayIndex; needs
// VPAndRTArrayIndexFromAnyShaderFeedingRasterizer). Three phases:
//   A) STATIC   - for slots whose bake is stale and that the frame budget served, (re)render the static
//                 casters into m_StaticCube. Usually a no-op: this is a cache.
//   C) DYNAMIC  - clear this slot's m_DynCube face-set and draw the movers into it. Only for slots that
//                 actually HAVE casters in range this frame.
//   D) hand the touched slots of both arrays back to PIXEL_SHADER_RESOURCE for the lit pass.
// There is no phase B: it used to copy each slot's 6 static faces into the active cube so the overlay could
// be composited on top, 6 CopyTextureRegion + 18 barriers per light every frame. Two arrays and a min()
// remove both that and the wipe it doubled as.
//
// Split for deferred recording like the CSM: Prepare() does every Gothic-touching step on the main thread
// (range culls, CacheIn, animation/texani, the face-CB and VOB-instance ring writes) and flattens the result
// into pure-D3D12 draw records; Record() issues them into whichever command list it is handed, on a pool
// thread or on the main list when the pool path is unavailable.
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include <D3D12MemAlloc.h>
#include <DirectXMath.h>

#include "D3D12EngineCommon.h"
#include "D3D12StateCache.h"
#include "../PointLightSlotSelector.h"

class D3D12GraphicsEngine;
class zCVobLight;
class zCVob;
class zCTexture;
struct zTBBox3D;

// Whole cubes on one page of `faceSize` tiles, and the pages `slots` cubes take (layout in GPULightShared.h).
constexpr UINT PointShadowCubesPerPage( UINT faceSize ) {
    return ( kPointShadowPageSize / faceSize ) * ( kPointShadowPageSize / faceSize ) / 6;
}
constexpr UINT PointShadowPagesFor( UINT slots, UINT faceSize ) {
    return ( slots + PointShadowCubesPerPage( faceSize ) - 1 ) / PointShadowCubesPerPage( faceSize );
}

class D3D12PointShadows {
public:
    // Two independent tiers, two independent slot spaces - see POINTLIGHT_TWO_TIER_PLAN.md.
    //
    //     static: 170 cubes @64^2 per 2048^2 page, 8.4 MB      dynamic: 42 cubes @128^2 per page
    //
    // Each tier is an atlas: a Texture2DArray of 2048^2 D16 pages, a cube's faces six tiles in it (layout in
    // GPULightShared.h). As cube arrays (6 slices per cube) the same slots took ~450 MB on RDNA3: a depth texture
    // pays its alignment and depth-metadata overhead per slice. A cube never straddles two pages.
    // The slot counts are settings (PointlightShadowStaticCubes / DynamicCubes, 0 = by GPU class, ResolveSlotCounts),
    // rounded up to whole pages; kMax* are their ceilings (6 pages each), which size the per-slot tables.
    static constexpr UINT kPageSize = kPointShadowPageSize;
    static constexpr UINT kStaticCubeSize = kPointShadowStaticFace;
    static constexpr UINT kMaxStaticCubes = 1020;
    static constexpr UINT kDynCubeSize = kPointShadowDynFace;
    static constexpr UINT kMaxDynCubes = 252;
    static constexpr UINT kStaticPages = PointShadowPagesFor( kMaxStaticCubes, kStaticCubeSize );
    static constexpr UINT kDynPages = PointShadowPagesFor( kMaxDynCubes, kDynCubeSize );
    static_assert( kPageSize % kStaticCubeSize == 0 && kPageSize % kDynCubeSize == 0, "faces must tile a page" );
    // Where face `face` of `slot` sits: its page and its tile's top-left texel.
    struct FaceTile { UINT page, x, y; };
    static FaceTile TileOf( UINT slot, UINT face, UINT faceSize ) {
        const UINT perRow = kPageSize / faceSize, cubes = PointShadowCubesPerPage( faceSize );
        const UINT tile = ( slot % cubes ) * 6 + face;
        return { slot / cubes, ( tile % perRow ) * faceSize, ( tile / perRow ) * faceSize };
    }

    static constexpr UINT kBackBufferMax = 3;   // must match D3D12GraphicsEngine::kBackBufferMax (asserted in the .cpp)
    // Lights per frame whose static casters the GPU scene / GPU world cull (asserted against both in the .cpp).
    static constexpr UINT kGpuBakeViews = 16;
    UINT kBackBufferCount = 2;   // synced from the engine in Attach() below

    // The engine back-reference, handed over in the engine's CONSTRUCTOR so it is valid before Init() runs
    // (mirrors D3D12ShadowMap::Attach — see the note there). Defined in the .cpp: D3D12GraphicsEngine is
    // only forward-declared here, so reading engine.kBackBufferCount needs the complete type.
    void Attach( D3D12GraphicsEngine& engine );

    // Both atlases + their page DSVs + the array SRVs + the per-frame face-CB / VOB-instance rings. The
    // caster PIPELINES live in m_Pipelines.PointShadow (D3D12PipelineState::CreatePointShadow). Non-fatal at
    // init: on failure the point lights simply stay unshadowed.
    bool Init();
    bool CreateCasterSignature();   // again after a pipeline reload (new root signature)
    // Full arrays sized for the given slots, or 16 px placeholders; swaps SRV slots, defers frees.
    bool CreateCubeArrays( bool full, UINT staticSlots, UINT dynSlots );
    void SyncCubeArrays( bool wanted );   // per frame: allocate when point-light shadows are on, release when off

    /** The slot counts the settings ask for on this GPU: 0 in a setting picks by GPU class. */
    void ResolveSlotCounts( UINT& staticSlots, UINT& dynSlots ) const;
    UINT GetStaticSlots() const { return m_StaticSlots; }
    UINT GetDynSlots() const { return m_DynSlots; }

    UINT GetStaticSrvSlot() const { return m_StaticSrvSlot; }   // bindless heap slot of the static atlas (Texture2DArray)
    UINT GetDynSrvSlot() const { return m_DynSrvSlot; }         // bindless heap slot of the overlay atlas
    bool IsPassReady() const { return m_PassReady; }

    // Exposed so the static-light CLUSTERING pass in D3D12Scene can redirect co-located members onto one
    // shared cube before Select() runs; nothing else may touch it.
    std::vector<PointLightSlotSelector::Candidate>& GetCandidates() { return m_Candidates; }
    void BuildCandidates();

    /** Decides this frame's cubes and writes each light's ShadowCubeIndex back into the GPU light buffer.
        `keys[i]` is the ownership identity of light i - its own vob, or the cluster it was redirected onto.
        `noCubes` releases every slot, as point shadows off does (ray-traced point shadows replace the cubes). */
    void SelectShadowedLights( GPULight* lights, UINT count, const std::vector<uint64_t>& keys, bool noCubes );

    void Prepare();
    void Record( D3D12CmdList& cmdList );
    void RecordPlaceholderClear( D3D12CmdList& cmdList );   // once after the placeholders replace the arrays

    // Commits the static-cube cache stamps Prepare() resolved this frame. MUST be called only once the pass is
    // known to have been recorded AND submitted (end of FinishShadowPasses) — never from Prepare().
    // `staticValid` means "the slot's static target physically holds this light's static depth"; stamping it at
    // resolve time made it mean "we intended to draw it", and any frame that resolved a static (re)render but
    // never issued it — the pass bailing on !m_FrameOpen, a list that failed to record and re-issue — left the
    // slot marked cached while its target held nothing but the Phase-A clear. Depth 1.0 sampled LESS_EQUAL is
    // "nothing occludes", so the light silently lost its static shadow FOREVER (nothing re-renders a slot that
    // believes it is cached). Aside-routed slots showed it worst: Phase B re-lays that empty base under the
    // dynamic overlay every single frame, so their static never came back at all.
    void CommitStaticCache();

    // Static-cube cache invalidation on world changes. The static depth is only re-rendered when the light is
    // fresh / moved / resized — not when geometry around it changes — so a VOB appearing or disappearing inside
    // a cached slot's light sphere must force a one-time static re-render next frame. Over-invalidation is
    // harmless (one extra static pass); under-invalidation freezes a stale shadow in the cache.
    /** True if this vob rides an NPC's transform. Such a caster is never baked into a cached static cube,
        so its comings and goings must not invalidate one. Mirrors D3D11's IsAttachedToNpc. */
    static bool IsNpcAttached( const zCVob* vob );

    /** Park a vob that entered the world or moved; the invalidation happens at the top of the next
        SelectShadowedLights. Deferred because neither the position nor the NPC parent link is settled when
        Gothic reports the change - a dropped item is inserted, re-parented and then falls for several
        frames. Entries whose vob left the world meanwhile are dropped. */
    void QueueVobChangedInvalidation( zCVob* vob );

    void InvalidateStaticForVobAdded( const DirectX::XMFLOAT3& posWS, float extent );
    // Matched by POINTER against Slot::bakedVobs - the vob may already be half torn down here, so it is
    // never dereferenced.
    void InvalidateStaticForVobRemoved( const zCVob* vob );

    /** Gives back every slot a light owns once its vob is gone, so no slot keeps naming a freed VobLightInfo
        and a new light allocated at the same address can't inherit the old one's cube. Matched by pointer. */
    void ReleaseFor( const zCVob* lightVob ) { m_Sel.ReleaseFor( reinterpret_cast<uint64_t>( lightVob ) ); }
    /** World teardown: no light of the old world may keep (or hand its bake to) a slot. */
    void ReleaseAllSlots() { m_Sel.ReleaseAllSlots(); }

    // Skeletal-caster scratch lists for the per-light sphere cull. PrepareFrameSkeletals(..., shadowCascade=-2)
    // routes into these: each shadowed light sphere-culls the FULL registered skeletal-vob list against itself
    // (a caster invisible to the player, but inside a torch's range, still casts into it), refilled once per
    // light inside Prepare()'s dynamic-overlay phase. Public because the collector lives in the engine.
    std::vector<FrameSkelDraw>   SkelScratch;
    std::vector<FrameAttachDraw> AttachScratch;

    // Self-shadow exclusion for point lights attached to a carried item/NPC — without this, e.g. a torch light
    // held in an NPC's hand casts a huge shadow blob from that NPC's own body onto itself. Mirrors D3D11's
    // GetHasOriginVob + SetupVobsToExclude/CollectVobTreeToExclude (D3D11PointLight.cpp). Populates excludeOut
    // with the light vob's ancestor chain (+ any oCVisualFX origin) and returns true when non-empty; returns
    // false (excludeOut left empty) when self-shadowing is allowed, the light isn't attached to a carried item,
    // or it's a PFX-spawned light (those aren't excluded, matching D3D11's GetHasOriginVob gate).
    static bool BuildExcludeList( zCVobLight* lightVob, std::vector<const zCVob*>& excludeOut );

private:
    D3D12GraphicsEngine* m_E = nullptr;

    // --- STATIC (core) cube array. Baked once per light and cached; nothing is ever composited into it, so
    // its depth stays valid for as long as StaticSlot::valid says it does.
    Microsoft::WRL::ComPtr<Rhi::Resource>       m_StaticCube;      // the static atlas pages
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> m_StaticDsvHeap;   // [page] one-slice views, [kMaxPages] the whole array
    UINT m_DsvSize = 0;
    static constexpr UINT kMaxPages = kStaticPages > kDynPages ? kStaticPages : kDynPages;
    D3D12_CPU_DESCRIPTOR_HANDLE PageDsv( Rhi::DescriptorHeap* heap, UINT page ) const;   // page = kMaxPages: whole array
    void ClearSlot( D3D12CmdList& cmdList, Rhi::DescriptorHeap* heap, UINT faceSize, UINT slot ) const;   // its 6 tiles to 1.0
    // Native async clears: every slot of a phase in one ClearBoundDepthStencil through the whole-array view, so the
    // GPU need not serialise them. Leaves that view (or, without slice selection, a page view) bound.
    bool m_BatchedClear = false;
    void ClearSlots( D3D12CmdList& cmdList, Rhi::Resource* atlas, Rhi::DescriptorHeap* heap, UINT faceSize,
        const UINT* slots, UINT count ) const;
    void ClearSlotsPerPage( D3D12CmdList& cmdList, Rhi::Resource* atlas, Rhi::DescriptorHeap* heap, UINT faceSize,
        const UINT* slots, UINT count ) const;   // the fallback: each page's tiles through its one-slice view
    UINT m_StaticSrvSlot = UINT_MAX;   // R16_UNORM Texture2DArray SRV over the pages

    // --- DYNAMIC overlay cube array: ONLY this frame's moving casters, never a composite. A slot is cleared
    // and redrawn only on a frame that actually has movers in range; a light with no NPC nearby carries a zero
    // HI half and the shader never reads this array for it.
    Microsoft::WRL::ComPtr<Rhi::Resource>       m_DynCube;
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> m_DynDsvHeap;
    UINT m_DynSrvSlot = UINT_MAX;
    bool m_CubesFull = false;            // the real arrays, not the placeholders
    UINT m_StaticSlots = 340, m_DynSlots = 64;   // the selector's slot spaces and the full atlases' sizes
    void ApplySlotCounts( UINT staticSlots, UINT dynSlots );
    bool m_NeedsPlaceholderClear = false;
    UINT m_FailedStaticSlots = 0, m_FailedDynSlots = 0;   // suppress retries of the same failed resize
    UINT m_CubesUnwantedFrames = 0;

    // PER-PAGE resource state: only the pages holding a touched slot leave PIXEL_SHADER_RESOURCE, so a frame that
    // bakes one cube does not resummarize the depth metadata of every page.
    UINT m_StaticPageCount = 0, m_DynPageCount = 0;   // the live arrays' pages (1 for the placeholders)
    D3D12_RESOURCE_STATES m_StaticPageState[kStaticPages] = {};   // PSR at rest
    D3D12_RESOURCE_STATES m_DynPageState[kDynPages] = {};

    // Per-frame ring of the face CBs (PointShadow.hlsl CubeCB: view-projs, tiles, pages), two 512-byte entries per
    // static slot: [0] for the static atlas, [512] for the overlay atlas (bound as root CBV b0).
    static constexpr UINT kFaceCbStride = 1024;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_FaceCB[kBackBufferMax];
    uint8_t*                  m_FaceCBMapped[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_FaceCBGpu[kBackBufferMax] = {};

    // Per-frame TIGHT (64-byte world matrix) VOB-instance ring for the point-shadow VOB caster: only the
    // instances range-culled into a shadowed light's sphere get packed here, so cube draws stay proportional to
    // nearby casters. Persistently mapped UPLOAD; offset reset at the top of Prepare(); drop+log on overflow
    // (never reallocates — see the 32-bit per-frame-allocation rule).
    static constexpr UINT kMaxVobInstances = 8192;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VobInst[kBackBufferMax];
    uint8_t*                  m_VobInstPtr[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_VobInstGpu[kBackBufferMax] = {};
    UINT m_VobInstCapacity = 0;   // bytes
    UINT m_VobInstOffset = 0;     // reset each frame at the top of Prepare()
    bool m_VobInstOverflowLogged = false;

    // Skinned and attachment casters as { b1 diffuse slot, DrawIndexed } commands: one ExecuteIndirect per light
    // and alpha partition. Per-frame UPLOAD ring, drop+log on overflow.
    static constexpr UINT kMaxCasterCommands = 8192;
    // Draw-only over the 32-byte commands (from their Draw @12), for the CUBE_CMD_STREAM pipelines that read the
    // command lists (this ring, the GPU-built cube commands) as a vertex stream.
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_CasterStreamCmdSig;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_CasterArgs[kBackBufferMax];
    uint8_t* m_CasterArgsPtr[kBackBufferMax] = {};

    // Every slot decision - the dome, ownership, eviction, the importance buckets, the frame budget, the
    // static-bake cache - lives in PointLightSlotSelector, shared verbatim with D3D11. This class owns only
    // the resources and the draws.
    PointLightSlotSelector m_Sel;
    using FrameLight = PointLightSlotSelector::Assignment;
    // Kept across frames so its capacity is reused (32-bit per-frame allocation rule).
    std::vector<PointLightSlotSelector::Candidate> m_Candidates;

    // ---- Prepare(), in the order it runs (D3D12PointShadows.cpp) ----
    bool BeginPrepare();
    void GatherOverlayInputs();
    void ChooseBakes();
    void StartBakes();
    void ScheduleGpuBakes();
    D3D12_GPU_VIRTUAL_ADDRESS WriteFaceCb( const FrameLight& ps );
    void ResolveStaticBake( const FrameLight& ps, int gpuView );
    void BakeWorldCasters( const FrameLight& ps );
    void BakeVobsAndMobs( const FrameLight& ps, bool tableOnGpu );
    void BakeVobs( const FrameLight& ps );
    void BakeMobs( const FrameLight& ps, bool tableOnGpu );
    void ResolveOverlay( const FrameLight& ps );
    bool InstanceRingFull( const char* what );

    // ---- Pending bakes ----
    // A static cube is cached, so a caster drawn with a fallback texture would stay that way (an alpha-tested one
    // bakes solid). A bake therefore leaves out every caster whose texture is not resident and records what it
    // waits for here; UpdatePendingBakes keeps those loading and re-bakes the slot once all are resident.
    struct PendingBake {
        std::vector<zCTexture*> textures;        // CPU-gathered casters; each holds a zCObject reference
        std::vector<uint32_t>   worldMaterials;  // GPU world material indices
        std::vector<uint32_t>   sceneVisuals;    // GPU scene visual indices
        bool Empty() const { return textures.empty() && worldMaterials.empty() && sceneVisuals.empty(); }
    };
    PendingBake m_PendingBake[kMaxStaticCubes];
    uint32_t    m_BakeSerial[kMaxStaticCubes] = {};   // bumped per bake, so a late GPU report finds its bake
    std::vector<UINT> m_PendingSlots;                 // slots whose PendingBake is not empty
    void NoteMissingTextures( UINT slot, const std::vector<zCTexture*>& textures );
    void TrackPending( UINT slot );
    void ClearPending( PendingBake& pending );
    void ConsumeBakeReports();
    bool RequestResident( const PendingBake& pending );
    void UpdatePendingBakes();

    // GPU bakes report what they left out: per view { count, material indices, overflow } for the world, then the
    // same for scene visuals, read back kBackBufferCount frames later.
    static constexpr UINT kReportBytes = 512;
    static constexpr uint32_t kReportCapacity = 62;     // WorldCull.hlsl / VobCull.hlsl REPORT_CAPACITY
    static constexpr uint32_t kReportOverflowWord = 63; // REPORT_OVERFLOW_WORD: casters were dropped
    bool m_ReportOverflowLogged = false;
    struct ReportedBake { UINT slot; uint32_t serial; };
    bool CreateBakeReports();
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Report, m_ReportZero;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_ReportReadback[kBackBufferMax];
    const uint32_t* m_ReportReadbackPtr[kBackBufferMax] = {};
    ReportedBake m_ReportedBakes[kBackBufferMax][kGpuBakeViews] = {};
    UINT m_ReportedViews[kBackBufferMax] = {};
    bool m_ReportInCopySource = false;

    // Slots whose static target was (re)rendered by THIS frame's records, pending the CommitStaticCache() that
    // turns them into cache hits. Kept out of Slot so an uncommitted frame simply leaves staticValid false and
    // the slot retries next frame. Capacity is retained across frames (frame-path allocation rule).
    struct PendingStatic { UINT slot; };   // static-tier slot
    std::vector<PendingStatic> m_PendingStatic;
    // Same deal for the dynamic side: `has` is what Slot::dynamicValid becomes once the overlay is known to have
    // been recorded AND submitted. Only slots whose overlay was actually SCHEDULED this frame appear here, so an
    // unscheduled round-robin slot keeps whatever it had.
    struct PendingDynamic { UINT slot; bool has; };   // overlay-tier slot
    std::vector<PendingDynamic> m_PendingDynamic;

    bool m_PassReady = false;
    // Both cube arrays are born with undefined depth; Record() clears every slot once - see the note there.
    bool m_NeedsInitialClear = true;
};
