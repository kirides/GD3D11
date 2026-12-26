// D3D12GraphicsEngine — core: device/queues/swapchain/frame/present/uploads/resources.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "../RenderHost/RenderHostClient.h"
#include "UploadPeaks.h"
#include <thread>
#include <bit>
#include "D3D12Fsr1Late.h"
#include "D3D12LineRenderer.h"
#include "D3D12Ocean.h"
#include "D3D12WaterRipples.h"
#include "D3D12SnowTracks.h"
#include "D3D12VertexBuffer.h"
#include "D3D12Texture.h"
#include <d3dx12_barriers.h>
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../zCView.h"
#include "../zCWorld.h"
#include "../ImGuiShim.h"
#include "../oCGame.h"
#include "../DXGIHelpers.h"
#include "../DDSFormat.h"
#include "../WindAnimation.h"
#include "../GMeshSimple.h"
#include "../Toolbox.h"
#include "../AutomationInput.h"
#include "../AddressSpace.h"
#include <wincodec.h>

#include "D3D12TracyDebug.h"
#include "../VulkanEngine/VulkanRhi.h"

// imgui_impl_dx12 calls CreateDXGIFactory1 directly (for tearing detection). dxgi.dll is present on
// every Windows 7+ and the D3D11 fallback swapchain already needs it at runtime, so a load-time link
// here is safe — it does NOT reintroduce the D3D12 soft-dependency that lets old systems fall back.
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"
#include "D3D12VobArena.h"
#include "D3D12GpuScene.h"
#include "D3D12GpuWorld.h"
#include "D3D12HeapCheck.h"
#include "D3D12MipFeedback.h"
#include "D3D12GpuTimers.h"
#include "../TextureStreamer.h"
#include "../TextureMipCache.h"
#include "../TextureLoadPriority.h"
#include "../RHI/GpuDebug.h"
#include "../FogZones.h"
#include "../StaticLightFarField.h"
#include "D3D12MeshArena.h"
#include "D3D12RayTracing.h"
#include "D3D12GeometryStreams.h"
#include "D3D12VertexPullSelfTest.h"
#include "D3D12VisPick.h"
#include "D3D12VisOutline.h"
#include "D3D12VisGBuffer.h"
#include "D3D12VisResolve.h"
#include "D3D12SnowShell.h"
#include "D3D12RenderGraph.h"
#include "../WorldObjects.h"
#include "../MorphGpu.h"
#include "../MaterialFx.h"
#include "../zCTexture.h"
#include "../D3D7/MyDirectDrawSurface7.h"
#include "../WaterWakes.h"
#include "../SnowTracks.h"
#include "D3D12DirectStorage.h"
#include "../Shaders/include/PackedSize.h"

namespace {
    static constexpr UINT64 kCopyBatchFlushThresholdBytes = 32ull * 1024 * 1024;
    // Submitted but unfinished staging above this stalls the uploader (dxvk's 32-bit throttle): mapped staging costs VA.
    static constexpr UINT64 kCopyBytesInFlightLimit = 3 * kCopyBatchFlushThresholdBytes;
    // Texture strips: this much per copy, submitted often enough that chunks return while a large texture still reads.
    constexpr UINT kTextureStripBytes = 256u * 1024;
    constexpr UINT kTextureStripRowAlign = 16;   // Vulkan transfer queues only copy whole granules (up to 16 rows)
    constexpr UINT64 kTextureStripFlushBytes = 8ull * 1024 * 1024;
    constexpr size_t kTextureStripKeepChunks = 2;   // staging chunks strips leave to buffer uploads
    constexpr UINT kSrvHeapCapacity = 65536;
    // The display chain reads its source from both pixel shaders (SMAA, sharpen) and compute (the underwater
    // blur), so the scratches take one combined read state rather than a per-pass one.
    constexpr D3D12_RESOURCE_STATES kDisplayChainReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    /** Rows of blocks per strip at this pitch. */
    UINT TextureStripRows( UINT rowPitch ) {
        const UINT rows = kTextureStripBytes / std::max( 1u, rowPitch );
        return std::max( kTextureStripRowAlign, rows - rows % kTextureStripRowAlign );
    }
}

D3D12GraphicsEngine::D3D12GraphicsEngine( Rhi::Backend api ) : m_Api( api ), m_VobArena( std::make_unique<D3D12VobArena>() ),
    m_GpuScene( std::make_unique<D3D12GpuScene>( *this ) ),
    m_GpuWorld( std::make_unique<D3D12GpuWorld>( *this ) ),
    m_SkelArena( std::make_unique<D3D12MeshArena>( static_cast<UINT>( sizeof( ExSkelVertexStruct ) ),
        L"SkeletalVertexArena", L"SkeletalIndexArena", "Skeletal mesh" ) ),
    m_AttachArena( std::make_unique<D3D12MeshArena>( static_cast<UINT>( sizeof( ExVertexStruct ) ),
        L"AttachmentVertexArena", L"AttachmentIndexArena", "Attachment mesh" ) ) {
    m_LineRenderer = std::make_unique<D3D12LineRenderer>();
    m_GeometryStreams = std::make_unique<D3D12GeometryStreams>( *this );
    m_VertexPullSelfTest = std::make_unique<D3D12VertexPullSelfTest>( *this );
    m_VisPick = std::make_unique<D3D12VisPick>( *this );
    m_VisOutline = std::make_unique<D3D12VisOutline>( *this );
    m_VisGBuffer = std::make_unique<D3D12VisGBuffer>( *this );
    m_VisResolve = std::make_unique<D3D12VisResolve>( *this );
    m_SnowShell = std::make_unique<D3D12SnowShell>( *this );
    m_BackbufferResolution = m_NewResolution = Engine::GAPI->GetRendererState().RendererSettings.LoadedResolution;
    m_Resolution = ComputeRenderResolution( m_BackbufferResolution );
    m_AppliedResolutionScalePercent = Engine::GAPI->GetRendererState().RendererSettings.ResolutionScalePercent;
    m_AppliedMipLodBias = ComputeMipLodBias( m_Resolution, m_BackbufferResolution );
    m_AppliedAnisotropy = static_cast<UINT>( std::clamp( Engine::GAPI->GetRendererState().RendererSettings.AnisotropicFiltering, 1, 16 ) );
    // Same LowLatency toggle D3D11 uses for its swapchain waitable object. kBackBufferCount is always
    // N+1 - 1 slot for the frame currently in flight plus N queued behind it - so normally N=2 queued
    // (3 slots) and LowLatency trims that to N=1 queued (2 slots, matching D3D11's non-low-latency
    // double buffering). Must be set before the Attach() calls below so D3D12ShadowMap/D3D12PointShadows
    // pick up the right value, and before any per-frame resource is created - switching it requires a restart.
    kBackBufferCount = Engine::GAPI->GetRendererState().RendererSettings.LowLatency ? 2 : 3;
    // Hand the shadow modules their engine back-reference HERE, not in their Init(): Init() has ordering
    // constraints (the caster PSOs need the depth-prepass shader blobs, so the CSM map is created well into
    // Init()), but the engine calls into the modules BEFORE that — CreateWorldIndirect/CreateVobIndirect ask
    // them to build their per-cascade argument rings while defining the shared command-signature layout. So
    // the back-reference must be valid from construction, independent of any Init() ordering.
    m_ShadowMap.Attach( *this );
    m_PointShadows.Attach( *this );
    m_Ocean = std::make_unique<D3D12Ocean>();
    m_Ocean->Attach( *this );
    m_WaterRipples = std::make_unique<D3D12WaterRipples>();
    m_WaterRipples->Attach( *this );
    m_SnowTracks = std::make_unique<D3D12SnowTracks>();
    m_SnowTracks->Attach( *this );

    // Order 100: after GothicAPI's own bookkeeping (order 0), like the vob-death listener in Engine.cpp.
    using namespace EngineLifetime;
    m_LifetimeSubs = {
        Subscribe( Kind::MeshInfo, 100, "D3D12", [this]( Event e, void* o, Handle, void* ) {
            if ( e == Event::Destroyed ) OnMeshInfoDestroyed( static_cast<MeshInfo*>( o ) ); } ),
        Subscribe( Kind::SkeletalMeshInfo, 100, "D3D12", [this]( Event e, void* o, Handle, void* ) {
            if ( e == Event::Destroyed ) OnSkeletalMeshInfoDestroyed( static_cast<SkeletalMeshInfo*>( o ) ); } ),
        Subscribe( Kind::MeshVisualInfo, 100, "D3D12", [this]( Event e, void* o, Handle, void* ) {
            if ( e == Event::Destroyed ) OnMeshVisualInfoDestroyed( static_cast<MeshVisualInfo*>( o ) ); } ),
    };
}

void D3D12GraphicsEngine::OnInventoryVisualUsed( MeshVisualInfo* visual ) { m_VobArena->QueueVisual( visual ); }

void D3D12GraphicsEngine::OnMeshInfoDestroyed( MeshInfo* mesh ) {
    if ( m_VisPick ) m_VisPick->Invalidate();   // a pick recorded or resolved before may name this mesh
    m_VobArena->Forget( mesh );
    m_AttachArena->Forget( mesh->ArenaSlot );
    if ( m_RayTracing ) m_RayTracing->OnMeshInfoDestroyed( mesh );
}

void D3D12GraphicsEngine::OnSkeletalMeshInfoDestroyed( SkeletalMeshInfo* mesh ) {
    if ( m_VisPick ) m_VisPick->Invalidate();   // its materials may be a pick's
    m_SkelArena->Forget( mesh->ArenaSlot );
}

void D3D12GraphicsEngine::OnMeshVisualInfoDestroyed( MeshVisualInfo* visual ) {
    if ( m_VobArena ) m_VobArena->ForgetVisual( visual );
    if ( m_GpuScene ) m_GpuScene->ForgetVisual( visual );
    // The RT BLAS cache keys on the pointer too (thread safe: queued, applied at its next build).
    if ( m_RayTracing ) m_RayTracing->OnMeshVisualInfoDestroyed( visual );
    if ( m_VisPick ) m_VisPick->Invalidate();
}

bool D3D12GraphicsEngine::IsBuildingPipelines() const {
    return m_MsaaBuildThread.joinable() || m_PipelineBuildThread.joinable() || ( m_SnowShell && m_SnowShell->IsBuildingPipelines() );
}

void D3D12GraphicsEngine::FinishPipelineBuilds() {
    D3D12ShaderBackend::CancelPrecompile();
    if ( m_PipelineBuildThread.joinable() ) m_PipelineBuildThread.join();
    if ( m_MsaaBuildThread.joinable() ) m_MsaaBuildThread.join();
    if ( m_SnowShell ) m_SnowShell->CancelBuild();
}

D3D12GraphicsEngine::~D3D12GraphicsEngine() {
    // Before anything the listeners reach goes away. Infos freed from here on (the engine's own teardown, the
    // world reset that follows) have no D3D12 cache left to drop.
    for ( uint64_t id : m_LifetimeSubs ) EngineLifetime::Unsubscribe( id );
    m_LifetimeSubs.clear();
    D3D12DirectStorage::Shutdown();   // waits for .ZTX loads in flight
    FinishPipelineBuilds();   // before anything the shader workers could touch goes away
    // Pooled/transient render targets queue their releases, and both containers outlive the cleanup queue.
    m_TexturePool.Clear();
    m_AliasArena.Clear();
    if ( m_SwapChainReady ) {
        WaitForGpuIdle();
        // Force-run all remaining cleanups — the GPU is idle, so every deferral has expired. Until empty: a job
        // can queue its next step (QueueSrvResourceForRelease).
        for ( ;; ) {
            std::deque<PendingCleanupJob> jobs;
            {
                std::lock_guard<std::mutex> lock( m_CleanupMutex );
                jobs.swap( m_PendingCleanupJobs );
            }
            if ( jobs.empty() ) break;
            for ( auto& pending : jobs ) {
                if ( pending.Job ) pending.Job();
            }
        }
    }
    m_CleanupClosed = true;
    // A global, so nothing else releases it before the device goes; its VirtualAlloc'd memory is left to the process.
    g_GpuScopeMarkers.Va = 0;
    g_GpuScopeMarkers.Buffer.Reset();
    // After the idle+drain above: the FFX context releases its internal D3D12 resources synchronously, so it
    // must not outlive in-flight work — and must go before the device does.
    ReleaseFsr();
    if ( m_FenceEvent ) CloseHandle( m_FenceEvent );
    if ( m_FrameLatencyWaitableObject ) CloseHandle( m_FrameLatencyWaitableObject );
}

XRESULT D3D12GraphicsEngine::Init() {
    m_Rhi = m_Api == Rhi::Backend::Vulkan ? VulkanRhi::CreateDevice()
        : RenderHostClient::Requested() ? RenderHostClient::CreateDevice() : D3D12Rhi::CreateDevice();
    if ( !m_Rhi ) {
        Logging::Err( "D3D12GraphicsEngine::Init: device creation failed." );
        return XR_FAILED;
    }
    RequireSwapChainSupport();
    const bool native12 = m_Api == Rhi::Backend::D3D12 && m_Rhi->GetCaps().NativeAccess;
    if ( native12 ) InitGpuScopeMarkers();

    const Rhi::Caps& caps = m_Rhi->GetCaps();
    m_DeviceCapabilities.DeviceDescription = m_Rhi->GetDescription();
    m_DeviceCapabilities.VendorId = caps.VendorId;
    // No vendor driver extensions in this backend - indirect draws and explicit UAV barriers are core D3D12.
    m_DeviceCapabilities.DriverExtensions = false;
    m_DeviceCapabilities.MultiDrawIndirect = true;
    m_DeviceCapabilities.UAVOverlap = true;
    m_DeviceCapabilities.Native16BitTextures = true;
    D3D12ShaderBackend::SetNative16Bit( caps.Native16BitShaderOps );
    D3D12ShaderBackend::SetHeapConstantBuffers( caps.HeapConstantBuffers );
    // A GTX 1060 (Pascal, driver 582.66) hangs the device ~1 s into every world when a frame is submitted while the
    // previous one is still on the GPU: the new frame's first graphics op after the back buffer's PRESENT -> RENDER_TARGET
    // barrier never finishes, whatever that op is. A CPU wait for the previous frame before the submit avoids it (a GPU
    // queue Wait does not); recording still overlaps. It was first limited to pre-Turing cards, but an RTX 4070 reported
    // the same hang at high frame rates, so every NVIDIA GPU gets the wait, on D3D12 and Vulkan alike.
    // -D3D12SERIALIZESUBMIT / -D3D12NOSERIALIZESUBMIT force it either way, on both APIs.
    m_SerializeSubmits = caps.VendorId == 0x10DE;
    if ( GpuDebug::CommandLineHas( "-D3D12SERIALIZESUBMIT" ) ) m_SerializeSubmits = true;
    if ( GpuDebug::CommandLineHas( "-D3D12NOSERIALIZESUBMIT" ) ) m_SerializeSubmits = false;
    m_NoMidFrameSplits = GpuDebug::CommandLineHas( "-D3D12NOSPLITS" );
    if ( m_NoMidFrameSplits ) Logging::Inf( "D3D12: optional mid-frame submits off (-D3D12NOSPLITS)." );
    if ( m_SerializeSubmits )
        Logging::Inf( "{}: each frame is submitted after the previous one finished on the GPU (NVIDIA default; -D3D12NOSERIALIZESUBMIT turns it off).",
            m_Api == Rhi::Backend::Vulkan ? "Vulkan" : "D3D12" );
    D3D12ShaderBackend::SetPushLayouts( caps.PushLayouts );
    D3D12ShaderBackend::SetNativeDescriptorHeap( caps.NativeDescriptorHeapStride );
    m_DeviceCapabilities.LayeredRendering = caps.LayeredRendering;
    // Gated at adapter selection (DeviceSupportsBindless), so a device that got this far has it.
    m_DeviceCapabilities.BindlessResources = true;
    m_DeviceCapabilities.EnhancedBarriers = caps.EnhancedBarriers;
    m_DeviceCapabilities.TypedUAVLoadAdditionalFormats = caps.TypedUAVLoadAdditionalFormats;
    m_DeviceCapabilities.RayQuery = caps.RayQuery;
    m_DeviceCapabilities.TransientAliasing = caps.VendorId != 0x10DE;
    m_DeviceCapabilities.IntegratedGpu = caps.Integrated;
    Engine::GAPI->GetRendererState().RendererSettings.ApplyDeviceCapabilities( m_DeviceCapabilities );
    Logging::Inf( "Device is {}integrated; integrated-GPU shader tuning {}.", m_DeviceCapabilities.IntegratedGpu ? "" : "not ",
        Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.IntegratedGpuTuning ? "on" : "off" );
    // Pending ini migrations (iGPU / NVIDIA defaults); what they change is written to the ini at once.
    Engine::GAPI->GetRendererState().RendererSettings.MigrateSettings( m_DeviceCapabilities, true, MENU_SETTINGS_FILE );
    m_UmaDirectBufferWrites = caps.Integrated && caps.GpuUploadHeap
        && Engine::GAPI->GetRendererState().RendererSettings.UseUmaDirectBufferWrites;
    {
        const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
        Logging::Inf( "GPU upload heap (ReBAR) {}; rings in it: instances {}, constants {}, vertices {}, draw args {}.",
            caps.GpuUploadHeap ? "available" : "unavailable", rs.UseGpuUploadRings ? "on" : "off",
            rs.UseGpuUploadConstants ? "on" : "off", rs.UseGpuUploadVertices ? "on" : "off",
            rs.UseGpuUploadDrawArgs && m_Api == Rhi::Backend::D3D12 ? "on" : "off" );
    }
    if ( caps.Integrated ) {
        Logging::Inf( "UMA: cache-coherent {}, GPU_UPLOAD heap {}; direct static buffer writes {}.",
            caps.CacheCoherentUma ? "yes" : "no", caps.GpuUploadHeap ? "yes" : "no", m_UmaDirectBufferWrites ? "on" : "off" );
    }

    if ( !InitCopyQueue() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to initialize the copy queue." );
        return XR_FAILED;
    }
    if ( m_Api == Rhi::Backend::D3D12 ) D3D12DirectStorage::Init( m_Rhi.Get() );
    LogAddressSpace( "init: after the copy queue", false );
    if ( !CreateSrvHeap() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create SRV heap." );
        return XR_FAILED;
    }
    // Before any shader compiles: GD_HEAP_CHECK is a shader define.
    if ( GpuDebug::HeapCheck() ) {
        if ( !caps.ShaderStoresAllStages ) {
            Logging::Wrn( "GPU heap check: the device can't write buffers from vertex/pixel shaders; the check stays off." );
        } else {
            m_HeapCheck = std::make_unique<D3D12HeapCheck>();
            if ( m_HeapCheck->Init( m_Rhi.Get(), GetSrvCpuHandle( D3D12HeapCheck::kReportSlot ), GetSrvCpuHandle( D3D12HeapCheck::kLiveSlot ), kBackBufferMax ) ) {
                std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
                m_HeapCheck->SetLiveRange( 0, m_SrvAllocated );
            } else {
                m_HeapCheck.reset();
            }
        }
        D3D12ShaderBackend::SetHeapCheck( m_HeapCheck != nullptr );
    }
    // Also before any shader compiles: GD_MIP_FEEDBACK is a shader define. The slot is reserved either way.
    if ( caps.ShaderStoresAllStages ) {
        m_MipFeedback = std::make_unique<D3D12MipFeedback>();
        if ( !m_MipFeedback->Init( m_Rhi.Get(), GetSrvCpuHandle( kMipFeedbackSlot ), kBackBufferMax ) ) m_MipFeedback.reset();
    }
    D3D12ShaderBackend::SetMipFeedback( m_MipFeedback != nullptr );
    // Tier 2: reads of unmapped tiles return zero and SRVs take a min-LOD clamp, which is all the texture streamer needs.
    if ( caps.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2 ) m_TilePool = std::make_shared<D3D12TilePool>( m_Rhi.Get() );
    Logging::Inf( "D3D12: tiled resources tier {}{}", caps.TiledResourcesTier, m_TilePool ? " (texture tiles on)" : "" );
    if ( GpuDebug::GpuTimers() ) {
        m_GpuTimers = std::make_unique<D3D12GpuTimers>();
        if ( !m_GpuTimers->Init( m_Rhi.Get(), kBackBufferMax, m_Api == Rhi::Backend::Vulkan ) ) m_GpuTimers.reset();
    }
    if ( !m_TexturePool.Attach( *this ) ) {
        // Non-fatal: nothing consumes the pool yet (see D3D12RenderGraph.h), so a failure here just means
        // that infrastructure stays unavailable until the next Init(). Nothing in today's frame depends on it.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the pooled-render-target RTV heap." );
    }
    if ( !m_AliasArena.Attach( *this, Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.UseTransientAliasing ) ) {
        // Non-fatal for the same reason: no pass constructs a D3D12RenderGraph yet (see D3D12RenderGraph.h).
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the render-graph aliasing arena." );
    }
    // Must run BEFORE any Create*() too: every scene PSO bakes kSceneColorFormat into RTVFormats[0]. And before the
    // precompile below: the passes that write smooth gradients into the scene colour dither for R11G11B10
    // (SCENE_COLOR_R11G11B10, Shaders/include/SceneColorDither.hlsl), so the format is part of their shader macros.
    // R11G11B10 drops alpha (TAA keeps its own RGBA16F history for that); it is also an optional typed-UAV format.
    {
        auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
        // TAA keeps its history in its own RGBA16F pair (D3D12Taa.cpp), so it does not need the scene colour's alpha.
        if ( rs.GetUseCompressedBackBuffer( false ) ) {
            if ( m_DeviceCapabilities.TypedUAVLoadAdditionalFormats ) {
                kSceneColorFormat = DXGI_FORMAT_R11G11B10_FLOAT;
                Logging::Inf( "D3D12: compressed scene colour (R11G11B10_FLOAT){}.",
                    rs.CompressBackBuffer ? "" : ", integrated-GPU tuning" );
            } else {
                Logging::Wrn( "D3D12: CompressBackBuffer requested but the device lacks "
                    "TypedUAVLoadAdditionalFormats; keeping R16G16B16A16_FLOAT." );
                rs.CompressBackBuffer = false;
            }
        }
    }
    D3D12ShaderBackend::SetSceneColorR11G11B10( kSceneColorFormat == DXGI_FORMAT_R11G11B10_FLOAT );
    D3D12ShaderBackend::SetRayQuery( caps.RayQuery );
    m_ShaderBackend.SetTarget( caps.Shaders );
    // Compile everything a previous run used on all cores (a no-op until a run has recorded the manifest).
    // The workers run ahead of / next to the serial pipeline creation below: a shader that is still being compiled
    // is waited for, one nobody started yet is compiled by the pass that needs it.
    D3D12ShaderBackend::SetMsaaReplay( static_cast<uint32_t>( Engine::GAPI->GetRendererState().RendererSettings.MSAASamples ) );
    D3D12ShaderBackend::FreezeSettings( Engine::GAPI->GetRendererState().RendererSettings );
    m_ShaderBackend.StartPrecompile( "startup", false, D3D12ShaderBackend::CompiledSettingsKey() );
    LogAddressSpace( "init: after descriptor heaps, texture pool and transient arena", false );
    m_Rhi->SetMaterialSampler( D3D12RootLayout::MaterialSampler( m_AppliedMipLodBias, m_AppliedAnisotropy ) );   // before the root signatures
    if ( !m_Pipelines.Init( m_Rhi.Get(), &m_ShaderBackend ) ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to init the pipeline-state module." );
        return XR_FAILED;
    }
    // The G-buffer prepass PSOs bake the visibility buffer in (or not); changing it needs a restart.
    m_Pipelines.VisBuffer = Engine::GAPI->GetRendererState().RendererSettings.VisibilityBuffer;
    m_Pipelines.NormalFormat = Engine::GAPI->GetRendererState().RendererSettings.AccurateNormals
        ? kGBufferNormalFormat : kGBufferNormalFormatCompact;

    // Must run BEFORE any Create*(): it decides m_Pipelines.DisplayFormat, which every display-space PSO
    // (2D/UI, video, preview, lines, tonemap, SMAA's final pass, sharpen) bakes into its RTV format. That is
    // also why the HDR toggle needs a restart rather than taking effect on the next resize.
    DetectHdrOutputCapability();
    if ( m_HdrOutputActive && !m_Pipelines.CreateHdrEncode() ) {
        // Without the encode pass nothing in the FP16 display buffer would ever reach the swapchain, so give
        // up on HDR here — while it is still free to do so, i.e. before any display-space PSO has baked
        // DisplayFormat. Everything downstream then builds exactly as it does in SDR.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the HDR scanout encode pipeline; falling back to SDR output." );
        m_HdrOutputActive = false;
        m_HdrEncodePQ = false;
        m_Pipelines.DisplayFormat = m_Pipelines.SwapchainFormat = kSdrBackBufferFormat;
    }
    if ( !m_Pipelines.CreateUI() || !CreateUIVertexBuffers() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the 2D/UI pipeline." );
        return XR_FAILED;
    }
    if ( !m_Pipelines.CreateUI2D() ) {
        // Non-fatal: SupportsUI2D() stays false and the 2D UI keeps the fixed-function path.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the native 2D UI pipeline." );
    }
    if ( !CreateWhiteTexture() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the white fallback texture." );
        return XR_FAILED;
    }
    LogAddressSpace( "init: after the UI pipelines", false );
    LoadDistortionTexture();   // non-fatal: wet ground just skips the no-normalmap fallback if this is missing
    if ( !InitScene() ) {
        if ( m_Api == Rhi::Backend::D3D12 ) return XR_FAILED;
        // Vulkan keeps menus and UI without a scene; the line above names the pass that failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: the scene failed to initialize on Vulkan; drawing menus and UI only." );
        m_SceneEnabled = false;
        CreateDisplayOnlyPipelines();
    }
    D3D12ShaderBackend::LogAndResetCacheStats( "startup" );
    D3D12ShaderBackend::SaveManifest();
    LogAddressSpace( "init: after the scene (pipelines, arenas, GPU world/scene)", true );
    Logging::Inf( "D3D12GraphicsEngine initialized (device + 2D + world + VOB + skeletal + water + particle + decal + HDR tonemap pipelines up). Swapchain is created once the game window is set." );
    return XR_SUCCESS;
}


/** The scene half of Init(): the world/VOB/skeletal/shadow/post pipelines and their resources. False when a
    pass nothing else falls back for failed (already logged). */
bool D3D12GraphicsEngine::InitScene() {
    if ( !m_Pipelines.CreateWorld() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the world-mesh pipeline." );
        return false;
    }
    if ( !m_Pipelines.CreateDepthPrepass() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the depth prepass pipeline." );
        return false;
    }
    if ( !CreateWorldIndirect() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the world ExecuteIndirect resources." );
        return false;
    }
    if ( !m_Pipelines.CreateWorldTransparency() ) {
        // Non-fatal: DrawWorldTransparencyRun early-outs on a missing root sig, which leaves the peeled
        // alpha-blended world surfaces (ice/glass) simply undrawn — the same as before this pass existed,
        // minus their opaque stand-in. Everything else keeps rendering.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the alpha-blended world-mesh pipeline "
            "(ice/glass surfaces will not be drawn)." );
    }
    if ( !m_Pipelines.CreateLightCull() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the light-culling compute pipeline." );
        return false;
    }
    if ( !m_Pipelines.CreateVob() || !CreateVobInstanceBuffers() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the VOB pipeline." );
        return false;
    }
    if ( !CreateVobIndirect() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the VOB ExecuteIndirect resources." );
        return false;
    }
    if ( !m_Pipelines.CreateCull() || !CreateVobCullResources() ) {
        // Non-fatal: GPU VOB culling is an optimization, not a resource anything samples unconditionally.
        // EvaluateGpuVobCulling() returns false when any of this is missing, which leaves the CPU per-VOB
        // frustum cull in charge (RndCullContext::drawFlags.SkipVobFrustumCull stays clear) — the exact
        // behavior the backend had before. Must run AFTER CreateVobInstanceBuffers (it sizes the compacted
        // instance buffer from m_VobInstanceBufferCapacity) and after CreateVobIndirect.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the GPU VOB-culling resources (falling back to CPU frustum culling)." );
    }
    if ( !m_Pipelines.CreateWorldCull() )
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the GPU world-cull pipelines (the world stays CPU-collected)." );
    if ( !m_Pipelines.CreateMorphFold() || !CreateMorphFoldResources() ) {
        // Non-fatal, but it MUST be attempted here — before the first world/attachment conversion. Whether
        // the fold is available is what decides how a morph submesh's vertex buffer is created (DEFAULT+UAV
        // for the GPU fold vs DYNAMIC+CA_WRITE for ZENGIN's CPU deform), and MorphGpu::IsActive() freezes
        // that answer for the session. Failing here simply leaves the CPU deform as the path.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the GPU morph-fold resources (morph meshes will deform on the CPU)." );
    }
    if ( !CreateLightBuffer() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the point-light buffer." );
        return false;
    }
    if ( !m_Pipelines.CreateSkeletal() || !CreateSkeletalConstantBuffers() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the skeletal pipeline." );
        return false;
    }
    // Every skeletal pass draws the vertices this poses, so it is as fatal as the pipeline above.
    if ( !m_Pipelines.CreateSkinning() || !CreateSkinningResources() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the compute skinning resources." );
        return false;
    }
    if ( !CreateSkeletalIndirect() ) {
        // Fatal: both skeletal passes submit exclusively through these (T9), so a missing signature/ring would
        // silently drop every NPC/monster and every node attachment. Must run after CreateSkeletal (it needs
        // Skeletal.RootSig) and after CreateVobIndirect (the attachment rings ride the VOB command signature).
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the skeletal ExecuteIndirect resources." );
        return false;
    }
    if ( !CreateLightConstantBuffer() || !CreateShadowConstantBuffer() || !m_ShadowMap.Init() ) {
        // Fatal: the lit world PSO samples the shadow map (t4) + CB (b3) unconditionally, so a missing map would
        // leave those root slots unbound. Failing here cleanly falls back to D3D11 (D3D12 is dev-forced/opt-in).
        // Runs after the depth-prepass + VOB + skeletal pipelines so the caster PSOs can reuse all three depth VS blobs.
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the sun shadow map." );
        return false;
    }
    if ( !m_Pipelines.CreatePointShadow() || !m_PointShadows.Init() ) {
        // Fatal: the lit PSOs sample the cube array (t5) unconditionally once P2.10d lands, so a missing resource
        // would leave that root slot unbound. Failing here cleanly falls back to D3D11 (D3D12 is dev-forced).
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create point-light shadow cubes." );
        return false;
    }
    if ( !m_Pipelines.CreateWater() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the water pipeline." );
        return false;
    }
    if ( !CreateWaterConstantBuffers() ) {
        // Fatal-ish for water only: DrawWaterSurfaces skips its color pass without the CB (the Z-prepass
        // still runs so height fog stays correct), leaving water surfaces unshaded. Not worth failing the
        // whole backend over — but it should never happen, so log it loudly.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the water constant buffers (water will not be shaded)." );
    }
    LoadReflectionCube();   // non-fatal: water then reflects only on-screen geometry via SSR
    if ( m_Rhi->GetCaps().RayQuery ) {
        // Allocates nothing until a pass traces; each pass checks its own pipeline, so a shader reload can bring it back
        m_RayTracing = std::make_unique<D3D12RayTracing>( *this );
        if ( !m_Pipelines.CreateWaterRT() || !m_Pipelines.WaterRT.PSO )
            Logging::Wrn( "D3D12GraphicsEngine::Init: ray-traced water reflections unavailable (WaterRT.hlsl); using screen-space reflections." );
        if ( !m_Pipelines.CreateRtShadows() || !m_Pipelines.RtShadows.PSO )
            Logging::Wrn( "D3D12GraphicsEngine::Init: ray-traced shadows unavailable (RtShadows.hlsl); using shadow maps." );
        if ( !m_Pipelines.CreateRtScene() || !m_Pipelines.RtSceneInstances.PSO )
            Logging::Wrn( "D3D12GraphicsEngine::Init: RtSceneInstances.hlsl unavailable; the RT scene collects static VOBs on the CPU." );
    }
    if ( !m_Pipelines.CreateOcean() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: ocean simulation compute (Ocean.hlsl) unavailable; the sea keeps the vertex waves." );
    }
    if ( !m_Pipelines.CreateWaterRipples() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: water ripple compute (WaterRipples.hlsl) unavailable; no wakes on the water." );
    }
    if ( !m_Pipelines.CreateSnowTracks() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: snow track compute (SnowTracks.hlsl) unavailable; no footprints, characters take the snow dusting." );
    }
    if ( !m_Pipelines.CreateSsrGate() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: SSR copy gate unavailable (SsrGate.hlsl); the opaque snapshot is copied every frame while SSR is on." );
    }
    if ( !m_Pipelines.CreateSspr() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: planar reflections unavailable (Sspr.hlsl); reflective ice marches the screen instead." );
    }
    if ( !m_Pipelines.CreateWaterSkyAverage() || !CreateWaterSkyAverage() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: water sky average unavailable; missed sky reflections use the cube." );
    }
    if ( !m_Pipelines.CreateParticle() || !CreateParticleInstanceBuffers() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the particle pipeline." );
        return false;
    }
    if ( !m_Pipelines.CreateDecal() || !CreateDecalQuadVB() || !CreateDecalInstanceBuffers() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the decal pipeline." );
        return false;
    }
    if ( !m_Pipelines.CreateTonemap() ) {
        // Fatal: the 3D scene PSOs now target the HDR scene-color RT (kSceneColorFormat), so without the tonemap
        // resolve nothing reaches the swapchain. Failing here cleanly falls back to D3D11 (D3D12 is dev-forced).
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the tonemap pipeline." );
        return false;
    }
    if ( !m_Pipelines.CreateLumAdapt() || !CreateLumAdaptedBuffer() ) {
        // Fatal: Tonemap.hlsl's PS now reads m_LumAdaptedBuffer (t1) unconditionally every frame — a missing
        // buffer would leave that root SRV unbound. Same reasoning as the tonemap PSO itself just above.
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the dynamic-exposure (auto-exposure) pipeline." );
        return false;
    }
    if ( !m_Pipelines.CreatePreview() ) {
        Logging::Err( "D3D12GraphicsEngine::Init: failed to create the inventory-item preview pipeline." );
        return false;
    }
    if ( !m_Pipelines.CreateInventoryItem() ) {
        // Non-fatal: RenderItem-mode item previews are skipped; Original mode keeps using the Preview pipeline.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the batched inventory item pipeline." );
    }
    if ( !m_Pipelines.CreateBloom() ) {
        // Non-fatal: bloom is an opt-in visual enhancement (RendererSettings.EnableBloom, default off), not a
        // required resource any other PSO samples unconditionally — unlike tonemap/shadow/point-shadow above.
        // RenderBloom() guards on the PSOs existing and just skips the effect if this failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the bloom pipeline (bloom will be unavailable)." );
    }
    if ( !m_Pipelines.CreateGhost() ) {
        // Non-fatal: ghost/transparency VOBs are a niche effect (invisible-potion/fade items). DrawGhostVobs()
        // guards on Ghost.PSO existing and, if this failed, simply drains+discards Engine::GAPI->TransparencyVobs
        // every frame instead of drawing it — GothicAPI still needs that drain to avoid an unbounded per-frame leak.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the ghost pipeline (ghost VOBs will be invisible)." );
    }
    if ( !m_Pipelines.CreateGhostSkeletal() ) {
        // Non-fatal: skeletal ghosts (invisible/fading NPCs) are rarer still. DrawGhostVobs() guards on
        // GhostSkeletal.PSO existing and just skips those entries (still drained, no leak) if this failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the skeletal ghost pipeline (invisible NPCs will not render)." );
    }
    if ( !m_Pipelines.CreateGrass() ) {
        // Non-fatal: vegetation boxes are an optional decoration layer. DrawVegetation() guards on
        // Grass.PSO existing and just skips the pass (grass simply doesn't render) if this failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the grass pipeline (vegetation boxes will not render)." );
    } else if ( !m_ShadowMap.CreateGrassCaster() ) {
        // Non-fatal: the CSM pass guards on the grass caster PSO and just skips grass's shadow
        // contribution (it still renders lit, just casts no shadow) if this failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the grass shadow-caster pipeline (grass will not cast shadows)." );
    }
    if ( !CreateShadowRecordCommandLists() ) {
        // Non-fatal: BeginShadowRecording() checks m_ShadowCmdListsReady and falls back to recording every shadow
        // pass serially into m_CmdList (exactly what it did before) — slower, identical output.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the shadow command lists (shadow passes will be recorded single-threaded)." );
    }
    if ( !m_Pipelines.CreateVideo() ) {
        // Non-fatal: Bink cutscene playback (zBinkPlayer.cpp) is a niche path. DrawVertexArray's PS_Video branch
        // guards on Video.PSO existing and falls back to the normal FF/UI draw (a black/untextured quad) if not.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the video (Bink) pipeline (cutscenes will not render)." );
    }
    if ( !m_Pipelines.CreateSmaa() ) {
        // Non-fatal: SMAA is an opt-in AA mode (RendererSettings.AntiAliasingMode == AA_SMAA). RenderSMAA()
        // guards on the PSOs existing and just skips the effect (no AA) if this failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the SMAA pipeline (SMAA anti-aliasing will be unavailable)." );
    } else {
        LoadSmaaTextures();   // non-fatal; RenderSMAA also guards on the LUTs being present
    }
    if ( !m_Pipelines.CreateSharpen() ) {
        // Non-fatal: RenderSharpen() guards on the PSO for the selected mode and just leaves the frame
        // unsharpened. Note this one IS on by default (RendererSettings.SharpeningMode == SHARPEN_CAS).
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the sharpen pipeline (the image will not be sharpened)." );
    }
    if ( !m_Pipelines.CreateFsr1() ) {
        // Non-fatal: FSR 1 then runs through the FFX library on the HDR scene (Fsr1LateEligible).
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the FSR 1 pipelines (using the FFX library for FSR 1)." );
    }
    if ( !m_Pipelines.CreateGammaCorrect() ) {
        // Non-fatal: ApplyDisplayGammaCorrection() guards on the PSO, so the frame just shows at the
        // uncorrected 1.0/1.0 brightness and contrast.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the gamma-correct pipeline (the brightness/contrast sliders will do nothing)." );
    }
    if ( !m_Pipelines.CreateUnderwater() ) {
        // Non-fatal: DrawUnderwaterEffects() guards on the PSOs, so a failure here just leaves the frame
        // untinted and undistorted while swimming — everything else renders as before.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the underwater pipeline (no underwater screen effect)." );
    }
    if ( !m_Pipelines.CreateAO() ) {
        // Non-fatal: SSAO is an opt-in visual enhancement (RendererSettings.AoMode, defaults to a real AO mode
        // but nothing else depends on it unconditionally). RenderSSAO() guards on the PSOs existing and just
        // leaves the AO mask at white (no occlusion) if this failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the SSAO pipeline (screen-space AO will be unavailable)." );
    }
    // Intel XeGTAO — AoMode::AO_ASSAO on this backend. Non-fatal: IsGtaoEnabled() reports false and RenderSSAO
    // falls back to the simple SSAO path above, so a failure here costs AO quality, never AO.
    if ( !m_Pipelines.CreateGtao() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the XeGTAO pipeline "
            "(AO mode 'ASSAO' will fall back to the simple SSAO)." );
    }
    // Screen-space GI. Non-fatal: IsSsgiEnabled() reports false and the lit passes keep their plain ambient.
    if ( !m_Pipelines.CreateSsgi() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the SSGI pipeline (screen-space GI will be unavailable)." );
    }
    if ( !m_Pipelines.CreateDdgi() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the DDGI pipeline (ray-traced GI will be unavailable)." );
    }
    // Motion-vector G-buffer support (camera-velocity fill + debug overlay). Non-fatal: nothing consumes the
    // velocity/normal targets yet (TAA consumes velocity; FSR3 is still to come, and XeGTAO deliberately derives
    // its own normals from the depth snapshot instead), so a failure here costs TAA, never the frame. CreateMotionConstantBuffers must succeed too — without
    // the CB the *GBuf prepass PSOs would have an unbound root CBV, so failure disables the whole feature.
    if ( !m_Pipelines.CreateMotion() || !CreateMotionConstantBuffers() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the motion-vector pipeline "
            "(no motion vectors / normal buffer — TAA and FSR3 will have no input)." );
        m_MotionResourcesReady = false;
    }
    // Temporal AA (Intel's TAA resolve). Non-fatal: RenderTAA and AdvanceJitter both guard through
    // IsTaaEnabled(), so a failure here leaves the frame un-jittered and un-resolved exactly as before.
    if ( !m_Pipelines.CreateTaa() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the TAA pipeline (temporal AA unavailable)." );
    }
    // Depth of field. Non-fatal and opt-in (RendererSettings.EnableDoF, off by default): RenderDepthOfField
    // guards on the PSOs and leaves the whole scene in focus if this failed. Its textures are built lazily the
    // first time DoF is switched on, not here — see CreateDoFResources.
    if ( !m_Pipelines.CreateDoF() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the depth-of-field pipeline (DoF unavailable)." );
    }
    if ( !m_Pipelines.CreateSkyIbl() ) {
        // Non-fatal: the lit shaders test the sky-IBL cube indices for 0xFFFFFFFF and fall back to the flat
        // ambient term they used before this existed, so a failure here costs indirect specular, not lighting.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the sky-IBL pipeline (falling back to flat ambient)." );
    } else if ( !CreateSkyIblResources() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the sky-IBL cubemaps (falling back to flat ambient)." );
    }
    if ( !m_Pipelines.CreateSky() ) {
        // Non-fatal: DrawSky() falls back to Gothic's fixed-function sky (zCSkyController_Outdoor::RenderSkyPre)
        // whenever DrawAtmosphereSkyDome() can't draw, so a failure here costs the per-frame draw-call saving,
        // never the sky itself.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the sky-dome pipeline (falling back to Gothic's fixed-function sky)." );
    } else if ( !CreateSkyConstantBuffers() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the sky-dome constant buffers (falling back to Gothic's fixed-function sky)." );
    }
    if ( !m_Pipelines.CreateFog() ) {
        // Non-fatal: the height-fog/god-ray composition is opt-in (RendererSettings.DrawFog / EnableGodRays)
        // and outdoor-only. RenderFogAndGodRays() guards on the PSOs; EvaluateHeightFogActive() additionally
        // keeps the geometry shaders' cheap linear distance fog switched ON when this failed, so a broken
        // composition pipeline degrades to the pre-existing D3D12 fog instead of no fog at all.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the height-fog/god-ray pipeline (falling back to the shaders' linear distance fog)." );
    } else if ( !CreateFogConstantBuffers() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the height-fog constant buffers (falling back to the shaders' linear distance fog)." );
    }
    if ( !m_Pipelines.CreateLowClouds() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the low cloud pipelines (low clouds unavailable)." );
    } else if ( !CreateLowCloudConstantBuffers() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the low cloud constant buffers (low clouds unavailable)." );
    }
    if ( !m_Pipelines.CreateFogZones() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the fog zone pipelines (fog zone volumes unavailable)." );
    } else if ( !CreateFogZoneConstantBuffers() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the fog zone constant buffers (fog zone volumes unavailable)." );
    }
    if ( !m_Pipelines.CreateAdvanceRain() ) {
        // Non-fatal: rain/snow is an opt-in weather effect (RendererSettings.EnableRain). AdvanceRain() guards
        // on the PSO existing and just skips advancing/drawing particles if this failed.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the rain-advance compute pipeline (rain/snow particles will be unavailable)." );
    }
    if ( !m_Pipelines.CreateRainDraw() ) {
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the rain-draw pipeline (rain/snow particles will be unavailable)." );
    }
    if ( !m_Pipelines.CreateLines() || !CreateLineVertexBuffers() ) {
        // Non-fatal: debug/editor lines are a diagnostic overlay. DrawLines() guards on the PSOs + ring
        // existing; D3D12LineRenderer still drains its caches every frame either way (no unbounded growth).
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the debug-line pipeline (debug lines will not render)." );
    }
    if ( !m_Pipelines.CreateFx() || !CreateFxVertexBuffers() ) {
        // Non-fatal: the three FX passes guard on the root sig / ring existing. Without them blood splatter,
        // spell ground marks and weapon/spell trails simply don't draw — the same as before they were ported.
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the FX pipeline (quad marks and poly strips will not render)." );
    }
    return true;
}


void D3D12GraphicsEngine::CreateDisplayOnlyPipelines() {
    // Everything the menus, HUD, 2D inventory, video and the overlay draw with; all non-fatal here.
    if ( !m_Pipelines.CreatePreview() )
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the inventory-item preview pipeline." );
    if ( !m_Pipelines.CreateInventoryItem() )
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the batched inventory item pipeline." );
    if ( !m_Pipelines.CreateVideo() )
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the video (Bink) pipeline." );
    if ( !m_Pipelines.CreateGammaCorrect() )
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the gamma-correct pipeline." );
    if ( !m_Pipelines.CreateLines() || !CreateLineVertexBuffers() )
        Logging::Wrn( "D3D12GraphicsEngine::Init: failed to create the debug-line pipeline." );
}


bool D3D12GraphicsEngine::InitCopyQueue() {
    Rhi::Device* device = m_Rhi.Get();
    if ( !device ) return false;

    device->GetCopyQueue()->SetName( L"TextureCopyQueue" );

    if ( FAILED( device->CreateFence( 0, m_CopyFence.ReleaseAndGetAddressOf() ) ) )
        return false;

    m_CopyFenceEvent = CreateEvent( nullptr, FALSE, FALSE, nullptr );
    return m_CopyFenceEvent != nullptr;
}


void D3D12GraphicsEngine::ReleaseCompletedCopyResources( UINT64 fenceValue ) {
    // Caller holds m_CopyQueueMutex. Pending batches are pushed in ascending fence order, so the front
    // is always the oldest — stop at the first not-yet-completed batch.
    while ( !m_PendingCopyReleases.empty() ) {
        auto& pending = m_PendingCopyReleases.front();
        if ( pending.FenceValue > fenceValue ) break;
        // Staging buffers are done being read: drop the one-off ones, but recycle the command
        // allocator+list for reuse by the next batch (their copies have completed, so Reset is now
        // legal) — and likewise hand the pooled staging chunks back instead of freeing them, which is
        // what keeps steady-state uploads at zero CreateResource calls.
        if ( pending.CopyAllocator && pending.CopyCommandList ) {
            m_FreeCopyCmdObjects.push_back( CopyCmdObjects{
                std::move( pending.CopyAllocator ), std::move( pending.CopyCommandList ) } );
        }
        for ( auto& chunk : pending.StagingChunks ) {
            chunk.Offset = 0;
            m_FreeStagingChunks.push_back( std::move( chunk ) );
        }
        m_CopyBytesInFlight -= std::min( m_CopyBytesInFlight, pending.Bytes );
        m_PendingCopyReleases.pop_front(); // O(1) popped release, zero memory shifts
    }
}


void D3D12GraphicsEngine::WaitForCopyFence( UINT64 fenceValue ) {
    if ( !m_CopyFence ) return;
    if ( m_CopyFence->GetCompletedValue() >= fenceValue ) return;
    // A null event blocks in place: m_CopyFenceEvent is auto-reset and WaitForGpuIdle waits on it from another thread.
    m_CopyFence->SetEventOnCompletion( fenceValue, nullptr );
}


void D3D12GraphicsEngine::QueueTileMapping( D3D12TileMapping mapping ) {
    std::scoped_lock lock( m_CopyQueueMutex );
    m_PendingTileMappings.push_back( std::move( mapping ) );
}


bool D3D12GraphicsEngine::UploadTextureSubresources( Rhi::Resource* dst, const D3D12_SUBRESOURCE_DATA* subresources, UINT numSubresources,
    UINT firstSubresource ) {
    if ( !dst || !subresources || numSubresources == 0 ) return false;
    Rhi::Device* device = m_Rhi.Get();

    D3D12_RESOURCE_DESC desc = dst->GetDesc();

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts( numSubresources );
    std::vector<UINT>    numRows( numSubresources );
    std::vector<UINT64>  rowSizes( numSubresources );
    UINT64 totalBytes = 0;
    device->GetCopyableFootprints( &desc, firstSubresource, numSubresources, 0, layouts.data(), numRows.data(), rowSizes.data(), &totalBytes );

    // `base` is the staging buffer's CPU address; the footprints' offsets are relative to it.
    auto writeRows = [&]( BYTE* base ) {
        for ( UINT i = 0; i < numSubresources; ++i ) {
            BYTE* dstSlice = base + layouts[i].Offset;
            const BYTE* srcData = reinterpret_cast<const BYTE*>( subresources[i].pData );
            for ( UINT row = 0; row < numRows[i]; ++row ) {
                memcpy( dstSlice + static_cast<SIZE_T>( layouts[i].Footprint.RowPitch ) * row,
                    srcData + static_cast<SIZE_T>( subresources[i].RowPitch ) * row,
                    static_cast<SIZE_T>( rowSizes[i] ) );
            }
        }
    };
    auto recordCopies = [&]( Rhi::Resource* staging ) {
        for ( UINT i = 0; i < numSubresources; ++i ) {
            Rhi::TextureCopyLocation dstLoc = {};
            dstLoc.pResource = dst;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = firstSubresource + i;
            Rhi::TextureCopyLocation srcLoc = {};
            srcLoc.pResource = staging;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint = layouts[i];
            m_CopyBatchList->CopyTextureRegion( &dstLoc, 0, 0, 0, &srcLoc, nullptr );
        }
        m_CopyBatchDestResources.emplace_back( dst );   // see PendingCopyRelease::DestResources
        m_CopyBatchBytes += totalBytes;
    };

    // Pooled staging: reserve + record under the lock, fill outside it (the flush waits for writers).
    {
        BYTE* cpu = nullptr;
        bool flush = false;
        {
            std::scoped_lock lock( m_CopyQueueMutex );
            if ( !BeginCopyBatch() ) return false;
            Rhi::Resource* staging = nullptr;
            UINT64 offset = 0;
            uint8_t* at = nullptr;
            if ( AcquireStagingSpaceLocked( totalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &staging, &offset, &at ) ) {
                for ( auto& l : layouts ) l.Offset += offset;
                recordCopies( staging );
                m_CopyBatchWriters.fetch_add( 1, std::memory_order_relaxed );
                cpu = at - offset;
                flush = m_CopyBatchBytes >= kCopyBatchFlushThresholdBytes;
                ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
            }
        }
        if ( cpu ) {
            writeRows( cpu );
            m_CopyBatchWriters.fetch_sub( 1, std::memory_order_release );
            if ( flush ) {
                std::scoped_lock lock( m_CopyQueueMutex );
                FlushTextureUploadsLocked();
            }
            return true;
        }
    }

    // Bigger than a chunk: strip by strip, so no staging buffer as large as the texture.
    if ( totalBytes > kStagingChunkSize && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ) {
        for ( UINT i = 0; i < numSubresources; ++i ) {
            const UINT strip = TextureStripRows( layouts[i].Footprint.RowPitch );
            const auto* src = static_cast<const uint8_t*>( subresources[i].pData );
            const size_t pitch = static_cast<size_t>( subresources[i].RowPitch );
            for ( UINT row = 0; row < numRows[i]; row += strip ) {
                if ( !UploadTextureStrip( dst, firstSubresource + i, layouts[i], rowSizes[i], row, std::min( strip, numRows[i] - row ),
                    src + pitch * row, pitch ) ) return false;
            }
        }
        return true;
    }

    // The pool is at its cap: a dedicated staging resource, freed after the batch's fence.
    D3D12_RESOURCE_DESC bufDesc = {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = totalBytes;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<Rhi::Resource> upload;
    if ( FAILED( m_Rhi->CreateResource( DefaultUploadHeapType, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, upload.ReleaseAndGetAddressOf() ) ) )
        return false;
    BYTE* mapped = nullptr;
    D3D12_RANGE noRead = { 0, 0 };
    if ( FAILED( upload->Map( 0, &noRead, reinterpret_cast<void**>( &mapped ) ) ) )
        return false;
    writeRows( mapped );
    upload->Unmap( 0, nullptr );

    std::scoped_lock lock( m_CopyQueueMutex );
    if ( !BeginCopyBatch() )
        return false;
    recordCopies( upload.Get() );
    m_CopyBatchUploadResources.push_back( std::move( upload ) );   // alive until the batch's copies complete
    // Bound VA/memory growth during a long world-load burst that never Presents.
    if ( m_CopyBatchBytes >= kCopyBatchFlushThresholdBytes )
        FlushTextureUploadsLocked();
    ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
    return true;
}


bool D3D12GraphicsEngine::UploadTextureStrip( Rhi::Resource* dst, UINT subresource, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& whole,
    UINT64 rowBytes, UINT firstRow, UINT rows, const uint8_t* src, size_t srcPitch ) {
    const UINT pitch = whole.Footprint.RowPitch, blockRows = DDS::IsBC( whole.Footprint.Format ) ? 4u : 1u;
    const UINT64 bytes = static_cast<UINT64>( pitch ) * rows;
    uint8_t* cpu = nullptr;
    bool flush = false;
    {
        std::unique_lock lock( m_CopyQueueMutex );
        Rhi::Resource* staging = nullptr;
        UINT64 offset = 0;
        for ( ;; ) {
            ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
            if ( !BeginCopyBatch() ) return false;
            if ( AcquireStagingSpaceLocked( bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &staging, &offset, &cpu, kTextureStripKeepChunks ) ) break;
            if ( !m_CopyBatchStagingChunks.empty() ) {
                FlushTextureUploadsLocked();
            } else if ( !m_PendingCopyReleases.empty() ) {
                const UINT64 oldest = m_PendingCopyReleases.front().FenceValue;
                lock.unlock();   // other uploads go on meanwhile
                WaitForCopyFence( oldest );
                lock.lock();
            } else {
                return false;   // no chunk in use anywhere: creating one failed
            }
        }
        Rhi::TextureCopyLocation to = {};
        to.pResource = dst;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.SubresourceIndex = subresource;
        Rhi::TextureCopyLocation from = {};
        from.pResource = staging;
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint = whole;
        from.PlacedFootprint.Offset = offset;
        from.PlacedFootprint.Footprint.Height = std::min( rows * blockRows, whole.Footprint.Height - firstRow * blockRows );
        m_CopyBatchList->CopyTextureRegion( &to, 0, firstRow * blockRows, 0, &from, nullptr );
        if ( m_CopyBatchDestResources.empty() || m_CopyBatchDestResources.back().Get() != dst ) m_CopyBatchDestResources.emplace_back( dst );
        m_CopyBatchBytes += bytes;
        m_CopyBatchWriters.fetch_add( 1, std::memory_order_relaxed );
        flush = m_CopyBatchBytes >= kTextureStripFlushBytes;
    }
    for ( UINT row = 0; row < rows; ++row )
        memcpy( cpu + static_cast<size_t>( pitch ) * row, src + srcPitch * row, static_cast<size_t>( rowBytes ) );
    m_CopyBatchWriters.fetch_sub( 1, std::memory_order_release );
    if ( flush ) {
        std::scoped_lock lock( m_CopyQueueMutex );
        if ( m_CopyBatchBytes >= kTextureStripFlushBytes ) FlushTextureUploadsLocked();
    }
    return true;
}


bool D3D12GraphicsEngine::UploadTextureRows( Rhi::Resource* dst, UINT firstMip, UINT mipCount, const TextureRowSource& rows ) {
    if ( !dst || !rows.Read || mipCount == 0 ) return false;
    ZoneScopedN( "UploadTextureRows" );
    const D3D12_RESOURCE_DESC desc = dst->GetDesc();
    thread_local std::vector<uint8_t> t_Strip;
    for ( UINT i = 0; i < mipCount; ++i ) {
        const UINT mip = firstMip + ( rows.SmallestFirst ? mipCount - 1 - i : i );
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
        UINT numRows = 0;
        UINT64 rowBytes = 0, total = 0;
        m_Rhi->GetCopyableFootprints( &desc, mip, 1, 0, &layout, &numRows, &rowBytes, &total );
        const UINT strip = TextureStripRows( layout.Footprint.RowPitch );
        for ( UINT row = 0; row < numRows; row += strip ) {
            const UINT count = std::min( strip, numRows - row );
            const size_t bytes = static_cast<size_t>( rowBytes ) * count;
            if ( t_Strip.size() < bytes ) t_Strip.resize( bytes );
            // Read before staging is reserved: a flush waits for whoever still fills its chunks.
            if ( !rows.Read( mip, row, count, t_Strip.data() ) ) return false;
            if ( !UploadTextureStrip( dst, mip, layout, rowBytes, row, count, t_Strip.data(), static_cast<size_t>( rowBytes ) ) ) return false;
        }
    }
    return true;
}


bool D3D12GraphicsEngine::AcquireStagingSpaceLocked( UINT64 size, UINT64 alignment,
	Rhi::Resource** outResource, UINT64* outOffset, uint8_t** outCpuPtr, size_t keepChunks ) {
	// Caller holds m_CopyQueueMutex.
	if ( size > kStagingChunkSize ) return false;   // too big to pool — dedicated resource instead
	m_StagingLastUse = GetTickCount64();
	if ( alignment == 0 ) alignment = 1;

	auto tryFit = [&]( StagingChunk& chunk ) {
		const UINT64 aligned = ( chunk.Offset + alignment - 1 ) & ~( alignment - 1 );
		if ( aligned + size > chunk.Capacity ) return false;
		*outResource = chunk.Resource.Get();
		*outOffset = aligned;
		*outCpuPtr = chunk.MappedPtr + aligned;
		chunk.Offset = aligned + size;
		return true;
	};

	// Chunks already charged to this batch. Walking back-to-front finds the most recently used one
	// first; the list is capped at kMaxStagingChunks so this stays trivial.
	for ( auto it = m_CopyBatchStagingChunks.rbegin(); it != m_CopyBatchStagingChunks.rend(); ++it ) {
		if ( tryFit( *it ) ) return true;
	}

	if ( keepChunks && m_FreeStagingChunks.size() + ( kMaxStagingChunks - m_LiveStagingChunks ) <= keepChunks ) return false;

	// Take an idle chunk (its copies have completed — see ReleaseCompletedCopyResources).
	if ( !m_FreeStagingChunks.empty() ) {
		StagingChunk chunk = std::move( m_FreeStagingChunks.back() );
		m_FreeStagingChunks.pop_back();
		chunk.Offset = 0;
		if ( !chunk.MappedPtr ) {   // capture-friendly mode unmaps chunks when their batch goes out
			D3D12_RANGE noRead = { 0, 0 };
			void* mapped = nullptr;
			if ( FAILED( chunk.Resource->Map( 0, &noRead, &mapped ) ) ) {
				--m_LiveStagingChunks;   // drop it; the caller falls back to a dedicated resource
				return false;
			}
			chunk.MappedPtr = static_cast<uint8_t*>( mapped );
		}
		m_CopyBatchStagingChunks.push_back( std::move( chunk ) );
		return tryFit( m_CopyBatchStagingChunks.back() );
	}

	// Grow the pool, up to the VA cap. This is the only CreateResource on the pooled path and it
	// happens a handful of times for the whole process lifetime.
	if ( m_LiveStagingChunks >= kMaxStagingChunks ) return false;

	D3D12_RESOURCE_DESC bufDesc = {};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = kStagingChunkSize;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	D3D12MA::ALLOCATION_DESC allocDesc = {};
	allocDesc.HeapType = DefaultUploadHeapType;

	StagingChunk chunk;
	if ( FAILED( m_Rhi->CreateResource( allocDesc.HeapType, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, chunk.Resource.ReleaseAndGetAddressOf() ) ) ) {
		return false;
	}

	D3D12_RANGE noRead = { 0, 0 };
	void* mapped = nullptr;
	if ( FAILED( chunk.Resource->Map( 0, &noRead, &mapped ) ) ) {
		return false;
	}
	chunk.MappedPtr = static_cast<uint8_t*>( mapped );
	chunk.Capacity = kStagingChunkSize;
	chunk.Offset = 0;
	chunk.Resource->SetName( L"StagingChunk" );

	++m_LiveStagingChunks;
	m_CopyBatchStagingChunks.push_back( std::move( chunk ) );
	return tryFit( m_CopyBatchStagingChunks.back() );
}


bool D3D12GraphicsEngine::UploadBufferData( Rhi::Resource* dst, UINT64 dstOffset, const void* srcData, UINT64 sizeInBytes ) {
	if ( !dst || !srcData || sizeInBytes == 0 ) return false;

	// Record into the shared batched copy list (submitted once at flush) — same rationale as
	// UploadTextureSubresources: no per-call CreateCommandList / ExecuteCommandLists / cross-queue Wait.
	// Fast path: suballocate from the persistently-mapped staging pool. Reserve + record under the lock, memcpy
	// outside it so loader threads fill in parallel; the flush waits for every writer.
	{
		uint8_t* stagingCpu = nullptr;
		bool flush = false;
		{
			std::scoped_lock lock( m_CopyQueueMutex );
			if ( !BeginCopyBatch() )
				return false;
			Rhi::Resource* stagingResource = nullptr;
			UINT64 stagingOffset = 0;
			// 16-byte alignment: CopyBufferRegion imposes none, this is purely so the memcpy lands aligned.
			if ( AcquireStagingSpaceLocked( sizeInBytes, 16, &stagingResource, &stagingOffset, &stagingCpu ) ) {
				m_CopyBatchList->CopyBufferRegion( dst, dstOffset, stagingResource, stagingOffset, sizeInBytes );
				m_CopyBatchDestResources.emplace_back( dst );   // see PendingCopyRelease::DestResources
				m_CopyBatchBytes += sizeInBytes;
				m_CopyBatchWriters.fetch_add( 1, std::memory_order_relaxed );
				flush = m_CopyBatchBytes >= kCopyBatchFlushThresholdBytes;
				ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
			}
		}
		if ( stagingCpu ) {
			memcpy( stagingCpu, srcData, sizeInBytes );
			m_CopyBatchWriters.fetch_sub( 1, std::memory_order_release );
			if ( flush ) {
				std::scoped_lock lock( m_CopyQueueMutex );
				FlushTextureUploadsLocked();
			}
			return true;
		}
	}

	// Pool can't serve it: the upload is bigger than a chunk (world mesh, large wrapped mesh) or the
	// pool is at its VA cap. Dedicated staging resource, freed once the batch's fence completes. Built
	// with the lock RELEASED — this is exactly the big-allocation/big-memcpy case, and blocking every
	// other uploader on it is what the batching was introduced to avoid.
	D3D12_RESOURCE_DESC bufDesc = {};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = sizeInBytes;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	D3D12MA::ALLOCATION_DESC allocDesc = {};
	allocDesc.HeapType = DefaultUploadHeapType;

	ComPtr<Rhi::Resource> upload;
	if ( FAILED( m_Rhi->CreateResource( allocDesc.HeapType, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, upload.ReleaseAndGetAddressOf() ) ) ) {
		return false;
	}

	BYTE* mapped = nullptr;
	D3D12_RANGE noRead = { 0, 0 };
	if ( FAILED( upload->Map( 0, &noRead, reinterpret_cast<void**>(&mapped) ) ) )
		return false;
	memcpy( mapped, srcData, sizeInBytes );
	upload->Unmap( 0, nullptr );

	std::lock_guard<std::mutex> lock( m_CopyQueueMutex );
	if ( !BeginCopyBatch() )   // may be a different batch than the one probed above; harmless
		return false;

	m_CopyBatchList->CopyBufferRegion( dst, dstOffset, upload.Get(), 0, sizeInBytes );

	m_CopyBatchUploadResources.push_back( std::move( upload ) );
	m_CopyBatchDestResources.emplace_back( dst );   // see PendingCopyRelease::DestResources
	m_CopyBatchBytes += sizeInBytes;

	if ( m_CopyBatchBytes >= kCopyBatchFlushThresholdBytes )
		FlushTextureUploadsLocked();

	ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
	return true;
}


HRESULT D3D12GraphicsEngine::CreateStaticBuffer( const D3D12_RESOURCE_DESC& desc, ComPtr<Rhi::Resource>& out, bool& outDirect ) {
	outDirect = false;
	if ( m_UmaDirectBufferWrites ) {
		// Same COMMON birth state as the DEFAULT path: buffers promote implicitly, and the arenas' explicit
		// COPY_DEST -> read barriers (morph refresh) keep working unchanged.
		const HRESULT hr = m_Rhi->CreateResource( D3D12_HEAP_TYPE_GPU_UPLOAD, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
			out.ReleaseAndGetAddressOf() );
		if ( SUCCEEDED( hr ) ) {
			outDirect = true;
			return hr;
		}
		static std::atomic<bool> s_logged{ false };
		if ( !s_logged.exchange( true ) )
			Logging::Wrn( "UMA: a GPU_UPLOAD static buffer failed to allocate (0x{:08X}); falling back to DEFAULT + copy.",
				static_cast<uint32_t>( hr ) );
	}
	return m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, out.ReleaseAndGetAddressOf() );
}


bool D3D12GraphicsEngine::WriteBufferDirect( Rhi::Resource* dst, UINT64 dstOffset, const void* srcData, UINT64 sizeInBytes ) {
	if ( !dst || !srcData || sizeInBytes == 0 ) return false;
	// Write-combined on D3D12: one sequential memcpy, never read back.
	D3D12_RANGE noRead = { 0, 0 };
	void* mapped = nullptr;
	if ( FAILED( dst->Map( 0, &noRead, &mapped ) ) ) return false;
	memcpy( static_cast<uint8_t*>( mapped ) + dstOffset, srcData, static_cast<size_t>( sizeInBytes ) );
	const D3D12_RANGE written = { static_cast<SIZE_T>( dstOffset ), static_cast<SIZE_T>( dstOffset + sizeInBytes ) };
	dst->Unmap( 0, &written );
	return true;
}


bool D3D12GraphicsEngine::BeginCopyBatch() {
	if ( m_CopyBatchOpen ) return true;
	Rhi::Device* device = m_Rhi.Get();
	if ( !device ) return false;

	// Recycle a completed (allocator,list) pair if one is available, else create one.
	if ( !m_FreeCopyCmdObjects.empty() ) {
		m_CopyBatchAllocator = std::move( m_FreeCopyCmdObjects.back().Allocator );
		m_CopyBatchList = std::move( m_FreeCopyCmdObjects.back().List );
		m_FreeCopyCmdObjects.pop_back();
		if ( FAILED( m_CopyBatchAllocator->Reset() ) ) return false;         // safe: its copies completed (fence-gated recycle)
		if ( FAILED( m_CopyBatchList->Reset( m_CopyBatchAllocator.Get(), nullptr ) ) ) return false;
	} else {
		if ( FAILED( device->CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE_COPY, m_CopyBatchAllocator.ReleaseAndGetAddressOf() ) ) )
			return false;
		if ( FAILED( device->CreateCommandList( D3D12_COMMAND_LIST_TYPE_COPY,
			m_CopyBatchAllocator.Get(), nullptr, m_CopyBatchList.ReleaseAndGetAddressOf() ) ) )
			return false;
		m_CopyBatchList->SetName( L"TextureCopyBatch" );
		// CreateCommandList returns the list already open for recording.
	}
	m_CopyBatchOpen = true;
	m_CopyBatchBytes = 0;
	return true;
}


void D3D12GraphicsEngine::FlushTextureUploadsLocked() {
	// Tile mappings first: the batch's copies may write the tiles they map. Queue order covers the rest.
	if ( !m_PendingTileMappings.empty() ) {
		Rhi::CommandQueue* queue = m_Rhi->GetCopyQueue();
		for ( D3D12TileMapping& m : m_PendingTileMappings ) {
			queue->UpdateTileMappings( m.Resource.Get(), static_cast<UINT>( m.Coords.size() ), m.Coords.data(), m.Sizes.data(), m.Heap,
				static_cast<UINT>( m.Counts.size() ), m.Flags.empty() ? nullptr : m.Flags.data(),
				m.Offsets.empty() ? nullptr : m.Offsets.data(), m.Counts.data() );
		}
		m_PendingTileMappings.clear();
		if ( !m_CopyBatchOpen ) {
			// Nothing to copy: still make the direct queue wait for the mappings.
			const UINT64 fenceValue = ++m_CopyFenceValue;
			queue->Signal( m_CopyFence.Get(), fenceValue );
			m_Rhi->GetDirectQueue()->Wait( m_CopyFence.Get(), fenceValue );
		}
	}
	if ( !m_CopyBatchOpen ) return;
	// Uploaders fill reserved staging space outside the lock; the batch may only go out once they are done.
	while ( m_CopyBatchWriters.load( std::memory_order_acquire ) != 0 ) std::this_thread::yield();
	m_CopyBatchOpen = false;

	// A capture tool shadows mapped memory and serialises it; with every writer done, hand the chunks back unmapped.
	if ( GpuDebug::CaptureFriendly() ) {
		for ( auto& chunk : m_CopyBatchStagingChunks ) {
			if ( !chunk.MappedPtr ) continue;
			const D3D12_RANGE written = { 0, static_cast<SIZE_T>( chunk.Offset ) };
			chunk.Resource->Unmap( 0, &written );
			chunk.MappedPtr = nullptr;
		}
	}

	if ( FAILED( m_CopyBatchList->Close() ) ) {
		// Drop the batch; its staging buffers free with the ComPtr vectors, cmd objects are discarded.
		// The batch was never submitted, so no GPU is reading the pooled chunks — reuse them right away.
		m_CopyBatchUploadResources.clear();
		m_CopyBatchDestResources.clear();
		for ( auto& chunk : m_CopyBatchStagingChunks ) {
			chunk.Offset = 0;
			m_FreeStagingChunks.push_back( std::move( chunk ) );
		}
		m_CopyBatchStagingChunks.clear();
		m_CopyBatchBytes = 0;
		return;
	}

	// Copy-queue order is FIFO, so one wait also covers every later batch.
	if ( m_CopyWaitsForDirect.exchange( false ) ) {
		const UINT64 directValue = m_LastDirectSignal.load();
		if ( directValue ) m_Rhi->GetCopyQueue()->Wait( m_Fence.Get(), directValue );
	}

	Rhi::CommandList* lists[] = { m_CopyBatchList.Get() };
	const UINT64 fenceValue = ++m_CopyFenceValue;
	m_Rhi->GetCopyQueue()->ExecuteCommandListsAndSignal( 1, lists, m_CopyFence.Get(), fenceValue );

	// ONE cross-queue GPU wait for the whole batch: the direct (render) queue won't sample any of
	// these textures until the batch's copies complete. Replaces the old per-texture render stall.
	m_Rhi->GetDirectQueue()->Wait( m_CopyFence.Get(), fenceValue );

	PendingCopyRelease pending;
	pending.FenceValue = fenceValue;
	pending.Bytes = m_CopyBatchBytes;
	m_CopyBytesInFlight += m_CopyBatchBytes;
	pending.UploadResources = std::move( m_CopyBatchUploadResources );
	pending.DestResources = std::move( m_CopyBatchDestResources );
	pending.StagingChunks = std::move( m_CopyBatchStagingChunks );
	pending.CopyAllocator = std::move( m_CopyBatchAllocator );
	pending.CopyCommandList = std::move( m_CopyBatchList );
	m_PendingCopyReleases.push_back( std::move( pending ) );

	m_CopyBatchUploadResources.clear();
	m_CopyBatchDestResources.clear();
	m_CopyBatchStagingChunks.clear();
	m_CopyBatchBytes = 0;

	// A load burst can submit faster than the GPU copies; wait for the oldest batches instead of growing staging.
	ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
	if ( m_CopyBytesInFlight > kCopyBytesInFlightLimit ) {
		static std::atomic<bool> s_logged{ false };
		if ( !s_logged.exchange( true ) )
			Logging::Inf( "D3D12: {} MiB of uploads in flight; throttling the uploader until the GPU catches up.",
				m_CopyBytesInFlight >> 20 );
		while ( m_CopyBytesInFlight > kCopyBytesInFlightLimit && !m_PendingCopyReleases.empty() ) {
			WaitForCopyFence( m_PendingCopyReleases.front().FenceValue );
			ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
		}
	}
}


void D3D12GraphicsEngine::FlushTextureUploads() {
	std::lock_guard<std::mutex> lock( m_CopyQueueMutex );
	FlushTextureUploadsLocked();
}


bool D3D12GraphicsEngine::CreateSrvHeap() {
	Rhi::Device* device = m_Rhi.Get();
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	desc.NumDescriptors = kSrvHeapCapacity;
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if ( FAILED( m_Rhi->CreateDescriptorHeap( &desc, m_SrvHeap.ReleaseAndGetAddressOf() ) ) )
		return false;
	m_SrvDescriptorSize = m_Rhi->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	static_assert( kMaterialFxTableSlot == kSrvHeapCapacity - 1, "the MaterialFx table owns the heap's last slot" );
	static_assert( kSrvHeapCapacity - 1 <= MaterialFx::kDiffuseSlotMask, "packed diffuse indices hold 16-bit slots" );
	static_assert( D3D12HeapCheck::kReportSlot == kSrvHeapCapacity - 3 && D3D12HeapCheck::kLiveSlot == kSrvHeapCapacity - 2
		&& kTextureSizeSlot == kSrvHeapCapacity - kReservedTopSlots && kWorldWaveSourceSlot == kTextureSizeSlot + 1 && kMipFeedbackSlot == kWorldWaveSourceSlot + 1
		&& kMaterialMapsSlot == kMipFeedbackSlot + 1 && kFarFieldVertexSlot == kMaterialMapsSlot + 1
		&& D3D12MipFeedback::kSlot == kMipFeedbackSlot && D3D12HeapCheck::kFirstReservedSlot == kTextureSizeSlot
		&& D3D12HeapCheck::kHeapSize == kSrvHeapCapacity, "heap-check slots sit just below the MaterialFx table" );
	m_SrvHeapCapacity = kSrvHeapCapacity - kReservedTopSlots;
	m_SrvAllocated = 0;
	return CreateMaterialFxTable() && CreateTextureSizeTable();
}


bool D3D12GraphicsEngine::CreateTextureSizeTable() {
	constexpr UINT64 kTableBytes = static_cast<UINT64>( kSrvHeapCapacity ) * sizeof( uint32_t );
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = kTableBytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	D3D12_RESOURCE_DESC uploadDesc = desc;
	uploadDesc.Width = kTableBytes * kBackBufferMax;
	D3D12_RANGE noRead = { 0, 0 };
	void* mapped = nullptr;
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
			m_TextureSizes.ReleaseAndGetAddressOf() ) )
		|| FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_UPLOAD, &uploadDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
			m_TextureSizesUpload.ReleaseAndGetAddressOf() ) )
		|| FAILED( m_TextureSizesUpload->Map( 0, &noRead, &mapped ) ) ) {
		Logging::Err( "D3D12: failed to create the texture-size table." );
		return false;
	}
	m_TextureSizes->SetName( L"TextureSizes" );
	m_TextureSizesUpload->SetName( L"TextureSizesUpload" );
	m_TextureSizesUploadPtr = static_cast<uint32_t*>( mapped );
	m_TextureSizesWritten = false;
	{
		std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
		m_TextureSizeMirror.assign( kSrvHeapCapacity, 0u );
		m_TextureSizeDirtyBegin = 0;
		m_TextureSizeDirtyEnd = kSrvHeapCapacity;   // the first upload writes the whole table
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = kSrvHeapCapacity;
	srv.Buffer.StructureByteStride = sizeof( uint32_t );
	m_Rhi->CreateShaderResourceView( m_TextureSizes.Get(), &srv, GetSrvCpuHandle( kTextureSizeSlot ) );
	return true;
}


void D3D12GraphicsEngine::SetTextureSize( UINT slot, uint32_t width, uint32_t height ) {
	const uint32_t packed = PackSize( width, height );
	std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
	if ( slot >= m_TextureSizeMirror.size() || m_TextureSizeMirror[slot] == packed ) return;
	m_TextureSizeMirror[slot] = packed;
	const bool clean = m_TextureSizeDirtyBegin == m_TextureSizeDirtyEnd;
	m_TextureSizeDirtyBegin = clean ? slot : std::min( m_TextureSizeDirtyBegin, slot );
	m_TextureSizeDirtyEnd = clean ? slot + 1 : std::max( m_TextureSizeDirtyEnd, slot + 1 );
}


void D3D12GraphicsEngine::UploadTextureSizes() {
	const UINT frameBase = m_FrameIndex * kSrvHeapCapacity;
	UINT begin, count;
	{
		std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
		begin = m_TextureSizeDirtyBegin;
		count = m_TextureSizeDirtyEnd - begin;
		if ( count == 0 ) return;
		memcpy( m_TextureSizesUploadPtr + frameBase + begin, m_TextureSizeMirror.data() + begin, count * sizeof( uint32_t ) );
		m_TextureSizeDirtyBegin = m_TextureSizeDirtyEnd = 0;
	}
	constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if ( m_TextureSizesWritten )
		m_CmdList->TransitionBarrier( m_TextureSizes.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST );
	m_CmdList->CopyBufferRegion( m_TextureSizes.Get(), begin * sizeof( uint32_t ), m_TextureSizesUpload.Get(),
		static_cast<UINT64>( frameBase + begin ) * sizeof( uint32_t ), count * sizeof( uint32_t ) );
	m_CmdList->TransitionBarrier( m_TextureSizes.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead );
	m_TextureSizesWritten = true;
}


bool D3D12GraphicsEngine::CreateMaterialFxTable() {
	constexpr UINT kTableBytes = MaterialFx::kMaxSlots * sizeof( MaterialFx::Entry );
	auto bufferDesc = []( UINT64 bytes ) {
		D3D12_RESOURCE_DESC d = {};
		d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		d.Width = bytes;
		d.Height = 1;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		return d;
		};
	const D3D12_RESOURCE_DESC tableDesc = bufferDesc( kTableBytes );
	const D3D12_RESOURCE_DESC uploadDesc = bufferDesc( static_cast<UINT64>( kTableBytes ) * kBackBufferMax );
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &tableDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
			m_MaterialFxTable.ReleaseAndGetAddressOf() ) )
		|| FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_UPLOAD, &uploadDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
			m_MaterialFxUpload.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Err( "D3D12: failed to create the MaterialFx table." );
		return false;
	}
	m_MaterialFxTable->SetName( L"MaterialFxTable" );
	m_MaterialFxUpload->SetName( L"MaterialFxUpload" );
	D3D12_RANGE noRead = { 0, 0 };
	void* mapped = nullptr;
	if ( FAILED( m_MaterialFxUpload->Map( 0, &noRead, &mapped ) ) ) return false;
	m_MaterialFxUploadPtr = static_cast<uint8_t*>( mapped );
	m_MaterialFxTableWritten = false;
	// A structured-buffer SRV, not a CBV: Vulkan puts uniform buffers in the bindless heap only on some devices.
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = MaterialFx::kMaxSlots;
	srv.Buffer.StructureByteStride = sizeof( MaterialFx::Entry );
	m_Rhi->CreateShaderResourceView( m_MaterialFxTable.Get(), &srv, GetSrvCpuHandle( kMaterialFxTableSlot ) );

	// The world VS reads kFarFieldVertexSlot unconditionally: a one-element placeholder until a bake lands
	const D3D12_RESOURCE_DESC farDesc = bufferDesc( sizeof( uint32_t ) );
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &farDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
			m_FarFieldVertexBuffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Err( "D3D12: failed to create the far-field placeholder buffer." );
		return false;
	}
	m_FarFieldVertexBuffer->SetName( L"FarFieldVertexIrradiance" );
	D3D12_SHADER_RESOURCE_VIEW_DESC farSrv = {};
	farSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	farSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	farSrv.Buffer.NumElements = 1;
	farSrv.Buffer.StructureByteStride = sizeof( uint32_t );
	m_Rhi->CreateShaderResourceView( m_FarFieldVertexBuffer.Get(), &farSrv, GetSrvCpuHandle( kFarFieldVertexSlot ) );

	// The world shaders read kWorldWaveSourceSlot for wave-border materials only; a one-element placeholder (never read,
	// like the far field's) until a world needs it
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &farDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
			m_WorldWaveSourceBuffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Err( "D3D12: failed to create the wave-source placeholder buffer." );
		return false;
	}
	m_WorldWaveSourceBuffer->SetName( L"WorldWaveSources" );
	m_Rhi->CreateShaderResourceView( m_WorldWaveSourceBuffer.Get(), &farSrv, GetSrvCpuHandle( kWorldWaveSourceSlot ) );
	m_WorldWaveSourceVersion = UINT32_MAX;   // UpdateWorldWaveSources uploads whatever the loaded world has

	// Material maps: all "none"; the first world frame uploads the table (UpdateMaterialMaps) before any pass reads it
	{
		std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
		m_MaterialMaps.assign( static_cast<size_t>( kSrvHeapCapacity ) * 2, 0u );
		for ( size_t i = 0; i < m_MaterialMaps.size(); i += 2 ) m_MaterialMaps[i] = kMaterialMapsNone;
		m_MaterialMapsDirty = true;
	}
	return true;
}


void D3D12GraphicsEngine::UploadMaterialFxTable() {
	static MaterialFx::Entry table[MaterialFx::kMaxSlots];   // main thread only
	uint32_t count = 0;
	const UINT envCube = m_ReflectionCubeSrvSlot != UINT_MAX ? m_ReflectionCubeSrvSlot : 0xFFFFFFFFu;
	// Every registered material's detail and layer textures, visible or not: streamed ones load after everything drawn.
	const TextureLoadPriority::Scope lowest( TextureLoadPriority::kLowestKey );
	const bool changed = MaterialFx::FillTable( table, count, envCube, [this]( zCTexture* tex ) {
		return ResolveMaterialFxTexture( tex );
		} );
	// Unchanged entries skip the copy and its barriers; the GPU table still holds them.
	if ( !changed && m_MaterialFxTableWritten ) return;

	const UINT bytes = count * static_cast<UINT>( sizeof( MaterialFx::Entry ) );
	const UINT offset = m_FrameIndex * MaterialFx::kMaxSlots * static_cast<UINT>( sizeof( MaterialFx::Entry ) );
	memcpy( m_MaterialFxUploadPtr + offset, table, bytes );
	constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if ( m_MaterialFxTableWritten )
		m_CmdList->TransitionBarrier( m_MaterialFxTable.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST );
	m_CmdList->CopyBufferRegion( m_MaterialFxTable.Get(), 0, m_MaterialFxUpload.Get(), offset, bytes );
	m_CmdList->TransitionBarrier( m_MaterialFxTable.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead );
	m_MaterialFxTableWritten = true;
}


UINT D3D12GraphicsEngine::AllocateSrvSlot() {
	std::lock_guard<std::mutex> lock( m_SrvHeapMutex );

	// Try to reuse a freed slot first
	if ( !m_FreeSrvSlots.empty() ) {
		UINT slot = m_FreeSrvSlots.back();
		m_FreeSrvSlots.pop_back();
		if ( m_HeapCheck ) m_HeapCheck->SetLive( slot, true );
		return slot;
	}

	// Fall back to bump allocation
	if ( m_SrvAllocated >= m_SrvHeapCapacity ) {
		Logging::Wrn( "D3D12: SRV heap exhausted ({} descriptors).", m_SrvHeapCapacity );
		return UINT_MAX;
	}
	if ( m_HeapCheck ) m_HeapCheck->SetLive( m_SrvAllocated, true );
	return m_SrvAllocated++;
}


UINT D3D12GraphicsEngine::AllocateSrvRange( UINT count ) {
	std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
	if ( count == 0 || m_SrvAllocated + count > m_SrvHeapCapacity ) {
		Logging::Wrn( "D3D12: SRV heap has no room for {} adjacent descriptors.", count );
		return UINT_MAX;
	}
	const UINT base = m_SrvAllocated;
	m_SrvAllocated += count;
	if ( m_HeapCheck ) m_HeapCheck->SetLiveRange( base, count );
	return base;
}


void D3D12GraphicsEngine::FreeSrvSlot( UINT slot ) {
	if ( slot == UINT_MAX
		|| slot == m_WhiteTexture->GetSrvSlot()
		|| slot == m_BlackTexture->GetSrvSlot()
		) {
		return;
	}
	// Every default-ORM step is permanent, not just the one currently selected — the player can move the
	// roughness slider back at any time, and a freed slot would already have been handed to a game texture.
	for ( const auto& orm : m_DefaultOrmTextures ) {
		if ( orm && slot == orm->GetSrvSlot() ) return;
	}

	Rhi::Device* device = m_Rhi.Get();

	std::lock_guard<std::mutex> lock( m_SrvHeapMutex );

	// Nullify the descriptor to prevent pointing to dead memory
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle = GetSrvCpuHandleLocked( slot );

	D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc = {};
	nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	nullDesc.Texture2D.MipLevels = 1;

	// Bind white texture to free slot.

	// Writing a null resource view to this descriptor slot safely clears it
	device->CreateShaderResourceView( m_WhiteTexture->GetResource(), &nullDesc, cpuHandle );

	m_FreeSrvSlots.push_back( slot );
	// A recycled diffuse slot must not inherit the old texture's height map (the mirror is guarded by this lock)
	if ( static_cast<size_t>( slot ) * 2 + 1 < m_MaterialMaps.size() && m_MaterialMaps[slot * 2] != kMaterialMapsNone ) {
		m_MaterialMaps[slot * 2] = kMaterialMapsNone;
		m_MaterialMaps[slot * 2 + 1] = 0;
		m_MaterialMapsDirty = true;
	}
	if ( m_HeapCheck ) m_HeapCheck->SetLive( slot, false );
	if ( m_GpuScene ) m_GpuScene->OnSrvSlotFreed( slot );
	if ( m_GpuWorld ) m_GpuWorld->OnSrvSlotFreed( slot );
}


D3D12_CPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::GetSrvCpuHandleLocked( UINT slot ) const {
	// Caller holds m_SrvHeapMutex.
	if ( std::ranges::contains( m_FreeSrvSlots, slot ) ) {
		// Ensure invalid slots provide some texture instead of breaking
		return GetSrvCpuHandleLocked( m_BlackTexture->GetSrvSlot() );
	}

	D3D12_CPU_DESCRIPTOR_HANDLE h = m_SrvHeap->GetCPUDescriptorHandleForHeapStart();
	h.ptr += static_cast<SIZE_T>(slot) * m_SrvDescriptorSize;
	return h;
}


D3D12_GPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::GetSrvGpuHandleLocked( UINT slot ) const {
	// Caller holds m_SrvHeapMutex.
	if ( std::ranges::contains( m_FreeSrvSlots, slot ) ) {
		// Ensure invalid slots provide some texture instead of breaking
		return GetSrvGpuHandleLocked( m_BlackTexture->GetSrvSlot() );
	}

	D3D12_GPU_DESCRIPTOR_HANDLE h = m_SrvHeap->GetGPUDescriptorHandleForHeapStart();
	h.ptr += static_cast<UINT64>(slot) * m_SrvDescriptorSize;
	return h;
}


D3D12_CPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::GetSrvCpuHandle( UINT slot ) const {
	std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
	return GetSrvCpuHandleLocked( slot );
}


D3D12_GPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::GetSrvGpuHandle( UINT slot ) const {
	std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
	return GetSrvGpuHandleLocked( slot );
}


bool D3D12GraphicsEngine::CreateShadowConstantBuffer() {
    // The per-frame-in-flight shadow CB every lit pass binds (b3 on the world/VOB root sig). Small and written
    // once per frame, so a persistently-mapped UPLOAD buffer per frame context — no ring offset needed.
    //
    // kShadowCbSize: several owners write DISJOINT byte ranges of the same buffer, so none clobbers another.
    // [0, kWetnessCbOffset)  D3D12ShadowMap::Prepare       — cascade view-projs + sun dir/color/strength + texels
    // [kWetnessCbOffset, ..) UploadWetnessConstants        — scene wetness (needs the rain-shadow camera first)
    // [kAoReprojCbOffset,..) UNUSED HOLE                   — was the AO-mask reprojection block; see the header
    // [kSkyIblCbOffset,  ..) UploadSkyIblConstants         — sky-IBL cube indices + intensity
    // [kWetSkyCbOffset,  ..) UploadWetnessConstants        — wet-sky tint + moon direction
    // [kRtSunCbOffset,  512) UploadRtSunConstants          — the transparents' inline sun ray
    // [kFarFieldCbOffset, ..) UpdateFarField               — the static-light far-field crossfade
    // [kWorldTessCbOffset,..) UploadWorldTessConstants     — world tessellation camera/factor block (b11)
    // Each writer static_asserts its own block size against these offsets; keep them in sync with the HLSL
    // ShadowCB declaration.
    D3D12MA::ALLOCATION_DESC uploadAlloc = {};
    uploadAlloc.HeapType = DefaultUploadHeapType;

    D3D12_RESOURCE_DESC cbDesc = {};
    cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbDesc.Width = kShadowCbSize;
    cbDesc.Height = 1;
    cbDesc.DepthOrArraySize = 1;
    cbDesc.MipLevels = 1;
    cbDesc.Format = DXGI_FORMAT_UNKNOWN;
    cbDesc.SampleDesc.Count = 1;
    cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( FAILED( CreateGpuReadRing( cbDesc, m_ShadowCB[i], GpuRing::Constants ) ) )
            return false;
        m_ShadowCB[i]->SetName( L"ShadowSamplingCB" );
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        if ( FAILED( m_ShadowCB[i]->Map( 0, &noRead, &mapped ) ) ) return false;
        m_ShadowCBMapped[i] = static_cast<uint8_t*>( mapped );
        memset( mapped, 0, kShadowCbSize );   // blocks a frame skips must read as off, not as stale heap indices
        m_ShadowCBGpu[i] = m_ShadowCB[i]->GetGPUVirtualAddress();
    }
    return true;
}


bool D3D12GraphicsEngine::CreateWhiteTexture() {
	CreateTexture( m_WhiteTexture );
	const uint32_t white = 0xFFFFFFFFu;
	if ( XR_SUCCESS != m_WhiteTexture->Init( INT2( 1, 1 ), GfxTexture::ETextureFormat::TF_R8G8B8A8, 1, &white, "WhiteFallbackTexture" ) ) {
		return false;
	}

	CreateTexture( m_BlackTexture );
	const uint32_t black = 0xFF000000;
	if ( XR_SUCCESS != m_BlackTexture->Init( INT2( 1, 1 ), GfxTexture::ETextureFormat::TF_R8G8B8A8, 1, &black, "BlackFallbackTexture" ) ) {
		return false;
	}

	// One default-ORM texture per selectable roughness step. R = AO (1), G = roughness, B = metallic (0),
	// laid out as a full ORM so EncodeOrmSlot's format 0 reads it correctly. Nine 1x1 textures cost nine
	// SRV slots and 36 bytes of VRAM, which is why this is a table rather than one texture we rewrite:
	// the slot then never moves, so nothing that baked it into a frame's draw commands can go stale.
	for ( int i = 0; i < DefaultRoughness::kNumSteps; ++i ) {
		CreateTexture( m_DefaultOrmTextures[i] );
		const float roughness = DefaultRoughness::ForStep( i );
		const uint32_t g = static_cast<uint32_t>( roughness * 255.0f + 0.5f ) & 0xFFu;
		const uint32_t orm = 0xFF000000u | ( g << 8 ) | 0xFFu;   // ABGR in memory: R=255 G=rough B=0 A=255
		char name[64];
		snprintf( name, sizeof( name ), "DefaultOrmTexture(1,%.2f,0)", roughness );
		if ( XR_SUCCESS != m_DefaultOrmTextures[i]->Init( INT2( 1, 1 ), GfxTexture::ETextureFormat::TF_R8G8B8A8, 1, &orm, name ) ) {
			return false;
		}
	}
	RefreshDefaultOrmSlot();

	return true;
}


void D3D12GraphicsEngine::RefreshDefaultOrmSlot() {
	const int step = DefaultRoughness::StepFor( Engine::GAPI->GetRendererState().RendererSettings.DefaultMaterialRoughness );
	if ( m_DefaultOrmTextures[step] ) {
		m_DefaultOrmSrvSlot = m_DefaultOrmTextures[step]->GetSrvSlot();
	}
}


bool D3D12GraphicsEngine::LoadDistortionTexture() {
	// Same file D3D11GraphicsEngine::DistortionTexture loads (D3D11GraphicsEngine.cpp:819). Used by
	// BuildWorldDrawCommands as a wet-ground normalmap stand-in for materials that have none while it's
	// raining — non-fatal: that fallback just stays unavailable (dry-normal-less look) if this fails.
	m_DistortionTexture = std::make_unique<D3D12Texture>();
	const std::string path = Engine::GAPI->GetStartDirectory() + "\\system\\GD3D11\\textures\\distortion2.dds";
	if ( m_DistortionTexture->Init( path ) != XR_SUCCESS || !m_DistortionTexture->HasSRV() ) {
		Logging::Wrn( "D3D12: rain-distortion texture not found/loadable ({}) — wet-ground fallback for non-normalmapped materials disabled.", path );
		m_DistortionTexture.reset();
		return false;
	}
	return true;
}


bool D3D12GraphicsEngine::CreateDepthBuffer( INT2 size ) {
	if ( size.x <= 0 || size.y <= 0 ) return false;
	Rhi::Device* device = m_Rhi.Get();

	// DSV heap — created once, reused across resizes. Slot 0 = this scene depth buffer; slot 1 = the
	// native-resolution preview depth (see GetPreviewDsv), only populated while the render scale is != 100%;
	// slot 2 = the read-only view of the scene depth (see SceneDsv); slot 3 = the MSAA depth (D3D12Msaa.cpp).
	if ( !m_DsvHeap ) {
		D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {};
		dsvHeapDesc.NumDescriptors = 4;
		dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
		dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		if ( FAILED( m_Rhi->CreateDescriptorHeap( &dsvHeapDesc, m_DsvHeap.ReleaseAndGetAddressOf() ) ) )
			return false;
		m_DsvDescriptorSize = m_Rhi->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_DSV );
	}

	D3D12MA::ALLOCATION_DESC allocDesc = {};
	allocDesc.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC dd = {};
	dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	dd.Width = static_cast<UINT64>(size.x);
	dd.Height = static_cast<UINT>(size.y);
	dd.DepthOrArraySize = 1;
	dd.MipLevels = 1;
	dd.Format = DXGI_FORMAT_R32_TYPELESS;   // typeless so the same texels serve a D32_FLOAT DSV and an R32_FLOAT SRV
	dd.SampleDesc.Count = 1;
	dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

	// Reversed-Z: the world clears depth to 0.0, so make that the optimized clear value.
	D3D12_CLEAR_VALUE clear = {};
	clear.Format = DXGI_FORMAT_D32_FLOAT;
	clear.DepthStencil.Depth = 0.0f;

	// Born in DEPTH_WRITE; m_DepthState tracks it from here (see TransitionSceneDepth).
	if ( FAILED( m_Rhi->CreateResource( allocDesc.HeapType, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, m_DepthBuffer.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
		Logging::Err( "D3D12: failed to create the depth buffer ({}x{}).", size.x, size.y );
		return false;
	}
	m_DepthBuffer->SetName( L"DepthBuffer(D32)" );
	m_DepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
	m_DepthReadState = m_Api == Rhi::Backend::Vulkan ? kDepthReadState : kDepthReadState | D3D12_RESOURCE_STATE_COPY_SOURCE;

	D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
	dsv.Format = DXGI_FORMAT_D32_FLOAT;   // typeless resource viewed as depth here
	dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	device->CreateDepthStencilView( m_DepthBuffer.Get(), &dsv, m_DsvHeap->GetCPUDescriptorHandleForHeapStart() );
	D3D12_CPU_DESCRIPTOR_HANDLE readOnlyDsv = m_DsvHeap->GetCPUDescriptorHandleForHeapStart();
	readOnlyDsv.ptr += 2 * m_DsvDescriptorSize;
	dsv.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
	device->CreateDepthStencilView( m_DepthBuffer.Get(), &dsv, readOnlyDsv );
	m_CmdList.InvalidateRenderTargets();   // descriptor rewritten in place — see D3D12StateCache.h

	// R32_FLOAT SRV of the same texels for the light cull's per-tile far-Z read. Slot allocated once; the view is
	// (re)created every call so it always points at the current (post-resize) resource.
	if ( m_DepthSrvSlot == UINT_MAX ) {
		m_DepthSrvSlot = AllocateSrvSlot();
		if ( m_DepthSrvSlot == UINT_MAX ) return false;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC dsrv = {};
	dsrv.Format = DXGI_FORMAT_R32_FLOAT;   // typeless resource viewed as a single float channel
	dsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	dsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	dsrv.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView( m_DepthBuffer.Get(), &dsrv, GetSrvCpuHandle( m_DepthSrvSlot ) );

	// Forward+ tile grid storage is resolution-dependent too — (re)build it here so it always tracks the
	// depth buffer's size (called from both init and the resize path). GPU is idle at both call sites.
	if ( !CreateLightCullBuffers( size ) ) return false;

	// Drop the preview depth (it only exists to cover a size mismatch); the next DrawVobSingle rebuilds it
	// if still needed. Every caller has idled the GPU.
	m_PreviewDepthBuffer.Reset();
	m_PreviewDepthSize = {};
	m_PreviewDepthFailed = false;
	return true;
}


/** See m_PreviewDepthBuffer. At 100% render scale this is just the scene DSV; otherwise it lazily builds a
    backbuffer-sized depth buffer into DSV heap slot 1 so the preview's RTV and DSV dimensions agree.
    Lazy mid-frame creation is safe for the same reason as the underwater/DoF ones: nothing is destroyed. */
D3D12_CPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::GetPreviewDsv() {
	const D3D12_CPU_DESCRIPTOR_HANDLE none = {};
	if ( !m_DsvHeap ) return none;

	if ( m_Resolution.x == m_BackbufferResolution.x && m_Resolution.y == m_BackbufferResolution.y ) {
		if ( !m_DepthBuffer ) return none;
		return m_DsvHeap->GetCPUDescriptorHandleForHeapStart();
	}

	D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_DsvHeap->GetCPUDescriptorHandleForHeapStart();
	dsv.ptr += m_DsvDescriptorSize;

	if ( m_PreviewDepthBuffer
		&& m_PreviewDepthSize.x == m_BackbufferResolution.x && m_PreviewDepthSize.y == m_BackbufferResolution.y )
		return dsv;
	if ( m_PreviewDepthFailed ) return none;
	if ( m_BackbufferResolution.x <= 0 || m_BackbufferResolution.y <= 0 ) return none;

	D3D12MA::ALLOCATION_DESC allocDesc = {};
	allocDesc.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC dd = {};
	dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	dd.Width = static_cast<UINT64>( m_BackbufferResolution.x );
	dd.Height = static_cast<UINT>( m_BackbufferResolution.y );
	dd.DepthOrArraySize = 1;
	dd.MipLevels = 1;
	dd.Format = DXGI_FORMAT_D32_FLOAT;   // depth-only: nothing ever samples this one
	dd.SampleDesc.Count = 1;
	dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;

	D3D12_CLEAR_VALUE clear = {};
	clear.Format = DXGI_FORMAT_D32_FLOAT;
	clear.DepthStencil.Depth = 0.0f;   // reversed-Z far, same as the scene depth

	if ( FAILED( m_Rhi->CreateResource( allocDesc.HeapType, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, m_PreviewDepthBuffer.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
		Logging::Wrn( "D3D12: failed to create the inventory-preview depth buffer ({}x{}) — item previews will not render.",
			m_BackbufferResolution.x, m_BackbufferResolution.y );
		m_PreviewDepthBuffer.Reset();
		m_PreviewDepthFailed = true;
		return none;
	}
	m_PreviewDepthBuffer->SetName( L"PreviewDepthBuffer(D32)" );

	D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
	dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
	dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	m_Rhi->CreateDepthStencilView( m_PreviewDepthBuffer.Get(), &dsvDesc, dsv );
	m_CmdList.InvalidateRenderTargets();   // descriptor written in place — see D3D12StateCache.h
	m_PreviewDepthSize = m_BackbufferResolution;
	return dsv;
}


bool D3D12GraphicsEngine::CreateSceneColorTarget( INT2 size ) {
	// HDR scene-color render target (Phase 3): the 3D world/VOB/skeletal/water/decal/particle passes render into
	// this R16F target so lighting can exceed 1.0 (bright sun + stacked additive point lights keep their detail
	// instead of clipping to white). ResolveSceneToBackBuffer then tonemaps it into the swapchain. Resolution-
	// sized → (re)created here on init and every resize (RTV heap + SRV slot persist; only the resource + views
	// are rebuilt). DEFAULT-heap GPU memory (64bpp, or 32 when CompressBackBuffer picked R11G11B10 at init),
	// so it barely touches the 32-bit CPU address space.
	m_WorldImageReady = false;
	m_LastWorldImageKept = false;
	if ( size.x <= 0 || size.y <= 0 ) return false;
	Rhi::Device* device = m_Rhi.Get();
	if ( !device || !m_RtvHeap ) return false;

	D3D12MA::ALLOCATION_DESC allocDesc = {};
	allocDesc.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC dd = {};
	dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	dd.Width = static_cast<UINT64>(size.x);
	dd.Height = static_cast<UINT>(size.y);
	dd.DepthOrArraySize = 1;
	dd.MipLevels = 1;
	dd.Format = kSceneColorFormat;
	dd.SampleDesc.Count = 1;
	dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	// Born in RENDER_TARGET (the world pass renders straight into it; ResolveSceneToBackBuffer flips it to
	// PIXEL_SHADER_RESOURCE and back next frame). GPU is idle at every call site (init / post-WaitForGpuIdle resize).
	if ( FAILED( m_Rhi->CreateResource( allocDesc.HeapType, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, m_SceneColor.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
		Logging::Err( "D3D12: failed to create the HDR scene-color target ({}x{}).", size.x, size.y );
		return false;
	}
	m_SceneColor->SetName( kSceneColorFormat == DXGI_FORMAT_R11G11B10_FLOAT
		? L"SceneColorHDR(R11G11B10)" : L"SceneColorHDR(R16F)" );
	m_SceneColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;

	// RTV in the extra heap slot (index kBackBufferMax, past the swapchain RTVs - the heap always reserves
	// the max slot count regardless of the actually configured kBackBufferCount, so this offset never moves).
	m_SceneColorRtv = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
	m_SceneColorRtv.ptr += static_cast<SIZE_T>(kBackBufferMax) * m_RtvDescriptorSize;
	device->CreateRenderTargetView( m_SceneColor.Get(), nullptr, m_SceneColorRtv );
	m_CmdList.InvalidateRenderTargets();

	// SRV for the tonemap resolve (slot allocated once; view re-created each call to point at the current resource).
	if ( m_SceneColorSrvSlot == UINT_MAX ) {
		m_SceneColorSrvSlot = AllocateSrvSlot();
		if ( m_SceneColorSrvSlot == UINT_MAX ) return false;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = kSceneColorFormat;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView( m_SceneColor.Get(), &srv, GetSrvCpuHandle( m_SceneColorSrvSlot ) );
	return true;
}



void D3D12GraphicsEngine::BindSceneColorTarget() {
	// Make the HDR scene-color target the world pass's render target (+ keep the shared depth buffer), moving it
	// back to RENDER_TARGET from wherever the last reader left it (last frame's resolve: PIXEL_SHADER_RESOURCE).
	if ( !m_SceneColor || !m_CmdList ) return;
	if ( m_MsaaPhase ) {
		m_CmdList->OMSetRenderTargets( 1, &m_MsaaRtv, FALSE, &m_MsaaDsv );
		m_ColorTargetIsHDR = true;
		return;
	}
	TransitionSceneColor( m_CmdList, D3D12_RESOURCE_STATE_RENDER_TARGET );
	// A narrower read state (a copy source, FSR3's exact compute read) can't back a DSV; widen it.
	if ( m_DepthState != D3D12_RESOURCE_STATE_DEPTH_WRITE ) TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_DEPTH_READ );
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv = SceneDsv();
	m_CmdList->OMSetRenderTargets( 1, &m_SceneColorRtv, FALSE, dsv.ptr ? &dsv : nullptr );
	m_ColorTargetIsHDR = true;
}

bool D3D12GraphicsEngine::SceneDepthTransition( D3D12_RESOURCE_STATES access, Rhi::ResourceTransition& out, bool exact ) {
	if ( !m_DepthBuffer ) return false;
	D3D12_RESOURCE_STATES target = access;
	if ( access != D3D12_RESOURCE_STATE_DEPTH_WRITE && !exact ) {
		if ( m_DepthState != D3D12_RESOURCE_STATE_DEPTH_WRITE && ( m_DepthState & access ) == access ) return false;
		if ( ( m_DepthReadState & access ) == access ) target = m_DepthReadState;
	}
	if ( target == m_DepthState ) return false;
	out = { m_DepthBuffer.Get(), m_DepthState, target };
	m_DepthState = target;
	return true;
}

void D3D12GraphicsEngine::TransitionSceneDepth( D3D12CmdList& cmdList, D3D12_RESOURCE_STATES access, bool exact ) {
	Rhi::ResourceTransition t;
	if ( SceneDepthTransition( access, t, exact ) ) cmdList->TransitionBarrier( t.Resource, t.Before, t.After );
}

bool D3D12GraphicsEngine::SceneColorTransition( D3D12_RESOURCE_STATES state, Rhi::ResourceTransition& out,
	D3D12_BARRIER_SYNC syncAfter ) {
	if ( !m_SceneColor || state == m_SceneColorState ) return false;
	out = { m_SceneColor.Get(), m_SceneColorState, state };
	out.SyncAfter = syncAfter;
	m_SceneColorState = state;
	return true;
}

void D3D12GraphicsEngine::TransitionSceneColor( D3D12CmdList& cmdList, D3D12_RESOURCE_STATES state, D3D12_BARRIER_SYNC syncAfter ) {
	Rhi::ResourceTransition t;
	if ( SceneColorTransition( state, t, syncAfter ) ) cmdList->TransitionBarriers( &t, 1 );
}

bool D3D12GraphicsEngine::FinalSceneTransition( D3D12_RESOURCE_STATES state, Rhi::ResourceTransition& out,
	D3D12_BARRIER_SYNC syncAfter ) {
	if ( !m_TaaResult ) return SceneColorTransition( state, out, syncAfter );
	if ( state == m_TaaResultState ) return false;
	out = { m_TaaResult, m_TaaResultState, state };
	out.SyncAfter = syncAfter;
	m_TaaResultState = state;
	return true;
}

void D3D12GraphicsEngine::TransitionFinalScene( D3D12CmdList& cmdList, D3D12_RESOURCE_STATES state, D3D12_BARRIER_SYNC syncAfter ) {
	Rhi::ResourceTransition t;
	if ( FinalSceneTransition( state, t, syncAfter ) ) cmdList->TransitionBarriers( &t, 1 );
}

uint32_t D3D12GraphicsEngine::ImportSceneColor( D3D12RenderGraph& graph ) {
	return graph.ImportResource( L"SceneColor", m_SceneColor.Get(), &m_SceneColorState );
}

uint32_t D3D12GraphicsEngine::ImportSceneDepth( D3D12RenderGraph& graph ) {
	return graph.ImportResource( L"SceneDepth", m_DepthBuffer.Get(), &m_DepthState, m_DepthReadState );
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::SceneDsv() const {
	D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
	if ( !m_DepthBuffer || !m_DsvHeap ) return dsv;
	dsv = m_DsvHeap->GetCPUDescriptorHandleForHeapStart();
	if ( m_DepthState & D3D12_RESOURCE_STATE_DEPTH_READ ) dsv.ptr += 2 * m_DsvDescriptorSize;
	else if ( m_DepthState != D3D12_RESOURCE_STATE_DEPTH_WRITE ) dsv.ptr = 0;   // no depth-test state
	return dsv;
}


/** Peak luminance the HDR highlight roll-off targets, in nits. Monitor-reported metadata is frequently wrong
	(a 400-nit edge-lit panel claiming 1499, or reporting nothing at all), so the user override wins whenever
	HDR_AutoMaxBrightness is off, and the auto path falls back to a conservative 1000 when DXGI reports nothing. */
float D3D12GraphicsEngine::GetHdrMaxBrightnessNits() const {
	const auto& s = Engine::GAPI->GetRendererState().RendererSettings;
	float nits = s.HDR_AutoMaxBrightness ? m_HdrMonitorMaxNits : s.HDR_MaxBrightness;
	if ( !( nits > 0.0f ) ) nits = 1000.0f;
	return std::clamp( nits, 100.0f, 10000.0f );
}

/** Nit level that 1.0 in the display buffer maps to — the brightness of the HUD/menus and of diffuse-white
	surfaces. Clamped below the peak so there is always at least a little highlight headroom left; a paper white
	at or above the ceiling would leave the roll-off nothing to work with and read as a flat, clipped image. */
float D3D12GraphicsEngine::GetHdrPaperWhiteNits() const {
	const float paperWhite = std::clamp( Engine::GAPI->GetRendererState().RendererSettings.HDR_PaperWhite, 50.0f, 1000.0f );
	return std::min( paperWhite, GetHdrMaxBrightnessNits() / 1.25f );
}


Rhi::Resource* D3D12GraphicsEngine::RealDisplayTarget() const {
	if ( m_DrawToCorrectionInput ) return m_CorrectionInput.Get();
	return m_HdrDisplay ? m_HdrDisplay.Get() : m_BackBuffers[m_BackBufferIndex].Get();
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::RealDisplayRtv() const {
	if ( m_DrawToCorrectionInput ) return m_CorrectionInputRtv;
	if ( m_HdrDisplay ) return m_HdrDisplayRtv;
	return BackBufferRtv( m_BackBufferIndex );
}

// Mid-chain the finished image lives in one of the LDR scratches, so "the display target" resolves to that.
// Outside the chain m_DisplaySlot is -1 and this is the plain accessor.
Rhi::Resource* D3D12GraphicsEngine::GetDisplayTarget() const {
	if ( m_DisplaySlot >= 0 && m_LdrScratch[m_DisplaySlot] ) return m_LdrScratch[m_DisplaySlot].Get();
	return RealDisplayTarget();
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12GraphicsEngine::GetDisplayRtv() const {
	if ( m_DisplaySlot >= 0 && m_LdrScratch[m_DisplaySlot] ) return m_LdrScratchRtv[m_DisplaySlot];
	return RealDisplayRtv();
}

/** Counts the display-chain passes for this frame; zero means the tonemap resolve renders straight into the
	real display target. Runs at EXECUTE time, so m_FsrRanThisFrame is already final. */
void D3D12GraphicsEngine::PlanDisplayChain() {
	m_DisplaySlot = -1;
	m_DisplayChainRemaining = 0;
	m_DisplayChainSrc = -1;
	if ( !m_LdrCopyReady ) return;

	int passes = 0;
	if ( WillRunSMAA() && !m_Fsr1LateFrame ) ++passes;   // late FSR 1 already ran SMAA at render res
	if ( WillRunSharpen() ) ++passes;
	if ( WillRunUnderwaterFX() ) ++passes;
	if ( passes == 0 ) return;
	// Two passes ping-pong; without the second scratch BeginDisplayChainStep makes them skip.
	if ( passes > 1 && !m_LdrScratch[1] && !CreateLdrScratch( 1 ) ) return;

	// Nothing lives in the scratches yet this frame, so this is the safe spot to initialize fresh ones.
	if ( m_LdrScratchNeedsDiscard ) {
		for ( const auto& scratch : m_LdrScratch ) if ( scratch ) m_CmdList->DiscardResource( scratch.Get() );
		m_LdrScratchNeedsDiscard = false;
	}

	m_DisplayChainRemaining = passes;
	m_DisplaySlot = 0;
}

/** Opens one chain step: transitions the current image to shader-read and hands back the target to render
	into - the other scratch, or the real display target when this is the last step. */
D3D12GraphicsEngine::DisplayChainStep D3D12GraphicsEngine::BeginDisplayChainStep( D3D12CmdList& cmdList ) {
	DisplayChainStep step;
	if ( m_DisplaySlot < 0 || !m_LdrCopyReady ) return step;   // not in a chain — caller skips its work

	const int src = m_DisplaySlot;
	const int dst = ( m_DisplayChainRemaining <= 1 ) ? -1 : ( 1 - src );

	step.SrcSrvSlot = m_LdrScratchSrvSlot[src];
	step.Dst = ( dst < 0 ) ? RealDisplayTarget() : m_LdrScratch[dst].Get();
	step.DstRtv = ( dst < 0 ) ? RealDisplayRtv() : m_LdrScratchRtv[dst];

	cmdList.TransitionBarrier( m_LdrScratch[src].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kDisplayChainReadState );
	m_DisplayChainSrc = src;
	m_DisplaySlot = dst;
	--m_DisplayChainRemaining;
	return step;
}

/** Closes the step opened above: the source scratch goes back to its RENDER_TARGET resting state so it can be
	the next step's destination. Safe to call when no step is open. */
void D3D12GraphicsEngine::EndDisplayChainStep( D3D12CmdList& cmdList ) {
	if ( m_DisplayChainSrc < 0 ) return;
	cmdList.TransitionBarrier( m_LdrScratch[m_DisplayChainSrc].Get(), kDisplayChainReadState, D3D12_RESOURCE_STATE_RENDER_TARGET );
	m_DisplayChainSrc = -1;
}

/** Closes the chain. A no-op unless a pass PlanDisplayChain counted did not run, which would strand the frame
	in a scratch the 2D UI, ImGui and the gamma pass know nothing about. */
void D3D12GraphicsEngine::FinishDisplayChain( D3D12CmdList& cmdList ) {
	m_DisplayChainRemaining = 0;
	EndDisplayChainStep( cmdList );
	if ( m_DisplaySlot < 0 ) return;

	Rhi::Resource* src = m_LdrScratch[m_DisplaySlot].Get();
	Rhi::Resource* dst = RealDisplayTarget();
	m_DisplaySlot = -1;
	if ( !src || !dst ) return;
	Logging::Wrn( "D3D12: a display-chain pass did not run after being counted; copying the frame back." );
	cmdList.TransitionBarriers( {
		{ src, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE },
		{ dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST },
		} );
	cmdList.CopyResource( dst, src );
	cmdList.TransitionBarriers( {
		{ src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET },
		{ dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET },
		} );
}


void D3D12GraphicsEngine::ResolveSceneToBackBuffer() {
	// Tonemap the finished HDR scene onto the display target, then leave it bound so the 2D UI (drawn after
	// OnStartWorldRendering) composites on top. If HDR is unavailable, no-op (nothing to show).
	if ( !m_SceneColor || !m_Pipelines.Tonemap.PSO || !m_Pipelines.Tonemap.RootSig || !m_CmdList ) return;
	DX_ZONE( m_CmdList.Get(), "Tonemap resolve (HDR->display)" );

	TransitionFinalScene( m_CmdList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );

	// Decides whether this lands in the real display target or opens the display chain in scratch 0.
	PlanDisplayChain();

	D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();
	m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, nullptr );   // no depth for the fullscreen resolve
	m_ColorTargetIsHDR = false;

	// NATIVE viewport over the render-res scene texture: the fullscreen triangle's uv spans [0,1] of
	// m_SceneColor and s0 is a bilinear clamp sampler, so this draw IS the render-scale up/downscale.
	// When an FSR upscaler ran it already produced a display-res image (GetTonemapSourceSrvSlot); this is 1:1.
	const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_BackbufferResolution.x), static_cast<float>(m_BackbufferResolution.y), 0.0f, 1.0f };
	const D3D12_RECT     sc = { 0, 0, m_BackbufferResolution.x, m_BackbufferResolution.y };
	m_CmdList->RSSetViewports( 1, &vp );
	m_CmdList->RSSetScissorRects( 1, &sc );
	m_CmdList->SetPipelineState( m_Pipelines.Tonemap.PSO.Get() );
	m_CmdList->SetGraphicsRootSignature( m_Pipelines.Tonemap.RootSig.Get() );
	m_CmdList->SetGraphicsRootDescriptorTable( 0, GetSrvGpuHandle( GetTonemapSourceSrvSlot() ) );
	// applyDisplayCorrection=false: brightness/contrast are applied later, in Present, so they cover the UI too.
	const TonemapRootConstants tonemapConsts = MakeTonemapConstants( m_HdrOutputActive, false );
	// Count MUST match the AddConstants( 0, ... ) in D3D12PipelineState::CreateTonemap.
	static_assert( kTonemapRootConstantCount == 16, "Tonemap root constant count changed - update CreateTonemap" );
	m_CmdList->SetGraphicsRoot32BitConstants( 1, kTonemapRootConstantCount, &tonemapConsts, 0 );
	m_CmdList->SetGraphicsRootShaderResourceView( 2, m_LumAdaptedBuffer->GetGPUVirtualAddress() );
	m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	m_CmdList->IASetVertexBuffers( 0, 0, nullptr );
	m_CmdList->DrawInstanced( 3, 1, 0, 0 );
}


static constexpr UINT kToneMapCompiledLight = 100;   // Tonemap.hlsl, outside E_HDRToneMap

/** Fills Tonemap.hlsl's b0. `hdrOutput` selects the display path (highlight roll-off, extended-sRGB out)
	over the SDR operators; GetBackbufferData passes false so screenshots always capture the SDR image.
	`applyDisplayCorrection` folds brightness/contrast into the resolve — only the screenshot path wants that;
	on screen ApplyDisplayGammaCorrection does it later so Gothic's 2D UI/HUD is corrected too, as in D3D11. */
D3D12GraphicsEngine::TonemapRootConstants D3D12GraphicsEngine::MakeTonemapConstants( bool hdrOutput, bool applyDisplayCorrection ) const {
	const auto& s = Engine::GAPI->GetRendererState().RendererSettings;
	TonemapRootConstants c = {};
	c.Exposure = s.Exposure > 0.0f ? s.Exposure : 1.0f;
	// Dynamic-exposure knobs. NOT RendererSettings.HDRMiddleGray (0.8) — that one is calibrated for D3D11's own
	// tonemap curves and overexposes this path by ~4.4x; AutoExposureMiddleGray defaults to the photographic 0.18.
	// Strength/Min/Max are what stop a dark interior from being normalized up to daylight brightness.
	c.MiddleGray = s.AutoExposureMiddleGray > 0.0f ? s.AutoExposureMiddleGray : 0.18f;
	c.AutoExposureStrength = std::clamp( s.AutoExposureStrength, 0.0f, 1.0f );
	c.AutoExposureMin = std::max( s.AutoExposureMin, 0.0f );
	c.AutoExposureMax = std::max( s.AutoExposureMax, c.AutoExposureMin );
	c.AutoExposureDarkCap = std::max( s.AutoExposureDarkCap, 1.0f );
	c.SubCamera = FogZones::SubLightAtCamera();
	c.LumWhite = s.HDRLumWhite;
	c.ToneMapMode = static_cast<UINT>( s.HDRToneMap );
	if ( GetStaticLightFarField().UsesEngineLight() ) {
		// The world's compiled light is meant for the display as it is: a film curve or an exposure that lifts dark
		// scenes would lose the darkness it was authored with
		c.ToneMapMode = kToneMapCompiledLight;
		c.AutoExposureStrength = 0.0f;
	}
	c.HdrOutput = hdrOutput ? 1u : 0u;
	// Headroom expressed in paper-white units: how many times brighter than diffuse white the panel can go.
	// GetHdrPaperWhiteNits keeps this >= 1.25 by construction.
	c.DisplayHeadroom = hdrOutput ? ( GetHdrMaxBrightnessNits() / GetHdrPaperWhiteNits() ) : 0.0f;
	// 1.0/1.0 is the identity the shader branches around; only the screenshot path asks for the real values.
	const DisplayCorrection correction = applyDisplayCorrection ? GetDisplayCorrection() : DisplayCorrection{};
	c.Brightness = correction.Brightness;
	c.Gamma = correction.Gamma;
	if ( m_BloomFoldSlot != UINT_MAX ) {
		c.BloomIntensity = m_BloomFoldIntensity;
		c.BloomIndex = m_BloomFoldSlot;
	}
	return c;
}


/** Best-effort query of whether we can scan out real HDR, run once at Init (before any PSO bakes
	DisplayFormat). Walks the adapter's outputs looking for one Windows currently has in HDR mode and keeps its
	luminance metadata. The window doesn't exist yet, so this can only pick "some HDR output on this adapter";
	CreateSwapChain refreshes the metadata from the output the window actually landed on. */
void D3D12GraphicsEngine::DetectHdrOutputCapability() {
	m_HdrOutputActive = false;
	m_HdrEncodePQ = false;
	m_HdrMonitorMaxNits = m_HdrMonitorMinNits = m_HdrMonitorMaxFullFrameNits = 0.0f;
	m_Pipelines.DisplayFormat = m_Pipelines.SwapchainFormat = kSdrBackBufferFormat;

	if ( !Engine::GAPI->GetRendererState().RendererSettings.HDR_Monitor ) return;

	m_HdrOutputActive = m_Rhi->GetHdrOutput( m_HdrMonitorMaxNits, m_HdrMonitorMinNits, m_HdrMonitorMaxFullFrameNits );

	if ( !m_HdrOutputActive ) {
		Logging::Inf( "D3D12: HDR output requested but no HDR-enabled display was found on this adapter; using SDR." );
		return;
	}

	m_Pipelines.DisplayFormat = kHdrDisplayFormat;
	m_Pipelines.SwapchainFormat = kHdrBackBufferFormat;
	Logging::Inf( "D3D12: HDR output enabled. Monitor reports {} nits peak, {} nits full-frame, {} nits black.",
		m_HdrMonitorMaxNits, m_HdrMonitorMaxFullFrameNits, m_HdrMonitorMinNits );
}


/** Puts the (already created) swapchain into the HDR10 colour space and publishes the mastering metadata.
	Called after every swapchain (re)creation. R10G10B10A2 + G2084/P2020 is the classic HDR10 setup: the
	application produces the PQ signal itself, which is exactly what HdrEncode.hlsl does.
	On refusal m_HdrEncodePQ stays false and the encode pass degrades to an SDR passthrough — the FP16 display
	buffer and every PSO built for it are already committed at that point, so there is no going back to the
	direct-to-swapchain path mid-run, but the frame still presents correctly. */
void D3D12GraphicsEngine::ApplySwapChainColorSpace() {
	m_HdrEncodePQ = false;
	if ( !m_HdrOutputActive || !m_SwapChain ) return;

	// Refresh the luminance metadata from the output the window actually ended up on — on a multi-monitor
	// setup that need not be the one Init found, and the settings UI reports these numbers to the player.
	m_SwapChain->GetContainingOutputHdr( m_HdrMonitorMaxNits, m_HdrMonitorMinNits, m_HdrMonitorMaxFullFrameNits );

	// Mastering metadata: Rec.709 primaries in DXGI's 1/50000 units, luminance from the effective peak.
	const float maxNits = GetHdrMaxBrightnessNits();
	DXGI_HDR_METADATA_HDR10 meta = {};
	meta.RedPrimary[0] = 32000;   meta.RedPrimary[1] = 16500;    // 0.640, 0.330
	meta.GreenPrimary[0] = 15000; meta.GreenPrimary[1] = 30000;  // 0.300, 0.600
	meta.BluePrimary[0] = 7500;   meta.BluePrimary[1] = 3000;    // 0.150, 0.060
	meta.WhitePoint[0] = 15635;   meta.WhitePoint[1] = 16450;    // D65
	meta.MaxMasteringLuminance = static_cast<UINT>( maxNits * 10000.0f );   // 1/10000 nit units
	meta.MinMasteringLuminance = static_cast<UINT>( std::max( 0.0f, m_HdrMonitorMinNits ) * 10000.0f );
	meta.MaxContentLightLevel = static_cast<UINT16>( std::min( 65535.0f, maxNits ) );
	meta.MaxFrameAverageLightLevel = static_cast<UINT16>( std::min( 65535.0f, GetHdrPaperWhiteNits() ) );
	if ( !m_SwapChain->SetHdr10( &meta ) ) {
		Logging::Wrn( "D3D12: the swapchain refused the HDR10 colour space; presenting SDR from the HDR display buffer." );
		return;
	}
	m_HdrEncodePQ = true;
}


/** (Re)builds the FP16 composite target the whole post-scene chain renders into while HDR output is active.
	Rests in RENDER_TARGET for the entire frame, exactly like the swapchain backbuffer it stands in for, so the
	copy-out/copy-back dances in RenderSMAA/RenderSharpen work against it unchanged. Cleared every frame by
	OnBeginFrame, so nothing carries over between frames. */
bool D3D12GraphicsEngine::CreateHdrDisplayTarget( INT2 size ) {
	m_HdrDisplay.Reset();
	if ( !m_HdrOutputActive ) return true;   // SDR: display target IS the swapchain, nothing to build
	if ( size.x < 4 || size.y < 4 ) return false;

	Rhi::Device* device = m_Rhi.Get();
	if ( !device || !m_RtvHeap ) return false;

	D3D12MA::ALLOCATION_DESC heapDefault = {};
	heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC dd = {};
	dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	dd.Width = static_cast<UINT64>( size.x );
	dd.Height = static_cast<UINT>( size.y );
	dd.DepthOrArraySize = 1;
	dd.MipLevels = 1;
	dd.Format = kHdrDisplayFormat;
	dd.SampleDesc.Count = 1;
	dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	D3D12_CLEAR_VALUE clearValue = {};
	clearValue.Format = kHdrDisplayFormat;
	memcpy( clearValue.Color, m_ClearColor, sizeof( clearValue.Color ) );

	if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, &clearValue, m_HdrDisplay.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
		Logging::Err( "D3D12: failed to create the HDR display composite target ({}x{}).", size.x, size.y );
		return false;
	}
	m_HdrDisplay->SetName( L"HdrDisplayComposite" );

	// RTV heap slot kBackBufferMax+3 (after the swapchain RTVs, the scene-color RTV and SMAA's edge/blend).
	m_HdrDisplayRtv = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
	m_HdrDisplayRtv.ptr += static_cast<SIZE_T>( kBackBufferMax + 3 ) * m_RtvDescriptorSize;
	device->CreateRenderTargetView( m_HdrDisplay.Get(), nullptr, m_HdrDisplayRtv );
	m_CmdList.InvalidateRenderTargets();

	if ( m_HdrDisplaySrvSlot == UINT_MAX ) m_HdrDisplaySrvSlot = AllocateSrvSlot();
	if ( m_HdrDisplaySrvSlot == UINT_MAX ) return false;

	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	srv.Format = kHdrDisplayFormat;
	device->CreateShaderResourceView( m_HdrDisplay.Get(), &srv, GetSrvCpuHandle( m_HdrDisplaySrvSlot ) );
	return true;
}


/** The single ST.2084 conversion of the frame: display buffer -> swapchain. Runs at the very end of Present,
	after the 2D UI and the ImGui overlay have composited into the display buffer, with the backbuffer still in
	RENDER_TARGET (OnBeginFrame transitioned it) and before the transition to PRESENT. */
void D3D12GraphicsEngine::EncodeHdrDisplayToBackBuffer() {
	EncodeHdrDisplay( BackBufferRtv( m_BackBufferIndex ) );
}

void D3D12GraphicsEngine::EncodeHdrDisplay( D3D12_CPU_DESCRIPTOR_HANDLE target ) {
	if ( !m_HdrOutputActive || !m_HdrDisplay || !m_CmdList ) return;
	if ( !m_Pipelines.HdrEncode.PSO || !m_Pipelines.HdrEncode.RootSig || m_HdrDisplaySrvSlot == UINT_MAX ) return;
	DX_ZONE( m_CmdList.Get(), "HDR scanout encode (display->swapchain)" );

	m_CmdList->TransitionBarrier( m_HdrDisplay.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );

	m_CmdList->OMSetRenderTargets( 1, &target, FALSE, nullptr );

	// Display->swapchain, both native (the tonemap resolve already upscaled).
	const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_BackbufferResolution.x ), static_cast<float>( m_BackbufferResolution.y ), 0.0f, 1.0f };
	const D3D12_RECT     sc = { 0, 0, m_BackbufferResolution.x, m_BackbufferResolution.y };
	m_CmdList->RSSetViewports( 1, &vp );
	m_CmdList->RSSetScissorRects( 1, &sc );
	// The PS fetches the display buffer via SM6.6 ResourceDescriptorHeap, so the shader-visible heap must be
	// bound. It normally still is from OnBeginFrame, but this runs after the ImGui overlay, which sets heaps
	// of its own — cheap insurance for the one pass that would otherwise present garbage.
	if ( m_SrvHeap ) {
		Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
		m_CmdList->SetDescriptorHeaps( 1, heaps );
	}

	m_CmdList->SetPipelineState( m_Pipelines.HdrEncode.PSO.Get() );
	m_CmdList->SetGraphicsRootSignature( m_Pipelines.HdrEncode.RootSig.Get() );

	struct { UINT SrcIndex; float PaperWhiteNits; UINT EncodeMode; float _pad; } consts = {
		m_HdrDisplaySrvSlot, GetHdrPaperWhiteNits(), m_HdrEncodePQ ? 1u : 0u, 0.0f };
	m_CmdList->SetGraphicsRoot32BitConstants( 0, 4, &consts, 0 );
	m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	m_CmdList->IASetVertexBuffers( 0, 0, nullptr );
	m_CmdList->DrawInstanced( 3, 1, 0, 0 );

	// Back to the resting state the next frame's OnBeginFrame expects to clear.
	m_CmdList->TransitionBarrier( m_HdrDisplay.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET );
}


XRESULT D3D12GraphicsEngine::SetWindow( HWND hWnd ) {
    Logging::Inf( "D3D12: creating the swapchain." );
    CommonSetWindow( hWnd ); // stores m_OutputWindow, keeps it hidden until the first Present, hides mouse cursor

    // Use the configured target resolution (NOT the current client rect — Gothic creates its window
    // tiny, so GetClientRect here would size the swapchain to a few pixels). Mirrors the D3D11 path,
    // which takes RendererSettings.LoadedResolution. OnResize sizes the OS window + builds the swapchain.
    INT2 size = Engine::GAPI->GetRendererState().RendererSettings.LoadedResolution;
    if ( size.x <= 0 || size.y <= 0 ) {
        RECT rc = {};
        GetClientRect( hWnd, &rc );
        size = INT2( std::max<int>( 800, rc.right - rc.left ), std::max<int>( 600, rc.bottom - rc.top ) );
    }

    // The player's choice; OnResize clamps what actually gets used to the window's monitor.
    SetPreferredResolution( size );
    m_NewResolution = size;
    return OnResize( size );
}


void D3D12GraphicsEngine::QueueSrvResourceForRelease( UINT slot, Microsoft::WRL::ComPtr<Rhi::Resource> resource )
{
    // Two steps. The GPU scene and world tables keep naming this slot until they re-resolve, and frames
    // recorded in between still sample it, so the deadline is the last frame that used it, not the frame the
    // texture died in:
    //  1. now: they learn the slot is retiring, and their next ProcessFeedback re-resolves every template /
    //     material naming it (thread safe: a texture can die on a loader thread);
    //  2. once the frame that queued this has retired, the job re-queues itself, so the slot is rewritten,
    //     recycled and the resource dropped only after the frames that may still have named it retired too.
    if ( m_GpuScene ) m_GpuScene->OnSrvSlotFreed( slot );
    if ( m_GpuWorld ) m_GpuWorld->OnSrvSlotFreed( slot );
    QueueCleanupJob( [this, slot, resource = std::move( resource )]() mutable {
        QueueCleanupJob( [this, slot, resource = std::move( resource )]() {
            // Recycle the descriptor slot safely
            this->FreeSrvSlot( slot );

            // The ComPtr 'resource' capture naturally dies here, releasing the ID3D12Resource;
        } );
    } );
}


void D3D12GraphicsEngine::QueueCleanupJob( std::move_only_function<void()> callback )
{
    if ( callback == nullptr ) return;
    // Destroying the callback releases its captures; its body may touch already-destroyed members.
    if ( m_CleanupClosed ) return;
    // Hold a reference until the frame this was queued in has retired on the GPU (MoveToNextFrame drains
    // by ordinal, after its fence wait), then drop it. The capture keeps the resource alive until every
    // command list that could reference it has finished.
    // The ordinal is read INSIDE the lock: reading it first and locking after is exactly the race that
    // let a worker's job land in an already-drained bucket — see m_PendingCleanupJobs' declaration.
    std::lock_guard<std::mutex> lock( m_CleanupMutex );
    m_PendingCleanupJobs.push_back( PendingCleanupJob{ m_CleanupFrameOrdinal, std::move( callback ) } );
}


void D3D12GraphicsEngine::QueueResourceForRelease( Microsoft::WRL::ComPtr<Rhi::Resource> resource )
{
    if ( !resource ) return;
    // No slot to recycle — just hold a reference until this frame index comes back around (after its
    // fence is waited on in MoveToNextFrame), then drop it. The capture keeps the resource alive until
    // every command list that could reference it has finished on the GPU.
    QueueCleanupJob( [resource = std::move(resource)]() {} );
}


/** Render resolution = backbuffer * ResolutionScalePercent, clamp included — see
    D3D11GraphicsEngine::RecreateBuffers. RendererSettings.Upscaler (FSR 1/3) is ignored: the vendored
    FidelityFX SDK ships only ffx_backend_dx11_x86.lib, so the tonemap resolve is the only upscaler here. */
INT2 D3D12GraphicsEngine::ComputeRenderResolution( INT2 backbufferSize ) {
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( settings.ResolutionScalePercent == 100 ) return backbufferSize;

    settings.ResolutionScalePercent = std::clamp( settings.ResolutionScalePercent, 25, 200 );
    float scale = static_cast<float>( settings.ResolutionScalePercent ) / 100.0f;
    if ( settings.Upscaler == GothicRendererSettings::UPSCALER_DLSS && settings.ResolutionScalePercent < 100 ) {
        // The sizes NVIDIA recommends: Quality is two thirds, Ultra Performance one third, to the nearest pixel.
        if ( settings.ResolutionScalePercent == 67 ) scale = 2.0f / 3.0f;
        if ( settings.ResolutionScalePercent == 33 ) scale = 1.0f / 3.0f;
        const auto size = [scale]( int full ) { return std::max( 1, static_cast<int>( std::lround( static_cast<float>( full ) * scale ) ) ); };
        return INT2{ size( backbufferSize.x ), size( backbufferSize.y ) };
    }
    return INT2{
        std::max( 1, static_cast<int>( static_cast<float>( backbufferSize.x ) * scale ) ),
        std::max( 1, static_cast<int>( static_cast<float>( backbufferSize.y ) * scale ) )
    };
}


/** Mip LOD bias for the material sampler, straight out of D3D11GraphicsEngine::CreateAndBindDefaultSampler:
    log2(render/display), clamped at 0 so supersampling doesn't bias UP and throw away its extra samples. */
float D3D12GraphicsEngine::ComputeMipLodBias( INT2 renderSize, INT2 displaySize ) {
    if ( renderSize.x <= 0 || displaySize.x <= 0 ) return 0.0f;
    const float ratio = static_cast<float>( renderSize.x ) / static_cast<float>( displaySize.x );
    return std::min( 0.0f, std::log2( ratio ) );
}


/** See the header comment. */
INT2 D3D12GraphicsEngine::GetAoTargetResolution( INT2 renderSize ) {
    if ( Engine::GAPI->GetRendererState().RendererSettings.AoResolution != AoResolutionScale::Half )
        return renderSize;
    return INT2{ std::max( 1, renderSize.x / 2 ), std::max( 1, renderSize.y / 2 ) };
}


bool D3D12GraphicsEngine::ApplyMaterialSampler( float newBias, UINT newAnisotropy ) {
    if ( !m_Rhi->SetMaterialSampler( D3D12RootLayout::MaterialSampler( newBias, newAnisotropy ) ) ) {
        // Vulkan with descriptor heaps: the sampler is part of every pipeline, so rebuild them as a shader reload does (seconds).
        D3D12PipelineState backup = m_Pipelines;   // cheap AddRef pass — see ApplyPendingShaderReload
        std::vector<std::string> failedFatal, failedOptional;
        if ( !m_Pipelines.ReloadAll( m_HdrOutputActive, m_SceneEnabled, failedFatal, failedOptional ) ) {
            m_Pipelines = backup;
            m_Rhi->SetMaterialSampler( D3D12RootLayout::MaterialSampler( m_AppliedMipLodBias, m_AppliedAnisotropy ) );
            Logging::Wrn( "D3D12: could not rebuild the pipelines for the new texture sampler ({} failed) — keeping the previous ones.", failedFatal.size() );
            return false;
        }
        if ( !failedOptional.empty() ) Logging::Wrn( "D3D12: texture-sampler rebuild finished with {} degraded passes.", failedOptional.size() );
        RebuildRootSignatureDependents();
    }
    m_AppliedMipLodBias = newBias;
    m_AppliedAnisotropy = newAnisotropy;
    return true;
}


/** Everything sized to the RENDER resolution — i.e. everything the frame touches before the tonemap
    resolve, which is where the up/downscale happens. Only depth + scene color are fatal; the rest follow
    the same non-fatal contract they have on the resize path (their passes guard on the resource existing). */
bool D3D12GraphicsEngine::CreateRenderResolutionTargets( INT2 renderSize ) {
    // Every D3D12RenderGraph-managed transient texture (DoF/god-ray/underwater/SMAA scratch) is sized off
    // m_Resolution or m_BackbufferResolution, both of which are about to change — their names' reserved
    // offsets (D3D12AliasedTextureArena::ReserveNamedRange) must NOT survive into the new resolution, or a
    // name would keep its old, now too-small range and silently corrupt whatever got packed after it. This
    // always runs before CreateDisplayResolutionTargets (every call site below), so one Clear() covers both.
    m_AliasArena.Clear();

    // The FFX context is built for one (render, display) size pair and frees its resources immediately, so it
    // goes here, behind the callers' GPU idle. EnsureFsrReady rebuilds it next frame.
    ReleaseFsr();
    if ( !CreateDepthBuffer( renderSize ) ) return false;
    if ( !CreateSceneColorTarget( renderSize ) ) return false;
    if ( m_MsaaColor ) CreateMsaaTargets( renderSize, m_MsaaApplied, m_MsaaVis != nullptr );
    CreateBloomResources( renderSize );
    // AO, motion G-buffer, TAA and SSGI: only what the settings read; a resolution change drops the histories.
    ReleaseOptionalTargets( m_OptionalTargets );
    CreateOptionalTargets( WantedOptionalTargets() );
    CreateSsrHistoryResources( renderSize ); // opaque-SSR previous-frame color+depth; see D3D12Ssr.cpp
    m_TransparencyBackdropAttempted = false;   // lazy, like DoF: only re-size if it exists
    if ( m_TransparencyBackdrop ) CreateTransparencyBackdrop( renderSize );
    m_TransparencyBackdropDepthAttempted = false;
    if ( m_TransparencyBackdropDepth ) CreateTransparencyBackdropDepth( renderSize );
    m_SsprAttempted = false;
    if ( m_SsprColor ) CreateSsprResources( renderSize );
    // DoF textures are built lazily (~20 MB of VA, off by default), so only re-size them if they exist.
    // Clearing the attempted flag lets a previous failure retry.
    m_DoFCreateAttempted = false;
    if ( m_DoFResourcesReady ) CreateDoFResources( renderSize );
    CreateHiZResources( renderSize );    // without it the GPU VOB cull runs frustum-only (no occlusion)
    // Height-fog/god-ray textures no longer need a resize hook — they're D3D12RenderGraph-managed transients
    // acquired fresh at the current resolution every call (see D3D12Fog.cpp's RenderFogAndGodRays).
    // Water's scene/depth copies no longer need a resize hook — they're D3D12RenderGraph-managed transients
    // acquired fresh at the current resolution every call (see D3D12Water.cpp's DrawWaterSurfaces).
    if ( !CreateLumPartialBuffer( renderSize ) ) {
        // Non-fatal: RenderLuminanceAdapt() guards on this and skips the update, leaving m_LumAdaptedBuffer
        // at its last valid value.
        Logging::Wrn( "D3D12GraphicsEngine: failed to create the dynamic-exposure partial-sum buffer." );
    }
    m_AppliedResolutionScalePercent = Engine::GAPI->GetRendererState().RendererSettings.ResolutionScalePercent;
    return true;
}


/** Everything sized to the NATIVE backbuffer — the post-tonemap passes. All non-fatal (each guards on its
    own resources); the underwater pair is lazily built, so it is only re-sized here if it is already up. */
void D3D12GraphicsEngine::CreateDisplayResolutionTargets( INT2 displaySize ) {
    ReleaseFsr();                           // display size is half of the pair the FFX context is built for
    CreateLdrCopyResource( displaySize );   // display-chain scratches; SMAA/sharpen/underwater no-op without them

    m_MenuBackdrop.Reset();   // size changed; recreated lazily on the next pause
    m_MenuBackdropValid = false;
    // SMAA's edges/blend and the underwater blur pair no longer need a resize hook — both are
    // D3D12RenderGraph-managed transients acquired fresh at the current resolution every call (see
    // D3D12PostFX.cpp's RenderSMAA / D3D12Underwater.cpp's DrawUnderwaterEffects).
}


void D3D12GraphicsEngine::RequireSwapChainSupport() {
    // Vulkan: vkCreateSwapchainKHR can pull hundreds of MB of driver caches into the 32-bit process, not worth doing twice.
    if ( m_Api != Rhi::Backend::D3D12 ) return;

    const HWND window = CreateWindowExW( WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64,
        nullptr, nullptr, GetModuleHandleW( nullptr ), nullptr );
    if ( !window ) return;   // says nothing about the swapchain

    Rhi::SwapchainDesc scd;
    scd.Window = window;
    scd.Width = 64;
    scd.Height = 64;
    scd.BufferCount = kBackBufferCount;
    scd.Format = kSdrBackBufferFormat;
    scd.Flags = ( m_Rhi->GetCaps().TearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0 )
        | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    Microsoft::WRL::ComPtr<Rhi::Swapchain> swapchain;
    const HRESULT hr = m_Rhi->CreateSwapchain( scd, swapchain.GetAddressOf() );
    swapchain.Reset();
    DestroyWindow( window );
    if ( SUCCEEDED( hr ) ) return;

    // The player asked for D3D12, so a broken setup is reported instead of hidden behind a D3D11 fallback.
    auto modulePath = []( const char* name ) -> std::string {
        char path[MAX_PATH] = {};
        const HMODULE module = GetModuleHandleA( name );
        return module && GetModuleFileNameA( module, path, MAX_PATH ) ? path : "not loaded";
    };
    Logging::ErrBox( "Direct3D 12 is selected, but this system can't create a D3D12 swapchain (0x{:08X}).\n\n"
        "The usual cause is a dxgi.dll that doesn't match d3d12.dll, such as DXVK's dxgi.dll without VKD3D-Proton. Loaded:\n"
        "{}\n{}\n\nRemove or replace the wrong DLL, or set GraphicsAPI=D3D11 under [Display] in "
        "system\\GD3D11\\UserSettings.ini.\n\nThe game will now close.",
        static_cast<uint32_t>( hr ), modulePath( "dxgi.dll" ), modulePath( "d3d12.dll" ) );
    // exit() would run the engine shutdown on this half-built engine; its fault is swallowed and the game carries on.
    Logging::Shutdown();
    TerminateProcess( GetCurrentProcess(), 2 );
}


bool D3D12GraphicsEngine::CreateNativeSwapChain( INT2 size, Rhi::FrameGen frameGeneration ) {
    if ( m_FrameLatencyWaitableObject ) CloseHandle( m_FrameLatencyWaitableObject );
    m_FrameLatencyWaitableObject = nullptr;
    Rhi::SwapchainDesc scd;
    scd.Window = m_OutputWindow;
    scd.Width = static_cast<UINT>( size.x );
    scd.Height = static_cast<UINT>( size.y );
    scd.BufferCount = kBackBufferCount;
    scd.Format = m_Pipelines.SwapchainFormat;
    scd.Flags = ( m_TearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0 )
        | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    scd.FrameGeneration = frameGeneration;
    HRESULT hr = m_Rhi->CreateSwapchain( scd, m_SwapChain.ReleaseAndGetAddressOf() );
    if ( FAILED( hr ) && frameGeneration != Rhi::FrameGen::None ) {
        Logging::Err( "D3D12: no swapchain with frame generation (0x{:08X}); it stays off.", static_cast<uint32_t>( hr ) );
        ( frameGeneration == Rhi::FrameGen::Dlss ? m_DlssFgFailed : m_FrameGenFailed ) = true;
        scd.FrameGeneration = Rhi::FrameGen::None;
        hr = m_Rhi->CreateSwapchain( scd, m_SwapChain.ReleaseAndGetAddressOf() );
    }
    m_FrameGenSwapchain = scd.FrameGeneration;
    if ( FAILED( hr ) ) {
        Logging::Err( "D3D12: swapchain creation failed (0x{:08X}).", static_cast<uint32_t>( hr ) );
        return false;
    }
    m_BackBufferIndex = m_SwapChain->GetCurrentBackBufferIndex();
    // Cap the swapchain's own render-ahead queue to N queued frames (kBackBufferCount - 1: kBackBufferCount
    // itself counts the 1 frame currently in flight too), matching the single wait we do per loop iteration
    // (CGameManagerRunLoop_PaceFrame / OnBeginFrame fallback via WaitForFrameLatencyWaitable).
    // Loading screens present without waiting, so by the time the world is up the waitable has permits to spare and only
    // the frame fences limit the queue. A swapchain made later gets the same through the largest latency; with
    // kBackBufferCount - 1 a composed window dropped to two frames per refresh.
    m_SwapChain->SetMaximumFrameLatency( m_SwapChainReady ? DXGI_MAX_SWAP_CHAIN_BUFFERS : kBackBufferCount - 1 );
    m_FrameLatencyWaitableObject = m_SwapChain->GetFrameLatencyWaitableObject();
    if ( m_FrameLatencyWaitableObject ) {
        // First wait is satisfied immediately (nothing presented yet) - consume it now so the very
        // first real frame doesn't observe a stale signal.
        WaitForSingleObjectEx( m_FrameLatencyWaitableObject, 1000, TRUE );
    }
    return true;
}


bool D3D12GraphicsEngine::CreateSwapChain( INT2 size ) {
    m_BackbufferResolution = size;
    m_Resolution = ComputeRenderResolution( size );
    m_TearingSupported = m_Rhi->GetCaps().TearingSupported;
    if ( !CreateNativeSwapChain( size, FrameGenerationWanted() ) ) return false;
    LogAddressSpace( "swapchain: after the native swapchain", false );

    if ( !CreateFrameResources() ) return false;
    LogAddressSpace( "swapchain: after the command allocators and lists", false );
    if ( !AcquireBackBufferRTVs() ) return false;
    if ( !CreateRenderResolutionTargets( m_Resolution ) ) return false;   // NOT `size` — see below
    LogAddressSpace( "swapchain: after the render-resolution targets", false );
    ApplySwapChainColorSpace();      // HDR10 colour space + mastering metadata (no-op unless HDR output is active)
    if ( !CreateHdrDisplayTarget( size ) ) {
        // The FP16 composite target is where every display-space PSO renders once HDR is active, so losing it
        // would leave those draws unbound. Degrade to the SDR passthrough encode rather than showing nothing:
        // GetDisplayRtv() falls back to the swapchain, whose format no longer matches those PSOs, so the honest
        // move is to give up on the swapchain entirely and let Init's caller fall back to D3D11.
        Logging::Err( "D3D12GraphicsEngine::CreateSwapChain: failed to create the HDR display target." );
        return false;
    }
    CreateDisplayResolutionTargets( size );   // post-tonemap passes, native size
    LogAddressSpace( "swapchain: after the display targets", false );

    m_SwapChainReady = true;

    // Bring up the ImGui overlay on the D3D12 backend (mirrors D3D11's OnResize-time init). ImGui
    // texture SRVs are allocated out of our shader-visible heap via callbacks; drawn each Present().
    if ( Engine::ImGuiHandle && !Engine::ImGuiHandle->Initiated && m_SrvHeap ) {
        // The overlay draws into the display target (m_HdrDisplay when HDR output is up), so it must be
        // built for that RTV format, not the swapchain's. It needs no HDR awareness beyond that: the display
        // buffer holds the same gamma-encoded values it would write to an SDR swapchain.
        if ( m_Api == Rhi::Backend::Vulkan ) {
            Engine::ImGuiHandle->InitVulkan( m_OutputWindow, m_Rhi.Get(), VulkanRhi::VkFormatOf( m_Pipelines.DisplayFormat ),
                kBackBufferCount, std::max( kBackBufferCount, m_SwapChainImageCount ) );
        } else if ( !m_Rhi->GetCaps().NativeAccess ) {
            Engine::ImGuiHandle->InitRhi( m_OutputWindow, this, m_Rhi.Get(), kBackBufferCount, m_Pipelines.DisplayFormat );
        } else {
            Engine::ImGuiHandle->InitD3D12( m_OutputWindow, this, D3D12Rhi::NativeDevice( m_Rhi.Get() ),
                D3D12Rhi::Native( m_Rhi->GetDirectQueue() ), kBackBufferCount, m_Pipelines.DisplayFormat, D3D12Rhi::Native( m_SrvHeap.Get() ) );
        }
    }
    return true;
}


bool D3D12GraphicsEngine::CreateFrameResources() {
    Rhi::Device* device = m_Rhi.Get();

    // Fixed RTV slots: 0..kBackBufferMax-1 unused (keeps the offsets below stable), kBackBufferMax scene colour,
    // +3 HDR display, +4/+5 motion/normal G-buffer (D3D12Motion.cpp), +6/+7 LDR display-chain scratches (D3D12PostFX.cpp),
    // +8 FSR reactive mask, +9/+10 FSR 1 late render-res LDR pair (D3D12Fsr.cpp).
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = kBackBufferMax + 16;   // +11: the visibility buffer (CreateMotionResources), +12, +13: MSAA colour and visibility buffer (D3D12Msaa.cpp), +14: m_CorrectionInput, +15: m_FrameGenHudless
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if ( FAILED( m_Rhi->CreateDescriptorHeap( &rtvHeapDesc, m_RtvHeap.ReleaseAndGetAddressOf() ) ) )
        return false;
    m_RtvDescriptorSize = m_Rhi->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_RTV );

    // Back-buffer RTVs live apart from the fixed slots above; the swapchain may have more images than frames in flight.
    D3D12_DESCRIPTOR_HEAP_DESC backRtvDesc = rtvHeapDesc;
    backRtvDesc.NumDescriptors = kSwapchainImageMax;
    if ( FAILED( m_Rhi->CreateDescriptorHeap( &backRtvDesc, m_BackBufferRtvHeap.ReleaseAndGetAddressOf() ) ) )
        return false;

    // Per-frame command allocators
    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( FAILED( device->CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE_DIRECT, m_CmdAllocators[i].ReleaseAndGetAddressOf() ) ) )
            return false;
    }

    // A single command list (created recording, then closed — OnBeginFrame resets it each frame)
    if ( FAILED( device->CreateCommandList( D3D12_COMMAND_LIST_TYPE_DIRECT,
        m_CmdAllocators[m_FrameIndex].Get(), nullptr, m_CmdList.ReleaseAndGetAddressOf() ) ) )
        return false;
    m_CmdList.Get()->SetName( L"Main" );
    m_CmdList->Close();
    // Optional: without it DeferRecordedCommandsAndReopen submits instead.
    if ( SUCCEEDED( device->CreateCommandList( D3D12_COMMAND_LIST_TYPE_DIRECT,
        m_CmdAllocators[m_FrameIndex].Get(), nullptr, m_CmdListSpare.ReleaseAndGetAddressOf() ) ) ) {
        m_CmdListSpare->SetName( L"Main" );
        m_CmdListSpare->Close();
    }

    // Frame-sync fence
    if ( FAILED( device->CreateFence( m_FenceValues[m_FrameIndex], m_Fence.ReleaseAndGetAddressOf() ) ) )
        return false;
    m_FenceValues[m_FrameIndex]++;
    // Recreated with the swapchain: start at the last value so GpuCaughtUp() doesn't wait for one never signalled.
    if ( FAILED( device->CreateFence( m_LastSplitSignal.load(), m_SplitFence.ReleaseAndGetAddressOf() ) ) )
        return false;

    if ( !m_FenceEvent ) {
        m_FenceEvent = CreateEvent( nullptr, FALSE, FALSE, nullptr );
        if ( !m_FenceEvent ) return false;
    }
    return true;
}


bool D3D12GraphicsEngine::AcquireBackBufferRTVs() {
    Rhi::Device* device = m_Rhi.Get();
    m_SwapChainImageCount = m_SwapChain->GetBufferCount();
    if ( m_SwapChainImageCount == 0 || m_SwapChainImageCount > kSwapchainImageMax ) {
        Logging::Err( "D3D12GraphicsEngine: the swapchain has {} images (max {}).", m_SwapChainImageCount, kSwapchainImageMax );
        return false;
    }
    for ( UINT i = 0; i < m_SwapChainImageCount; ++i ) {
        if ( FAILED( m_SwapChain->GetBuffer( i, m_BackBuffers[i].ReleaseAndGetAddressOf() ) ) )
            return false;
        wchar_t name[16];
        swprintf_s( name, L"BackBuffer%u", i );
        m_BackBuffers[i]->SetName( name );
        device->CreateRenderTargetView( m_BackBuffers[i].Get(), nullptr, BackBufferRtv( i ) );
        m_CmdList.InvalidateRenderTargets();
    }
    return true;
}


void D3D12GraphicsEngine::WaitForFrameLatencyWaitable() {
    const D3D12CpuTimerScope wait( "wait frame latency" );
    const RenderHostClient::WaitScope hostWait( RenderHostClient::WAIT_SWAPCHAIN );
    if ( m_FrameLatencyWaitableObject ) {
        BaseGraphicsEngine::WaitForFrameLatencyWaitable();
    } else if ( m_SwapChainReady && m_SwapChain ) {
        ZoneScoped;
        m_SwapChain->WaitForFrameLatency( 1000 );
    }
}


bool D3D12GraphicsEngine::PickVisibilityBuffer( int x, int y, VisPickHit& out ) {
    return m_VisPick && m_VisPick->Pick( x, y, out );
}

bool D3D12GraphicsEngine::SetEditorHighlight( const EditorHighlight& highlight ) {
    return m_VisOutline && m_VisOutline->SetHighlight( highlight );
}


XRESULT D3D12GraphicsEngine::OnBeginFrame() {
    if ( !m_SwapChainReady ) return XR_SUCCESS;
    // A quicksave from inside the frame: the save's progress screen begins its own. Keep drawing into the open one,
    // whose allocator can't be reset while its list records.
    if ( m_FrameOpen ) return XR_SUCCESS;
    ExpireWorldImage();
    m_MsaaSceneReady = false;
    m_VertexPullWorld = false;   // re-latched in OnStartWorldRendering; a frame without a world skips the world-family passes
    m_WorldTessActive = false;

    if ( !g_MainLoopFramePacingInstalled ) {
        FrameMark;
        WaitForFrameLatencyWaitable();
        FrameLimiterBeginFrame();
    } else if ( Engine::GAPI->IsIngameMenuPaused()) {
        FrameMark;
	}

    PausedFrameLimiterBeginFrame();

    TracyD3D12BeginFrame;
    return OpenFrame();
}


bool D3D12GraphicsEngine::EnsureMenuBackdrop() {
    // CopyResource needs identical sizes, so the backdrop takes the real display target's: a Vulkan swapchain
    // image is the window's client size (e.g. 815x615 for an 800x600 request), not m_BackbufferResolution.
    Rhi::Resource* display = RealDisplayTarget();
    UINT64 width = static_cast<UINT64>( m_BackbufferResolution.x );
    UINT height = static_cast<UINT>( m_BackbufferResolution.y );
    if ( display ) {
        const D3D12_RESOURCE_DESC real = display->GetDesc();
        width = real.Width;
        height = real.Height;
    }
    if ( m_MenuBackdrop ) {
        const D3D12_RESOURCE_DESC have = m_MenuBackdrop->GetDesc();
        if ( have.Width == width && have.Height == height ) return true;
        m_MenuBackdrop.Reset();   // the display target changed size
        m_MenuBackdropValid = false;
    }
    if ( width < 4 || height < 4 ) return false;
    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = width;
    dd.Height = height;
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = m_Pipelines.DisplayFormat;   // same as the display target, so CopyResource is legal
    dd.SampleDesc.Count = 1;
    dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, m_MenuBackdrop.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the menu backdrop (menus will show black)." );
        m_MenuBackdrop.Reset();
        return false;
    }
    m_MenuBackdrop->SetName( L"MenuBackdrop" );
    return true;
}


XRESULT D3D12GraphicsEngine::OpenFrame() {
    // Apply a pending TriggerResize() request here — the command list from the previous frame is already
    // Closed+Executed+Presented at this point (no open recording to disrupt), so this is the one place in
    // the frame it's safe to stall the GPU and swap the depth/scene-color/swapchain resources out from under
    // ourselves. Mirrors D3D11GraphicsEngine::OnBeginFrame's `if (NewResolution != Resolution) OnResize(...)`.
    // UpdateOutputWindow first: it retargets the request when the window moved to another monitor.
    UpdateOutputWindow( m_NewResolution );
    if ( m_NewResolution.x > 0 && m_NewResolution.y > 0
        && ( m_NewResolution.x != m_BackbufferResolution.x || m_NewResolution.y != m_BackbufferResolution.y ) ) {
        OnResize( m_NewResolution );
    }

    // The display chain lives entirely inside the post-FX block; reset it here so an abnormally ended frame
    // (a resize, a failed present) can never leave GetDisplayTarget() pointing at a scratch.
    m_DisplaySlot = -1;
    m_DisplayChainRemaining = 0;
    m_DisplayChainSrc = -1;

    // Same spot, same reasoning, for a render-scale change (ImGui slider / ini).
    ApplyPendingResolutionScale();

    // Same spot, same reasoning, for an anisotropic-filtering change (rebuilds every pipeline).
    ApplyPendingTextureFiltering();

    // Same spot, same reasoning, for a change of FSR upscaler (its context frees resources immediately).
    ApplyPendingUpscalerChange();

    // Same spot, same reasoning: frame generation needs a swapchain of its own.
    ApplyPendingFrameGenerationChange();
    m_FrameGenPrepared = false;

    // Same spot, same reasoning, for an AO-resolution change (ImGui combo / ini).
    ApplyPendingAoResolutionChange();

    // Same spot, same reasoning, for a change of the MSAA sample count.
    ApplyPendingMsaaChange();

    // Same spot, same reasoning: targets a setting switched on or off.
    UpdateOptionalTargets();

    // Settings that select shader permutations (integrated-GPU tuning and the features it compiles out): when
    // they no longer match what was compiled, recompile. The static stops a failing compile from retrying
    // every frame (ApplyPendingShaderReload rolls back, so the keys would keep differing).
    {
        static uint32_t requestedKey = ~0u;
        const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
        D3D12ShaderBackend::ObserveWeather( rs );
        const uint32_t compiled = D3D12ShaderBackend::CompiledSettingsKey();
        const uint32_t wanted = D3D12ShaderBackend::SettingsKey( rs );
        if ( compiled != ~0u && wanted != compiled && wanted != requestedKey ) {
            Logging::Inf( "D3D12: shader feature settings changed (0x{:x} -> 0x{:x}), reloading shaders.", compiled, wanted );
            requestedKey = wanted;
            ReloadShaders( ShaderCategory::All );
        } else if ( wanted == compiled ) {
            requestedKey = ~0u;
        }
    }

    // Same spot, same reasoning, for a pending shader hot-reload request (ReloadShaders only records it —
    // see ApplyPendingShaderReload's comment for the GPU-flush + rollback-on-failure this does).
    ApplyPendingShaderReload();
    // Ahead of the first snowfall: built when it starts, the pipelines would stall that frame (D3D12SnowShell.h)
    if ( m_SceneEnabled && m_SnowShell ) m_SnowShell->UpdatePipelines();

    // Same spot, same reasoning, for the shadow-map quality setting (mirrors D3D11ShadowMap::PrepareRender's
    // per-frame settings check). Clamp+snap here too so the ImGui slider/ini can't leave an in-between size.
    if ( m_ShadowMap.HasResources() ) {
        auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
        const UINT desiredShadowSize = D3D12ShadowMap::ClampSize( settings.ShadowMapSize );
        if ( desiredShadowSize != m_ShadowMap.GetSize() ) {
            m_ShadowMap.Resize( desiredShadowSize );
        }
        settings.ShadowMapSize = static_cast<int>( m_ShadowMap.GetSize() );
    }

    {
        std::lock_guard<std::mutex> lock( m_CopyQueueMutex );
        ReleaseCompletedCopyResources( m_CopyFence->GetCompletedValue() );
    }

    // Finalize any textures a Gothic resource-manager worker thread finished loading since last frame
    // (MyDirectDrawSurface7::Unlock's worker-thread branch calls UpdateDataDeferred + AddFrameLoadedTexture,
    // but leaves MyDirectDrawSurface7::IsReady false until this runs) — mirrors
    // D3D11GraphicsEngine::OnBeginFrame's identical block. D3D12Texture doesn't use the D3D11-only
    // staging-texture/mip-map deferral lists (GetStagingTextures/GetMipMapGeneration stay empty for this
    // backend — its uploads already go through the thread-safe copy-queue batcher), so only the
    // ready-flag handshake is needed here.
    Engine::GAPI->EnterResourceCriticalSection();
    Engine::GAPI->SetFrameProcessedTexturesReady();
    Engine::GAPI->LeaveResourceCriticalSection();
    TextureMipCache::OnBeginFrame();
    TextureStreamer::OnBeginFrame();
    TextureLoadPriority::BeginFrame();

    if ( m_DeferredListCount ) {
        Logging::Wrn( "D3D12: {} deferred command lists never reached a submit; dropped.", m_DeferredListCount );
        m_DeferredListCount = 0;
    }
    HRESULT hr = m_CmdAllocators[m_FrameIndex]->Reset();
    if ( FAILED( hr ) ) {
        WaitForGpuIdle();
        hr = m_CmdAllocators[m_FrameIndex]->Reset();
        if ( FAILED( hr ) ) return XR_FAILED;
    }
    // Goes through the state cache, which drops its shadow with the list state Reset just discarded.
    hr = m_CmdList.Reset( m_CmdAllocators[m_FrameIndex].Get(), nullptr );
    if ( FAILED( hr ) ) return XR_FAILED;
    m_CmdList.ResetStats();
    for ( UINT s = 0; s < kShadowRecordSlots; ++s ) m_ShadowCmdLists[s][m_FrameIndex].ResetStats();
    if ( m_HeapCheck ) m_HeapCheck->BeginFrame( m_CmdList, m_FrameIndex );
    if ( m_MipFeedback ) m_MipFeedback->BeginFrame( m_CmdList, m_FrameIndex, TextureStreamer::IsActive() );
    if ( m_VisResolve ) m_VisResolve->BeginFrame( m_CmdList, m_FrameIndex );
    if ( m_GpuTimers ) {
        m_GpuTimers->BeginFrame( m_FrameIndex );
        m_GpuFrameZone = m_GpuTimers->BeginRoot( m_CmdList, "frame" );
    }

    m_CmdList->TransitionBarrier( m_BackBuffers[m_BackBufferIndex].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET );
    // Fixed for the frame: a slider moved while it draws takes effect with the next one.
    m_DrawToCorrectionInput = m_CorrectionInput && m_Pipelines.GammaCorrect.PSO && GetDisplayCorrection().Active;
    UploadMaterialFxTable();
    UploadTextureSizes();

    // The swapchain stays transitioned to RENDER_TARGET even in HDR mode — EncodeHdrDisplayToBackBuffer
    // writes it at the end of Present — but everything the frame draws goes to the display target.
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();

    // Bind the display + depth target for the frame. The 3D world pass (OnStartWorldRendering) uses
    // the depth buffer; the 2D/UI PSO has depth disabled, so it draws over the result regardless.
    // A bound DSV must match its RTV's dimensions, so render-res depth + native display target can only be
    // bound together at 100%. The clear below addresses the view directly and is unaffected.
    // Normally a no-op: OnStartWorldRendering hands the depth back writable. Covers a 3D frame cut short.
    TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_DEPTH_WRITE );
    const bool haveDepth = m_DepthBuffer && m_DsvHeap;
    const bool bindDepth = haveDepth
        && m_Resolution.x == m_BackbufferResolution.x && m_Resolution.y == m_BackbufferResolution.y;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
    if ( haveDepth ) dsv = m_DsvHeap->GetCPUDescriptorHandleForHeapStart();

    m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, bindDepth ? &dsv : nullptr );
    m_ColorTargetIsHDR = false;
    // Save frames never render the world, other menu frames may not: show a backdrop captured on entry.
    const bool menuFrame = Engine::GAPI->IsIngameMenuPaused() || Engine::GAPI->IsInSavingLoadingState();
    // The next pause recaptures, and so does the save screen when the menu before it drew the world again.
    if ( !menuFrame || ( m_MenuBackdropWorld != m_WorldDraws && IsWorldDrawSkipped() ) )
        m_MenuBackdropValid = m_MenuBackdropTried = false;
    if ( menuFrame && m_MenuBackdropValid && m_MenuBackdrop ) {
        Rhi::Resource* dst = RealDisplayTarget();
        m_CmdList->TransitionBarrier( dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST );
        m_CmdList->CopyResource( dst, m_MenuBackdrop.Get() );
        m_CmdList->TransitionBarrier( dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET );
    } else {
        Rhi::BoundRenderTargetClear clear = { 0, GetDisplayTarget(), rtv };
        std::copy( std::begin( m_ClearColor ), std::end( m_ClearColor ), clear.Color );
        m_CmdList->ClearBoundRenderTargets( 1, &clear );
    }
    if ( haveDepth )  // reversed-Z: clear to 0.0; unbound below 100% render scale, then a plain clear
        m_CmdList->ClearBoundDepthStencil( m_DepthBuffer.Get(), dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0 );

    // Bind the shader-visible SRV heap for this frame's 2D draws (descriptor tables reference it).
    Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
    m_CmdList->SetDescriptorHeaps( 1, heaps );

    ResizeUploadRings();
    TrimStagingPool();
    {
        using UploadPeaks::Ring;
        UploadPeaks::Note( Ring::UI, m_UIVertexBufferOffset, m_UIVertexBufferCapacity );
        UploadPeaks::Note( Ring::Lines, m_LineVertexBufferOffset, m_LineVertexBufferCapacity );
        UploadPeaks::Note( Ring::Fx, m_FxVertexBufferOffset, m_FxVertexBufferCapacity );
        UploadPeaks::Note( Ring::VobInstances, m_VobInstanceBufferOffset, m_VobInstanceBufferCapacity );
        UploadPeaks::Note( Ring::Skeletal, m_SkeletalCBBufferOffset, m_SkeletalCBBufferCapacity );
        UploadPeaks::Note( Ring::Particles, m_ParticleInstanceBufferOffset, m_ParticleInstanceBufferCapacity );
        UploadPeaks::Note( Ring::Decals, m_DecalInstanceBufferOffset, m_DecalInstanceBufferCapacity );
        UploadPeaks::Note( Ring::WorldDraws, uint64_t( m_WorldDrawCount ) * sizeof( WorldDrawCommand ),
            uint64_t( kMaxWorldDrawCommands ) * sizeof( WorldDrawCommand ) );
        UploadPeaks::Note( Ring::VobDraws, uint64_t( m_VobDrawCount ) * sizeof( VobDrawCommand ),
            uint64_t( kMaxVobDrawCommands ) * sizeof( VobDrawCommand ) );
    }
    // Reset the per-frame 2D vertex ring + VOB instance ring + default the viewport to the full backbuffer.
    m_UIVertexBufferOffset = 0;
    m_UIOverflowLogged = false;
    m_LineVertexBufferOffset = 0;
    m_LineOverflowLogged = false;
    m_FxVertexBufferOffset = 0;
    m_FxOverflowLogged = false;
    std::fill( std::begin( m_RingNoted ), std::end( m_RingNoted ), 0u );
    m_VobInstanceBufferOffset = 0;
    m_VobInstanceOverflowLogged = false;
    // The shadow ring has no shared cursor to reset (each slot's cursor is local to its UploadVobs call), just
    // the per-slot warn-once flags.
    for ( bool& logged : m_ShadowInstanceOverflowLogged ) logged = false;
    m_SkeletalCBBufferOffset = 0;
    m_SkeletalCBOverflowLogged = false;
    m_ParticleInstanceBufferOffset = 0;
    m_ParticleInstanceOverflowLogged = false;
    m_DecalInstanceBufferOffset = 0;
    m_DecalInstanceOverflowLogged = false;
    m_LightOverflowLogged = false;   // light buffer is rebuilt from 0 each frame in BuildFrameLightBuffer
    // Pick up an ImGui roughness change once, here, so every command builder this frame — including the
    // cascade builds running on worker threads — reads the same slot.
    RefreshDefaultOrmSlot();
    if ( !Engine::GAPI->IsGamePaused() )
        UpdateWindAnimation( m_WindBuffer );   // advances windDir/globalTime; DrawVobsInstanced fills min/maxHeight/playerPos
    m_CurrentTexture = nullptr;
    // NATIVE size: default viewport for the 2D/UI path, which draws onto the already-upscaled display
    // target. Every 3D pass sets its own render-res viewport.
    m_CurrentViewport = { 0.0f, 0.0f, static_cast<float>( m_BackbufferResolution.x ), static_cast<float>( m_BackbufferResolution.y ), 0.0f, 1.0f };
    m_CurrentScissor = { 0, 0, m_BackbufferResolution.x, m_BackbufferResolution.y };

    ApplyZViewModeIfChanged( m_BackbufferResolution );

    m_OpaqueSceneCapturedThisFrame = false;
    m_SsrGatedThisFrame = false;
    m_WaterVisibilityTested = false;
    m_WaterModesReady = false;
    m_FrameOpen = true;
    // Wading/swimming characters since the last frame -> this frame's ripple sources (D3D12WaterRipples)
    WaterWakes::Update( Engine::GAPI->GetPreviousFrameTimeSec(), Engine::GAPI->GetCameraPosition() );
    // Footprints and actor snow/wetness (SnowTracks.h): before the skeletal instance records take the actor values
    SnowTracks::Update();

    // Meshes last frame's late passes (ghosts, item previews, point cubes) met for the first time. No recorder
    // thread runs at this point, which is what the arenas' lock-free Find needs.
    m_SkelArena->Flush( this );
    m_AttachArena->Flush( this );

    // First menu frame without a backdrop: keep the last world image in it, or render the world once when there is none.
    if ( menuFrame && !m_MenuBackdropValid && !m_MenuBackdropTried && m_SceneEnabled && !m_OffFrame ) {
        if ( IsWorldFrozen() && Engine::GAPI->GetLoadedWorldInfo() && Engine::GAPI->GetLoadedWorldInfo()->MainWorld
            && EnsureMenuBackdrop() ) {
            m_MenuBackdropTried = true;   // once per pause, even if the render bails out
            m_MenuBackdropCapture = true;
            if ( m_WorldImageReady ) {
                ShowWorldImage();
            } else {
                m_PresentPending = false;
                ZenGinVobToggleScope vobToggles;
                OnStartWorldRendering();
            }
            m_MenuBackdropCapture = false;
            m_MenuBackdropWorld = m_WorldDraws;
        }
    }
    return XR_SUCCESS;
}


GraphicsEventRecord D3D12GraphicsEngine::RecordGraphicsEvent( GraphicsEventName region ) {
    // Present closes the list and the next OnBeginFrame resets it; a scope ending in between is dropped.
    if ( !m_FrameOpen || !m_CmdList ) return GraphicsEventRecord{};
    m_CmdList.Get()->BeginEvent( region.wide, static_cast<UINT>( region.len_wide ), region.narrow );
    return GraphicsEventRecord( this, []( void* context ) {
        D3D12GraphicsEngine* engine = static_cast<D3D12GraphicsEngine*>( context );
        if ( engine->m_FrameOpen && engine->m_CmdList ) engine->m_CmdList.Get()->EndEvent();
        else PopDXMarkerSlot();
    } );
}

XRESULT D3D12GraphicsEngine::OnEndFrame() {
    if ( !m_SwapChainReady || !m_FrameOpen ) return XR_SUCCESS;
    {
        DX_ZONE( m_CmdList.Get(), "UI 2D flush (end of frame)" );
        FlushUI2D();
    }
    if ( m_SaveScreenshotNextFrame ) {
        m_SaveScreenshotNextFrame = false;
        SaveScreenshot();
    }
    Present();
    m_FrameOpen = false;
    m_PresentPending = false;
    TracyD3D12CollectHere

    if ( !g_MainLoopFramePacingInstalled ) {
        FrameLimiterEndFrame();
    }
    PausedFrameLimiterEndFrame();
    Engine::GAPI->OnEndFrame();

    return XR_SUCCESS;
}


void D3D12GraphicsEngine::BeginOffFrameRender() {
    if ( !m_SwapChainReady || m_FrameOpen ) return;
    m_OffFrame = SUCCEEDED( OpenFrame() ) && m_FrameOpen;
    // No world pass will run for this capture, but EndOffFrameRender presents: put the image back on the cleared target.
    if ( m_OffFrame && m_WorldImageReady ) ShowWorldImage();
}

void D3D12GraphicsEngine::EndOffFrameRender() {
    if ( !m_OffFrame ) return;
    m_OffFrame = false;
    FlushUI2D();
    Present();
    m_FrameOpen = false;
    m_PresentPending = false;
}


static const wchar_t* GetOpName( D3D12_AUTO_BREADCRUMB_OP op ) {
    switch ( op ) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return L"SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return L"BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return L"EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return L"DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return L"DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return L"ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return L"Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return L"CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return L"CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return L"CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return L"CopyTiles";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return L"ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return L"ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return L"ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return L"ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return L"ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return L"ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return L"Present";
    case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE: return L"BuildRaytracingAccelerationStructure";
    case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: return L"EmitRaytracingAccelerationStructurePostBuildInfo";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE: return L"CopyRaytracingAccelerationStructure";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: return L"DispatchRays";
    case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: return L"InitializeMetaCommand";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: return L"ExecuteMetaCommand";
    case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION: return L"EstimateMotion";
    case D3D12_AUTO_BREADCRUMB_OP_BARRIER: return L"EnhancedBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return L"ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: return L"AtomicCopyBufferUINT";
    case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64: return L"AtomicCopyBufferUINT64";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: return L"ResolveSubresourceRegion";
    case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return L"WriteBufferImmediate";
    case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1: return L"SetPipelineState1";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return L"DispatchMesh";
    case D3D12_AUTO_BREADCRUMB_OP_BEGIN_COMMAND_LIST: return L"BeginCommandList";
    default: return L"Unknown D3D12 Command";
    }
}


static const wchar_t* SafeWideString( const wchar_t* str ) {
    return str ? str : L"[Unnamed Object]";
}


// Logs one command list's slice around its first unfinished op, with DRED's BeginEvent scope path if it has one.
static void PrintActiveNode( const D3D12_AUTO_BREADCRUMB_NODE1* node, UINT completed ) {
    constexpr UINT kOpsBefore = 12, kOpsAfter = 4;
    std::unordered_map<UINT, const wchar_t*> contexts;
    for ( UINT c = 0; c < node->BreadcrumbContextsCount; ++c )
        contexts[node->pBreadcrumbContexts[c].BreadcrumbIndex] = node->pBreadcrumbContexts[c].pContextString;

    std::vector<std::wstring> scope;
    const UINT first = completed > kOpsBefore ? completed - kOpsBefore : 0;
    const UINT last = std::min( node->BreadcrumbCount, completed + kOpsAfter + 1 );
    for ( UINT i = 0; i < last; ++i ) {
        const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
        const auto ctx = contexts.find( i );
        if ( op == D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT )
            scope.emplace_back( ctx != contexts.end() && ctx->second ? ctx->second : L"?" );
        if ( i >= first ) {
            std::wstring path;
            for ( const std::wstring& s : scope ) path.append( path.empty() ? L"" : L" > " ).append( s );
            if ( op == D3D12_AUTO_BREADCRUMB_OP_SETMARKER && ctx != contexts.end() && ctx->second )
                path.append( L" : " ).append( ctx->second );
            // DRED fills contexts only for some marker encodings; without them the GPU scope lines below name the pass.
            Logging::Err( "  {} #{:<4} {:<24}{}{}", i == completed ? ">>" : ( i < completed ? "  " : " ." ), i,
                Toolbox::ToMultiByte( GetOpName( op ) ), contexts.empty() ? "" : " [" + Toolbox::ToMultiByte( path ) + "]",
                i == completed ? "   <-- first unfinished op" : "" );
        }
        if ( op == D3D12_AUTO_BREADCRUMB_OP_ENDEVENT && !scope.empty() ) scope.pop_back();
    }
}


// Lists run in submission order: DONE lists finished, QUEUED ones never started (waiting behind the fault),
// the ACTIVE one started and did not finish — that is where the GPU died.
static void PrintBreadcrumbs( const D3D12_AUTO_BREADCRUMB_NODE1* head ) {
    const D3D12_AUTO_BREADCRUMB_NODE1* culprit = nullptr;
    const D3D12_AUTO_BREADCRUMB_NODE1* firstQueued = nullptr;
    UINT index = 0;
    for ( const auto* node = head; node; node = node->pNext, ++index ) {
        const UINT completed = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
        const char* status = completed >= node->BreadcrumbCount ? "done" : ( completed == 0 ? "queued" : "ACTIVE" );
        if ( !culprit && completed > 0 && completed < node->BreadcrumbCount ) culprit = node;
        if ( !firstQueued && completed == 0 && node->BreadcrumbCount > 0 ) firstQueued = node;
        Logging::Inf( "D3D12 DRED list {:>2}: {:<6} {}/{} ops  list \"{}\" on queue \"{}\"", index, status, completed,
            node->BreadcrumbCount, Toolbox::ToMultiByte( SafeWideString( node->pCommandListDebugNameW ) ),
            Toolbox::ToMultiByte( SafeWideString( node->pCommandQueueDebugNameW ) ) );
    }

    // No partially-finished list: the fault hit the first op of the oldest list that never reported progress.
    const auto* target = culprit ? culprit : firstQueued;
    if ( !target ) {
        Logging::Wrn( "D3D12 DRED: every outstanding list completed; the fault was outside recorded work (e.g. Present)." );
        return;
    }
    const UINT completed = target->pLastBreadcrumbValue ? *target->pLastBreadcrumbValue : 0;
    Logging::Err( "D3D12 DRED: GPU stopped in list \"{}\" at op #{} ({}){}:",
        Toolbox::ToMultiByte( SafeWideString( target->pCommandListDebugNameW ) ), completed,
        Toolbox::ToMultiByte( GetOpName( target->pCommandHistory[completed] ) ),
        culprit ? "" : " — no list was mid-way, so this is a best guess" );
    PrintActiveNode( target, completed );
}


static void PrintGpuScopeMarkers();

static void DiagnoseErrors(ID3D12Device* device) {
    // Auto-breadcrumbs + context are FORCED_ON unconditionally; page-fault data only in DEBUG_D3D11 builds.
    ComPtr<ID3D12DeviceRemovedExtendedData1> pRemovedExtendedData;
    if ( !device || FAILED( device->QueryInterface( IID_PPV_ARGS( pRemovedExtendedData.ReleaseAndGetAddressOf() ) ) ) ) {
        Logging::Wrn( "D3D12 DiagnoseErrors: ID3D12DeviceRemovedExtendedData1 unavailable, no breadcrumbs to dump." );
        return;
    }

    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 output;
    if ( SUCCEEDED( pRemovedExtendedData->GetAutoBreadcrumbsOutput1( &output ) ) ) {
        if ( !output.pHeadAutoBreadcrumbNode )
            Logging::Wrn( "D3D12 DiagnoseErrors: DRED reports no outstanding command lists (breadcrumbs not enabled for this device?)." );
        PrintBreadcrumbs( output.pHeadAutoBreadcrumbNode );
    } else {
        Logging::Wrn( "D3D12 DiagnoseErrors: GetAutoBreadcrumbsOutput1 failed, no breadcrumbs to dump." );
    }

    PrintGpuScopeMarkers();

    // Only populated when page-fault tracking is on (DEBUG_D3D11 builds); otherwise VA is 0 and nothing prints.
    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault = {};
    if ( SUCCEEDED( pRemovedExtendedData->GetPageFaultAllocationOutput1( &fault ) ) && fault.PageFaultVA ) {
        Logging::Err( "D3D12 DRED page fault at GPU VA 0x{:016X}.", fault.PageFaultVA );
        auto dumpNodes = []( const char* label, const D3D12_DRED_ALLOCATION_NODE1* node ) {
            for ( ; node; node = node->pNext )
                Logging::Err( "  {}: {}", label, node->ObjectNameW ? Toolbox::ToMultiByte( node->ObjectNameW )
                    : ( node->ObjectNameA ? node->ObjectNameA : "<unnamed>" ) );
            };
        dumpNodes( "existing allocation at VA", fault.pHeadExistingAllocationNode );
        dumpNodes( "recently freed allocation at VA", fault.pHeadRecentFreedAllocationNode );
    }
}


void D3D12GraphicsEngine::InitGpuScopeMarkers() {
    // Memory we own (not a D3D12 heap), so it stays readable after the device is removed.
    constexpr SIZE_T kBytes = 64 * 1024;
    static_assert( GpuScopeMarkers::kSlots * sizeof( UINT ) <= kBytes );
    ComPtr<ID3D12Device3> device3;
    if ( FAILED( D3D12Rhi::NativeDevice( m_Rhi.Get() )->QueryInterface( IID_PPV_ARGS( device3.GetAddressOf() ) ) ) ) return;
    void* memory = VirtualAlloc( nullptr, kBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE );
    if ( !memory ) return;

    ComPtr<ID3D12Heap> heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    HRESULT hr = device3->OpenExistingHeapFromAddress( memory, IID_PPV_ARGS( heap.GetAddressOf() ) );
    if ( SUCCEEDED( hr ) )
        hr = device3->CreatePlacedResource( heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS( g_GpuScopeMarkers.Buffer.ReleaseAndGetAddressOf() ) );
    if ( FAILED( hr ) ) {
        Logging::Wrn( "D3D12: GPU scope markers unavailable (0x{:08X}); crash logs will lack scope names.", static_cast<uint32_t>( hr ) );
        VirtualFree( memory, 0, MEM_RELEASE );
        return;
    }
    g_GpuScopeMarkers.Buffer->SetName( L"GpuScopeMarkers" );
    g_GpuScopeMarkers.Cpu = static_cast<volatile UINT*>( memory );
    g_GpuScopeMarkers.Va = g_GpuScopeMarkers.Buffer->GetGPUVirtualAddress();
}


// Scopes whose MARKER_IN landed but whose MARKER_OUT did not: what the GPU was inside when it stopped.
static void PrintGpuScopeMarkers() {
    const GpuScopeMarkers& m = g_GpuScopeMarkers;
    if ( !m.Va ) return;
    constexpr UINT kWindow = 4096;   // only the most recent markers; older ring slots may hold stale values
    constexpr UINT kCompletedShown = 6;
    const UINT next = m.Next.load();
    const UINT count = std::min( next, kWindow );

    std::vector<UINT> open, completed;
    for ( UINT n = next - count; n != next; ++n ) {
        const UINT slot = n % GpuScopeMarkers::kSlots;
        if ( m.Cpu[slot] == 1 ) open.push_back( slot );
        else if ( m.Cpu[slot] == 2 ) completed.push_back( slot );
    }
    auto name = [&]( UINT slot ) { return Toolbox::ToMultiByte( m.Names[slot] ? m.Names[slot] : L"?" ); };

    const size_t firstShown = completed.size() > kCompletedShown ? completed.size() - kCompletedShown : 0;
    for ( size_t i = firstShown; i < completed.size(); ++i )
        Logging::Inf( "D3D12 GPU scope finished:     {}", name( completed[i] ) );
    if ( open.empty() ) {
        Logging::Wrn( "D3D12 GPU scope: none open — the GPU stopped outside any marker (or after the last one above)." );
        return;
    }
    for ( UINT slot : open )
        Logging::Err( "D3D12 GPU scope STILL OPEN:   {}", name( slot ) );
}


void D3D12GraphicsEngine::LogAddressSpace( const char* stage, bool hostMemory ) {
    const AddressSpace::Usage u = AddressSpace::Query();
    Logging::Inf( "Address space {}: {} MiB free, largest free block {} MiB (of {} MiB).", stage,
        AddressSpace::Mib( u.FreeBytes ), AddressSpace::Mib( u.LargestFree ), AddressSpace::Mib( u.TotalBytes ) );
    m_AddressSpaceLowWater = std::min( m_AddressSpaceLowWater, u.FreeBytes );
    if ( hostMemory && m_Api == Rhi::Backend::Vulkan ) VulkanRhi::LogHostMemory( m_Rhi.Get(), stage );
}


void D3D12GraphicsEngine::PollAddressSpace() {
    // A 32-bit process that runs out of address space inside the graphics driver often dies without an error
    // (a lost device, or the process just ends). A line each time the free space reaches a new low, 128 MiB
    // further down, shows in any player's log how close the session came and when.
    constexpr uint64_t kStep = 128ull << 20;
    constexpr uint64_t kLowWarning = 384ull << 20;
    if ( ++m_AddressSpacePollFrame % 30 != 0 ) return;
    const uint64_t freeBytes = AddressSpace::FreeBytesCheap();
    if ( !freeBytes || freeBytes + kStep > m_AddressSpaceLowWater ) return;
    const AddressSpace::Usage u = AddressSpace::Query();
    m_AddressSpaceLowWater = u.FreeBytes;
    if ( u.FreeBytes < kLowWarning )
        Logging::Wrn( "Address space low: {} MiB free, largest free block {} MiB. The game may crash; lower the resolution, "
            "render scale or texture quality.", AddressSpace::Mib( u.FreeBytes ), AddressSpace::Mib( u.LargestFree ) );
    else
        Logging::Inf( "Address space new low: {} MiB free, largest free block {} MiB.", AddressSpace::Mib( u.FreeBytes ),
            AddressSpace::Mib( u.LargestFree ) );
    if ( m_Api == Rhi::Backend::Vulkan ) VulkanRhi::LogHostMemory( m_Rhi.Get(), "at the new low" );
}


void D3D12GraphicsEngine::HandleDeviceRemoved( HRESULT removedReason, const char* context ) {
    // Best-effort: the device may itself be in a state where this queries nothing, but DiagnoseErrors
    // handles that (logs and returns) rather than crashing here on top of the original failure.
    if ( m_Api == Rhi::Backend::D3D12 && m_Rhi->GetCaps().NativeAccess ) DiagnoseErrors( D3D12Rhi::NativeDevice( m_Rhi.Get() ) );

    const bool vulkan = m_Api == Rhi::Backend::Vulkan;
    LogAddressSpace( "at device removal" );
    auto msg = std::format( "{} device removed at {} (reason: 0x{:08X}). See Log.txt for GPU breadcrumbs.",
        vulkan ? "Vulkan" : "D3D12", context, static_cast<uint32_t>( removedReason ) );
    Logging::Wrn( "{}", msg.c_str() );
    // An automation run is unattended and its window never activates: a modal box would sit there invisibly, and
    // its message loop would keep serving automation commands against the dead device (each answering OK) while
    // exit() never runs. Log and leave instead, so the driver sees the process end.
    if ( !AutomationInput::IsActive() )
        MessageBoxA( NULL, msg.c_str(), vulkan ? "GD3D11 (Vulkan): Device Removed" : "GD3D11 (DX12): Device Removed", MB_OK );
    exit( removedReason );
}

XRESULT D3D12GraphicsEngine::Present() {
    if ( !m_SwapChainReady || !m_FrameOpen ) return XR_SUCCESS;
    if ( RenderHostClient::Requested() ) RenderHostClient::LogStats();

    // Publish this frame's state-cache tally into the shared stats block the ImGui overlay reads
    // ("StateChanges"). Issued = binds that actually reached the driver, across the main list and every
    // shadow-recording list; the filtered count is what the cache saved. Written here, immediately before
    // the overlay draws, because GothicAPI::OnWorldUpdate zeroes RendererInfo at the top of each frame.
    {
        UINT issued = m_CmdList.GetStats().Issued;
        UINT filtered = m_CmdList.GetStats().Filtered;
        for ( UINT s = 0; s < kShadowRecordSlots; ++s ) {
            issued += m_ShadowCmdLists[s][m_FrameIndex].GetStats().Issued;
            filtered += m_ShadowCmdLists[s][m_FrameIndex].GetStats().Filtered;
        }
        GothicRendererInfo& info = Engine::GAPI->GetRendererState().RendererInfo;
        info.StateChanges = issued;
        info.FramePipelineStates = filtered;   // "SC_PipelineStates" row — redundant binds dropped
    }

    // Brightness/contrast over the finished image (scene + Gothic's 2D UI/HUD), before the ImGui overlay —
    // the same point D3D11 applies it. No-op at the default 1.0/1.0.
    {
        DX_ZONE( m_CmdList.Get(), "Display gamma correction" );
        ApplyDisplayGammaCorrection();
    }

    // Draw the ImGui overlay last, on top of the 2D UI, while the backbuffer is still a render target.
    // The SRV heap is bound (OnBeginFrame); re-bind the RTV defensively in case a draw changed it.
    if ( Engine::ImGuiHandle && Engine::ImGuiHandle->Initiated ) {
        TracyD3D12ZoneCGX( m_CmdList.Get(), "ImGui" );
        DX_ZONE( m_CmdList.Get(), "ImGui" );
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();
        m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
        if ( m_Api == Rhi::Backend::Vulkan ) {
            VkCommandBuffer_T* cmd = VulkanRhi::BeginNativeRendering( m_CmdList.Get() );
            std::lock_guard<std::mutex> lock( VulkanRhi::QueueMutex( m_Rhi.Get() ) );   // imgui_impl_vulkan submits texture uploads itself
            Engine::ImGuiHandle->RenderLoopVulkan( cmd );
            VulkanRhi::EndNativeRendering( m_CmdList.Get() );
        } else if ( !m_Rhi->GetCaps().NativeAccess ) {
            Engine::ImGuiHandle->RenderLoopRhi( m_CmdList );
        } else {
            Engine::ImGuiHandle->RenderLoopD3D12( D3D12Rhi::Native( m_CmdList.Get() ) );
        }
        // imgui_impl_dx12 records on the RAW list: its own PSO, root signature, descriptor heaps, RTV,
        // viewport, scissor, topology, blend factor and vertex/index buffers. The state cache cannot see
        // any of it, so drop the whole shadow — this is the one place in the backend that goes behind it.
        m_CmdList.InvalidateAll();
    }

    // With real HDR output the frame so far lives in the FP16 display buffer; this is the one pass that turns
    // it into the ST.2084 signal the swapchain scans out. No-op in SDR (the display target IS the backbuffer).
    EncodeHdrDisplayToBackBuffer();

    m_CmdList->TransitionBarrier( m_BackBuffers[m_BackBufferIndex].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT );

    // Submit any batched texture/buffer uploads accumulated this frame and insert the single
    // copy->direct cross-queue wait BEFORE the frame's graphics execute, so everything sampled below
    // is ready. Cheap no-op when nothing was cached in.
    {
        DX_ZONE( m_CmdList.Get(), "Texture upload flush (end of frame)" );
        FlushTextureUploads();
    }
    if ( m_GpuTimers ) {
        m_GpuTimers->EndRoot( m_CmdList, m_GpuFrameZone );
        m_GpuTimers->Resolve( m_CmdList );
    }

    if ( FAILED( m_CmdList->Close() ) ) return XR_FAILED;

    // Close the cleanup ordinal for this frame BEFORE its fence signal: from here on any QueueCleanupJob
    // (render thread or worker) belongs to the next frame.
    const UINT64 frameFenceValue = m_FenceValues[m_FrameIndex];
    if ( frameFenceValue <= m_LastDirectSignal.load() ) {
        // The slot's wait three frames from now would not wait for this frame (see WaitForGpuIdle).
        static bool logged = false;
        if ( !std::exchange( logged, true ) )
            Logging::Wrn( "D3D12: frame fence value {} was already signalled (last {}); frame slots may be reused too early.",
                frameFenceValue, m_LastDirectSignal.load() );
    }
    uint64_t submittedOrdinal = 0;
    {
        std::lock_guard<std::mutex> lock( m_CleanupMutex );
        submittedOrdinal = m_CleanupFrameOrdinal++;
    }
    // Signalled with the execute (one submit on Vulkan) rather than after Present, which queues no GPU work of ours.
    Rhi::CommandList* lists[kMaxDeferredLists + 1];
    UINT listCount = TakeDeferredLists( lists, kMaxDeferredLists );
    lists[listCount++] = m_CmdList.Get();
    NoteGpuHeadroom();   // before the signal below, so it still asks about the PREVIOUS frame
    WaitPreviousFrameIfSerialized();
    NoteRingWrites();
    m_Rhi->GetDirectQueue()->ExecuteCommandListsAndSignal( listCount, lists, m_Fence.Get(), frameFenceValue );
    m_LastDirectSignal.store( frameFenceValue );

    const bool vsync = Engine::GAPI->GetRendererState().RendererSettings.EnableVSync
        && !Engine::GAPI->IsInSavingLoadingState();
    const UINT syncInterval = vsync ? 1 : 0;

    UINT presentFlags = 0;
    if (!vsync && m_TearingSupported) {
        presentFlags |= DXGI_PRESENT_ALLOW_TEARING;
    }
    
    HRESULT hr;
    {
        const D3D12CpuTimerScope cpuPresent( "swapchain present" );
        hr = m_SwapChain->Present( syncInterval, presentFlags );
    }
    if ( FAILED( hr ) ) {
        auto r = static_cast<uint32_t>(hr);
        if ( hr == DXGI_ERROR_DEVICE_REMOVED) {
            auto removedReason = m_Rhi->GetDeviceRemovedReason();
            HandleDeviceRemoved( removedReason, "Present" ); // [[noreturn]]
        } else {
            auto msg = std::format( "D3D12 Present failed (0x{:08X})", r );
            Logging::Wrn( "D3D12 Present failed (0x{:x}).", r );
            if ( !AutomationInput::IsActive() ) MessageBoxA( NULL, msg.c_str(), "GD3D11 (DX12): Error", MB_OK );
        }
        exit( hr );
        return XR_FAILED;
    }

    // The first presented frame shows the (until now hidden) window.
    OnOutputPresented();
    PollAddressSpace();

    MoveToNextFrame( frameFenceValue, submittedOrdinal );
    return XR_SUCCESS;
}


void D3D12GraphicsEngine::WaitPreviousFrameIfSerialized() {
    // m_LastDirectSignal only moves at frame-end submits (and FlushCommandListSync), so this is the previous frame.
    if ( m_SerializeSubmits ) WaitOnFrameFence( m_LastDirectSignal.load(), "previous frame before submit" );
}


bool D3D12GraphicsEngine::WaitOnFrameFence( UINT64 value, const char* site ) {
    if ( !m_Fence || !m_FenceEvent ) return false;
    if ( m_Fence->GetCompletedValue() >= value ) return true;
    if ( FAILED( m_Fence->SetEventOnCompletion( value, m_FenceEvent ) ) ) return false;
    const D3D12CpuTimerScope wait( "wait frame fence" );
    const RenderHostClient::WaitScope hostWait( RenderHostClient::WAIT_GPU );

    // The registration stays armed across a timed-out wait, so re-waiting on the same event is legal and
    // loses no wakeup. See the header for why this must never be an INFINITE wait.
    for ( UINT round = 1; ; ++round ) {
        if ( WaitForSingleObject( m_FenceEvent, kFenceWaitTimeoutMs ) == WAIT_OBJECT_0 )
            return true;

        const HRESULT removedReason = m_Rhi ? m_Rhi->GetDeviceRemovedReason() : E_FAIL;

        UINT64 copyPending = 0, copyDone = 0;
        {
            std::lock_guard<std::mutex> lock( m_CopyQueueMutex );
            copyPending = m_CopyFenceValue;
            copyDone = m_CopyFence ? m_CopyFence->GetCompletedValue() : 0;
        }

        Logging::Wrn( "D3D12: {} has been waiting {}s for frame fence {} (completed {}). Copy fence: {}/{}{}. Device removed reason: 0x{:x}.",
            site, ( round * kFenceWaitTimeoutMs ) / 1000, value, m_Fence->GetCompletedValue(), copyDone, copyPending, ( copyDone < copyPending ? " (direct queue is blocked on the copy queue)" : "" ), static_cast<uint32_t>( removedReason ) );

        if ( FAILED( removedReason ) ) {
            // The fence can no longer advance — waiting more only extends the freeze. Diagnose + terminate
            // here rather than returning false: every caller of WaitOnFrameFence ignores that return value
            // and would otherwise carry on resetting allocators/lists against a dead device.
            Logging::Wrn( "D3D12: giving up on frame fence {} — the device is gone.", value );
            HandleDeviceRemoved( removedReason, site ); // [[noreturn]]
        }
    }
}


void D3D12GraphicsEngine::MoveToNextFrame( UINT64 currentFenceValue, uint64_t submittedOrdinal ) {
    // Frame slots cycle on their own; the swapchain image is tracked separately (Vulkan may acquire out of order).
    m_FrameIndex = ( m_FrameIndex + 1 ) % kBackBufferCount;
    m_BackBufferIndex = m_SwapChain->GetCurrentBackBufferIndex();

    WaitOnFrameFence( m_FenceValues[m_FrameIndex], "MoveToNextFrame" );
    // Strictly above everything signalled so far (a WaitForGpuIdle/FlushCommandListSync between the submit and
    // here may have signalled past currentFenceValue): a value the fence already reached would make the wait three
    // frames from now return while this frame is still on the GPU.
    m_FenceValues[m_FrameIndex] = std::max( currentFenceValue, m_LastDirectSignal.load() ) + 1;

    // The fence we just waited on is the one the frame that last used this back-buffer index signalled,
    // i.e. ordinal (submitted - (kBackBufferCount-1)). Every job queued in that frame or earlier is now
    // safe to run; anything newer stays queued.
    const uint64_t retiredOrdinal = ( submittedOrdinal >= kBackBufferCount )
        ? submittedOrdinal - ( kBackBufferCount - 1 ) : 0;

    // Move the due jobs out under the lock, then run them unlocked — a job (e.g.
    // QueueSrvResourceForRelease's) can itself lock other mutexes (m_SrvHeapMutex), and a worker thread
    // may be concurrently pushing into m_PendingCleanupJobs via QueueCleanupJob.
    std::vector<std::move_only_function<void()>> jobs;
    {
        std::lock_guard<std::mutex> lock( m_CleanupMutex );
        // Ordinals are assigned under this same lock, so the deque is (near-)sorted; a racing worker can
        // only ever file a LOWER ordinal behind a higher one, which just costs that job one more frame.
        while ( !m_PendingCleanupJobs.empty() && m_PendingCleanupJobs.front().FrameOrdinal <= retiredOrdinal ) {
            jobs.emplace_back( std::move( m_PendingCleanupJobs.front().Job ) );
            m_PendingCleanupJobs.pop_front();
        }
    }
    for ( auto& cleanupCallback : jobs ) {
        if ( cleanupCallback ) cleanupCallback(); // Calls FreeSrvSlot() and drops the captured ComPtrs
    }

    m_TexturePool.GiveTick();
}


void D3D12GraphicsEngine::WaitForGpuIdle() {
    if ( !m_Fence || !m_Rhi ) return;

    // Submit any still-open upload batch first, so its copies are actually queued before we wait on
    // the copy fence below (an un-flushed batch has recorded copies that were never signaled).
    FlushTextureUploads();

    if ( m_CopyFence && m_CopyFenceEvent ) {
        const UINT64 copyFenceValue = m_CopyFenceValue;
        if ( copyFenceValue > 0 && m_CopyFence->GetCompletedValue() < copyFenceValue ) {
            m_CopyFence->SetEventOnCompletion( copyFenceValue, m_CopyFenceEvent );
            WaitForSingleObject( m_CopyFenceEvent, INFINITE );
        }
    }

    // Calculate a "one-off" future value beyond all active frames.
    // This avoids colliding with any m_FenceValues currently in flight.
    UINT64 completedValue = m_Fence->GetCompletedValue();
    UINT64 idleValue = completedValue + 1;

    // Scan all active frames to ensure we choose a value strictly greater 
    // than any pending fence signals.
    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( m_FenceValues[i] >= idleValue ) {
            idleValue = m_FenceValues[i] + 1;
        }
    }

    // Queue the signal command on the GPU timeline.
    // Because GPU execution is sequential, this milestone is only reached 
    // when ALL work previously queued has finished.
    if ( FAILED( m_Rhi->GetDirectQueue()->Signal( m_Fence.Get(), idleValue ) ) ) return;
    m_LastDirectSignal.store( idleValue );

    // Perform a CPU wait using a transient local event.
    if ( m_Fence->GetCompletedValue() < idleValue ) {
        // Create an anonymous, auto-reset event
        HANDLE eventHandle = CreateEventEx( nullptr, nullptr, 0, EVENT_ALL_ACCESS );
        if ( eventHandle ) {
            m_Fence->SetEventOnCompletion( idleValue, eventHandle );
            WaitForSingleObject( eventHandle, INFINITE );
            CloseHandle( eventHandle );
        }
    }

    // Update our CPU-side trackers so they know the GPU is completely caught up: the other slots need no more wait.
    // The open frame must signal a NEW value, though. It used to get idleValue too, which the fence has already
    // reached, so the slot's next MoveToNextFrame wait returned at once while this frame was still executing: on a
    // GPU-bound machine the frame three later reset its allocator and rewrote its rings (skin jobs, bone palettes)
    // under the running GPU, and the next shader reload / settings change hung the device (DRED in "Compute skinning").
    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        m_FenceValues[i] = idleValue;
    }
    m_FenceValues[m_FrameIndex] = idleValue + 1;
}


void D3D12GraphicsEngine::FlushCommandListSync() {
    // Closes + submits whatever is currently recorded in m_CmdList and blocks until the GPU has consumed
    // it, then Resets the SAME per-frame allocator/list so recording can continue. This is NOT the normal
    // once-per-frame Close/Execute in Present() (no PRESENT transition, no MoveToNextFrame/frame-index
    // advance) — it exists solely for GetBackbufferData, which must synchronously read pixels back mid-
    // frame (Gothic's savegame-thumbnail Lock() fires before this frame's own Present).
    if ( !m_CmdList || !m_Fence || !m_Rhi ) return;

    // Ensure any batched uploads recorded before this mid-frame sync are submitted + waited-on, so the
    // pixels read back here reflect textures cached in this frame.
    FlushTextureUploads();

    if ( FAILED( m_CmdList->Close() ) ) return;

    Rhi::CommandList* lists[kMaxDeferredLists + 1];
    UINT listCount = TakeDeferredLists( lists, kMaxDeferredLists );
    lists[listCount++] = m_CmdList.Get();
    const UINT64 waitValue = ++m_FenceValues[m_FrameIndex];
    NoteRingWrites();
    if ( SUCCEEDED( m_Rhi->GetDirectQueue()->ExecuteCommandListsAndSignal( listCount, lists, m_Fence.Get(), waitValue ) ) ) {
        m_LastDirectSignal.store( waitValue );
        WaitOnFrameFence( waitValue, "FlushCommandListSync" );
    }
    // The rest of the frame signals at Present: it needs a value of its own (see WaitForGpuIdle).
    m_FenceValues[m_FrameIndex] = std::max( waitValue, m_LastDirectSignal.load() ) + 1;

    m_CmdAllocators[m_FrameIndex]->Reset();
    m_CmdList->Reset( m_CmdAllocators[m_FrameIndex].Get(), nullptr );
}


bool D3D12GraphicsEngine::CreateShadowRecordCommandLists() {
    // Allocator + list pair per (recording slot x frame-in-flight) for the deferred shadow-recording path. Two
    // hard D3D12 rules drive the 2D array: an allocator can back only ONE currently-recording list (so slots that
    // record concurrently need one each), and it may not be Reset while the GPU still consumes a list recorded
    // from it (so each frame-in-flight needs its own). Total = kShadowRecordSlots * kBackBufferCount allocators
    // (the CSM cascades plus the point-cube and rain-shadowmap passes), which is a handful of small VA
    // reservations — acceptable even under the 32-bit budget.
    Rhi::Device* device = m_Rhi.Get();
    if ( !device ) return false;

    for ( UINT c = 0; c < kShadowRecordSlots; ++c ) {
        for ( UINT i = 0; i < kBackBufferCount; ++i ) {
            if ( FAILED( device->CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE_DIRECT, m_ShadowCmdAllocators[c][i].ReleaseAndGetAddressOf() ) ) ) {
                Logging::Wrn( "D3D12: failed to create a shadow command allocator — deferred shadow recording disabled." );
                return false;
            }
            if ( FAILED( device->CreateCommandList( D3D12_COMMAND_LIST_TYPE_DIRECT,
                m_ShadowCmdAllocators[c][i].Get(), nullptr, m_ShadowCmdLists[c][i].ReleaseAndGetAddressOf() ) ) ) {
                Logging::Wrn( "D3D12: failed to create a shadow command list — deferred shadow recording disabled." );
                return false;
            }
            // CreateCommandList returns the list already open; close it so BeginShadowRecording's Reset is symmetric.
            wchar_t name[32];
            swprintf_s( name, L"Shadow%u[frame %u]", c, i );
            m_ShadowCmdLists[c][i].Get()->SetName( name );
            m_ShadowCmdLists[c][i]->Close();
        }
    }
    m_ShadowCmdListsReady = true;
    return true;
}


void D3D12GraphicsEngine::SubmitRecordedCommandsAndReopen( Rhi::CommandList* const* after, UINT afterCount ) {
    // Closes + submits m_CmdList and immediately reopens it on the SAME frame allocator. Unlike
    // FlushCommandListSync there is NO fence wait and NO allocator Reset: resetting the allocator would pull
    // the memory out from under the list we just submitted, and waiting would defeat the point. Recording new
    // commands into an allocator whose previously-closed list is still in flight is explicitly legal — only one
    // list at a time may RECORD from it.
    //
    // Everything the command list itself carries as state (descriptor heaps, render targets, viewport, PSO,
    // root signature) is lost across Reset; the caller is responsible for re-establishing what it needs. The
    // shader-visible SRV heap is re-bound here because literally every subsequent pass needs it.
    if ( !m_CmdList || !m_Rhi ) return;

    // Present() normally inserts the frame's single copy->direct cross-queue wait immediately before the one
    // graphics execute. Submitting graphics work EARLIER than that would let it sample textures whose copy-queue
    // upload hasn't landed, so flush here too (a no-op when nothing was cached in since the last flush) — the
    // wait then precedes both this batch and the cascade lists that follow it.
    FlushTextureUploads();
    // NVIDIA: no part of a frame may reach the GPU while the previous frame still runs (see m_SerializeSubmits).
    WaitPreviousFrameIfSerialized();

    // Deferred lists, then m_CmdList, then `after`, in one ExecuteCommandLists: every call boundary drains the GPU.
    Rhi::CommandList* lists[kMaxDeferredLists + 1 + kShadowRecordSlots];
    UINT count = TakeDeferredLists( lists, kMaxDeferredLists );
    const bool closed = SUCCEEDED( m_CmdList->Close() );
    if ( closed ) lists[count++] = m_CmdList.Get();
    for ( UINT i = 0; i < afterCount && count < std::size( lists ); ++i ) lists[count++] = after[i];
    if ( count ) {
        NoteRingWrites();
        const UINT64 splitValue = m_LastSplitSignal.load() + 1;
        if ( m_SplitFence && SUCCEEDED( m_Rhi->GetDirectQueue()->ExecuteCommandListsAndSignal( count, lists, m_SplitFence.Get(), splitValue ) ) )
            m_LastSplitSignal.store( splitValue );
        else if ( !m_SplitFence )
            m_Rhi->GetDirectQueue()->ExecuteCommandLists( count, lists );
    }
    if ( !closed ) return;

    if ( FAILED( m_CmdList->Reset( m_CmdAllocators[m_FrameIndex].Get(), nullptr ) ) ) return;

    if ( m_SrvHeap ) {
        Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
        m_CmdList->SetDescriptorHeaps( 1, heaps );
    }
}


void D3D12GraphicsEngine::DeferRecordedCommandsAndReopen( Rhi::CommandList* const* after, UINT afterCount ) {
    // One deferral per submit: the spare is the deferred list until then. Without a spare, submit now.
    if ( !m_CmdList || !m_CmdListSpare || m_DeferredListCount || 1 + afterCount > kMaxDeferredLists ) {
        SubmitRecordedCommandsAndReopen( after, afterCount );
        return;
    }
    if ( FAILED( m_CmdList->Close() ) ) {
        // Mirrors SubmitRecordedCommandsAndReopen: the failed list is lost, `after` still runs in order.
        for ( UINT i = 0; i < afterCount; ++i ) m_DeferredLists[m_DeferredListCount++] = after[i];
        return;
    }
    Microsoft::WRL::ComPtr<Rhi::CommandList> head = m_CmdList.Get();
    m_DeferredLists[m_DeferredListCount++] = head.Get();
    for ( UINT i = 0; i < afterCount; ++i ) m_DeferredLists[m_DeferredListCount++] = after[i];
    // Same allocator: a second list may record from it while the closed one waits for its submit.
    m_CmdList.Attach( m_CmdListSpare.Get() );
    m_CmdListSpare = head;
    if ( FAILED( m_CmdList.Reset( m_CmdAllocators[m_FrameIndex].Get(), nullptr ) ) ) return;
    if ( m_SrvHeap ) {
        Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
        m_CmdList->SetDescriptorHeaps( 1, heaps );
    }
}


UINT D3D12GraphicsEngine::TakeDeferredLists( Rhi::CommandList** out, UINT capacity ) {
    const UINT n = std::min( m_DeferredListCount, capacity );
    for ( UINT i = 0; i < n; ++i ) out[i] = m_DeferredLists[i];
    m_DeferredListCount = 0;
    return n;
}


D3D12_HEAP_TYPE D3D12GraphicsEngine::GpuReadRingHeap( GpuRing ring ) const {
    if ( m_Rhi->GetCaps().MirroredReads ) return D3D12_HEAP_TYPE_GPU_UPLOAD;
    const GothicRendererSettings& s = Engine::GAPI->GetRendererState().RendererSettings;
    bool wanted = false;
    switch ( ring ) {
    case GpuRing::Instances: wanted = s.UseGpuUploadRings; break;
    case GpuRing::Constants: wanted = s.UseGpuUploadConstants; break;
    case GpuRing::Vertices:  wanted = s.UseGpuUploadVertices; break;
    // Vulkan replays some ExecuteIndirect signatures on the CPU, which reads the arguments: never from ReBAR.
    case GpuRing::DrawArgs:  wanted = s.UseGpuUploadDrawArgs && m_Api == Rhi::Backend::D3D12; break;
    default: break;
    }
    return wanted && m_Rhi->GetCaps().GpuUploadHeap ? D3D12_HEAP_TYPE_GPU_UPLOAD : DefaultUploadHeapType;
}


HRESULT D3D12GraphicsEngine::CreateGpuReadRing( const D3D12_RESOURCE_DESC& desc, ComPtr<Rhi::Resource>& out, GpuRing ring ) {
    static constexpr const char* kNames[] = { "instance", "constant", "vertex", "draw-argument" };
    static std::atomic<bool> s_logged[static_cast<size_t>( GpuRing::Count )] = {};
    const size_t idx = static_cast<size_t>( ring );
    if ( GpuReadRingHeap( ring ) == D3D12_HEAP_TYPE_GPU_UPLOAD ) {
        const HRESULT hr = m_Rhi->CreateResource( D3D12_HEAP_TYPE_GPU_UPLOAD, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            out.ReleaseAndGetAddressOf(), 0 );
        if ( SUCCEEDED( hr ) ) {
            if ( ring != GpuRing::Constants ) out->NoteWrite( 0, 0 );
            if ( !m_Rhi->GetCaps().MirroredReads && !s_logged[idx].exchange( true ) ) Logging::Inf( "GPU upload: {} rings use GPU_UPLOAD (VRAM) memory.", kNames[idx] );
            return hr;
        }
        Logging::Wrn( "GPU upload: a GPU_UPLOAD {} ring failed to allocate (0x{:08X}); falling back to UPLOAD.",
            kNames[idx], static_cast<uint32_t>( hr ) );
    }
    return m_Rhi->CreateResource( DefaultUploadHeapType, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, out.ReleaseAndGetAddressOf(), 0 );
}


namespace {
    struct UploadRingInfo { UINT Initial, Max; GpuRing Class; const char* Name; };
    // Initial sizes are several times the busiest measured frame; caps are the old fixed sizes.
    constexpr UploadRingInfo kUploadRings[] = {
        { 1u << 20,   16u << 20, GpuRing::Vertices,  "UIVertexRing" },
        { 256u << 10, 4u << 20,  GpuRing::Vertices,  "LineVertexRing" },
        { 256u << 10, 2u << 20,  GpuRing::Vertices,  "FxVertexRing" },
        { 1u << 20,   8u << 20,  GpuRing::Instances, "VobInstanceRing" },
        { 256u << 10, 2u << 20,  GpuRing::Instances, "ShadowVobInstanceRing" },   // per slice
        { 1u << 20,   8u << 20,  GpuRing::Instances, "SkeletalCBRing" },
        { 1u << 20,   8u << 20,  GpuRing::Instances, "ParticleInstanceRing" },
        { 512u << 10, 4u << 20,  GpuRing::Instances, "DecalInstanceRing" },
    };
    static_assert( std::size( kUploadRings ) == static_cast<size_t>( UploadRing::Count ) );
}


bool D3D12GraphicsEngine::CreateUploadRing( UploadRing ring ) {
    return CreateUploadRing( ring, GpuDebug::TinyUploadRings() ? 4096u : kUploadRings[static_cast<size_t>( ring )].Initial );
}


bool D3D12GraphicsEngine::CreateUploadRing( UploadRing ring, UINT capacity ) {
    ComPtr<Rhi::Resource>* res = nullptr;
    uint8_t** ptr = nullptr;
    UINT* cap = nullptr;
    UINT slices = 1;
    switch ( ring ) {
    case UploadRing::UI:              res = m_UIVertexBuffer; ptr = m_UIVertexBufferPtr; cap = &m_UIVertexBufferCapacity; break;
    case UploadRing::Lines:           res = m_LineVertexBuffer; ptr = m_LineVertexBufferPtr; cap = &m_LineVertexBufferCapacity; break;
    case UploadRing::Fx:              res = m_FxVertexBuffer; ptr = m_FxVertexBufferPtr; cap = &m_FxVertexBufferCapacity; break;
    case UploadRing::VobInstances:    res = m_VobInstanceBuffer; ptr = m_VobInstanceBufferPtr; cap = &m_VobInstanceBufferCapacity; break;
    case UploadRing::ShadowInstances: res = m_ShadowVobInstanceBuffer; ptr = m_ShadowVobInstanceBufferPtr; cap = &m_ShadowInstanceSliceCapacity;
        slices = kShadowInstanceRingSlots; break;
    case UploadRing::Skeletal:        res = m_SkeletalCBBuffer; ptr = m_SkeletalCBBufferPtr; cap = &m_SkeletalCBBufferCapacity; break;
    case UploadRing::Particles:       res = m_ParticleInstanceBuffer; ptr = m_ParticleInstanceBufferPtr; cap = &m_ParticleInstanceBufferCapacity; break;
    case UploadRing::Decals:          res = m_DecalInstanceBuffer; ptr = m_DecalInstanceBufferPtr; cap = &m_DecalInstanceBufferCapacity; break;
    default: return false;
    }
    const UploadRingInfo& info = kUploadRings[static_cast<size_t>( ring )];
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>( capacity ) * slices;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    // Build every slot first: a failed grow keeps the old ring whole.
    ComPtr<Rhi::Resource> fresh[kBackBufferMax];
    uint8_t* freshPtr[kBackBufferMax] = {};
    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( FAILED( CreateGpuReadRing( desc, fresh[i], info.Class ) ) ) return false;
        const std::string name = std::format( "{}{}", info.Name, i );
        fresh[i]->SetNameA( name.c_str(), static_cast<UINT>( name.size() ) );
        D3D12_RANGE noRead = { 0, 0 };
        if ( FAILED( fresh[i]->Map( 0, &noRead, reinterpret_cast<void**>( &freshPtr[i] ) ) ) ) return false;
    }
    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( res[i] ) QueueResourceForRelease( std::move( res[i] ) );
        res[i] = std::move( fresh[i] );
        ptr[i] = freshPtr[i];
    }
    *cap = capacity;
    return true;
}


void D3D12GraphicsEngine::NoteRingWrites() {
    if ( !m_Rhi->GetCaps().MirroredReads ) return;
    const UINT f = m_FrameIndex;
    const struct { UploadRing Ring; Rhi::Resource* Buffer; UINT Used; } rings[] = {
        { UploadRing::UI, m_UIVertexBuffer[f].Get(), m_UIVertexBufferOffset },
        { UploadRing::Lines, m_LineVertexBuffer[f].Get(), m_LineVertexBufferOffset },
        { UploadRing::Fx, m_FxVertexBuffer[f].Get(), m_FxVertexBufferOffset },
        { UploadRing::VobInstances, m_VobInstanceBuffer[f].Get(), m_VobInstanceBufferOffset },
        { UploadRing::Skeletal, m_SkeletalCBBuffer[f].Get(), m_SkeletalCBBufferOffset },
        { UploadRing::Particles, m_ParticleInstanceBuffer[f].Get(), m_ParticleInstanceBufferOffset },
        { UploadRing::Decals, m_DecalInstanceBuffer[f].Get(), m_DecalInstanceBufferOffset },
    };
    for ( const auto& r : rings ) {
        UINT& noted = m_RingNoted[static_cast<size_t>( r.Ring )];
        if ( r.Buffer && r.Used > noted ) r.Buffer->NoteWrite( noted, r.Used - noted );
        noted = std::max( noted, r.Used );
    }
}


void D3D12GraphicsEngine::ResizeUploadRings() {
    bool shadowOverflow = false;
    for ( bool logged : m_ShadowInstanceOverflowLogged ) shadowOverflow |= logged;
    const struct { UploadRing Ring; UINT Used, Capacity; bool Overflowed; } rings[] = {
        { UploadRing::UI, m_UIVertexBufferOffset, m_UIVertexBufferCapacity, m_UIOverflowLogged },
        { UploadRing::Lines, m_LineVertexBufferOffset, m_LineVertexBufferCapacity, m_LineOverflowLogged },
        { UploadRing::Fx, m_FxVertexBufferOffset, m_FxVertexBufferCapacity, m_FxOverflowLogged },
        { UploadRing::VobInstances, m_VobInstanceBufferOffset, m_VobInstanceBufferCapacity, m_VobInstanceOverflowLogged },
        { UploadRing::ShadowInstances, m_ShadowInstanceSliceUsed.exchange( 0, std::memory_order_relaxed ), m_ShadowInstanceSliceCapacity,
            shadowOverflow },
        { UploadRing::Skeletal, m_SkeletalCBBufferOffset, m_SkeletalCBBufferCapacity, m_SkeletalCBOverflowLogged },
        { UploadRing::Particles, m_ParticleInstanceBufferOffset, m_ParticleInstanceBufferCapacity, m_ParticleInstanceOverflowLogged },
        { UploadRing::Decals, m_DecalInstanceBufferOffset, m_DecalInstanceBufferCapacity, m_DecalInstanceOverflowLogged },
    };
    // A ring that grew for a burst shrinks again once a 10 s window never used more than an eighth of it.
    const uint64_t kShrinkWindowMs = GpuDebug::CaptureFriendly() ? 1000 : 10000;   // capture tools shadow mapped rings
    const uint64_t now = GetTickCount64();
    const bool windowDone = now - m_UploadRingWindowStart >= kShrinkWindowMs;
    for ( const auto& r : rings ) {
        const size_t idx = static_cast<size_t>( r.Ring );
        const UploadRingInfo& info = kUploadRings[idx];
        const UINT used = r.Overflowed ? r.Capacity : r.Used;
        m_UploadRingWindowPeak[idx] = std::max( m_UploadRingWindowPeak[idx], used );
        if ( r.Capacity == 0 ) continue;
        UINT target = r.Capacity;
        if ( r.Capacity < info.Max && ( r.Overflowed || r.Used > r.Capacity / 2 ) ) {
            // Overflow: the dropped bytes are unknown, so jump 4x; else double.
            target = static_cast<UINT>( std::min<UINT64>( info.Max, static_cast<UINT64>( r.Capacity ) * ( r.Overflowed ? 4u : 2u ) ) );
        } else if ( windowDone && r.Capacity > info.Initial && m_UploadRingWindowPeak[idx] <= r.Capacity / 8 ) {
            target = std::max( info.Initial, std::bit_ceil( std::max( m_UploadRingWindowPeak[idx], 1u ) * 4u ) );
        }
        if ( target == r.Capacity ) continue;
        if ( CreateUploadRing( r.Ring, target ) ) {
            Logging::Inf( "D3D12: {} {} {} -> {} KiB per frame (used {} KiB{}).", info.Name, target > r.Capacity ? "grew" : "shrank",
                r.Capacity / 1024, target / 1024, ( target > r.Capacity ? used : m_UploadRingWindowPeak[idx] ) / 1024,
                r.Overflowed ? ", overflowed" : "" );
            m_UploadRingWindowPeak[idx] = 0;
        } else if ( !std::exchange( m_UploadRingGrowFailed[idx], true ) ) {
            Logging::Wrn( "D3D12: failed to resize {} to {} KiB; it keeps {} KiB.", info.Name, target / 1024, r.Capacity / 1024 );
        }
    }
    if ( windowDone ) {
        m_UploadRingWindowStart = now;
        std::fill( std::begin( m_UploadRingWindowPeak ), std::end( m_UploadRingWindowPeak ), 0u );
    }
}


void D3D12GraphicsEngine::TrimStagingPool() {
    static const bool s_logged = [] {
        if ( GpuDebug::CaptureFriendly() )
            Logging::Inf( "D3D12: capture tool present (or -CAPTUREFRIENDLY): staging chunks unmapped between batches, idle memory released after 1 s." );
        return true;
    }();
    (void)s_logged;
    // After 10 s without a pooled upload, keep one idle chunk; a world load's burst grows it again.
    // Capture-friendly: no idle chunk kept, released a second after the last upload.
    const uint64_t kIdleMs = GpuDebug::CaptureFriendly() ? 1000 : 10000;
    const size_t kKeep = GpuDebug::CaptureFriendly() ? 0 : 1;
    std::unique_lock lock( m_CopyQueueMutex, std::try_to_lock );
    if ( !lock || m_FreeStagingChunks.size() <= kKeep || GetTickCount64() - m_StagingLastUse < kIdleMs ) return;
    const size_t drop = m_FreeStagingChunks.size() - kKeep;
    m_FreeStagingChunks.resize( kKeep );   // idle chunks: the GPU finished their copies
    m_LiveStagingChunks -= drop;
    Logging::Inf( "D3D12: released {} idle staging chunks ({} MiB).", drop, ( drop * kStagingChunkSize ) >> 20 );
}


bool D3D12GraphicsEngine::PreviousFrameDone() const {
    return m_Fence && m_Fence->GetCompletedValue() >= m_LastDirectSignal.load();
}


bool D3D12GraphicsEngine::GpuCaughtUp() const {
    // Everything submitted so far, mid-frame splits included (the direct queue runs submits in order).
    return PreviousFrameDone() && ( !m_SplitFence || m_SplitFence->GetCompletedValue() >= m_LastSplitSignal.load() );
}


void D3D12GraphicsEngine::NoteGpuHeadroom() {
    // Sampled before the frame's final submit: if the previous frame has already drained, the GPU waits on the CPU.
    // Leaky so an occasional GPU spike doesn't flip it, while a GPU-bound stretch re-enables flushes within frames.
    m_GpuHeadroomScore = PreviousFrameDone() ? std::min( m_GpuHeadroomScore + 1, kGpuHeadroomMaxScore )
        : std::max( m_GpuHeadroomScore - kGpuHeadroomMissCost, 0 );
}


bool D3D12GraphicsEngine::FlushSceneIfGpuCaughtUp() {
    // A submit boundary drains the GPU, so only split the frame once it has run out of earlier frames to chew on.
    if ( !m_FrameOpen || !MidFrameFlushesWanted() || !GpuCaughtUp() ) return false;
    SubmitRecordedCommandsAndReopen();
    BindSceneColorTarget();
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    return true;
}


void D3D12GraphicsEngine::RestoreFrameRenderTarget() {
    // Mirrors the RTV/viewport/heap portion of OnBeginFrame's tail (NOT the per-frame ring-offset resets —
    // those must stay untouched, this runs mid-frame after rings may already have been consumed).
    if ( !m_CmdList || !m_RtvHeap ) return;

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();

    // Post-resolve, so the RTV is native-sized and the render-res scene depth only matches at 100%. The 2D/UI
    // PSOs are DSVFormat UNKNOWN anyway, and DrawVobSingle binds its own matching DSV.
    const bool haveDepth = m_DepthBuffer && m_DsvHeap
        && m_Resolution.x == m_BackbufferResolution.x && m_Resolution.y == m_BackbufferResolution.y;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
    if ( haveDepth ) dsv = m_DsvHeap->GetCPUDescriptorHandleForHeapStart();

    m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, haveDepth ? &dsv : nullptr );
    m_ColorTargetIsHDR = false;

    if ( m_SrvHeap ) {
        Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
        m_CmdList->SetDescriptorHeaps( 1, heaps );
    }

    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_BackbufferResolution.x ), static_cast<float>( m_BackbufferResolution.y ), 0.0f, 1.0f };
    const D3D12_RECT     sc = { 0, 0, m_BackbufferResolution.x, m_BackbufferResolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CurrentViewport = vp;
    m_CurrentScissor = sc;
    m_CurrentTexture = nullptr;
}


/** Returns the frame's world image (savegame thumbnail / screenshot) as a top-down 32bpp BGRA8 buffer: a second
    tonemap of the scene targets, which the 2D UI never touches. CaptureWorldImage made sure they are filled. */
void D3D12GraphicsEngine::GetBackbufferData( bool thumbnail, byte** data, INT2& buffersize, int& pixelsize ) {
    *data = nullptr;
    pixelsize = 4;
    // Native: the re-tonemap below upscales out of m_SceneColor for free, like ResolveSceneToBackBuffer.
    buffersize = thumbnail ? INT2( 256, 256 ) : m_BackbufferResolution;

    if ( !m_CmdList || !m_SwapChainReady || !m_SceneColor || !m_Pipelines.TonemapCapturePSO || !m_Pipelines.Tonemap.RootSig ) {
        Logging::Inf( "{}", (thumbnail ? "Thumbnail failed. D3D12 backend not ready" : "GetBackbufferData failed. D3D12 backend not ready") );
        return;
    }

    Rhi::Device* device = m_Rhi.Get();

    // This frame's world + tonemap-resolve commands may still sit unexecuted in m_CmdList. Flush
    // + block (D3D12 has no immediate-context Flush() like D3D11's GetContext()->Flush()), then keep
    // recording afterwards so the rest of this frame's 2D UI + Present continue on the same list.
    FlushCommandListSync();

    // Re-tonemap the (now GPU-resident) HDR scene into a fresh render target sized to what the caller
    // asked for. We deliberately do NOT copy the real swapchain backbuffer: with HDR output it isn't BGRA8,
    // which Gothic's Lock() consumer expects, and a thumbnail additionally needs downscaling to 256x256 — both are
    // exactly what one more tonemap draw at a smaller viewport gives us for free (mirrors D3D11's
    // GetBackbufferData drawing HDRBackBuffer through PS_PFX_GammaCorrectInv into a differently-sized RT).
    D3D12MA::ALLOCATION_DESC allocDesc = {};
    allocDesc.HeapType = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = static_cast<UINT64>( buffersize.x );
    td.Height = static_cast<UINT>( buffersize.y );
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = kSdrBackBufferFormat;   // BGRA8, the layout MyDirectDrawSurface7::Lock hands to Gothic
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format = kSdrBackBufferFormat;

    Microsoft::WRL::ComPtr<Rhi::Resource> captureTex;
    if ( FAILED( m_Rhi->CreateResource( allocDesc.HeapType, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &clearValue, captureTex.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Inf( "{}", (thumbnail ? "Thumbnail failed. Capture texture could not be created" : "GetBackbufferData failed. Capture texture could not be created") );
        RestoreFrameRenderTarget();
        return;
    }
    captureTex->SetName( L"BackbufferCapture" );

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = 1;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> captureRtvHeap;
    if ( FAILED( m_Rhi->CreateDescriptorHeap( &rtvHeapDesc, captureRtvHeap.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Inf( "{}", (thumbnail ? "Thumbnail failed. RTV heap could not be created" : "GetBackbufferData failed. RTV heap could not be created") );
        RestoreFrameRenderTarget();
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE captureRtv = captureRtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView( captureTex.Get(), nullptr, captureRtv );
    m_CmdList.InvalidateRenderTargets();

    // ResolveSceneToBackBuffer normally left the scene in PIXEL_SHADER_RESOURCE already.
    TransitionFinalScene( m_CmdList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
    m_CmdList->OMSetRenderTargets( 1, &captureRtv, FALSE, nullptr );
    // The draw covers every pixel, but a NOT_ZEROED RT must see a Clear/Discard first (debug layer #1422).
    const FLOAT captureClear[4] = {};
    m_CmdList->ClearRenderTargetView( captureRtv, captureClear, 0, nullptr );
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( buffersize.x ), static_cast<float>( buffersize.y ), 0.0f, 1.0f };
    const D3D12_RECT     sc = { 0, 0, buffersize.x, buffersize.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );

    if ( m_SrvHeap ) {
        Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
        m_CmdList->SetDescriptorHeaps( 1, heaps );
    }

    // TonemapCapturePSO, not Tonemap.PSO: with HDR output active the latter targets the FP16 display buffer,
    // and a savegame thumbnail wants the plain SDR image regardless — hence hdrOutput=false below too.
    m_CmdList->SetPipelineState( m_Pipelines.TonemapCapturePSO.Get() );
    m_CmdList->SetGraphicsRootSignature( m_Pipelines.Tonemap.RootSig.Get() );
    // Same source the on-screen resolve used: m_FsrOutput when FSR upscaled this frame, else the finished scene.
    m_CmdList->SetGraphicsRootDescriptorTable( 0, GetSrvGpuHandle( GetTonemapSourceSrvSlot() ) );
    // Brightness/contrast go in here, not through Present's pass: the capture never sees the 2D UI anyway,
    // and D3D11's GetBackbufferData likewise draws HDRBackBuffer through PS_PFX_GammaCorrectInv.
    const TonemapRootConstants captureConsts = MakeTonemapConstants( false, true );
    m_CmdList->SetGraphicsRoot32BitConstants( 1, kTonemapRootConstantCount, &captureConsts, 0 );
    m_CmdList->SetGraphicsRootShaderResourceView( 2, m_LumAdaptedBuffer->GetGPUVirtualAddress() );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    m_CmdList->IASetVertexBuffers( 0, 0, nullptr );
    m_CmdList->DrawInstanced( 3, 1, 0, 0 );

    m_CmdList->TransitionBarrier( captureTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE );

    D3D12_RESOURCE_DESC capDesc = captureTex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT numRows = 0; UINT64 rowSizeBytes = 0, totalBytes = 0;
    device->GetCopyableFootprints( &capDesc, 0, 1, 0, &footprint, &numRows, &rowSizeBytes, &totalBytes );

    D3D12MA::ALLOCATION_DESC rbAllocDesc = {};
    rbAllocDesc.HeapType = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC rbDesc = {};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = totalBytes;
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.Format = DXGI_FORMAT_UNKNOWN;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    Microsoft::WRL::ComPtr<Rhi::Resource> readback;
    if ( FAILED( m_Rhi->CreateResource( rbAllocDesc.HeapType, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, readback.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Inf( "{}", (thumbnail ? "Thumbnail failed. Readback buffer could not be created" : "GetBackbufferData failed. Readback buffer could not be created") );
        RestoreFrameRenderTarget();
        return;
    }

    Rhi::TextureCopyLocation dstLoc = {};
    dstLoc.pResource = readback.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = footprint;

    Rhi::TextureCopyLocation srcLoc = {};
    srcLoc.pResource = captureTex.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0;

    m_CmdList->CopyTextureRegion( &dstLoc, 0, 0, 0, &srcLoc, nullptr );

    // Block until the copy has actually landed in the readback buffer before we Map it.
    FlushCommandListSync();

    byte* d = new byte[ static_cast<size_t>( buffersize.x ) * static_cast<size_t>( buffersize.y ) * 4 ];
    D3D12_RANGE readRange = { 0, static_cast<SIZE_T>( totalBytes ) };
    void* mapped = nullptr;
    if ( SUCCEEDED( readback->Map( 0, &readRange, &mapped ) ) ) {
        const uint8_t* srcRow = reinterpret_cast<const uint8_t*>( mapped );
        byte* dstRow = d;
        for ( int row = 0; row < buffersize.y; ++row ) {
            memcpy( dstRow, srcRow, static_cast<size_t>( buffersize.x ) * 4 );
            for ( int col = 0; col < buffersize.x; ++col ) dstRow[col * 4 + 3] = 255;   // opaque, as before
            srcRow += footprint.Footprint.RowPitch;
            dstRow += static_cast<size_t>( buffersize.x ) * 4;
        }
        readback->Unmap( 0, nullptr );
    } else {
        Logging::Inf( "{}", (thumbnail ? "Thumbnail failed" : "GetBackbufferData failed") );
    }

    *data = d;

    // The flushes above Reset the command list without leaving anything bound — rebind the swapchain
    // backbuffer so Gothic's subsequent 2D UI draws (and Present's ImGui pass) land correctly.
    RestoreFrameRenderTarget();
}


XRESULT D3D12GraphicsEngine::OnKeyDown( unsigned int key ) {
    switch ( key ) {
#ifndef PUBLIC_RELEASE
    case VK_NUMPAD0:
        Engine::GAPI->PrintMessageTimed( INT2( 30, 30 ), "Reloading shaders..." );
        ReloadShaders();
        break;
#endif
    case VK_NUMPAD7:
        if ( Engine::GAPI->GetRendererState().RendererSettings.AllowNumpadKeys )
            m_SaveScreenshotNextFrame = true;
        break;
    default:
        break;
    }
    return XR_SUCCESS;
}


/** Numpad screenshot: SDR re-tonemap via GetBackbufferData, encoded as 95% JPEG with WIC (like D3D11). */
void D3D12GraphicsEngine::SaveScreenshot() {
    if ( !Toolbox::FolderExists( "system\\Screenshots" ) && !Toolbox::CreateDirectoryRecursive( "system\\Screenshots" ) )
        return;

    byte* data = nullptr;
    INT2 size;
    int pixelSize = 4;
    GetBackbufferData( false, &data, size, pixelSize );
    if ( !data ) return;
    std::unique_ptr<byte[]> pixels( data );

    char date[50], time[50];
    GetDateFormat( LOCALE_SYSTEM_DEFAULT, 0, nullptr, "yyyy-MM-dd", date, 50 );
    GetTimeFormat( LOCALE_SYSTEM_DEFAULT, 0, nullptr, "hh-mm-ss", time, 50 );
    const std::string name = "system\\screenshots\\GD3D11_" + std::string( date ) + "__" + std::string( time ) + ".jpg";

    const HRESULT coHr = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    {
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICBitmap> bitmap;
        ComPtr<IWICFormatConverter> converter;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> props;
        WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
        const std::wstring wname = Toolbox::ToWideChar( name );
        const UINT stride = static_cast<UINT>( size.x ) * 4;

        bool ok = SUCCEEDED( CoCreateInstance( CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS( &factory ) ) )
            && SUCCEEDED( factory->CreateBitmapFromMemory( size.x, size.y, GUID_WICPixelFormat32bppBGRA, stride, stride * size.y, pixels.get(), &bitmap ) )
            && SUCCEEDED( factory->CreateFormatConverter( &converter ) )
            && SUCCEEDED( converter->Initialize( bitmap.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom ) )
            && SUCCEEDED( factory->CreateStream( &stream ) )
            && SUCCEEDED( stream->InitializeFromFilename( wname.c_str(), GENERIC_WRITE ) )
            && SUCCEEDED( factory->CreateEncoder( GUID_ContainerFormatJpeg, nullptr, &encoder ) )
            && SUCCEEDED( encoder->Initialize( stream.Get(), WICBitmapEncoderNoCache ) )
            && SUCCEEDED( encoder->CreateNewFrame( &frame, &props ) );
        if ( ok ) {
            PROPBAG2 option = {};
            option.pstrName = const_cast<wchar_t*>( L"ImageQuality" );
            VARIANT quality = {};
            quality.vt = VT_R4;
            quality.fltVal = 0.95f;
            props->Write( 1, &option, &quality );
            ok = SUCCEEDED( frame->Initialize( props.Get() ) )
                && SUCCEEDED( frame->SetSize( size.x, size.y ) )
                && SUCCEEDED( frame->SetPixelFormat( &format ) )
                && SUCCEEDED( frame->WriteSource( converter.Get(), nullptr ) )
                && SUCCEEDED( frame->Commit() )
                && SUCCEEDED( encoder->Commit() );
        }
        if ( !ok ) {
            Logging::Err( "Could not save screenshot to: {}", name );
            return;
        }
    }
    if ( SUCCEEDED( coHr ) ) CoUninitialize();

    Logging::Inf( "Saving screenshot to: {}", name );
    Engine::GAPI->PrintMessageTimed( INT2( 30, 30 ), "Screenshot taken: " + name );
}


bool D3D12GraphicsEngine::ResizeSwapChain( INT2 size ) {
    if ( !m_SwapChainReady ) return false;
    if ( size.x <= 0 || size.y <= 0 ) return false;
    if ( size.x == m_BackbufferResolution.x && size.y == m_BackbufferResolution.y ) return true;

    WaitForGpuIdle();
    for ( UINT i = 0; i < kSwapchainImageMax; ++i ) m_BackBuffers[i].Reset();
    m_HdrDisplay.Reset();          // rebuilt at the new size below (SRV slot is kept and re-pointed)

    // Must pass the SAME flags the swapchain was created with (CreateSwapChainForHwnd's scd.Flags) —
    // neither DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING nor _FRAME_LATENCY_WAITABLE_OBJECT can be added/removed
    // via ResizeBuffers, only the create call. The waitable handle itself stays valid across the resize.
    const UINT swapChainFlags = ( m_TearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0 )
        | ( m_FrameLatencyWaitableObject ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0 );
    HRESULT hr = m_SwapChain->ResizeBuffers( kBackBufferCount,
        static_cast<UINT>( size.x ), static_cast<UINT>( size.y ), m_Pipelines.SwapchainFormat, swapChainFlags );
    if ( FAILED( hr ) ) {
        Logging::Wrn( "D3D12 ResizeBuffers failed (0x{:x}).", static_cast<uint32_t>( hr ) );
        return false;
    }

    m_BackbufferResolution = size;
    m_Resolution = ComputeRenderResolution( size );
    m_BackBufferIndex = m_SwapChain->GetCurrentBackBufferIndex();
    if ( !AcquireBackBufferRTVs() ) return false;
    if ( !CreateRenderResolutionTargets( m_Resolution ) ) return false;   // GPU idled above
    // ResizeBuffers drops the colour space along with the buffers, and the window may have been dragged to a
    // different (possibly non-HDR) monitor — re-apply and refresh the metadata before rebuilding the target.
    ApplySwapChainColorSpace();
    if ( !CreateHdrDisplayTarget( size ) ) return false;   // no-op in SDR; fatal in HDR (see CreateSwapChain)
    CreateDisplayResolutionTargets( size );
    return true;
}


/** Picks up an ImGui/ini change to ResolutionScalePercent, from the top of OnBeginFrame — same slot and
    reasoning as the pending-resize/shader-reload handling next to it. Only the render-resolution targets
    change size. Mirrors D3D11GraphicsEngine::OnBeginFrame's `RecreateBuffers()` branch. */
void D3D12GraphicsEngine::ApplyPendingResolutionScale() {
    if ( !m_SwapChainReady ) return;
    const int requested = Engine::GAPI->GetRendererState().RendererSettings.ResolutionScalePercent;
    const INT2 wantedSize = ComputeRenderResolution( m_BackbufferResolution );   // DLSS rounds one level differently
    if ( requested == m_AppliedResolutionScalePercent && wantedSize.x == m_Resolution.x && wantedSize.y == m_Resolution.y ) {
        m_PendingResolutionScalePercent = 0;   // slider came back to where we already are
        m_ResolutionScaleStableFrames = 0;
        return;
    }
    // Debounce: the ImGui slider reports a new percentage every frame of a drag, and each apply below idles
    // the GPU and rebuilds every render-resolution target (and possibly every shader).
    if ( requested != m_PendingResolutionScalePercent ) {
        m_PendingResolutionScalePercent = requested;
        m_ResolutionScaleStableFrames = 0;
        return;
    }
    if ( ++m_ResolutionScaleStableFrames < kResolutionScaleDebounceFrames ) return;
    m_ResolutionScaleStableFrames = 0;
    m_PendingResolutionScalePercent = 0;

    const INT2 newRenderRes = ComputeRenderResolution( m_BackbufferResolution );
    if ( newRenderRes.x == m_Resolution.x && newRenderRes.y == m_Resolution.y ) {
        m_AppliedResolutionScalePercent = requested;   // rounded to the same pixel count; nothing to rebuild
        return;
    }

    WaitForGpuIdle();   // the targets below are still referenced by up to kBackBufferCount in-flight frames
    m_Resolution = newRenderRes;
    if ( !CreateRenderResolutionTargets( m_Resolution ) ) {
        // The frame path's null checks keep it from drawing into a mismatched target.
        Logging::Wrn( "D3D12GraphicsEngine: failed to rebuild the render targets at {}x{} (render scale {}%).",
            m_Resolution.x, m_Resolution.y, requested );
        return;
    }

    // Skipped when the bias barely moved: a 1% slider step is ~0.014 of a mip.
    const float newBias = ComputeMipLodBias( m_Resolution, m_BackbufferResolution );
    if ( std::abs( newBias - m_AppliedMipLodBias ) > 0.02f ) {
        ApplyMaterialSampler( newBias, m_AppliedAnisotropy );
    }

    m_AppliedResolutionScalePercent = requested;
    Logging::Inf( "D3D12 render scale {}% -> rendering at {}x{} (display {}x{}), texture mip bias {}.",
        requested, m_Resolution.x, m_Resolution.y, m_BackbufferResolution.x, m_BackbufferResolution.y, m_AppliedMipLodBias );
}


/** Picks up a change to RendererSettings.AnisotropicFiltering from the top of OnBeginFrame. Debounced because
    each step of a slider drag waits for the GPU. */
void D3D12GraphicsEngine::ApplyPendingTextureFiltering() {
    if ( !m_SwapChainReady ) return;
    const int requested = std::clamp( Engine::GAPI->GetRendererState().RendererSettings.AnisotropicFiltering, 1, 16 );
    if ( static_cast<UINT>( requested ) == m_AppliedAnisotropy ) {
        m_PendingAnisotropy = 0;
        m_AnisotropyStableFrames = 0;
        return;
    }
    if ( requested != m_PendingAnisotropy ) {
        m_PendingAnisotropy = requested;
        m_AnisotropyStableFrames = 0;
        return;
    }
    if ( ++m_AnisotropyStableFrames < kResolutionScaleDebounceFrames ) return;
    m_PendingAnisotropy = 0;
    m_AnisotropyStableFrames = 0;

    WaitForGpuIdle();   // in-flight frames still read the old sampler
    if ( !ApplyMaterialSampler( m_AppliedMipLodBias, static_cast<UINT>( requested ) ) ) {
        m_AppliedAnisotropy = static_cast<UINT>( requested );   // don't retry the failed rebuild every frame
        return;
    }
    Logging::Inf( "D3D12 anisotropic filtering -> {}x.", m_AppliedAnisotropy );
}


/** Picks up an ImGui/ini change to RendererSettings.AoResolution. Rebuilds only the AO resources at
    the new target size - no debounce needed, it's a discrete combo box, not a per-drag-frame slider. */
void D3D12GraphicsEngine::ApplyPendingAoResolutionChange() {
    if ( !m_SwapChainReady ) return;
    const AoResolutionScale requested = Engine::GAPI->GetRendererState().RendererSettings.AoResolution;
    if ( requested == m_AppliedAoResolution ) return;

    const INT2 aoSize = GetAoTargetResolution( m_Resolution );
    if ( const uint32_t ao = m_OptionalTargets & ( OPT_AO | OPT_GTAO ) ) {
        WaitForGpuIdle();   // the AO targets are still referenced by up to kBackBufferCount in-flight frames
        CreateOptionalTargets( ao );
    }
    m_AppliedAoResolution = requested;
    Logging::Inf( "D3D12 AO resolution -> {} ({}x{}).",
        ( requested == AoResolutionScale::Half ? "Half" : "Full" ), aoSize.x, aoSize.y );
}


XRESULT D3D12GraphicsEngine::OnResize( INT2 newSize ) {
    if ( newSize.x <= 0 || newSize.y <= 0 ) return XR_SUCCESS;

    // Never exceed the current desktop resolution of the monitor the window is on (not the primary one),
    // no matter where the size came from (initial SetWindow() at launch, an in-game TriggerResize(), a
    // stale/forced ini or -zRes commandline value, a 4K ini on a 1080p monitor, etc.) — clamping only the
    // ImGui dropdown's offered list isn't enough, since callers can still reach OnResize() directly with
    // an oversized value. A window/swapchain bigger than the monitor is at best wasted GPU memory
    // (DXGI_SCALING_STRETCH silently covers for it) and at worst an off-screen window.
    const INT2 clamped = ClampToOutputMonitor( newSize );
    if ( clamped != newSize ) {
        Logging::Wrn( "D3D12GraphicsEngine::OnResize: requested {}x{} exceeds the monitor's resolution — using {}x{}.",
            newSize.x, newSize.y, clamped.x, clamped.y );
        newSize = clamped;
        m_NewResolution = newSize;   // keep in sync so OnBeginFrame doesn't re-trigger this every frame
    }

    if ( m_SwapChainReady && newSize.x == m_BackbufferResolution.x && newSize.y == m_BackbufferResolution.y )
        return XR_SUCCESS; // nothing to do

    ResizeOutputWindow( newSize );

    if ( !m_SwapChainReady ) {
        // Splits Gothic's own startup (scripts, VDFS, menu) from the swapchain and screen targets below.
        LogAddressSpace( "before the swapchain", false );
        if ( !CreateSwapChain( newSize ) ) {
            // Going on would crash in the first world frame, which draws into render targets that don't exist.
            Logging::ErrBox( "{} could not set up the {}x{} game window.\n\nTo use Direct3D 11 instead, set GraphicsAPI=D3D11 "
                "under [Display] in system\\GD3D11\\UserSettings.ini. The log (system\\Log.txt) has the details.\n\nThe game will now close.",
                m_Api == Rhi::Backend::Vulkan ? "Vulkan" : "Direct3D 12", newSize.x, newSize.y );
            exit( 2 );
        }
        Logging::Inf( "D3D12 swapchain created ({}x{}).", newSize.x, newSize.y );
    } else {
        if ( !ResizeSwapChain( newSize ) ) {
            // Depth/scene-color/light-cull targets may now be a mix of old- and new-resolution (or null, if
            // resource creation itself failed). Don't retry every frame — leave m_Resolution at whatever
            // ResizeSwapChain last got to and let the render path's existing null checks (haveDepth, etc.)
            // keep the frame from touching a mismatched/null DSV until the user tries again.
            Logging::Err( "D3D12GraphicsEngine::OnResize: ResizeSwapChain failed ({}x{}).", newSize.x, newSize.y );
            m_NewResolution = m_BackbufferResolution;
            return XR_FAILED;
        }
    }

    if ( Engine::ImGuiHandle && Engine::ImGuiHandle->Initiated ) {
        Engine::ImGuiHandle->OnResize( newSize );
    }
    LogAddressSpace( std::format( "after the {}x{} swapchain and screen targets", newSize.x, newSize.y ).c_str() );
    return XR_SUCCESS;
}


XRESULT D3D12GraphicsEngine::TriggerResize( INT2 resolution ) {
    // Just record the request (mirrors D3D11GraphicsEngine::TriggerResize / NewResolution) — applied at the
    // top of the next OnBeginFrame, never here. This can run mid-frame (e.g. from the ImGui settings window,
    // while the command list is open and mid-recording), and resizing the swapchain/depth/scene-color targets
    // right now would touch resources the currently-recording command list still references.
    SetPreferredResolution( resolution );
    m_NewResolution = resolution;
    return XR_SUCCESS;
}


XRESULT D3D12GraphicsEngine::Clear( const float4& /*color*/ ) {
    return XR_SUCCESS; // first-light clears to the sentinel color in OnBeginFrame
}


XRESULT D3D12GraphicsEngine::ReloadShaders( ShaderCategory categories ) {
    // Just record the request — see the header comment for why nothing else happens here. This may run
    // from ImGui mid-frame (a held/spammed "Reload all Shaders" button, several settings toggles in one
    // frame), so it must stay this cheap and this safe: OR-ing a bitmask has no failure mode.
    m_PendingShaderReload |= categories;
    return XR_SUCCESS;
}


void D3D12GraphicsEngine::ApplyPendingShaderReload() {
    // A reload never blocks the frame except for the short swap at the end:
    //   - the manifest is replayed on worker threads (edited sources, the permutation of changed settings), and
    //   - at the same time the whole pipeline set is rebuilt as a copy, its passes running concurrently; a pass
    //     starts as soon as its own shaders are compiled (a shader that is still being compiled is waited for, one
    //     nobody started yet is compiled by the pass itself), not after all of them;
    //   - once the copy is complete (frame start, GPU idle) it replaces the live set, and the outside dependents
    //     (shadow casters, indirect command signatures) are rebuilt from the cache.
    if ( m_ReloadStage == ReloadStage::Building ) {
        if ( !m_PipelineBuildDone.load( std::memory_order_acquire ) ) return;   // next frame
        if ( m_PipelineBuildThread.joinable() ) m_PipelineBuildThread.join();
        FinishPipelineSwap();
        return;
    }
    if ( m_PendingShaderReload == ShaderCategory::None || m_MsaaBuildSamples ) return;   // the MSAA build holds the sources
    // The first rain asks for both: reading the shader sources would wait for that worker's hundreds of files on VDFS
    if ( RainTexturesLoading() ) return;

    // Clear now: the pipeline set built below covers everything requested up to this point; a request that
    // arrives while it is being built starts the next reload once this one has swapped in.
    m_PendingShaderReload = ShaderCategory::None;
    Logging::Inf( "D3D12: reloading shaders..." );

    D3D12ShaderBackend::HoldSources( true );   // the pass threads read the same sources: keep them off VDFS
    D3D12ShaderBackend::FreezeSettings( Engine::GAPI->GetRendererState().RendererSettings );
    m_ShaderBackend.StartPrecompile( "reload", true, D3D12ShaderBackend::CompiledSettingsKey() );   // false: nothing to replay

    // Copy of the working set (every member is a ComPtr, a container of them or trivially copyable, so this is a
    // cheap AddRef pass). The worker rebuilds the copy; a failed rebuild is simply dropped, the live set was never
    // touched, so no draw call can ever observe a null "was working a second ago" PSO.
    m_PendingPipelines = std::make_unique<D3D12PipelineState>( m_Pipelines );
    m_PipelineBuildDone = false;
    m_PipelineBuildOk = false;
    m_PipelineFailedFatal.clear();
    m_PipelineFailedOptional.clear();
    D3D12ShaderBackend::BeginPipelineBuild();
    m_ReloadStage = ReloadStage::Building;
    // The visibility-buffer resolve is rebuilt with it: on its first use after the swap it would stall that frame
    const bool resolve = m_SceneEnabled && m_Pipelines.VisBuffer && Engine::GAPI->GetRendererState().RendererSettings.VisBufferResolve;
    m_PendingVisResolve = resolve ? std::make_unique<D3D12VisResolve>( *this ) : nullptr;
    const bool hdr = m_HdrOutputActive, scene = m_SceneEnabled;
    const unsigned threads = std::clamp( std::thread::hardware_concurrency() / 2u, 2u, 8u );   // leave the game its cores
    auto build = [this, hdr, scene, threads] {
        m_PipelineBuildOk = m_PendingPipelines->ReloadAll( hdr, scene, m_PipelineFailedFatal, m_PipelineFailedOptional, threads );
        if ( m_PipelineBuildOk && m_PendingVisResolve ) m_PendingVisResolve->Prepare( m_PendingPipelines->World.RootSig.Get() );
        m_PipelineBuildDone.store( true, std::memory_order_release );
    };
    try {
        m_PipelineBuildThread = std::thread( build );
    } catch ( const std::system_error& ) {
        build();   // no thread to build on: do it here, as the reload always used to
    }
}

/** The end of a reload (frame start, the pipeline thread is joined): swaps the rebuilt pipeline set in. */
void D3D12GraphicsEngine::FinishPipelineSwap() {
    m_ReloadStage = ReloadStage::Idle;
    D3D12ShaderBackend::EndPipelineBuild();
    D3D12ShaderBackend::StopPrecompile();   // what is left of the batch only warms shaders nobody asked for yet
    D3D12ShaderBackend::HoldSources( false );
    std::unique_ptr<D3D12PipelineState> next = std::move( m_PendingPipelines );
    std::unique_ptr<D3D12VisResolve> nextResolve = std::move( m_PendingVisResolve );

    if ( !m_PipelineBuildOk || !next ) {
        std::string names;
        for ( const auto& n : m_PipelineFailedFatal ) { if ( !names.empty() ) names += ", "; names += n; }
        Logging::Wrn( "D3D12: shader reload failed ({}) - keeping the previous, working shaders. Fix the shader source and reload again.",
                     names );
        Engine::GAPI->PrintMessageTimed( INT2( 30, 30 ), "Shader reload FAILED (" + names + ") - kept previous shaders." );
        return;
    }

    if ( !m_PipelineFailedOptional.empty() ) {
        std::string names;
        for ( const auto& n : m_PipelineFailedOptional ) { if ( !names.empty() ) names += ", "; names += n; }
        Logging::Wrn( "D3D12: shader reload finished with degraded passes ({}) - those effects are disabled/simplified until fixed and reloaded again.",
                   names );
    }

    // Every old PSO/root-sig/blob must be provably unreferenced by the GPU before the assignment releases it. The
    // previous frame's command list is already Closed+Executed+Presented at this OnBeginFrame checkpoint, so this
    // flush drains exactly the in-flight work.
    WaitForGpuIdle();
    m_Pipelines = *next;
    if ( nextResolve ) m_VisResolve = std::move( nextResolve );
    RebuildRootSignatureDependents();
    D3D12ShaderBackend::LogAndResetCacheStats( "reload" );
    D3D12ShaderBackend::SaveManifest();
    Logging::Inf( "D3D12: shaders reloaded." );
}


/** After a successful ReloadAll: rebuilds what was created against the old root signatures outside
    m_Pipelines (shadow caster PSOs, indirect command signatures). The GPU is idle in both callers. */
void D3D12GraphicsEngine::RebuildRootSignatureDependents() {
    InvalidateMsaaPipelines();
    if ( !m_SceneEnabled ) return;
    if ( !m_ShadowMap.CreateCasterPipelines() ) {
        Logging::Wrn( "D3D12: rebuilding the shadow caster pipelines failed; sun shadows may be missing." );
    }
    if ( m_Pipelines.Grass.RootSig && !m_ShadowMap.CreateGrassCaster() ) {
        Logging::Wrn( "D3D12: rebuilding the grass shadow caster failed; grass casts no shadow." );
    }
    if ( m_Pipelines.PointShadow.RootSig ) m_PointShadows.CreateCasterSignature();
}


XRESULT D3D12GraphicsEngine::CreateVertexBuffer( std::unique_ptr<GfxVertexBuffer>& outBuffer ) {
    outBuffer = std::make_unique<D3D12VertexBuffer>();
    return XR_SUCCESS;
}


XRESULT D3D12GraphicsEngine::CreateTexture( GfxTexture** outTexture ) {
    if ( outTexture ) *outTexture = new D3D12Texture();
    return XR_SUCCESS;
}


XRESULT D3D12GraphicsEngine::CreateTexture( std::unique_ptr<GfxTexture>& outTexture ) {
    outTexture = std::make_unique<D3D12Texture>();
    return XR_SUCCESS;
}


XRESULT D3D12GraphicsEngine::CreateTexture( std::unique_ptr<D3D12Texture>& outTexture ) {
    outTexture = std::make_unique<D3D12Texture>();
    return XR_SUCCESS;
}


XRESULT D3D12GraphicsEngine::GetDisplayModeList( std::vector<DisplayModeInfo>* modeList, bool includeSuperSampling ) {
    if ( !modeList ) return XR_SUCCESS;

    modeList->clear();
    if ( XR_SUCCESS != DXGI_GetDisplayModeList( m_Rhi->GetCaps().AdapterLuid, m_OutputWindow, &m_CachedDisplayModes ) ) {
        m_CachedDisplayModes.clear();
        m_CachedDisplayModes.push_back( DisplayModeInfo( std::max<int>( 1, m_BackbufferResolution.x ), std::max<int>( 1, m_BackbufferResolution.y ), 60, 1 ) );
    }
    return AppendCachedDisplayModes( modeList, includeSuperSampling );
}


BaseLineRenderer* D3D12GraphicsEngine::GetLineRenderer() {
    return m_LineRenderer.get();
}
