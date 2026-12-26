#pragma once
#include "Engine.h"
#include "WorldObjects.h"
#include "GraphicsEventRecord.h"
#include "ShaderCategory.h"
#include "ShaderIDs.h"
#include "GfxVertexBuffer.h"
#include "GfxTexture.h"
#include "GraphicsDeviceCapabilities.h"
#include "widenarrow.h"

namespace Rhi { enum class DlssState : uint32_t; enum class DlssFgState : uint32_t; }

class BaseLineRenderer;
class BaseShadowedPointLight;
class zCTexture;
class zCMaterial;
class zCVob;
struct SkeletalMeshVisualInfo;
struct SkeletalMeshInfo;
struct VobInfo;
struct VobLightInfo;
class zFont;
class UIRenderer2D;
struct FpsLimiter;
struct UIVertex2D;
struct UIBatch2D;
struct UIItemFrame;
class GVegetationBox;

/** What the visibility buffer saw under a pixel, resolved to the editor's objects (BaseGraphicsEngine::PickVisibilityBuffer).
    Exactly one of the object pointers is set for a resolved hit; Kind None with Valid set means the pixel shows
    nothing the visibility buffer records (sky, water, particles). */
struct VisPickHit {
    enum class EKind { None, WorldMesh, Vob, Skeletal, Vegetation };
    bool Valid = false;            // false: no result yet (first frames) or the backend has no visibility buffer
    EKind Kind = EKind::None;
    DirectX::XMFLOAT3 Position = {};   // world position from the depth buffer
    MeshInfo* Mesh = nullptr;          // world mesh, or the VOB's mesh under the pixel
    zCMaterial* Material = nullptr;
    bool HasTriangle = false;          // world meshes only
    DirectX::XMFLOAT3 Triangle[3] = {};
    VobInfo* Vob = nullptr;
    SkeletalVobInfo* SkeletalVob = nullptr;
    GVegetationBox* VegetationBox = nullptr;
    int X = -1, Y = -1;                // the pixel this result is for
};

/** What the editor outlines on screen (BaseGraphicsEngine::SetEditorHighlight): the selection and what the
    cursor is over. At most one pointer per entry is set; an empty entry outlines nothing. */
struct EditorHighlight {
    struct Item {
        MeshInfo* WorldMesh = nullptr;
        VobInfo* Vob = nullptr;
        SkeletalVobInfo* SkeletalVob = nullptr;
        bool Empty() const { return !WorldMesh && !Vob && !SkeletalVob; }
    };
    Item Selected;
    Item Hovered;
};

static void UpdateShouldBlockGameInput();

/** Set by CGameManager::Hook() when the CGameManager::Run() inline main-loop patch was
    installed for the running game build. When true, D3D11GraphicsEngine::OnBeginFrame/
    OnEndFrame must NOT also drive the frame limiter, or every frame would get paced twice. */
inline bool g_MainLoopFramePacingInstalled = false;

/** Incremented once per CGameManager::Run() iteration by the same main-loop patch. Frames that
    come and go without this changing were rendered from one of ZENGIN's *nested* frame loops
    (see BaseGraphicsEngine::PausedFrameLimiterBeginFrame), which the main-loop patch cannot
    reach. Wrap-around is harmless - only "did it change since the last frame" is ever asked. */
inline unsigned int g_MainLoopFrameTick = 0;

typedef WideNarrowChars GraphicsEventName;

#define GE_NAME(nameLiteral) GraphicsEventName{ L##nameLiteral, nameLiteral }

enum WindowModes {
    WINDOW_MODE_FULLSCREEN_EXCLUSIVE = 1,
    WINDOW_MODE_FULLSCREEN_BORDERLESS = 2,
    WINDOW_MODE_FULLSCREEN_LOWLATENCY = 3,
    WINDOW_MODE_WINDOWED = 4,
};

/** Identifies which concrete graphics backend Engine::GraphicsEngine points at.
    Used to gate the (few) external downcasts to a concrete backend type so a
    blind reinterpret_cast can be replaced by a checked static_cast. */
enum class EGraphicsEngineBackend {
    D3D11,
    D3D12,
    Vulkan,
};

/** Backend-neutral rendering stage. Scene code (GothicAPI) queries the active engine
    for this to branch on Z-prepass / main / shadow passes. Kept as an unscoped enum with
    the historical DES_* enumerators so existing call sites are unchanged; the D3D11 backend
    aliases its old D3D11ENGINE_RENDER_STAGE name to this. */
enum ERenderStage {
    DES_Z_PRE_PASS,
    DES_MAIN,
    DES_SHADOWMAP,
    DES_SHADOWMAP_CUBE,
    DES_GHOST
};

struct ViewportInfo {
    ViewportInfo()
    : ViewportInfo(0, 0, 0, 0)
    {}

    ViewportInfo( unsigned int topleftX,
        unsigned int topleftY,
        unsigned int width,
        unsigned int height,
        float minZ = 0.0f,
        float maxZ = 1.0f ) : 
        TopLeftX(topleftX),
        TopLeftY(topleftY),
        Width(width),
        Height(height),
        MinZ(minZ),
        MaxZ(maxZ)
    { }

    ViewportInfo( unsigned int topleftX,
        unsigned int topleftY,
        INT2 wh,
        float minZ = 0.0f,
        float maxZ = 1.0f )
    : ViewportInfo(topleftX, topleftY, wh.x, wh.y, minZ, maxZ)
    { }

    unsigned int TopLeftX;
    unsigned int TopLeftY;
    unsigned int Width;
    unsigned int Height;
    float MinZ;
    float MaxZ;
};

/** Base graphics engine */
class BaseGraphicsEngine {
public:
    enum EUIEvent {
        UI_OpenSettings,
        UI_OpenEditor,
        UI_ClosedSettings,
        UI_ToggleAdvancedSettings,
    };

    BaseGraphicsEngine();
    virtual ~BaseGraphicsEngine();
    
    /** Returns which concrete backend this engine is. Lets external code replace
        blind reinterpret_casts of Engine::GraphicsEngine with a checked downcast. */
    virtual EGraphicsEngineBackend GetBackendAPI() const PURE;

    /* Trigger resize on next frame */
    virtual XRESULT TriggerResize(INT2 resolution) PURE;

    /** Called after the fake-DDraw-Device got created */
    virtual XRESULT Init() PURE;

    /** Called when the game created its window */
    virtual XRESULT SetWindow( HWND hWnd ) PURE;

    /** Called on window resize/resolution change */
    virtual XRESULT OnResize( INT2 newSize ) PURE;

    /** Called when the game wants to render a new frame */
    virtual XRESULT OnBeginFrame() PURE;

    /** Called when the game ended it's frame */
    virtual XRESULT OnEndFrame() PURE;

    /** Paces out the frame that just finished (frame limiter Wait()). Normally invoked
        once per CGameManager::Run() loop iteration by the inline main-loop patch in
        CGameManager.h, wrapping the whole iteration instead of being nested inside
        Render(). Falls back to being called from OnEndFrame on builds where that patch
        isn't installed (see g_MainLoopFramePacingInstalled). Implemented once here so
        every backend (D3D11, D3D12, ...) gets frame limiting for free. */
    virtual void FrameLimiterEndFrame();

    /** Arms the frame limiter for the frame about to start (SetLimit + Start()).
        Counterpart to FrameLimiterEndFrame(); see that method for why this lives outside
        of OnBeginFrame. */
    virtual void FrameLimiterBeginFrame();

    /** Paces the frames ZENGIN renders from its *nested* frame loop while an in-game menu has
        the game paused, which the main-loop patch above cannot see.

        Every in-game menu (ESC main menu, inventory/status, log, map) calls oCGame::Pause() -
        setting singleStep and freezing timeStep - and then blocks inside zCMenu::Run(), whose
        HandleFrame -> Render() drives its own BeginFrame / screen->Render / EndFrame / Vid_Blit.
        CGameManager::Run() never gets to iterate while that is happening, so neither the
        main-loop pacing patch nor the frame-latency wait runs, and ZENGIN itself only throttles
        that loop when *out* of game (zCMenu::Render: `if (!IsInGame()) Sleep(50);`). An in-game
        menu therefore spins as fast as the GPU can blit an almost empty screen - thousands of
        FPS, which has been observed to crash drivers.

        Called from OnBeginFrame/OnEndFrame, which do fire for those frames since they come from
        zrenderer->BeginFrame()/EndFrame(). Nested frames are told apart by g_MainLoopFrameTick
        not having advanced, which also keeps this from double-waiting on frames the main-loop
        patch already paces. */
    void PausedFrameLimiterBeginFrame();

    /** Counterpart to PausedFrameLimiterBeginFrame(); waits only if that call armed a frame. */
    void PausedFrameLimiterEndFrame();

    /** Returns the DXGI frame-latency waitable handle for backends whose swapchain was created
        with DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT, or nullptr if the backend/current
        swapchain doesn't have one (feature disabled, not yet created, or unsupported). The handle
        is owned by the backend's swapchain - callers must not close it. */
    virtual HANDLE GetFrameLatencyWaitableObject() const { return nullptr; }

    /** Waits on GetFrameLatencyWaitableObject(), if any, so the CPU doesn't get more than one
        frame ahead of the swapchain. Same call-site story as FrameLimiterEndFrame/BeginFrame:
        invoked once per loop iteration from CGameManagerRunLoop_PaceFrame when that patch is
        installed, falling back to OnBeginFrame otherwise (see g_MainLoopFramePacingInstalled).
        Backends without a waitable handle (Vulkan) override this. */
    virtual void WaitForFrameLatencyWaitable() {
        if ( HANDLE waitable = GetFrameLatencyWaitableObject() ) {
            ZoneScoped;
            WaitForSingleObjectEx( waitable, 1000, TRUE );
        }
    }

    /** Blocks until the GPU has finished all submitted work. D3D11 tracks object lifetimes itself. */
    virtual void WaitForGpuIdle() {}

    /** Called to set the current viewport */
    virtual XRESULT SetViewport( const ViewportInfo& viewportInfo ) PURE;

    /** Called when the game wants to clear the bound rendertarget */
    virtual XRESULT Clear( const float4& color ) PURE;

    /** Creates a vertexbuffer object (Not registered inside) */
    virtual XRESULT CreateVertexBuffer( std::unique_ptr<GfxVertexBuffer>& outBuffer ) PURE;

    /** Creates a texture object (Not registered inside) */
    virtual XRESULT CreateTexture( GfxTexture** outTexture ) PURE;
    virtual XRESULT CreateTexture( std::unique_ptr<GfxTexture>& outTexture ) PURE;
    
    /** Creates a bufferobject for a shadowed point light */
    virtual XRESULT CreateShadowedPointLight( BaseShadowedPointLight** outPL, VobLightInfo* lightInfo, bool dynamic = false ) { 
        *outPL = nullptr;
        return XR_SUCCESS;
    }

    /** Returns a list of available display modes */
    virtual XRESULT GetDisplayModeList( std::vector<DisplayModeInfo>* modeList, bool includeSuperSampling = false ) PURE;

    /** Presents the current frame to the screen */
    virtual XRESULT Present() PURE;

    /** Called when we started to render the world */
    virtual XRESULT OnStartWorldRendering() PURE;

    /** Returns the line renderer object */
    virtual BaseLineRenderer* GetLineRenderer() PURE;

    /** Returns the graphics-device this is running on */
    virtual const std::string& GetGraphicsDeviceName() PURE;

    /** Reports whether the backend is currently scanning out real HDR (ST.2084/HDR10) and, if so, the
        luminance metadata DXGI reported for the output the game window is on. Values are in nits; the
        maximum is what the highlight roll-off targets when HDR_AutoMaxBrightness is set. Returns false on
        backends/configurations without an HDR scanout (D3D11, or D3D12 in SDR) — the settings UI uses this
        to show what was actually detected, since monitor metadata is often wrong or missing. */
    virtual bool GetHdrOutputInfo( float& maxNits, float& minNits, float& maxFullFrameNits ) const { return false; }

    /** FRAME_GENERATION_FSR works here: the 64-bit render host with AMD's DLL next to it. */
    virtual bool SupportsFrameGeneration() const { return false; }

    /** Whether FRAME_GENERATION_DLSS works here, or why not. */
    virtual Rhi::DlssFgState GetDlssFrameGenerationState() const { return Rhi::DlssFgState{}; }   // NoDlss
    /** How many pictures it can generate per rendered one (at least 1), and whether it can choose that itself. */
    virtual void GetDlssFrameGenerationLimits( uint32_t& most, bool& dynamic ) const { most = 1; dynamic = false; }
    /** Frame generation is on: how many pictures have reached the screen so far, rendered and generated. */
    virtual bool GetShownPictures( uint32_t& soFar ) const { return false; }

    /** Right before Gothic polls mouse and keyboard, which it can do several times per frame. */
    virtual void OnBeforeInput() {}

    /** RendererSettings.AntiLag2 works here: the 64-bit render host on an AMD card whose driver has it. */
    virtual bool SupportsAntiLag2() const { return false; }

    /** RendererSettings.Reflex works here: the 64-bit render host on an NVIDIA card with NVIDIA's files. */
    virtual bool SupportsReflex() const { return false; }

    /** Whether UPSCALER_DLSS works here, or why not. */
    virtual Rhi::DlssState GetDlssState() const { return Rhi::DlssState{}; }   // NoRenderHost

    /** Draws a screen fade effects */
    virtual XRESULT DrawScreenFade( void* camera ) { return XR_SUCCESS; }
    virtual void OnAddVob(VobInfo* vi) { }

    /** Draws a vertexarray, used for rendering gothics UI */
    virtual XRESULT DrawVertexArray( ExVertexStruct* vertices, unsigned int numVertices, unsigned int startVertex PURE, unsigned int stride = sizeof( ExVertexStruct ) ) PURE;

    /** Draws a vertexbuffer, non-indexed */
    virtual XRESULT DrawVertexBuffer( GfxVertexBuffer* vb, unsigned int numVertices, unsigned int stride = sizeof( ExVertexStruct ) ) { return XR_SUCCESS; }
    virtual void OnLoadWorld() {}
    /** Every VobInfo and visual is about to be deleted (GothicAPI::ResetVobs), without per-vob notifications. */
    virtual void OnVobsReset() {}
    /** Blocks until no background job is walking our vob containers (threaded shadow-cascade culling reads the
        BSP leaf lists, DynamicallyAddedVobs and the VobInfos in them). Main thread, before any of those change. */
    virtual void WaitForVobReaders() {}
    /** Entries of the world sections' mesh maps were moved or erased (editor texture suppression). */
    virtual void OnWorldMeshesChanged() {}
    /** A MaterialInfo is about to be deleted: drop any cached pointer to one (e.g. the last bound). */
    virtual void OnMaterialInfoDeleted() {}
    /** The world sections and the wrapped world mesh are about to be deleted (GothicAPI::ResetWorld). */
    virtual void OnWorldMeshReset() {}

    /** Draws a vertexbuffer, non-indexed, binding the FF-Pipe values */
    virtual XRESULT DrawVertexBufferFF( GfxVertexBuffer* vb, unsigned int numVertices, unsigned int startVertex, unsigned int stride = sizeof( ExVertexStruct ) ) { return XR_SUCCESS; };

    /** Draws a vertexbuffer, non-indexed */
    virtual XRESULT DrawVertexBufferIndexed( GfxVertexBuffer* vb, GfxVertexBuffer* ib, unsigned int numIndices, unsigned int indexOffset = 0 ) { return XR_SUCCESS; };
    virtual XRESULT DrawVertexBufferIndexedUINT( GfxVertexBuffer* vb, GfxVertexBuffer* ib, unsigned int numIndices, unsigned int indexOffset ) { return XR_SUCCESS; };

    virtual XRESULT DrawDynamicVertexBufferIndexed( std::vector<ExVertexStruct>& vertices, GfxVertexBuffer* ib, unsigned int numIndices, unsigned int indexOffset = 0 ) { return XR_SUCCESS; };

    /** Draws a skeletal mesh */
    /** Default no-op. Defined in the .cpp: an inline body taking a span by value costs every includer ~25 ms. */
    virtual XRESULT DrawSkeletalMesh( SkeletalVobInfo* vi, const std::span<XMFLOAT4X4> transforms, float4 color, const XMFLOAT4X4& world, float fatness = 1.0f );

    /** Draws a vertexarray, non-indexed */
    virtual XRESULT DrawIndexedVertexArray( ExVertexStruct* vertices, unsigned int numVertices, GfxVertexBuffer* ib, unsigned int numIndices, unsigned int stride = sizeof( ExVertexStruct ) ) { return XR_SUCCESS; };

    /** Draws a batch of instanced geometry */
    virtual XRESULT DrawInstanced( GfxVertexBuffer* vb, GfxVertexBuffer* ib, unsigned int numIndices, GfxVertexBuffer* instanceData, unsigned int instanceDataStride, unsigned int numInstances, unsigned int vertexStride = sizeof( ExVertexStruct ), unsigned int startInstanceNum = 0, unsigned int indexOffset = 0, unsigned int instanceDataByteOffset = 0 ) { return XR_SUCCESS; };

    /** Packed-stride VOB draws (36-byte ExVertexStructGPU; paired with VS_ExPacked). */
    virtual XRESULT DrawVertexBufferIndexedPacked( GfxVertexBuffer* vb, GfxVertexBuffer* ib, unsigned int numIndices, unsigned int indexOffset = 0 ) { return XR_SUCCESS; };
    virtual XRESULT DrawVertexBufferInstanced( GfxVertexBuffer* vb, unsigned int numVertices, unsigned int numInstances, unsigned int stride = sizeof( ExVertexStruct ) ) { return XR_SUCCESS; };
    virtual XRESULT DrawVertexBufferInstancedIndexed( GfxVertexBuffer* vb, GfxVertexBuffer* ib, unsigned int numIndices, unsigned int numInstances, unsigned int indexOffset = 0 ) { return XR_SUCCESS; };
    virtual XRESULT DrawVertexBufferInstancedIndexedPacked( GfxVertexBuffer* vb, GfxVertexBuffer* ib, unsigned int numIndices, unsigned int numInstances, unsigned int indexOffset = 0 ) { return XR_SUCCESS; };

    /** Sets up a draw call for a VS_Ex-Mesh (FF-pipe emulation state). Default no-op. */
    virtual void SetupVS_ExMeshDrawCall() {}
    virtual void SetupVS_ExConstantBuffer() {}
    virtual void SetupVS_ExPerInstanceConstantBuffer() {}

    /** Returns the current rendering stage (Z-prepass / main / shadow / ghost). */
    virtual ERenderStage GetRenderingStage() { return DES_MAIN; }

    /** Sets up a texture with normalmap and fxmap for rendering. Returns true if bound. */
    virtual bool BindTextureNRFX( zCMaterial* mat, zCTexture* tex, bool bindShader, bool updateMaterialInfo = true ) { return true; }
    virtual bool BindTextureNRFX( zCMaterial* mat, bool bindShader, bool updateMaterialInfo = true ) { return true; }

    /** Skeletal-mesh draws. */
    virtual XRESULT DrawSkeletalVertexNormals( SkeletalVobInfo* vi, const XMFLOAT4X4& world, const std::span<XMFLOAT4X4> transforms, float4 color, float fatness = 1.0f );
    virtual void DrawSkeletalMeshVobs( const std::vector<SkeletalVobInfo*>& vis, float distance, bool updateState, bool drawAttachments ) {};

    /** Unbinds the active pixel shader object. */
    virtual void UnbindActivePS() {}

    /** Called when the backbuffer is (re)created after a resize/reset. */
    virtual void OnResetBackBuffer() {}

    /** Clears the "waiting for a present" guard, so the next OnStartWorldRendering actually draws
        the world instead of early-outing. CaptureWorldImage needs it when this frame's image is gone. */
    virtual void ResetPresentPending() {}

    /** Sets the active pixel shader object */
    virtual XRESULT SetActivePixelShader( PShaderID shader ) { return XR_SUCCESS; };
    virtual XRESULT SetActiveVertexShader( VShaderID shader ) { return XR_SUCCESS; };

    /** Binds the active PixelShader */
    virtual XRESULT BindActivePixelShader() { return XR_SUCCESS; };
    virtual XRESULT BindActiveVertexShader() { return XR_SUCCESS; };

    /** Binds viewport information to the given constantbuffer slot */
    virtual XRESULT BindViewportInformation( VShaderID vshader, int slot ) { return XR_SUCCESS; };

    /** Unbinds the texture at the given slot */
    virtual XRESULT UnbindTexture( int slot ) { return XR_SUCCESS; };

    /** Binds a surface's diffuse (at 'slot') and normalmap (at 'slot'+1) textures to the pixel
        shader. numTextures selects how many consecutive slots are written: 2 for a ready surface,
        1 to clear just the diffuse slot for a not-yet-loaded surface. Either texture may be null.
        This is the hot texture-bind seam used by the DDraw surface wrapper; the backend extracts
        the native views internally so the interface stays API-neutral. */
    virtual void BindSurfaceTextures( int slot, GfxTexture* diffuse, GfxTexture* normalmap, unsigned int numTextures = 2 ) {}

    /** Draws the world mesh */
    virtual XRESULT DrawWorldMesh( bool noTextures = false ) { return XR_SUCCESS; };

    /** Draws the static VOBs */
    virtual XRESULT DrawVOBs( bool noTextures = false ) { return XR_SUCCESS; }

    /** Draws PolyStrips (weapon and particle trails) */
    // Poly strips are drawn by each backend's DrawPolyStripRun out of the transparency queue.

    /** Draws the sky using the GSky-Object */
    virtual XRESULT DrawSky() { return XR_SUCCESS; }

    /** Called when a key got pressed */
    virtual XRESULT OnKeyDown( unsigned int key ) { return XR_SUCCESS; }

    /** Returns the current resolution */
    virtual INT2 GetResolution() { return INT2( 0, 0 ); }
    virtual INT2 GetBackbufferResolution() { return GetResolution(); }

    /** The picture Gothic or a mod asks for when it locks the backbuffer (savegame thumbnail, screenshot): the
        finished 3D frame without Gothic's 2D UI and ImGui, read back synchronously. The world is drawn at most once
        per frame, and not at all for a save from the menu: requests read the scene targets again. *data is new[]'d
        top-down BGRA8, or null
        when the capture failed. */
    void CaptureWorldImage( bool thumbnail, byte** data, INT2& buffersize, int& pixelsize );

    /** Gothic redraws the whole world for every frame of an in-game menu. The save screen gets the last world image as
        its backdrop instead (the backends put it there in OnBeginFrame), the one the thumbnail will show. */
    bool IsWorldDrawSkipped() const;

    /** Puts the previous frame's world image into the open frame, for 2D screens Gothic draws over its old backbuffer.
        No-op on D3D11, which never clears that backbuffer. */
    virtual void ShowPreviousWorldImage() {}

    uint32_t GetWorldDraws() const { return m_WorldDraws; }

    /** Pipelines for changed settings are built on a thread; frames go on with the old ones until then. */
    virtual bool IsBuildingPipelines() const { return false; }

    /** Brackets a capture made outside Begin/EndFrame; no-ops while a frame is open. */
    virtual void BeginOffFrameRender() {}
    virtual void EndOffFrameRender() {}

    /** Resolves the scene targets into a CPU image; see CaptureWorldImage. */
    virtual void GetBackbufferData( bool thumbnail, byte** data, INT2& buffersize, int& pixelsize ) {}

    /** Draws a fullscreenquad, copying the given texture to the viewport */
    virtual void DrawQuad( INT2 position, INT2 size ) {}

    /** Draws a VOB (used for inventory) */
    virtual void DrawVobSingle( VobInfo* vob, zCCamera& camera ) {};

    /** Same, for an inventory item whose visual is a skeletal model (skinned meshes + node attachments) */
    virtual void DrawVobSingle( SkeletalVobInfo* vob, zCCamera& camera ) {};

    /** Called when a vob was removed from the world */
    virtual XRESULT OnVobRemovedFromWorld( zCVob* vob ) { return XR_SUCCESS; }

    /** Gothic promoted this vob out of the BSP into its dynamic/animated list - it started moving. A
        backend that baked it into a cached shadow must drop that cache. */
    virtual void OnVobBecameDynamic( zCVob* vob ) {}

    /** A registered static-mesh vob's transform changed, after the move has been applied. Both the cache
        that baked it at its old position and any light it moved into range of need a re-bake. Fires per
        real move, so anything acting on it should coalesce to at most once per frame. */
    virtual void OnVobMoved( zCVob* vob ) {}

    // MeshInfo, SkeletalMeshInfo and MeshVisualInfo deaths reach backend caches through EngineLifetime
    // (Kind::MeshInfo, SkeletalMeshInfo, MeshVisualInfo): a backend that keeps their addresses subscribes.

    /** Reloads shaders */
    virtual XRESULT ReloadShaders( ShaderCategory categories = ShaderCategory::All ) { return XR_SUCCESS; }

    /** Draws the water surfaces */
    virtual void DrawWaterSurfaces() {}

    /** Handles an UI-Event */
    virtual void OnUIEvent( EUIEvent uiEvent );

    /** Draws particle meshes */
    virtual void DrawFrameParticleMeshes( std::unordered_map<zCVob*, std::unique_ptr<MeshVisualInfo>>& progMeshes ) {}

    virtual void DrawString( std::string_view str, float x, float y, const zFont* font, zColor& fontColor ) {};

    /** Draws recorded 2D UI batches (UIRenderer2D). Vertices are in Gothic UI pixels; item batches index `items`. */
    virtual void DrawUI2D( std::span<const UIVertex2D> vertices, std::span<const UIBatch2D> batches, const UIItemFrame& items );
    /** Bindless SRV index for a UI texture, or UINT_MAX when the backend binds textures per batch. */
    virtual UINT GetUITextureIndex( GfxTexture* texture ) { return UINT_MAX; }
    /** Whether DrawUI2D works; without it the ZenGin 2D hooks keep the fixed-function path. */
    virtual bool SupportsUI2D() const { return false; }

    /** True when ZenGin's 2D draws should be recorded into GetUIRenderer2D(). */
    bool UseUIRenderer2D() const;
    UIRenderer2D& GetUIRenderer2D() { return *m_UIRenderer2D; }
    /** Draws pending UI; call before anything else draws so painter's order holds. */
    void FlushUI2D();
    /** While open, ZenGin's 2D is recorded even with NativeUIRenderer off (the native inventory). */
    void BeginUI2DScope() { ++m_UI2DScopeDepth; }
    void EndUI2DScope() { if ( m_UI2DScopeDepth > 0 ) --m_UI2DScopeDepth; }

    /** An inventory preview is about to draw this visual; D3D12 moves it into its VOB arena. */
    virtual void OnInventoryVisualUsed( MeshVisualInfo* visual ) {}

    /** Asks for the object under backbuffer pixel (x, y) and returns the newest answer, which is a few frames behind
        the request (out.X/out.Y say which pixel it is for). False when the backend cannot pick this way (no
        visibility buffer), so the caller falls back to CPU ray casts. Keep calling it every frame while picking. */
    virtual bool PickVisibilityBuffer( int x, int y, VisPickHit& out ) { return false; }
    /** The editor, every frame it is open: outline these on screen with their edges, from the visibility buffer.
        False when the backend cannot (no visibility buffer); then the editor draws its own line overlays. */
    virtual bool SetEditorHighlight( const EditorHighlight& highlight ) { return false; }

    /** Union's font-scaling plugins set this through the ddraw export of the same name. Backend-neutral so
        every renderer's DrawString scales its glyphs by it. Returns the previous value. */
    float UpdateCustomFontMultiplierFontRendering( float multiplier ) {
        float res = m_CustomFontMultiplier;
        m_CustomFontMultiplier = multiplier;
        return res;
    }
    float GetCustomFontMultiplier() const { return m_CustomFontMultiplier; }

    virtual XRESULT UpdateRenderStates() { return XR_SUCCESS; };

    virtual GraphicsEventRecord RecordGraphicsEvent( GraphicsEventName region ) { return GraphicsEventRecord{}; }

    // --- Window management shared by every backend (owns the OS window handle + common OS-level
    //     policy: startup activation, style/mode switching, focus/cursor-clip, display-mode caching). ---

    /** The game's main window, once known (null until SetWindow() has been called). */
    HWND GetOutputWindow() const { return m_OutputWindow; }

    /** Whether the game window currently has OS focus. */
    bool IsWindowActive() const { return m_IsWindowActive; }

    /** Whether the mod's own ImGui settings/editor window is currently open — used to avoid
        clipping the cursor to the game window while the player is meant to be interacting
        with the settings UI on another part of the screen. */
    bool HasSettingsWindow() const;

    /** Common SetWindow() bring-up, called once per process by each backend's own SetWindow()
        override (before that override sizes and calls OnResize() itself — sizing sources differ
        too much between backends to fold in here). Stores hWnd and hides the window until the first
        Present (OnOutputPresented shows, activates and focuses it then; a timer reveals it anyway if
        no frame is ever presented). Spacer builds show and activate it right away. Outside
        BUILD_SPACER_NET it force-hides the mouse cursor. No-op if the output window is already known
        or hWnd is null. */
    void CommonSetWindow( HWND hWnd );

    /** Applies WS_ / WS_EX_ style bits for windowed vs. borderless/fullscreen-ish modes against
        the output window, then SetWindowPos to windowRect. Binary on
        windowMode == WINDOW_MODE_WINDOWED vs. anything else (matches both backends' existing
        style logic); callers compute windowRect themselves since the two backends size it
        slightly differently today. */
    void ApplyWindowStyle( WindowModes windowMode, RECT windowRect, UINT swpFlags = SWP_SHOWWINDOW | SWP_FRAMECHANGED );

    /** Sizes the OS window to the target resolution (borderless when it covers the window's monitor, else a
        fixed windowed client area) and tells Gothic about the mode. Used by the flip-model backends (D3D12, Vulkan). */
    void ResizeOutputWindow( INT2 size );

    /** Places the output window on the monitor it is on: borderless covers that monitor, windowed gets a
        client area of exactly `size`, kept inside the monitor's work area (centered on first placement and
        when leaving borderless). Records that monitor for UpdateOutputWindow(). */
    void PlaceOutputWindow( INT2 size, bool borderless );

    /** Full rect (rcMonitor) and work area of the monitor the output window is mostly on; the primary
        monitor while there is no window yet. Physical pixels (the process is per-monitor DPI aware). */
    void GetOutputMonitorRects( RECT& monitorRect, RECT* workRect = nullptr ) const;
    INT2 GetOutputMonitorSize() const;

    /** A window resolution that fits the output window's monitor: `size` itself, or the monitor's size
        when `size` is bigger than it on either axis. */
    INT2 ClampToOutputMonitor( INT2 size ) const;

    /** The resolution the player asked for (ini, -zRes, settings menu). Following the window to a smaller
        monitor never overwrites it, so the ini keeps the player's choice and a bigger monitor gets it back. */
    void SetPreferredResolution( INT2 size );
    INT2 GetPreferredResolution();

    /** Every backend calls this right after a successful swapchain Present. The first one shows the window,
        which stays hidden from SetWindow() until then so a black, unresponsive window never covers the
        desktop or eats mouse clicks while the game loads. */
    void OnOutputPresented();
    bool IsOutputWindowRevealed() const { return m_OutputWindowRevealed; }

    /** Per-frame window upkeep, called by every backend at the top of its frame before it applies
        `requestedResolution` (its pending resize): re-acquires Gothic's DirectInput keyboard after the window
        became active, and when the window moved to another monitor or the desktop mode changed, retargets
        `requestedResolution` (follows the monitor when the player's resolution was the full monitor, clamps
        it down when it no longer fits) or re-fits the window when the resolution stays. */
    void UpdateOutputWindow( INT2& requestedResolution );

    /** zCView::SetMode reflows Gothic's whole view tree, so it only runs when the backbuffer size changed. */
    void ApplyZViewModeIfChanged( INT2 backbufferSize );

    /** Focus tracking + cursor-clip. UpdateFocus is idempotent — it re-checks GetForegroundWindow()
        itself and only acts on a genuine transition — and calls UpdateClipCursor() when the state
        actually flips. UpdateClipCursor claims ClipCursor() to the window's client rect while the
        window is active and no settings window is open, and releases it otherwise (only releasing
        a clip this engine itself claimed, tracked via a remembered rect). */
    void UpdateFocus( bool focusState );
    void UpdateClipCursor();

    /** Default window-message handling: routes WM_NCACTIVATE/WM_ACTIVATE/WM_SETFOCUS/
        WM_KILLFOCUS/WM_ENTERIDLE to UpdateFocus() and WM_WINDOWPOSCHANGED to UpdateClipCursor().
        Backends needing extra messages should call BaseGraphicsEngine::OnWindowMessage(...) from
        their override rather than reimplementing focus/clip handling. */
    virtual LRESULT OnWindowMessage( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam );

    /** Copies the cached display-mode list into *modeList, optionally appending supersample
        resolutions (integer multiples of the highest cached mode, up to just under 8192) when
        includeSuperSampling is set. Backends populate m_CachedDisplayModes with their own
        enumeration (the concrete DXGI/Windows APIs used differ enough to stay backend-specific),
        then call this from their GetDisplayModeList() override. */
    XRESULT AppendCachedDisplayModes( std::vector<DisplayModeInfo>* modeList, bool includeSuperSampling ) const;

    /** What the device this backend initialized on can actually do. Filled during Init(); the
        settings that follow the hardware are resolved from it (ApplyDeviceCapabilities). */
    const GraphicsDeviceCapabilities& GetDeviceCapabilities() const { return m_DeviceCapabilities; }

protected:
    GraphicsDeviceCapabilities m_DeviceCapabilities;

    /** Glyph-scale multiplier set by Union's font plugins. 1 = untouched. */
    float m_CustomFontMultiplier = 1.0f;

    std::unique_ptr<UIRenderer2D> m_UIRenderer2D;

    /** A frame of an in-game menu or of a save: the world stands still, so its last image stays valid. Never on load
        screens, where the world may already be torn down. */
    static bool IsWorldFrozen();

    /** Drops the world image at the start of a frame, unless the world stood still since. That includes the first frame
        after a menu: nothing moved yet, and Gothic takes the thumbnail there when saving from the menu. */
    void ExpireWorldImage();

    /** The scene targets hold the finished image of the last world render, and it is still what the game shows. Backends
        set it at the end of a world render, clear it when they recreate those targets, and call ExpireWorldImage in
        OnBeginFrame. */
    bool m_WorldImageReady = false;
    bool m_WorldWasFrozen = false;   // IsWorldFrozen at the last ExpireWorldImage
    bool m_LastWorldImageKept = false;   // the scene targets still hold the image of the frame before this one
    uint32_t m_WorldDraws = 0;   // world renders that finished, for the automation "state"
    int m_UI2DScopeDepth = 0;

    HWND m_OutputWindow = nullptr;
    bool m_IsWindowActive = false;
    /** UpdateClipCursor confined the cursor to m_ClaimedClipRect (as GetClipCursor reported it back). */
    bool m_HoldsClipCursor = false;
    RECT m_ClaimedClipRect = {};
    /** False from SetWindow() until the first Present: the window is kept hidden meanwhile. */
    bool m_OutputWindowRevealed = false;
    /** Set by window messages that can move the window to another monitor or change a monitor's mode. */
    bool m_MonitorCheckPending = false;
    /** Monitor the window was last placed on, and its size then (see UpdateOutputWindow). */
    HMONITOR m_OutputMonitor = nullptr;
    INT2 m_OutputMonitorSize = {};
    /** See SetPreferredResolution. m_PreferredIsMonitorSize: the choice was the whole monitor (or more),
        so it follows the monitor both ways. */
    INT2 m_PreferredResolution = {};
    bool m_PreferredIsMonitorSize = false;
    /** Frames left to retry acquiring Gothic's DirectInput keyboard after the window became active. */
    int m_InputAcquireFramesLeft = 0;

    /** Shows and activates the window (once). Called by the first Present, or by a timeout fallback. */
    void RevealOutputWindow();
    /** Brings the output window to the foreground and gives it keyboard focus. */
    void ForceActivateOutputWindow();
    /** Acquires Gothic's DirectInput keyboard (if Gothic has it enabled). True once it succeeded. */
    bool ReacquireGameInput();
    /** While the settings/script UI owns the mouse: keeps the OS cursor shown and Gothic's mouse released. */
    void KeepUICursorUsable();
    /** Per frame: drops a cursor clip we still hold once another window has the foreground. */
    void ReleaseClipCursorIfInactive();
    bool OutputWindowHasForeground() const;
    /** Exclusive fullscreen owns the display mode; monitor following stays out of its way. */
    virtual bool IsExclusiveFullscreen() { return false; }
    INT2 m_NewResolution = {};
    /** Resolution zCView::SetMode was last handed (see ApplyZViewModeIfChanged). */
    INT2 m_AppliedZViewMode = {};
    std::vector<DisplayModeInfo> m_CachedDisplayModes;

    /** Shared by every backend via FrameLimiterBeginFrame/FrameLimiterEndFrame. */
    std::unique_ptr<FpsLimiter> m_FrameLimiter;

    /** Resolves the limit for the frame about to start: the inactive-window lock, the user's
        FpsLimit and the paused/menu cap, whichever is lowest. 0 means "no limit". */
    int ResolveFrameLimit() const;

    /** Separate limiter instance for the nested paused/menu loop, so arming or waiting there
        can never disturb the main loop's own in-flight frame timing. Costs nothing until the
        first paused frame actually arms it. */
    std::unique_ptr<FpsLimiter> m_PausedFrameLimiter;

    /** g_MainLoopFrameTick as of the previous PausedFrameLimiterBeginFrame(). */
    unsigned int m_LastSeenMainLoopTick = 0;

    /** Set when PausedFrameLimiterBeginFrame() armed m_PausedFrameLimiter for this frame. */
    bool m_PacingPausedFrame = false;
};
