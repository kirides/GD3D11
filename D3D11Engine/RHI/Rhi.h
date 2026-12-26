#pragma once
// Rendering hardware interface under the modern renderer (D3D12Engine/), implemented by D3D12 and Vulkan
// (VULKAN_IMPLEMENTATION_PLAN.md 3-4). Deliberately D3D12-shaped: the vocabulary is d3d12.h's plain structs
// and enums (header-only, no DLL dependency) and the method names match the D3D12 calls the renderer already
// makes, so converting the renderer is mostly a change of object types. Only the OBJECTS are our own; the
// Vulkan backend translates the D3D12 vocabulary.
//
// Objects are intrusively reference counted with AddRef/Release, so Microsoft::WRL::ComPtr<Rhi::X> works.
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <cstdint>

namespace Rhi {

    enum class Backend : uint8_t { D3D12, Vulkan };

    /** Which IL the shader compiler must produce for this device. */
    enum class ShaderTarget : uint8_t { DXIL, SPIRV };

    class Object {
    public:
        Object( const Object& ) = delete;
        Object& operator=( const Object& ) = delete;

        ULONG AddRef() noexcept { return ++m_RefCount; }
        ULONG Release() noexcept {
            const ULONG r = --m_RefCount;
            if ( r == 0 ) delete this;
            return r;
        }
        virtual void SetName( LPCWSTR /*name*/ ) {}
        /** Narrow-string debug name; cheaper for the per-texture names (no wide conversion). */
        virtual void SetNameA( const char* /*name*/, UINT /*length*/ ) {}

    protected:
        Object() = default;
        virtual ~Object() = default;

    private:
        std::atomic<ULONG> m_RefCount{ 1 };
    };

    class Resource : public Object {
    public:
        virtual D3D12_RESOURCE_DESC GetDesc() const = 0;
        /** Buffers only. Vulkan hands out opaque per-buffer addresses; offsets within the buffer stay valid arithmetic. */
        virtual D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const = 0;
        virtual HRESULT Map( UINT subresource, const D3D12_RANGE* readRange, void** data ) = 0;
        virtual void Unmap( UINT subresource, const D3D12_RANGE* writtenRange ) = 0;
        /** Caps::MirroredReads: these bytes of a mapped CreateGpuReadRing buffer were just written. A buffer that says it once
            (0 bytes do) must say it for every write; one that never does is compared at each submit, fine for small ones. */
        virtual void NoteWrite( UINT64 /*offset*/, UINT64 /*bytes*/ ) {}
    };

    class DescriptorHeap : public Object {
    public:
        virtual D3D12_DESCRIPTOR_HEAP_DESC GetDesc() const = 0;
        virtual D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandleForHeapStart() const = 0;
        virtual D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandleForHeapStart() const = 0;
    };

    class RootSignature : public Object {};
    class PipelineState : public Object {};
    class CommandSignature : public Object {};
    /** GPU timestamps (Device::CreateTimestampHeap). */
    class QueryHeap : public Object {};
    /** An FFX upscaler that lives with the device (Device::CreateFsrContext, the 64-bit render host). */
    class FsrContext : public Object {};
    constexpr UINT kDlssVersion = 4;
    struct FsrContextDesc { UINT Version = 0; UINT RenderWidth = 0, RenderHeight = 0, UpscaleWidth = 0, UpscaleHeight = 0; };   // Version 2, 3 or kDlssVersion
    /** Why DLSS is there or not. NVIDIA's files come from the player, so the settings window explains it. */
    enum class DlssState : uint32_t { NoRenderHost, Ready, NoRtxCard, FilesMissing, NotSigned, DriverTooOld, Failed };
    enum class FrameGen : uint32_t { None, Fsr, Dlss };
    /** The same for DLSS frame generation. */
    enum class DlssFgState : uint32_t { NoDlss, Ready, FilesMissing, NoReflex, CardTooOld, SchedulingOff, WindowsTooOld, DriverTooOld, Failed };
    /** In world space. */
    struct CameraView { float Position[3] = {}, Up[3] = {}, Right[3] = {}, Forward[3] = {}; };
    /** Inputs in NON_PIXEL_SHADER_RESOURCE, Output in PIXEL_SHADER_RESOURCE before and after. Unused ones stay null. */
    struct FsrDispatch {
        Resource *Color = nullptr, *Depth = nullptr, *Velocity = nullptr, *Reactive = nullptr, *Output = nullptr;
        UINT RenderWidth = 0, RenderHeight = 0, UpscaleWidth = 0, UpscaleHeight = 0;
        UINT Sharpen = 0, Reset = 0;
        float JitterX = 0, JitterY = 0, Sharpness = 0, FrameTimeDelta = 0, CameraFar = 0, FovY = 0;
        CameraView Camera;
    };
    /** One frame for Swapchain frame generation. FrameTimeDelta in ms. Plain data: crosses to the render host. */
    struct FrameGenerationView {
        UINT RenderWidth = 0, RenderHeight = 0, Reset = 0;
        UINT Generate = 1;   // DLSS: pictures per rendered one, 0 = as many as fit the monitor
        float JitterX = 0, JitterY = 0, FrameTimeDelta = 0, CameraFar = 0, FovY = 0;
        CameraView Camera;
    };
    /** Placement heap for aliased transient textures. */
    class Heap : public Object {};

    class Fence : public Object {
    public:
        virtual UINT64 GetCompletedValue() const = 0;
        virtual HRESULT SetEventOnCompletion( UINT64 value, HANDLE event ) = 0;
    };

    class CommandAllocator : public Object {
    public:
        virtual HRESULT Reset() = 0;
    };

    /** Mirrors D3D12_GRAPHICS_PIPELINE_STATE_DESC field for field; only the root signature is an Rhi object. */
    struct GraphicsPipelineStateDesc {
        class RootSignature* pRootSignature;
        D3D12_SHADER_BYTECODE VS;
        D3D12_SHADER_BYTECODE PS;
        D3D12_SHADER_BYTECODE DS;
        D3D12_SHADER_BYTECODE HS;
        D3D12_SHADER_BYTECODE GS;
        D3D12_STREAM_OUTPUT_DESC StreamOutput;
        D3D12_BLEND_DESC BlendState;
        UINT SampleMask;
        D3D12_RASTERIZER_DESC RasterizerState;
        D3D12_DEPTH_STENCIL_DESC DepthStencilState;
        D3D12_INPUT_LAYOUT_DESC InputLayout;
        D3D12_INDEX_BUFFER_STRIP_CUT_VALUE IBStripCutValue;
        D3D12_PRIMITIVE_TOPOLOGY_TYPE PrimitiveTopologyType;
        UINT NumRenderTargets;
        DXGI_FORMAT RTVFormats[8];
        DXGI_FORMAT DSVFormat;
        DXGI_SAMPLE_DESC SampleDesc;
        UINT NodeMask;
        D3D12_CACHED_PIPELINE_STATE CachedPSO;
        D3D12_PIPELINE_STATE_FLAGS Flags;
    };

    struct ComputePipelineStateDesc {
        class RootSignature* pRootSignature;
        D3D12_SHADER_BYTECODE CS;
        UINT NodeMask;
        D3D12_CACHED_PIPELINE_STATE CachedPSO;
        D3D12_PIPELINE_STATE_FLAGS Flags;
    };

    /** D3D12_TEXTURE_COPY_LOCATION with an Rhi resource. */
    struct TextureCopyLocation {
        Resource* pResource;
        D3D12_TEXTURE_COPY_TYPE Type;
        union {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT PlacedFootprint;
            UINT SubresourceIndex;
        };
    };

    /** Sentinel: "no hint, use the conservative sync scope for this state". Not a valid D3D12_BARRIER_SYNC. */
    inline constexpr D3D12_BARRIER_SYNC kBarrierSyncUnspecified = static_cast<D3D12_BARRIER_SYNC>( ~0u );

    /** One transition of a batched TransitionBarriers() call. SyncBefore/SyncAfter optionally narrow the
        stage scope when the caller knows exactly which stages touch the resource. */
    struct ResourceTransition {
        Rhi::Resource* Resource = nullptr;
        D3D12_RESOURCE_STATES Before = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES After = D3D12_RESOURCE_STATE_COMMON;
        UINT Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        D3D12_BARRIER_SYNC SyncBefore = kBarrierSyncUnspecified;
        D3D12_BARRIER_SYNC SyncAfter = kBarrierSyncUnspecified;
    };

    /** One target of ClearBoundRenderTargets: `Rtv` must be what OMSetRenderTargets bound at `Slot`. */
    struct BoundRenderTargetClear {
        UINT Slot = 0;
        Resource* Target = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE Rtv = {};
        FLOAT Color[4] = {};
        /** UINT target: the colour is converted to integers, as ClearRenderTargetView does. */
        bool Integer = false;
    };

    /** The backend command list. The renderer records through the redundant-state filter in front of it
        (Rhi::CmdList, RhiCmdList.h), never through this directly. */
    class CommandList : public Object {
    public:
        virtual HRESULT Close() = 0;
        virtual HRESULT Reset( CommandAllocator* allocator, PipelineState* initialState ) = 0;

        virtual void SetPipelineState( PipelineState* pso ) = 0;
        virtual void SetGraphicsRootSignature( RootSignature* rs ) = 0;
        virtual void SetComputeRootSignature( RootSignature* rs ) = 0;
        virtual void SetDescriptorHeaps( UINT numHeaps, DescriptorHeap* const* heaps ) = 0;
        virtual void IASetPrimitiveTopology( D3D12_PRIMITIVE_TOPOLOGY topology ) = 0;
        virtual void RSSetViewports( UINT num, const D3D12_VIEWPORT* viewports ) = 0;
        virtual void RSSetScissorRects( UINT num, const D3D12_RECT* rects ) = 0;
        virtual void OMSetRenderTargets( UINT numRTs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
            BOOL singleHandleToRange, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv ) = 0;
        virtual void IASetIndexBuffer( const D3D12_INDEX_BUFFER_VIEW* view ) = 0;
        virtual void IASetVertexBuffers( UINT startSlot, UINT numViews, const D3D12_VERTEX_BUFFER_VIEW* views ) = 0;

        virtual void SetGraphicsRoot32BitConstants( UINT param, UINT num, const void* data, UINT destOffset ) = 0;
        virtual void SetComputeRoot32BitConstants( UINT param, UINT num, const void* data, UINT destOffset ) = 0;
        virtual void SetGraphicsRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE handle ) = 0;
        virtual void SetComputeRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE handle ) = 0;
        virtual void SetGraphicsRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS address ) = 0;
        virtual void SetComputeRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS address ) = 0;
        virtual void SetGraphicsRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS address ) = 0;
        virtual void SetComputeRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS address ) = 0;
        virtual void SetComputeRootUnorderedAccessView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS address ) = 0;

        virtual void TransitionBarriers( const ResourceTransition* transitions, UINT count ) = 0;
        /** A null entry is a global UAV barrier. */
        virtual void UAVBarriers( Resource* const* resources, UINT count, D3D12_BARRIER_SYNC syncHint ) = 0;
        /** Activates freshly placed `after` (left in RENDER_TARGET, contents discarded), retiring `before`
            (may be null; currently in `beforeState`) that shared its memory. */
        virtual void AliasingBarrier( Resource* before, D3D12_RESOURCE_STATES beforeState, Resource* after ) = 0;
        /** Starts `transitions` now and completes them at FinishTransitions (at the latest when the list closes), so
            the work recorded in between can overlap them. Nothing may touch the resources until then. Without
            fence barriers (Caps::FenceBarriers) the transitions complete here; 0 = nothing left pending. */
        virtual uint32_t BeginTransitions( const ResourceTransition* transitions, UINT count ) {
            TransitionBarriers( transitions, count );
            return 0;
        }
        virtual void FinishTransitions( uint32_t /*token*/ ) {}

        virtual void DrawInstanced( UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance ) = 0;
        virtual void DrawIndexedInstanced( UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance ) = 0;
        virtual void Dispatch( UINT x, UINT y, UINT z ) = 0;
        virtual void ExecuteIndirect( CommandSignature* sig, UINT maxCount, Resource* argBuffer, UINT64 argOffset,
            Resource* countBuffer, UINT64 countOffset ) = 0;

        virtual void ClearRenderTargetView( D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4], UINT numRects, const D3D12_RECT* rects ) = 0;
        virtual void ClearDepthStencilView( D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth,
            UINT8 stencil, UINT numRects, const D3D12_RECT* rects ) = 0;
        /** Clears bound render targets as a raster operation (D3D12 batched async clears where Caps::AsyncClears);
            otherwise the same as ClearRenderTargetView on each `Rtv`. */
        virtual void ClearBoundRenderTargets( UINT count, const BoundRenderTargetClear* clears ) {
            for ( UINT i = 0; i < count; ++i ) ClearRenderTargetView( clears[i].Rtv, clears[i].Color, 0, nullptr );
        }
        /** Clears the bound `dsv` (of `target`) as a raster operation where Caps::AsyncClears. A region's front/back
            selects array slices of the view only with Caps::AsyncClears; otherwise only its rectangle counts. */
        virtual void ClearBoundDepthStencil( Resource* target, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags,
            FLOAT depth, UINT8 stencil, UINT numRegions, const D3D12_BOX* regions ) {
            (void)target;
            D3D12_RECT rects[16];
            UINT done = 0;
            do {   // whole view when numRegions is 0
                const UINT n = numRegions - done < 16 ? numRegions - done : 16;
                for ( UINT i = 0; i < n; ++i ) {
                    const D3D12_BOX& b = regions[done + i];
                    rects[i] = { static_cast<LONG>( b.left ), static_cast<LONG>( b.top ), static_cast<LONG>( b.right ), static_cast<LONG>( b.bottom ) };
                }
                ClearDepthStencilView( dsv, flags, depth, stencil, n, n ? rects : nullptr );
                done += n;
            } while ( done < numRegions );
        }
        /** True when ClearBoundDepthStencil on the bound `dsv` would honour regions' front/back (array slices). */
        virtual bool CanClearBoundDepthSlices( Resource* target, D3D12_CPU_DESCRIPTOR_HANDLE dsv ) const {
            (void)target; (void)dsv;
            return false;
        }
        virtual void DiscardResource( Resource* resource ) = 0;
        virtual void CopyResource( Resource* dst, Resource* src ) = 0;
        virtual void CopyBufferRegion( Resource* dst, UINT64 dstOffset, Resource* src, UINT64 srcOffset, UINT64 bytes ) = 0;
        virtual void CopyTextureRegion( const TextureCopyLocation* dst, UINT dstX, UINT dstY, UINT dstZ,
            const TextureCopyLocation* src, const D3D12_BOX* srcBox ) = 0;

        /** Debug marker scopes (PIX / debug-utils labels). */
        virtual void BeginEvent( const wchar_t* wide, UINT wideLength, const char* narrow ) = 0;
        virtual void EndEvent() = 0;

        /** Returns the FFX error code of the last dispatch that ran. Rebind heaps, root signatures and pipelines afterwards. */
        virtual int32_t DispatchFsr( FsrContext* /*context*/, const FsrDispatch& /*dispatch*/ ) { return E_NOTIMPL; }
        /** The next Present of a SwapchainDesc::FrameGeneration swapchain shows a generated picture before this one. Depth and
            velocity in FrameGenInputState; `hudless`, the final image without the HUD, in COMMON until after that Present. */
        virtual int32_t PrepareFrameGeneration( class Swapchain* /*swapchain*/, Resource* /*depth*/, Resource* /*velocity*/, Resource* /*hudless*/,
            const FrameGenerationView& /*view*/ ) { return E_NOTIMPL; }

        // --- GPU timestamps (direct lists); the heap comes from Device::CreateTimestampHeap ---
        virtual bool IsDirect() const { return true; }
        virtual void WriteTimestamp( QueryHeap* /*heap*/, UINT /*index*/ ) {}
        /** Copies `count` ticks (uint64_t each) into the readback buffer `dst`. */
        virtual void ResolveTimestamps( QueryHeap* /*heap*/, UINT /*first*/, UINT /*count*/, Resource* /*dst*/, UINT64 /*dstOffset*/ ) {}

        // --- Inline ray tracing; only called when Caps::RayQuery is set ---
        virtual void BuildRaytracingAccelerationStructure( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& /*desc*/,
            UINT /*numPostbuildInfo*/, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* /*postbuildInfo*/ ) {}
        virtual void CopyRaytracingAccelerationStructure( D3D12_GPU_VIRTUAL_ADDRESS /*dst*/, D3D12_GPU_VIRTUAL_ADDRESS /*src*/,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE /*mode*/ ) {}
        /** Makes finished acceleration-structure builds/copies visible to later builds and ray queries. */
        virtual void AccelerationStructureBarrier() {}
    };

    class CommandQueue : public Object {
    public:
        virtual void ExecuteCommandLists( UINT count, CommandList* const* lists ) = 0;
        virtual HRESULT Signal( Fence* fence, UINT64 value ) = 0;
        virtual HRESULT Wait( Fence* fence, UINT64 value ) = 0;
        /** Maps tiles of a reserved resource (Device::CreateReservedResource) onto `heap`, or unmaps them (heap null,
            D3D12_TILE_RANGE_FLAG_NULL). Queue ordered, like a submit. Only when Caps::TiledResourcesTier is set. */
        virtual void UpdateTileMappings( Resource* /*resource*/, UINT /*numRegions*/, const D3D12_TILED_RESOURCE_COORDINATE* /*coords*/,
            const D3D12_TILE_REGION_SIZE* /*sizes*/, Heap* /*heap*/, UINT /*numRanges*/, const D3D12_TILE_RANGE_FLAGS* /*rangeFlags*/,
            const UINT* /*heapStartOffsets*/, const UINT* /*rangeTileCounts*/ ) {}
        /** ExecuteCommandLists followed by Signal; Vulkan folds both into one submit. */
        virtual HRESULT ExecuteCommandListsAndSignal( UINT count, CommandList* const* lists, Fence* fence, UINT64 value ) {
            ExecuteCommandLists( count, lists );
            return Signal( fence, value );
        }
    };

    struct SwapchainDesc {
        HWND        Window = nullptr;
        UINT        Width = 0;
        UINT        Height = 0;
        UINT        BufferCount = 2;
        DXGI_FORMAT Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        /** DXGI_SWAP_CHAIN_FLAG_* bits (ALLOW_TEARING, FRAME_LATENCY_WAITABLE_OBJECT). */
        UINT        Flags = 0;
        /** Needs Caps::FrameGeneration or Caps::DlssFrameGeneration. */
        FrameGen    FrameGeneration = FrameGen::None;
    };
    /** AMD's code reads the inputs itself, for NVIDIA's the host copies them. */
    constexpr D3D12_RESOURCE_STATES FrameGenInputState( FrameGen kind ) {
        return kind == FrameGen::Dlss ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }

    class Swapchain : public Object {
    public:
        virtual HRESULT GetBuffer( UINT index, Resource** outBuffer ) = 0;
        /** Images actually created; Vulkan may hand out more than requested. */
        virtual UINT GetBufferCount() = 0;
        /** Vulkan acquires here, lazily once per frame; the next submit on the present queue waits for it. */
        virtual UINT GetCurrentBackBufferIndex() = 0;
        /** DXGI semantics: syncInterval 0/1, DXGI_PRESENT_* flags. */
        virtual HRESULT Present( UINT syncInterval, UINT flags ) = 0;
        virtual HRESULT ResizeBuffers( UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags ) = 0;
        virtual HANDLE GetFrameLatencyWaitableObject() = 0;
        virtual HRESULT SetMaximumFrameLatency( UINT maxLatency ) = 0;
        /** Blocks until at most SetMaximumFrameLatency presents are outstanding. Vulkan's stand-in for the DXGI
            waitable; the D3D12 swapchain returns at once, wait on GetFrameLatencyWaitableObject there. */
        virtual void WaitForFrameLatency( DWORD timeoutMs ) = 0;
        /** Switches the swapchain to HDR10 (ST.2084 / Rec.2020) and publishes `metadata`. False when refused. */
        virtual bool SetHdr10( const DXGI_HDR_METADATA_HDR10* metadata ) = 0;
        /** Luminance of the output the window is on, if it is in HDR mode. */
        virtual bool GetContainingOutputHdr( float& maxNits, float& minNits, float& maxFullFrameNits ) = 0;
    };

    /** CreateRootSignature: a root-constant parameter without a fixed push offset. */
    constexpr uint32_t kAutoPushOffset = 0xFFFFFFFFu;
    /** CreateRootSignature: root constants kept a uniform buffer on Vulkan (set once or a few times per frame), never
        pushed; = GD_PUSH_KEEP_UBO of Shaders/D3D12/include/PushLayout.hlsli. */
    constexpr uint32_t kUboPushOffset = 0xFFFFFFFEu;

    /** What the device can do; filled once at creation. */
    struct Caps {
        Backend      Api = Backend::D3D12;
        ShaderTarget Shaders = ShaderTarget::DXIL;
        bool EnhancedBarriers = false;
        /** D3D12: the driver implements the batched async clears natively (ClearBoundRenderTargetViews,
            ClearBoundDepthStencilView); the runtime fallback is never enabled. */
        bool AsyncClears = false;
        /** D3D12: fence barriers tier 1 (SignalBarrier/WaitBarrier on command-list scoped fences). */
        bool FenceBarriers = false;
        bool LayeredRendering = false;
        bool TypedUAVLoadAdditionalFormats = false;
        /** Native 16-bit shader ops (D3D12_OPTIONS4; Vulkan shaderFloat16); Polaris lacks them and rejects such DXIL,
            Pascal has no shaderFloat16. */
        bool Native16BitShaderOps = true;
        /** ConstantBuffer<T> can be read from the bindless heap. Vulkan without update-after-bind uniform buffers for the
            whole heap (GTX 10xx: 90) has none: GD_HEAP_CB reads those CBVs as StructuredBuffer<T> instead. */
        bool HeapConstantBuffers = true;
        /** The backend's native escape hatches (D3D12Rhi::Native*) may be used. False when the device lives in the 64-bit
            render host (-GRENDERHOST), or with -RENDERHOSTPARITY to compare the same feature set in this process. */
        bool NativeAccess = true;
        /** Root signature 1.1 (per-parameter data-static promises reach the driver). */
        bool RootSignature11 = false;
        bool GpuUploadHeap = false;
        /** Render host: a GPU_UPLOAD buffer is memory shared with the game plus the host's own buffer the GPU reads, filled
            from it at each submit. */
        bool MirroredReads = false;
        /** The heap for a mapped buffer the GPU reads in place, not just copies from. */
        D3D12_HEAP_TYPE MappedReadHeap() const { return MirroredReads ? D3D12_HEAP_TYPE_GPU_UPLOAD : D3D12_HEAP_TYPE_UPLOAD; }
        bool TearingSupported = false;
        /** Render host: AMD's frame generation DLL is there (SwapchainDesc::FrameGeneration). */
        bool FrameGeneration = false;
        /** AMD Anti-Lag 2 answered in the 64-bit render host. */
        bool AntiLag2 = false;
        /** NVIDIA Reflex works in the 64-bit render host. */
        bool Reflex = false;
        DlssState Dlss = DlssState::NoRenderHost;
        DlssFgState DlssFrameGeneration = DlssFgState::NoDlss;
        /** Inline ray queries from compute (DXR tier 1.1). */
        bool RayQuery = false;
        /** Vertex and pixel shaders may write UAVs (always on D3D12; Vulkan needs the stores-and-atomics features). */
        bool ShaderStoresAllStages = true;
        /** Hull/domain stages with patch topologies (always on D3D12; Vulkan needs the tessellationShader feature). */
        bool Tessellation = true;
        /** The GPU shares system memory (D3D12 UMA / Vulkan integrated device type): a mobile or APU iGPU. */
        bool Integrated = false;
        /** Dedicated video memory in bytes (D3D12: the local segment's budget, ~90% of the card; Vulkan: the largest
            device-local heap). Sizes VRAM-hungry defaults by GPU class; 0 = unknown. */
        UINT64 DedicatedVideoMemory = 0;
        /** D3D12 only: the UMA's CPU and GPU caches are coherent (ARCHITECTURE1.CacheCoherentUMA). Logged for now. */
        bool CacheCoherentUma = false;
        /** Vulkan: root constants with an explicit push offset (D3D12RootLayout::AddConstantsAt, the shared
            include/RootLayout_*.hlsli headers) are pushed there, SPIR-V is compiled with those headers' push blocks,
            and every other root constant is a uniform buffer. Needs 256 push-constant bytes (every
            desktop GPU has them); without, every root constant is a uniform buffer and GPU-written ExecuteIndirects
            with root-constant tokens are skipped, so the frame misses geometry. Unused on D3D12. */
        bool PushLayouts = false;
        /** Vulkan: ResourceDescriptorHeap maps onto VK_EXT_descriptor_heap (DXC -fspv-use-descriptor-heap) with this
            byte stride per heap slot; 0 = the emulated heap (a mutable descriptor array). Unused on D3D12. */
        UINT NativeDescriptorHeapStride = 0;
        /** D3D12_TILED_RESOURCES_TIER of the device; 0 = no reserved resources through the RHI (Vulkan for now). */
        UINT TiledResourcesTier = 0;
        UINT VendorId = 0;
        LUID AdapterLuid = {};
    };

    /** Resource-creation options that are not part of D3D12_RESOURCE_DESC. */
    enum ResourceFlags : uint32_t {
        RESOURCE_FLAG_NONE = 0,
        /** Texture created barrier-layout tracked where the backend distinguishes (D3D12 with enhanced barriers);
            the default is legacy D3D12_RESOURCE_STATES tracking. Vulkan images always have layouts. */
        RESOURCE_FLAG_TRACK_LAYOUT = 1u << 0,
    };

    class Device : public Object {
    public:
        virtual const Caps& GetCaps() const = 0;
        virtual const char* GetDescription() const = 0;
        virtual HRESULT GetDeviceRemovedReason() const = 0;
        /** Luminance of the first output on this adapter that is in HDR mode; false when none is. */
        virtual bool GetHdrOutput( float& maxNits, float& minNits, float& maxFullFrameNits ) const = 0;

        virtual CommandQueue* GetDirectQueue() const = 0;
        virtual CommandQueue* GetCopyQueue() const = 0;

        /** Bit n set: 2D attachments of `format` that shaders also sample support n samples (n = 1, 2, 4, 8). */
        virtual UINT GetSupportedSampleCounts( DXGI_FORMAT format, bool depthStencil ) const = 0;

        // --- Resources ---
        virtual HRESULT CreateResource( D3D12_HEAP_TYPE heapType, const D3D12_RESOURCE_DESC* desc,
            D3D12_RESOURCE_STATES initialState, const D3D12_CLEAR_VALUE* clearValue, Resource** outResource,
            uint32_t flags = RESOURCE_FLAG_NONE ) = 0;
        virtual HRESULT CreateHeap( const D3D12_HEAP_DESC* desc, Heap** outHeap ) = 0;
        /** Texture with virtual address space only; CommandQueue::UpdateTileMappings backs it. Caps::TiledResourcesTier. */
        virtual HRESULT CreateReservedResource( const D3D12_RESOURCE_DESC* /*desc*/, D3D12_RESOURCE_STATES /*initialState*/,
            Resource** /*outResource*/ ) { return E_NOTIMPL; }
        /** ID3D12Device::GetResourceTiling for subresources 0..*numSubresourceTilings-1. */
        virtual void GetResourceTiling( Resource* /*resource*/, UINT* numTiles, D3D12_PACKED_MIP_INFO* packed, D3D12_TILE_SHAPE* shape,
            UINT* numSubresourceTilings, D3D12_SUBRESOURCE_TILING* /*tilings*/ ) const {
            if ( numTiles ) *numTiles = 0;
            if ( packed ) *packed = {};
            if ( shape ) *shape = {};
            if ( numSubresourceTilings ) *numSubresourceTilings = 0;
        }
        /** Placed texture, born in RENDER_TARGET with undefined contents (render-graph arena). */
        virtual HRESULT CreatePlacedRenderTarget( Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
            const D3D12_CLEAR_VALUE* clearValue, Resource** outResource ) = 0;
        virtual D3D12_RESOURCE_ALLOCATION_INFO GetResourceAllocationInfo( const D3D12_RESOURCE_DESC& desc ) const = 0;
        virtual void GetCopyableFootprints( const D3D12_RESOURCE_DESC* desc, UINT firstSubresource, UINT numSubresources,
            UINT64 baseOffset, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* numRows, UINT64* rowSizes, UINT64* totalBytes ) const = 0;
        /** Zero sizes when Caps::RayQuery is unset. */
        virtual void GetRaytracingAccelerationStructurePrebuildInfo( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& /*inputs*/,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO& info ) const { info = {}; }

        // --- Descriptors ---
        virtual HRESULT CreateDescriptorHeap( const D3D12_DESCRIPTOR_HEAP_DESC* desc, DescriptorHeap** outHeap ) = 0;
        virtual UINT GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE type ) const = 0;
        virtual void CreateShaderResourceView( Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) = 0;
        virtual void CreateUnorderedAccessView( Resource* resource, Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
            D3D12_CPU_DESCRIPTOR_HANDLE dest ) = 0;
        virtual void CreateRenderTargetView( Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) = 0;
        virtual void CreateDepthStencilView( Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) = 0;
        virtual void CreateConstantBufferView( const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) = 0;

        // --- Pipelines ---
        /** Takes the 1.1 form; a device without 1.1 drops the per-parameter promises (always valid, see D3D12RootLayout).
            Bit i of `perDrawConstants` marks root constants i as set per draw (ExecuteIndirect tokens); D3D12 ignores it.
            `pushOffsets` is null or holds, per root parameter, the push-constant offset in dwords of root constants
            (kAutoPushOffset: none; kUboPushOffset: keep a uniform buffer). Vulkan uses them when Caps::PushLayouts
            is on; D3D12 ignores them. */
        /** The one sampler that root signatures with SAMPLER_HEAP_DIRECTLY_INDEXED read: SamplerDescriptorHeap[0] on D3D12, s0 of
            the pixel shader on Vulkan. Set it before the first of them; later only with the GPU idle and no list open.
            False = a change needs new root signatures and pipelines (Vulkan descriptor heaps embed samplers). */
        virtual bool SetMaterialSampler( const D3D12_STATIC_SAMPLER_DESC& desc ) = 0;
        virtual HRESULT CreateRootSignature( const D3D12_ROOT_SIGNATURE_DESC1& desc, const char* debugName, RootSignature** outRootSig,
            uint32_t perDrawConstants, const uint32_t* pushOffsets ) = 0;
        virtual HRESULT CreateGraphicsPipelineState( const GraphicsPipelineStateDesc* desc, PipelineState** outPso ) = 0;
        virtual HRESULT CreateComputePipelineState( const ComputePipelineStateDesc* desc, PipelineState** outPso ) = 0;
        virtual HRESULT CreateCommandSignature( const D3D12_COMMAND_SIGNATURE_DESC* desc, RootSignature* rootSig,
            CommandSignature** outSig ) = 0;

        // --- Command recording and sync ---
        virtual HRESULT CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE type, CommandAllocator** outAllocator ) = 0;
        /** Created recording (D3D12 semantics); Close() it before the first Reset(). */
        virtual HRESULT CreateCommandList( D3D12_COMMAND_LIST_TYPE type, CommandAllocator* allocator, PipelineState* initialState,
            CommandList** outList ) = 0;
        virtual HRESULT CreateFence( UINT64 initialValue, Fence** outFence ) = 0;
        /** FSR `desc.Version` 1-3 next to the device; `shared` receives the textures FSR 3 wants from the caller. */
        virtual HRESULT CreateFsrContext( const FsrContextDesc& /*desc*/, FsrContext** /*outContext*/ ) { return E_NOTIMPL; }
        /** `count` timestamps for the direct queue, and its ticks per second. */
        virtual HRESULT CreateTimestampHeap( UINT /*count*/, QueryHeap** /*outHeap*/, UINT64* /*frequency*/ ) { return E_NOTIMPL; }
        virtual HRESULT CreateSwapchain( const SwapchainDesc& desc, Swapchain** outSwapchain ) = 0;
    };

} // namespace Rhi
