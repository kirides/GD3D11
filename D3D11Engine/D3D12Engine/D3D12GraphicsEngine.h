#pragma once
#include <D3D12MemAlloc.h>
#include <atomic>
#include <thread>
#include <system_error>
#include <deque>
#include <mutex>

#include "../BaseGraphicsEngine.h"
#include "../Frustum.h"
#include "../WorldConverter.h"   // SHADOW_LOD_FIRST_CASCADE
#include <span>
#include <dxgi1_6.h>
#include "D3D12Rhi.h"
#include "../RHI/GpuDebug.h"
#include <memory>
#include <functional>
#include <unordered_map>
#include <vector>

#include "../MaterialFx.h"
#include "D3D12Texture.h"
#include "D3D12TilePool.h"
#include "D3D12ShaderBackend.h"
#include "D3D12StateCache.h"
#include "D3D12PipelineState.h"
#include "D3D12ShadowMap.h"
#include "D3D12PointShadows.h"
#include "D3D12TexturePool.h"
#include "D3D12AliasedTextureArena.h"

struct RenderBucket;
struct MeshKey;
struct MaterialInfo;
class D3D12LineRenderer;
struct GothicBlendStateInfo;
struct FrameVobUpload;
class zCVobLight;

/** Direct3D 12 backend — Phase 1 first-light.

    Implements BaseGraphicsEngine on top of D3D12Device. This first increment brings up the device
    + a flip-model swapchain and drives the per-frame boundary through OnBeginFrame()/OnEndFrame()
    — Gothic's BeginScene/EndScene hooks, which fire every frame in the menu AND in-game:
      OnBeginFrame() begins the frame (reset, backbuffer -> render target, clear to a sentinel color)
      OnEndFrame()   ends the frame (render target -> present, execute, Present, fence-advance)
    so a running game (even at the main menu) shows a solid "first-light" color.

    D3D11 remains the default backend and the fallback: if device or swapchain creation fails,
    Engine::CreateGraphicsEngine keeps D3D11. */
class D3D12VobArena;
class D3D12GpuScene;
class D3D12Ocean;
class D3D12WaterRipples;
class D3D12SnowTracks;
struct GpuSceneCasterView;
struct GpuScenePointView;
struct Fsr1LateTargets;   // D3D12Fsr1Late.h
struct SkinnedSubmesh;    // D3D12EngineCommon.h
class D3D12GpuWorld;
class D3D12MeshArena;
class D3D12RayTracing;
class D3D12GeometryStreams;
class D3D12VertexPullSelfTest;
class D3D12VisPick;
class D3D12VisOutline;
class D3D12VisGBuffer;
class D3D12VisResolve;
class D3D12SnowShell;
struct D3D12VisSources;
class D3D12HeapCheck;
class D3D12GpuTimers;

/** Classes of per-frame CPU-written, GPU-read rings, each with its own ReBAR (GPU_UPLOAD) switch so they can be
    measured apart. Instances: VOB/shadow/particle/decal instances, lights, skinning and cull records (the
    original UseGpuUploadRings set). Constants: root CBVs (shadow, fog, sky, water, motion, ...). Vertices: UI, FX
    and line streams. DrawArgs: ExecuteIndirect argument rings (D3D12 only: Vulkan's CPU replay reads them back). */
enum class GpuRing : uint8_t { Instances, Constants, Vertices, DrawArgs, Count };
/** Per-frame upload rings that start small, grow at frame start (every slot at once, up to a cap) after a frame used
    more than half of one or overflowed it, and shrink back after 10 s of using under an eighth. */
enum class UploadRing : uint8_t { UI, Lines, Fx, VobInstances, ShadowInstances, Skeletal, Particles, Decals, Count };
struct FrameSkelDraw;
struct FrameAttachDraw;
struct TransparentItem;
enum class EWorldTransparencyVariant : uint8_t;
namespace MorphGpu { struct Job; struct ChannelRecord; }

class D3D12GraphicsEngine : public BaseGraphicsEngine {
    // The two shadow subsystems are self-contained passes that still need the engine's frame plumbing (device,
    // allocator, SRV heap, the frame index + the shared upload rings, the indirect command signatures and the
    // shared mesh/skeletal collectors). They are extracted modules, not external clients — hence friendship
    // rather than widening the engine's public surface for them.
    friend class D3D12ShadowMap;
    friend class D3D12PointShadows;
    friend class D3D12Ocean;
    friend class D3D12WaterRipples;
    friend class D3D12SnowTracks;
    // Same deal: the VOB mega-buffer arena needs the allocator + the fence-deferred cleanup to swap its
    // buffers out from under frames that may still be reading them.
    friend class D3D12VobArena;
    friend class D3D12GpuScene;
    friend class D3D12GpuWorld;
    friend class D3D12MeshArena;
    // The ray-traced scene builds over the arenas, the posed skinning streams and the frame's draw lists.
    friend class D3D12RayTracing;
    // Stream table + startup self-test for vertex pulling (VERTEX_PULLING_PLAN.md).
    friend class D3D12GeometryStreams;
    friend class D3D12VertexPullSelfTest;
    friend class D3D12VisPick;
    friend class D3D12VisOutline;
    friend class D3D12VisGBuffer;
    friend class D3D12VisResolve;
    friend class D3D12SnowShell;
    friend struct D3D12VisSources;

public:
    /** Compile-time array-sizing bound for every per-frame resource ring (1 current + up to 2 queued).
        Arrays are always sized to this; kBackBufferCount below decides how many slots are actually used. */
    static constexpr UINT kBackBufferMax = 3;
    /** Swapchain images the engine can address; separate from frames in flight (Vulkan may create more). */
    static constexpr UINT kSwapchainImageMax = 8;

    /** Actual configured frame-in-flight count (<= kBackBufferMax). Set once in the constructor from
        RendererSettings.LowLatency, before D3D12ShadowMap::Attach/D3D12PointShadows::Attach copy it -
        never changes afterwards (switching it requires a restart, like D3D11's swapchain waitable flag). */
    UINT kBackBufferCount = 3;

    /** The modern renderer on either RHI backend. */
    explicit D3D12GraphicsEngine( Rhi::Backend api = Rhi::Backend::D3D12 );
    ~D3D12GraphicsEngine() override;

    /** Ends the background shader compiles; they read the settings, so call it before GAPI is deleted. */
    void FinishPipelineBuilds();

    EGraphicsEngineBackend GetBackendAPI() const override {
        return m_Api == Rhi::Backend::Vulkan ? EGraphicsEngineBackend::Vulkan : EGraphicsEngineBackend::D3D12;
    }

    /** Creates the D3D12 device + command queues (swapchain waits for the window). */
    XRESULT Init() override;

    XRESULT SetWindow( HWND hWnd ) override;
    XRESULT OnResize( INT2 newSize ) override;
    XRESULT TriggerResize( INT2 resolution ) override;

    /** Begins the frame (BeginScene hook): reset command list, backbuffer -> RTV, clear. */
    XRESULT OnBeginFrame() override;
    /** Ends the frame (EndScene hook): RTV -> present, execute, Present, advance frame. */
    XRESULT OnEndFrame() override;
    void BeginOffFrameRender() override;
    void EndOffFrameRender() override;
    XRESULT SetViewport( const ViewportInfo& viewportInfo ) override;
    XRESULT Clear( const float4& color ) override;

    HANDLE GetFrameLatencyWaitableObject() const override { return m_FrameLatencyWaitableObject; }
    /** DXGI waits on the handle; Vulkan has none and waits on present ids inside the swapchain. */
    void WaitForFrameLatencyWaitable() override;
    bool PickVisibilityBuffer( int x, int y, VisPickHit& out ) override;
    bool SetEditorHighlight( const EditorHighlight& highlight ) override;

    /** Settings/ImGui-driven shader hot-reload. Only RECORDS the request (ORs into m_PendingShaderReload) —
        callable any number of times per frame (e.g. an ImGui button held/spammed, or several settings
        changes in one frame each requesting a reload) with no GPU work done here at all, so it can never
        itself stall or race. The actual recompile runs once, at the next OnBeginFrame's
        ApplyPendingShaderReload() checkpoint — see that method for why there and how failures are handled.
        D3D12 doesn't distinguish ShaderCategory subsets the way D3D11 does; any non-None request reloads
        every D3D12 pipeline (see D3D12PipelineState::ReloadAll). CSM/point-shadow shadow-CASTER PSOs
        (owned by D3D12ShadowMap/D3D12PointShadows, not D3D12PipelineState) are not yet part of this and
        keep whatever shader they were built with until the next full engine restart. */
    XRESULT ReloadShaders( ShaderCategory categories = ShaderCategory::All ) override;

    XRESULT CreateVertexBuffer( std::unique_ptr<GfxVertexBuffer>& outBuffer ) override;
    XRESULT CreateTexture( GfxTexture** outTexture ) override;
    XRESULT CreateTexture( std::unique_ptr<GfxTexture>& outTexture ) override;
    XRESULT CreateTexture(std::unique_ptr<D3D12Texture>& outTexture);

    XRESULT GetDisplayModeList( std::vector<DisplayModeInfo>* modeList, bool includeSuperSampling = false ) override;
    /** Presents the current backbuffer. Invoked at the end of OnEndFrame. */
    XRESULT Present() override;

    /** In-game world render entry (zCBspNodeRender hook). Draws the static world mesh (Phase 2). */
    XRESULT OnStartWorldRendering() override;

    /** Clears the present-pending guard so the backbuffer-readback path (savegame thumbnails) can
        force a world render mid-frame. Mirrors D3D11GraphicsEngineBase::ResetPresentPending. */
    void ResetPresentPending() override { m_PresentPending = false; }

    /** Draws the wrapped static world mesh. Phase-2 first-light: flat-shaded (screen-space derivative
        normal), depth-tested, no textures / no G-buffer — just the backbuffer + a depth target.
        `noTextures` is accepted for interface parity but currently always effectively true. */
    XRESULT DrawWorldMesh( bool noTextures = false ) override;

    /** Fog-color fill + Gothic's atmosphere solve (RenderSky). Runs at the top of the world pass, before
        the shadow prepare and the depth prepass, because RenderSkyIBL and the wetness/fog constants read
        what it computes. Sets m_SkyGeometryPending for DrawSky. */
    XRESULT PrepareSky();

    /** The sky's actual geometry (atmosphere dome or Gothic's fixed-function RenderSkyPre), submitted AFTER
        the opaque depth prepass so the far-plane-pinned sky is depth-rejected behind geometry instead of
        shading 2.6 screens' worth of fragments that get painted over. See the body for the ordering rules. */
    XRESULT DrawSky() override;

    /** Set by PrepareSky: false indoors (zCSkyControler_Indoor draws nothing) or on a closed frame. */
    bool m_SkyGeometryPending = false;

    BaseLineRenderer* GetLineRenderer() override;

    /** Draws one of D3D12LineRenderer's cached line lists (see D3D12LineRenderer.cpp). Public only because
        the line renderer reaches the engine through Engine::GraphicsEngine, not an owning back-pointer.
        screenSpace=false -> world-space, ViewProj-transformed, depth-tested against the finished scene;
        screenSpace=true  -> pre-transformed xyzrhw 2D overlay, no depth. */
    /** overlay: world space, but drawn over the scene without a depth test (editor gizmos). */
    void DrawLines( const std::vector<struct LineVertex>& lines, bool screenSpace, bool overlay = false );
    const std::string& GetGraphicsDeviceName() override { return m_DeviceCapabilities.DeviceDescription; }

    bool SupportsFrameGeneration() const override;
    Rhi::DlssFgState GetDlssFrameGenerationState() const override;
    void GetDlssFrameGenerationLimits( uint32_t& most, bool& dynamic ) const override;
    bool GetShownPictures( uint32_t& soFar ) const override;
    Rhi::DlssState GetDlssState() const override;
    void OnBeforeInput() override;
    bool SupportsAntiLag2() const override;
    bool SupportsReflex() const override;
    bool GetHdrOutputInfo( float& maxNits, float& minNits, float& maxFullFrameNits ) const override {
        if ( !m_HdrOutputActive ) return false;
        maxNits = m_HdrMonitorMaxNits;
        minNits = m_HdrMonitorMinNits;
        maxFullFrameNits = m_HdrMonitorMaxFullFrameNits;
        return true;
    }

    /** Native device for the D3D12 resource classes (D3D12Texture / D3D12VertexBuffer). */
    ID3D12Device* GetD3DDevice() const { return m_Rhi && m_Rhi->GetCaps().NativeAccess ? D3D12Rhi::NativeDevice( m_Rhi.Get() ) : nullptr; }
    /** The RHI device every renderer object is created through. */
    Rhi::Device* GetRhi() const { return m_Rhi.Get(); }

    /** Current frame-in-flight index (0..kBackBufferCount-1), stable for the whole frame. Used by
        D3D12VertexBuffer to pick which of its per-frame copies to write/bind for a dynamic (GPU-bound,
        CPU-updated-every-frame) buffer, so a frame N update can never race frame N-1's still-in-flight
        GPU reads of the same conceptual buffer (see D3D12VertexBuffer's dynamic-buffer ring). */
    UINT GetFrameIndex() const { return m_FrameIndex; }

    /** Asynchronously uploads CPU subresource data into a DEFAULT-heap resource using the dedicated
        copy queue, then defers the staging allocation lifetime until the copy-queue fence reaches the
        submitted value. The caller can then issue a direct-queue transition barrier once the copy has
        completed. */
    bool UploadTextureSubresources( Rhi::Resource* dst, const D3D12_SUBRESOURCE_DATA* subresources, UINT numSubresources,
        UINT firstSubresource = 0 );
    /** Any thread: uploads mips firstMip..firstMip+mipCount-1 of a 2D texture in strips through the pooled staging
        chunks, waiting for the GPU while those are full. False if `rows` failed; strips may be recorded then. */
    bool UploadTextureRows( Rhi::Resource* dst, UINT firstMip, UINT mipCount, const TextureRowSource& rows );
    /** Null unless the device has tier-2 tiled resources (D3D12 only for now). */
    const std::shared_ptr<D3D12TilePool>& GetTilePool() const { return m_TilePool; }
    /** Any thread: issued on the copy queue ahead of the next copy batch, so copies recorded after this call see it. */
    void QueueTileMapping( D3D12TileMapping mapping );
    /** Any thread: runs `job` on the main thread once the frame being recorded now has retired on the GPU. */
    void QueueAfterFrameRetired( std::move_only_function<void()> job ) { QueueCleanupJob( std::move( job ) ); }
    bool UploadBufferData( Rhi::Resource* dst, const void* srcData, UINT64 sizeInBytes ) {
        return UploadBufferData( dst, 0, srcData, sizeInBytes );
    }
    /** dstOffset variant, for filling one slice of a larger DEFAULT-heap buffer (the VOB arena). */
    bool UploadBufferData( Rhi::Resource* dst, UINT64 dstOffset, const void* srcData, UINT64 sizeInBytes );
    /** Integrated GPUs (UMA): a static buffer the GPU only reads after the CPU fills it. Created in GPU_UPLOAD memory
        when UseUmaDirectBufferWrites is on and the device is integrated, so the CPU fills it with WriteBufferDirect
        instead of a staging copy on the copy queue; `outDirect` says which heap it got. Otherwise (and if GPU_UPLOAD
        creation fails) a DEFAULT-heap buffer filled through UploadBufferData. Born in COMMON either way. */
    HRESULT CreateStaticBuffer( const D3D12_RESOURCE_DESC& desc, Microsoft::WRL::ComPtr<Rhi::Resource>& out, bool& outDirect );
    /** memcpy into a CPU-writable buffer from CreateStaticBuffer (outDirect). The range must not be read by work the
        GPU still has in flight; a fresh buffer or a retired range qualifies. */
    bool WriteBufferDirect( Rhi::Resource* dst, UINT64 dstOffset, const void* srcData, UINT64 sizeInBytes );
    bool InitCopyQueue();
    UINT64 GetCopyFenceValue() const { return m_CopyFenceValue; }
    void WaitForCopyFence( UINT64 fenceValue );
    /** The next copy-batch submit first waits for all direct-queue work submitted so far; for uploads into a
        resource the direct queue also writes (the VOB arena's morph refresh). */
    void CopyQueueWaitForDirectQueue() { m_CopyWaitsForDirect.store( true, std::memory_order_relaxed ); }

    /** Gothic's 2D/UI draw entry (menus, fonts, HUD). Uploads the transformed ExVertexStruct verts to
        a per-frame ring, binds the UI PSO + current texture + viewport constants, and draws. */
    XRESULT DrawVertexArray( ExVertexStruct* vertices, unsigned int numVertices, unsigned int startVertex = 0, unsigned int stride = sizeof( ExVertexStruct ) ) override;

    /** Gothic's D3D7 fixed-function vertex-buffer draw (DrawPrimitiveVB — sky dome, some HUD strips).
        Binds the game's Gothic_XYZRHW_DIF_T1_Vertex buffer straight off the IA using the FF_VB_LAYOUT
        UI pipeline variant (no readback/conversion), falling back to a ring snapshot only when the
        current frame's copy of the ring-buffered D3D7 buffer is stale. */
    XRESULT DrawScreenFade( void* camera ) override;
    XRESULT DrawVertexBufferFF( GfxVertexBuffer* vb, unsigned int numVertices, unsigned int startVertex, unsigned int stride = sizeof( ExVertexStruct ) ) override;

    /** Records the currently-bound diffuse texture for the next 2D draw (SetTexture -> BindToSlot). */
    void BindSurfaceTextures( int slot, GfxTexture* diffuse, GfxTexture* normalmap, unsigned int numTextures = 2 ) override;

    /** Tracks the active pixel shader ID set by the D3D7 FF layer / zBinkPlayer. D3D12 has no generic
        per-shader dispatch (unlike D3D11) — this is only consulted by DrawVertexArray to special-case
        PS_Video (Bink YUV playback); every other value keeps the normal FF/UI draw path. */
    XRESULT SetActivePixelShader( PShaderID shader ) override { m_ActivePixelShader = shader; return XR_SUCCESS; }

    /** Records a Y/U/V plane texture for the next PS_Video draw (zBinkPlayer's GfxTexture::BindToPixelShader(0/1/2)). */
    void SetVideoTextureSlot( int slot, GfxTexture* texture ) { if ( slot >= 0 && slot < 3 ) m_VideoTextures[slot] = texture; }

    /** Custom-font text (menu strings, subtitles). Builds glyph quads over the font atlas and routes
        them through the validated 2D/UI path (VS_TransformedEx + FF-stage PS + alpha blend). */
    void DrawString( std::string_view str, float x, float y, const zFont* font, zColor& fontColor ) override;

    /** Native 2D UI (D3D12UI2D.cpp): UIRenderer2D batches with bindless textures, one draw per blend class. */
    void DrawUI2D( std::span<const UIVertex2D> vertices, std::span<const UIBatch2D> batches, const UIItemFrame& items ) override;
    /** One item-preview batch (D3D12InventoryItems.cpp); leaves root sig, PSO, IA and viewport changed. */
    void DrawUIItems( const UIItemFrame& items, const UIBatch2D& batch );
    void OnInventoryVisualUsed( MeshVisualInfo* visual ) override;
    UINT GetUITextureIndex( GfxTexture* texture ) override;
    bool SupportsUI2D() const override;

    /** Marker scope on m_CmdList; empty outside an open frame, where the list may be closed. */
    GraphicsEventRecord RecordGraphicsEvent( GraphicsEventName region ) override;

    /** Render resolution; same split D3D11 has between m_scaledResolution and Resolution. */
    INT2 GetResolution() override { return m_Resolution; }
    /** Native swapchain/window size. */
    INT2 GetBackbufferResolution() override { return m_BackbufferResolution; }

    /** Allocates a persistent slot in the shader-visible SRV heap. Returns UINT_MAX if exhausted.
        Used by D3D12Texture to create its SRV once at load time. */
    UINT AllocateSrvSlot();
    /** The mip 0 size of the texture whose SRV is in `slot`; shaders see it from the next frame start on. Any thread. */
    void SetTextureSize( UINT slot, uint32_t width, uint32_t height );
    /** `count` adjacent slots for shaders that index from a base; never freed. UINT_MAX if exhausted. */
    UINT AllocateSrvRange( UINT count );
    void FreeSrvSlot( UINT slot );
    D3D12_CPU_DESCRIPTOR_HANDLE GetSrvCpuHandle( UINT slot ) const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetSrvGpuHandle( UINT slot ) const;

    void QueueSrvResourceForRelease( UINT slot, Microsoft::WRL::ComPtr<Rhi::Resource> resource );

    /*
     Defers release of a GPU resource until the GPU is provably done with the frames that may
        reference it (drained in MoveToNextFrame after that frame's fence). Unlike
        QueueSrvResourceForRelease it does NOT free an SRV slot — used when a texture recreates its
        backing resource (animated textures) but keeps its descriptor slot.
        */
    void QueueResourceForRelease( Microsoft::WRL::ComPtr<Rhi::Resource> resource );

    void OnAddVob(VobInfo* vi) override;
    XRESULT OnVobRemovedFromWorld( zCVob* vob ) override;
    void OnVobBecameDynamic( zCVob* vob ) override;
    void OnVobMoved( zCVob* vob ) override;
    // EngineLifetime listeners (any thread): drop every cache entry keyed by the dying object's address before
    // it is freed - the VOB arena, attachment/skeletal arenas, GpuScene, ray tracing and VisPick.
    void OnMeshInfoDestroyed( MeshInfo* mesh );
    void OnSkeletalMeshInfoDestroyed( SkeletalMeshInfo* mesh );
    void OnMeshVisualInfoDestroyed( MeshVisualInfo* visual );
    std::vector<uint64_t> m_LifetimeSubs;   // unsubscribed first thing in the destructor
    void OnLoadWorld() override;
    void OnVobsReset() override;
    void WaitForVobReaders() override { m_ShadowMap.WaitCascadeJobs(); }
    void OnWorldMeshesChanged() override;
    void OnWorldMeshReset() override;
void DrawVobSingle( VobInfo* vob, zCCamera& camera ) override;  // inventory item preview (GInventory), drawn straight onto the backbuffer
    void DrawVobSingle( SkeletalVobInfo* vob, zCCamera& camera ) override;  // same, for a skinned item visual
    D3D12MA::Allocator* GetAllocator() const { return m_Rhi && m_Rhi->GetCaps().NativeAccess ? D3D12Rhi::NativeAllocator( m_Rhi.Get() ) : nullptr; }

    /** Savegame-thumbnail / screenshot readback (MyDirectDrawSurface7::Lock's DDLOCK_READONLY hack).
        Re-tonemaps the just-rendered HDR scene into a CPU-readable 32bpp BGRA8 buffer at either 256x256
        (thumbnail) or full resolution. Caller owns *data (new[]'d) and must delete[] it. */
    void GetBackbufferData( bool thumbnail, byte** data, INT2& buffersize, int& pixelsize ) override;
    XRESULT OnKeyDown( unsigned int key ) override;
    void SaveScreenshot();

private:
    void QueueCleanupJob(std::move_only_function<void()> callback); // cleanup job runs after the calling frames fence value is completed.
    D3D12_CPU_DESCRIPTOR_HANDLE GetSrvCpuHandleLocked( UINT slot ) const; // caller holds m_SrvHeapMutex
    D3D12_GPU_DESCRIPTOR_HANDLE GetSrvGpuHandleLocked( UINT slot ) const; // caller holds m_SrvHeapMutex
    bool CreateSwapChain( INT2 size );
    /** D3D12 only: creates and drops a swapchain on a hidden window at the start of Init(). A failure means mismatched
        DLLs (dxgi.dll against d3d12.dll): shows an error box naming them and ends the game, no D3D11 fallback. */
    void RequireSwapChainSupport();
    bool CreateFrameResources();      // RTV heap + allocators + command list + fence + event
    bool CreateSrvHeap();             // shader-visible CBV_SRV_UAV heap for texture SRVs
    bool CreateMaterialFxTable();     // MaterialFx.h entries behind the fixed SRV slot kMaterialFxTableSlot
    bool CreateTextureSizeTable();    // PackSize per SRV slot behind the fixed slot kTextureSizeSlot
    void UploadTextureSizes();        // the slots changed since the last frame; frame start only
    void UploadMaterialFxTable();     // this frame's entries, copied before any draw when they changed; frame start only
    // UI/Particle/Decal pipeline creation now lives in m_Pipelines (CreateUI/CreateParticle/CreateDecal); the
    // GetOrCreate* blend-key PSO caches moved there too. GPU ring buffers + the decal quad VB stay in the engine.
    bool CreateUIVertexBuffers();     // per-frame dynamic (upload-heap) vertex ring buffers
    bool CreateLineVertexBuffers();   // per-frame dynamic (upload-heap) debug-line vertex ring buffers
    bool CreateWhiteTexture();        // 1x1 white fallback (untextured colored 2D draws)
    bool CreateDepthBuffer( INT2 size ); // R32_TYPELESS depth target + DSV(D32) + SRV(R32) (reversed-Z world rendering)
    bool CreateSceneColorTarget( INT2 size ); // R16F HDR scene-color RT (+RTV +SRV) the 3D passes render into; recreated on resize
    void BindSceneColorTarget();      // transition HDR RT -> RENDER_TARGET (if needed) + bind it (+ depth) as the world-pass RTV
    // Scene depth state: `access` is DEPTH_WRITE or the read a pass needs. Reads are served by m_DepthReadState
    // unless `exact`. SceneDepthTransition fills `out` and returns false when no barrier is needed.
    bool SceneDepthTransition( D3D12_RESOURCE_STATES access, Rhi::ResourceTransition& out, bool exact = false );
    void TransitionSceneDepth( D3D12CmdList& cmdList, D3D12_RESOURCE_STATES access, bool exact = false );
    // Scene color state, exact: SceneColorTransition fills `out` and returns false when it is already in `state`.
    bool SceneColorTransition( D3D12_RESOURCE_STATES state, Rhi::ResourceTransition& out,
        D3D12_BARRIER_SYNC syncAfter = Rhi::kBarrierSyncUnspecified );
    void TransitionSceneColor( D3D12CmdList& cmdList, D3D12_RESOURCE_STATES state,
        D3D12_BARRIER_SYNC syncAfter = Rhi::kBarrierSyncUnspecified );
    // The finished scene the post passes read (bloom, exposure, tonemap): the TAA result while one is kept, else the scene color
    UINT FinalSceneSrvSlot() const { return m_TaaResult ? m_TaaResultSrvSlot : m_SceneColorSrvSlot; }
    bool FinalSceneTransition( D3D12_RESOURCE_STATES state, Rhi::ResourceTransition& out,
        D3D12_BARRIER_SYNC syncAfter = Rhi::kBarrierSyncUnspecified );
    void TransitionFinalScene( D3D12CmdList& cmdList, D3D12_RESOURCE_STATES state,
        D3D12_BARRIER_SYNC syncAfter = Rhi::kBarrierSyncUnspecified );
    uint32_t ImportSceneColor( class D3D12RenderGraph& graph );   // RGResourceHandle tracked by m_SceneColorState
    uint32_t ImportSceneDepth( class D3D12RenderGraph& graph );   // tracked by m_DepthState, reads widen to m_DepthReadState
    D3D12_CPU_DESCRIPTOR_HANDLE SceneDsv() const;   // the read-only view while the depth is in a read state
    void ResolveSceneToBackBuffer();  // tonemap the HDR scene onto the display target, then rebind it for the 2D UI
    void RecordDisplayResolve( class D3D12RenderGraph& graph, bool newImage );
    void ShowWorldImage();
    void ShowPreviousWorldImage() override;

    // --- Render-resolution scaling (RendererSettings.ResolutionScalePercent) ---------------------------------
    static INT2 ComputeRenderResolution( INT2 backbufferSize );        // backbuffer * ResolutionScalePercent
    static float ComputeMipLodBias( INT2 renderSize, INT2 displaySize );
    bool ApplyMaterialSampler( float newBias, UINT newAnisotropy );  // the GPU must be idle; false = the old one stays
    bool CreateRenderResolutionTargets( INT2 renderSize );             // fatal only for depth/scene color
    void CreateDisplayResolutionTargets( INT2 displaySize );           // post-tonemap targets, all non-fatal
    void ApplyPendingResolutionScale();
    void ApplyPendingTextureFiltering();   // RendererSettings.AnisotropicFiltering, debounced like the render scale

    // --- AO resolution scaling (RendererSettings.AoResolution, D3D12 only) -----------------------------------
    // `renderSize` halved when AoResolution == Half, unchanged otherwise. Feeds CreateAOResources and
    // CreateGtaoResources - see D3D12AO.cpp/D3D12GTAO.cpp.
    static INT2 GetAoTargetResolution( INT2 renderSize );
    void ApplyPendingAoResolutionChange();   // picks up an ImGui/ini change to AoResolution, from OnBeginFrame

    // --- MSAA of the opaque scene (RendererSettings.MSAASamples, D3D12Msaa.cpp) ------------------------------
    UINT SupportedMsaaSamples( UINT wanted ) const;
    void ApplyPendingMsaaChange();
    bool IsBuildingPipelines() const override;
    bool CreateMsaaTargets( INT2 size, UINT samples, bool vis );
    void ReleaseMsaaTargets();
    void InvalidateMsaaPipelines();
    bool BeginMsaaPhase();
    void EndMsaaPhase();
    D3D12VisResolve* SceneVisResolve() const { return m_MsaaPhase ? m_MsaaVisResolve.get() : m_VisResolve.get(); }
    /** The pipelines of the opaque scene passes: the multisampled set between BeginMsaaPhase and EndMsaaPhase. */
    D3D12PipelineState& ScenePipes() { return m_MsaaPhase ? *m_MsaaPipelines : m_Pipelines; }

    // --- Targets that only exist while a setting reads them (D3D12OptionalTargets.cpp) -----------------------
    enum EOptionalTarget : uint32_t {
        OPT_AO = 1u << 0,       // AO mask + blur scratch
        OPT_GTAO = 1u << 1,     // XeGTAO's working depth
        OPT_MOTION = 1u << 2,   // velocity, normals, visibility buffer
        OPT_TAA = 1u << 3,
        OPT_SSGI = 1u << 4,
        OPT_DISPLAY_CORRECTION = 1u << 5,   // the frame's target while brightness/contrast are not at 1.0
    };
    uint32_t WantedOptionalTargets() const;          // from the settings alone, so it can't change inside a frame
    void CreateOptionalTargets( uint32_t targets );  // GPU idle; a failed one is not retried before the next resize
    void ReleaseOptionalTargets( uint32_t targets ); // GPU idle
    void UpdateOptionalTargets();                    // from OnBeginFrame
    uint32_t m_OptionalTargets = 0;                  // created (or tried)
    uint32_t m_OptionalUnusedFrames = 0;

    // --- Real HDR display output (ST.2084 scanout) ---------------------------------------------------------
    // Decided once at Init from RendererSettings.HDR_Monitor + what DXGI reports about the adapter's outputs;
    // fixed for the process lifetime, because the display-buffer format is baked into every display-space PSO.
    // Tonemap.hlsl's b0 (8 root constants). HdrOutput switches the PS off the SDR operators and onto the
    // display-referred highlight roll-off; DisplayHeadroom is the panel's peak in paper-white units.
    struct TonemapRootConstants {
        float Exposure; float LumWhite; UINT ToneMapMode; UINT HdrOutput;
        float DisplayHeadroom;
        // Dynamic-exposure controls (RendererSettings.AutoExposure*), see MakeTonemapConstants.
        float MiddleGray; float AutoExposureStrength; float AutoExposureMin;
        float AutoExposureMax;
        // RendererSettings.BrightnessValue / .GammaValue — D3D11 applies these in its final swapchain blit.
        float Brightness; float Gamma;
        // Bloom folded into the resolve (RenderBloom): the pyramid's final level, added before exposure. 0 = none.
        float BloomIntensity; UINT BloomIndex;
        // Shaders/include/AutoExposure.h: dark-scene boost limit, _SUB fog zone light at the camera
        float AutoExposureDarkCap; float SubCamera; UINT _pad;
    };
    static constexpr UINT kTonemapRootConstantCount = sizeof( TonemapRootConstants ) / sizeof( UINT );
    TonemapRootConstants MakeTonemapConstants( bool hdrOutput, bool applyDisplayCorrection ) const;

    void   DetectHdrOutputCapability();     // fills m_HdrOutputActive + the luminance metadata (best effort)
    void   ApplySwapChainColorSpace();      // SetColorSpace1(G2084/P2020) + SetHDRMetaData; clears m_HdrEncodePQ on refusal
    bool   CreateHdrDisplayTarget( INT2 size );  // FP16 extended-sRGB composite target (+RTV +SRV); recreated on resize
    void   EncodeHdrDisplay( D3D12_CPU_DESCRIPTOR_HANDLE target );
    void   EncodeHdrDisplayToBackBuffer();  // final fullscreen PQ encode into the swapchain (called from Present)
    float  GetHdrMaxBrightnessNits() const; // the roll-off ceiling: monitor metadata or the user's override
    float  GetHdrPaperWhiteNits() const;    // nit level 1.0 in the display buffer maps to (clamped to the ceiling)
    // The target every "display space" pass renders into: the swapchain backbuffer normally, or m_HdrDisplay
    // when real HDR output is up. Both rest in RENDER_TARGET for the whole frame, so callers that copy out of
    // and back into it (SMAA, sharpen) need no special-casing.
    Rhi::Resource*             GetDisplayTarget() const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetDisplayRtv() const;
    // World/DepthPrepass/Vob pipeline creation now lives in m_Pipelines (CreateWorld/CreateDepthPrepass/CreateVob).
    void DrawDepthPrepass( bool lateWorld = false );   // opaque world-mesh depth before the lit passes; late = the GPU world's second phase
    bool CreateLightCullBuffers( INT2 size ); // per-resolution clustered light-grid UAV buffer (rebuilt on resize)
    void DispatchLightCulling();      // dispatch the clustered light cull (writes the per-cluster mask grid)
    // Vob pipeline creation now lives in m_Pipelines.CreateVob (buffers stay: CreateVobInstanceBuffers).
    bool CreateVobInstanceBuffers();  // per-frame dynamic (upload-heap) VOB instance ring buffers
    void UploadFrameVobInstances();   // snapshot visible VOB instances into the ring ONCE (prepass + color share it)
    // Shadow-caster instance upload. ringSlot selects this pass's private slice of the shadow instance ring
    // (cascade index, or kRainInstanceRingSlot) — see m_ShadowVobInstanceBuffer. Because the slice and its
    // cursor are private to the slot, this is safe to call from a cascade's worker thread; it touches no
    // shared engine state beyond the read-only g_vobInfoVisualIndexToVisualInfo lookup.
    bool UploadVobs(const std::vector<RenderBucket>& vobs, std::vector<FrameVobUpload>& uploads, UINT ringSlot);
    void DrawVobDepthPrepass();       // lay down instanced VOB depth (alpha-clipped) into the Forward+ prepass
    XRESULT DrawVobsInstanced();      // collect visible VOBs + draw each visual instanced (textured)
    void DrawAlphaRims();             // SoftAlphaEdges: blends the below-cutoff texels of the alpha-tested world and VOB runs
    // Set a lit draw's per-material bindless normal/ORM indices (b6 root consts). matRootParam = 10 (world/VOB
    // root sig) or 12 (skeletal). Call once per material change, right after binding its diffuse SRV.
    void BindMaterialMaps( class zCTexture* tex, UINT matRootParam, const MaterialInfo* info = nullptr );
    // Bindless variant: same b6 block plus the diffuse SRV heap slot as the third constant. Used by the
    // skeletal passes, whose root signature carries no diffuse descriptor table.
    void BindMaterialMaps( class zCTexture* tex, UINT matRootParam, UINT diffuseSlot, const MaterialInfo* info = nullptr );
    void ResolveMaterialMapSlots( class zCTexture* tex, UINT* outNormalOrm, const MaterialInfo* info = nullptr ) const;
    bool CreateLightBuffer();         // per-frame point-light structured buffers (Forward+ MVP: brute-force)
    void BuildFrameLightBuffer();     // (re)fill this frame's light buffer from the collected visible lights
    void BindFrameLights( UINT srvParam = 3, UINT countParam = 4, UINT gridParam = 5 );   // light SRV(t1)+LightCB root CBV+cluster-mask(t2); (3,4,5)=world/decal, (4,5,6)=skeletal, (5,6,7)=grass
    struct LightCBData {   // HLSL LightCB (include/LightCB.hlsl)
        UINT LightCount, NumTilesX, LimitLightIntensity, PointShadowDynIndex, RtShadowMaskIndex;
        float ProjA, ProjB, NearZ, FarZ;
        UINT LightGridStride;
    };
    static constexpr UINT kLightCbStride = 256;   // root-CBV alignment
    static constexpr UINT kLightCbSlots = 64;     // distinct LightCB values per frame
    bool CreateLightConstantBuffer();
    D3D12_GPU_VIRTUAL_ADDRESS AllocLightCb( const LightCBData& cb );   // per-frame ring slot for these values
    void DrawWaterSurfaces() override; // draw water peeled out of the opaque world pass (scrolled UV, blended)
    // Skeletal (animated NPC/monster) pipeline creation now lives in m_Pipelines.CreateSkeletal (root sig + lit +
    // depth-prepass PSOs). The per-frame skeletal CB ring stays here:
    bool CreateSkeletalConstantBuffers(); // per-frame dynamic (upload-heap) skeletal CB ring (instance + bones)
    // Once/frame anim update + upload bone/inst CBs + attachment instances (pre-cull).
    // cullFrustum / sphereCenter+sphereRange are mutually exclusive: the cascades cull against the CASCADE
    // frustum (a caster invisible to the player can still cast a visible shadow), point lights against the
    // LIGHT's sphere. shadowCascade >= 0 routes the records into that cascade's list, -2 into the
    // point-shadow scratch lists, else the main-view ones. The per-vob upload itself stays cached once per
    // frame (g_SkelUploadCache) however many cull passes touch the vob.
    // Beyond this camera distance an .MMS node attachment stops morphing and renders as its undeformed rest
    // mesh. Same threshold D3D11 uses (GothicAPI.cpp's `dist < 1000`).
    static constexpr float kMorphMeshMaxDistance = 1000.0f;
    // cascadeCount > 1 (only valid with shadowCascade >= 0) switches to the MULTI-cascade mode: cullFrustum is
    // read as an ARRAY of cascadeCount frusta (i.e. D3D12ShadowMap::CascadeFrusta()) and each prepared vob is appended to
    // every cascade list whose frustum it intersects. One pass over the registered skeletal-vob list instead of
    // kShadowCascades passes — and, more importantly, it keeps every Gothic-touching part of the skeletal
    // preparation (animation update, morph meshes, texani, bone palette, ring uploads) on the main thread while
    // the cascades themselves are culled/recorded concurrently.
    // collectGhosts: reroute ghost vobs (GetVisualAlpha()) into GothicAPI::TransparencyVobs instead of dropping
    // them, so DrawGhostVobs draws them later. ONLY the main-view animated-skeletal call passes true — it is the
    // D3D12 stand-in for the reroute D3D11 does in GothicAPI::DrawWorldMeshNaive (:1394), which this backend
    // never calls. Shadow callers must leave it false: ghosts cast no shadows on either backend.
    // playerFocusVob: the interact/melee-focus highlight vob (see ComputeSkeletalFocusVob in D3D12Scene.cpp).
    // skipSceneMobs: leave out MOBs the GPU scene draws as snapshots (SkeletalVobInfo::InGpuScene) in this view.
    void PrepareFrameSkeletals( std::vector<SkeletalVobInfo*>& vobs, const Frustum* cullFrustum = nullptr, int shadowCascade = -1,
        const DirectX::XMFLOAT3* sphereCenter = nullptr, float sphereRange = 0.0f, UINT cascadeCount = 1,
        bool collectGhosts = false, const zCVob* playerFocusVob = nullptr, bool skipSceneMobs = false );
    /** Baked light under a skeletal vob: the default lightmap colour indoors, else the ground polygon's lightStat. */
    static float4 SkeletalGroundLight( zCVob* vob );
    void DrawSkeletalDepthPrepass();  // lay down skeletal base + node-attachment depth into the Forward+ prepass
    void DrawSkeletalColor();         // draw the collected skeletal base meshes + node attachments (post-cull, lit)
    // Turn this frame's g_FrameSkelDraws/g_FrameAttachDraws into the two main-view ExecuteIndirect argument
    // buffers both skeletal passes submit (T9). See CreateSkeletalIndirect / SkeletalDrawCommand below.
    void BuildSkeletalDrawCommands();
    void LogSkeletalInstancing( std::chrono::steady_clock::time_point buildStart );   // -GPUSKELINSTLOG
    bool CreateParticleInstanceBuffers(); // per-frame dynamic (upload-heap) particle instance ring
    XRESULT DrawParticleEffects();    // collect visible PFX (backend-neutral) + draw billboards, blended over the scene
    bool CreateDecalInstanceBuffers(); // per-frame dynamic (upload-heap) decal instance ring
    bool CreateDecalQuadVB();         // shared unit-quad VB (6 verts) consumed by the m_Pipelines.Decal PSOs
    // Draw the visible decals (blood, arrows, sprites) as instanced camera/surface-aligned quads. lighting=true
    // = the opaque/alpha-test pass (depth-write, drawn with the opaque geometry); lighting=false = the
    // transparent pass (per-material blend, depth-read-only, drawn over the finished scene). Mirrors D3D11's
    // two-pass DrawDecalList; preserves the received back-to-front order (painter's algorithm, no batching).
    void DrawDecalList( const std::vector<zCVob*>& decals, bool lighting );
    // Ghost/transparency VOBs (invisible-potion/fade items — GothicAPI::TransparencyVobs, populated every frame
    // by CollectVisibleVobs' GetVisualAlpha() branch). Mirrors D3D11's GothicAPI::DrawTransparencyVobs (unlit
    // diffuse sample, alpha *= per-vob GhostAlpha). Drawn by DrawGhostRun; DrawTransparencyQueue clears the
    // list unconditionally, so it cannot leak.
    void DrawVegetation();    // GVegetationBox instanced grass cards (own PSO — see D3D12PipelineState::CreateGrass)
    // Grass in the Forward+ DEPTH PREPASS. Runs from the prepass block, after the skeletal draws. Its whole
    // purpose is the AO mask: RenderSSAO builds that from the prepass depth, so without this a grass pixel
    // would sample the occlusion of the terrain BEHIND the blade and the blades would cast none of their own.
    // It also gives grass true prepass velocity/normals instead of FillCameraVelocity's depth reprojection.
    //
    // HARD RANGE LIMIT, independent of OutdoorSmallVobDrawRadius: the prepass rasterizes every blade a second
    // time, and at distance the cards are sub-pixel alpha-test noise whose AO contribution is invisible while
    // the fill cost is not. Beyond it grass is simply absent from the mask and reads the terrain's AO, which is
    // the pre-existing behaviour and barely noticeable at that distance.
    static constexpr float kVegetationPrepassRange = 7500.0f;
    void DrawVegetationDepthPrepass( bool beyondRange = false );   // true: depth only, the boxes past the range (EndMsaaPhase)
    // The per-frame GrassCB (b1). Built ONCE per frame and pushed identically by the prepass, the CSM caster
    // and the lit pass — every grass VS derives its swayed world position from these, so a pass that saw a
    // different G_Time would place the blade somewhere else and z-fight against the prepass' own depth.
    struct GrassCBData { float Time; float WindStrength; float HeroAffectStrength; float PrevTime; XMFLOAT3 PlayerPosWS; float _pad1; };   // _pad1 = Vegetation.hlsl's G_DrawKey, set per box by the prepass
    GrassCBData MakeGrassConstants() const;

    // Binds every frame-constant root argument of World.RootSig (b0 ViewProj, b1 fog, the Forward+ light
    // SRV/count, the CSM CB + array, the point-shadow cubes, the SSAO mask index). Shared by the lit world
    // mesh and the lit quad marks — anything drawing through World.RootSig after another root signature was
    // bound must call this first.
    void BindWorldFrameRootState( const DirectX::XMFLOAT4X4& viewProj );

    // Gothic FX geometry — quad marks and poly strips (D3D12Fx.cpp). Quad marks are LIT (they reuse
    // World.hlsl's PSMain through World.RootSig); the MUL/MUL2 marks and the poly strips are unlit through
    // the small Fx.hlsl pipeline, matching which shader each D3D11 pass binds.
    bool CreateFxVertexBuffers();     // per-frame dynamic (upload-heap) vertex ring for the poly-strip geometry
    // zCQuadMark decals (blood splatter, spell ground marks). Split in two exactly like D3D11: the opaque /
    // additive / alpha-blended marks draw with the opaque decals (depth-write on), while MUL/MUL2 marks are
    // deferred to DrawMQuadMarks and drawn with the transparent decals (depth-write off).
    // Both blend classes go through DrawQuadMarkRun; MUL/MUL2 is no longer deferred to a second pass.
    // Mesh-shaped particle effects (zCParticleFX emitters with visShpType 5, e.g. swarms of solid debris).
    // Called back from GothicAPI::DrawParticlesSimple, i.e. from inside DrawParticleEffects.
    void DrawFrameParticleMeshes( std::unordered_map<zCVob*, std::unique_ptr<MeshVisualInfo>>& progMeshes ) override;
    // Weapon/spell trails + lightning flashes: DrawPolyStripRun, one dynamic-ring batch per texture.
    // Bink cutscene YUV quad (zBinkPlayer.cpp) — DrawVertexArray's PS_Video special case. Same pre-transformed
    // vertex ring as the FF/UI path, but binds m_VideoTextures[0..2] through Video.RootSig/PSO instead.
    XRESULT DrawVideoVertexArray( ExVertexStruct* vertices, unsigned int numVertices, unsigned int startVertex, unsigned int stride );
    // Copies vertex bytes into the current frame's 2D/UI upload ring; false (logged once) when it overflows.
    bool AllocateUIVertices( const void* vertices, unsigned int bytes, D3D12_GPU_VIRTUAL_ADDRESS& outGpuVA );
    // Shared tail of DrawVertexArray/DrawVertexBufferFF: UI PSO for Gothic's tracked FF state + binds + draw.
    // ffVbLayout picks the native Gothic_XYZRHW_DIF_T1_Vertex layout/VS over the ExVertexStruct one.
    XRESULT SubmitUIDraw( const D3D12_VERTEX_BUFFER_VIEW& vbv, unsigned int numVertices, unsigned int startVertex, bool ffVbLayout );
    bool AcquireBackBufferRTVs();     // (re)fetch swapchain buffers + build their RTVs
    bool ResizeSwapChain( INT2 size );
    void WaitForGpuIdle() override;   // full CPU/GPU flush (used on resize / teardown)
    void MoveToNextFrame( UINT64 currentFenceValue, uint64_t submittedOrdinal );   // advance, wait for next allocator

    /** CPU-blocks on m_Fence reaching `value`, but bounded + diagnosed instead of WaitForSingleObject(INFINITE).
        A direct-queue Signal that never *executes* (the queue is stuck on the copy-fence cross-queue Wait, or
        the frame's command list faulted) is not recoverable by TDR — the game just freezes with no log at all.
        Every kFenceWaitTimeoutMs of no progress this logs the site, the target/completed fence values, the copy
        fence's state (the only blocking primitive on our direct queue) and the device-removed reason, then keeps
        waiting. Returns false if it gave up because the device is gone. */
    bool WaitOnFrameFence( UINT64 value, const char* site );
    /** Before every direct-queue submit of frame work: waits for the previous frame when m_SerializeSubmits. */
    void WaitPreviousFrameIfSerialized();
    static constexpr DWORD kFenceWaitTimeoutMs = 2000;

    /** Dumps DRED auto-breadcrumbs (+ the CPU-side scope context recorded alongside them) to Log.txt,
        shows the player a message box with the removed-reason code, then terminates the process. Called
        from every path that observes the device is gone (Present() returning DXGI_ERROR_DEVICE_REMOVED,
        and WaitOnFrameFence giving up) so a lost device is never silently swallowed. */
    [[noreturn]] void HandleDeviceRemoved( HRESULT removedReason, const char* context );

    /** One log line with the free and largest free 32-bit address space (see AddressSpace.h). */
    void LogAddressSpace( const char* stage, bool hostMemory = true );
    /** Every 30 presents: logs when free address space reached a new low, 128 MiB below the last line. */
    void PollAddressSpace();
    uint64_t m_AddressSpaceLowWater = UINT64_MAX;
    uint32_t m_AddressSpacePollFrame = 0;

    void InitGpuScopeMarkers();

    bool m_SaveScreenshotNextFrame = false;   // set by the numpad hotkey, served at the end of the frame

    // Mid-frame synchronous flush for GetBackbufferData: closes + executes the currently-recorded m_CmdList
    // and blocks until the GPU has consumed it, then Resets the same allocator/list so recording can
    // continue for the rest of the frame. Unlike Present()/MoveToNextFrame() this does NOT transition the
    // backbuffer to PRESENT and does NOT advance m_FrameIndex — callers must restore whatever RTV/viewport/
    // heap state subsequent draws expect (see RestoreFrameRenderTarget).
    void FlushCommandListSync();
    // Rebinds the swapchain backbuffer (+ depth) as the active render target with the full-resolution
    // viewport/scissor and shader-visible SRV heap — mirrors the tail of OnBeginFrame. Used after
    // FlushCommandListSync() leaves the command list freshly Reset with nothing bound.
    void RestoreFrameRenderTarget();

    // The RHI device; owns the native device and the memory allocator. Declared before every resource member
    // so it is destroyed after them: an allocation must not outlive its allocator.
    Microsoft::WRL::ComPtr<Rhi::Device> m_Rhi;
    Rhi::Backend m_Api = Rhi::Backend::D3D12;
    bool m_SceneEnabled = true;   // false only on Vulkan when InitScene failed: menus and UI still run
    void CreateDisplayOnlyPipelines();
    bool InitScene();

    Microsoft::WRL::ComPtr<Rhi::Swapchain>        m_SwapChain;
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap>   m_RtvHeap;   // kBackBufferMax swapchain RTVs + 1 HDR scene-color RTV
    UINT m_RtvDescriptorSize = 0;

    // HDR scene-color pipeline (Phase 3): the 3D world passes render into m_SceneColor (R16F, values >1 allowed —
    // sun + additive point lights no longer clip), then ResolveSceneToBackBuffer tonemaps it into the swapchain.
    Microsoft::WRL::ComPtr<Rhi::Resource>       m_SceneColor;           // R16G16B16A16_FLOAT, resolution-sized
    D3D12_CPU_DESCRIPTOR_HANDLE                  m_SceneColorRtv = {};    // RTV heap slot kBackBufferMax
    UINT m_SceneColorSrvSlot = UINT_MAX;                                  // SRV read by the tonemap resolve
    D3D12_RESOURCE_STATES m_SceneColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;   // exact; see SceneColorTransition
    // Which RTV format/target DrawVertexArray is currently rendering into — true while the HDR scene-color
    // target is bound (BindSceneColorTarget, i.e. during OnStartWorldRendering incl. DrawSky), false once
    // ResolveSceneToBackBuffer/OnBeginFrame bind the swapchain backbuffer for the later 2D UI/HUD draws.
    bool m_ColorTargetIsHDR = false;
    // Tonemap pipeline (RootSig/PSO/blobs) now lives in m_Pipelines.Tonemap; exposure is read live from
    // Engine::GAPI->GetRendererState().RendererSettings.Exposure in ResolveSceneToBackBuffer (player-tunable).

    // --- Real HDR display output ---------------------------------------------------------------------------
    // When active, the whole post-scene chain (tonemap resolve -> Gothic's 2D UI/HUD -> SMAA -> sharpen ->
    // ImGui) composites into m_HdrDisplay instead of the swapchain. That buffer holds EXTENDED-sRGB values in
    // paper-white units (see kHdrDisplayFormat), which is why none of those passes needed an HDR variant: they
    // keep their SDR shaders and blend in the same perceptual space as before. EncodeHdrDisplayToBackBuffer
    // does the one ST.2084/Rec.2020 conversion at the very end of the frame.
    bool m_HdrOutputActive = false;   // HDR_Monitor && an HDR10-capable output was found; fixed after Init
    bool m_HdrEncodePQ = false;       // the swapchain accepted the G2084 colour space (else: SDR passthrough)
    float m_HdrMonitorMaxNits = 0.0f;          // DXGI_OUTPUT_DESC1::MaxLuminance (0 = nothing reported)
    float m_HdrMonitorMinNits = 0.0f;          // DXGI_OUTPUT_DESC1::MinLuminance
    float m_HdrMonitorMaxFullFrameNits = 0.0f; // DXGI_OUTPUT_DESC1::MaxFullFrameLuminance
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_HdrDisplay;        // kHdrDisplayFormat, resolution-sized
    D3D12_CPU_DESCRIPTOR_HANDLE                 m_HdrDisplayRtv = {};   // RTV heap slot kBackBufferMax+3
    UINT m_HdrDisplaySrvSlot = UINT_MAX;                                // read bindlessly by HdrEncode.hlsl

    // --- Shader hot-reload --------------------------------------------------------------------------------
    // Coalesced request bitmask: ReloadShaders() only ORs into this (see its header comment) — never touches
    // the GPU or m_Pipelines directly, so calling it any number of times in a frame (a spammed ImGui button,
    // several settings toggles) is always safe and collapses to exactly one recompile pass.
    ShaderCategory m_PendingShaderReload = ShaderCategory::None;
    // A reload rebuilds the pipeline set as a copy on worker threads while the live one keeps rendering (see
    // ApplyPendingShaderReload).
    enum class ReloadStage { Idle, Building };
    ReloadStage m_ReloadStage = ReloadStage::Idle;
    std::unique_ptr<D3D12PipelineState> m_PendingPipelines;   // owned by the pipeline thread until m_PipelineBuildDone
    std::unique_ptr<D3D12VisResolve> m_PendingVisResolve;     // likewise; built against m_PendingPipelines, null with the resolve off
    std::thread m_PipelineBuildThread;
    std::atomic<bool> m_PipelineBuildDone{ false };
    bool m_PipelineBuildOk = false;
    std::vector<std::string> m_PipelineFailedFatal, m_PipelineFailedOptional;
    void FinishPipelineSwap();
    // Runs the coalesced request, if any: called once per frame from OnBeginFrame, at the same checkpoint
    // TriggerResize()'s pending resize is applied — after the previous frame's command list is
    // Closed+Executed+Presented (nothing is mid-recording) and before this frame's allocator Reset, so it is
    // safe to fully stall the GPU here. See the .cpp for the flush + rollback-on-fatal-failure sequence.
    void ApplyPendingShaderReload();
    void RebuildRootSignatureDependents();   // after ReloadAll: caster PSOs + command signatures

    Microsoft::WRL::ComPtr<Rhi::Resource>         m_BackBuffers[kSwapchainImageMax];
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap>   m_BackBufferRtvHeap;   // one RTV per swapchain image
    UINT m_SwapChainImageCount = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE BackBufferRtv( UINT index ) const {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_BackBufferRtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>( index ) * m_RtvDescriptorSize;
        return rtv;
    }
    Microsoft::WRL::ComPtr<Rhi::CommandAllocator> m_CmdAllocators[kBackBufferMax];
    // The frame's direct command list, behind the engine-wide redundant-state filter (RHI/RhiCmdList.h).
    // Reads exactly like the ComPtr it replaces (`m_CmdList->Foo()`, `.Get()`, `if (!m_CmdList)`), but every
    // PSO / root-signature / root-argument / IA / RS / OM bind now goes through the shadow first.
    D3D12CmdList m_CmdList;

    Microsoft::WRL::ComPtr<Rhi::Fence> m_Fence;
    UINT64 m_FenceValues[kBackBufferMax] = {};
    HANDLE m_FenceEvent = nullptr;
    UINT   m_FrameIndex = 0;   // frame slot (0..kBackBufferCount-1): indexes every per-frame GPU ring; render-thread-only
    UINT   m_BackBufferIndex = 0;   // swapchain image being rendered; NOT the frame slot

    // Copy-queue upload path (the device copy queue, asynchronous to the main direct queue).
    Microsoft::WRL::ComPtr<Rhi::Fence> m_CopyFence;
    UINT64 m_CopyFenceValue = 0;
    HANDLE m_CopyFenceEvent = nullptr;
    std::atomic<UINT64> m_LastDirectSignal{ 0 };     // latest m_Fence value signalled on the direct queue
    // Mid-frame submits (SubmitRecordedCommandsAndReopen) signal their own fence: m_Fence only moves at frame end,
    // so without it GpuCaughtUp() would call the queue idle while an earlier split of this frame still runs.
    Microsoft::WRL::ComPtr<Rhi::Fence> m_SplitFence;
    std::atomic<UINT64> m_LastSplitSignal{ 0 };
    // Pascal-and-older NVIDIA (D3D12): the previous frame must be done before the next is submitted (see Init).
    bool m_SerializeSubmits = false;
    std::atomic<bool>   m_CopyWaitsForDirect{ false };
    // Fixed at Init: integrated device + GPU_UPLOAD heap + UseUmaDirectBufferWrites. See CreateStaticBuffer.
    bool                m_UmaDirectBufferWrites = false;
    bool m_TearingSupported = false;

    /** DXGI frame-latency waitable handle (DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT),
        set up once in CreateSwapChain. Survives ResizeBuffers (same flag, same handle) - only
        closed in the destructor. See GetFrameLatencyWaitableObject(). */
    HANDLE m_FrameLatencyWaitableObject = nullptr;

    // --- Batched copy-queue uploader ---
    // A CacheIn burst can load dozens-hundreds of textures in a single frame. Doing a
    // CreateCommandList + ExecuteCommandLists + Signal + cross-queue Wait *per texture* (the old
    // path) was the cause of the massive CacheIn stutter / black frames: hundreds of the most
    // expensive D3D12 API calls on the game thread, plus a render-queue stall gated on the whole
    // copy burst draining. D3D11 shows none of this because its driver memcpies into managed staging
    // and folds the GPU copy into the normal command stream. To mirror that, all uploads in a burst
    // now record CopyTextureRegion/CopyBufferRegion into ONE open copy command list and submit ONCE
    // — at frame end (Present), on GPU-idle, or when the accumulated upload bytes cross a threshold
    // (bounds VA use during no-Present world-load bursts). Command allocator+list objects are
    // recycled by fence, so steady-state streaming creates ~0 new command lists.
    Microsoft::WRL::ComPtr<Rhi::CommandAllocator>    m_CopyBatchAllocator;
    Microsoft::WRL::ComPtr<Rhi::CommandList> m_CopyBatchList;
    bool   m_CopyBatchOpen = false;   // m_CopyBatchList is Reset+recording with >=1 queued copy
    UINT64 m_CopyBatchBytes = 0;      // upload bytes accumulated in the currently open batch
    std::atomic<uint32_t> m_CopyBatchWriters{ 0 };   // uploaders still filling staging space of the open batch
    std::vector<Microsoft::WRL::ComPtr<Rhi::Resource>>      m_CopyBatchUploadResources;  // "
    std::vector<D3D12TileMapping>                           m_PendingTileMappings;       // guarded by m_CopyQueueMutex
    std::shared_ptr<D3D12TilePool>                          m_TilePool;
    std::vector<Microsoft::WRL::ComPtr<Rhi::Resource>>      m_CopyBatchDestResources;    // copy targets, see PendingCopyRelease::DestResources

    // --- Pooled staging memory for buffer uploads ---
    // Creating a throwaway UPLOAD resource per upload cost one D3D12MA::CreateResource each (~0.1ms
    // measured), which *doubled* the allocator cost of every static vertex/index buffer: a mesh costs
    // VB + IB + shadow-IB, so a weapon/head attachment popping in fired ~10 CreateResource calls where
    // 5 were pure staging overhead. Small copies now bump-allocate out of persistently-mapped chunks
    // that are recycled by fence, so steady-state streaming creates zero upload resources. Uploads
    // larger than a chunk still fall back to a dedicated resource.
    struct StagingChunk {
        Microsoft::WRL::ComPtr<Rhi::Resource>      Resource;
        uint8_t* MappedPtr = nullptr;   // persistently mapped; in capture-friendly mode only while a batch fills it
        UINT64   Capacity = 0;
        UINT64   Offset = 0;            // bump pointer; reset when the chunk returns to the free list
    };
    static constexpr UINT64 kStagingChunkSize = 4ull * 1024 * 1024;
    static constexpr size_t kMaxStagingChunks = 8;   // hard cap on 32-bit VA held by the pool (32 MB)

    std::vector<StagingChunk> m_FreeStagingChunks;      // idle, GPU is done reading them
    std::vector<StagingChunk> m_CopyBatchStagingChunks; // in use by the currently open batch
    size_t m_LiveStagingChunks = 0;                     // free + in-batch + pending, up to the cap
    uint64_t m_StagingLastUse = 0;                      // GetTickCount64 of the last pooled upload

    struct PendingCopyRelease {
        UINT64 FenceValue = 0;
        UINT64 Bytes = 0;   // staging bytes this batch holds until FenceValue completes
        std::vector<Microsoft::WRL::ComPtr<Rhi::Resource>>      UploadResources;
        // The copy DESTINATIONS (texture/VB/IB being filled). The batch's command list references them,
        // and the batch lives on the copy queue — completely outside the frame-fence deferral that
        // guards D3D12Texture/D3D12VertexBuffer destruction. Gothic can create a visual and evict it
        // again before the batch is even flushed, so without this reference the destination is
        // final-released while a copy that reads/writes it is still queued.
        std::vector<Microsoft::WRL::ComPtr<Rhi::Resource>>      DestResources;
        std::vector<StagingChunk> StagingChunks;   // returned to m_FreeStagingChunks, not freed
        Microsoft::WRL::ComPtr<Rhi::CommandAllocator> CopyAllocator;
        Microsoft::WRL::ComPtr<Rhi::CommandList> CopyCommandList;
    };
    std::deque<PendingCopyRelease> m_PendingCopyReleases;
    UINT64 m_CopyBytesInFlight = 0;   // sum of m_PendingCopyReleases[].Bytes

    // Free-list of (allocator,list) pairs whose copies have completed on the GPU — recycled by
    // BeginCopyBatch instead of re-creating command objects each burst.
    struct CopyCmdObjects {
        Microsoft::WRL::ComPtr<Rhi::CommandAllocator>    Allocator;
        Microsoft::WRL::ComPtr<Rhi::CommandList> List;
    };
    std::vector<CopyCmdObjects> m_FreeCopyCmdObjects;

    std::mutex m_CopyQueueMutex; // Protects the open batch, the copy queue submit, and the pending/free lists

    void ReleaseCompletedCopyResources( UINT64 fenceValue );
    bool BeginCopyBatch();            // ensures m_CopyBatchList is open (recycles or creates cmd objects). Caller holds m_CopyQueueMutex.
    void FlushTextureUploadsLocked(); // submits the open batch (1 Execute+Signal+Wait). Caller holds m_CopyQueueMutex.

    /** Bump-allocates 'size' bytes of persistently-mapped UPLOAD space charged to the currently open
        copy batch. Returns false when the request is bigger than a chunk or the pool is at its cap —
        the caller then falls back to a dedicated upload resource. `keepChunks` chunks are left to other callers. Caller holds m_CopyQueueMutex and has
        already opened the batch. ('alignment' exists so the texture path can ask for the 512-byte
        D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT its placed footprints require.) */
    bool AcquireStagingSpaceLocked( UINT64 size, UINT64 alignment,
        Rhi::Resource** outResource, UINT64* outOffset, uint8_t** outCpuPtr, size_t keepChunks = 0 );
    /** Copies `rows` rows from `src` to row `firstRow` of a subresource. `whole` is that subresource's footprint. */
    bool UploadTextureStrip( Rhi::Resource* dst, UINT subresource, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& whole, UINT64 rowBytes,
        UINT firstRow, UINT rows, const uint8_t* src, size_t srcPitch );

public:
    /** Submits any pending batched texture/buffer uploads to the copy queue and inserts the single
        cross-queue wait on the direct queue. Called before the frame's graphics execute (Present),
        before a mid-frame sync (thumbnail readback), and before GPU-idle. Cheap no-op when nothing
        is queued. */
    void FlushTextureUploads();
private:

    // RENDER (internal) resolution: everything the 3D scene draws into, up to the tonemap resolve.
    INT2  m_Resolution = {};
    // NATIVE swapchain/window size: swapchain, HDR display target, every post-tonemap pass, 2D UI, ImGui.
    INT2  m_BackbufferResolution = {};
    // Last ResolutionScalePercent the render targets were built for (D3D11's s_oldResolutionScalePercent).
    int   m_AppliedResolutionScalePercent = 100;
    int   m_PendingResolutionScalePercent = 0;   // value currently being waited out (0 = nothing pending)
    int   m_ResolutionScaleStableFrames = 0;
    static constexpr int kResolutionScaleDebounceFrames = 6;
    // Last RendererSettings.AoResolution the AO resources were built for. No debounce needed (unlike
    // ResolutionScalePercent) - it's a discrete combo box, not a per-drag-frame slider.
    AoResolutionScale m_AppliedAoResolution = AoResolutionScale::Full;
    float m_AppliedMipLodBias = 0.0f;   // of the material sampler
    UINT  m_AppliedAnisotropy = 16;
    int   m_PendingAnisotropy = 0;      // 0 = nothing pending
    int   m_AnisotropyStableFrames = 0;
    // Requested resolution (TriggerResize just stores it here — m_NewResolution itself lives on
    // BaseGraphicsEngine, shared with D3D11's identical deferral). Applied at the very start of the
    // NEXT OnBeginFrame — never mid-frame — so the resize always runs while the command list is
    // closed/idle (no open recording to disrupt), instead of the old per-frame-cleanup-ring deferral
    // which could stall for an unbounded number of frames waiting for m_FrameIndex to cycle back to
    // the slot the request landed in, and would leave stale null DSV/UAV bindings in the meantime.
    bool  m_SwapChainReady = false;
    bool  m_FrameOpen = false;        // true between OnBeginFrame and OnEndFrame
    bool  m_OffFrame = false;         // frame opened by BeginOffFrameRender (thumbnail between frames)
    XRESULT OpenFrame();              // OnBeginFrame body after pacing: reset list, bind + clear the display target
    float m_ClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; // black — the 2D UI draws over it

    // --- 2D / UI draw path (Gothic menus, fonts, HUD) ---
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> m_SrvHeap;         // shader-visible CBV_SRV_UAV heap (texture SRVs)
    UINT m_SrvDescriptorSize = 0;
    UINT m_SrvHeapCapacity = 0;
    UINT m_SrvAllocated = 0;                                        // bump allocator (no free-list yet)
    std::vector<UINT> m_FreeSrvSlots; // Recycled descriptor indices
    // The heap's last slot, kept out of the allocator: Shaders/D3D12/include/MaterialFx.hlsl reads it directly.
    static constexpr UINT kMaterialFxTableSlot = 65535;
    // The two below it belong to D3D12HeapCheck (Shaders/D3D12/include/HeapCheck.hlsl), reserved whether it runs or not.
    // Below those, the static-light far field's per-vertex buffer (Shaders/D3D12/include/FarField.hlsl).
    static constexpr UINT kFarFieldVertexSlot = 65532;
    // Below that, the per-material map table: StructuredBuffer<uint2> by diffuse slot (Shaders/D3D12/include/MaterialMaps.hlsl).
    static constexpr UINT kMaterialMapsSlot = 65531;
    // Below that, the mip feedback buffer: RWByteAddressBuffer, one uint per heap slot (D3D12MipFeedback.h).
    static constexpr UINT kMipFeedbackSlot = 65530;
    // Below that, the world vertices' wave sources (MaterialFx::GetWorldWaveSources, Shaders/D3D12/include/MaterialFx.hlsl).
    static constexpr UINT kWorldWaveSourceSlot = 65529;
    // Below that, every texture's mip 0 size by SRV slot (SetTextureSize, Shaders/D3D12/include/TextureSize.hlsl).
    static constexpr UINT kTextureSizeSlot = 65528;
    static constexpr UINT kReservedTopSlots = 8;
    static constexpr UINT kMaterialMapsNone = 0xFFFFFFFFu;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_MaterialFxTable;    // DEFAULT, MaterialFx::Entry[kMaxSlots]
    Microsoft::WRL::ComPtr<Rhi::Resource> m_MaterialFxUpload;   // UPLOAD, one table per frame in flight
    uint8_t* m_MaterialFxUploadPtr = nullptr;
    bool m_MaterialFxTableWritten = false;   // false until the first copy replaced the undefined initial contents
    Microsoft::WRL::ComPtr<Rhi::Resource> m_TextureSizes;         // DEFAULT, one PackSize per heap slot
    Microsoft::WRL::ComPtr<Rhi::Resource> m_TextureSizesUpload;   // UPLOAD, one table per frame in flight
    uint32_t* m_TextureSizesUploadPtr = nullptr;
    bool m_TextureSizesWritten = false;
    // Guarded by m_SrvHeapMutex: textures are created off the main thread
    std::vector<uint32_t> m_TextureSizeMirror;
    UINT m_TextureSizeDirtyBegin = 0, m_TextureSizeDirtyEnd = 0;   // slots changed since the last upload

    // Guards m_SrvAllocated + m_FreeSrvSlots. AllocateSrvSlot() is called from D3D12Texture::CreateSRV,
    // which (once MT texture loading is re-enabled) can run on a Gothic resource-manager worker thread
    // concurrently with the render thread reading slots every draw via GetSrvCpuHandle/GetSrvGpuHandle,
    // and with FreeSrvSlot() running from a per-frame cleanup callback. Held only across the vector/
    // counter bookkeeping (+ the single CreateShaderResourceView "clear" write in FreeSrvSlot, which
    // targets a private CPU-visible descriptor slot the render thread's own draws don't write to) — an
    // uncontended lock here is a few tens of ns, negligible next to a draw call.
    mutable std::mutex m_SrvHeapMutex;

    // General-purpose pooled render targets (mirrors D3D11's TexturePool — see D3D12TexturePool.h).
    // No longer used by D3D12RenderGraph (see D3D12AliasedTextureArena below), but kept as a standalone
    // utility for non-graph pooled needs. Declared after the SRV free-list above (and everything that
    // manages it) so a pooled target's SRV slot is freed before that bookkeeping is torn down at shutdown.
    D3D12TexturePool m_TexturePool;

    // D3D12RenderGraph's transient-texture backing store (see D3D12AliasedTextureArena.h / D3D12RenderGraph.h)
    // — aliases non-overlapping-lifetime transient textures into one shared heap via placed resources.
    // Not wired into a live pass yet; see D3D12RenderGraph.h for why and for the intended first consumer.
    // Same declaration-order reasoning as m_TexturePool above.
    D3D12AliasedTextureArena m_AliasArena;

    // Loads + compiles the backend's HLSL from Shaders\D3D12\*.hlsl at runtime (DXC/SM6.6, zFILE_VDFS).
    D3D12ShaderBackend m_ShaderBackend;

    // Owns per-pass root signatures + PSOs + shader blobs (creation extracted from this monolith).
    D3D12PipelineState m_Pipelines;

    // MSAA (D3D12Msaa.cpp). m_MsaaPipelines is null while MSAA is off or its set is being built.
    D3D12ShaderBackend m_MsaaShaderBackend;                     // compiles with GD_MSAA
    std::unique_ptr<D3D12PipelineState> m_MsaaPipelines;
    std::unique_ptr<D3D12PipelineState> m_MsaaPending;          // owned by m_MsaaBuildThread until m_MsaaBuildDone
    std::thread m_MsaaBuildThread;
    std::atomic<bool> m_MsaaBuildDone{ false };
    bool m_MsaaBuildOk = false;
    UINT m_MsaaBuildSamples = 0;                                // being built, 0 = none
    UINT m_MsaaApplied = 1;                                     // the setting last acted on, 0 = rebuild
    bool m_MsaaPhase = false;
    bool m_MsaaVisPhase = false;                                // ...whose prepass wrote m_MsaaVis (VisBufferResolve)
    bool m_MsaaVisApplied = false;                              // m_MsaaApplied was built with the visibility buffer resolve
    std::unique_ptr<D3D12VisResolve> m_MsaaVisResolve, m_MsaaVisResolvePending;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_MsaaVis;            // R32G32_UINT draw keys, only with the resolve
    D3D12_CPU_DESCRIPTOR_HANDLE m_MsaaVisRtv = {};              // RTV heap slot kBackBufferMax+13
    UINT m_MsaaVisSrvSlot = UINT_MAX;
    bool m_MsaaVisReadable = false;
    bool m_MsaaReadable = false;                                // both targets rest shader-readable between EndMsaaPhase and the next frame
    bool m_MsaaSceneReady = false;                              // this frame's opaque scene was drawn multisampled
    float m_SceneFill[4] = {};                                  // PrepareSky's clear colour
    Microsoft::WRL::ComPtr<Rhi::Resource> m_MsaaColor, m_MsaaDepth;
    D3D12_CPU_DESCRIPTOR_HANDLE m_MsaaRtv = {}, m_MsaaDsv = {};
    UINT m_MsaaColorSrvSlot = UINT_MAX, m_MsaaDepthSrvSlot = UINT_MAX;

    // The 2D/UI root sig + shaders + blend/depth PSO cache now live in m_Pipelines.UI. The vertex ring stays here.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_UIVertexBuffer[kBackBufferMax]; // persistently-mapped upload ring
    uint8_t* m_UIVertexBufferPtr[kBackBufferMax] = {};
    UINT m_UIVertexBufferCapacity = 0;
    UINT m_UIVertexBufferOffset = 0;                               // reset each OnBeginFrame
    bool m_UIOverflowLogged = false;

    // Debug/editor line ring (D3D12LineRenderer). Same persistently-mapped per-frame upload ring pattern as
    // the UI vertex ring above; the line PSOs/root sig live in m_Pipelines.Lines.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_LineVertexBuffer[kBackBufferMax];
    uint8_t* m_LineVertexBufferPtr[kBackBufferMax] = {};
    UINT m_LineVertexBufferCapacity = 0;
    UINT m_LineVertexBufferOffset = 0;                             // reset each OnBeginFrame
    bool m_LineOverflowLogged = false;

    // Poly-strip vertex ring (D3D12Fx.cpp). Same persistently-mapped per-frame upload ring pattern; the strip
    // geometry is rebuilt on the CPU every frame (GothicAPI::CalcPolyStripMeshes), so it can't live in a
    // static VB the way quad marks do. D3D11 instead grows one shared TempPolysVertexBuffer on demand.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_FxVertexBuffer[kBackBufferMax];
    uint8_t* m_FxVertexBufferPtr[kBackBufferMax] = {};
    UINT m_FxVertexBufferCapacity = 0;
    UINT m_FxVertexBufferOffset = 0;                               // reset each OnBeginFrame
    bool m_FxOverflowLogged = false;

    std::unique_ptr<D3D12Texture> m_WhiteTexture;         // 1x1 white fallback for untextured draws
    std::unique_ptr<D3D12Texture> m_BlackTexture;         // 1x1 black fallback for untextured draws
    // One 1x1 ORM texture per selectable default roughness (AO 1, rough = DefaultRoughness::ForStep(i),
    // metal 0), all created up front by CreateWhiteTexture. Materials Gothic ships with no _FX/_ORM map —
    // most of them — are handed one of these bindlessly, and the shader can't be given a scalar instead
    // (MatOrmIndex is an SRV slot), hence a texture per step rather than a uniform. Never freed: FreeSrvSlot
    // skips all of them, same as the white/black fallbacks.
    std::unique_ptr<D3D12Texture> m_DefaultOrmTextures[DefaultRoughness::kNumSteps];
    // SRV slot of the currently selected one. Resolved once per frame in OnBeginFrame rather than per
    // material: the command builders read it thousands of times a frame, and the cascade builds read it
    // from worker threads, so it must not move mid-frame. UINT_MAX until the textures exist.
    UINT m_DefaultOrmSrvSlot = UINT_MAX;
    /** SRV heap slot of the default ORM texture for this frame's DefaultMaterialRoughness setting. */
    UINT GetDefaultOrmSrvSlot() const { return m_DefaultOrmSrvSlot; }
    /** The default-ORM slot for a material without a map: its per-material roughness step if set, else the global one. */
    UINT DefaultOrmSlotFor( const MaterialInfo* info ) const;
    /** Re-resolves m_DefaultOrmSrvSlot from RendererSettings.DefaultMaterialRoughness. Frame-start only. */
    void RefreshDefaultOrmSlot();
    std::unique_ptr<D3D12Texture> m_DistortionTexture;    // distortion2.dds — wet-ground normal fallback (see LoadDistortionTexture)
    bool LoadDistortionTexture();                         // one-time, non-fatal load (mirrors LoadSmaaTextures)

    GfxTexture* m_CurrentTexture = nullptr;                        // diffuse bound for the next 2D draw
    PShaderID m_ActivePixelShader = PShaderID::PS_FixedFunctionPipe; // see SetActivePixelShader
    GfxTexture* m_VideoTextures[3] = {};                           // Y/U/V planes bound for the next PS_Video draw
    D3D12_VIEWPORT m_CurrentViewport = {};                        // pixel-space viewport (drives transform + RSSetViewports)
    D3D12_RECT     m_CurrentScissor = {};

    // --- 3D world mesh path (Phase 2 first-light: flat-shaded, depth-tested, no G-buffer) ---
    // slot 0 = scene depth, 1 = preview depth, 2 = read-only scene depth
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> m_DsvHeap;
    Microsoft::WRL::ComPtr<Rhi::Resource>       m_DepthBuffer;     // R32_TYPELESS (DSV D32_FLOAT / SRV R32_FLOAT), reversed-Z
    UINT m_DsvDescriptorSize = 0;
    UINT m_DepthSrvSlot = UINT_MAX;   // R32_FLOAT SRV of m_DepthBuffer
    // Readers leave the depth in m_DepthReadState; writers and the end of the 3D frame take it back to DEPTH_WRITE.
    static constexpr D3D12_RESOURCE_STATES kDepthReadState = D3D12_RESOURCE_STATE_DEPTH_READ
        | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES m_DepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    D3D12_RESOURCE_STATES m_DepthReadState = kDepthReadState;   // + COPY_SOURCE on D3D12; Vulkan has no layout for both

    // Native-resolution depth for the inventory-item preview (DrawVobSingle), which draws onto the display
    // target after the resolve — a bound DSV must match its RTV's size. D3D11's m_SwapchainDepthStencilBuffer.
    // Built lazily and only while the render scale is != 100%.
    Microsoft::WRL::ComPtr<Rhi::Resource>       m_PreviewDepthBuffer;
    INT2 m_PreviewDepthSize = {};
    bool m_PreviewDepthFailed = false;   // creation failed once — don't retry every preview draw
    D3D12_CPU_DESCRIPTOR_HANDLE GetPreviewDsv();   // {0} = none usable, caller skips the draw

    // World root sig + lit world-mesh PSO/blobs now live in m_Pipelines.World (RootSig/PSO/VsBlob/PsBlob).
    // That RootSig is the shared anchor bound by the VOB/skeletal/shadow-caster/point-shadow draws too.

    // ---- GPU-driven world mesh (P2.11): ExecuteIndirect + bindless diffuse. The per-material draws of BOTH the
    // depth prepass and the color pass are collapsed into ONE ExecuteIndirect each, over a per-frame command
    // buffer built once from the shared visible-section set (BuildWorldDrawCommands). One command = per-material
    // b6 { normal, orm, diffuse } bindless indices (root consts @ param 10) + DrawIndexedArguments. This removes
    // the thousands of per-draw SetGraphicsRootDescriptorTable + DrawIndexedInstanced calls (the ~70%-of-pass CPU
    // cost) and the duplicate BSP walk. The UPLOAD arg ring stays in GENERIC_READ (which includes INDIRECT_ARGUMENT).
    struct WorldDrawCommand {                       // 10 DWORDs = 40 bytes; MUST match the command signature layout
        uint32_t MatNormalIndex;
        uint32_t MatOrmIndex;
        uint32_t MatDiffuseIndex;
        float    MatNormalStrength;                 // 1.0 for a real normalmap; DEFAULT_NOISE_NORMALMAP_STRENGTH (0.10)
                                                      // when MatNormalIndex is the rain-distortion fallback (see BuildWorldDrawCommands)
        uint32_t DrawKey;                           // b6[4] visibility-buffer draw key (VisDrawKey), 0 outside the main view
        D3D12_DRAW_INDEXED_ARGUMENTS Draw;          // IndexCountPerInstance, InstanceCount, Start*, BaseVertex, StartInstance
    };
    static constexpr UINT kMaxWorldDrawCommands = 16384;
    static constexpr UINT64 kWorldDrawArgsOffset = offsetof( WorldDrawCommand, Draw );
    // DrawIndexed only, over a WorldDrawCommand list (args offset by kWorldDrawArgsOffset); the rest of the command is
    // the WORLD_CMD stream. Per-draw root constants cost a lot more than a plain multi-draw on D3D12, and Vulkan has none.
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_WorldCmdSig;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_WorldDrawArgs[kBackBufferMax]; // persistently-mapped UPLOAD ring
    uint8_t* m_WorldDrawArgsPtr[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_WorldDrawArgsGpu[kBackBufferMax] = {};
    UINT m_WorldDrawCount = 0;                       // commands built this frame (shared by both world passes)
    // Alpha-test partition. BuildWorldDrawCommands orders the command set so [0, m_WorldOpaqueDrawCount)
    // needs NO alpha cutout and the rest does. The depth prepass submits the prefix through a PS-less PSO
    // (double-rate Z); the color pass draws it depth-EQUAL without clip (World.OpaquePSO).
    UINT m_WorldOpaqueDrawCount = 0;
    // Set by DrawDepthPrepass once it submitted this frame's world commands; DrawWorldMesh's EQUAL run needs it.
    bool m_WorldPrepassDrawn = false;
    // This frame's VOB, skeletal and attachment prepasses wrote the visibility buffer (D3D12VisResolve).
    bool m_VobPrepassVis = false, m_SkelPrepassVis = false, m_AttachPrepassVis = false;
    // Coalesced mirror of the opaque prefix, appended PAST m_WorldDrawCount so the color pass' view of the
    // ring is untouched. The wrapped world index buffer is packed section-major, so a visible section's
    // opaque materials form one contiguous index run, and with no pixel shader bound their per-material b6
    // constants are dead — so those N commands become one DrawIndexed. Only the depth-only submits may use
    // it. 0 = not built this frame (no ring tail room), callers fall back to the per-material prefix.
    UINT m_WorldDepthMergedFirst = 0;
    UINT m_WorldDepthMergedCount = 0;
    unsigned int m_WorldDrawnIndices = 0;            // total indices in this frame's command set (triangle counter)
    bool m_WorldDrawArgsOverflowLogged = false;
    bool CreateWorldIndirectSignature();
    bool CreateWorldIndirect();                      // command signature + per-frame arg ring (once, at init)
    void BuildWorldDrawCommands();                   // collect visible sections + fill arg ring (once/frame, pre-prepass)
    // Merges the opaque world commands in `opaque` (sorted in place) into the fewest DrawIndexed commands
    // covering the EXACT same index ranges, written to `out`. Shared by BuildWorldDrawCommands and
    // D3D12ShadowMap::CullCascade. Returns the merged count, or 0 if `out` could not hold the result.
    static UINT CoalesceWorldDepthCommands( std::vector<WorldDrawCommand>& opaque,
        WorldDrawCommand* out, UINT outCapacity );

    // ---- Alpha-blended world-mesh surfaces (D3D12Transparency.cpp) — port of D3D11's
    // DrawMeshInfoListAlphablended. BuildWorldDrawCommands peels these out of the opaque command set into
    // g_FrameWorldTransparency (D3D12EngineCommon.h) and sorts them back-to-front; the pass draws them with
    // the material's own blend mode after the opaque scene + water, then re-lays their depth for the fog.
    // MT_Portal (G1 forest portals) and MT_WaterfallFoam are peeled by material TYPE into their own lists
    // and drawn as extra sub-passes with their own pixel shaders — same three-list split D3D11 has.
    static bool IsWorldMeshAlphaBlended( zCMaterial* mat );   // "does this material belong in that list?"
    void DrawWorldTransparencyRun( std::span<const TransparentItem> items,
        EWorldTransparencyVariant variant );                  // one run out of the transparency queue
    // Per run, since the queue interleaves kinds that bind their own root signature. False = cannot draw.
    bool BindWorldTransparencyFrameState();
    void DrawWorldTransparencyDepthOnly();                    // depth re-lay, once, after the whole replay

    // ---- The frame's sorted transparency queue (D3D12Transparency.cpp). Collect fills the backend-neutral
    // TransparencyQueue from this frame's per-kind lists and sorts it back-to-front; Draw replays it,
    // batching maximal same-kind runs. Payloads are indices into this backend's own arrays.
    void CollectTransparencyQueue();
    void DrawTransparencyQueue();
    // Who in this frame's collected transparency reads the backdrop copy (the gamma-space add, TF_MODE_ADD), plus
    // the kinds that never do, for -BACKDROPLOG. After the collect.
    struct BackdropReaders {
        uint32_t WorldAdd = 0;      // world transparency sections with an ADD alpha func
        uint32_t WaterEnv = 0;      // water sections with an env-map stage (drawn additive)
        uint32_t VobAdd = 0;        // additive alpha VOB batches
        uint32_t StripAdd = 0;      // poly strips with an ADD material
        uint32_t ParticleAdd = 0;   // ADD buckets/mesh emitters the last particle pass drew with a visible particle
        uint32_t Decals = 0, QuadMarks = 0, StripsOther = 0;   // queued, but their shaders never read it
        bool Any() const { return WorldAdd || WaterEnv || VobAdd || StripAdd || ParticleAdd; }
    };
    BackdropReaders CountBackdropReaders() const;
    void LogBackdropDecision( const BackdropReaders& readers, bool skipEnabled, bool copied );
    // ADD particle buckets / mesh emitters the last DrawParticleEffects drew with at least one particle that takes the
    // gamma-space add (particles collect after the capture, so the next frame decides by these). Starts conservative.
    uint32_t m_ParticleAddCount = 1;
    std::vector<std::string> m_ParticleAddNames;   // -BACKDROPLOG: the first few of them, "vob|texture@metres"
    static bool BackdropLogEnabled();
    void NoteParticleAddReader( zCVob* source, const zCTexture* texture, float distance = -1.0f, const XMFLOAT3* center = nullptr );
    // After DrawParticlesSimple: notes every ADD emitter of this frame's buckets whose visible particles (alpha past the
    // 1/255 add, not black, non-zero size) have bounds inside the particle draw's view (its own view-projection)
    void CountParticleAddReaders( const std::map<zCTexture*, std::vector<struct ParticleInstanceInfo>>& particles,
        const std::map<zCTexture*, struct ParticleRenderInfo>& info );
    void DrawGhostRun( std::span<const TransparentItem> items );
    void DrawDecalRun( std::span<const TransparentItem> items );
    // This frame's visible decals (GetVisibleDecalList), collected once by the opaque decal pass and reused by
    // CollectTransparencyQueue, which empties it again when m_FrameDecalsReady drops: the raw zCVob pointers never
    // outlive the frame they were collected in, so no member keeps them (see tools/check_engine_pointers.py).
    static std::vector<zCVob*>& FrameDecals();
    bool m_FrameDecalsReady = false;
    void DrawQuadMarkRun( std::span<const TransparentItem> items );
    void DrawPolyStripRun( std::span<const TransparentItem> items );
    void DrawVobAlphaRun( std::span<const TransparentItem> items );

    // ---- Blended instanced VOBs (cobwebs, hanging cloth) — port of D3D11's DrawFrameAlphaMeshes.
    // BuildVobDrawCommands peels every VOB material with a BLEND/ADD alpha func out of the opaque
    // ExecuteIndirect set into g_FrameVobAlpha (D3D12EngineCommon.h); DrawVobAlphaRun above replays them unlit
    // and blended, depth-tested but never depth-writing, in transparency-queue order.

    // ---- GPU-driven instanced VOBs (P2.12): ExecuteIndirect + bindless diffuse + the VOB mega-buffer arena.
    //
    // Every static VOB sub-mesh lives in ONE DEFAULT-heap vertex buffer + ONE index buffer (D3D12VobArena),
    // so a command carries no buffer views at all: the mesh is BaseVertexLocation/StartIndexLocation inside
    // the shared pair and StartInstanceLocation covers the single instance buffer. Each pass therefore binds
    // the IA once — the presence of VBV/IBV arguments is what makes a command an IA state change, and 560 of
    // those per pass was the dominant VOB cost. See D3D12VobArena.h.
    //
    // Diffuse goes bindless (b6.MatDiffuseIndex root const). Wind min/max height (per-visual) rides as a
    // 2-const partial write into b4 @ offset 4; the frame-global wind fields are set once before the
    // ExecuteIndirect. Built ONCE per frame and consumed by both the depth prepass and the color pass; the
    // CSM cascades and rain shadowmap build their own sets over the same arena. Arg-member order MUST match
    // the command signature's pArgumentDescs order (b6 consts, b4 consts, draw).
    // A static VOB material's bindless slots and draw class, shared by BuildVobDrawCommands and D3D12GpuScene.
    struct VobMaterial {
        uint32_t Diffuse, Normal, Orm;   // Orm carries the backlit class
        bool     TextureReady;           // no texture, or it is cached in
        bool     AlphaTested;
        bool     Blended;                // BLEND/ADD: DrawVobAlphaMeshes draws it, never the opaque set
    };
    VobMaterial ResolveVobMaterial( const MeshKey& key, const std::string& visualName, bool cacheIn, bool resolveMaps ) const;
    struct WorldMaterial {
        uint32_t Normal, Orm, Diffuse;   // Orm carries the backlit class
        float    NormalStrength;
        bool     AlphaTested;
        bool     TextureReady;           // no texture, or it is cached in
    };
    // A world mesh material's bindless slots, without the wet-ground normal fallback (WetNormalFallback).
    WorldMaterial ResolveWorldMaterial( const MeshKey& key, bool cacheIn ) const;
    // While it rains, materials without a normal map perturb with this slot and strength; UINT32_MAX = dry.
    void WetNormalFallback( uint32_t& slot, float& strength ) const;
    // The main view's GPU world cull, before the depth prepass.
    void CullGpuWorldMain();
    void CullGpuWorldLate();   // two-phase: the main view's clusters not drawn early, against the Hi-Z of the early depth

    struct VobDrawCommand {                          // 64 bytes; all members 4-byte, no GPUVA alignment to keep
        uint32_t MatNormalIndex;                     // @0  b6.x  (0xFFFFFFFF = no normal map)
        uint32_t MatOrmIndex;                        // @4  b6.y  (default ORM slot when no _FX)
        uint32_t MatDiffuseIndex;                    // @8  b6.z  bindless diffuse (alpha clip + albedo)
        float    MatAlpha = 1.0f;                    // @12 b6.w  Vob.hlsl's MatAlpha (read by the blended PS only)
        uint32_t DrawKey;                            // @16 b6[4] visibility-buffer draw key (VisDrawKey)
        float    WindMinHeight;                      // @20 b4[4] per-visual bbox.min.y
        float    WindMaxHeight;                      // @24 b4[5] per-visual bbox.max.y
        // The pulled VS adds these to SV_VertexID / SV_InstanceID, which exclude the draw's bases (root param 15, b10).
        // VertexBase mirrors Draw.BaseVertexLocation. InstanceBase mirrors Draw.StartInstanceLocation, except that a
        // GPU-culled far run sets kVobFarRunBit and names the LAST element of its visual's block (CSPatchArgs packs the
        // far survivors backward from there, and rewriting root arguments on the GPU would escape the Vulkan CPU replay).
        uint32_t VertexBase;                         // @28 b10.x
        uint32_t InstanceBase;                       // @32 b10.y
        D3D12_DRAW_INDEXED_ARGUMENTS Draw;           // @36 (20 bytes) — ends the indirect arguments at @56
        // --- Past the end of the command signature's arguments. ExecuteIndirect reads the args packed from
        // offset 0 and only requires ByteStride to COVER them, so trailing fields are free per-command payload
        // for our own compute passes. VisualIndex tells CSPatchArgs which per-visual surviving-instance count
        // to write into Draw.InstanceCount; 0xFFFFFFFF = "leave the CPU's count alone" (not GPU-culled).
        uint32_t VisualIndex;                        // @56
        // Which of the visual's two compacted instance runs this command draws; CSPatchArgs picks the
        // matching count + StartInstanceLocation from it.
        uint32_t LodBucket;                          // @60
    };
    static constexpr uint32_t kVobFarRunBit = 0x80000000u;   // VobVertexPull.hlsl kVobFarRun
    // Instance buffers a VS reads through a root SRV (the pulled VOB draws) after a GPU write: the IA read states plus NON_PIXEL_SHADER_RESOURCE.
    static constexpr D3D12_RESOURCE_STATES kVobInstanceRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    static constexpr uint32_t kLodBucketNear = 0;
    static constexpr uint32_t kLodBucketFar  = 1;
    // Separate caps: the main view now collects distance-only (360 degrees, GPU-culled) so it needs headroom,
    // while the CSM cascades still CPU-cull against their own frustum and keep the original budget — a shared
    // bump would multiply across 3 cascades x kBackBufferCount rings and cost real 32-bit address space.
    static constexpr UINT kMaxVobDrawCommands       = 16384;  // main view: visuals x materials x sub-meshes
    static constexpr UINT kMaxShadowVobDrawCommands = 8192;   // per shadow cascade; overflow logs + drops
    // Where the GPU-written VOB command lists (m_VobDrawArgsGpu, the GPU scene's main list) rest: drawn indirectly and,
    // for the VOB_CMD_STREAM pipelines, read as vertex slot 2 (include/VobCmdStream.hlsl).
    static constexpr D3D12_RESOURCE_STATES kVobArgsRestState = static_cast<D3D12_RESOURCE_STATES>(
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER );
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_VobDrawOnlyCmdSig;   // DrawIndexed only, stride 64 (VOB_CMD_STREAM)
    /** Binds a VobDrawCommand list as vertex slot 2 for the VOB_CMD_STREAM pipelines (include/VobCmdStream.hlsl). */
    void BindVobCmdStream( Rhi::Resource* args ) { BindVobCmdStream( m_CmdList, args, 0 ); }
    /** ...on any command list, from byte `offset` (a per-view region whose command indices count from there). */
    static void BindVobCmdStream( D3D12CmdList& cmdList, Rhi::Resource* args, UINT64 offset ) {
        const D3D12_VERTEX_BUFFER_VIEW vbv = { args->GetGPUVirtualAddress() + offset,
            static_cast<UINT>( args->GetDesc().Width - offset ), sizeof( VobDrawCommand ) };
        cmdList->IASetVertexBuffers( 2, 1, &vbv );
    }
    // Every static VOB sub-mesh in one DEFAULT-heap VB/IB pair — see D3D12VobArena.h. Filled from OnAddVob
    // (which fires per vob during world load, so the world is resident before the first frame) and flushed
    // once per frame at the top of UploadFrameVobInstances.
    std::unique_ptr<D3D12VobArena> m_VobArena;
    // Static VOBs as a persistent GPU table (D3D12GpuScene.h); active per frame when [Debug] GpuScene is on.
    std::unique_ptr<D3D12GpuScene> m_GpuScene;
    bool m_GpuSceneActive = false;
    // World mesh culled per view on the GPU (D3D12GpuWorld.cpp); decided once per frame in OnStartWorldRendering.
    std::unique_ptr<D3D12GpuWorld> m_GpuWorld;
    bool m_GpuWorldActive = false;
    bool m_GpuWorldTwoPhase = false;   // this frame's main view culls early + late (CULLING_PLAN.md stage 1)
    bool m_GpuWorldCones = false;      // ...and drops back-facing clusters (stage 2)
    // Skinned bodies (ExSkelVertexStruct) and node attachments (ExVertexStruct), requested by
    // PrepareFrameSkeletals and flushed right after the main view's prepare. See D3D12MeshArena.h.
    std::unique_ptr<D3D12MeshArena> m_SkelArena;
    std::unique_ptr<D3D12MeshArena> m_AttachArena;
    // Inline ray tracing (water reflections, shadow mask); null without ray queries or when neither shader built.
    std::unique_ptr<D3D12RayTracing> m_RayTracing;
    std::unique_ptr<D3D12GeometryStreams> m_GeometryStreams;       // bindless raw SRVs of every vertex resource
    std::unique_ptr<D3D12VertexPullSelfTest> m_VertexPullSelfTest; // one-shot SV_VertexID/InstanceID base check
    std::unique_ptr<D3D12VisGBuffer> m_VisGBuffer;   // normals and velocity from the visibility buffer (D3D12VisGBuffer.cpp)
    std::unique_ptr<D3D12VisPick> m_VisPick;   // editor picking from the visibility buffer (D3D12VisPick.cpp)
    std::unique_ptr<D3D12VisOutline> m_VisOutline;   // the editor's selection outline (D3D12VisOutline.cpp)
    std::unique_ptr<D3D12VisResolve> m_VisResolve;   // opaque world shaded from the visibility buffer (D3D12VisResolve.cpp)
    // Latched once per frame in OnStartWorldRendering (after the stream table refresh): the pulled pipelines exist and the
    // world VB is in the stream table. Every world and VOB pass of the frame reads it, so prepass and lit pass agree.
    // m_WorldVbSlot = the world VB's heap index = the stream table's base.
    bool m_VertexPullWorld = false;
    UINT m_WorldVbSlot = UINT_MAX;
    // World tessellation latch (OnStartWorldRendering): main-view world prepass + lit opaque pass use the patch PSOs.
    bool m_WorldTessActive = false;
    Rhi::PipelineState* WorldTessPick( Rhi::PipelineState* flat, Rhi::PipelineState* tess ) const { return m_WorldTessActive && tess ? tess : flat; }
    /** Whether the GPU world's pulled draws may take the WORLD_CMD_STREAM pipelines (include/WorldCmdStream.hlsl)
        this frame, given they exist: no per-draw constants, the command buffer as instance stream 1. */
    bool WorldCmdStreamAllowed() const { return m_VertexPullWorld && m_WorldCmdSig; }
    /** A CPU-built world list (BuildWorldDrawCommands, CullCascade) as the WORLD_CMD stream on vertex slot 1; every
        command's StartInstanceLocation is its own index (SetWorldCommandIndices). */
    static void BindWorldCmdStream( D3D12CmdList& cmd, Rhi::Resource* args ) {
        const D3D12_VERTEX_BUFFER_VIEW vbv = { args->GetGPUVirtualAddress(), static_cast<UINT>( args->GetDesc().Width ), sizeof( WorldDrawCommand ) };
        cmd->IASetVertexBuffers( 1, 1, &vbv );
    }
    /** Commands [first, first + count) of a list bound by BindWorldCmdStream, through the draw-only signature. */
    void DrawWorldCmds( D3D12CmdList& cmd, Rhi::Resource* args, UINT first, UINT count ) const {
        if ( count == 0 ) return;
        cmd->ExecuteIndirect( m_WorldCmdSig.Get(), count, args,
            static_cast<UINT64>( first ) * sizeof( WorldDrawCommand ) + kWorldDrawArgsOffset, nullptr, 0 );
    }
    static void SetWorldCommandIndices( WorldDrawCommand* cmds, UINT count ) {
        for ( UINT i = 0; i < count; ++i ) cmds[i].Draw.StartInstanceLocation = i;
    }
    /** The opaque twin of a G-buffer prepass PSO, picked flat / tessellated exactly like WorldTessPick picks the clipping
        one (`clip*`); the clipping PSO itself when that twin is missing or -GPUCLIPOPAQUEGBUF is set. */
    Rhi::PipelineState* OpaqueGBufPick( Rhi::PipelineState* clipFlat, Rhi::PipelineState* clipTess,
                                        Rhi::PipelineState* opFlat, Rhi::PipelineState* opTess ) const {
        Rhi::PipelineState* clip = WorldTessPick( clipFlat, clipTess );
        Rhi::PipelineState* op = ( clip && clip == clipTess ) ? opTess : opFlat;
        return op && !GpuDebug::ClipOpaqueGBuf() ? op : clip;
    }
    /** Sets b9 { world VB heap index, no VOB info } of the root signature's `rootParam`; no-op without a world (m_VertexPullWorld). */
    void BindWorldPull( D3D12CmdList& cmdList, UINT rootParam ) const;
    /** Sets the stream-table base (b11 of the Skeletal/GhostSkeletal root signatures) at `rootParam`; no-op without a world. */
    void BindSkelPull( D3D12CmdList& cmdList, UINT rootParam ) const;
    /** Binds one grass box's mesh VB and 64 B matrix stream as the t7/t8 root SRVs at `rootParam`/+1 (offset 0). */
    static void BindGrassBuffers( D3D12CmdList& cmdList, UINT rootParam, const D3D12_VERTEX_BUFFER_VIEW& mesh, const D3D12_VERTEX_BUFFER_VIEW& instances );
    /** The pulled VOB draw bind: b9 { stream base, instance stride | VB stream offset << 16 } and `instances` as the t6 root SRV (buffer start). */
    void BindVobPull( D3D12CmdList& cmdList, const D3D12PipelineState::VobPullRoots& pull, Rhi::Resource* instances, UINT instanceStride,
        bool attachArena ) const;
    std::unique_ptr<D3D12HeapCheck> m_HeapCheck;   // -GPUHEAPCHECK only
    std::unique_ptr<class D3D12MipFeedback> m_MipFeedback;   // null if the device can't store from pixel shaders
    std::unique_ptr<D3D12GpuTimers> m_GpuTimers;   // -GPUTIMERS only (D3D12)
    UINT m_GpuFrameZone = UINT_MAX;
    // This frame's ray-traced point shadows, decided before the light buffer is built
    bool m_RtPointShadowsActive = false;
    // Shadow-mask SRV the lit opaque passes read (UINT_MAX outside them); see BindFrameLights
    UINT m_RtShadowMaskSlot = UINT_MAX;
    // The same mask for the whole frame: quad marks lie on the surface it was traced for
    UINT m_RtShadowMaskFrameSlot = UINT_MAX;
    // The last TraceRtShadows produced a mask with the sun in it; the next frame's cascades may rely on it
    bool m_RtSunTraced = false;
    /** Builds the frame's ray-traced scene and the shadow mask; after the depth prepass, before the lit passes. */
    void TraceRtShadows();
    /** The ray-traced sun is on and the sun is up, or the moon is traced too (RayTracedMoonShadows). */
    bool RtSunWanted() const;
    /** TLAS reach for every ray-traced consumer this frame. */
    float RtSceneVobRadius() const;
    /** Camera distance inside which every opaque pixel takes the ray-traced sun alone; 0 when none does. */
    float RtSunOnlyRadius() const;
    // Read-only views for D3D12RayTracing; the lists live in D3D12Scene.cpp.
    size_t VobVisualBucketCount() const;
    MeshVisualInfo* VobVisualForBucket( size_t bucket ) const;
    std::span<const FrameSkelDraw> FrameSkelDraws() const;
    std::span<const FrameAttachDraw> FrameAttachDraws() const;
    // Re-uploads the arena ranges of animated static VOBs (.MMS morph meshes) from their own vertex buffers.
    // Runs right after DispatchMorphFold, which is what produces this frame's deformed vertices.
    void RefreshDynamicVobArena();
    /** The one bind every instanced-VOB ExecuteIndirect needs: the arena index buffer, and for the pulled VS `pull` (the
        root signature's VobPullRoots) gets the b9 stream info and `instances` (the per-instance VobInstanceInfo stream this
        pass draws from — the raw upload ring for the shadow/rain passes, the GPU-compacted buffer for a culled main view)
        as a root SRV at its start, which is what the commands' element indices address. Returns false when the arena
        holds nothing or there is no world stream table, in which case the caller must not submit: its commands would
        index a buffer that doesn't exist. instanceStride 0 = VobInstanceStride(). */
    bool BindVobArena( D3D12CmdList& cmdList, Rhi::Resource* instances, UINT instanceBytes, UINT instanceStride,
        const D3D12PipelineState::VobPullRoots& pull );
    Microsoft::WRL::ComPtr<Rhi::Resource> m_VobDrawArgs[kBackBufferMax];   // main-view (prepass+color share it)
    uint8_t* m_VobDrawArgsPtr[kBackBufferMax] = {};
    UINT m_VobDrawCount = 0;                          // commands built this frame (shared by both main-view VOB passes)
    UINT m_VobOpaqueDrawCount = 0;                    // alpha-test partition of the above — see m_WorldOpaqueDrawCount

public:
    // A texture's resident GPU maps: TextureStreamer's when it owns the texture, else ZENGIN's cached-in surface.
    // request = Request/CacheIn (main thread only); false = a pure read, safe on pool threads.
    struct ResidentTexture {
        GfxTexture* Diffuse = nullptr;
        GfxTexture* Normal = nullptr;
        GfxTexture* Fx = nullptr;
        GfxTexture* Height = nullptr;
        int FxMaterial = 0;   // EAdditionalMaterial
    };
    static bool ResolveResidentTexture( zCTexture* tex, bool request, ResidentTexture& out );
    /** A MaterialFx detail or layer texture's bindless slots; requests it when it isn't resident. Main thread. */
    MaterialFx::TextureSlots ResolveMaterialFxTexture( zCTexture* tex ) const;
    /** Last frame's VOB submission shape, for the ImGui stats panel. The VOB passes are the frame's
        dominant GPU cost and the three plausible causes - too many COMMANDS, too many INSTANCES, too many
        TRIANGLES - are indistinguishable from a Tracy GPU zone alone, so publish all three plus whether the
        features that would reduce each are actually engaged. */
    struct VobFrameStats {
        UINT Commands;        // total ExecuteIndirect commands in the main-view set
        UINT OpaqueCommands;  // leading no-cutout run
        UINT CullVisuals;     // VobCullVisual records written (== visuals with instances this frame)
        UINT Instances;       // total instances uploaded across all visuals (pre-GPU-cull)
        UINT SplitNone;       // visuals per SplitMode - if these are all in SplitNone, the LOD slider
        UINT SplitLod;        // cannot be doing anything, whatever it is set to
        bool GpuCullActive;   // which of the two paths produced the split (compute vs the CPU upload)
        bool SceneActive;     // GPU scene: static VOBs drawn from the persistent table
        bool SceneCasters;    // ...and the shadow cascades' static casters too
        UINT SceneInstances, SceneVisuals, SceneReadyVisuals, SceneTemplates, SceneCpuVobs;
    };
    const VobFrameStats& GetVobFrameStats() const { return m_VobStats; }
private:
    VobFrameStats m_VobStats = {};
    unsigned int m_VobDrawnTriangles = 0;            // triangles in this frame's main-view VOB command set (stats)
    bool m_VobDrawArgsOverflowLogged = false;
    // The shadow-caster variant of this pipeline (VSDepth + PSShadowClipBindless) and the per-cascade arg rings
    // it submits from live in D3D12ShadowMap; this signature is shared by both.
    bool CreateVobIndirectSignature();
    bool CreateVobIndirect();                         // command signature + per-frame arg rings + shadow-caster PSO (once, at init)
    // Fill an arg buffer from the given VOB uploads; returns command count.
    //   resolveMaps  false leaves normal/orm at defaults (depth/shadow passes only alpha-clip on diffuse).
    //   culled       points each command's instance stream at the GPU-compacted buffer and stamps
    //                VisualIndex so CSPatchArgs can overwrite the instance count (main view only).
    //   cacheIn      false resolves diffuse with GetCacheState instead of CacheIn, making the build a pure
    //                read so it can run on a cascade's worker thread. A texture not yet pulled in alpha-clips
    //                against black for one frame, which on a caster silhouette never reaches the screen.
    //   shadowCascade  which of a sub-mesh's index buffers to draw, mirroring D3D11's
    //                GetShadowAwareIndexBuffer: main view = full render indices, cascade >= 0 = position-
    //                welded shadow indices, >= kFirstLodShadowCascade = the baked progressive-mesh LOD.
    //                Both reduced buffers merge wedges sharing a position but not a UV, so an alpha-clipped
    //                material always keeps its render indices.
    //
    // The LOD gate is shared with D3D11 (WorldConverter.h): an edge collapse MOVES the caster surface, so a
    // cascade biased tighter than that deviation self-shadows the full-detail surface black.
    // DebugSettings.ShadowCascades.FirstLodCascade overrides it at runtime; GetFirstLodShadowCascade() wins.
    static constexpr int kVobIndicesMainView = -1;
    static constexpr int kFirstLodShadowCascade = SHADOW_LOD_FIRST_CASCADE;
    static int GetFirstLodShadowCascade();
    // outOpaqueCount (optional): how many of the returned commands form the leading no-alpha-cutout run. The
    // build always partitions — opaque materials first, alpha-tested ones after — so the depth prepass can
    // submit the prefix through a PS-less PSO. Callers that don't split (the color pass, the shadow cascades)
    // just pass nullptr and draw the whole range. See m_WorldOpaqueDrawCount.
    UINT BuildVobDrawCommands( const std::vector<FrameVobUpload>& uploads, uint8_t* argPtr, bool resolveMaps,
        UINT maxCommands, bool culled = false, bool cacheIn = true,
        int shadowCascade = kVobIndicesMainView, UINT* outOpaqueCount = nullptr );

    // ---- GPU-driven skeletal meshes + node attachments (T9): ExecuteIndirect + bindless materials ----------
    // The per-mesh CPU work happens ONCE per frame in BuildSkeletalDrawCommands, and the depth prepass and the
    // lit pass each become one submit over the same argument buffers.
    //
    // Neither command carries a buffer view or root descriptor: the meshes live in m_SkelArena/m_AttachArena
    // (Base/StartIndex in the draw) and per-vob data in the skeletal ring (t3, located by SkelInstanceRow) or
    // the VOB instance ring (StartInstanceLocation).
    // Argument order follows the root parameter order (D3D12 requires it increasing): b10 is param 2, b6 param 11.
    struct SkeletalDrawCommand {                     // 44 bytes
        uint32_t InstanceRow;                        // @0  b10.x SkeletalInstanceGPU row in the skeletal ring
        uint32_t VertexBase;                         // @4  b10.y first posed vertex (== Draw.BaseVertexLocation); the pulled VS adds it to SV_VertexID
        uint32_t DrawKey;                            // @8  b10.z visibility-buffer draw key (VisDrawKey)
        uint32_t MatNormalIndex;                     // @12 b6.x  (0xFFFFFFFF = no normal map)
        uint32_t MatOrmIndex;                        // @16 b6.y  (default ORM slot when no _FX)
        uint32_t MatDiffuseIndex;                    // @20 b6.z  bindless diffuse (alpha clip + albedo)
        D3D12_DRAW_INDEXED_ARGUMENTS Draw;           // @24 (20 bytes)
    };
    // Both are per-frame-in-flight UPLOAD rings, so keep the caps tight — the 32-bit address space is the
    // binding constraint, not the command count. A crowd of NPCs is ~100 vobs x a handful of materials x
    // sub-meshes; overflow logs once and drops the tail (same contract as the VOB/world rings).
    static constexpr UINT kMaxSkeletalDrawCommands = 4096;   // base skinned meshes (visual x material x sub-mesh)
    static constexpr UINT kMaxAttachDrawCommands   = 4096;   // node attachments (weapons/heads/held items)
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_SkeletalDrawOnlyCmdSig;  // DrawIndexed only, stride 44 (SKEL_CMD_STREAM)
    /** Binds a SkeletalDrawCommand list as vertex slot 2 for the SKEL_CMD_STREAM pipelines (include/SkelCmdStream.hlsl). */
    static void BindSkelCmdStream( D3D12CmdList& cmdList, Rhi::Resource* args ) {
        const D3D12_VERTEX_BUFFER_VIEW vbv = { args->GetGPUVirtualAddress(), static_cast<UINT>( args->GetDesc().Width ),
            sizeof( SkeletalDrawCommand ) };
        cmdList->IASetVertexBuffers( 2, 1, &vbv );
    }
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkeletalDrawArgs[kBackBufferMax];
    uint8_t* m_SkeletalDrawArgsPtr[kBackBufferMax] = {};
    UINT m_SkeletalDrawCount = 0;                    // commands built this frame (prepass + color share them)
    UINT m_SkeletalOpaqueDrawCount = 0;              // alpha-test partition — see m_WorldOpaqueDrawCount

    // ---- Skinned instancing (SKEL_CMD_STREAM only) ----------------------------------------------------------
    // The SkeletalDrawCommands stay one per NPC sub-mesh (the vis-buffer resolve, pick and the per-draw fallback
    // read them by index), but sub-meshes with the same SkeletalMeshInfo::IndexClass are laid out next to each
    // other, so one instanced draw covers a run: slot 2 steps once per instance, instance i of a draw reads the
    // command at StartInstanceLocation + i, and the pulled VS adds that command's VertexBase to SV_VertexID.
    // The run's draw arguments go to a separate stride-20 ring drawn through the draw-only signature below.
    struct SkelBatchSource {                         // one staged command and what the batcher and pick need
        SkeletalDrawCommand Cmd;
        uint32_t IndexClass;                         // 0 = never batched
        SkeletalVobInfo* Vob;                        // VisPick only (main view)
        const SkinnedSubmesh* Sub;                   // VisPick only (main view): its Material; g_SkinSubmeshes is stable for the frame
    };
    /** Writes `count` staged commands to `outCmds[base..]` grouped by IndexClass (counting sort over `cursor`, no
        hashing) and one D3D12_DRAW_INDEXED_ARGUMENTS per group to `outArgs`; returns the number of groups. Each
        command keeps its own draw fields; DrawKey becomes VisDrawKey( Skeletal, base + position ) when `setDrawKey`.
        `order` and `cursor` are the caller's scratch (per thread). */
    static UINT EmitSkeletalBatches( const SkelBatchSource* src, UINT count, SkeletalDrawCommand* outCmds, UINT base,
        D3D12_DRAW_INDEXED_ARGUMENTS* outArgs, bool setDrawKey, bool vertexPull, std::vector<uint32_t>& order,
        std::vector<uint32_t>& cursor, const SkelBatchSource** emitted = nullptr );
    /** Skinned instancing on for this frame's submits: the stream path is in use and -GPUNOSKELINST is not given. */
    bool SkelInstancingOn() const {
        return m_VertexPullWorld && m_SkeletalBatchCmdSig && m_SkeletalBatchArgs[m_FrameIndex] && !GpuDebug::NoSkelInstancing();
    }
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_SkeletalBatchCmdSig;     // DrawIndexed only, stride 20
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkeletalBatchArgs[kBackBufferMax];
    uint8_t* m_SkeletalBatchArgsPtr[kBackBufferMax] = {};
    UINT m_SkeletalBatchCount = 0;                   // instanced draws over this frame's commands
    UINT m_SkeletalOpaqueBatchCount = 0;             // the opaque partition's share of them
    // Attachments submit VobDrawCommands through m_VobDrawOnlyCmdSig, with the attachment arena bound.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_AttachDrawArgs[kBackBufferMax];
    uint8_t* m_AttachDrawArgsPtr[kBackBufferMax] = {};
    UINT m_AttachDrawCount = 0;                      // VobDrawCommands built this frame (prepass + color share them)
    UINT m_AttachOpaqueDrawCount = 0;                // alpha-test partition — see m_WorldOpaqueDrawCount
    unsigned int m_SkeletalDrawnTriangles = 0;       // triangles in this frame's skeletal+attachment command set (stats)
    bool m_SkeletalDrawArgsOverflowLogged = false;
    /** Binds the skeletal arena's indices and the skeletal ring at root parameter `skelDataParam`; the posed skinned streams
        come from the stream table, whose base goes to `pullParam` (the root signature's b11 constant). False (and nothing
        bound) when there is nothing to draw from yet or no world stream table. */
    bool BindSkinnedGeometry( D3D12CmdList& cmdList, UINT skelDataParam, UINT pullParam );

    // ---- Compute skinning (D3D12Skinning.cpp, Shaders/D3D12/SkinVertices.hlsl) ----------------------------------
    // PrepareFrameSkeletals reserves each prepared sub-mesh a range of the two posed streams (ReserveSkinned,
    // g_SkinSubmeshes); DispatchSkinning poses them all in one dispatch before the depth prepass. Every pass but the
    // ghost one then draws them as world-space geometry with the skeletal arena's indices.
    static constexpr UINT kSkinnedPosUvStride = 20;     // float3 pos, float2 uv
    static constexpr UINT kSkinnedNrmPrevStride = 16;   // snorm16x2 octahedral normal, float3 previous pos
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkinnedPosUv;     // DEFAULT, UAV; one pair, re-posed every frame
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkinnedNrmPrev;
    UINT m_SkinnedCapacity = 0;                        // vertices per stream
    UINT m_SkinnedUsed = 0;                            // reserved this frame
    UINT m_SkinnedDemand = 0;                          // asked for this frame, overflow included; sizes the next
    bool m_SkinnedOverflowLogged = false;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkinJobRing[kBackBufferMax];   // UPLOAD: jobs + group -> job table
    uint8_t* m_SkinJobRingPtr[kBackBufferMax] = {};
    bool CreateSkinningResources();
    void BeginSkinningFrame();   // before the frame's first PrepareFrameSkeletals
    /** Reserves posed ranges for every sub-mesh of `visual` and snapshots them into g_SkinSubmeshes; returns
        FrameSkelDraw::skinFirst and sets `count` to its skinCount. */
    uint32_t ReserveSkinned( const SkeletalMeshVisualInfo* visual, uint32_t instanceRow, uint32_t& count );
    void DispatchSkinning();     // after the frame's last PrepareFrameSkeletals, before the depth prepass
    D3D12_VERTEX_BUFFER_VIEW SkinnedPosUvView() const;
    /** Resting state of the two posed streams: vertex input, and a VS reading them through the stream table. */
    static constexpr D3D12_RESOURCE_STATES kSkinnedRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    /** Binds the attachment arena's index buffer and the whole VOB instance ring for the pulled VS (BindVobArena's rules). */
    bool BindAttachArena( D3D12CmdList& cmdList, const D3D12PipelineState::VobPullRoots& pull );
    /** Direct draws on m_CmdList (ghosts, item previews): bind one mesh out of its arena, requesting it on
        first sight. False until a flush has uploaded it; on true, `draw` holds the mesh's draw arguments. */
    /** `pulled`: the VS reads the arena vertices itself (b10.y = draw.BaseVertexLocation), so no vertex buffer is bound. */
    bool BindSkinnedMesh( const SkeletalMeshInfo* mesh, D3D12_DRAW_INDEXED_ARGUMENTS& draw, bool pulled = false );
    /** VOB arena first, attachment arena otherwise; a morph mesh keeps its own (deformed) vertices. */
    bool BindStaticMesh( const MeshInfo* mesh, D3D12_DRAW_INDEXED_ARGUMENTS& draw );
    bool CreateSkeletalIndirectSignature();
    bool CreateSkeletalIndirect();                   // command signature + both per-frame arg rings (once, at init)

    // ---- GPU-driven VOB culling (Hi-Z occlusion + frustum, replaces the CPU per-VOB frustum test) ----
    // Pipeline, per frame:
    //   1. CollectVisibleVobs runs DISTANCE-ONLY (RndCullContext::drawFlags.SkipVobFrustumCull), so every
    //      in-range static VOB lands in the instance ring — including everything behind the camera.
    //   2. UploadFrameVobInstances additionally emits one VobCullVisual record per visual (local bbox +
    //      where its instances live in the ring).
    //   3. BuildVobDrawCommands fills the UPLOAD staging arg ring as before, but with InstVBV pointing at
    //      m_VobCulledInstances and VisualIndex stamped per command.
    //   4. DrawDepthPrepass lays down the WORLD MESH depth; BuildHiZ() min-reduces it into m_HiZ.
    //   5. CullVobsGPU() copies the staged args into a DEFAULT buffer, runs CSCull (frustum + Hi-Z, compacting
    //      survivors into m_VobCulledInstances) then CSPatchArgs (rewrites Draw.InstanceCount), and leaves the
    //      arg buffer in INDIRECT_ARGUMENT for both VOB passes.
    // Nothing here is required: EvaluateGpuVobCulling() turns the whole thing off (and the CPU frustum cull
    // back on) if a PSO/resource is missing or RendererSettings.GpuVobCulling is unticked.
    static constexpr UINT kMaxHiZMips = 14;         // 2^14 covers any mip-0 up to 16384 px
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_HiZ;        // R32_FLOAT mip chain, min-reduced reversed-Z depth
    UINT m_HiZWidth = 0, m_HiZHeight = 0;           // mip-0 dims = HALF the render resolution
    UINT m_HiZMipCount = 0;
    UINT m_HiZSrvSlot = UINT_MAX;                   // full-mip-chain SRV, Load()ed per level by the cull CS
    UINT m_HiZMipUavSlot[kMaxHiZMips] = {};         // one UAV per level for the build passes
    bool m_HiZSlotsAllocated = false;               // slots are taken once and re-pointed on every resize
    bool m_HiZReady = false;
    bool m_HiZInSrvState = false;                   // built (UAV) <-> read by the cull CS (NON_PIXEL_SHADER_RESOURCE)
    bool CreateHiZResources( INT2 size );         // (re)builds m_HiZ + its SRV/per-mip UAV slots (resize-driven)
    void BuildHiZ();                                // depth -> mip 0 -> full chain; leaves m_HiZ readable

    // One record per visible VISUAL, consumed by VobCull.hlsl's CSCull (must match its VobCullVisual).
    struct VobCullVisual {
        DirectX::XMFLOAT3 BBoxMin;   // LOCAL-space visual bbox (MeshVisualInfo::BBox), shared by all instances
        UINT              InstanceBase;
        DirectX::XMFLOAT3 BBoxMax;
        UINT              InstanceCount;
        // Which distance CSCull buckets this visual's instances by - see kSplitMode* below. Written by
        // BuildVobDrawCommands, not here: only the command build knows whether the far bucket actually has
        // commands to draw it, and splitting without them strands those instances (see VobCull.hlsl).
        UINT              SplitMode;
        UINT              SceneFlags = 0;    // GPU scene: VobCull.hlsl's SCENE_VISUAL_*; 0 for the ring
    };
    // No split: every surviving instance lands in the near run.
    static constexpr UINT kSplitModeNone  = 0;
    // Split at m_VobLodDistance: the far run draws the simplified LOD index buffer. Requires EVERY drawn
    // sub-mesh of the visual to have emitted a far command.
    static constexpr UINT kSplitModeLod   = 1;
    static constexpr UINT kMaxCullVisuals = 16384;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VobCullVisuals[kBackBufferMax];   // persistently-mapped UPLOAD
    uint8_t* m_VobCullVisualsPtr[kBackBufferMax] = {};
    UINT m_VobCullVisualCount = 0;                  // records written this frame
    bool m_VobCullVisualOverflowLogged = false;
    // THIS frame's overflow (the ...Logged flag above is sticky for the session). CullVobsGPU seeds the
    // compacted instance buffer from the raw ring when it is set — see the note there.
    bool m_VobCullVisualOverflowed = false;
    // Resolved ONCE per frame: BuildVobDrawCommands and CSCull must see the same value or a bucket is
    // left with no command to draw it. 0 = off.
    float m_VobLodDistance = 0.0f;
    // Single-instance GPU-side buffers: the direct queue is in-order, so frame N's draws are consumed before
    // frame N+1's cull writes — no per-frame-in-flight copies needed (and none of the 32-bit VA cost).
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VobCulledInstances;   // DEFAULT UAV, mirrors the instance ring layout
    UINT64 m_VobCulledInstancesBytes = 0;   // the ring's size, plus the GPU scene's region behind it
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VobVisibleCounts;     // DEFAULT UAV, uint[kMaxCullVisuals]
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VobDrawArgsGpu;       // DEFAULT, the patched ExecuteIndirect args
    bool m_VobCullReady = false;
    // Rest-state trackers (same pattern as m_LightGridInPixelState/m_AOMaskInPixelState): the draw passes leave
    // these in their read states, so CullVobsGPU flips them back at its top rather than after the draws.
    bool m_VobCulledInstancesInVertexState = false;
    bool m_VobVisibleCountsInSrvState = false;
    bool m_VobDrawArgsGpuInIndirectState = false;
    // Decided ONCE at the top of OnStartWorldRendering, before anything collects or builds: every stage below
    // (the distance-only collect, the cull-record emit, which instance buffer the commands point at, which arg
    // buffer the two VOB passes execute) has to agree, and some of them run long before the cull dispatch.
    bool m_GpuVobCullActive = false;
    bool CreateVobCullResources();                  // cull-record rings + the three DEFAULT GPU buffers (once, at init)
    bool EvaluateGpuVobCulling() const;             // settings + PSO/resource availability
    void CullVobsGPU();                             // CSCull + CSPatchArgs; call after DrawDepthPrepass/BuildHiZ
    // The buffer both VOB passes ExecuteIndirect from: the GPU-patched DEFAULT copy when culling, else the
    // per-frame CPU-written UPLOAD ring.
    Rhi::Resource* GetVobDrawArgsBuffer() const;
    Rhi::Resource* GetVobInstanceBufferForDraws() const;
    UINT GetVobInstanceBytesForDraws() const;
    // Grows the compacted instance buffer (GPU scene region behind the ring); false if the allocation failed.
    bool EnsureCulledInstanceCapacity( UINT64 bytes );
    // The scene's cull + command build, inside CullVobsGPU; `cb` is CullVobsGPU's VobCullCB.
    void CullGpuScene( const void* cb );
    uint32_t m_GpuSceneFocusSlot = 0xFFFFFFFFu;   // table slot of the player's focus vob, this frame
    // The scene's first instance in the compacted buffer, in elements at the current instance stride.
    UINT GpuSceneOutputOffset() const;
    // Both VOB passes: the scene's opaque or alpha-tested list, with its GPU-written count.
    // Draw-only, the scene's list bound as the VOB_CMD stream first.
    void DrawGpuSceneVobs( bool alphaTested );
    // Main thread, before the cascade jobs record: culls the scene's static casters into every active view and
    // builds their lists on m_CmdList. False = nothing recorded; the cascades then walk the leaves themselves.
    bool CullGpuSceneCasters( const GpuSceneCasterView* views, UINT first, UINT count );
    // A cascade's scene casters (its opaque or alpha-tested list); any thread, into that cascade's list.
    void DrawGpuSceneCasters( D3D12CmdList& cmdList, UINT view, bool alphaTested ) const;
    // Main thread, in the point-shadow prepare: culls the scene's static casters into each baking light's sphere
    // and builds their cube commands on m_CmdList. False = nothing recorded; those bakes gather on the CPU.
    // View c reports what it left out at reportBase + c * reportStride (D3D12PointShadows' bake report).
    bool CullGpuScenePoints( const GpuScenePointView* views, UINT count, D3D12_GPU_VIRTUAL_ADDRESS reportBase, UINT64 reportStride );
    // A point view's cube commands through `sig` (D3D12PointShadows' caster signature); any thread.
    void DrawGpuScenePoints( D3D12CmdList& cmdList, UINT view, bool alphaTested, Rhi::CommandSignature* sig,
                             UINT argOffset ) const;   // argOffset: 12, the draw arguments of a cube command (CUBE_CMD_STREAM)
    /** CUBE_CMD_STREAM: binds a point view's cube commands as vertex slot 1 (each command's StartInstanceLocation is its index). */
    void BindGpuScenePointStream( D3D12CmdList& cmdList, UINT view ) const;

    // ---- GPU morph fold (D3D12MorphFold.cpp + MorphGpu.h + Shaders/D3D12/MorphFold.hlsl) ----
    // Morph attachments (NPC heads, bow/crossbow draw meshes) fold their blend shapes in a compute pass that
    // rewrites the Position of each vertex in the submesh's own DEFAULT-heap UAV vertex buffer, instead of
    // ZENGIN deforming on the CPU and re-uploading the stream every animation frame. The prototype tables are
    // per .MMS and immutable; the only per-frame uploads are the channel records and, behind them in the same
    // buffer, the positions of heads folded on the CPU (MorphGpu::Register, 192 KB).
    static constexpr UINT kMaxMorphChannelRecords = 4096;   // 24 B each -> 96 KB per frame-in-flight
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_MorphChannelBuffer[kBackBufferMax];   // persistently-mapped UPLOAD
    uint8_t* m_MorphChannelBufferPtr[kBackBufferMax] = {};
    bool m_MorphChannelOverflowLogged = false;
    // One entry per MorphGpu::Prototype, uploaded on the first frame that folds it and kept for the session
    // (~1 MB in total). Keyed by the opaque Prototype pointer so this header need not include MorphGpu.h.
    struct MorphTableGpu {
        Microsoft::WRL::ComPtr<Rhi::Resource>      Positions;
        Microsoft::WRL::ComPtr<Rhi::Resource>      Indices;
    };
    std::unordered_map<const void*, MorphTableGpu> m_MorphTables;
    std::vector<D3D12ResourceTransition> m_MorphBarriers;   // scratch; keeps its capacity across frames
    // This frame's queue, moved out of MorphGpu by DispatchMorphFold (see MorphGpu::TakeJobs). Members rather
    // than locals so they keep their capacity across frames.
    std::vector<MorphGpu::Job> m_MorphJobs;
    std::vector<MorphGpu::ChannelRecord> m_MorphChannels;
    std::vector<float3> m_MorphPoses;
    UINT m_MorphFoldSubmeshCount = 0;   // submeshes folded last frame (diagnostic)
    bool m_MorphFoldReady = false;
    bool CreateMorphFoldResources();   // channel ring (once, at init); enables MorphGpu if the PSO is there too
    void DispatchMorphFold();          // records this frame's folds; call before the first pass that draws them

    // Forward+ opaque depth-prepass PSOs/blobs (world + instanced VOB) live in m_Pipelines.World
    // (DepthPrepassPSO/VsBlob/PsBlob, DepthPrepassVobPSO/VobVsBlob/VobPsBlob). The skeletal depth-prepass PSO
    // + blobs live in m_Pipelines.Skeletal (DepthPrepassPSO/DepthPrepassVsBlob/DepthPrepassPsBlob). D3D12ShadowMap's
    // caster PSOs reuse those blobs via m_Pipelines.World.DepthPrepass* / m_Pipelines.Skeletal.DepthPrepass*.

    // ---- CSM sun shadows + point-light shadow cubes: both are self-contained modules now (D3D12ShadowMap.h /
    // D3D12PointShadows.h). The engine only owns the frame ORCHESTRATION below (the deferred-recording driver,
    // the per-slot command lists, and the shared shadow CB the lit passes bind).
    D3D12ShadowMap     m_ShadowMap;
    D3D12PointShadows  m_PointShadows;
    std::unique_ptr<D3D12WaterRipples> m_WaterRipples;   // wake ripple field (D3D12WaterRipples.h); created in the constructor
    std::unique_ptr<D3D12SnowShell> m_SnowShell;         // snow as geometry (D3D12SnowShell.h); created in the constructor
    std::unique_ptr<D3D12SnowTracks> m_SnowTracks;       // footprint map + actor probes (D3D12SnowTracks.h); created in the constructor
    std::unique_ptr<D3D12Ocean> m_Ocean;   // optional FFT ocean (D3D12Ocean.h); created in the constructor


    // ---- Multi-threaded shadow culling + DEFERRED shadow command recording (plan item #7 + the overlap pass) ----
    // One command allocator AND one command list per (recording slot x frame-in-flight). An allocator may never
    // back two concurrently-recording lists, nor be reset while the GPU still consumes a list recorded from it —
    // so the pair is indexed by both the slot (= the recording thread) and the frame index. Slots
    // 0..kShadowCascades-1 are the CSM cascades; kPointShadowListIndex / kRainShadowListIndex are the point-cube
    // and rain-shadowmap passes, which now record concurrently with them instead of serially on the main thread.
    // Created once in Init(); if creation fails m_ShadowCmdListsReady stays false and every pass silently records
    // inline on m_CmdList (degrade, don't lose shadows).
    static constexpr UINT kPointShadowListIndex = kShadowCascades;       // (from D3D12ShadowMap.h)
    static constexpr UINT kRainShadowListIndex  = kShadowCascades + 1;
    static constexpr UINT kShadowRecordSlots    = kShadowCascades + 2;
    Microsoft::WRL::ComPtr<Rhi::CommandAllocator>    m_ShadowCmdAllocators[kShadowRecordSlots][kBackBufferMax];
    // Each slot owns its OWN state cache: a D3D12CmdList shadow is per-list and unsynchronized, and these
    // lists are recorded concurrently on pool threads while the main thread records m_CmdList.
    D3D12CmdList m_ShadowCmdLists[kShadowRecordSlots][kBackBufferMax];
    // DeferRecordedCommandsAndReopen: the second main list (swapped with m_CmdList) and the lists waiting to be submitted.
    Microsoft::WRL::ComPtr<Rhi::CommandList> m_CmdListSpare;
    static constexpr UINT kMaxDeferredLists = 1 + kShadowRecordSlots;
    Rhi::CommandList* m_DeferredLists[kMaxDeferredLists] = {};
    UINT m_DeferredListCount = 0;
    bool m_ShadowCmdListsReady = false;
    bool CreateShadowRecordCommandLists();
    // Closes + submits whatever is currently recorded in m_CmdList and immediately reopens it on the SAME
    // frame allocator (no allocator Reset, no GPU wait) so a batch of independently-recorded lists can be
    // slotted into the queue at this exact point in the frame — or simply so the GPU can start on what is
    // already recorded instead of idling until Present.
    // `after` lists execute in the same call, right behind m_CmdList.
    void SubmitRecordedCommandsAndReopen( Rhi::CommandList* const* after = nullptr, UINT afterCount = 0 );
    // Same queue order, no submit: closes m_CmdList, continues on the spare list, and queues [closed][after] for
    // the frame's next submit. Keeps a frame to one ExecuteCommandLists while the GPU still runs the previous one.
    void DeferRecordedCommandsAndReopen( Rhi::CommandList* const* after, UINT afterCount );
    // Moves the deferred lists to the front of `out`; every submit of m_CmdList goes through this.
    UINT TakeDeferredLists( Rhi::CommandList** out, UINT capacity );
    // Persistently-mapped per-frame ring the GPU reads: GPU_UPLOAD (VRAM through ReBAR) when the setting for its
    // class is on and the device has the heap, else UPLOAD (system memory). The CPU may only write it; never read
    // it back (write-combined, and over PCIe on a discrete GPU). Born in GENERIC_READ. See GpuRing.
    // Every class but Constants must NoteWrite what it writes (Rhi::Resource; the 64-bit render host copies only that).
    HRESULT CreateGpuReadRing( const D3D12_RESOURCE_DESC& desc, Microsoft::WRL::ComPtr<Rhi::Resource>& out,
        GpuRing ring = GpuRing::Instances );
    // The heap CreateGpuReadRing would try first for `ring` (GPU_UPLOAD or UPLOAD).
    D3D12_HEAP_TYPE GpuReadRingHeap( GpuRing ring ) const;
    // (Re)creates every frame slot of `ring` at `capacity` bytes (per slice); replaced buffers retire after their frames.
    bool CreateUploadRing( UploadRing ring, UINT capacity );
    bool CreateUploadRing( UploadRing ring );                 // at its initial size
    void NoteRingWrites();                                    // before each direct submit: Rhi::Resource::NoteWrite for the rings' new bytes
    UINT m_RingNoted[static_cast<size_t>( UploadRing::Count )] = {};
    void ResizeUploadRings();                                 // frame start, before the cursors reset
    void TrimStagingPool();                                   // frame start: idle staging chunks back to the minimum
    std::atomic<UINT> m_ShadowInstanceSliceUsed{ 0 };         // largest shadow slice cursor this frame
    bool m_UploadRingGrowFailed[static_cast<size_t>( UploadRing::Count )] = {};   // warn once per ring
    UINT m_UploadRingWindowPeak[static_cast<size_t>( UploadRing::Count )] = {};   // since m_UploadRingWindowStart
    uint64_t m_UploadRingWindowStart = 0;                                          // GetTickCount64
    // True once the GPU finished everything submitted so far, earlier splits of this frame included.
    bool GpuCaughtUp() const;
    bool PreviousFrameDone() const;   // only the frame fence: the headroom heuristic's question
    // Submits the scene so far when the GPU would otherwise run dry, then restores the scene RT/viewport.
    bool FlushSceneIfGpuCaughtUp();
    // Optional mid-frame submits only pay off while the GPU is the bottleneck; CPU-bound they just cost submit time.
    bool MidFrameFlushesWanted() const { return !m_NoMidFrameSplits && m_GpuHeadroomScore < kGpuHeadroomSkipScore; }
    bool m_NoMidFrameSplits = false;   // -D3D12NOSPLITS: no optional mid-frame submits at all (A/B for the NVIDIA hang)
    void NoteGpuHeadroom();
    static constexpr int kGpuHeadroomSkipScore = 30, kGpuHeadroomMaxScore = 60, kGpuHeadroomMissCost = 8;
    int m_GpuHeadroomScore = 0;
    // Set before FinishShadowPasses: m_CmdList's pending work goes out in the same call as the shadow lists.
    bool m_SubmitMainWithShadows = false;

    // ---- The deferred shadow driver, called from OnStartWorldRendering (see D3D12Scene.cpp for the rationale).
    // The three shadow passes write resources nothing else touches until the LIT passes, so their command
    // recording has no business sitting on the main thread's critical path. Split three ways:
    //   PrepareShadowPasses  — main thread ONLY: every Gothic read/mutation the passes need (BSP walks,
    //                          zCTexture::CacheIn, zCModel animation/texani, shared upload rings), flattened
    //                          into per-pass draw records that reference nothing but D3D12 handles.
    //   BeginShadowRecording — submit m_CmdList "part A", fan the pure-D3D12 recording out to the pool and
    //                          RETURN IMMEDIATELY. The main thread then records the depth prepass, the GPU VOB
    //                          cull, the light cull and SSAO into the reopened m_CmdList while the pool works.
    //   FinishShadowPasses   — join, execute the finished lists (they land ahead of the still-open part B2,
    //                          the lit passes), re-record any failed slot, then post-barriers + RT rebind.
    // NOTE the CSM cascades do NOT go through this driver: each cascade is one self-contained job (cull ->
    // build -> record -> close) launched by D3D12ShadowMap::Prepare, far earlier in the frame. Only the join
    // is shared, in FinishShadowPasses. See the phase table in D3D12ShadowMap.h.
    void PrepareShadowPasses();
    void BeginShadowRecording();
    void FinishShadowPasses();
    // Resets one (slot x frame-in-flight) allocator/list pair and hands back the open list, or nullptr on
    // failure. Public to the recording lambdas only in the sense that they are defined inside member functions.
    D3D12CmdList* BeginShadowList( UINT slot );
    bool m_ShadowListRecorded[kShadowRecordSlots] = {};   // per slot: recorded AND closed successfully this frame
    bool m_ShadowThreadedRecord = false;   // this frame's BeginShadowRecording took the pooled-recording path
    bool m_RainShadowPassReady = false;   // PrepareRainShadowmap produced a valid camera + caster set this frame
    bool m_ShadowRecordingPending = false;   // BeginShadowRecording fanned work out; FinishShadowPasses must join
    bool m_ShadowRecordFailureLogged = false;   // one warning per session, not per frame

    // Per-frame-in-flight shadow constant buffer, bound by every lit pass. Three disjoint byte ranges written by
    // three owners: D3D12ShadowMap::Prepare owns the head [0, kWetnessCbOffset) (cascade view-projs + sun dir +
    // strength + texel sizes), then UploadWetnessConstants and UploadSkyIblConstants each own a tail block —
    // with an unused 80-byte hole between them (kAoReprojCbOffset) — and the wet-sky block (kWetSkyCbOffset) ends it.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_ShadowCB[kBackBufferMax];
    uint8_t* m_ShadowCBMapped[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_ShadowCBGpu[kBackBufferMax] = {};
    bool CreateShadowConstantBuffer();   // the shared per-frame shadow CB ring (once, at init)
    // Bindless SRV-heap-slot resolvers for the (fully bindless) skeletal + node-attachment passes: the
    // material's cached-in engine texture's heap slot, or the 1x1 black fallback. ...Slot uses GetCacheState
    // (NOT CacheIn) so it stays a pure read — no Gothic texture load is triggered from a pass that only needs
    // an alpha cutout, which also keeps the shadow paths' "never CacheIn off the main thread" contract;
    // ...CacheIn is the main-view variant.
    UINT ResolveShadowDiffuseSlot( zCTexture* tex ) const;
    UINT ResolveDiffuseSlotCacheIn( zCTexture* tex );
    // A resolved diffuse slot with the material's MaterialFx table slot packed in (MaterialFx.h). The black
    // fallback stays bare so the "not resident yet" comparisons against it keep matching.
    UINT PackMaterialFx( UINT diffuseSlot, zCMaterial* mat ) const;
    // b1[16..17] of the Preview/PreviewSkeletal/Ghost root sigs: the material's scroll, zero without one.
    void SetPreviewTexAni( zCMaterial* mat );


    // Clustered Forward+ light culling (P2.14; tiled P2.9b-2 predecessor): one global compute root sig + PSO;
    // one resolution-sized DEFAULT-heap UAV buffer holding the per-cluster 64-bit light-membership mask
    // (NumTilesX * NumTilesY * kNumZSlices clusters). Lives permanently in UNORDERED_ACCESS. m_NumTilesX/Y =
    // screen-tile grid dimensions for the current resolution (Z slice count is the compile-time kNumZSlices).
    // Light-cull pipeline (RootSig/PSO/blob) now lives in m_Pipelines.LightCull
    Microsoft::WRL::ComPtr<Rhi::Resource> m_LightGridBuffer;    // RWStructuredBuffer<uint>, LightGridStride() words per cluster
    UINT m_LightGridCapacity = 0;                               // words per cluster the buffer has room for
    UINT LightGridStride() const;                               // words per cluster this frame's light count needs
    bool EnsureLightGrid();                                     // grows the buffer to LightGridStride()
    UINT m_NumTilesX = 0;
    UINT m_NumTilesY = 0;
    // The grid buffer round-trips UNORDERED_ACCESS (cull CS writes) -> PIXEL_SHADER_RESOURCE (lit PS reads)
    // each frame. Tracks whether it's currently in the PS-read state so DispatchLightCulling knows whether
    // it must transition it back to UAV before the next dispatch (false right after (re)creation in UAV).
    bool m_LightGridInPixelState = false;

    // Bloom pyramid (P2.11, mirrors D3D11PFX_Bloom): resolution-dependent chain of progressively half-sized
    // down[]/up[] textures, recreated on resize. Pipeline state (root sigs/PSOs/blobs) lives in m_Pipelines.Bloom;
    // these are just the GPU textures + their persistent heap slots. down[i] holds prefilter (i=0) / plain
    // downsample (i>0) results; up[i] holds the tent-upsampled composite of down[i] + the lower mip. Both chains
    // stay permanently in UNORDERED_ACCESS between dispatches (all work happens within one frame's command list,
    // no cross-frame RESOURCE-STATE to track — unlike m_SceneColor, which is also read by the next frame's UI).
    // Every bloom descriptor (including the upsample pass's "t0" source slot) is written ONCE in
    // CreateBloomResources and never per frame: CPU descriptor-heap writes are not synchronized to GPU execution,
    // so rewriting a slot an earlier, still-in-flight frame reads is a race. RenderBloom writes no descriptors.
    static constexpr int kBloomMaxMips = 6;
    static constexpr int kBloomMinMipSize = 8;
    int m_BloomMipCount = 0;
    // RGBA16F, or R11G11B10 with integrated-GPU tuning where it is a typed-UAV format; picked at (re)creation.
    DXGI_FORMAT m_BloomFormat = kPostFxDownsampledFormat;
    // Bloom folded into the tonemap and the exposure meter instead of a full-screen add onto the scene colour (exact;
    // not when an FSR upscale reads the HDR scene). Slot/intensity of this frame's final level, UINT_MAX = not folded;
    // that level stays shader-readable until the next RenderBloom (m_BloomFoldPending) for the screenshot re-tonemap.
    UINT m_BloomFoldSlot = UINT_MAX;
    float m_BloomFoldIntensity = 0.0f;
    Rhi::Resource* m_BloomFoldPending = nullptr;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_BloomDown[kBloomMaxMips];
    Microsoft::WRL::ComPtr<Rhi::Resource> m_BloomUp[kBloomMaxMips];
    INT2 m_BloomMipSize[kBloomMaxMips] = {};
    UINT m_BloomDownSrvSlot[kBloomMaxMips] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };   // down[i]'s canonical SRV (downsample-chain reads + upsample t1)
    UINT m_BloomDownUavSlot[kBloomMaxMips] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };
    UINT m_BloomUpUavSlot[kBloomMaxMips] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };     // up[i] UAV (i = 0..mipCount-2)
    UINT m_BloomUpSrvSlot[kBloomMaxMips] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };     // up[i] canonical SRV, written at creation; read by the next (i-1) upsample step and by the composite pass (i==0)
    // Per-level upsample SRV table: 2 CONTIGUOUS heap slots (t0=source, t1=down[i]), both written once at
    // creation. The source differs per level (down[last] for the innermost level, up[i+1] otherwise) but never
    // per frame. Indexed [m_FrameIndex][level]; the per-frame copies are identical now that nothing is rewritten.
    UINT m_BloomUpSrvPairSlot[kBackBufferMax][kBloomMaxMips] = {
        { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX },
        { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX },
        { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX } };  // base slot of the pair; t1 = base+1
    bool CreateBloomResources( INT2 size );   // (re)builds the pyramid textures + persistent SRV/UAV slots
    void RenderBloom();                       // prefilter -> downsample chain -> upsample chain -> additive composite
    bool BloomFoldsIntoTonemap() const;       // the tonemap adds the bloom itself, no composite onto the scene color

    // SMAA anti-aliasing (runtime toggle: RendererSettings.AntiAliasingMode == AA_SMAA). Mirrors the D3D11
    // 3-pass post-FX (D3D11SMAA::Render): run on the tonemapped LDR swapchain image right after
    // ResolveSceneToBackBuffer, before Gothic's 2D UI/HUD composites on top (so the HUD stays crisp).
    //   1. Edge detection      color        -> edges
    //   2. Blend-weight calc    edges+LUTs   -> blend
    //   3. Neighborhood blend   color+blend  -> swapchain
    // The color input comes from the display chain (m_LdrScratch below): the swapchain can't be both the
    // SMAA color SRV and the pass-3 RTV at once. The area/search LUTs are precomputed static textures loaded
    // once. Edges/blend USED to be
    // resolution-dependent members (recreated on resize like the bloom pyramid); both are purely single-frame
    // scratch (written then read once then dead, no cross-frame data dependency), so they are now
    // D3D12RenderGraph-managed transient textures acquired fresh every call inside RenderSMAA instead — same
    // conversion DoF's/the god-ray/the underwater scratch textures got. All are bound bindlessly (SRV heap
    // index -> b0 root const).
    std::unique_ptr<D3D12Texture> m_SmaaAreaTex;                     // precomputed area LUT (160x560 R8G8), loaded once
    std::unique_ptr<D3D12Texture> m_SmaaSearchTex;                   // precomputed search LUT (66x33 R8), loaded once
    bool m_SmaaTexturesLoaded = false;
    bool LoadSmaaTextures();                  // one-time: load the area + search LUTs from system\GD3D11\Textures
    // Registers its passes onto the caller's SHARED per-frame D3D12RenderGraph — see D3D12DoF.cpp's file
    // header / D3D12RenderDepthOfField's declaration above for why.
    void RenderSMAA( class D3D12RenderGraph& graph );
    // The three SMAA passes over a `size` image. begin/end bracket them: begin (at execute time) names the source SRV
    // and destination, end restores the source. Display chain = the display-res steps; FSR 1 late = render-res pair.
    struct DisplayChainStep;
    void AddSmaaPasses( class D3D12RenderGraph& graph, INT2 size, std::function<DisplayChainStep( D3D12CmdList& )> begin,
        std::function<void( D3D12CmdList& )> end );
    bool UseReducedSmaa() const;   // integrated GPUs: edge + blend-weight passes capped at the MEDIUM preset

    // --- The post-tonemap DISPLAY CHAIN -------------------------------------------------------------------
    // SMAA, sharpen and the underwater FX each read the finished display image and write it back, which a
    // texture cannot do to itself, so they ping-pong through two scratches; the LAST one renders into the real
    // display target, which can never be a chain source (the swapchain is RENDER_TARGET_OUTPUT only).
    // Both match the display target byte-for-byte and rest in RENDER_TARGET; rebuilt on resize.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_LdrScratch[2];
    UINT m_LdrScratchSrvSlot[2] = { UINT_MAX, UINT_MAX };
    D3D12_CPU_DESCRIPTOR_HANDLE m_LdrScratchRtv[2] = {};   // RTV heap slots kBackBufferMax+6 / +7
    bool m_LdrCopyReady = false;              // scratch 0 exists; every chain pass guards on it
    bool CreateLdrScratch( UINT index );      // 1 only exists once a chain of two passes needed it
    bool m_LdrScratchNeedsDiscard = false;    // fresh scratches must be initialized before first draw (debug layer #1422)
    bool CreateLdrCopyResource( INT2 size );  // (re)builds both scratches + their SRVs/RTVs
    // World frame captured once on pause/save entry, shown behind menu frames that never render the world.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_MenuBackdrop;
    bool m_MenuBackdropValid = false;
    bool m_MenuBackdropCapture = false;       // a forced capture render is in flight
    bool m_MenuBackdropTried = false;         // capture attempted during this pause
    uint32_t m_MenuBackdropWorld = 0;         // GetWorldDraws of the image it shows
    bool EnsureMenuBackdrop();                // lazily creates m_MenuBackdrop (once per resize)

    // Where the finished display image currently lives: -1 = the real display target, 0/1 = that scratch.
    // Only ever non-negative between the tonemap resolve and the end of the chain.
    int m_DisplaySlot = -1;
    int m_DisplayChainRemaining = 0;   // chain passes still expected this frame; the last one writes the real target
    int m_DisplayChainSrc = -1;        // scratch currently transitioned to shader-read by BeginDisplayChainStep

    /** One step of the display chain: Src is the finished image (shader-read), Dst/DstRtv the target to
        render into - never the same resource. When Valid() is false the caller must skip its work. */
    struct DisplayChainStep {
        UINT                        SrcSrvSlot = UINT_MAX;
        Rhi::Resource*             Dst = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE DstRtv = {};
        bool Valid() const { return SrcSrvSlot != UINT_MAX && Dst != nullptr; }
    };
    DisplayChainStep BeginDisplayChainStep( D3D12CmdList& cmdList );
    void EndDisplayChainStep( D3D12CmdList& cmdList );
    void PlanDisplayChain();   // counts the passes that will run and points the resolve at scratch 0
    void FinishDisplayChain( D3D12CmdList& cmdList );   // safety net: copy back if a predicted pass bailed
    // The guards of the three chain passes, so PlanDisplayChain and the passes themselves cannot drift apart.
    bool WillRunSMAA() const;
    bool WillRunSharpen() const;
    bool WillRunUnderwaterFX() const;
    const class D3D12Texture* UnderwaterDistortionTexture() const;   // distortion2.dds, or the 1x1 white fallback
    // The display target ignoring the chain — what GetDisplayTarget()/GetDisplayRtv() return once it is done.
    Rhi::Resource*             RealDisplayTarget() const;
    D3D12_CPU_DESCRIPTOR_HANDLE RealDisplayRtv() const;

    // Post-tonemap sharpening (RendererSettings.SharpeningMode / SharpenFactor — SHARPEN_CAS by default, same
    // as D3D11). Runs on the tonemapped LDR swapchain right after RenderSMAA, before Gothic's 2D UI/HUD
    // composites on top, mirroring D3D11's "Sharpen" render-graph pass placement.
    void RenderSharpen();                     // guards on WillRunSharpen(); one display-chain step
    // Final brightness/contrast over the finished image, UI included (D3D11 does this in its swapchain blit).
    // Called from Present after the 2D UI and before ImGui. While a slider is off 1.0 the whole frame draws into
    // m_CorrectionInput instead of the display target, and this pass writes the corrected image to the latter.
    void ApplyDisplayGammaCorrection();
    void DrawDisplayGammaCorrection( D3D12_CPU_DESCRIPTOR_HANDLE target );   // m_CorrectionInput rests in RENDER_TARGET
    struct DisplayCorrection {
        float Brightness = 1.0f;
        float Gamma = 1.0f;
        bool  Active = false;   // false: both sliders are at 1.0 (0.99 < x < 1.01) and the values above exactly 1
    };
    static DisplayCorrection GetDisplayCorrection();
    bool CreateCorrectionInput();
    Microsoft::WRL::ComPtr<Rhi::Resource> m_CorrectionInput;   // display format and size; rests in RENDER_TARGET
    D3D12_CPU_DESCRIPTOR_HANDLE m_CorrectionInputRtv = {};     // RTV heap slot kBackBufferMax+14
    UINT m_CorrectionInputSrvSlot = UINT_MAX;
    bool m_DrawToCorrectionInput = false;   // decided once per frame (OpenFrame), over when the pass ran

    // Underwater screen effect — port of D3D11GraphicsEngine::DrawUnderwaterEffects (D3D12Underwater.cpp).
    // Runs only while GothicAPI::IsUnderWater(), in the same frame slot D3D11 uses: on the finished LDR image,
    // after the sharpen pass and before Gothic's 2D UI/HUD composites on top (the HUD must not be blurred or
    // distorted). Three passes — quarter-res Gaussian H, quarter-res Gaussian V (both tinted by
    // kUnderwaterColorMod), then a full-res distorted composite back over the display target. The two blur
    // targets are compute-written, which is why they need no RTV heap slot; the composite has to be a graphics
    // pass because the display target has no UAV.
    //
    // USED to be built lazily as members the first time the player went under water (same reasoning as DoF's
    // old members — rare state, 32-bit VA is scarce). Both were purely single-frame scratch (written then
    // read once then dead, no cross-frame data dependency), so they are now D3D12RenderGraph-managed
    // transient textures acquired fresh every call inside DrawUnderwaterEffects instead — same conversion
    // DoF's and the god-ray mask/zoom textures got (see D3D12DoF.cpp / D3D12Fog.cpp). No lazy-creation flags
    // or resize hook needed any more either.
    // Registers its passes onto the caller's SHARED per-frame D3D12RenderGraph — see D3D12DoF.cpp's file
    // header / D3D12RenderDepthOfField's declaration above for why.
    void DrawUnderwaterEffects( class D3D12RenderGraph& graph );   // no-op unless underwater; guards on the PSOs + m_LdrCopyReady

    // Simple screen-space AO (plan item #4, "SAO"): resolution-dependent R8_UNORM textures (m_AOMask holds the
    // final blurred result; m_AOBlurTemp is the horizontal-blur scratch target), recreated on resize like the
    // bloom pyramid. RenderSSAO dispatches main-estimate -> blurH -> blurV (Shaders/D3D12/SSAO.hlsl) and leaves
    // m_AOMask in PIXEL_SHADER_RESOURCE for the lit geometry passes (World/Vob/Skeletal PS) to sample bindlessly.
    // m_ActiveAOMaskSrvSlot is refreshed every frame by RenderSSAO: the AO mask's slot when SSAO ran, else the white texture's
    // slot (mask = no occlusion) — mirrors D3D11's white-clear "AO disabled" default.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_AOMask;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_AOBlurTemp;
    UINT m_AOMaskSrvSlot = UINT_MAX;    // bindless index the lit PS reads (final blurred result)
    UINT m_AOMaskUavSlot = UINT_MAX;    // main-pass output + blur-pass-2 output
    // Second UAV over the SAME m_AOMask texels, typed R8_UINT instead of R8_UNORM. That is why m_AOMask is
    // created R8_TYPELESS: XeGTAO's denoise writes the AO term as a raw `uint(value * 255 + 0.5)` (Intel's
    // packing, shared with its bent-normal variant), while every reader — the lit pixel shaders and the simple
    // SSAO blur — wants a float in [0,1]. An R8_UNORM SRV over the same bits decodes that byte back to exactly
    // the value written, so the two AO implementations can share one output texture and one consumer path
    // without either shader converting.
    UINT m_AOMaskUintUavSlot = UINT_MAX;
    UINT m_AOBlurTempUavSlot = UINT_MAX; // blur-pass-1 output
    // The blur passes' SRV descriptor TABLE needs its 2 entries (AO input, depth) heap-contiguous — m_DepthSrvSlot
    // lives elsewhere in the heap, so each direction gets its own 2-slot pair with a private copy of the depth
    // view. Written ONCE per (re)creation (CreateAOResources, after CreateDepthBuffer) — unlike the bloom
    // pyramid's per-frame-rewritten pair slots, nothing here changes frame-to-frame, so no double-buffering race.
    UINT m_AOBlurHPairSlot = UINT_MAX;  // [0]=AOMask SRV (raw estimate), [1]=Depth SRV
    UINT m_AOBlurVPairSlot = UINT_MAX;  // [0]=AOBlurTemp SRV, [1]=Depth SRV
    // The single b5/b7/b8 AOCB root constant every lit PS binds — this frame's AO mask heap slot. The matching
    // 1/screen-size lives in the shadow CB instead (see kAoReprojCbOffset): the World root signature sits at
    // 63 of its 64 DWORDs, so two more root constants would not fit there.
    UINT m_ActiveAOMaskSrvSlot = UINT_MAX;
    bool m_AOResourcesReady = false;
    // m_AOMask rests in UNORDERED_ACCESS between RenderSSAO runs, except right after a successful one, which
    // leaves it PIXEL_SHADER_RESOURCE for the lit passes. Toggling AO off skips RenderSSAO entirely, so the
    // flag is what tells the next run whether to flip it back.
    bool m_AOMaskInPixelState = false;
    // The size the AO resources were actually built at (GetAoTargetResolution). Both AO implementations
    // dispatch against THIS, not m_Resolution - see RenderSimpleSSAO/RenderGTAO.
    INT2 m_AoResourceSize = {};
    // --- The AO depth source ---------------------------------------------------------------------------------
    // THIS frame's m_DepthBuffer, read after the Forward+ depth prepass and before any lit pass, so the mask is
    // in this frame's screen space and needs no reprojection. In exchange RenderSSAO round-trips the depth
    // buffer DEPTH_WRITE <-> NON_PIXEL_SHADER_RESOURCE and serialises against the prepass, as BuildHiZ does.
    //
    // 80 bytes of the shared shadow CB, between the wetness block and the sky-IBL tail. Originally just the
    // leading float2 (1/screen-size, to turn SV_Position into a mask UV) plus an unused hole left by an old
    // AO-mask reprojection scheme — now that hole is reused for the OPAQUE-SURFACE SSR reprojection inputs
    // (see D3D12_SSR_WET_SURFACES_PLAN.md / D3D12Ssr.cpp): it needed exactly "a previous-frame view-proj +
    // a depth index", which is precisely what this slot was originally sized for. Packing:
    //   SsrPrevColorIndex/SsrPrevDepthIndex: low 24 bits = bindless SRV heap slot (kSsrIndexMask), top 8
    //     bits = step count (kSsrStepsShift) — MaxSteps rides the color index, RefineSteps the depth index,
    //     mirroring the ORM-slot packing convention in PBRLighting.hlsl's SampleOrm. MaxSteps == 0 means
    //     "SSR off" (matches D3D12Water.cpp's WaterCBData::SsrMaxSteps convention) and is the only bit the
    //     shader needs to check before doing any of the rest of the march.
    //   SsrPrevViewProj: previous frame's UNJITTERED view-projection (same source as MotionCB's
    //     PrevViewProj, D3D12Motion.cpp's m_PrevViewProjUnjittered) — reprojects a world position marched
    //     in THIS frame into the UV space of m_SsrPrevColor/m_SsrPrevDepth.
    // Five HLSL cbuffer layouts (World/Vob/Skeletal/Vegetation/Decal) bake in the offsets after this block,
    // so its total size must stay 80 bytes even as its contents change.
    static constexpr UINT kAoReprojCbOffset = 352;
    static constexpr UINT kAoReprojCbReservedBytes = 80;
    static constexpr UINT kSsrIndexMask = 0x00FFFFFFu;
    static constexpr UINT kSsrStepsShift = 24;
    struct AoScreenCBData {
        float InvResX; float InvResY;
        UINT SsrPrevColorIndex;   // low 24 bits: SRV slot; top 8 bits: SsrMaxSteps (0 = disabled)
        UINT SsrPrevDepthIndex;   // low 24 bits: SRV slot; top 8 bits: SsrRefineSteps
        DirectX::XMFLOAT4X4 SsrPrevViewProj;
    };
    static_assert( sizeof( AoScreenCBData ) == 80, "AoScreenCBData must fill its 80-byte shadow-CB slot exactly" );
    void UploadAoScreenConstants();           // publishes AoInvRes + the SSR reprojection block into the shadow CB (unconditional, every frame)
    bool CreateAOResources( INT2 size );      // (re)builds m_AOMask/m_AOBlurTemp + persistent SRV/UAV slots
    void RenderSSAO();                        // the AO entry point: publishes the AO constants, then runs XeGTAO or simple SSAO
    void RenderSimpleSSAO();                  // main estimate -> separable blur (Shaders/D3D12/SSAO.hlsl)

    // ---- Intel XeGTAO (D3D12GTAO.cpp) ----------------------------------------------------------------------
    // Ground-truth ambient occlusion; this is what AOMode::AO_ASSAO selects on D3D12 (D3D11 keeps its own ASSAO
    // port). Reads the SAME depth-prepass depth the simple SSAO path does and writes the SAME m_AOMask, so the
    // whole consumer side — the bindless fetch in include/ScreenSpaceAO.hlsl — is untouched and the two
    // implementations are interchangeable.
    //
    // Only ONE private intermediate is a persistent member: m_GtaoWorkingDepth (R32_FLOAT, 5 MIPs, view-
    // space depth pyramid; FP32 not Intel's default R16_FLOAT because Gothic's view depths exceed fp16's
    // 65504 ceiling near the horizon). Everything else - reconstructed normals, packed depth edges, the
    // AO-term ping-pong buffers, and the Half-mode downsampled depth - is a D3D12RenderGraph transient
    // acquired fresh every RenderGTAO() call instead. m_GtaoWorkingDepth can't follow: it needs a per-mip
    // UAV 5-level MIP chain, which the render-graph's texture types only support single-mip.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_GtaoWorkingDepth;
    static constexpr UINT kGtaoDepthMipLevels = 5;   // must match XE_GTAO_DEPTH_MIP_LEVELS (hard-coded to 5)
    UINT m_GtaoWorkingDepthSrvSlot = UINT_MAX;                   // full MIP chain, read by the main pass
    UINT m_GtaoWorkingDepthUavSlot[kGtaoDepthMipLevels] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };
    bool m_GtaoResourcesReady = false;
    UINT m_GtaoFrameNumber = 0;                // drives the temporal noise rotation; only advances while TAA is on
    bool CreateGtaoResources( INT2 size );     // (re)builds m_GtaoWorkingDepth + its persistent heap slots
    bool IsGtaoEnabled() const;                // AoMode == AO_ASSAO and every resource/PSO it needs exists
    void RenderGTAO();                         // prefilter -> (normals) -> GTAO integral -> N denoise passes

    // ---- Motion-vector + normal G-buffer (D3D12Motion.cpp) -------------------------------------------------
    // Two extra full-resolution targets the Forward+ DEPTH PREPASS writes alongside depth, via the *GBuf PSO
    // variants (World/Skeletal). Producers only for now — TAA, FSR3 and XeGTAO are the consumers, and none of
    // them exist yet, so nothing in the frame currently READS either target. That is deliberate: it makes this
    // increment independently GPU-verifiable through the debug overlay without changing a single output pixel.
    //
    //   m_VelocityBuffer — RG16F screen-space motion, prevUV - currUV (D3D11's CalculateVelocity convention).
    //                      Cleared to kVelocitySentinel; the prepass overwrites opaque geometry with TRUE
    //                      per-object velocity (static world via camera reprojection, VOBs via the instance
    //                      stream's prevWorld, skeletals via a second skinning pass through the previous bone
    //                      pose); FillCameraVelocity then replaces whatever sentinel is left.
    //   m_NormalBuffer   — RG16F octahedral world-space shading normal (RG8 SNORM without Accurate Normals), the
    //                      XeGTAO/SSGI input (see RenderGTAO / LoadNormal). Untouched by the fill pass: a pixel
    //                      with no prepass coverage has no meaningful normal, so it keeps the kGBufferNormalSentinel
    //                      clear and AO treats it as "no geometry" rather than integrating against an invented
    //                      orientation. With the visibility buffer on, the prepass writes the IDs in its place and
    //                      D3D12VisGBuffer rebuilds it right after the prepass.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VelocityBuffer;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_NormalBuffer;
    D3D12_CPU_DESCRIPTOR_HANDLE m_VelocityRtv = {};   // RTV heap slot kBackBufferMax+4
    D3D12_CPU_DESCRIPTOR_HANDLE m_NormalRtv = {};     // RTV heap slot kBackBufferMax+5
    UINT m_VelocitySrvSlot = UINT_MAX;    // SRV for the debug overlay + future TAA/FSR3 consumers
    UINT m_VelocityUavSlot = UINT_MAX;    // UAV the FillCameraVelocity compute pass writes through (bindless)
    UINT m_NormalSrvSlot = UINT_MAX;      // SRV for the debug overlay + future XeGTAO
    // Visibility buffer (kVisBufferFormat), the prepass' third target while m_Pipelines.VisBuffer; rests like m_NormalBuffer.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_VisBuffer;
    D3D12_CPU_DESCRIPTOR_HANDLE m_VisBufferRtv = {};  // RTV heap slot kBackBufferMax+11
    UINT m_VisBufferSrvSlot = UINT_MAX;
    UINT m_NormalUavSlot = UINT_MAX;   // with the visibility buffer: D3D12VisGBuffer writes m_NormalBuffer through it
    bool VisBufferActive() const { return m_VisBuffer && MotionGBufferActive(); }
    bool m_MotionResourcesReady = false;  // false disables the whole feature (prepass falls back to depth-only)
    bool m_VelocityInPixelState = false;  // tracks RT vs shader-read rest state
    bool m_VisBufferReadable = false;     // m_VisBuffer: shader-read from EndMotionGBuffer to the next BeginMotionGBuffer
    // The combined shader-read state m_VelocityBuffer rests in once FillCameraVelocity has run — the debug
    // overlay reads it from a pixel shader, TAA and FSR3 from compute. Named because FSR3 has to narrow it to
    // the plain NON_PIXEL state for the duration of its dispatch and put it back (see D3D12Fsr.cpp).
    static constexpr D3D12_RESOURCE_STATES kVelocityReadState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    // Camera history. m_PrevViewProjUnjittered is the matrix that rasterized the PREVIOUS frame, captured at the
    // end of each OnStartWorldRendering; m_MotionHistoryValid is false on the first frame of a world and right
    // after a resize, where there is no previous camera and every velocity must read as zero.
    XMFLOAT4X4 m_PrevViewProjUnjittered = {};
    XMFLOAT4X4 m_CurViewProjUnjittered = {};
    bool m_MotionHistoryValid = false;
    // Per-frame-in-flight 256-byte UPLOAD slabs holding MotionCBData, bound as a root CBV by the *GBuf prepass
    // PSOs (b5 world-family / b9 skeletal) and by the fill pass (b0). One allocation per frame in flight rather
    // than a ring: the contents are frame-global, written once in UploadMotionConstants.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_MotionCB[kBackBufferMax];
    uint8_t* m_MotionCBMapped[kBackBufferMax] = {};
    struct MotionCBData {
        XMFLOAT4X4 PrevViewProj;
        XMFLOAT4X4 UnjitteredViewProj;
        XMFLOAT4X4 InvUnjitteredViewProj;
        XMFLOAT4 CameraPosition;   // xyz = eye, w unused; only FillCameraVelocity's sky branch reads it
    };
    static_assert( sizeof( MotionCBData ) == 208, "MotionCBData must match Shaders/D3D12/include/MotionVectors.hlsl" );

    bool CreateMotionResources( INT2 size );  // (re)builds the velocity/normal targets + their RTV/SRV/UAV views
    bool CreateMotionConstantBuffers();       // one-time: the kBackBufferCount persistently-mapped MotionCB slabs
    void UploadMotionConstants();             // captures this frame's camera into MotionCBData (start of world render)
    void BeginMotionGBuffer();                // clears both targets + binds them as the prepass's two RTVs
    void EndMotionGBuffer();                  // flips them back to shader-read and restores the scene-color RT
    void FillCameraVelocity();                // camera-only velocity for every pixel the prepass never covered
    void StoreVobPreviousTransforms();        // end-of-frame snapshot of vob/skeletal transforms for next frame
    void RenderMotionDebugOverlay();          // DisplayVelocity/DisplayNormals debug view over the finished image
    D3D12_GPU_VIRTUAL_ADDRESS GetMotionCbAddress() const;   // 0 when the feature is unavailable
    // ALL-OR-NOTHING gate for the G-buffer prepass. Every prepass PSO must agree with whatever render targets
    // BeginMotionGBuffer bound: if the two G-buffer RTVs are bound, a pass that fell back to its 1-RT
    // depth-only PSO would be a render-target format mismatch (device removal, not a graceful degrade). The
    // four *GBuf PSOs are created by two independent, individually non-fatal paths (CreateDepthPrepassGBuf and
    // the tail of CreateSkeletal), so a partial success is genuinely reachable — hence one gate, tested by
    // BeginMotionGBuffer and by each of the three prepass draws.
    bool MotionGBufferActive() const;
    /** The prepass being drawn has the motion/normal targets bound (the MSAA one is depth only). */
    bool PrepassWritesGBuffer() const { return ( !m_MsaaPhase || m_MsaaVisPhase ) && MotionGBufferActive(); }
    /** Per-instance upload stride. The *GBuf PSOs are the only layouts declaring prevWorld, and CSCull has a
        VOB_NO_MOTION variant, so dropping the tail is safe whenever MotionGBufferActive() is false. */
    UINT VobInstanceStride() const {
        return static_cast<UINT>( MotionGBufferActive() ? sizeof( VobInstanceInfo ) : kVobInstanceStrideNoMotion );
    }
    bool MotionGBufferNeeded() const;   // does any pass actually read velocity/normals this frame? see the impl

    // ---- Temporal anti-aliasing (D3D12Taa.cpp) --------------------------------------------------------------
    // Port of Intel's Graphics Optimized TAA (MIT; Shaders/D3D12/TAAResolve.hlsl carries the attribution). The
    // first real consumer of the motion-vector G-buffer above.
    //
    // Runs on the LINEAR HDR scene colour, after the fog/god-ray composition and before bloom — the standard
    // slot, and the reason the resolve keeps its history in linear HDR (see note 4 in the shader): TAA is then
    // transparent to everything downstream, scene colour in and scene colour out.
    //
    // Two history buffers ping-pong: the resolve reads m_TaaHistory[1 - m_TaaHistoryIndex] and writes
    // m_TaaHistory[m_TaaHistoryIndex], whose .a carries the accumulated confidence weight (Intel's [0.5, 1)
    // range). The rest of the chain reads the result through FinalSceneSrvSlot; it is only copied back over the
    // scene colour when a pass needs it there (TaaResultStaysSeparate).
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_TaaHistory[2];
    UINT m_TaaHistorySrvSlot[2] = { UINT_MAX, UINT_MAX };
    UINT m_TaaHistoryUavSlot[2] = { UINT_MAX, UINT_MAX };
    // The history is always RGBA16F (weight in alpha, full-precision accumulation). With a compressed R11G11B10 scene
    // colour the resolve also writes its RGB here (scene-colour format, UAV) and this is the result; otherwise the
    // history itself is. Both rest in UNORDERED_ACCESS while they are not m_TaaResult.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_TaaSceneOut;
    UINT m_TaaSceneOutUavSlot = UINT_MAX;
    UINT m_TaaSceneOutSrvSlot = UINT_MAX;
    // The resolve's output while the post passes read it in place of the scene colour (not owned). Kept until the next
    // resolve: a paused frame and the savegame thumbnail tonemap it again.
    Rhi::Resource* m_TaaResult = nullptr;
    D3D12_RESOURCE_STATES m_TaaResultState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    UINT m_TaaResultSrvSlot = UINT_MAX;
    bool TaaResultStaysSeparate() const;   // no later pass draws into the scene colour or insists on reading it
    void DropTaaResult();                  // back to its resting state; the post passes read the scene colour again
    UINT m_TaaHistoryIndex = 0;
    // TAA needs the PREVIOUS frame's depth for its disocclusion test — nothing else in the frame keeps one, so
    // this is a private snapshot taken at the end of RenderTAA.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_TaaPrevDepth;
    // Rest state of that snapshot: the combined shader-read state, flipped to COPY_DEST and straight back once
    // per frame by the snapshot copy.
    static constexpr D3D12_RESOURCE_STATES kPrevDepthReadState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    UINT m_TaaPrevDepthSrvSlot = UINT_MAX;
    bool m_TaaPrevDepthValid = false;
    bool m_TaaResourcesReady = false;
    // Cleared on world load / resize / whenever TAA is switched off, so a stale history can never be blended in.
    bool m_TaaHistoryValid = false;

    // Sub-pixel jitter. Uses the SAME FSR3 phase sequence D3D11PFX_TAA::AdvanceJitter does — it is already
    // linked, and sharing it makes the planned FSR3 upscaler a drop-in rather than a second jitter regime.
    // m_TaaJitterPixels is this frame's offset in PIXELS (what the resolve's depth lookup needs); the projection
    // gets it in clip units. Zero whenever TAA is off, so an un-resolved jittered image can never reach the
    // screen.
    XMFLOAT2 m_TaaJitterPixels = { 0.0f, 0.0f };
    // Last frame's offset, also in pixels. The previous depth buffer the resolve's disocclusion test gathers
    // from was rasterized with THIS offset baked in, so the lookup has to put it back on after taking the
    // current one off — see GetDepthConfidenceFactor in Shaders/D3D12/TAAResolve.hlsl.
    XMFLOAT2 m_TaaPrevJitterPixels = { 0.0f, 0.0f };
    int  m_TaaJitterIndex = 0;
    UINT m_TaaFrameNumber = 0;
    bool m_TaaJitterActive = false;

    bool CreateTaaResources( INT2 size );  // (re)builds the history pair + the private previous-depth snapshot
    void AdvanceJitter();                  // per-frame jitter into TransformProj._13/_23 (no-op when TAA is off)
    void RenderTAA();                      // the resolve dispatch
    bool IsTaaEnabled() const;             // AntiAliasingMode == AA_TAA and everything it needs exists

    // ---- FSR 1/2/3 upscalers (D3D12Fsr.cpp) -----------------------------------------------------------------
    // AMD FidelityFX Super Resolution on D3D12 and Vulkan, on the LINEAR HDR scene colour right before the
    // tonemap resolve. FSR 2/3 are AA_FSR (sharing TAA's jitter and motion G-buffer), FSR 1 is spatial.
    // m_FsrOutput is display-res kSceneColorFormat, sampled by the tonemap in place of m_SceneColor.
    void* m_FsrContext = nullptr;      // FfxFsr1Context / FfxFsr2Context / FfxFsr3UpscalerContext per m_FsrContextKind
    int   m_FsrContextKind = 0;        // GothicRendererSettings::E_Upscaler; UPSCALER_DEFAULT = no context
    Microsoft::WRL::ComPtr<Rhi::FsrContext> m_RhiFsr;   // instead of m_FsrContext when the device is in the render host
    // Render host, FSR 1 on the HDR scene (HDR output): EASU and RCAS draws, this between them. Exists = FSR 1 is set up that way.
    Microsoft::WRL::ComPtr<Rhi::Resource>   m_Fsr1HdrEasu;
    D3D12_CPU_DESCRIPTOR_HANDLE m_Fsr1HdrRtv[2] = {};   // m_Fsr1HdrEasu, m_FsrOutput; RTV slots shared with the late order
    bool HasFsrContext() const { return m_FsrContext || m_RhiFsr || m_Fsr1HdrEasu; }
    bool CreateFsr1Hdr();
    void RenderFsr1Hdr();
    void* m_FsrScratch = nullptr;      // backend scratch; must outlive the context
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_FsrOutput;
    UINT m_FsrOutputSrvSlot = UINT_MAX;
    bool m_FsrOutputReady = false;
    bool m_FsrOutputInUavState = false;   // UNORDERED_ACCESS (FSR writes) vs PIXEL_SHADER_RESOURCE (rest)
    // FSR 3's application-owned { dilatedDepth, dilatedMotionVectors, reconstructedPrevNearestDepth }.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_Fsr3Shared[3];
    static constexpr D3D12_RESOURCE_STATES kFsr3SharedRestState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bool m_Fsr3SharedReady = false;
    // Render-res reactive mask for FSR 2/3; rests in RENDER_TARGET. Passed only when the rain draw wrote it.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_FsrReactive;
    D3D12_CPU_DESCRIPTOR_HANDLE m_FsrReactiveRtv = {};   // RTV heap slot kBackBufferMax+8
    bool m_FsrReactiveWritten = false;
    bool m_FsrReset = true;            // drop the temporal history (world load, resize, fresh context/output)
    bool m_FsrRanThisFrame = false;     // drives GetTonemapSourceSrvSlot and the sharpen pass's early-out
    bool m_FsrInitFailed = false;       // don't retry m_FsrFailedKind every frame; cleared by ReleaseFsr
    int  m_FsrFailedKind = 0;
    unsigned int m_LastInputTick = 0;   // g_MainLoopFrameTick of the last OnBeforeInput
    bool m_DlssFailed = false;          // FSR 3 takes over; retried once another upscaler was chosen or the resolution changed
    bool m_FsrDispatchFailureLogged = false;
    // FSR 1 in AMD's order (SDR output): tonemap + SMAA at render res, then our own EASU and RCAS draws as the head of the
    // display chain (Fsr1.hlsl, no FFX context). m_Fsr1LateCtx = FSR 1 is set up that way and m_Fsr1LateTargets exist
    // instead of m_FsrOutput; m_Fsr1LateFrame = this frame's graph takes that path (SMAA must then skip the display chain).
    bool m_Fsr1LateCtx = false;
    bool m_Fsr1LateFrame = false;
    std::unique_ptr<Fsr1LateTargets> m_Fsr1LateTargets;
    UINT m_Fsr1LateSrvSlot[2] = { UINT_MAX, UINT_MAX };           // kept across re-creations (slots are never freed)
    bool Fsr1LateEligible() const;                                // SDR output, display chain and the EASU/RCAS pipelines ready
    bool CreateFsr1LateTargets();                                 // render-res LDR pair
    void ReleaseFsr1Late();                                       // requires an idle GPU
    void RenderFsr1Rcas();                                        // the late order's sharpen step
    bool UseFsr1Late() const;                                     // this frame runs the late order
    void RecordFsr1Late( class D3D12RenderGraph& graph );         // adds the passes that replace FSR + resolve + SMAA

    int  WantedFsrKind() const;                                   // E_Upscaler the settings ask for; DEFAULT = none
    // --- Frame generation (D3D12FrameGen.cpp) ---
    Rhi::FrameGen FrameGenerationWanted() const;
    /** The game camera for the upscaler and frame generation. */
    static Rhi::CameraView CameraForUpscaling();
    void ApplyPendingFrameGenerationChange();
    bool EnsureFrameGenHudless();
    void PrepareFrameGeneration();
    bool CreateNativeSwapChain( INT2 size, Rhi::FrameGen frameGeneration );   // m_SwapChain and its latency waitable
    Microsoft::WRL::ComPtr<Rhi::Resource> m_FrameGenHudless;   // the finished image without the HUD, in the back buffer's format
    D3D12_CPU_DESCRIPTOR_HANDLE m_FrameGenHudlessRtv = {};
    Rhi::FrameGen m_FrameGenSwapchain = Rhi::FrameGen::None;   // what m_SwapChain can generate
    bool m_DlssFgFailed = false;
    bool m_FrameGenPrepared = false;    // this frame's Present will
    bool m_FrameGenReset = true;        // the last frame showed another world
    bool m_FrameGenFailed = false;

    void ApplyPendingUpscalerChange();                            // OnBeginFrame: idles + drops a context of another kind
    void EnsureFsrReady();                                        // lazy build, from AdvanceJitter
    bool CreateFsrOutput( INT2 size, bool drawn = false );                            // display-res HDR UAV target + its SRV
    bool CreateFsrContext( int kind, INT2 renderSize, INT2 upscaleSize ); // FFX interface + context (+ FSR 3 shared)
    bool CreateFsr3SharedResources( const D3D12_RESOURCE_DESC* descs );                           // the three application-owned FSR 3 resources
    bool CreateFsrReactiveMask( INT2 size );                      // render-res R8 RTV the rain draw writes
    bool BindFsrReactiveTarget();                                 // clears + binds scene colour and mask for the rain draw
    void DestroyFsrContext();                                     // requires an idle GPU (FFX frees immediately)
    void ReleaseFsr();                                            // context + shared + output; from the resize paths
    void RenderFsrUpscale();                                      // the dispatch (no-op unless IsFsrEnabled)
    void TransitionFsrOutput( D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after );
    bool IsFsrEnabled() const;                                    // the wanted upscaler is built and its inputs exist
    bool IsTemporalFsrEnabled() const;                            // ... and it is FSR 2/3 (jitter + motion vectors)
    UINT GetTonemapSourceSrvSlot() const;                         // m_FsrOutput when it ran, else m_SceneColor

    // ---- Depth of field (D3D12DoF.cpp) ----------------------------------------------------------------------
    // Compute port of D3D11PFX_DepthOfField::RenderCS (Shaders/D3D12/DoF.hlsl). Three passes on the LINEAR HDR
    // scene colour, in D3D11's slot: after the TAA resolve and BEFORE bloom — D3D11 runs it at the head of its
    // "Post-processing B" block, which is exactly there. Scene colour in, scene colour out, so nothing
    // downstream needs to know it ran.
    //
    //   m_DoFFocus[2]  1x1 R32_FLOAT ping-pong. The auto-focus distance, temporally smoothed against the
    //                  previous frame's value — pass 0 reads [m_DoFFocusIndex] and writes [1 - m_DoFFocusIndex].
    //                  Must persist across frames (that's the whole point of the smoothing), so it stays a
    //                  member, built LAZILY (see CreateDoFResources): DoF is off in a stock config.
    //
    // The half-res bokeh-blur target and the full-res composite scratch USED to live here as members too; they
    // are now D3D12RenderGraph-managed transient textures acquired fresh every call from m_AliasArena instead
    // (see D3D12DoF.cpp's RenderDepthOfField) — first live consumer of the render graph's actual resource
    // system. That also removes the need for the old "did the resolution change without us following" guard:
    // asking the graph for the CURRENT resolution's size every call handles a resize for free.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_DoFFocus[2];
    UINT m_DoFFocusSrvSlot[2] = { UINT_MAX, UINT_MAX };
    UINT m_DoFFocusUavSlot[2] = { UINT_MAX, UINT_MAX };
    UINT m_DoFFocusIndex = 0;
    // The focus textures' initial contents are undefined, so the first resolve must SNAP to the measured depth
    // instead of blending against garbage (DoFCB::FocusValid). Cleared whenever the pair is (re)created.
    bool m_DoFFocusValid = false;
    bool m_DoFResourcesReady = false;
    // Set once creation has been attempted at the current resolution, so a failure (out of heap slots, out of
    // memory) is logged once and not retried every frame while DoF stays enabled. Cleared on resize.
    bool m_DoFCreateAttempted = false;

    bool CreateDoFResources( INT2 size );  // (re)builds the persistent focus ping-pong only
    // Registers its passes onto the caller's SHARED per-frame D3D12RenderGraph (postFxGraph, built in
    // D3D12Scene.cpp's OnStartWorldRendering) instead of building its own — see D3D12RenderGraph.h and
    // D3D12DoF.cpp's file header for why. Class forward-declared below; the .cpp includes D3D12RenderGraph.h.
    void RenderDepthOfField( class D3D12RenderGraph& graph );

    // ---- Sky image-based lighting (indirect light for the Forward+ PBR shaders) -----------------------------
    // Replaces the flat greyscale ambient floor in PBRLighting.hlsl's ComputeSunLightingPBR
    // (`albedo * AmbientStrength * sunLum`), which gave metals NO indirect specular at all — at metallic=1 the
    // Cook-Torrance kD is 0, so armour/weapons/ore went black outside direct light — and made roughness
    // irrelevant to ambient. Two cubes, built by three compute passes (Shaders/D3D12/SkyIbl.hlsl):
    //   m_SkyEnvCube    128^2 RGBA16F, kSkyEnvMips mips. Mip 0 = the analytic sky radiance; mips 1..N are its
    //                   GGX prefilter, mip m == roughness (m/(N-1))^2 (the split-sum specular chain).
    //   m_SkyIrradCube  16^2 RGBA16F, 1 mip. Cosine-convolved irradiance (the diffuse term).
    // Both are tiny by design — ~1.05 MB and ~12 KB of VA, which is what makes this affordable in a 32-bit
    // process (a placed grid of localized probes would not be, and is deliberately left to a later stage).
    // The source is analytic, not a scene capture: the scattering dome's own function when it is drawn, scaled
    // to a gradient of Gothic's zCSkyState colours (see D3D12SkyIbl.cpp).
    static constexpr UINT kSkyEnvSize = 128;   // mip-0 face resolution of the specular cube
    static constexpr UINT kSkyEnvMips = 6;     // 128,64,32,16,8,4 -> roughness 0.0 .. 1.0
    static constexpr UINT kSkyIrradSize = 16;  // irradiance is very low frequency; 16^2 is plenty
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SkyEnvCube;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SkyIrradCube;
    UINT m_SkyEnvSrvSlot = UINT_MAX;               // full-chain TextureCube SRV — the bindless index the lit PS samples
    UINT m_SkyEnvMip0SrvSlot = UINT_MAX;           // mip-0-ONLY TextureCube SRV — the prefilter/irradiance source.
                                                   // Must be mip-0-only: the prefilter writes mips 1..N as a UAV in the
                                                   // same dispatch, so the full-chain view would put one resource in two
                                                   // states at once. RenderSkyIBL splits the barrier per subresource.
    UINT m_SkyEnvUavSlot[kSkyEnvMips] = {};        // one Texture2DArray(6-slice) UAV per mip; filled with UINT_MAX in Create
    UINT m_SkyIrradSrvSlot = UINT_MAX;             // bindless index the lit PS samples for the diffuse term
    UINT m_SkyIrradUavSlot = UINT_MAX;
    bool m_SkyIblResourcesReady = false;
    bool m_SkyIblValid = false;                    // false until the first successful build of a world (reset on world load)
    // The cubes are rebuilt only when the sky state actually moved (time of day / weather / sun), not every
    // frame — the whole chain is ~100k texels of analytic evaluation plus a 2k-texel hemisphere march, which is
    // cheap but pointless to repeat while the player stands still. m_SkyLastParams is the last-built state.
    struct SkyIblParams {
        XMFLOAT3 Zenith = {}; XMFLOAT3 Horizon = {}; XMFLOAT3 Ground = {};
        XMFLOAT3 SunDir = {}; XMFLOAT3 SunColor = {}; float SunIntensity = 0.0f;
        float Overcast = 0.0f;
        float SkyCoupling = 0.0f;   // GSky::GetSkyCoupling: the dome keeps driving the hue into dusk
        XMFLOAT3 AtmoLightPos = {}; XMFLOAT3 AtmoWavelength = {};   // only compared while Atmosphere is set
        bool Indoor = false;
        bool Atmosphere = false;   // the scattering dome drives the upper hemisphere
    };
    SkyIblParams m_SkyLastParams;
    bool m_SkyEnvInReadState = false;              // tracks the rest state of m_SkyEnvCube (see RenderSkyIBL's barriers)
    // Sky-IBL block of the shared shadow CB — before the wet-sky block (kWetSkyCbOffset), after the D3D12ShadowMap::Prepare
    // head [0,256), UploadWetnessConstants [256,352) and the unused AO-reprojection hole [352,432).
    // Riding the CB the lit shaders already bind is what keeps this feature free of root-signature churn:
    // World/Vob/Skeletal/Vegetation all declare ShadowCB at their own register and just gained four fields.
    static constexpr UINT kSkyIblCbOffset = 432;
    struct SkyIblCBData {
        UINT  IrradianceIndex;   // 0xFFFFFFFF -> the lit shaders use the old flat ambient instead
        UINT  SpecularIndex;
        float SpecularMips;      // == kSkyEnvMips, so the PS can map roughness -> mip
        // The COMPLETE ambient scale for the IBL path, premultiplied on the CPU:
        //   SkyIblIntensity (user knob) * kSkyIblNormalize (radiance unit conversion) * ShadowStrength.
        // ShadowStrength enters UNHALVED — unlike AmbientStrength, which D3D12ShadowMap::Prepare halves at night.
        // The IBL branch in ComputeSunLightingPBR therefore multiplies by this and nothing else; only the flat
        // fallback branch still uses AmbientStrength. See UploadSkyIblConstants for the reasoning.
        float Intensity;
    };
    void UploadSkyIblConstants();             // publishes the cube indices into the shadow CB for the lit PS
    bool CreateSkyIblResources();             // one-time: builds both cubes + their persistent SRV/UAV slots
    void RenderSkyIBL();                      // rebuilds the cubes when the sky state moved; no-ops otherwise

    // ---- Procedural atmospheric-scattering sky dome (D3D12Sky.cpp) ------------------------------------------
    // Replaces Gothic's fixed-function sky: ONE indexed draw over GSky's static unit sphere, coloured by the
    // AC_* scattering constants GSky::RenderSky() already computes every frame, instead of the ~5-15 separate
    // zCRenderer draws (two dome layers, colour dome, background tile, screen blend) that ZenGin's
    // zCSkyController_Outdoor::RenderSkyPre() issues and that come back through the D3D7 shim one at a time.
    //
    // Per-frame-in-flight 256-byte UPLOAD CB holding just the AtmosphereConstantBuffer the pixel shader reads
    // at b1. Small and separate on purpose: the sky is drawn very early in OnStartWorldRendering, long before
    // RenderFogAndGodRays / DrawWaterSurfaces fill their own atmosphere blocks, so it cannot share either.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SkyCB[kBackBufferMax];
    uint8_t* m_SkyCBMapped[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_SkyCBGpu[kBackBufferMax] = {};
    bool CreateSkyConstantBuffers();          // one-time: the per-frame-in-flight atmosphere CB ring
    // Draws the dome. Returns false WITHOUT having drawn anything if the pipeline/CB/dome mesh isn't available,
    // which is DrawSky's signal to fall back to the fixed-function sky rather than show an empty sky.
    bool DrawAtmosphereSkyDome();

    // ---- Height fog + god rays (plan item #5) — D3D12 port of D3D11's PostFX composition pass. -------------
    // Two quarter-resolution HDR textures carry the god-ray chain (mask -> radial blur), mirroring D3D11's
    // GetTempBufferDS4() pool textures. USED to be members that rested in UNORDERED_ACCESS between frames
    // like the bloom mips; both are purely single-frame scratch (written then read once then dead, no
    // cross-frame data dependency — unlike bloom's pyramid or TAA's history), so they are now
    // D3D12RenderGraph-managed transient textures acquired fresh every call from m_AliasArena inside
    // RenderFogAndGodRays instead (see D3D12Fog.cpp — same conversion DoF's scratch textures got).
    // The composition itself needs no scene-color copy: it blends premultiplied straight onto m_SceneColor
    // (see Shaders/D3D12/HeightFog.hlsl's header for why that's equivalent to D3D11's copy-and-lerp).
    //
    // Per-frame-in-flight constant buffer for the composition pass: 512 B split into two 256-B-aligned
    // blocks — [0,256) the HeightfogConstantBuffer (b0), [256,512) the AtmosphereConstantBuffer (b1). Both
    // are filled once per frame in RenderFogAndGodRays from the exact same GAPI/GSky values D3D11 uses.
    static constexpr UINT kFogAtmosphereCbOffset = 256;
    // [512,1024): TransparencyFrameData (include/TransparencyFog.hlsl), refilled by PrepareTransparencyFrame.
    static constexpr UINT kTransparencyFrameCbOffset = 512;
    static constexpr UINT kTransparencyFrameCbSize = 512;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_FogCB[kBackBufferMax];
    uint8_t* m_FogCBMapped[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_FogCBGpu[kBackBufferMax] = {};
    // True for frames where the height-fog composition actually runs. The lit geometry shaders' cheap linear
    // distance fog (MakeFogConstants) is D3D12's stand-in for this pass and MUST be suppressed while it runs,
    // or the scene is fogged twice — D3D11's world/VOB/skeletal shaders apply no distance fog at all (their
    // PS_World.hlsl includes FFFog.h but never calls ComputeFog; only the fixed-function 2D/UI emulation does).
    // Evaluated once per frame at the top of OnStartWorldRendering, before any geometry pass reads it.
    bool m_HeightFogActive = false;
    UINT m_GodRaySrvSlot = UINT_MAX;          // this frame's god rays (arena texture), UINT_MAX without them
    bool EvaluateHeightFogActive() const;     // DrawFog && outdoor && resources/PSOs present
    bool CreateFogConstantBuffers();          // one-time: the per-frame-in-flight composition CB ring
    void CreateSkyHazeLut();                  // one-time: the sky-coupled haze table (D3D12Fog.cpp)
    // Registers its passes onto the caller's SHARED per-frame D3D12RenderGraph — see D3D12DoF.cpp's file
    // header / D3D12RenderDepthOfField's declaration above for why.
    void RenderFogAndGodRays( class D3D12RenderGraph& graph );   // god-ray mask+zoom compute, then the fullscreen composition blend

    // --- Low clouds (D3D12LowClouds.cpp) --------------------------------------------------------------------
    // [0,256) LowCloudConstantBuffer (b2), [256,512) the atmosphere (b1); filled once per frame by GenerateLowClouds.
    static constexpr UINT kLowCloudAtmosphereCbOffset = 256;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_LowCloudCB[kBackBufferMax];
    uint8_t* m_LowCloudCBMapped[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_LowCloudCBGpu[kBackBufferMax] = {};
    // This frame's half-resolution layer (arena textures), UINT_MAX while low clouds are off
    UINT m_LowCloudLayerSrvSlot = UINT_MAX;
    UINT m_LowCloudDepthSrvSlot = UINT_MAX;
    UINT m_SkyLowCloudSrvSlot = UINT_MAX;
    // 64^3 RGBA8 tileable cloud noise, filled by CSNoise on the first frame that draws clouds
    Microsoft::WRL::ComPtr<Rhi::Resource> m_LowCloudNoise;
    UINT m_LowCloudNoiseSrvSlot = UINT_MAX;
    UINT m_LowCloudNoiseUavSlot = UINT_MAX;
    bool m_LowCloudNoiseReady = false;
    bool CreateLowCloudConstantBuffers();
    void GenerateLowClouds();                                      // before water, which reflects the layer
    void AddLowCloudCompositePass( class D3D12RenderGraph& graph );   // after the fog composition
    bool EnsureLowCloudNoise();                                    // fills the noise on first use (low clouds, fog zones)

    // --- Fog zone volumes (D3D12FogZones.cpp) ----------------------------------------------------------------
    // [0,1280) FogZoneConstantBuffer (b2), [1280,1792) the atmosphere (b1); filled once per frame by GenerateFogZones.
    static constexpr UINT kFogZoneAtmosphereCbOffset = 1280;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_FogZoneCB[kBackBufferMax];
    uint8_t* m_FogZoneCBMapped[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_FogZoneCBGpu[kBackBufferMax] = {};
    // This frame's half-resolution layer (arena textures), UINT_MAX while no zone is drawn
    UINT m_FogZoneLayerSrvSlot = UINT_MAX;
    UINT m_FogZoneDepthSrvSlot = UINT_MAX;
    bool m_FogZoneSubView = false;           // the camera is inside a _SUB zone: the composite dims the view out
    bool m_FogZoneCompositeActive = false;   // mist layer drawn, or the camera is inside a _SUB zone
    bool CreateFogZoneConstantBuffers();
    void UploadFogSubConstants();            // the _SUB zone block of the shadow CB; every frame, from UploadWetnessConstants
    void GenerateFogZones();                                       // after the low clouds, same half-res scheme
    void AddFogZoneCompositePass( class D3D12RenderGraph& graph );   // after the low cloud composite

    // ---- Water refraction / reflection (D3D12Water.cpp) — port of D3D11's DrawWaterSurfaces + PS_Water ----
    // Water is drawn OPAQUE and does its own see-through compositing from copies of the finished opaque
    // scene, exactly like D3D11 (which CopyTextureToRTVs the HDR backbuffer into PfxRenderer's temp buffer
    // and CopyDepthStencil()s the depth before the water Z-prepass). Both copies must be taken BEFORE the
    // water Z-prepass writes the surface's own depth, or the refraction would read water-vs-water.
    //
    // USED to be allocated lazily as members the first frame a world actually rendered water (~24 MB of
    // 32-bit VA at 1080p, which menus, indoor worlds and water-free maps should not pay). Both are purely
    // single-frame scratch (copied from the opaque scene, read by the water shader, then dead — no
    // cross-frame data dependency), so they are now D3D12RenderGraph-managed transient textures acquired
    // fresh every call inside DrawWaterSurfaces instead — same conversion DoF's/the god-ray/the underwater/
    // SMAA scratch textures got (see D3D12DoF.cpp for the pattern). DrawWaterSurfaces is a BaseGraphicsEngine
    // override (fixed signature, no graph parameter), so — unlike the postFxGraph-fed functions — it builds
    // its own small LOCAL D3D12RenderGraph; that is safe now that D3D12AliasedTextureArena::ReserveNamedRange
    // dedups by name across the WHOLE arena, not per-graph-instance (see its comment).
    //
    // The depth copy is created as plain R32_FLOAT (not R32_TYPELESS + ALLOW_DEPTH_STENCIL like the old
    // member): CopyResource only requires format-FAMILY compatibility (R32_TYPELESS and R32_FLOAT share one),
    // not matching resource flags, and this copy is never bound as an actual depth target — only ever
    // CopyResource's destination and an SRV source — so ALLOW_DEPTH_STENCIL was never actually required.

    // reflect_cube.dds as a real TextureCube — the static sky/environment reflection D3D11 binds at t3, and
    // the fallback whenever an SSR ray misses or leaves the screen. D3D12Texture is Texture2D-only, so this
    // is loaded by a small dedicated 6-face DDS parser in D3D12Water.cpp rather than through it.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_ReflectionCube;
    UINT m_ReflectionCubeSrvSlot = UINT_MAX;   // UINT_MAX => shader skips the cube (SSR/refraction only)

    // Per-frame-in-flight water CB: 512 B split into two 256-B-aligned blocks — [0,256) the WaterCB the
    // shader declares at b2, [256,512) the AtmosphereConstantBuffer at b1. Water runs long BEFORE
    // RenderFogAndGodRays, so it cannot share m_FogCB's atmosphere block (that one is only filled when the
    // height-fog composition actually runs, later in the frame).
    static constexpr UINT kWaterAtmosphereCbOffset = 512;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_WaterCB[kBackBufferMax];
    uint8_t* m_WaterCBMapped[kBackBufferMax] = {};
    D3D12_GPU_VIRTUAL_ADDRESS m_WaterCBGpu[kBackBufferMax] = {};

    bool LoadReflectionCube();                // one-time, non-fatal (mirrors LoadDistortionTexture)
    bool CreateWaterConstantBuffers();        // one-time: the per-frame-in-flight water/atmosphere CB ring

    // 4x1 R32_FLOAT average on-screen sky (rgb, valid) for water pixels whose sky march misses
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_WaterSkyAverage;
    UINT m_WaterSkyAverageSrvSlot = UINT_MAX;
    UINT m_WaterSkyAverageUavSlot = UINT_MAX;
    D3D12_RESOURCE_STATES m_WaterSkyAverageState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool m_WaterSkyAverageHistoryValid = false;   // false until a dispatch has reset the undefined contents
    bool CreateWaterSkyAverage();             // one-time, non-fatal
    bool UpdateWaterSkyAverage( UINT sceneSrvSlot, UINT depthSrvSlot );

    // ---- Opaque-surface SSR temporal history (D3D12Ssr.cpp) ----
    // Reflecting on-screen OPAQUE geometry from inside the Forward+ lit pass has a chicken-and-egg problem:
    // the pass shading pixel P cannot see the finished color/depth of pixels the GPU hasn't rasterized yet
    // THIS frame. D3D12Water.cpp dodges this by running AFTER the opaque pass and reading a same-frame copy,
    // but that trick only works for a surface (water) that is itself drawn after everything it reflects —
    // it cannot make opaque geometry reflect other opaque geometry within one pass.
    //
    // The standard fix for a forward renderer with no G-buffer is TEMPORAL SSR: march against the PREVIOUS
    // frame's finished opaque color+depth (reprojected with the camera-history matrices already tracked for
    // motion vectors, m_PrevViewProjUnjittered/m_CurViewProjUnjittered — see D3D12Motion.cpp), at the cost of
    // a one-frame lag. Single buffer, not ping-ponged: mirrors D3D12Taa.cpp's m_TaaPrevDepth reasoning
    // exactly — this frame's consumer (a future SSR march in World.hlsl/Vob.hlsl/Skeletal.hlsl) reads it
    // EARLY in the frame and CaptureSsrOpaqueHistory overwrites it LATER in the same frame, after opaque
    // geometry is final; since the whole frame executes in submission order on one direct queue, that read
    // always happens-before that write, so no second buffer is needed to avoid a cross-frame race.
    //
    // Readers: the AO pass (previous frame) and the transparent passes' gamma-space add (this frame).
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SsrPrevColor;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SsrPrevDepth;
    static constexpr D3D12_RESOURCE_STATES kSsrPrevReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    UINT m_SsrPrevColorSrvSlot = UINT_MAX;
    UINT m_SsrPrevDepthSrvSlot = UINT_MAX;
    bool m_SsrHistoryValid = false;   // false until the first CaptureSsrOpaqueHistory() has run this world/resize
    // The GPU gate (Shaders/D3D12/SsrGate.hlsl): the snapshot is copied by a compute pass whose dispatch the lit
    // shaders' "a pixel wants SSR" flag decides; the march checks on the GPU that last frame took one.
    UINT m_SsrPrevColorUavSlot = UINT_MAX;
    UINT m_SsrPrevDepthUavSlot = UINT_MAX;
    Microsoft::WRL::ComPtr<Rhi::Resource>         m_SsrGate;        // 64 B raw buffer, see SsrGate.hlsl for the layout
    Microsoft::WRL::ComPtr<Rhi::CommandSignature> m_SsrGateDispatchSig;
    UINT m_SsrGateUavSlot = UINT_MAX;
    bool m_SsrGateResetPending = true;   // the next CSBegin marks the history invalid (new textures, new buffer)
    static constexpr UINT kSsrGateArgsOffset = 8;
    static constexpr UINT kSsrGateSkyArgsOffset = 24;   // { taken, 1, 1 }: the water sky average over the snapshot
    bool m_SsrGatedThisFrame = false;      // the snapshot went through the gate: the GPU decided whether it was taken
    bool m_WaterVisibilityTested = false;  // DrawWaterVisibility ran: visible water sets the gate flag itself
    // Water draw modes, resolved once per frame (the ocean simulation runs in ResolveWaterModes).
    bool m_WaterModesReady = false, m_WaterOceanSimulated = false, m_WaterTessWaves = false, m_WaterRipplesReady = false;
    void ResolveWaterModes();
    void DrawWaterVisibility();   // before CaptureSsrOpaqueHistory; see Water.hlsl PSVisible
    bool SsrGateReady() const;
    void RunSsrGate( Rhi::PipelineState* pso, UINT mode );   // one CSBegin/CSArgs thread
    void BeginSsrGateFrame();                                  // CSBegin, before the lit passes
    void CopySsrHistoryGated();                                // CSCopy through the indirect dispatch CSArgs sized
    bool m_OpaqueSceneCapturedThisFrame = false;   // reset in OnBeginFrame; transparency reads the copy as THIS frame's
    bool CreateSsrHistoryResources( INT2 size );   // (re)builds the two persistent history textures + their SRVs
    // Copies the finished opaque scene color+depth; post-opaque/pre-water. Also the gamma-space-add reference
    // for the transparent passes, so it must run every frame regardless of SSR settings.
    void CaptureSsrOpaqueHistory();
    // This frame's opaque scene copy for the transparent passes, or 0xFFFFFFFF (logged once) if not captured.
    UINT GetOpaqueSceneSrvIndex();

    // ---- Screen-space GI (D3D12SSGI.cpp, Shaders/D3D12/SSGI.hlsl) -------------------------------------------
    // Half-res one-bounce diffuse GI traced against the prepass depth/normals, lit by m_SsrPrevColor. The lit
    // passes read m_SsgiOutput through the shadow CB's SSGI block (kSsgiCbOffset).
    enum ESsgiTexture { SSGI_TRACE, SSGI_HISTORY0, SSGI_HISTORY1, SSGI_OUTPUT, SSGI_TEXTURE_COUNT };
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SsgiTextures[SSGI_TEXTURE_COUNT];
    UINT m_SsgiSrvSlots[SSGI_TEXTURE_COUNT] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };
    UINT m_SsgiUavSlots[SSGI_TEXTURE_COUNT] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };
    INT2 m_SsgiSize = INT2( 0, 0 );
    bool m_SsgiResourcesReady = false;
    bool m_SsgiHistoryValid = false;
    UINT m_SsgiHistoryIndex = 0;        // which history texture this frame writes
    UINT m_SsgiFrame = 0;               // counts RenderSSGI calls; drives the ray rotation
    UINT m_SsgiLastRenderedFrame = 0;   // m_SsgiFrame of the last traced frame, to drop stale history
    UINT m_ActiveSsgiSrvSlot = UINT_MAX;   // what the lit passes read this frame (UINT_MAX = GI off)
    bool CreateSsgiResources( INT2 renderSize );
    bool IsSsgiEnabled() const;
    void RenderSSGI();                  // after RenderSSAO; publishes the SSGI CB block every frame
    void UploadSsgiConstants();

    // ---- Probe-volume GI (D3D12DDGI.cpp, Shaders/D3D12/DDGI.hlsl) ---------------------------------------------
    // A camera-centred box of probes traced against the ray-traced scene; the lit passes read the atlases
    // through the shadow CB's DDGI block (kDdgiCbOffset). Atlases ping-pong: [parity][kind].
    enum EDdgiAtlas { DDGI_IRRADIANCE, DDGI_DISTANCE, DDGI_ATLAS_COUNT };
    Microsoft::WRL::ComPtr<Rhi::Resource> m_DdgiAtlas[2][DDGI_ATLAS_COUNT];
    UINT m_DdgiSrvSlots[2][DDGI_ATLAS_COUNT] = { { UINT_MAX, UINT_MAX }, { UINT_MAX, UINT_MAX } };
    UINT m_DdgiUavSlots[2][DDGI_ATLAS_COUNT] = { { UINT_MAX, UINT_MAX }, { UINT_MAX, UINT_MAX } };
    Microsoft::WRL::ComPtr<Rhi::Resource> m_DdgiRayBuffer;   // uint2 per ray, rests in UNORDERED_ACCESS
    UINT m_DdgiRayUavSlot = UINT_MAX;
    int m_DdgiQuality = -1;             // quality the resources were made for, -1 = none
    int m_DdgiCounts[3] = {};
    UINT m_DdgiRays = 0;
    UINT m_DdgiIrrAtlasSize[2] = {}, m_DdgiDistAtlasSize[2] = {};
    UINT m_DdgiCurrent = 0;             // parity holding the newest atlases
    bool m_DdgiHistoryValid = false;
    int m_DdgiOrigin[3] = {};           // probe-grid min corner of the newest atlases
    float m_DdgiHistorySpacing = 0.0f;
    bool m_DdgiPublished = false;       // the lit passes read the atlases this frame
    bool EnsureDdgiResources( int quality );
    bool IsDdgiEnabled() const;
    float DdgiSceneRadius() const;      // VOB reach the probes need from the ray-traced scene, 0 = off
    void RenderDDGI();                  // after TraceRtShadows; publishes the DDGI CB block every frame
    void UploadDdgiConstants();
    void ResetDdgiHistory() { m_DdgiHistoryValid = false; }
    // Lights for ray hits (DDGI probes, RT water reflections): every registered non-static light around the camera,
    // not just the visible ones, so a torch behind it still lights what rays hit. Moving ones first, then nearest.
    static constexpr UINT kRtMaxLights = 64;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_RtLightBuffer[kBackBufferMax];   // GPULight[kRtMaxLights]
    uint8_t* m_RtLightPtr[kBackBufferMax] = {};
    UINT m_RtLightSrv[kBackBufferMax] = { UINT_MAX, UINT_MAX, UINT_MAX };
    UINT m_RtLightCount = 0;
    bool m_RtLightOverflowLogged = false;
    float DdgiLightReach() const;       // how far from the camera a light may still light a probe hit, 0 = off
    void GatherRtLights();              // once per world frame, before RenderDDGI
    // Glowing spell effects as lights (GothicAPI::GetFrameEffectLights), kept from the particle pass for the
    // next frame's light buffer and probes: the particles are collected after both are built.
    std::vector<EffectLightInfo> m_EffectLights;

    // Transparent-pass self-fog + gamma-space add (include/TransparencyFog.hlsl). Permanent heap CBVs over the
    // three blocks of each m_FogCB[i]; the passes get m_TransparencyFrameIndex (UINT_MAX = feature off).
    UINT m_FogHeightfogCbvSlot[kBackBufferMax] = {};
    UINT m_FogAtmosphereCbvSlot[kBackBufferMax] = {};
    UINT m_TransparencyFrameCbvSlot[kBackBufferMax] = {};
    bool m_TransparencyFrameCbvReady = false;
    bool m_TransparencyFogActive = false;          // RenderFogAndGodRays wrote this frame's fog blocks
    // Sky-coupled haze table (SkyHazeLut.hlsl): 64^2 R16F, baked per frame while the coupling is on. One-time.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SkyHazeLut;
    UINT m_SkyHazeLutSrvSlot = UINT_MAX;
    UINT m_SkyHazeLutUavSlot = UINT_MAX;
    bool m_SkyHazeLutReadable = false;             // in a shader-read state (else UNORDERED_ACCESS)
    UINT m_TransparencyFrameIndex = UINT_MAX;
    // Fogged scene copy for the gamma-space add, taken after the fog pass. Lazy (VA), like the DoF textures.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_TransparencyBackdrop;
    UINT m_TransparencyBackdropSrvSlot = UINT_MAX;
    bool m_TransparencyBackdropAttempted = false;
    bool CreateTransparencyBackdrop( INT2 size );
    UINT CaptureTransparencyBackdrop( bool withDepth = false );   // SRV slot of this frame's copy, or UINT_MAX
    // Depth beside the backdrop for reflective blended surfaces (include/TransparentReflection.hlsl). Lazy: only
    // created once such a surface is drawn.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_TransparencyBackdropDepth;
    UINT m_TransparencyBackdropDepthSrvSlot = UINT_MAX;
    bool m_TransparencyBackdropDepthAttempted = false;
    bool m_TransparencyBackdropDepthValid = false;   // copied this frame
    bool m_FrameTransparentReflections = false;      // this frame draws a reflective blended surface
    UINT m_FrameSkyIrradianceIndex = UINT_MAX;       // UploadSkyIblConstants: the lit passes' IBL ambient this frame
    float m_FrameSkyIblIntensity = 0.0f;
    bool CreateTransparencyBackdropDepth( INT2 size );
    bool TransparentReflectionsActive() const;       // the reflective overlay replaces the env cube this frame
    static bool IsReflectiveTransparency( zCMaterial* mat );
    // Screen-space planar reflections for the flat reflective ice (D3D12Sspr.cpp, Shaders/D3D12/Sspr.hlsl). Lazy.
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SsprHash, m_SsprColor, m_SsprHeight;   // half res: keys, mipped premultiplied RGBA16F, R16F height
    UINT m_SsprSlotBase = UINT_MAX;   // adjacent heap range (D3D12Sspr.cpp)
    UINT m_SsprMips = 0;
    INT2 m_SsprSize = INT2( 0, 0 );
    bool m_SsprAttempted = false;
    bool m_SsprThisFrame = false;   // RenderSspr filled m_SsprColor for the plane below
    float m_SsprPlaneY = 0.0f;
    bool CreateSsprResources( INT2 fullSize );
public:
    static constexpr UINT kSsprMaxMips = 5;
private:
    bool PickSsprPlane();           // the nearest flat reflective sheet this frame; creates the resources
    bool SsprReady() const { return m_SsprThisFrame; }
    UINT SsprSrvSlot() const;       // color SRV; the height SRV follows it; UINT_MAX = none this frame
    void RenderSspr( UINT backdropSlot );
    // The water's own mirror: the nearest flat water plane, from the pre-water copies, before the water draws.
    // The ice pass later in the frame reuses the same targets for its plane.
    bool RenderWaterSspr( UINT sceneSlot, UINT depthSlot );
    float m_WaterSsprPlaneY = 0.0f;
    void DispatchSspr( UINT frameCbv, UINT sceneSlot, UINT depthSlot, float planeY );
    UINT WriteTransparencyCamera( DirectX::XMFLOAT4X4& viewProj, uint32_t& viewport );
    UINT WriteTransparencyCameraToFrame();
    void PrepareTransparencyFrame( UINT backdropSlot );   // after the fog pass, before any transparent draw
    // TF_MODE_* for a Gothic alpha func, as D3D11's TransparencyFogModeForAlphaFunc.
    static uint32_t TransparencyFogModeForAlphaFunc( int alphaFunc );
    static constexpr uint32_t kTransparencyFogBlend = 1;
    static constexpr uint32_t kTransparencyFogAdd = 2;

    // Rain/snow particles (D3D12 rain parity, step 1: buffers + CS advance only — no draw yet). Mirrors
    // D3D11Effect's RainBufferStatic/RainBufferDrawFrom, but as plain StructuredBuffers bound via ROOT
    // SRV/UAV (see D3D12PipelineState::AdvanceRain) instead of D3D11's VBV+SRV dual-bind — the CS only
    // ever reads/writes them as StructuredBuffers, so neither needs a descriptor-heap slot at this stage.
    // Rebuilt whenever RainRadiusRange/RainHeightRange/RainNumParticles change, mirroring D3D11Effect::
    // DrawRain_CS's dirty-check (D3D11Effect.cpp:314-316).
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_RainBufferStatic;   // StructuredBuffer<RainParticleStatic>, UPLOAD heap, written once
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_RainBufferDynamic;  // RWStructuredBuffer<RainParticleDynamic>, DEFAULT heap
    // Per-frame rain draw CB, 256-byte blocks: [0] b0 ViewProj, [256] b1 RainInfo, [512] b3 RainShadow.
    static constexpr UINT kRainInfoCbOffset = 256;
    static constexpr UINT kRainShadowCbOffset = 512;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_RainDrawCB[kBackBufferMax];
    uint8_t* m_RainDrawCBMapped[kBackBufferMax] = {};
    UINT  m_RainParticleCount = 0;       // particle count backing the CURRENT buffers (128-aligned, like D3D11's alignedCount)
    float m_RainLastRadius = -1.0f;
    float m_RainLastHeight = -1.0f;
    UINT  m_RainLastNumParticles = 0;
    bool  m_RainBuffersReady = false;
    // m_RainBufferDynamic is created in COMMON (so its one-time initial-data CopyBufferRegion via
    // UploadBufferData can target it — buffers implicitly promote COMMON->COPY_DEST for a copy) and must
    // flip to UNORDERED_ACCESS exactly once before its first CS write; tracks that pending transition.
    bool  m_RainDynamicNeedsInitialBarrier = false;
    // m_RainBufferDynamic round-trips UNORDERED_ACCESS (AdvanceRain's CS writes it) -> NON_PIXEL_SHADER_
    // RESOURCE (DrawRainParticles' VS reads it as a root SRV) each frame, mirroring m_LightGridInPixelState.
    // true right after DrawRainParticles leaves it in the read state; AdvanceRain flips it back before
    // its next dispatch.
    bool  m_RainDynamicInReadState = false;
    bool CreateRainBuffers( UINT numParticles );   // (re)builds the static/dynamic particle buffers
    void AdvanceRain();                             // dispatches the CS advance pass; no-op if disabled/unavailable
    void DrawRainParticles();                       // billboard draw; no-op if disabled/unavailable

    // Rain/snow texture arrays (D3D12 rain parity, step 3): 370-slice raindrop / 256-slice snowflake
    // R8 Texture2DArrays, loaded once and sampled bindlessly (ResourceDescriptorHeap) by Shaders/D3D12/
    // Rain.hlsl's PS. Parsed via the shared DDSArrayLoader.h ParseTextureArrayDDS (device-agnostic CPU
    // parse — D3D11's D3D11Effect::LoadRainResources uses the same parser for its own D3D11 arrays).
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_RainTextureArray;
    UINT m_RainTextureArraySrvSlot = UINT_MAX;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_SnowTextureArray;
    UINT m_SnowTextureArraySrvSlot = UINT_MAX;
    // Each array loads on a worker the first time its weather is active (626 VDFS reads stalled the
    // game thread for seconds); until its slot is published that weather draws nothing.
    std::shared_ptr<struct D3D12RainTextureJob> m_RainTextureJob, m_SnowTextureJob;
    void PollRainTextures( bool snow );
    bool RainTexturesLoading() const;
    bool LoadRainTextureArray( const char* prefix, int count, Microsoft::WRL::ComPtr<Rhi::Resource>& outTex,
        UINT& outSrvSlot );

    // Rain shadowmap (D3D12 rain parity, step 4): a single-slice normal-Z depth map rendered from an
    // orthographic camera looking along the (inverted) rain-velocity direction. Casters are the world mesh
    // (per-draw root consts through D3D12ShadowMap::GetWorldCasterPSO()/m_Pipelines.World.RootSig — see the
    // comment in PrepareRainShadowmap for why non-indirect is fine there) plus the instanced VOBs, which go
    // through the shared VOB command signature as ONE ExecuteIndirect, exactly like a CSM cascade. That is
    // what makes alpha-tested tree canopies, wagons, roofs and market stalls shelter the ground and the
    // raindrops under them. Grass is deliberately NOT a caster: vegetation cards are thin, dense and
    // ground-level, so they would only self-shadow the terrain they stand on.
    static constexpr UINT kRainShadowMapSize = 2048;
    // World-space edge length of the orthographic rain camera, i.e. the map covers ±kRainShadowWorldSpan/2
    // around the player: 49152 units = ~±245 m, at 24 world units (~24 cm) per texel. Sized by COVERAGE, not
    // by the CSM's texel-density rule — outside the map the wetness lookup has to assume open sky, so a
    // border inside view distance shows up as a hard dry line on distant ground. 24 cm/texel still resolves a
    // wagon or a tree crown to a few dozen texels, which is all a rain occluder needs.
    static constexpr float kRainShadowWorldSpan = 49152.0f;
    // Asymmetric depth slab, D3D11Effect::DrawRainShadowmap's numbers: eye pulled kRainShadowUpRange ABOVE
    // the camera (so roofs overhead are captured), far plane at kRainShadowDepth (so ~14000 units of valley
    // BELOW the camera stay inside the map when the player stands on a hill).
    static constexpr float kRainShadowUpRange = 6000.0f;
    static constexpr float kRainShadowDepth = 20000.0f;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_RainShadowMap;
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> m_RainShadowDsvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE m_RainShadowDsv = {};
    UINT m_RainShadowSrvSlot = UINT_MAX;
    bool m_RainShadowResourcesReady = false;
    // Round-trips DEPTH_WRITE (PrepareRainShadowmap writes it) -> ALL_SHADER_RESOURCE each frame, mirroring
    // the CSM map's own DEPTH_WRITE<->read round-trip. ALL_ (not NON_PIXEL_) because two stages read it the same frame: DrawRainParticles'
    // VS (via ResourceDescriptorHeap) and the lit World/Vob/Skeletal PS wetness lookup.
    bool m_RainShadowInReadState = false;
    XMFLOAT4X4 m_RainShadowViewProj = {};   // this frame's combined rain-shadow view*proj (see CB layout note)
    // False until PrepareRainShadowmap has actually produced a camera. Sampling the wetness with the
    // zero-initialized matrix above would divide by w == 0 and feed NaN UVs into the PCF loop.
    bool m_RainShadowViewProjValid = false;
    // Dry-weather refresh of the same map as the sky-visibility source: re-rendered once the camera moved
    // kOcclusionMapRefreshDistance from where it was last drawn, or every kOcclusionMapRefreshFrames.
    static constexpr float kOcclusionMapRefreshDistance = 1500.0f;
    static constexpr UINT  kOcclusionMapRefreshFrames = 120;
    XMFLOAT3 m_OcclusionMapCenter = {};
    UINT     m_OcclusionMapAge = 0;
    Frustum m_RainShadowFrustum;
    // Instanced-VOB rain casters. Same shape as a CSM cascade's VOB casters (D3D12ShadowMap's
    // m_VobDrawArgs/m_VobDrawCount): CollectVisibleVobs against the rain frustum fills m_RainShadowVobs,
    // UploadVobs + BuildVobDrawCommands turn it into one ExecuteIndirect through m_VobDrawOnlyCmdSig, and
    // the bindless alpha-clip caster PSO (PSShadowClipBindless) is what makes tree canopies shelter what is
    // under them instead of casting a solid quad. Own (smaller-capped) ring rather than sharing the
    // main-view one: this pass is built at a different point in the frame and must not disturb it.
    static constexpr UINT kMaxRainVobDrawCommands = 8192;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_RainVobDrawArgs[kBackBufferMax];
    uint8_t* m_RainVobDrawArgsPtr[kBackBufferMax] = {};
    UINT     m_RainVobDrawCount = 0;   // built by PrepareRainShadowmap, consumed by RecordRainShadowmap
    UINT     m_RainVobOpaqueDrawCount = 0;   // alpha-test partition — see m_WorldOpaqueDrawCount
    // The GPU scene / GPU world culled this frame's static VOB / world casters into their rain view.
    bool     m_RainSceneCasters = false;
    bool     m_RainWorldGpu = false;
// Bucket-per-visual collection target; grown by OnAddVob and reset by OnLoadWorld alongside the
    // main-view / per-cascade views, since the bucket index IS the visual index.
    RenderView m_RainShadowVobs;
    bool CreateRainShadowResources();   // one-time (or on-demand retry) DSV/SRV + resource creation
    bool CreateRainVobArgRings( UINT commandStride );   // called from CreateVobIndirect, next to the cascade rings
    // Split for deferred recording like the other two shadow passes: PrepareRainShadowmap computes the rain-light
    // camera and resolves the visible world-mesh + VOB casters (BSP walks, bindless material indices, instance
    // ring upload) on the main thread; RecordRainShadowmap issues the resulting depth-only draws into whichever
    // list it is handed.
    void PrepareRainShadowmap();
    void CollectRainShadowVobs();   // the VOB half of PrepareRainShadowmap (cull -> instance upload -> arg build)
    void RecordRainShadowmap( D3D12CmdList& cmdList );

    // Scene wetness ("wet ground"): the port of D3D11's deferred ApplySceneWettness into the Forward+ lit
    // pixel shaders (Shaders/D3D12/include/Wetness.hlsl). All of its inputs ride in the TAIL of the shared
    // per-frame shadow CB (m_ShadowCB), starting at kWetnessCbOffset — D3D12ShadowMap::Prepare owns bytes
    // [0, kWetnessCbOffset) and this owns [kWetnessCbOffset, ...). It must run AFTER PrepareRainShadowmap
    // (which computes m_RainShadowViewProj for this frame) but before any lit draw binds the CB.
    static constexpr UINT kWetnessCbOffset = 256;
    struct WetnessCBData {
        XMFLOAT4X4 RainViewProj;
        float SceneWetness; float RainFxWeight; float RainTime; UINT RainShadowIndex;
        UINT  DistortionIndex; float RainShadowMapSize; float WetLightReflections;
        float IndoorAmbientStrength;   // flat ambient under cover (ComputeSunLightingPBR): unhalved, white sun; capped by the open-sky level
    };
    // Also written by UploadWetnessConstants, after the sky-IBL block: the height-fog tint wet ground reflects,
    // AC_LightPos.y, and the world-space moon direction + above-horizon fade (Wetness.hlsl ApplyWetCoat).
    static constexpr UINT kWetSkyCbOffset = 448;
    struct WetSkyCBData {
        XMFLOAT3 SkyTint; float SunHeight;
        XMFLOAT3 MoonDir; float MoonFade;
        XMFLOAT3 NightFill; float MoonMainLight;   // gamma-space night fill; 1 while the moon casts the shadows
        float BacklitStrength;                     // 0 when backlit vegetation is off
    };
    void UploadWetnessConstants();
    // The shadow CB's last 12 bytes, for the transparent pixel shaders' inline sun ray (RtSunInline.hlsl)
    static constexpr UINT kRtSunCbOffset = kWetSkyCbOffset + sizeof( WetSkyCBData );
    struct RtSunCBData {
        UINT SceneIndex;   // first RtScene.hlsl heap descriptor + 1; 0 = no ray, the CSM
        float Distance;    // RayTracedSunShadowDistance
        float FadeBand;    // D3D12RayTracing::SunFadeBand
    };
    static_assert( kRtSunCbOffset + sizeof( RtSunCBData ) == 512, "RtSunCBData is followed by the far-field block" );
    /** Every frame before the transparency queue: the scene the blended surfaces trace their sun against. */
    void UploadRtSunConstants();
    /** Before the lit passes: builds the ray-traced scene metal objects reflect and publishes their constants. */
    void PrepareMetalReflections();
    bool MetalRtWanted() const;
    bool m_MetalRtTraced = false;   // this frame's object shaders trace the scene
    // Static-light far field (StaticLightFarField.h): the crossfade band the lit shaders blend over
    static constexpr UINT kFarFieldCbOffset = 512;
    struct FarFieldCBData {
        float Near;
        float InvFade;
        UINT  Enabled;
        UINT  SsrGate;   // the SSR copy gate's UAV slot + 1, 0 = none (include/ShadowCB.hlsl SsrGateIndex)
    };
    // Screen-space GI block, written by UploadSsgiConstants; mirrors the SSGI fields of include/ShadowCB.hlsl
    static constexpr UINT kSsgiCbOffset = kFarFieldCbOffset + sizeof( FarFieldCBData );
    struct SsgiCBData {
        UINT  Index;       // half-res GI SRV slot + 1, 0 = off
        float Intensity;
        float HalfResX;
        float HalfResY;
        float ProjA;       // view depth = ProjB / ( device depth - ProjA ), for the depth-aware upsample
        float ProjB;
        float Saturation;  // GILookSettings
        float FogGlow;     // GILookSettings, read with the DDGI block (fog lit by the probes)
    };
    // Probe-volume GI block, written by UploadDdgiConstants; mirrors the DDGI fields of include/ShadowCB.hlsl
    static constexpr UINT kDdgiCbOffset = kSsgiCbOffset + sizeof( SsgiCBData );
    struct DdgiCBData {
        int   Origin[3];        // probe-grid min corner
        UINT  IrradianceIndex;  // SRV slot + 1, 0 = off
        int   Counts[3];
        UINT  DistanceIndex;    // SRV slot + 1
        float Spacing;
        float Intensity;
        float MaxDarkening;     // GILookSettings::Contrast
        float Saturation;
        float IrrInvSize[2];
        float DistInvSize[2];
    };
    // Ground snow block, written by UploadWetnessConstants; mirrors the snow fields of include/ShadowCB.hlsl
    static constexpr UINT kSnowCbOffset = kDdgiCbOffset + sizeof( DdgiCBData );
    struct SnowCBData {
        float Cover;      // GetSnowCover x GroundSnowStrength, 0 while GroundSnow is off (include/Snow.hlsl)
        uint32_t PrintIndex;   // footprint map SRV (D3D12SnowTracks), ~0 = none
        float PrintFill;       // the map's fill clock (see include/SnowPrints.hlsl)
        float PrintDepth;      // world units a full print sinks at this cover
        int32_t PrintOrigin[2];   // the map window's minimum world texel
        // Written later by PrepareMetalReflections (include/MetalReflection.hlsl)
        float MetalStrength;      // EnvMappingStrength, 0 = classic overlay
        uint32_t MetalRtLights;   // RT light buffer SRV slot | count << 20, 0 = none
    };
    // Darkening fog zones, written by UploadFogSubConstants; mirrors the FogSub fields of include/ShadowCB.hlsl
    static constexpr UINT kFogSubCbOffset = kSnowCbOffset + sizeof( SnowCBData );
    struct FogSubCBData {
        XMFLOAT4 CenterAmount[3];     // kFogZoneMaxSub
        XMFLOAT4 InvRadiusInner[3];
    };
    // World tessellation block (b11 WorldTessCB, root CBV at 256-aligned offset); mirrors Shaders/D3D12/include/WorldTess.hlsl
    static constexpr UINT kWorldTessCbOffset = 768;
    struct WorldTessCBData {
        float CamPos[3];
        float MaxFactor;
        float UnitsPerPx;
        float Range;
        float Strength;
        float FadeStart;
        float DispScale;         // HeightMapDepth while tessellating, else 0
        float HeightDepth;       // HeightMapDepth, world units peak-to-peak
        float HeightShadowSteps; // HeightMapShadowSteps
        float HeightShading;     // HeightMapShading as 0/1
        float HeightRange;       // HeightMapRange, world units
        float PomSteps;          // HeightMapPomSteps
        float PomFlags;          // float of a bitmask: bit0 = HeightMapPom && HeightMapShading, bit1 = HeightMapSilhouettes
        float TessActive;        // 1 while the world is tessellated
        // Footprints pressed into the tessellated ground (the DS has no ShadowCB); same values as SnowCBData's
        uint32_t PrintIndex;
        float PrintFill;
        float PrintDepth;        // 0 = no displacement
        float PrintCover;        // ground snow cover (drift noise in the DS)
        int32_t PrintOrigin[2];
        float Debug;             // [Display] WorldTessDebug (test only): 1 = corner classes in the lit world
        float Pad;
    };
    static_assert( sizeof( WorldTessCBData ) == 96, "WorldTessCBData mirrors WorldTessCB" );
    // Fires melting the snow (SnowTracks::HeatSources), after the tessellation block; mirrors ShadowCB.hlsl SnowHeat
    static constexpr UINT kSnowHeatCbOffset = kWorldTessCbOffset + sizeof( WorldTessCBData );
    static constexpr UINT kSnowHeatCbBytes = 8 * 16;   // SNOW_HEAT_MAX float4
    static constexpr UINT kShadowCbSize = 1024;
    static constexpr UINT kViewAxesCbOffset = kSnowHeatCbOffset + kSnowHeatCbBytes;   // PrepareMetalReflections, two float4
    static_assert( kViewAxesCbOffset + 32 <= kShadowCbSize, "the view axes end the shadow CB" );
    static_assert( kSnowHeatCbOffset == 864 && kSnowHeatCbOffset + kSnowHeatCbBytes <= kShadowCbSize, "SnowHeat ends the shadow CB" );
    static_assert( kFarFieldCbOffset + sizeof( FarFieldCBData ) <= kWorldTessCbOffset, "FarFieldCBData ends before the tessellation block" );
    static_assert( kSsgiCbOffset + sizeof( SsgiCBData ) <= kWorldTessCbOffset, "SsgiCBData ends before the tessellation block" );
    static_assert( kDdgiCbOffset == 560 && sizeof( DdgiCBData ) == 64, "DdgiCBData mirrors the DDGI block of ShadowCB.hlsl" );
    static_assert( kDdgiCbOffset + sizeof( DdgiCBData ) <= kWorldTessCbOffset, "DdgiCBData ends before the tessellation block" );
    static_assert( kSnowCbOffset == 624 && sizeof( SnowCBData ) == 32, "SnowCBData mirrors the snow block of ShadowCB.hlsl" );
    static_assert( kSnowCbOffset + sizeof( SnowCBData ) <= kWorldTessCbOffset, "SnowCBData ends before the tessellation block" );
    static_assert( kFogSubCbOffset == 656 && sizeof( FogSubCBData ) == 96, "FogSubCBData mirrors the FogSub block of ShadowCB.hlsl" );
    static_assert( kFogSubCbOffset + sizeof( FogSubCBData ) <= kWorldTessCbOffset, "FogSubCBData ends before the tessellation block" );
    static_assert( kWorldTessCbOffset % 256 == 0 && kWorldTessCbOffset + sizeof( WorldTessCBData ) <= kShadowCbSize, "WorldTessCBData ends the shadow CB" );
    /** Every world frame once the camera is final: the camera/factor block (b11) the HS/DS and the lit world PS read. */
    void UploadWorldTessConstants();
    /** Edit-rate: re-uploads the per-mesh override table (WorldTessOverrides) as geometry stream WorldTessParams; empty table releases it. */
    void UpdateWorldTessTable();
    /** Per frame while height shading or tessellation is on: height SRV slot per diffuse slot into m_MaterialMaps. */
    void UpdateMaterialMaps();
    /** At most once per frame, when dirty: re-uploads m_MaterialMaps to the kMaterialMapsSlot buffer. */
    void UploadMaterialMaps();
    Microsoft::WRL::ComPtr<Rhi::Resource> m_WorldTessTable;
    uint32_t m_WorldTessTableVersion = UINT32_MAX;
    uint32_t m_MaterialMapsTexVersion = UINT32_MAX;   // overrides version the unique-texture list was built for
    std::vector<zCMaterial*> m_WorldTessUniqueTex;   // unique world materials; textures are read from them per frame
    std::vector<uint32_t> m_WorldTessUniqueHeight;   // resolved height SRV slot per unique texture (kMaterialMapsNone = none)
    std::vector<uint32_t> m_WorldTessMeshTex;        // mesh -> index into m_WorldTessUniqueTex (UINT32_MAX = no texture)
    bool m_HeightPomState = false;                   // HeightMapPom && HeightMapShading as last seen
    /** Bumped when the POM setting combo or any world height slot changes; D3D12GpuWorld re-resolves its materials on a change. */
    uint32_t m_HeightPartitionEpoch = 0;
    uint32_t m_MaterialInfoEpochSeen = 0;            // g_MaterialInfoEpoch as last applied (per-material roughness edits)
    std::vector<XMFLOAT4> m_WorldTessScratch;    // copy of GetGpuTable() with .w filled, reused
    // uint2 per diffuse SRV slot (.x height slot, .y reserved), guarded by m_SrvHeapMutex: FreeSrvSlot resets entries off-thread
    std::vector<uint32_t> m_MaterialMaps;
    std::vector<uint32_t> m_MaterialMapsScratch;  // snapshot taken for the upload
    std::vector<std::pair<UINT, uint32_t>> m_MaterialMapsPending;   // (diffuse slot, height slot) resolved outside the lock
    bool m_MaterialMapsDirty = false;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_MaterialMapsBuffer;
    /** CompiledLightmaps' layers as a texture array, uploaded when they changed. */
    void UpdateCompiledLightmaps();
    Microsoft::WRL::ComPtr<Rhi::Resource> m_LightmapArray;
    UINT m_LightmapSrvSlot = UINT_MAX;   // allocated once, then reused
    uint32_t m_LightmapGeneration = 0;
    /** Every frame with the light buffer: the bake's vertex buffer (heap slot kFarFieldVertexSlot) and CB block. */
    void UpdateFarField();
    Microsoft::WRL::ComPtr<Rhi::Resource> m_FarFieldVertexBuffer;
    uint32_t m_FarFieldVersion = UINT32_MAX;
    bool m_FarFieldUploaded = false;
    /** Once per frame before any world pass: uploads MaterialFx::GetWorldWaveSources to heap slot kWorldWaveSourceSlot when it changed. */
    void UpdateWorldWaveSources();
    Microsoft::WRL::ComPtr<Rhi::Resource> m_WorldWaveSourceBuffer;   // a one-element zero placeholder while no world needs it
    uint32_t m_WorldWaveSourceVersion = UINT32_MAX;

    // Dynamic exposure / auto-exposure: a two-pass GPU luminance reduction of the finished HDR scene color,
    // temporally adapted (Pattanaik's technique) toward last frame's value, feeding Tonemap's exposure divisor
    // (mirrors D3D11's D3D11PFX_HDR ping-pong PS_PFX_LumConvert/LumAdapt, but reduces on compute instead of a
    // mip chain). All buffers are root SRV/UAV (StructuredBuffers, no descriptor-heap slots needed).
    // m_LumPartialBuffer is resolution-dependent (recreated on resize like the bloom pyramid): CS_LumReduce
    // writes one {sum,count} per 16x16 thread group, CS_LumAdapt reads + fully consumes it every frame, so it
    // needs no persistent cross-frame state (always UNORDERED_ACCESS at the top of RenderLuminanceAdapt).
    // m_LumAdaptedBuffer is a FIXED single-float buffer created ONCE at Init and never resized — the sole
    // cross-frame GPU state, holding last frame's adapted luminance for CS_LumAdapt to blend against; Tonemap's
    // PSO reads it unconditionally every frame, so its creation is a fatal Init failure like the tonemap PSO
    // itself, not an opt-in effect like bloom.
    UINT m_LumGroupsX = 0, m_LumGroupsY = 0;      // reduce-pass dispatch dims for the current resolution
    UINT m_LumPartialCapacity = 0;                // groups the current m_LumPartialBuffer can hold
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_LumPartialBuffer;
    Microsoft::WRL::ComPtr<Rhi::Resource>      m_LumAdaptedBuffer;       // RWStructuredBuffer<float>[1], persistent
    D3D12_RESOURCE_STATES m_LumAdaptedBufferState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool m_LumAdaptInitialized = false;   // false until the first successful adapt dispatch (snap instead of blend)
    bool CreateLumPartialBuffer( INT2 size );   // (re)builds the resolution-dependent per-group partial-sum buffer
    bool CreateLumAdaptedBuffer();               // one-time: the persistent single-float adapted-luminance buffer
    void RenderLuminanceAdapt();                 // dispatch reduce -> adapt; called before ResolveSceneToBackBuffer

    // Instanced static VOBs (reuses the shared world root sig; slot 0 = packed vertex, slot 1 = per-instance
    // data). Lit PSO/blobs now live in m_Pipelines.World (VobPSO/VobVsBlob/VobPsBlob); the buffers stay here.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_VobInstanceBuffer[kBackBufferMax]; // persistently-mapped upload ring
    uint8_t* m_VobInstanceBufferPtr[kBackBufferMax] = {};
    UINT m_VobInstanceBufferCapacity = 0;                          // grows, see UploadRing
    UINT m_VobInstanceBufferOffset = 0;                            // reset each OnBeginFrame
    // The compacted instance buffer keeps the ring's largest size as its fixed layout (GPU scene region behind it).
    static constexpr UINT kVobInstanceLayoutBytes = 8 * 1024 * 1024;
    bool m_VobInstanceOverflowLogged = false;

    // ---- Shadow-caster VOB instance ring ----------------------------------------------------------------
    // A SEPARATE ring from the main-view one above, statically partitioned into kShadowInstanceRingSlots equal
    // slices: one per CSM cascade, plus one for the rain shadowmap. Each shadow pass writes only its own slice
    // with a LOCAL cursor, which is what lets a cascade's instance upload run on its own worker thread — the
    // main ring's m_VobInstanceBufferOffset is a shared non-atomic cursor and could never be bumped
    // concurrently. Also keeps the shadow passes out of m_VobInstanceBuffer entirely, which the GPU VOB cull
    // binds as an SRV (D3D12Cull.cpp) and sizes its own buffers against.
    // Slice index: cascade c uses slot c; the rain shadowmap uses kRainInstanceRingSlot.
    static constexpr UINT kShadowInstanceRingSlots = kShadowCascades + 1;
    static constexpr UINT kRainInstanceRingSlot    = kShadowCascades;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_ShadowVobInstanceBuffer[kBackBufferMax];
    uint8_t* m_ShadowVobInstanceBufferPtr[kBackBufferMax] = {};
    UINT m_ShadowInstanceSliceCapacity = 0;   // bytes per slot (NOT the whole buffer)
    // Per-slot, so one busy cascade overflowing doesn't silence the warning for the others. Reset each
    // OnBeginFrame like the other ring warn-once flags — a drop is never silent.
    bool m_ShadowInstanceOverflowLogged[kShadowInstanceRingSlots] = {};

    // Wind sway (flags/foliage) global state — windDir/globalTime advanced once per frame in OnBeginFrame via
    // the shared UpdateWindAnimation() (WindAnimation.h, also used by D3D11GraphicsEngine::ApplyWindProps);
    // minHeight/maxHeight/playerPos are refreshed per-visual/per-frame right before each bind (no WindMetaData
    // structured buffer yet — flat bounding-box fallback only, matching D3D11's non-WIND_META_SRV path).
    VS_ExConstantBuffer_Wind m_WindBuffer = {};

    // --- Forward+ dynamic point lights (P2.9a: per-frame brute-force light buffer, no tiling yet) ---
    // StructuredBuffer of the frame's visible point lights, rebuilt each frame from CollectVisibleVobs and
    // bound as a root SRV (t1) to the world/VOB pixel shaders, which loop it per pixel (N.L + attenuation)
    // on top of the baked vertex lighting. Root SRV => no descriptor-heap slot consumed.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_LightBuffer[kBackBufferMax]; // persistently-mapped UPLOAD, GPULight[]
    uint8_t* m_LightBufferPtr[kBackBufferMax] = {};
    UINT m_LightBufferCapacity = 0;                               // max lights per frame
    UINT m_FrameLightCount = 0;                                   // lights written this frame
    Microsoft::WRL::ComPtr<Rhi::Resource> m_LightCB[kBackBufferMax];   // LightCB ring (kLightCbSlots x 256 B), persistently mapped UPLOAD
    uint8_t* m_LightCBMapped[kBackBufferMax] = {};
    UINT m_LightCbUsed[kBackBufferMax] = {};
    LightCBData m_LightCbLast[kBackBufferMax] = {};               // CPU copy of the last slot (never read the UPLOAD heap)
    bool m_LightOverflowLogged = false;

    // Water (transparent world surfaces). Own root sig = the world layout + b2 = { time, alpha } (VS
    // scrolls the UV by time; PS uses alpha for the blend). Alpha-blended PSO: depth-test ON, write OFF.
    // Water geometry lives in the SAME wrapped world VB/IB (36-byte packed vertex, R32 indices); it is
    // peeled out of DrawWorldMesh's opaque loop and drawn here after all opaque geometry.
    // Water pipeline (RootSig/PSO/blobs) now lives in m_Pipelines.Water

    // Skeletal (animated NPC/monster) path — matrix-palette skinning. The root sig (b0 ViewProj root consts +
    // b1 per-instance CBV + b2 bone-palette CBV + t0 SRV + s0), lit + depth-prepass PSOs, and their blobs now
    // live in m_Pipelines.Skeletal. The per-frame CB ring below holds each vob's instance CB + bone matrices
    // (root CBVs into it, 256-byte aligned).
    Microsoft::WRL::ComPtr<Rhi::Resource> m_SkeletalCBBuffer[kBackBufferMax]; // persistently-mapped upload ring
    uint8_t* m_SkeletalCBBufferPtr[kBackBufferMax] = {};
    UINT m_SkeletalCBBufferCapacity = 0;
    UINT m_SkeletalCBBufferOffset = 0;                             // reset each OnBeginFrame
    bool m_SkeletalCBOverflowLogged = false;

    // Particle (PFX) path — instanced camera-facing billboards, one instance per live particle. The root sig,
    // shaders, and per-BlendKey PSO cache now live in m_Pipelines.Particle. Per-frame instance ring stays here.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_ParticleInstanceBuffer[kBackBufferMax]; // persistently-mapped upload ring
    uint8_t* m_ParticleInstanceBufferPtr[kBackBufferMax] = {};
    UINT m_ParticleInstanceBufferCapacity = 0;
    UINT m_ParticleInstanceBufferOffset = 0;                       // reset each OnBeginFrame
    bool m_ParticleInstanceOverflowLogged = false;

    // Decal path — blood splats, arrows, sprites. Every decal is the same unit quad (m_DecalQuadVB),
    // instanced with a per-decal world matrix (world*offset*scale; ViewProj applies view+proj) + ghost
    // alpha. The root sig, shaders, fixed lit PSO, and per-BlendKey transparent PSO cache now live in
    // m_Pipelines.Decal. The shared unit-quad VB + per-frame instance ring stay here (GPU resources).
    Microsoft::WRL::ComPtr<Rhi::Resource> m_DecalQuadVB;          // shared unit quad (6 verts), static
    Microsoft::WRL::ComPtr<Rhi::Resource> m_DecalInstanceBuffer[kBackBufferMax]; // persistently-mapped upload ring
    uint8_t* m_DecalInstanceBufferPtr[kBackBufferMax] = {};
    UINT m_DecalInstanceBufferCapacity = 0;
    UINT m_DecalInstanceBufferOffset = 0;                          // reset each OnBeginFrame
    bool m_DecalInstanceOverflowLogged = false;

    std::unique_ptr<D3D12LineRenderer> m_LineRenderer;
    // Deferred resource releases, tagged with the ordinal of the frame they were queued in.
    //
    // This deliberately does NOT key off m_FrameIndex: that index aliases every kBackBufferCount frames,
    // so a worker thread that read it just before MoveToNextFrame advanced (or in the window between the
    // frame's Signal and that advance) would file its job under a slot that gets drained after the WRONG
    // frame's fence — one frame too early — and final-release a resource the GPU is still reading
    // (OBJECT_DELETED_WHILE_STILL_IN_USE / d3d12SDKLayers "referenced by GPU operations in-flight").
    // A monotonic ordinal can't alias, and reading it under the same mutex as the push makes the
    // read+file atomic, so the worst a racing worker can do is tag its job with the NEXT frame — which
    // only ever defers the release longer.
    struct PendingCleanupJob {
        uint64_t FrameOrdinal = 0;
        std::move_only_function<void()> Job;
    };
    std::deque<PendingCleanupJob> m_PendingCleanupJobs;
    // Ordinal of the frame currently being recorded. Bumped (under m_CleanupMutex) at the top of
    // MoveToNextFrame, before the frame's fence Signal. Starts at 1 so ordinal 0 is never in flight.
    uint64_t m_CleanupFrameOrdinal = 1;
    // Guards m_PendingCleanupJobs + m_CleanupFrameOrdinal: QueueCleanupJob can run on a Gothic
    // resource-manager worker thread (D3D12Texture/D3D12VertexBuffer create/destroy queuing an
    // SRV-slot/allocation release), concurrently with the render thread draining in MoveToNextFrame or
    // the destructor's forced cleanup. Callbacks are moved out and run AFTER releasing the lock (see
    // MoveToNextFrame/destructor) so an arbitrary callback body never executes while this mutex is held.
    std::mutex m_CleanupMutex;
    // Set by the destructor after its final drain: members destroyed later find the queue gone, so their
    // releases run on the spot (GPU idle) instead of landing in a destroyed deque.
    bool m_CleanupClosed = false;
    bool m_PresentPending = false;
};
