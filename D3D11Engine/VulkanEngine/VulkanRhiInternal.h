#pragma once
#include "../RHI/GpuDebug.h"
// Implementation classes of the Vulkan RHI, shared by the VulkanRhi*.cpp files. Nothing outside
// VulkanEngine/ includes this; the renderer only sees Rhi:: interfaces (RHI/Rhi.h).
#include "VulkanCommon.h"
#include "VulkanDevice.h"
#include "../RHI/Rhi.h"
#include <vma/vk_mem_alloc.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace VulkanRhi {
    using Microsoft::WRL::ComPtr;

    class DeviceImpl;
    class ResourceImpl;
    class QueueImpl;

    // ---- Formats (VulkanRhiFormats.cpp) ---------------------------------------------------------

    struct FormatInfo {
        VkFormat Format = VK_FORMAT_UNDEFINED;
        uint32_t BlockBytes = 0;    // bytes per texel, or per 4x4 block when compressed
        uint32_t BlockDim = 1;      // 1, or 4 for block-compressed formats
    };
    /** Concrete format for an image or view; TYPELESS picks the family's default member. */
    FormatInfo GetFormatInfo( DXGI_FORMAT format );
    VkFormat ToVkFormat( DXGI_FORMAT format );
    /** The image format for a D3D12 resource format, honouring depth use of TYPELESS formats. */
    VkFormat ToVkImageFormat( DXGI_FORMAT format, bool depthStencil );
    bool IsDepthFormat( VkFormat format );
    bool HasStencil( VkFormat format );
    VkImageAspectFlags AspectOf( VkFormat format );
    bool IsTypeless( DXGI_FORMAT format );
    /** Typed members of a TYPELESS format's family (VkImageFormatListCreateInfo keeps compression on mutable images). */
    uint32_t ViewFormatFamily( DXGI_FORMAT format, VkFormat* out, uint32_t capacity );
    /** SRV swizzle: D3D12's component mapping composed with what X8/A8 formats return in D3D. */
    VkComponentMapping SrvSwizzle( DXGI_FORMAT format, UINT mapping );

    // ---- Barrier mapping (VulkanRhiCommandList.cpp) -----------------------------------------------

    struct StateSync {
        VkPipelineStageFlags2 Stages = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2 Access = VK_ACCESS_2_NONE;
        VkImageLayout Layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };
    StateSync MapState( D3D12_RESOURCE_STATES state, const ResourceImpl* resource );

    // ---- Descriptors ------------------------------------------------------------------------------

    /** Key of a cached image view; RTV/DSV descriptors resolve their view through it at bind time. */
    struct ViewKey {
        VkImageViewType Type = VK_IMAGE_VIEW_TYPE_2D;
        VkFormat Format = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags Aspect = 0;
        VkImageUsageFlags Usage = 0;
        uint32_t BaseMip = 0;
        uint32_t MipCount = 1;
        uint32_t BaseLayer = 0;
        uint32_t LayerCount = 1;
        // VkComponentSwizzle per channel, packed: every descriptor record carries a key (SRVs only; others identity).
        uint8_t Swizzle[4] = {};
        void SetSwizzle( const VkComponentMapping& m ) {
            Swizzle[0] = static_cast<uint8_t>( m.r ); Swizzle[1] = static_cast<uint8_t>( m.g );
            Swizzle[2] = static_cast<uint8_t>( m.b ); Swizzle[3] = static_cast<uint8_t>( m.a );
        }
        VkComponentMapping Components() const {
            return { static_cast<VkComponentSwizzle>( Swizzle[0] ), static_cast<VkComponentSwizzle>( Swizzle[1] ),
                static_cast<VkComponentSwizzle>( Swizzle[2] ), static_cast<VkComponentSwizzle>( Swizzle[3] ) };
        }
        bool operator==( const ViewKey& o ) const {
            return Type == o.Type && Format == o.Format && Aspect == o.Aspect && Usage == o.Usage && BaseMip == o.BaseMip
                && MipCount == o.MipCount && BaseLayer == o.BaseLayer && LayerCount == o.LayerCount
                && std::memcmp( Swizzle, o.Swizzle, sizeof( Swizzle ) ) == 0;
        }
    };

    /** One D3D12 descriptor slot. CPU handles point at these; GPU handles encode (heap id, index). */
    struct Descriptor {
        enum class Kind : uint8_t { None, SampledImage, StorageImage, UniformBuffer, StorageBuffer, RenderTarget, DepthStencil };
        Kind Type = Kind::None;
        ResourceImpl* Resource = nullptr;   // non-owning, like a D3D12 descriptor
        VkImageView View = VK_NULL_HANDLE;  // SRV/UAV
        ViewKey Key;                        // RTV/DSV
        VkBuffer Buffer = VK_NULL_HANDLE;
        VkDeviceSize Offset = 0;
        VkDeviceSize Range = 0;
    };
    // 65536 records back the shader-visible heap alone: growing this costs 32-bit VA in every heap.
    static_assert( sizeof( Descriptor ) <= 80, "Descriptor record grew" );

    inline int64_t QpcNow() {
        LARGE_INTEGER t = {};
        QueryPerformanceCounter( &t );
        return t.QuadPart;
    }

    /** CPU-side recording counters; command lists add theirs at Close and the swapchain logs them per frame. */
    struct RecordStats {
        uint32_t Draws = 0;      // draws reaching the command buffer, replayed ones included
        uint32_t Replayed = 0;   // ExecuteIndirect commands replayed on the CPU
        uint32_t Pushes = 0;     // vkCmdPushDescriptorSetKHR calls
        uint32_t Writes = 0;     // descriptors those pushes wrote
        uint32_t Scopes = 0;     // vkCmdBeginRendering calls
        uint32_t PushConstants = 0;   // vkCmdPushConstants calls
        uint32_t PushConstantBytes = 0;
        uint32_t ConstUploads = 0;        // root constants copied to the upload ring for a uniform-buffer read
        uint32_t ConstUploadBytes = 0;
        uint32_t ConstUboReused = 0;      // uniform copies served by an earlier upload of the same bytes in the list
        uint32_t ConstUboWritesSkipped = 0;   // their binding already held that copy
        uint32_t WritesConstUbo = 0;      // push-descriptor writes by kind: root constants read as uniform buffers,
        uint32_t WritesRootCbv = 0;       // root CBVs, root SRV/UAVs, descriptor table slots
        uint32_t WritesRootBuffer = 0;
        uint32_t WritesTable = 0;
        uint32_t DgcUboFallbacks = 0;     // ExecuteIndirects replayed because a shader reads a token's constants as a UBO
        uint32_t Generated = 0;       // ExecuteIndirect calls run as device-generated commands
        int64_t IndirectTicks = 0;     // QPC ticks inside ExecuteIndirect, CPU replay included
        int64_t DrawTicks = 0;         // inside direct draws and dispatches
        int64_t PushTicks = 0;         // inside vkCmdPushDescriptorSetKHR
        int64_t DriverDrawTicks = 0;   // inside the vkCmdDraw*/vkCmdDispatch* calls
        int64_t DgcSetupTicks = 0;     // device-generated ExecuteIndirect: preprocess size + allocation
        int64_t DgcPrepareTicks = 0;   // its PrepareDraw (render scope, dynamic state, bindings)
        int64_t DgcExecTicks = 0;      // inside vkCmdExecuteGeneratedCommandsEXT
        uint32_t HostMirrors = 0;      // buffer copies tracked for a CPU replay of their indirect arguments
    };

    /** -VKLOWERLOG: one command list's use of one root-constant parameter, merged into the device at Close. */
    struct ConstUse {
        const class RootSignatureImpl* Rs = nullptr;
        uint32_t Param = 0;
        uint32_t Sets = 0;      // Set*Root32BitConstants calls
        uint32_t Flushes = 0;   // times changed data reached a draw/dispatch (a uniform-buffer upload each)
        std::vector<uint64_t> Values;   // content hash per flush
    };

    /** Adds the ticks spent in its scope to `sink`, with -VKRECORDTICKS only (GpuDebug::VkRecordTicks). */
    struct TickScope {
        explicit TickScope( int64_t& sink ) : Sink( sink ), Start( GpuDebug::VkRecordTicks() ? QpcNow() : 0 ) {}
        ~TickScope() { if ( Start ) Sink += QpcNow() - Start; }
        int64_t& Sink;
        int64_t Start;
    };

    /** Live RHI objects and resource bytes, for the -VKMEMLOG telemetry: one relaxed atomic per create/destroy. */
    enum class Live : uint32_t { Resource, View, DescriptorHeap, RootSignature, Pipeline, CommandSignature, Heap, Fence,
        CommandAllocator, CommandList, Count };
    inline std::array<std::atomic<int32_t>, static_cast<size_t>( Live::Count )> g_Live{};
    /** Bytes of live resource wrappers by heap: default, upload, readback, GPU upload, placed (heaps). */
    inline std::array<std::atomic<int64_t>, 5> g_LiveBytes{};
    inline void CountLive( Live kind, int32_t delta ) { g_Live[static_cast<size_t>( kind )].fetch_add( delta, std::memory_order_relaxed ); }
    template<Live K> struct LiveTag {
        LiveTag() { CountLive( K, 1 ); }
        LiveTag( const LiveTag& ) { CountLive( K, 1 ); }
        LiveTag& operator=( const LiveTag& ) { return *this; }
        ~LiveTag() { CountLive( K, -1 ); }
    };

    // ---- Objects ----------------------------------------------------------------------------------

    class ResourceImpl final : public Rhi::Resource {
    public:
        ResourceImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~ResourceImpl() override;

        D3D12_RESOURCE_DESC GetDesc() const override { return m_Desc; }
        D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const override { return m_Va; }
        HRESULT Map( UINT subresource, const D3D12_RANGE* readRange, void** data ) override;
        void Unmap( UINT subresource, const D3D12_RANGE* writtenRange ) override;
        void SetName( LPCWSTR name ) override;
        void SetNameA( const char* name, UINT length ) override;

        bool IsBuffer() const { return m_Buffer != VK_NULL_HANDLE; }
        uint32_t SubresourceCount() const { return m_Mips * m_Layers; }
        /** Cached view; created on first use and destroyed with the image. */
        VkImageView GetView( const ViewKey& key );
        /** Drops every cached view (swapchain images that were rebuilt). */
        void ReleaseViews();
        /** CPU address of a host-visible buffer, mapped on first use and kept; null for device-local memory. */
        const uint8_t* HostPointer();
        /** Device-local buffers: the host buffer the last recorded copy filled [dstOffset, +size) from (null clears). */
        void SetHostMirror( ResourceImpl* source, UINT64 srcOffset, UINT64 dstOffset, UINT64 size );
        /** Host bytes behind `offset` per that copy, and how many follow; false if no mirror covers it. */
        bool MirroredHostPointer( UINT64 offset, const uint8_t*& outData, UINT64& outAvailable );
        /** Adds the allocation's size to the -VKMEMLOG live bytes of its heap type. */
        void TrackBytes( VmaAllocator allocator, D3D12_HEAP_TYPE heap ) {
            VmaAllocationInfo info = {};
            vmaGetAllocationInfo( allocator, m_Allocation, &info );
            m_LiveSlot = heap == D3D12_HEAP_TYPE_UPLOAD ? 1u : heap == D3D12_HEAP_TYPE_READBACK ? 2u : heap == D3D12_HEAP_TYPE_GPU_UPLOAD ? 3u : 0u;
            m_LiveBytes = static_cast<int64_t>( info.size );
            g_LiveBytes[m_LiveSlot].fetch_add( m_LiveBytes, std::memory_order_relaxed );
        }

        DeviceImpl* m_Device;
        D3D12_RESOURCE_DESC m_Desc = {};
        D3D12_HEAP_TYPE m_HeapType = D3D12_HEAP_TYPE_DEFAULT;
        VmaAllocation m_Allocation = VK_NULL_HANDLE;
        VkBuffer m_Buffer = VK_NULL_HANDLE;
        VkDeviceSize m_Size = 0;
        VkDeviceAddress m_DeviceAddress = 0;   // with device-generated commands or descriptor heaps only
        uint32_t m_BufferId = 0;
        D3D12_GPU_VIRTUAL_ADDRESS m_Va = 0;
        VkImage m_Image = VK_NULL_HANDLE;
        bool m_OwnsImage = true;
        bool m_IsSwapchain = false;
        VkFormat m_Format = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags m_Aspect = 0;
        VkImageUsageFlags m_Usage = 0;
        VkExtent3D m_Extent = {};
        uint32_t m_Mips = 1;
        uint32_t m_Layers = 1;
        /** Layout per subresource (mip + layer * mips) as of the last recorded barrier. */
        std::vector<VkImageLayout> m_Layouts;
        /** Reserved (sparse residency) image: memory comes from QueueImpl::UpdateTileMappings, in 64 KB blocks. */
        bool m_Sparse = false;
        VkExtent3D m_SparseGranularity = {};   // texels per block
        uint32_t m_MipTailFirstLod = 0;        // first mip of the mip tail (bound as opaque memory)
        VkDeviceSize m_MipTailOffset = 0;
        VkDeviceSize m_MipTailSize = 0;

    private:
        std::mutex m_ViewMutex;
        std::vector<std::pair<ViewKey, VkImageView>> m_Views;
        std::atomic<uint8_t*> m_HostPointer{ nullptr };
        std::atomic<uint32_t> m_MapCount{ 0 };   // outstanding Map() calls; D3D12 may release a mapped resource
        ComPtr<ResourceImpl> m_MirrorSource;   // guarded by m_ViewMutex, like the three below
        UINT64 m_MirrorSrcOffset = 0;
        UINT64 m_MirrorDstOffset = 0;
        UINT64 m_MirrorSize = 0;
        LiveTag<Live::Resource> m_LiveTag;
    public:
        int64_t m_LiveBytes = 0;     // added to g_LiveBytes[m_LiveSlot] at creation, taken off on release
        uint32_t m_LiveSlot = 0;
    };

    class DescriptorHeapImpl final : public Rhi::DescriptorHeap {
    public:
        DescriptorHeapImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~DescriptorHeapImpl() override;
        D3D12_DESCRIPTOR_HEAP_DESC GetDesc() const override { return m_Desc; }
        D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandleForHeapStart() const override {
            return { reinterpret_cast<SIZE_T>( m_Records.get() ) };
        }
        D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandleForHeapStart() const override {
            return { static_cast<UINT64>( m_Id ) << 32 };
        }

        bool Contains( SIZE_T cpu ) const {
            const SIZE_T begin = reinterpret_cast<SIZE_T>( m_Records.get() );
            return cpu >= begin && cpu < begin + m_Desc.NumDescriptors * sizeof( Descriptor );
        }
        uint32_t IndexOf( SIZE_T cpu ) const {
            return static_cast<uint32_t>( ( cpu - reinterpret_cast<SIZE_T>( m_Records.get() ) ) / sizeof( Descriptor ) );
        }

        DeviceImpl* m_Device;
        D3D12_DESCRIPTOR_HEAP_DESC m_Desc = {};
        std::unique_ptr<Descriptor[]> m_Records;
        uint32_t m_Id = 0;
        VkDescriptorPool m_Pool = VK_NULL_HANDLE;   // shader-visible CBV_SRV_UAV heaps only (emulated heap)
        VkDescriptorSet m_Set = VK_NULL_HANDLE;
        // Shader-visible CBV_SRV_UAV heaps with VK_EXT_descriptor_heap: the Vulkan resource heap, slot i at i * stride,
        // then the implementation's reserved range. Host-visible and persistently mapped; records are mirrored into it.
        VkBuffer m_HeapBuffer = VK_NULL_HANDLE;
        VmaAllocation m_HeapAllocation = VK_NULL_HANDLE;
        uint8_t* m_HeapCpu = nullptr;
        VkDeviceAddress m_HeapAddress = 0;
        VkDeviceSize m_HeapSize = 0;
        VkDeviceSize m_ReservedOffset = 0;
        /** Bindable on the GPU: a descriptor set (emulated) or a resource heap (native). */
        bool ShaderVisible() const { return m_Set != VK_NULL_HANDLE || m_HeapBuffer != VK_NULL_HANDLE; }
        LiveTag<Live::DescriptorHeap> m_LiveTag;
    };

    /** Push data a root signature may use with descriptor heaps (the command list keeps a shadow of this size). */
    static constexpr uint32_t kMaxHeapPushData = 512;

    /** Root signature lowered to a push-descriptor set (set 0) plus the bindless heap (set 1), or with descriptor heaps
        to descriptor mappings plus push data. */
    class RootSignatureImpl final : public Rhi::RootSignature {
    public:
        struct TableSlot {
            uint32_t Binding = 0;
            VkDescriptorType Type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            uint32_t Offset = 0;   // descriptors from the table start
        };
        struct Param {
            D3D12_ROOT_PARAMETER_TYPE Kind = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            uint32_t Binding = 0;          // constants / root descriptors
            VkDescriptorType Type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            uint32_t ConstDwords = 0;      // 32BIT_CONSTANTS
            uint32_t ConstOffset = 0;      // DWORD offset into the command list's constant shadow
            uint32_t PushOffset = kNoPush; // byte offset in the push-constant range (per-draw constants)
            bool PerDraw = false;          // 32BIT_CONSTANTS marked per draw (ExecuteIndirect constants)
            VkShaderStageFlags PushStages = 0;      // stages its push range reaches (their push block declares it)
            VkShaderStageFlags PushCmdStages = 0;   // stages to name when pushing it: every range over its bytes
            std::vector<TableSlot> Table;  // DESCRIPTOR_TABLE
            uint32_t DataOffset = kNoPush; // descriptor heaps: push-data byte offset of its table index (4 B) or address (8 B)
        };

        static constexpr uint32_t kNoPush = UINT32_MAX;

        RootSignatureImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~RootSignatureImpl() override;
        void SetName( LPCWSTR name ) override;

        DeviceImpl* m_Device;
        std::vector<Param> m_Params;
        uint32_t m_ConstDwords = 0;
        uint32_t m_PushDescriptorCount = 0;
        uint32_t m_PushConstantParams = 0;   // parameters with a push-constant range
        std::string m_Name;                  // debug name, for the -VKLOWERLOG report
        VkDescriptorSetLayout m_PushLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_Layout = VK_NULL_HANDLE;
        std::vector<VkSampler> m_StaticSamplers;
        // Descriptor heaps (no layouts): what each set-0 binding reads, chained into every stage of its pipelines.
        std::vector<VkDescriptorSetAndBindingMappingEXT> m_Mappings;
        std::vector<VkSamplerCreateInfo> m_EmbeddedSamplers;   // static samplers; the mappings point into it
        uint32_t m_PushDataBytes = 0;    // push data each draw needs: push constants, then table indices and addresses
        uint64_t m_MappingHash = 0;      // keys shared pipelines (they have no layout handle to tell signatures apart)
        LiveTag<Live::RootSignature> m_LiveTag;
    };

    class PipelineStateImpl final : public Rhi::PipelineState {
    public:
        PipelineStateImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~PipelineStateImpl() override;
        void SetName( LPCWSTR name ) override;

        DeviceImpl* m_Device;
        VkPipeline m_Pipeline = VK_NULL_HANDLE;
        VkPipelineBindPoint m_BindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        ComPtr<RootSignatureImpl> m_RootSig;
        uint32_t m_ColorCount = 0;   // attachments the rendering scope must present to this pipeline
        bool m_HasDepth = false;
        bool m_DynamicStride = true;   // false without vertex bindings: binding it invalidates the strides set so far
        const wchar_t* m_CrumbName = nullptr;   // "File.hlsl:Entry" of its shaders (interned), for breadcrumbs
        uint32_t m_UboFallback = 0;  // push-constant parameters some stage still reads as a uniform buffer
        /** vkCmdExecuteGeneratedCommandsEXT preprocess sizes by layout and size class, queried once each. */
        VkMemoryRequirements PreprocessRequirements( VkIndirectCommandsLayoutEXT layout, uint32_t sequences );
        struct PreprocessSize { VkIndirectCommandsLayoutEXT Layout; uint32_t Sequences; VkMemoryRequirements Req; };
        std::mutex m_PreprocessMutex;
        std::vector<PreprocessSize> m_PreprocessSizes;

        /** Graphics state set at bind time, so PSOs that differ only here share one VkPipeline. */
        struct Dynamic {
            VkCullModeFlags CullMode = VK_CULL_MODE_NONE;
            VkFrontFace FrontFace = VK_FRONT_FACE_CLOCKWISE;
            VkBool32 DepthTest = VK_FALSE;
            VkBool32 DepthWrite = VK_FALSE;
            VkCompareOp DepthCompare = VK_COMPARE_OP_ALWAYS;
            VkBool32 StencilTest = VK_FALSE;
            VkStencilOpState Front = {};
            VkStencilOpState Back = {};
            VkBool32 DepthBias = VK_FALSE;
            float BiasConstant = 0.0f;
            float BiasClamp = 0.0f;
            float BiasSlope = 0.0f;
            VkBool32 DepthClamp = VK_FALSE;        // EDS3, when the device has it
            VkPolygonMode PolygonMode = VK_POLYGON_MODE_FILL;
            VkBool32 AlphaToCoverage = VK_FALSE;
            uint32_t ColorCount = 0;
            VkBool32 BlendEnable[8] = {};
            VkColorBlendEquationEXT Blend[8] = {};
            VkColorComponentFlags WriteMask[8] = {};
        };
        Dynamic m_Dynamic;
        /** Set for graphics PSOs: the device-wide pipeline this PSO shares (see DeviceImpl::AcquireSharedPipeline). */
        struct SharedPipeline* m_Shared = nullptr;
        LiveTag<Live::Pipeline> m_LiveTag;
    };

    /** A graphics VkPipeline and the PSOs using it; lives in DeviceImpl's map, keyed by everything baked into it. */
    struct SharedPipeline {
        VkPipeline Pipeline = VK_NULL_HANDLE;
        uint32_t Users = 0;
        const std::string* Key = nullptr;   // the map node's key
    };

    class CommandSignatureImpl final : public Rhi::CommandSignature {
    public:
        explicit CommandSignatureImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~CommandSignatureImpl() override;

        DeviceImpl* m_Device;
        UINT m_Stride = 0;
        std::vector<D3D12_INDIRECT_ARGUMENT_DESC> m_Args;
        ComPtr<RootSignatureImpl> m_RootSig;
        /** Push-constant and draw tokens for signatures made of per-draw constants plus one draw; else null (replayed). */
        VkIndirectCommandsLayoutEXT m_Generated = VK_NULL_HANDLE;
        uint32_t m_ConstantParams = 0;   // root parameters its CONSTANT arguments write
        bool m_NeedsReplay = false;      // root arguments with no generated layout: only the CPU replay runs it

        LiveTag<Live::CommandSignature> m_LiveTag;
    };

    /** Placement heap for aliased render targets: one VMA allocation the placed images bind into. */
    class HeapImpl final : public Rhi::Heap {
    public:
        HeapImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~HeapImpl() override;
        DeviceImpl* m_Device;
        VmaAllocation m_Allocation = VK_NULL_HANDLE;
        UINT64 m_Size = 0;
        LiveTag<Live::Heap> m_LiveTag;
    };

    /** D3D12 fence semantics over a timeline semaphore. D3D12 may signal the same (or a lower) value twice,
        a timeline may not, so each Signal gets its own internal point and GetCompletedValue maps back. */
    class FenceImpl final : public Rhi::Fence {
    public:
        FenceImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~FenceImpl() override;
        UINT64 GetCompletedValue() const override;
        HRESULT SetEventOnCompletion( UINT64 value, HANDLE event ) override;
        void SetName( LPCWSTR name ) override;

        /** Next internal point for a queue signal of `value`. Caller holds the queue lock. */
        uint64_t PrepareSignal( UINT64 value, const QueueImpl* queue );
        /** True while every signal so far came from `queue`, whose own submits are already ordered after them. */
        bool OnlySignalledBy( const QueueImpl* queue ) const;
        /** Internal point a GPU wait for `value` must reach; 0 = never signalled. A retired value still returns
            its point, so the wait keeps its memory dependency. */
        uint64_t InternalPointFor( UINT64 value ) const;

        DeviceImpl* m_Device;
        VkSemaphore m_Timeline = VK_NULL_HANDLE;
        mutable std::mutex m_Mutex;
        mutable std::deque<std::pair<uint64_t, UINT64>> m_Pending;   // (internal point, D3D12 value), submit order
        mutable UINT64 m_Completed = 0;
        mutable uint64_t m_CompletedPoint = 0;   // internal point of the last retired signal
        uint64_t m_NextInternal = 0;
        const QueueImpl* m_SignalQueue = nullptr;   // guarded by m_Mutex
        bool m_MultiQueue = false;

        LiveTag<Live::Fence> m_LiveTag;

    private:
        void Poll() const;   // caller holds m_Mutex
    };

    /** Per-frame recording memory: a command pool plus the ring that backs root constants. */
    class CommandAllocatorImpl final : public Rhi::CommandAllocator {
    public:
        CommandAllocatorImpl( DeviceImpl* device ) : m_Device( device ) {}
        ~CommandAllocatorImpl() override;
        HRESULT Reset() override;
        void SetName( LPCWSTR name ) override;

        VkCommandBuffer AcquireCommandBuffer();
        /** Upload memory valid until the next Reset(); false when the chunk cap is hit. */
        bool AllocateUpload( VkDeviceSize size, VkDeviceSize alignment, VkBuffer& outBuffer, VkDeviceSize& outOffset, void*& outCpu,
            VkDeviceAddress* outAddress = nullptr );
        /** Device-local preprocess memory for one vkCmdExecuteGeneratedCommandsEXT, valid until the next Reset(). */
        bool AllocatePreprocess( VkDeviceSize size, VkDeviceSize alignment, VkDeviceAddress& outAddress );

        struct Chunk {
            VkBuffer Buffer = VK_NULL_HANDLE;
            VmaAllocation Allocation = VK_NULL_HANDLE;
            uint8_t* Cpu = nullptr;
            VkDeviceSize Offset = 0;
            VkDeviceAddress Address = 0;   // with descriptor heaps (root constants reach shaders by address)
        };
        static constexpr VkDeviceSize kChunkSize = 64 * 1024;     // a frame uses a few KiB of root constants per allocator
        static constexpr size_t kMaxChunks = 256;               // same 16 MB cap as before

        DeviceImpl* m_Device;
        D3D12_COMMAND_LIST_TYPE m_Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        VkCommandPool m_Pool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> m_CommandBuffers;
        size_t m_NextCommandBuffer = 0;
        std::vector<Chunk> m_Chunks;
        size_t m_CurrentChunk = 0;
        bool m_LoggedCap = false;

        struct PreprocessChunk {
            VkBuffer Buffer = VK_NULL_HANDLE;
            VmaAllocation Allocation = VK_NULL_HANDLE;
            VkDeviceAddress Address = 0;
            VkDeviceSize Size = 0;
            VkDeviceSize Offset = 0;
        };
        static constexpr VkDeviceSize kPreprocessChunkSize = 4 * 1024 * 1024;
        static constexpr size_t kMaxPreprocessChunks = 8;
        std::vector<PreprocessChunk> m_Preprocess;
        bool m_LoggedPreprocessCap = false;
        LiveTag<Live::CommandAllocator> m_LiveTag;
    };

    class CommandListImpl;

    /** Waits on a timeline in 4 s slices: a GPU that makes no progress is logged, a loss gets the fault report. */
    bool WaitTimeline( DeviceImpl* device, VkSemaphore timeline, uint64_t value, const char* what );

    /** One VkQueue. Signals and waits become (possibly empty) submits; pending waits ride on the next one. */
    class QueueImpl final : public Rhi::CommandQueue {
    public:
        QueueImpl( DeviceImpl* device, VkQueue queue, std::mutex& mutex ) : m_Device( device ), m_Queue( queue ), m_Mutex( mutex ) {}
        ~QueueImpl() override;
        bool Init();
        void ExecuteCommandLists( UINT count, Rhi::CommandList* const* lists ) override;
        HRESULT ExecuteCommandListsAndSignal( UINT count, Rhi::CommandList* const* lists, Rhi::Fence* fence, UINT64 value ) override;
        HRESULT Signal( Rhi::Fence* fence, UINT64 value ) override;
        HRESULT Wait( Rhi::Fence* fence, UINT64 value ) override;
        void SetName( LPCWSTR name ) override;
        /** vkQueueBindSparse; the next submit waits for it (sparse binds have no implicit order with submits). */
        void UpdateTileMappings( Rhi::Resource* resource, UINT numRegions, const D3D12_TILED_RESOURCE_COORDINATE* coords,
            const D3D12_TILE_REGION_SIZE* sizes, Rhi::Heap* heap, UINT numRanges, const D3D12_TILE_RANGE_FLAGS* rangeFlags,
            const UINT* heapStartOffsets, const UINT* rangeTileCounts ) override;

        /** Submits `cmds` plus the queued waits and init barriers, then signals `signals` (and `fence` = `fenceValue`). */
        VkResult Submit( const VkCommandBuffer* cmds, uint32_t cmdCount, const VkSemaphoreSubmitInfo* waits, uint32_t waitCount,
            const VkSemaphoreSubmitInfo* signals, uint32_t signalCount, FenceImpl* fence, UINT64 fenceValue );
        /** A wait the next submit carries (D3D12 queue Wait, swapchain acquire). */
        void AddPendingWait( const VkSemaphoreSubmitInfo& wait );
        /** Last submission's serial on this queue, and how far the GPU got. */
        uint64_t SubmittedSerial() const { return m_Serial.load(); }
        uint64_t CompletedSerial() const;
        /** Blocks until serial `value` retires (true) or the device is lost (false). */
        bool WaitSerial( uint64_t value ) const;

        DeviceImpl* m_Device;
        VkQueue m_Queue;
        std::mutex& m_Mutex;
        VkSemaphore m_SerialTimeline = VK_NULL_HANDLE;
        VkSemaphore m_BindTimeline = VK_NULL_HANDLE;   // signalled by each sparse bind; guarded by m_Mutex with the value
        uint64_t m_BindValue = 0;
        /** Global barrier at the head of every submit: D3D12 flushes between ExecuteCommandLists, Vulkan doesn't. */
        VkCommandPool m_BoundaryPool = VK_NULL_HANDLE;
        VkCommandBuffer m_Boundary = VK_NULL_HANDLE;
        std::atomic<uint64_t> m_Serial{ 0 };
        static constexpr uint32_t kMaxPendingWaits = 16;
        VkSemaphoreSubmitInfo m_PendingWaits[kMaxPendingWaits] = {};   // guarded by m_Mutex
        uint32_t m_PendingWaitCount = 0;
        uint32_t m_SubmitCount = 0;   // guarded by m_Mutex; taken by DeviceImpl::NotePresent

        /** GPU time of the timed submits that retired since the last call, in timestamp ticks. */
        uint64_t TakeGpuTicks();
        // A timestamp pair after each submit's head barrier and after its last list; guarded by m_Mutex.
        struct TimePair { VkCommandBuffer Begin = VK_NULL_HANDLE; VkCommandBuffer End = VK_NULL_HANDLE; uint64_t Serial = 0; bool Pending = false; };
        static constexpr uint32_t kTimePairs = 128;
        void HarvestTimesLocked();
        VkQueryPool m_TimePool = VK_NULL_HANDLE;
        std::array<TimePair, kTimePairs> m_TimePairs;
        uint64_t m_GpuTicks = 0;
    };

    /** Signals Win32 events once fences reach a value, like ID3D12Fence::SetEventOnCompletion. */
    class FenceWaiter {
    public:
        ~FenceWaiter() { Stop(); }
        void Start( VkDevice device );
        void Stop();
        void Add( const FenceImpl* fence, UINT64 value, HANDLE event );
        /** Drops a dying fence's entries and waits out an in-flight wait on it. */
        void Remove( const FenceImpl* fence );
        /** A fence got a new signal; wakes the thread if an entry was still waiting for one to exist. */
        void NoteSignalQueued();

    private:
        struct Entry { const FenceImpl* Fence; UINT64 Value; HANDLE Event; int64_t Registered; };
        void Run();
        void WakeLocked();   // interrupts the thread's vkWaitSemaphores; caller holds m_Mutex
        VkDevice m_Device = VK_NULL_HANDLE;
        std::mutex m_Mutex;
        std::condition_variable m_Cv;
        std::vector<Entry> m_Entries;
        std::thread m_Thread;
        VkSemaphore m_Wake = VK_NULL_HANDLE;   // host-signalled timeline, part of every wait
        uint64_t m_WakeValue = 0;
        std::atomic<bool> m_AwaitingSignal{ false };   // an entry's value has no queued signal yet
        bool m_Waiting = false;
        bool m_Quit = false;
    };

    class DeviceImpl final : public Rhi::Device {
    public:
        DeviceImpl() = default;
        ~DeviceImpl() override;
        bool Init();

        // ---- Rhi::Device ----
        const Rhi::Caps& GetCaps() const override { return m_Caps; }
        const char* GetDescription() const override { return m_Vk.GetDeviceDescription().c_str(); }
        HRESULT GetDeviceRemovedReason() const override { return m_DeviceLost ? DXGI_ERROR_DEVICE_REMOVED : S_OK; }
        bool GetHdrOutput( float& maxNits, float& minNits, float& maxFullFrameNits ) const override;
        Rhi::CommandQueue* GetDirectQueue() const override { return m_Queue.Get(); }
        Rhi::CommandQueue* GetCopyQueue() const override { return m_Queue.Get(); }

        HRESULT CreateResource( D3D12_HEAP_TYPE heapType, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initialState,
            const D3D12_CLEAR_VALUE* clearValue, Rhi::Resource** outResource, uint32_t flags ) override;
        HRESULT CreateHeap( const D3D12_HEAP_DESC* desc, Rhi::Heap** outHeap ) override;
        HRESULT CreateReservedResource( const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initialState,
            Rhi::Resource** outResource ) override;
        void GetResourceTiling( Rhi::Resource* resource, UINT* numTiles, D3D12_PACKED_MIP_INFO* packed, D3D12_TILE_SHAPE* shape,
            UINT* numSubresourceTilings, D3D12_SUBRESOURCE_TILING* tilings ) const override;
        HRESULT CreatePlacedRenderTarget( Rhi::Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
            const D3D12_CLEAR_VALUE* clearValue, Rhi::Resource** outResource ) override;
        D3D12_RESOURCE_ALLOCATION_INFO GetResourceAllocationInfo( const D3D12_RESOURCE_DESC& desc ) const override;
        void GetCopyableFootprints( const D3D12_RESOURCE_DESC* desc, UINT firstSubresource, UINT numSubresources, UINT64 baseOffset,
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* numRows, UINT64* rowSizes, UINT64* totalBytes ) const override;

        HRESULT CreateDescriptorHeap( const D3D12_DESCRIPTOR_HEAP_DESC* desc, Rhi::DescriptorHeap** outHeap ) override;
        UINT GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE ) const override { return sizeof( Descriptor ); }
        void CreateShaderResourceView( Rhi::Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override;
        void CreateUnorderedAccessView( Rhi::Resource* resource, Rhi::Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
            D3D12_CPU_DESCRIPTOR_HANDLE dest ) override;
        void CreateRenderTargetView( Rhi::Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override;
        void CreateDepthStencilView( Rhi::Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override;
        void CreateConstantBufferView( const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override;

        HRESULT CreateRootSignature( const D3D12_ROOT_SIGNATURE_DESC1& desc, const char* debugName, Rhi::RootSignature** outRootSig,
            uint32_t perDrawConstants, const uint32_t* pushOffsets ) override;
        HRESULT CreateGraphicsPipelineState( const Rhi::GraphicsPipelineStateDesc* desc, Rhi::PipelineState** outPso ) override;
        HRESULT CreateComputePipelineState( const Rhi::ComputePipelineStateDesc* desc, Rhi::PipelineState** outPso ) override;
        HRESULT CreateCommandSignature( const D3D12_COMMAND_SIGNATURE_DESC* desc, Rhi::RootSignature* rootSig,
            Rhi::CommandSignature** outSig ) override;

        HRESULT CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator** outAllocator ) override;
        HRESULT CreateCommandList( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState,
            Rhi::CommandList** outList ) override;
        HRESULT CreateFence( UINT64 initialValue, Rhi::Fence** outFence ) override;
        HRESULT CreateSwapchain( const Rhi::SwapchainDesc& desc, Rhi::Swapchain** outSwapchain ) override;

        // ---- Internal ----
        VkDevice Vk() const { return m_Vk.GetDevice(); }
        VulkanDevice& Base() { return m_Vk; }
        VmaAllocator Allocator() const { return m_Allocator; }
        QueueImpl* Queue() const { return m_Queue.Get(); }
        const VulkanDeviceCaps& VkCaps() const { return m_Vk.GetCaps(); }

        /** Checks a result for VK_ERROR_DEVICE_LOST; returns true on failure (logged once per call site kind). */
        bool CheckResult( VkResult result, const char* what );
        bool IsDeviceLost() const { return m_DeviceLost; }

        /** GPU scope breadcrumbs: the GPU writes begun/ended into host memory, dumped on device loss. `name` must
            outlive the frame. Returns the slot for EndScopeMarker, kNoMarker when unavailable. */
        static constexpr uint32_t kNoMarker = UINT32_MAX;
        uint32_t BeginScopeMarker( VkCommandBuffer cmd, const wchar_t* name );
        void EndScopeMarker( VkCommandBuffer cmd, uint32_t slot );
        /** A stable copy of `name` for marker names that must outlive the caller's string. */
        const wchar_t* InternName( const wchar_t* name );
        /** -VKDRAWCRUMBS: every draw and dispatch gets a breadcrumb named after its pipeline. */
        bool DrawCrumbs() const { return m_DrawCrumbs; }

        /** Opaque GPU addresses: (buffer id << 32) | offset. Lookups are lock-free. */
        uint32_t RegisterBuffer( ResourceImpl* resource );
        /** The resource is being deleted: from now on its addresses resolve to nothing. The id stays taken. */
        void ForgetBuffer( uint32_t id );
        /** The deferred destroy ran: the id may be handed to a new buffer. */
        void UnregisterBuffer( uint32_t id );
        ResourceImpl* ResolveAddress( D3D12_GPU_VIRTUAL_ADDRESS va, VkDeviceSize& outOffset ) const;

        /** Runs `destroy` once every submission made so far, and every list still being recorded, has retired. */
        void DeferDestroy( std::function<void()> destroy );
        /** Runs the retired deferred destructions; called after every submit. */
        void CollectGarbage();
        /** A list Reset by the engine may reference what is released before it is submitted (another submit or a
            fence signal can retire first), so garbage released meanwhile is held until no such list is open. */
        void ListOpened( const void* list );
        void ListSubmitted( const void* list );

        /** Image created in UNDEFINED; its first layout is established before the next submit. */
        void QueueInitialLayout( ResourceImpl* resource, VkImageLayout layout );
        /** Records the queued initial layouts into a command buffer to run ahead of `serial`; null if none. */
        VkCommandBuffer TakeInitCommands( uint64_t serial );

        /** Writes a descriptor record; a shader-visible heap slot is mirrored into the bindless set. */
        void WriteDescriptor( D3D12_CPU_DESCRIPTOR_HANDLE dest, const Descriptor& descriptor );
        /** Copies the record behind a shader-visible heap's GPU handle; false for a foreign handle. Worker threads
            rewrite records while the render thread records, so both sides go through the heap lock. */
        bool ReadGpuDescriptor( D3D12_GPU_DESCRIPTOR_HANDLE handle, Descriptor& out ) const;

        VkDescriptorSetLayout BindlessLayout() const { return m_BindlessLayout; }
        /** VK_EXT_descriptor_heap in use: root signatures are descriptor mappings + push data, not pipeline layouts. */
        bool HeapMode() const { return m_HeapMode; }
        /** No mutable descriptors: the heap set is one array per descriptor type (VulkanSpirvHeapSplit.h). Decided
            at device creation, also in heap mode (its SPIR-V has no set-1 variables), which may still fall back to sets. */
        bool TypedHeap() const { return !VkCaps().MutableDescriptors; }
        /** Bit N set for each binding N of the typed heap set (SpirvHeapSplit::Binding). */
        uint32_t TypedHeapBindings() const {
            return 0x3u | ( VkCaps().HeapStorageBuffers ? 0x4u : 0u ) | ( VkCaps().HeapUniformBuffers ? 0x8u : 0u );
        }
        /** Every live command signature with root arguments runs as device-generated commands: no host mirrors. */
        bool IndirectGpuOnly() const { return VkCaps().DeviceGeneratedCommands && m_ReplaySignatures.load( std::memory_order_relaxed ) == 0; }
        std::atomic<int32_t> m_ReplaySignatures{ 0 };   // live signatures with m_NeedsReplay
        /** Binds the sampler heap (embedded static samplers) and `heap` as the resource heap. */
        void BindDescriptorHeaps( VkCommandBuffer cmd, const DescriptorHeapImpl* heap ) const;
        /** A zero-filled buffer for unbound root descriptors: push addresses have no null value. */
        VkDeviceAddress NullBufferAddress() const { return m_NullBufferAddress; }
        /** Device-local scratch for copies core Vulkan can't do image to image (depth <-> colour). Grows only. */
        VkBuffer CopyScratch( VkDeviceSize size );
        FenceWaiter& Waiter() { return m_Waiter; }
        void SetObjectName( VkObjectType type, uint64_t handle, const char* name ) const { m_Vk.SetObjectName( type, handle, name ); }
        /** Debug name of a handle; empty unless the device keeps names (address binding report). */
        std::string ObjectName( uint64_t handle ) const { return m_Vk.GetObjectName( handle ); }

        /** Shared by every PSO. The engine never destroys the device, so it is saved once creation goes quiet. */
        VkPipelineCache PipelineCache() const { return m_PipelineCache; }
        void OnPipelineCreated() { m_PipelineGeneration.fetch_add( 1, std::memory_order_relaxed ); }
        /** Render thread, once per present: saves the pipeline cache after a quiet spell. */
        void NotePresent();

        /** The shared pipeline for `key` with a new user, or null to build one and Publish it. */
        SharedPipeline* AcquireSharedPipeline( const std::string& key );
        /** Registers a freshly built pipeline; if another thread won the race, destroys it and returns theirs. */
        SharedPipeline* PublishSharedPipeline( const std::string& key, VkPipeline pipeline );
        void ReleaseSharedPipeline( SharedPipeline* shared );
        void AddRecordStats( const RecordStats& stats );
        void AddConstUse( const std::unordered_map<uint64_t, ConstUse>& uses );
        /** CPU time spent blocked, in QPC ticks, for the per-frame log. */
        enum class Wait : uint32_t { Fence, Acquire, Present, Submit, Latency, Count };
        void AddWait( Wait kind, int64_t ticks ) { m_WaitTicks[static_cast<uint32_t>( kind )].fetch_add( ticks, std::memory_order_relaxed ); }

    private:
        bool CreateBindlessLayout();
        bool CreateTypedBindlessLayout();
        static uint32_t TypedHeapBinding( VkDescriptorType type );
        bool CreateHeapResources();   // descriptor heaps: sampler heap, null buffer, the resource heap's memory
        void DestroyHeapResources();
        struct ResourceHeapMemory {
            VkBuffer Buffer = VK_NULL_HANDLE;
            VmaAllocation Allocation = VK_NULL_HANDLE;
            uint8_t* Cpu = nullptr;
            VkDeviceAddress Address = 0;
            VkDeviceSize ReservedOffset = 0, Size = 0;
        };
        bool AllocateResourceHeap( uint32_t numDescriptors, ResourceHeapMemory& out );
        /** Descriptor heaps: the root signature's set-0 mappings and push-data layout (CreateRootSignature). */
        bool BuildHeapMappings( RootSignatureImpl& rs, const D3D12_ROOT_SIGNATURE_DESC1& desc, uint32_t pushBytes );
        /** Writes one record into a native resource heap slot. Caller holds m_HeapMutex. */
        void WriteHeapSlot( DescriptorHeapImpl* heap, uint32_t index, const Descriptor& descriptor );
        void LogDeviceFault() const;
        void LogBufferOwners( uint64_t address, uint64_t precision ) const;
    public:
        /** Host-visible memory (counts against the 32-bit address space): VMA blocks vs allocations per heap, and the
            live UPLOAD / READBACK / GPU_UPLOAD buffers grouped by name, largest first. */
        void LogHostMemory( const char* stage );
    private:
        void CreateScopeMarkers();
        void LogScopeMarkers() const;
        void ReleaseHeldGarbageLocked();   // caller holds m_GarbageMutex
        void LoadPipelineCache();
        void SavePipelineCache();
        void MemLogRun();   // -VKMEMLOG sampling thread
        void MemLogStop();

        VulkanDevice m_Vk;
        VmaAllocator m_Allocator = VK_NULL_HANDLE;
        ComPtr<QueueImpl> m_Queue;
        Rhi::Caps m_Caps;
        std::atomic<bool> m_DeviceLost{ false };
        FenceWaiter m_Waiter;

        // Scope breadcrumb ring: 1 = begun (top of pipe), 2 = ended (bottom of pipe). Cached host memory survives loss.
        static constexpr uint32_t kMarkerSlots = 65536;
        bool m_DrawCrumbs = false;
        std::mutex m_NameMutex;
        std::unordered_set<std::wstring> m_Names;
        VkBuffer m_MarkerBuffer = VK_NULL_HANDLE;
        VmaAllocation m_MarkerAllocation = VK_NULL_HANDLE;
        volatile uint32_t* m_MarkerCpu = nullptr;
        std::vector<const wchar_t*> m_MarkerNames;
        std::atomic<uint32_t> m_NextMarker{ 0 };

        // Buffer address table: 256 pages x 4096 ids, pages published once and never freed.
        static constexpr uint32_t kPageBits = 12;
        static constexpr uint32_t kPageCount = 256;
        std::array<std::atomic<ResourceImpl**>, kPageCount> m_BufferPages{};
        std::mutex m_BufferIdMutex;
        std::vector<uint32_t> m_FreeBufferIds;
        uint32_t m_NextBufferId = 1;

        std::mutex m_GarbageMutex;
        std::deque<std::pair<uint64_t, std::function<void()>>> m_Garbage;
        std::unordered_map<const void*, uint64_t> m_OpenLists;   // Reset, not yet submitted -> present count at Reset
        std::vector<std::function<void()>> m_HeldGarbage;         // released while a list was open
        uint64_t m_PresentCount = 0;
        bool m_LoggedStaleList = false;

        struct InitCommands { VkCommandPool Pool = VK_NULL_HANDLE; VkCommandBuffer Cmd = VK_NULL_HANDLE; uint64_t Serial = 0; };
        std::mutex m_InitMutex;
        std::vector<VkImageMemoryBarrier2> m_InitBarriers;
        std::vector<InitCommands> m_InitCommands;

        static constexpr uint32_t kMaxHeaps = 64;
        mutable std::mutex m_HeapMutex;   // heap registry + bindless set writes
        std::vector<DescriptorHeapImpl*> m_Heaps;   // index = id - 1
        VkDescriptorSetLayout m_BindlessLayout = VK_NULL_HANDLE;
        std::vector<VkDescriptorType> m_MutableTypes;   // what the bindless array's slots may hold
        bool m_HeapMode = false;
        VkBuffer m_SamplerHeap = VK_NULL_HANDLE;
        VmaAllocation m_SamplerHeapAllocation = VK_NULL_HANDLE;
        VkDeviceAddress m_SamplerHeapAddress = 0;
        VkDeviceSize m_SamplerHeapSize = 0;
        // Descriptor heaps: one resource heap and one sampler heap per device, like the D3D12 path (binding is expensive).
        std::atomic<uint32_t> m_ResourceHeaps{ 0 };
        VkBuffer m_NullBuffer = VK_NULL_HANDLE;
        VmaAllocation m_NullBufferAllocation = VK_NULL_HANDLE;
        VkDeviceAddress m_NullBufferAddress = 0;
        ResourceHeapMemory m_SpareResourceHeap;   // allocated at Init so a failure can still fall back to descriptor sets

        std::mutex m_ScratchMutex;
        VkBuffer m_Scratch = VK_NULL_HANDLE;
        VmaAllocation m_ScratchAllocation = VK_NULL_HANDLE;
        VkDeviceSize m_ScratchSize = 0;

        VkPipelineCache m_PipelineCache = VK_NULL_HANDLE;
        std::string m_PipelineCachePath;
        std::atomic<uint32_t> m_PipelineGeneration{ 0 };
        uint32_t m_SavedGeneration = 0;   // render thread only, like the two below
        uint32_t m_SeenGeneration = 0;
        uint32_t m_QuietPresents = 0;

        std::mutex m_StatsMutex;
        RecordStats m_Stats;
        struct ConstUseTotal {
            std::string Rs;
            uint32_t Param = 0, Register = 0, Dwords = 0, PushOffset = 0;
            bool PerDraw = false;
            uint64_t Sets = 0, Flushes = 0, DistinctSum = 0;
            std::unordered_set<uint64_t> Frame;   // distinct values flushed this frame
        };
        std::unordered_map<std::string, ConstUseTotal> m_ConstUse;   // -VKLOWERLOG, under m_StatsMutex
        uint32_t m_ConstUsePresents = 0;
        std::array<std::atomic<int64_t>, static_cast<size_t>( Wait::Count )> m_WaitTicks{};
        std::atomic<uint32_t> m_ResourcesCreated{ 0 };
        std::atomic<uint32_t> m_SharedPipelineHits{ 0 };
        std::mutex m_SharedPipelineMutex;
        std::unordered_map<std::string, SharedPipeline> m_SharedPipelines;
        std::atomic<uint32_t> m_HeapWrites{ 0 };   // bindless-set updates
        uint32_t m_StatsGeneration = 0;            // pipeline generation at the last stats line
        static constexpr uint32_t kStatsPresents = 600;
        uint32_t m_StatsPresents = 0;   // render thread only, like the start time
        int64_t m_StatsStart = 0;
        int64_t m_LastPresentTicks = 0;
        uint32_t m_FrameSamples = 0;
        std::array<float, kStatsPresents> m_FrameMs{};   // present-to-present intervals of this stats window

        // -VKMEMLOG: a thread samples process memory, VMA and the live counters every second.
        std::thread m_MemLogThread;
        std::mutex m_MemLogMutex;
        std::condition_variable m_MemLogWake;
        bool m_MemLogStop = false;
        friend class DescriptorHeapImpl;
    };

    inline ResourceImpl* ToImpl( Rhi::Resource* r ) { return static_cast<ResourceImpl*>( r ); }
    /** The recorded (closed) command buffer of a list, for submission. */
    VkCommandBuffer CommandBufferOf( Rhi::CommandList* list );
    /** A graphics-queue list (not a copy-queue one). */
    bool IsDirectList( Rhi::CommandList* list );
}
