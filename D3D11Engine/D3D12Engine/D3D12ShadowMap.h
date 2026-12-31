#pragma once
#include "../RHI/Rhi.h"
// CSM sun shadows for the D3D12 backend (P2.9c) — extracted out of the engine monolith.
//
// Directional shadow map = a Texture2DArray, one D32 slice per cascade, R32_TYPELESS so each slice serves a
// D32_FLOAT DSV and the whole array serves one R32_FLOAT SRV for the lit pass's PCF sampling. NORMAL-Z here
// (clear 1.0, LESS_EQUAL) — NOT reversed-Z like the main camera (mirrors the D3D11 caster).
//
// The pass is split into four phases so the two expensive per-cascade jobs can run concurrently (plan item
// #7); the engine's shadow driver (PrepareShadowPasses / BeginShadowRecording / FinishShadowPasses) is what
// sequences them against the rest of the frame:
//   A) Prepare()             main thread: cascade matrices, the sampling CB, everything identical across
//                            cascades (the world-mesh caster set + its bindless materials, the grass wind CB)
//                            plus the ONE Gothic-mutating step that cannot be per-cascade — the near-cascade
//                            skeletal caster walk (see kSkeletalShadowCascades). Then LAUNCHES one job per
//                            cascade on the worker pool.
//   B) CullCascade(c)        concurrent: frustum tests + CollectVisibleVobs + grass box cull. Touches only
//                            cascade c's own state and read-only engine data.
//   C) BuildCascade(c)       concurrent: cascade c's VOB instance upload (into its OWN sub-range of the shadow
//                            instance ring, so there is no shared cursor) + its indirect-arg builds (VOBs,
//                            skinned meshes, node attachments).
//   D) RecordCascade(c,list) concurrent: the actual draws, into one command list per cascade.
// B, C and D run back-to-back as a SINGLE job per cascade, so recording starts the moment that cascade's cull
// finishes instead of waiting for the main thread to reach the join. The join itself stays where it always
// was — immediately before the lit geometry pass, which samples these cascades — but by then the work is done.
// Everything degrades to a serial in-order run when RendererSettings.ThreadedShadowCulling is off (or the
// per-slot command lists don't exist) — same output, same queue order, just no overlap.
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include <D3D12MemAlloc.h>
#include <DirectXMath.h>

#include "../Frustum.h"
#include "D3D12EngineCommon.h"
#include "D3D12StateCache.h"
#include "InstancingUtils.h"   // RenderView — the per-cascade visible-VOB collection target

class D3D12GraphicsEngine;
class GVegetationBox;
class zCTexture;

// The most cascades there can be ([Shadows] NumShadowCascades picks 1..3, see m_NumCascades). Free-standing (not a class
// member) because the shared skeletal collector in D3D12Scene.cpp sizes its multi-cascade mode against it.
inline constexpr UINT kShadowCascades = 3;

// How many of the NEAR cascades get skeletal (NPC/monster) casters. The skeletal caster walk is the one part
// of the cascade preparation that mutates Gothic state (animation update, texani, morph meshes) and writes the
// shared skeletal CB ring, so it cannot live inside the concurrent per-cascade job — it runs once on the main
// thread in Prepare(). Restricting it to the near cascade(s) keeps that walk cheap AND lets the far cascades
// skip RecordCascade's per-mesh skeletal/attachment draw loops entirely, which is most of their record cost.
// An NPC only shadows itself and its immediate surroundings at any believable size; by cascade 1+ the caster
// is a couple of texels. Raise to 2 if NPC shadows visibly pop at the cascade boundary.
inline constexpr UINT kSkeletalShadowCascades = 1;
static_assert( kSkeletalShadowCascades <= kShadowCascades );

class D3D12ShadowMap {
    friend class D3D12GraphicsEngine;   // -GPUSKELINSTLOG reads the cascade-0 skinned counts
public:
    // Compile-time array bound of the per-cascade indirect-arg buffers; must match
    // D3D12GraphicsEngine::kBackBufferMax (static_assert'd in the .cpp).
    static constexpr UINT kBackBufferMax = 3;
    UINT kBackBufferCount = 2;   // synced from the engine in Attach() below

    // The engine back-reference, handed over in the engine's CONSTRUCTOR. Deliberately separate from Init():
    // the engine calls CreateWorldArgRings/CreateVobArgRings from its own indirect-command setup, which runs
    // BEFORE Init() (whose caster PSOs depend on the depth-prepass shader blobs existing first). Defined in
    // the .cpp: D3D12GraphicsEngine is only forward-declared here, so reading engine.kBackBufferCount needs
    // the complete type.
    void Attach( D3D12GraphicsEngine& engine );

    // The shadow map itself + its caster PSOs, created once. Fails soft: on failure the engine simply renders
    // without sun shadows (Prepare() guards on the resources existing) instead of falling back to D3D11.
    bool Init();
    // Grass caster PSO. Separate from Init() because it reuses m_Pipelines.Grass.RootSig, so it can only be
    // built after D3D12PipelineState::CreateGrass() — non-fatal (grass just casts no shadow).
    bool CreateGrassCaster();
    bool CreateCasterPipelines();   // all but grass; again after a pipeline reload (new root signatures)
    // Per-cascade ExecuteIndirect argument rings. Called from the engine's CreateWorldIndirect/CreateVobIndirect
    // so the command-signature layout and the ring layout stay defined in one place each.
    bool CreateWorldArgRings( const D3D12_RESOURCE_DESC& bufferDesc );
    bool CreateVobArgRings( UINT commandStride );
    // Skinned (SkeletalDrawCommand) and attachment (VobDrawCommand) caster rings for the skeletal cascades.
    bool CreateSkeletalArgRings();

    // Live resolution change (settings): snap the request to the shared step set, then recreate the texture in
    // place (the DSV heap + SRV slot are resolution-independent and reused).
    static UINT ClampSize( int desired );   // {512,1024,2048,4096,8192} — matches D3D11's ImGui combo
    bool Resize( UINT newSize );
    bool HasResources() const { return m_DsvHeap != nullptr; }
    UINT GetSize() const { return m_MapSize; }
    UINT GetSrvSlot() const { return m_SrvSlot; }

    // ---- SUN_BLOCKER shells (MaterialInfo::MT_SunBlocker), for the cascades and the rain map ----
    struct SunBlockerDraw { UINT IndexCount; UINT StartIndex; };   // in the wrapped world index buffer
    /** The world's meshes changed: the next RefreshSunBlockers collects the shells again. */
    void InvalidateSunBlockers() { m_SunBlockersDirty = true; }
    /** Collects the loaded world's shells if they changed. Main thread, needs a wrapped world mesh. */
    void RefreshSunBlockers();
    /** Replaces `out` with the shells inside `frustum`. Any thread. */
    static void CullSunBlockers( const Frustum& frustum, std::vector<SunBlockerDraw>& out );

    // ---- The four phases (see the header comment). B/C/D run back-to-back inside ONE job per cascade. ----
    void Prepare();
    void CullCascade( UINT cascade );
    void BuildCascade( UINT cascade );
    void RecordCascade( UINT cascade, D3D12CmdList& cmdList, bool sunUp );
    // The single join point for the concurrent per-cascade jobs (mirrors D3D11ShadowMap::WaitShadowCullingComplete).
    void WaitCascadeJobs();
    /** Non-blocking: every cascade job launched this frame has finished. */
    bool CascadeJobsDone() const;
    // True when this frame's cascades recorded into their OWN command lists inside their jobs. False whenever
    // no job could do that (threading off, sun down, per-slot lists missing, or Prepare() bailed), in which
    // case FinishShadowPasses still has to emit each cascade's draws inline on the main command list.
    bool RecordedInJob() const { return m_RecordedInJob; }
    // Hand the cascade array to PIXEL_SHADER_RESOURCE for the lit-pass sampling (reverted at the top of the
    // next Prepare()). Issued on the main command list, after every cascade list has been executed.
    void TransitionToReadState( D3D12CmdList& cmdList );
    /** Completes TransitionToReadState's transition (a fence-barrier split); call before the first reader. */
    void FinishReadState( D3D12CmdList& cmdList );

    bool IsPassReady() const { return m_PassReady; }
    bool IsSunUp() const { return m_SunUp; }
    /** 0 = the far cascade shades as usual, 1 = its pixels take the baked light (SkipFarCascadeIndoors). */
    float GetFarCascadeFade() const { return m_FarCascadeFade; }
    bool SceneCasters() const { return m_SceneCasters; }
    // False for a cascade that is being re-used from an earlier frame this frame (lazy update, see
    // m_ShouldUpdateCascade). Such a cascade is neither culled, built nor recorded — its slice keeps the depth
    // it already holds and its matrices stay frozen so the lit pass keeps sampling it correctly.
    bool ShouldUpdateCascade( UINT cascade ) const { return m_ShouldUpdateCascade[cascade]; }    // World-space direction TOWARD the sun (this frame, temporally smoothed). Read by the sky-IBL pass.
    const DirectX::XMFLOAT3& GetSunDirWS() const { return m_SunDirWS; }
    // This frame's directional light as the ShadowCB holds it (sun or moon), for passes without that CB
    struct SunLight { DirectX::XMFLOAT3 Color = { 1.0f, 1.0f, 1.0f }; float Intensity = 0.0f; float Ambient = 0.0f; };
    const SunLight& GetSunLight() const { return m_SunLight; }
    const Frustum* CascadeFrusta() const { return m_CascadeFrustum; }
    // The rain shadowmap (D3D12Rain.cpp) renders its own single-slice depth map with the same normal-Z
    // caster state, so it reuses these PSOs rather than duplicating them — the VOB one likewise submits
    // through the engine's shared VOB command signature, so the two passes are byte-compatible.
    Rhi::PipelineState* GetWorldCasterPSO() const { return m_CasterWorldPSO.Get(); }
    Rhi::PipelineState* GetVobIndirectCasterPSO() const { return m_CasterVobIndirectPSO.Get(); }
    // ...and their no-pixel-shader twins, for the leading opaque run of a partitioned caster command set.
    // Null when PSO creation failed, in which case the caller submits everything through the clipping PSO.
    Rhi::PipelineState* GetWorldCasterNoAlphaPSO() const { return m_CasterWorldNoAlphaPSO.Get(); }
    /** CULL_NONE, no-PS world caster for MaterialInfo::MT_SunBlocker shells (null if it failed to build). */
    Rhi::PipelineState* GetWorldCasterTwoSidedPSO() const { return m_CasterWorldTwoSidedPSO.Get(); }
    Rhi::PipelineState* GetVobIndirectCasterNoAlphaPSO() const { return m_CasterVobIndirectNoAlphaPSO.Get(); }
    // The command-stream casters (include/WorldCmdStream.hlsl, VobCmdStream.hlsl), for the rain map too.
    /** Whether VOB caster lists draw through the VOB_CMD_STREAM twins this frame (StartInstanceLocation = command index). */
    bool VobStreamCasters() const;
    Rhi::PipelineState* GetVobCasterStreamPSO( bool noAlpha ) const { return noAlpha ? m_CasterVobNoAlphaPSOStream.Get() : m_CasterVobPSOStream.Get(); }
    /** The GPU world's WORLD_CMD_STREAM casters; null when unavailable. */
    Rhi::PipelineState* GetWorldCasterStreamPSO( bool noAlpha ) const { return noAlpha ? m_CasterWorldNoAlphaPSOStream.Get() : m_CasterWorldPSOStream.Get(); }
    Rhi::PipelineState* GetVobAttachCasterPSO() const { return m_CasterVobAttachPSO.Get(); }
    Rhi::PipelineState* GetVobAttachCasterNoAlphaPSO() const { return m_CasterVobAttachNoAlphaPSO.Get(); }

    // ---- Per-cascade caster records, filled by the engine's shared collectors ----
    // The skeletal/attachment records are written by D3D12GraphicsEngine::PrepareFrameSkeletals (multi-cascade
    // mode) on the main thread and consumed by RecordCascade; PassVobs receives CollectVisibleVobs' output in
    // CullCascade and is drained by FinishPrepare's instance upload. Public because the collectors live in the
    // engine (they serve the main view too) and route into whichever destination list the pass asked for.
    std::vector<FrameSkelDraw>   SkelDraws[kShadowCascades];
    std::vector<FrameAttachDraw> AttachDraws[kShadowCascades];
    RenderView                   PassVobs[kShadowCascades];

private:
    bool CreateTextureAndViews( UINT size );
    /** Steps m_FarCascadeFade; true when the last cascade is fully faded out and need not be drawn. */
    bool UpdateFarCascadeFade();
    void ComputeCascadeMatrices();   // fills m_CascadeViewProj/m_CascadeFrustum/m_CascadeTexelWorld/m_SunDirWS
    void UploadSamplingConstants( bool sunUp );   // the head of the engine's shared shadow CB (b3 in the lit passes)
    void BuildCascadeSkeletals( UINT cascade );   // SkelDraws/AttachDraws -> this cascade's two command sets

    D3D12GraphicsEngine* m_E = nullptr;

    UINT m_MapSize = 2048;   // per-cascade slice resolution; mirrors RendererSettings.ShadowMapSize (clamped
                             // 512..8192, power-of-two steps), re-checked every frame in OnBeginFrame
    Microsoft::WRL::ComPtr<Rhi::Resource>       m_Map;        // Texture2DArray(R32_TYPELESS), kShadowCascades slices
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> m_DsvHeap;    // one D32 DSV per cascade slice
    UINT m_DsvSize = 0;
    UINT m_SrvSlot = UINT_MAX;         // R32_FLOAT Texture2DArray SRV (all cascades), bound by the lit passes
    bool m_InPixelState = false;       // DEPTH_WRITE (casters write) <-> PIXEL_SHADER_RESOURCE (lit reads)
    uint32_t m_ReadStateToken = 0;     // pending split of the DEPTH_WRITE -> PIXEL_SHADER_RESOURCE transition

    // Caster PSOs. All reuse the vertex-pulled depth-prepass VS blobs (m_Pipelines.World/Skeletal/Grass) with a
    // normal-Z, front-cull, depth-biased state and a void PS (PSShadowClip, alpha-clip only), fed the
    // per-cascade light view-proj instead of the camera's.
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterWorldPSO;
    Microsoft::WRL::ComPtr<ID3DBlob>            m_CasterPsBlob;
    // Bindless-diffuse VOB caster (PSShadowClipBindless) over the VOB arena, through the engine's VOB command signature.
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterVobIndirectPSO;
    // Node-attachment variant (VSDepthAttach: Fatness/Scaling inflate instead of wind).
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterVobAttachPSO;
    // NO-PIXEL-SHADER caster twins (`PS = {}`) of the ones above. A caster whose diffuse has no alpha channel
    // cannot be clipped by PSShadowClip's `clip(a - 0.5)` — binding a PS that merely *might* discard costs the
    // whole draw the hardware's double-rate depth-only path, over three cascades plus the rain map plus the
    // point-shadow cubes. Every caster list is partitioned opaque-first so each pass can submit the leading
    // run through these and only the tail through the clipping PSOs. Mirror of the main-view
    // World.DepthPrepassNoAlphaPSO family; likewise optional (null => no split, everything clips as before).
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterWorldNoAlphaPSO;
    // CULL_NONE twin of m_CasterWorldNoAlphaPSO for the SUN_BLOCKER shells (MaterialInfo::MT_SunBlocker).
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterWorldTwoSidedPSO;
    // WORLD_CMD_STREAM twins of the world casters (World.DepthPrepassPSOStream); the GPU world's cascades
    // draw through them with the draw-only signature. Null keeps the b6 root constants.
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterWorldPSOStream, m_CasterWorldNoAlphaPSOStream;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterVobIndirectNoAlphaPSO;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterVobAttachNoAlphaPSO;
    // VOB_CMD_STREAM twins of the VOB casters (World.DepthPrepassVobIndirectPSOStream): the cascades' CPU and
    // GPU scene lists draw through them with the draw-only signature (VobStreamCasters). Null keeps the root constants.
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterVobPSOStream, m_CasterVobNoAlphaPSOStream;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterVobAttachPSOStream, m_CasterVobAttachNoAlphaPSOStream;   // ...for node attachments
    // Skinned bodies: SKEL_CMD_STREAM only (draw-only commands, include/SkelCmdStream.hlsl).
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterSkeletalPSOStream, m_CasterSkeletalNoAlphaPSOStream;
    // CULL_NONE (not front-cull): grass cards are thin double-sided planes, matching Grass.PSO's own culling.
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CasterGrassPSO;   // Grass.DepthVsBlob (VSDepth, pulled)
    Microsoft::WRL::ComPtr<ID3DBlob>            m_CasterGrassPsBlob;   // PSShadowClip (Vegetation.hlsl)

    DirectX::XMFLOAT4X4 m_CascadeViewProj[kShadowCascades] = {};   // light-space view*proj per cascade (this frame)
    Frustum             m_CascadeFrustum[kShadowCascades] = {};
    // m_CascadeFrustum's box as a matrix onto the unit cube, for the GPU scene's caster cull (transposed like ViewProj)
    DirectX::XMFLOAT4X4 m_CascadeCullViewProj[kShadowCascades] = {};
    float               m_CascadeTexelWorld[kShadowCascades] = {};  // world units / shadow texel (sampling normal bias)
    /** The camera's view cone as the light sees it: up to two edges in the cascade's NDC. dot( ndc.xy, xy ) + z < 0 is
        beyond one, where no visible pixel samples the cascade. All 0 = no edge (the view looks along the light). */
    struct ReceiverEdges { DirectX::XMFLOAT3 E[2]; };
    ReceiverEdges       m_ReceiverEdges[kShadowCascades] = {};
    /** A view for the edges: the camera and its four corner rays, in world space. */
    struct ReceiverView { DirectX::XMFLOAT3 Eye; DirectX::XMFLOAT3 Rays[4]; };
    static ReceiverEdges ComputeReceiverEdges( const DirectX::XMMATRIX& viewProj, const ReceiverView& view, float marginNdc );
    /** The frozen slice still holds everything this view samples from it. */
    bool FrozenCascadeCovers( UINT cascade, const ReceiverView& view, const DirectX::XMFLOAT3& sliceCenter ) const;
    DirectX::XMFLOAT4   m_CascadeSphere[kShadowCascades] = {};   // the slice's bounding sphere when last drawn
    void DrawReceiverMask( UINT cascade, D3D12CmdList& cmdList );   // depth 0 behind the edges, ahead of the casters
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_ReceiverMaskPSO;   // optional

    DirectX::XMFLOAT3 m_SunDirWS = { 0.0f, 1.0f, 0.0f };
    SunLight m_SunLight;   // sRGB color, intensity and flat ambient strength written to the ShadowCB
    // Light direction after SmoothShadowCameraUpdate's lerp + quantize
    DirectX::XMFLOAT3 m_SmoothedSunDir = { 0.0f, 1.0f, 0.0f };
    bool m_SunDirInitialized = false;
    // Per-cascade texel-grid origin, kept on the grid near the slice so a turning sun pivots the grid close by
    DirectX::XMFLOAT3 m_SnapAnchor[kShadowCascades] = {};
    bool m_SnapAnchorValid[kShadowCascades] = {};

    // Per-cascade world-mesh ExecuteIndirect arg rings (engine command sig m_WorldIndirectCmdSig).
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_WorldDrawArgs[kShadowCascades][kBackBufferMax];
    uint8_t*                  m_WorldDrawArgsPtr[kShadowCascades][kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_WorldDrawArgsGpu[kShadowCascades][kBackBufferMax] = {};
    UINT                      m_WorldDrawCount[kShadowCascades] = {};
    // Alpha-test partition point: [0, opaque) needs no cutout, [opaque, total) does. See m_CasterWorldNoAlphaPSO.
    UINT                      m_WorldOpaqueDrawCount[kShadowCascades] = {};
    // Coalesced mirror of that opaque prefix, appended past m_WorldDrawCount in the same ring — see
    // D3D12GraphicsEngine::m_WorldDepthMergedFirst. Nothing else reads a cascade's ring, but keeping the
    // per-material prefix intact keeps the two build sites identical and leaves the fallback available.
    // 0 = not built (no tail room); RecordCascade then submits the per-material prefix instead.
    UINT                      m_WorldDepthMergedFirst[kShadowCascades] = {};
    UINT                      m_WorldDepthMergedCount[kShadowCascades] = {};
    // Per-cascade instanced-VOB arg rings — the VOB analogue of the above (engine sig m_VobIndirectCmdSig).
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VobDrawArgs[kShadowCascades][kBackBufferMax];
    uint8_t* m_VobDrawArgsPtr[kShadowCascades][kBackBufferMax] = {};
    UINT     m_VobDrawCount[kShadowCascades] = {};   // built by FinishPrepare, consumed by RecordCascade
    UINT     m_VobOpaqueDrawCount[kShadowCascades] = {};   // alpha-test partition — see m_WorldOpaqueDrawCount
    // Skeletal caster rings, built by BuildCascadeSkeletals: skinned meshes through the engine's skeletal
    // signature, attachments through its VOB signature. Only the kSkeletalShadowCascades get records.
    static constexpr UINT kMaxSkelCasterCommands = 4096;
    static constexpr UINT kMaxAttachCasterCommands = 4096;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkelDrawArgs[kSkeletalShadowCascades][kBackBufferMax];
    uint8_t* m_SkelDrawArgsPtr[kSkeletalShadowCascades][kBackBufferMax] = {};
    Microsoft::WRL::ComPtr<Rhi::Resource> m_AttachDrawArgs[kSkeletalShadowCascades][kBackBufferMax];
    uint8_t* m_AttachDrawArgsPtr[kSkeletalShadowCascades][kBackBufferMax] = {};
    UINT m_SkelDrawCount[kShadowCascades] = {};
    UINT m_SkelOpaqueDrawCount[kShadowCascades] = {};
    // Skinned instancing (D3D12GraphicsEngine::EmitSkeletalBatches): one stride-20 draw per IndexClass run.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkelBatchArgs[kSkeletalShadowCascades][kBackBufferMax];
    uint8_t* m_SkelBatchArgsPtr[kSkeletalShadowCascades][kBackBufferMax] = {};
    UINT m_SkelBatchCount[kShadowCascades] = {};
    UINT m_SkelOpaqueBatchCount[kShadowCascades] = {};
    UINT m_AttachDrawCount[kShadowCascades] = {};
    UINT m_AttachOpaqueDrawCount[kShadowCascades] = {};
    bool m_SkelArgsOverflowLogged = false;   // log-once; a racing second log line is harmless

    // Lazy cascade update (parity with D3D11ShadowMap's RendererSettings.DebugSettings.ShadowCascades.
    // LazyCascadeUpdate): the LAST cascade covers the whole world and is by far the most expensive to cull and
    // record, while also being the one where a two-frame-old shadow is least visible (it starts thousands of
    // units out, at a couple of texels per caster). So it only refreshes every kLazyLastCascadeInterval-th
    // frame; on the other frames its matrices, its frustum and its depth slice are all left exactly as they
    // were, and the whole cull -> build -> record chain for it is skipped. Only valid because each cascade owns
    // its own array slice and clears it itself in RecordCascade — skipping the record simply preserves the
    // contents (this is why D3D11 has to disable the same optimization on its atlas path, which clears wholesale).
    static constexpr size_t kLazyLastCascadeInterval = 3;
    size_t m_LazyFrameCounter = 0;
    bool m_ShouldUpdateCascade[kShadowCascades] = {};   // resolved in ComputeCascadeMatrices, read everywhere else
    // Set by BuildCascade when the cascade holds an .MMS with a live morph channel. Such a caster is
    // re-deformed every frame, so freezing the cascade leaves its depth describing a shape the main view no
    // longer draws. Latched one frame late: written by the cascade's own job, read after WaitCascadeJobs.
    bool m_CascadeHasAnimatedCaster[kShadowCascades] = {};
    bool m_CascadeMatricesValid = false;                // first frame (and after a Resize) nothing may be frozen
    // [Shadows] NumShadowCascades, clamped to kShadowCascades. Slots 0..m_NumCascades-1 are in use, the last of them
    // reaches the full shadow distance.
    UINT m_NumCascades = kShadowCascades;
    // Beyond m_NumCascades, or every pixel this cascade would shade takes the ray-traced sun alone: it is not rendered,
    // and the lit passes get a matrix that never selects it. Implies !m_ShouldUpdateCascade.
    bool m_CascadeSkipped[kShadowCascades] = {};
    // SkipFarCascadeIndoors: seconds spent indoors, and the fade that reaches 1 before the last cascade is skipped.
    float m_IndoorSeconds = 0.0f;
    float m_FarCascadeFade = 0.0f;
    // [Shadows] EnableShadows is off: no cascade is drawn and the lit passes get matrices that never select one, so
    // they fall back to the baked vertex light (D3D11's SHD_ENABLE=0).
    bool m_SunShadowsOff = false;
    // The GPU scene culled its static casters into this frame's cascades (Prepare), so the cascade jobs skip the
    // leaves' static lists and draw the scene's lists instead. Resolved before the jobs launch.
    bool m_SceneCasters = false;
    // The GPU world culled its casters into this frame's cascades (D3D12GpuWorld views 1..3), so Phase A builds no
    // CPU world caster set. Resolved before the jobs launch.
    bool m_WorldGpu = false;
bool m_SceneAnimatedCaster[kShadowCascades] = {};   // a scene caster with a live morph channel, per cascade

    bool m_CullingPending = false;   // cascade jobs are in flight and must be joined before the results are read
    bool m_RecordedInJob = false;    // this frame's jobs also RECORDED (not just culled/built) — see RecordedInJob()
    /** "This frame casts sun shadows": sun up AND not fully enclosed by portals. Resolved in Prepare()
        since RecordCascade (its only consumer, via IsSunUp) may run on a pool thread. */
    bool m_SunUp = false;
    bool m_SunBlockersDirty = true;
    bool m_CastSunBlockers = false;   // this frame's cascades draw the SUN_BLOCKER shells; set in Prepare()
    /** Portal culling says the view is fully enclosed, so the slices are cleared to SHADOWED (0.0)
        instead of far and nothing casts. Resolved in Prepare() next to m_SunUp, for the same reason. */
    bool m_SunOccluded = false;
    bool m_PassReady = false;        // Prepare() ran to completion this frame — the cascades have something to record
};
