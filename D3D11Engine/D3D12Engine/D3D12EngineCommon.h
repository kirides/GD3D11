#pragma once
// Shared internal helpers for the D3D12 backend translation units (D3D12GraphicsEngine.cpp and its
// split siblings D3D12Engine2D.cpp / D3D12PostFX.cpp / D3D12Scene.cpp). These were file-local statics
// in the original monolith; they are promoted here so the split TUs share ONE definition each.
// This header is D3D12-backend-private — do not include it outside D3D12Engine/.
#include <array>
#include <cmath>
#include <atomic>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include <deque>
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include "D3D12TracyDebug.h"
#include "../RHI/Rhi.h"
#include "D3D12GpuTimers.h"
#include "../widenarrow.h"
#include "../ConstantBufferStructs.h"   // VobInstanceInfo — held by value in FrameAttachDraw
#include "../Shaders/D3D12/include/GPULightShared.h"   // GPULight — one definition, shared with HLSL

class zCMaterial;
class zCTexture;
class zCVob;
class zCVobLight;
struct MeshInfo;
struct MeshVisualInfo;
struct SkeletalVobInfo;
struct SkeletalMeshVisualInfo;

// ---- Per-frame draw records shared between the geometry collectors (D3D12Scene.cpp) and the shadow
// modules (D3D12ShadowMap.cpp / D3D12PointShadows.cpp). They used to be file-local to the scene TU; the
// shadow passes consume the very same records (one collection pass feeds the main view, the CSM cascades
// and the point-light cubes), so the declarations live here now. All three are pure D3D12 handles +
// non-owning Gothic pointers — a record is valid for exactly the frame that built it.

// culledInstView / cullVisualIndex are the GPU-culling half (D3D12Cull.cpp): the same byte range as instView
// but based at m_VobCulledInstances (where CSCull compacts the survivors), plus this visual's index into the
// per-frame VobCullVisual record buffer. cullVisualIndex == 0xFFFFFFFF means "not culled" (the visual didn't
// fit the record cap, or GPU culling is off) and the command keeps instView + the CPU's instance count.
// instView/culledInstView survive for the CPU draw loops that still bind per-draw (the blended-VOB replay in
// D3D12Transparency.cpp). The ExecuteIndirect path no longer uses them: with the VOB arena there is one
// instance buffer bound per pass, so a command addresses its visual's block through instanceBase — the
// ELEMENT index of the visual's first instance, which is also what CSPatchArgs adds its run offset to.
struct FrameVobUpload {
    MeshVisualInfo* visual;
    D3D12_VERTEX_BUFFER_VIEW instView;
    D3D12_VERTEX_BUFFER_VIEW culledInstView;
    UINT numInstances;
    UINT instanceBase;
    // Length of the leading NEAR run inside this visual's instance block, for the CPU-side geometry-LOD
    // split (UploadFrameVobInstances partitions the block by distance while it copies). The far run is the
    // remainder and is contiguous with it, so it starts at instanceBase + nearInstances. Equal to
    // numInstances whenever no CPU split applies — including every shadow/rain upload and every GPU-culled
    // frame, where CSCull does the bucketing instead and CSPatchArgs writes the counts.
    UINT nearInstances;
    uint32_t cullVisualIndex;
};

// instRow = the vob's instance record in the skeletal ring (the SkelInstanceRow root constant every skeletal
// draw sets, see include/SkeletalInstance.hlsl).
// [matFirst, matFirst + matCount) in g_SkelMatSlots (below): the per-material diffuse SRV heap slots for this
// vob's visual->SkeletalMeshes, snapshotted on the main thread while the model's shared texani slots were still
// set for THIS instance. A pool-thread recorder (the MT cascades) must use it instead of calling
// UpdateMeshLibTexAniState + GetAniTexture itself (Gothic's texani state is per-MODEL shared, not thread-safe).
// [skinFirst, skinFirst + skinCount) in g_SkinSubmeshes (below): this vob's sub-meshes as posed this frame.
// Consumers walk those, never visual->SkeletalMeshes, so no record reads the live mesh after the prepare.
struct FrameSkelDraw {
    SkeletalVobInfo*          vobInfo;
    SkeletalMeshVisualInfo*   visual;
    uint32_t                  instRow;
    uint32_t                  matFirst;
    uint32_t                  matCount;   // 0 when the snapshot pool ran out
    uint32_t                  skinFirst;
    uint32_t                  skinCount;  // 0 when the snapshot pool ran out
};

// Compute skinning (D3D12Skinning.cpp). One entry per sub-mesh of visual->SkeletalMeshes (iteration order, null
// entries counted), taken by ReserveSkinned. A draw also needs ArenaSlot resident in the skeletal arena, the same
// test the dispatch makes. Fixed capacity and appended only on the main thread, so the cascade recorders may
// read it while the point-light prepare is still appending.
inline constexpr uint32_t kNoSkinnedOutput = 0xFFFFFFFFu;
inline constexpr uint32_t kMaxSkinnedSubmeshes = 8192;
struct SkinnedSubmesh {
    uint32_t    Posed;       // first posed vertex, or kNoSkinnedOutput
    uint32_t    ArenaSlot;   // skeletal arena slot index (GpuArenaSlot::Get)
    uint32_t    MatIndex;    // its material's entry in visual->SkeletalMeshes -> g_SkelMatSlots[matFirst + MatIndex]
    zCMaterial* Material;    // for the main view, which reads texani state live
    uint32_t    IndexClass;  // SkeletalMeshInfo::IndexClass: same value = same arena indices, so one instanced draw
};
extern std::array<SkinnedSubmesh, kMaxSkinnedSubmeshes> g_SkinSubmeshes;

// owner = the skeletal vob this attachment hangs off of (its NPC/MOB) — needed so point-shadow self-shadow
// exclusion (D3D12PointShadows::BuildExcludeList) can skip a torch-holding NPC's own attachments too, not
// just its base mesh; unused (nullptr-safe) by the main-view/CSM consumers, which don't exclude anything.
// srvSlot = the same main-thread-resolved diffuse SRV HEAP SLOT as FrameSkelDraw::matFirst, for the same
// reason — the attachment passes are fully bindless (b6 MaterialCB, no t0 table), so what the recorder needs
// is the heap index, not a table handle. The main-view prepass/color paths still resolve `tex` themselves
// (they CacheIn, which the shadow paths deliberately don't), so both fields stay live.
// alphaTested = can the depth/caster PS' `clip(diffuse.a - 0.5)` ever discard for this attachment? Resolved on
// the main thread with srvSlot (a pool-thread recorder must not read Gothic texture state), and used by every
// depth-only consumer to route the attachment through a no-pixel-shader PSO when it can't.
// inst = the per-instance data this attachment uploaded at collection time (element instIndex of the VOB ring),
// by value so the main-view batcher can re-emit runs of instances CONTIGUOUSLY without reading back the
// write-combined UPLOAD ring. The shadow passes bind the whole ring and draw it with StartInstanceLocation.
struct FrameAttachDraw {
    MeshInfo*                   mesh;
    zCTexture*                  tex;
    UINT                        instIndex;
    const zCVob*                owner;
    UINT                        srvSlot;
    bool                        alphaTested;
    VobInstanceInfo             inst;
    // May this attachment share an instanced draw with others pointing at the same MeshInfo? False only for
    // an actively morphing .MMS: its vertex buffer is re-deformed per frame for whichever instance is being
    // drawn, so a batch would give every member the head-of-batch's morph. Out of range it switches to the
    // shared rest mesh (MeshVisualInfo::RestVisual) and becomes batchable like anything else.
    bool                        batchable;
    zCMaterial*                 mat;
    uint32_t                    arenaSlot;   // attachment arena slot index, so consumers never read `mesh`
};

// GPULight (per-frame GPU point light) and its shadow-tier bit constants now live in
// Shaders/D3D12/include/GPULightShared.h (#included above) — one definition compiled as both C++ here
// and HLSL in ForwardPlusTypes.hlsl/LightCull.hlsl, instead of three hand-synced copies.
static_assert( sizeof( GPULight ) == 96,"GPULight must match the HLSL GPULight in GPULightShared.h" );

// This frame's visible-VOB instance-ring snapshot (UploadFrameVobInstances) — the depth prepass, the color
// pass AND the point-shadow static-VOB gather all draw from it. Defined in D3D12Scene.cpp.
extern std::vector<FrameVobUpload> g_FrameVobUploads;
// This frame's collected static vobs (the D3D12 counterpart of D3D11's RenderedVobs). Read at frame end by
// D3D12GraphicsEngine::StoreVobPreviousTransforms to roll each vob's world matrix into its motion-vector history.
struct VobInfo;
extern std::vector<VobInfo*> g_FrameVobs;

// Per-vob snapshot of the diffuse SRV heap SLOT for each entry of visual->SkeletalMeshes, in that map's
// iteration order — see FrameSkelDraw::matFirst. Slots, not descriptor handles: the shaders index
// ResourceDescriptorHeap[] with these. Defined in D3D12Scene.cpp (PrepareFrameSkeletals appends to it).
// Fixed capacity, like g_SkinSubmeshes: the CSM cascade jobs read their records' ranges while the main thread is still
// appending (the point-shadow prepare runs after they launch), so it must never reallocate, and readers never
// look at the fill count.
// alphaTested rides along for the same reason it does on FrameAttachDraw: the shadow/depth casters want to skip
// the alpha-clip pixel shader entirely for a material whose diffuse has no alpha channel, and only the main
// thread may ask Gothic that question.
struct SkelMatSlot {
    UINT slot;
    bool alphaTested;
    zCTexture* tex;   // null: no texture. Not null with the black slot: not resident yet
};
inline constexpr uint32_t kMaxSkelMatSlots = 8192;
extern std::array<SkelMatSlot, kMaxSkelMatSlots> g_SkelMatSlots;

// Water surfaces peeled out of the opaque world pass (BuildWorldDrawCommands, D3D12Scene.cpp) and drawn
// later by DrawWaterSurfaces (D3D12Water.cpp), grouped by texture to minimize SRV binds. Both run on the
// same thread within one frame (OnStartWorldRendering), so a single file-scope scratch map is safe; it is
// filled at build time and cleared by the water pass. Defined in D3D12Water.cpp.
// [1] holds MT_Ocean, so one texture can be lake in one material and sea in another.
extern std::unordered_map<zCTexture*, std::vector<MeshInfo*>> g_FrameWaterSurfaces[2];
inline bool FrameWaterSurfacesEmpty() { return g_FrameWaterSurfaces[0].empty() && g_FrameWaterSurfaces[1].empty(); }
inline void ClearFrameWaterSurfaces() { g_FrameWaterSurfaces[0].clear(); g_FrameWaterSurfaces[1].clear(); }

// Alpha-blended world-mesh surfaces (ice, glass, magic barriers) peeled out of the opaque world pass by
// BuildWorldDrawCommands (D3D12Scene.cpp) and drawn back-to-front by DrawWorldTransparencyRun
// (D3D12Transparency.cpp), which also owns the definition. Mirrors D3D11's FrameTransparencyMeshes.
// Same single-threaded per-frame lifetime as g_FrameWaterSurfaces above.
struct WorldTransparencyMesh {
    zCMaterial* Material;
    MeshInfo*   Mesh;
    float       DistanceSq;   // camera -> mesh/section bbox center; sorted DESCENDING (far first)
};
extern std::vector<WorldTransparencyMesh> g_FrameWorldTransparency;
// The two material types D3D11 collects by TYPE rather than by alpha func, each drawn as its own sorted
// sub-pass with its own pixel shader (D3D11: FrameTransparencyMeshesPortal / FrameTransparencyMeshesWaterfall).
extern std::vector<WorldTransparencyMesh> g_FrameWorldTransparencyPortal;   // MT_Portal (gated on DrawG1ForestPortals)
extern std::vector<WorldTransparencyMesh> g_FrameWorldTransparencyFoam;     // MT_WaterfallFoam

// Blended instanced VOBs (cobwebs, hanging cloth, magic sheets) peeled out of the opaque VOB ExecuteIndirect
// set by BuildVobDrawCommands (D3D12Scene.cpp) and replayed by DrawVobAlphaRun (D3D12Transparency.cpp,
// which owns the definition). Mirrors D3D11's m_AlphaMeshes / DrawFrameAlphaMeshes. Everything is resolved at
// build time so the pass itself only switches PSO + a handful of root constants per entry; the buffer views
// point into this frame's instance ring, so the list is strictly single-frame (same lifetime as
// g_FrameWaterSurfaces above) and is cleared by UploadFrameVobInstances as well as by the pass.
struct VobAlphaMesh {
    D3D12_VERTEX_BUFFER_VIEW MeshVBV;        // packed ExVertexStruct
    D3D12_VERTEX_BUFFER_VIEW InstVBV;        // per-instance VobInstanceInfo (UNculled — see BuildVobDrawCommands)
    D3D12_INDEX_BUFFER_VIEW  IBV;
    uint32_t MatIndices[3];                  // b6 MaterialCB { normal, orm, diffuse }, same order as VobDrawCommand
    float    MatAlpha;                       // b6[3], material color alpha (Vob.hlsl MatAlpha)
    float    WindMinHeight;                  // b4[4..5], per visual
    float    WindMaxHeight;
    UINT     StartIndex;                     // where the sub-mesh sits in the VOB arena
    INT      BaseVertex;
    UINT     IndexCount;
    UINT     NumInstances;
    bool     Additive;                       // zMAT_ALPHA_FUNC_ADD -> additive blend, else plain alpha blending
    // Transparency-queue depth: distance to the NEAREST instance. Batch granularity, not per instance as on
    // D3D11 - the instance ring is partitioned near/far on upload, so ring slot i is not Instances[i].
    float    DistanceSq;
};
extern std::vector<VobAlphaMesh> g_FrameVobAlpha;

// Per-frame linear-fog parameters, bound to the 3D shaders as 8 root 32-bit constants. Field order MUST match
// the HLSL `cbuffer FogCB { float3 FogColor; float FogNear; float3 CamPosWS; float FogFar; }` (root constants
// map by DWORD offset). The VS computes distance(worldPos, CamPosWS) (== view-space distance for a rigid view
// transform), the PS lerps toward FogColor over [FogNear, FogFar].
struct FogConstants {
    float FogColor[3];
    float FogNear;
    float CamPos[3];
    float FogFar;
};
static_assert( sizeof( FogConstants ) == 32, "FogConstants must be 8 DWORDs to match the fog root constants" );
// Built from Gothic's sky state in D3D12Scene.cpp (which owns the sky-color/height-fog state it reads);
// exported for the passes that live in their own TU and bind the same b1.
FogConstants MakeSceneFogConstants();

// Upload-heap type for every persistently-mapped ring / staging allocation. GPU_UPLOAD (Caps::GpuUploadHeap)
// tanked FPS on per-frame dynamic updates (FF vertex streams), so it stays UPLOAD.
inline D3D12_HEAP_TYPE DefaultUploadHeapType = D3D12_HEAP_TYPE_UPLOAD;
inline bool GetSkipDefaultHeapCopyAfterUpload() {
    return DefaultUploadHeapType == D3D12_HEAP_TYPE_GPU_UPLOAD;
}

// Screen-space reflection step-count tiers, shared by water (D3D12Water.cpp) and opaque-surface SSR
// (D3D12AO.cpp's UploadAoScreenConstants — see D3D12_SSR_WET_SURFACES_PLAN.md). `quality` is
// GothicRendererSettings::E_WaterSSRQuality (0=Disabled/1=Low/2=Medium/3=High/4=Ultra) passed as a plain int, to
// avoid pulling GothicGraphicsState.h into this widely-included header — both callers already have the
// real enum type in scope and pass it in, implicitly converted.
inline void SsrStepsForQuality( int quality, UINT& maxSteps, UINT& refineSteps ) {
    switch ( quality ) {
    case 1: maxSteps = 12; refineSteps = 4; break;   // WATER_SSR_LOW
    case 2: maxSteps = 24; refineSteps = 5; break;   // WATER_SSR_MEDIUM
    case 3: maxSteps = 48; refineSteps = 6; break;   // WATER_SSR_HIGH
    case 4: maxSteps = 128; refineSteps = 8; break;  // WATER_SSR_ULTRA
    default: maxSteps = 0; refineSteps = 0; break;   // WATER_SSR_DISABLED
    }
}

// HDR scene-color format: the 3D passes accumulate lighting here in linear-ish FLOAT (values may
// exceed 1.0), then the tonemap resolve writes the swapchain. Shared by the engine-core target
// creation and the post-FX (bloom/luminance) passes that sample it.
// Resolved once during Init from RendererSettings.CompressBackBuffer (R11G11B10 halves the cost of
// every resolution-sized HDR target) and never written again — each scene PSO bakes it into
// RTVFormats[0], so changing it needs a restart, same contract as D3D12PipelineState::DisplayFormat.
inline DXGI_FORMAT kSceneColorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

// Downsampled/blur intermediates (bloom pyramid, DoF half-res, god rays) stay FP16 even with a compressed scene.
inline constexpr DXGI_FORMAT kPostFxDownsampledFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

// Display-buffer format used ONLY when real HDR scanout is active. The tonemap resolve, Gothic's 2D UI, SMAA,
// the sharpen pass and the ImGui overlay then composite into an m_HdrDisplay of this format instead of writing
// the swapchain directly; it stores EXTENDED-sRGB values (the normal gamma encoding, but >1.0 allowed = brighter
// than paper white), so every one of those passes keeps its SDR shader and its SDR blending behaviour, and only
// HdrEncode.hlsl converts to ST.2084 at present time.
inline constexpr DXGI_FORMAT kHdrDisplayFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

// Swapchain formats: 8-bit for SDR (the tonemap writes gamma-encoded values), 10-bit only for HDR10 scanout.
inline constexpr DXGI_FORMAT kSdrBackBufferFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
inline constexpr DXGI_FORMAT kHdrBackBufferFormat = DXGI_FORMAT_R10G10B10A2_UNORM;

// --- Motion-vector / normal G-buffer (D3D12Motion.cpp) ---
// Two extra render targets the Forward+ DEPTH PREPASS writes alongside depth (it is the only full-scene pass
// that runs before lighting, so both products are ready for anything that wants them pre-shading):
//   * velocity — screen-space motion vectors in UV units, prevUV - currUV, matching D3D11's PS_Diffuse
//     CalculateVelocity convention exactly (see Shaders/D3D12/include/MotionVectors.hlsl). Consumers: TAA, FSR3.
//   * normal   — the shading normal, OCTAHEDRAL-encoded into two channels (world space, same encoding the packed
//     36-byte world vertex already uses at offset 12 — see World.hlsl's DecodeOctNormal). Consumer: XeGTAO.
// Both are RG16F: the octahedral pair lives in [-1,1] and velocities are fractions of a screen, so fp16 has
// ample range, and 32 bpp for the pair is half what an RGBA16F normal target would cost.
// TWO CHANNELS, and it stays that way: RG16F UV-space motion is the interchange format every temporal consumer
// expects (FSR3, XeGTAO's denoiser, DLSS-style APIs all take a 2-channel motion vector). Anything an individual
// algorithm wants beyond that — Intel's TAA, for instance, likes an expected depth delta alongside it — has to
// be derived in that algorithm's own pass rather than widened into this shared buffer.
inline constexpr DXGI_FORMAT kVelocityFormat = DXGI_FORMAT_R16G16_FLOAT;
inline constexpr DXGI_FORMAT kGBufferNormalFormat = DXGI_FORMAT_R16G16_FLOAT;
// Without Accurate Normals: half the bytes, about a degree of error. Stores the -2 sentinel clear as -1, which
// EncodeOctNormal keeps free (include/MotionVectors.hlsl).
inline constexpr DXGI_FORMAT kGBufferNormalFormatCompact = DXGI_FORMAT_R8G8_SNORM;
// Visibility buffer, cleared to 0: x = draw key, y = triangle (+ instance << 16 for instanced kinds). See include/VisBuffer.hlsl.
inline constexpr DXGI_FORMAT kVisBufferFormat = DXGI_FORMAT_R32G32_UINT;
enum class EVisKind : uint32_t {
    None = 0, World = 1, WorldGpu = 2, Vob = 3, VobScene = 4, Skeletal = 5, Attach = 6, Grass = 7, WorldGpuLate = 8, Snow = 9,
};
inline constexpr uint32_t kVisDrawBits = 28;
inline constexpr uint32_t kVisDrawMask = ( 1u << kVisDrawBits ) - 1u;
/** The draw key a command carries: its kind and its index in that kind's command list. */
inline constexpr uint32_t VisDrawKey( EVisKind kind, uint32_t index ) {
    return ( static_cast<uint32_t>( kind ) << kVisDrawBits ) | ( index & kVisDrawMask );
}
// FSR 2/3 reactive mask (render res): 0 = trust history, 1 = take the current frame. Written by the rain draw.
inline constexpr DXGI_FORMAT kFsrReactiveFormat = DXGI_FORMAT_R8_UNORM;

// Sentinel the velocity target is cleared to each frame. FillCameraVelocity (end of world rendering, when depth
// is final) replaces every pixel STILL holding it with a camera-only depth reprojection — that is what covers
// the sky, water, decals and the transparents, none of which are in the depth prepass. Real velocities
// are fractions of a screen (|v| <= ~2), so this can never collide with one, and it survives fp16 exactly.
inline constexpr float kVelocitySentinel = -1.0e4f;

// ...and the sentinel the NORMAL target is cleared to. Nothing ever fills these in (a pixel with no prepass
// coverage has no normal), so XeGTAO's LoadNormal has to be able to RECOGNISE them: -2 is outside the [-1,1]
// an octahedral pair can encode, whereas the obvious 0 clear is the perfectly legal encoding of world (0,0,1)
// and would silently misreport every surface facing exactly +Z. Must match kOctNormalSentinel in
// Shaders/D3D12/include/MotionVectors.hlsl and the ClearRenderTargetView call in BeginMotionGBuffer (which in
// turn must match the optimized clear value CreateMotionResources passes, or fast-clear is lost).
inline constexpr float kGBufferNormalSentinel = -2.0f;

// --- Debug markers: PIX events + GPU scope breadcrumbs ---
// Every marker also writes 1 (begun, MARKER_IN) / 2 (ended, MARKER_OUT) into CPU memory that survives device
// removal, so DiagnoseErrors can name the scopes still open when the GPU died. DRED gives us no event strings.
struct GpuScopeMarkers {
    static constexpr UINT kSlots = 16384;   // ring; far more than a frame's markers x frames in flight
    D3D12_GPU_VIRTUAL_ADDRESS Va = 0;       // 0 = not initialized, markers are PIX-only
    volatile UINT* Cpu = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> Buffer;
    std::array<const wchar_t*, kSlots> Names{};   // text must outlive the frame (literals / static names)
    std::atomic<UINT> Next{ 0 };
};
inline GpuScopeMarkers g_GpuScopeMarkers;

// Open slots of this thread's markers; Begin/End of one scope always run on the recording thread.
inline thread_local std::array<UINT, 64> g_MarkerSlotStack;
inline thread_local UINT g_MarkerSlotDepth = 0;

inline void WriteGpuScopeMarker( ID3D12GraphicsCommandList* c, UINT slot, UINT value, D3D12_WRITEBUFFERIMMEDIATE_MODE mode ) {
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> c2;
    if ( FAILED( c->QueryInterface( IID_PPV_ARGS( c2.GetAddressOf() ) ) ) ) return;
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER param = { g_GpuScopeMarkers.Va + slot * sizeof( UINT ), value };
    c2->WriteBufferImmediate( 1, &param, &mode );
}

inline void BeginDXMarker( ID3D12GraphicsCommandList* c, const wchar_t* text, size_t len ) {
    c->BeginEvent( 0, text, static_cast<UINT>( (len + 1) * sizeof( wchar_t ) ) );
    UINT slot = UINT_MAX;
    if ( GpuScopeMarkers& m = g_GpuScopeMarkers; m.Va ) {
        slot = m.Next.fetch_add( 1, std::memory_order_relaxed ) % GpuScopeMarkers::kSlots;
        m.Names[slot] = text;
        m.Cpu[slot] = 0;
        WriteGpuScopeMarker( c, slot, 1, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN );
    }
    if ( g_MarkerSlotDepth < g_MarkerSlotStack.size() ) g_MarkerSlotStack[g_MarkerSlotDepth] = slot;
    ++g_MarkerSlotDepth;
}

// Pops the scope without recording anything (its list was already closed).
inline UINT PopDXMarkerSlot() {
    if ( g_MarkerSlotDepth == 0 ) return UINT_MAX;
    --g_MarkerSlotDepth;
    return g_MarkerSlotDepth < g_MarkerSlotStack.size() ? g_MarkerSlotStack[g_MarkerSlotDepth] : UINT_MAX;
}

inline void EndDXMarker( ID3D12GraphicsCommandList* c ) {
    const UINT slot = PopDXMarkerSlot();
    if ( slot != UINT_MAX && g_GpuScopeMarkers.Va )
        WriteGpuScopeMarker( c, slot, 2, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT );
    c->EndEvent();
}

struct DXMarker {
    DXMarker( Rhi::CommandList* commandList, const WideNarrowChars& text ) :
        DXMarker( commandList, text.wide, text.len_wide, text.narrow )
    {
    }

    template<UINT TWideLen, UINT TNarrowLen>
    inline static DXMarker Create( Rhi::CommandList* commandList, const wchar_t( &text )[TWideLen], const char( &narrow )[TNarrowLen] ) {
        return DXMarker( commandList, text, TWideLen - 1, narrow );
    }

    DXMarker( Rhi::CommandList* commandList, const wchar_t* text ) :
        DXMarker( commandList, text, text ? wcslen( text ) : 0, nullptr )
    {}

    DXMarker( Rhi::CommandList* commandList, const wchar_t* text, size_t len, const char* narrow ) :
        c( text ? commandList : nullptr )
    {
        if ( c ) c->BeginEvent( text, static_cast<UINT>( len ), narrow );
        // -GPUTIMERS: every named scope is also a timestamp zone (narrow names are literals).
        if ( c && narrow && g_ActiveGpuTimers ) zone = g_ActiveGpuTimers->BeginMarker( c, narrow );
    }

    ~DXMarker() {
        if ( zone != UINT_MAX && g_ActiveGpuTimers ) g_ActiveGpuTimers->EndMarker( c, zone );
        if ( c ) c->EndEvent();
    }

    DXMarker( const DXMarker& ) = delete;
    DXMarker& operator=( const DXMarker& ) = delete;

private:
    Rhi::CommandList* c;
    UINT zone = UINT_MAX;
};

#define DX_ZONE(cmdList, nameStr) DXMarker marker_local_evt_##__LINE__ = DXMarker::Create(cmdList, L##nameStr, nameStr)

// Simple whole-resource transition barrier (legacy barriers; no enhanced-barrier path on inbox D3D12).
inline D3D12_RESOURCE_BARRIER TransitionBarrier( ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after ) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

// ZenGin light colour (0xAARRGGBB, authored for a gamma-space renderer) -> linear RGB for the PBR light buffers.
// The hue goes through the sRGB curve, like SunColor / FogColor / albedo in the shaders; the colour is then
// scaled so its Rec.709 luminance equals that of the raw c/255 value. So the light keeps the brightness it had
// when c/255 was used directly as linear (nothing to retune), and only the chromaticity becomes correct: a torch
// at (255,153,77) was (1,.6,.3) "linear", which renders far whiter than authored; now (1.49,.47,.11), same luminance.
inline DirectX::XMFLOAT3 GothicLightColorToLinear( uint32_t argb, float factor ) {
    const float g[3] = { ( ( argb >> 16 ) & 0xFF ) / 255.0f, ( ( argb >> 8 ) & 0xFF ) / 255.0f, ( argb & 0xFF ) / 255.0f };
    float l[3];
    for ( int i = 0; i < 3; ++i )
        l[i] = g[i] <= 0.04045f ? g[i] / 12.92f : std::pow( ( g[i] + 0.055f ) / 1.055f, 2.4f );
    const float lumGamma = 0.2126f * g[0] + 0.7152f * g[1] + 0.0722f * g[2];
    const float lumLinear = 0.2126f * l[0] + 0.7152f * l[1] + 0.0722f * l[2];
    const float k = lumLinear > 1e-6f ? factor * lumGamma / lumLinear : factor;
    return DirectX::XMFLOAT3( l[0] * k, l[1] * k, l[2] * k );
}
