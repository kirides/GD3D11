#pragma once
#include "VulkanCommon.h"
#include <mutex>
#include <string>

/** What the selected device can do beyond the hard requirements (a device missing any of those is
    rejected outright, see VulkanDevice.cpp). Filled by Init() and logged as the capability report. */
struct VulkanDeviceCaps {
    uint32_t ApiVersion = 0;
    uint32_t VendorId = 0;
    uint32_t DeviceId = 0;
    VkPhysicalDeviceType DeviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    bool     HasLuid = false;
    LUID     Luid = {};
    uint64_t DeviceLocalBytes = 0;

    // Optional instance/device extensions that were found and enabled.
    bool DebugUtils = false;
    bool Validation = false;
    bool RenderDoc = false;             // renderdoc.dll is in the process (its capture layer wraps the instance)
    bool SwapchainColorSpace = false;   // HDR10 swapchain colour spaces
    bool SurfaceCapabilities2 = false;  // VK_KHR_get_surface_capabilities2 (instance)
    bool PresentWait = false;           // VK_KHR_present_id + present_wait
    bool PresentWait2 = false;          // VK_KHR_present_id2 + present_wait2; still needs per-surface support
    bool SwapchainMaintenance1 = false; // KHR/EXT: present fences, present-mode switching without a rebuild
    bool HdrMetadata = false;
    bool NullDescriptor = false;        // robustness2: unbound-but-used slots read zero instead of faulting
    bool MemoryBudget = false;
    bool MemoryPriority = false;       // allocations carry a residency priority
    bool PageableMemory = false;       // the OS may page device-local memory out under pressure, like D3D12
    bool DeviceFault = false;
    bool AddressBindingReport = false;  // GPU VA ranges reported per object, to name a device-fault address
    bool BufferMarkerAMD = false;
    bool DiagnosticCheckpointsNV = false;
    bool DiagnosticsConfigNV = false;   // -VKAFTERMATH: shader debug info + resource tracking for Nsight Aftermath dumps
    bool FragmentStoresAndAtomics = false;
    bool VertexStoresAndAtomics = false;
    bool DepthBiasClamp = false;
    bool FillModeNonSolid = false;
    bool TessellationShader = false;
    /** VK_EXT/VALVE_mutable_descriptor_type: the bindless heap is one mutable descriptor array. Without it (Pascal and
        older NVIDIA, or -VKNOMUTABLE) the heap is one array per descriptor type at the same index, and the RHI moves
        each ResourceDescriptorHeap variable of the SPIR-V to its type's binding (VulkanSpirvHeapSplit.h). */
    bool MutableDescriptors = false;
    /** Typed heap only: storage buffers get an array of their own (update-after-bind feature + limits). */
    bool HeapStorageBuffers = false;
    /** shaderFloat16: SPIR-V may use 16-bit floats. Off (Pascal, or -VKNOFP16): shaders compile with FP32 lighting. */
    bool ShaderFloat16 = false;
    /** Heap-indexed ConstantBuffers can live in the mutable heap (feature + limits); else they need regular bindings. */
    bool HeapUniformBuffers = false;
    bool TimestampQueries = false;
    /** VK_EXT_device_generated_commands (+ maintenance5, buffer device address): ExecuteIndirect runs on the GPU. */
    bool DeviceGeneratedCommands = false;
    /** VK_EXT_descriptor_heap (+ shader untyped pointers, buffer device address): the D3D12 shader-visible heap is a
        Vulkan resource heap, root signatures become descriptor mappings and push data (-VKNODESCHEAP turns it off). */
    bool DescriptorHeap = false;
    /** sparseBinding + sparseResidencyImage2D on the graphics queue: reserved (tiled) textures. */
    bool SparseResidency = false;
    bool SparseNonResidentStrict = false;   // reads of unbound regions return zero
    uint32_t HeapSlotStride = 0;                // bytes per D3D12 heap slot; the -fvk-resource-heap-stride shaders get
    VkDeviceSize HeapImageDescriptorSize = 0;
    VkDeviceSize HeapBufferDescriptorSize = 0;
    VkDeviceSize HeapSamplerDescriptorSize = 0;
    VkDeviceSize HeapResourceAlignment = 0;     // heap base address alignment
    VkDeviceSize HeapSamplerAlignment = 0;
    VkDeviceSize HeapResourceReserved = 0;      // minResourceHeapReservedRange
    VkDeviceSize HeapSamplerReserved = 0;       // minSamplerHeapReservedRangeWithEmbedded (static samplers are embedded)
    VkDeviceSize HeapDescriptorAlignment = 0;   // max of the image/buffer/sampler descriptor alignments
    uint32_t MaxPushDataSize = 0;
    uint32_t DgcMaxIndirectStride = 0;
    uint32_t DgcMaxSequenceCount = 0;
    VkShaderStageFlags DgcShaderStages = 0;
    // VK_EXT_extended_dynamic_state3: these become dynamic, so PSOs differing only in them share a VkPipeline.
    bool DynamicBlend = false;             // colour blend enable + equation + write mask
    bool DynamicDepthClamp = false;
    bool DynamicPolygonMode = false;
    bool DynamicAlphaToCoverage = false;
    /** VK_KHR/EXT_vertex_attribute_divisor: D3D12 InstanceDataStepRate > 1 (and 0 with the zero-divisor feature). */
    bool InstanceDivisor = false;
    bool Maintenance5 = false;          // vkCmdBindIndexBuffer2 (sized index buffers), buffer usage flags 2
    bool InstanceDivisorZero = false;

    uint32_t MaxPushDescriptors = 0;
    uint32_t MaxPushConstantsSize = 0;
    VkDeviceSize MinUniformBufferOffsetAlignment = 0;
    VkDeviceSize MinStorageBufferOffsetAlignment = 0;
    VkDeviceSize OptimalBufferCopyOffsetAlignment = 0;
    VkDeviceSize OptimalBufferCopyRowPitchAlignment = 0;
    VkDeviceSize NonCoherentAtomSize = 0;
    float TimestampPeriod = 0.0f;
};

/** Owns the Vulkan instance, the selected physical device, the logical device and its queues.

    vulkan-1.dll is loaded through volk, so Vulkan is a soft dependency: no loader, no 1.3 device, a
    missing required feature or a dxcompiler.dll without SPIR-V codegen all make Init() fail and the
    engine fall back to D3D11. Required surface: VULKAN_IMPLEMENTATION_PLAN.md 5.2. */
class VulkanDevice {
public:
    /** Slots in the bindless heap (same indices as D3D12's shader-visible SRV heap). */
    static constexpr uint32_t kBindlessHeapSize = 65536;

    /** Throwaway probe: instance + device selection, then everything is destroyed again. Logs the
        capability report and fills outDescription / outReason. */
    static bool IsAvailable( std::string* outDescription = nullptr, std::string* outReason = nullptr );

    VulkanDevice() = default;
    ~VulkanDevice();
    VulkanDevice( const VulkanDevice& ) = delete;
    VulkanDevice& operator=( const VulkanDevice& ) = delete;

    /** Creates instance, device and queues. False (having logged why) on any failure. */
    bool Init();
    void Shutdown();
    void WaitIdle();

    VkInstance       GetInstance() const { return m_Instance; }
    VkPhysicalDevice GetPhysicalDevice() const { return m_PhysicalDevice; }
    VkDevice         GetDevice() const { return m_Device; }
    VkQueue          GetGraphicsQueue() const { return m_GraphicsQueue; }
    uint32_t         GetGraphicsQueueFamily() const { return m_GraphicsQueueFamily; }
    /** Dedicated DMA queue when the device has one, else the graphics queue. */
    VkQueue          GetTransferQueue() const { return m_TransferQueue; }
    uint32_t         GetTransferQueueFamily() const { return m_TransferQueueFamily; }
    const std::string& GetDeviceDescription() const { return m_DeviceDescription; }
    const VulkanDeviceCaps& GetCaps() const { return m_Caps; }

    /** vkQueueSubmit/vkQueuePresentKHR need external synchronization per queue; Gothic loads textures on
        worker threads, so every submit takes this. One lock covers both queues when they are the same. */
    std::mutex& GetGraphicsQueueMutex() { return m_GraphicsQueueMutex; }
    std::mutex& GetTransferQueueMutex() { return m_TransferQueue == m_GraphicsQueue ? m_GraphicsQueueMutex : m_TransferQueueMutex; }

    /** Debug-utils object name (no-op without VK_EXT_debug_utils). */
    void SetObjectName( VkObjectType type, uint64_t handle, const char* name ) const;
    std::string GetObjectName( uint64_t handle ) const;
    /** Entries in the address-binding and object-name tables (-VKMEMLOG). */
    static void DebugTableSizes( size_t& bindings, size_t& names );
    /** Logs the objects whose GPU VA range covers address +/- precision, bound or freed (address binding report). */
    void LogAddressOwners( uint64_t address, uint64_t precision ) const;

private:
    VkInstance               m_Instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT m_Messenger = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT m_BindingMessenger = VK_NULL_HANDLE;
    VkPhysicalDevice         m_PhysicalDevice = VK_NULL_HANDLE;
    VkDevice                 m_Device = VK_NULL_HANDLE;
    VkQueue                  m_GraphicsQueue = VK_NULL_HANDLE;
    VkQueue                  m_TransferQueue = VK_NULL_HANDLE;
    uint32_t                 m_GraphicsQueueFamily = 0;
    uint32_t                 m_TransferQueueFamily = 0;
    std::string              m_DeviceDescription;
    VulkanDeviceCaps         m_Caps;
    std::mutex               m_GraphicsQueueMutex;
    std::mutex               m_TransferQueueMutex;
};
