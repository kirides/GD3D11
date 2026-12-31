#include "../pch.h"
#include "VulkanRhi.h"
#include "VulkanRhiInternal.h"
#include "VulkanSpirvHeapSplit.h"
#include "../Logger.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../ThreadPool.h"
#include "../RHI/GpuDebug.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <psapi.h>
#include <unordered_map>

namespace VulkanRhi {

    namespace {
        std::string Narrow( LPCWSTR text ) {
            if ( !text ) return {};
            const int n = WideCharToMultiByte( CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr );
            std::string out( n > 0 ? n - 1 : 0, '\0' );
            if ( n > 1 ) WideCharToMultiByte( CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr );
            return out;
        }

        uint32_t FullMipCount( UINT64 width, UINT height, UINT depth ) {
            uint64_t size = std::max<uint64_t>( { width, height, depth } );
            uint32_t mips = 1;
            while ( size > 1 ) { size >>= 1; ++mips; }
            return mips;
        }

        VkDeviceSize AlignUp( VkDeviceSize value, VkDeviceSize alignment ) {
            return alignment ? ( value + alignment - 1 ) / alignment * alignment : value;
        }

        /** View formats of a TYPELESS image; without the list drivers drop colour compression on MUTABLE_FORMAT images. */
        struct ViewFormatList {
            VkFormat Formats[6] = {};
            VkImageFormatListCreateInfo Info = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
            void Attach( VkImageCreateInfo& ii, DXGI_FORMAT format ) {
                if ( !( ii.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT ) || ( ii.flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT )
                    || ToVkFormat( format ) != ii.format ) return;
                Info.viewFormatCount = ViewFormatFamily( format, Formats, 6 );
                if ( !Info.viewFormatCount ) return;
                Info.pViewFormats = Formats;
                Info.pNext = ii.pNext;
                ii.pNext = &Info;
            }
        };

        constexpr VkBufferUsageFlags kBufferUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
            | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
            | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    }

    // ---- Resource -------------------------------------------------------------------------------

    ResourceImpl::~ResourceImpl() {
        DeviceImpl* device = m_Device;
        std::vector<VkImageView> views;
        for ( auto& v : m_Views ) views.push_back( v.second );
        VkBuffer buffer = m_Buffer;
        VkImage image = m_OwnsImage ? m_Image : VK_NULL_HANDLE;
        VmaAllocation allocation = m_Allocation;
        const uint32_t id = m_BufferId;
        // This object is freed when the destructor returns, but the destroy below waits for the GPU. Clear the
        // address slot now: until then it pointed at freed memory, and a root VA, vertex or index buffer location
        // still naming this buffer resolved to whatever reused that memory (a garbage VkBuffer in a descriptor).
        if ( id ) device->ForgetBuffer( id );
        const uint32_t mapCount = m_MapCount.load();
        g_LiveBytes[m_LiveSlot].fetch_sub( m_LiveBytes, std::memory_order_relaxed );
        device->DeferDestroy( [device, views = std::move( views ), buffer, image, allocation, id, mapCount]() {
            CountLive( Live::View, -static_cast<int32_t>( views.size() ) );
            for ( VkImageView v : views ) vkDestroyImageView( device->Vk(), v, nullptr );
            for ( uint32_t i = 0; i < mapCount; ++i ) vmaUnmapMemory( device->Allocator(), allocation );
            if ( buffer ) vmaDestroyBuffer( device->Allocator(), buffer, allocation );
            else if ( image && allocation ) vmaDestroyImage( device->Allocator(), image, allocation );
            else if ( image ) vkDestroyImage( device->Vk(), image, nullptr );
            if ( id ) device->UnregisterBuffer( id );
        } );
    }

    HRESULT ResourceImpl::Map( UINT, const D3D12_RANGE* readRange, void** data ) {
        if ( !m_Allocation || m_HeapType == D3D12_HEAP_TYPE_DEFAULT ) return E_INVALIDARG;
        void* mapped = nullptr;
        if ( m_Device->CheckResult( vmaMapMemory( m_Device->Allocator(), m_Allocation, &mapped ), "vmaMapMemory" ) ) return E_OUTOFMEMORY;
        m_MapCount.fetch_add( 1 );
        if ( !readRange || readRange->End > readRange->Begin )
            vmaInvalidateAllocation( m_Device->Allocator(), m_Allocation, readRange ? readRange->Begin : 0,
                readRange ? readRange->End - readRange->Begin : VK_WHOLE_SIZE );
        if ( data ) *data = mapped;
        return S_OK;
    }

    void ResourceImpl::Unmap( UINT, const D3D12_RANGE* writtenRange ) {
        if ( !m_Allocation ) return;
        for ( uint32_t n = m_MapCount.load(); ; ) {
            if ( n == 0 ) return;   // unbalanced Unmap; VMA would assert
            if ( m_MapCount.compare_exchange_weak( n, n - 1 ) ) break;
        }
        if ( !writtenRange || writtenRange->End > writtenRange->Begin )
            vmaFlushAllocation( m_Device->Allocator(), m_Allocation, writtenRange ? writtenRange->Begin : 0,
                writtenRange ? writtenRange->End - writtenRange->Begin : VK_WHOLE_SIZE );
        vmaUnmapMemory( m_Device->Allocator(), m_Allocation );
    }

    void ResourceImpl::SetName( LPCWSTR name ) {
        const std::string n = Narrow( name );
        SetNameA( n.c_str(), static_cast<UINT>( n.size() ) );
    }

    void ResourceImpl::SetNameA( const char* name, UINT ) {
        if ( m_Buffer ) m_Device->SetObjectName( VK_OBJECT_TYPE_BUFFER, VkUtil::HandleToU64( m_Buffer ), name );
        else if ( m_Image ) m_Device->SetObjectName( VK_OBJECT_TYPE_IMAGE, VkUtil::HandleToU64( m_Image ), name );
        // Named VMA allocations make the -VKMEMDUMP JSON readable (VMA copies the string).
        if ( m_Allocation && GpuDebug::VkMemDump() ) vmaSetAllocationName( m_Device->Allocator(), m_Allocation, name );
    }

    VkImageView ResourceImpl::GetView( const ViewKey& key ) {
        if ( !m_Image ) return VK_NULL_HANDLE;
        std::lock_guard<std::mutex> lock( m_ViewMutex );
        for ( const auto& v : m_Views )
            if ( v.first == key ) return v.second;

        VkImageViewUsageCreateInfo usage = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO };
        usage.usage = key.Usage & m_Usage;
        VkImageViewCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        ci.pNext = usage.usage ? &usage : nullptr;
        ci.image = m_Image;
        ci.viewType = key.Type;
        ci.format = key.Format;
        ci.components = key.Components();
        ci.subresourceRange = { key.Aspect, key.BaseMip, key.MipCount, key.BaseLayer, key.LayerCount };
        VkImageView view = VK_NULL_HANDLE;
        if ( m_Device->CheckResult( vkCreateImageView( m_Device->Vk(), &ci, nullptr, &view ), "vkCreateImageView" ) )
            return VK_NULL_HANDLE;
        m_Views.emplace_back( key, view );
        CountLive( Live::View, 1 );
        return view;
    }

    void ResourceImpl::ReleaseViews() {
        std::vector<VkImageView> views;
        {
            std::lock_guard<std::mutex> lock( m_ViewMutex );
            for ( auto& v : m_Views ) views.push_back( v.second );
            m_Views.clear();
        }
        DeviceImpl* device = m_Device;
        device->DeferDestroy( [device, views = std::move( views )]() {
            CountLive( Live::View, -static_cast<int32_t>( views.size() ) );
            for ( VkImageView v : views ) vkDestroyImageView( device->Vk(), v, nullptr );
        } );
    }

    // ---- Heaps ----------------------------------------------------------------------------------

    HeapImpl::~HeapImpl() {
        g_LiveBytes[4].fetch_sub( static_cast<int64_t>( m_Size ), std::memory_order_relaxed );
        DeviceImpl* device = m_Device;
        VmaAllocation allocation = m_Allocation;
        device->DeferDestroy( [device, allocation]() { if ( allocation ) vmaFreeMemory( device->Allocator(), allocation ); } );
    }

    DescriptorHeapImpl::~DescriptorHeapImpl() {
        DeviceImpl* device = m_Device;
        {
            std::lock_guard<std::mutex> lock( device->m_HeapMutex );
            if ( m_Id && m_Id <= device->m_Heaps.size() ) device->m_Heaps[m_Id - 1] = nullptr;
        }
        if ( m_HeapBuffer ) --device->m_ResourceHeaps;
        VkDescriptorPool pool = m_Pool;
        VkBuffer heapBuffer = m_HeapBuffer;
        VmaAllocation heapAllocation = m_HeapAllocation;
        device->DeferDestroy( [device, pool, heapBuffer, heapAllocation]() {
            if ( pool ) vkDestroyDescriptorPool( device->Vk(), pool, nullptr );
            if ( heapBuffer ) {
                vmaUnmapMemory( device->Allocator(), heapAllocation );
                vmaDestroyBuffer( device->Allocator(), heapBuffer, heapAllocation );
            }
        } );
    }

    // ---- Device ---------------------------------------------------------------------------------

    DeviceImpl::~DeviceImpl() {
        MemLogStop();
        if ( m_Vk.GetDevice() ) vkDeviceWaitIdle( m_Vk.GetDevice() );
        m_Waiter.Stop();
        if ( m_PipelineCacheSave.valid() ) m_PipelineCacheSave.wait();
        if ( m_PipelineCache ) {
            SavePipelineCache();   // no-op unless it grew; also catches a save the thread pool dropped
            vkDestroyPipelineCache( Vk(), m_PipelineCache, nullptr );
        }
        {
            std::lock_guard<std::mutex> lock( m_GarbageMutex );
            for ( auto& g : m_Garbage ) g.second();
            m_Garbage.clear();
        }
        if ( m_Scratch ) vmaDestroyBuffer( m_Allocator, m_Scratch, m_ScratchAllocation );
        if ( m_MarkerBuffer ) vmaDestroyBuffer( m_Allocator, m_MarkerBuffer, m_MarkerAllocation );
        DestroyHeapResources();
        for ( InitCommands& c : m_InitCommands ) vkDestroyCommandPool( Vk(), c.Pool, nullptr );
        m_InitCommands.clear();
        if ( m_BindlessLayout ) vkDestroyDescriptorSetLayout( Vk(), m_BindlessLayout, nullptr );
        if ( m_MaterialSampler ) vkDestroySampler( Vk(), m_MaterialSampler, nullptr );
        m_Queue.Reset();
        for ( auto& page : m_BufferPages ) delete[] page.load();
        if ( m_Allocator ) {
            VmaTotalStatistics stats = {};
            vmaCalculateStatistics( m_Allocator, &stats );
            if ( stats.total.statistics.allocationCount == 0 ) {
                vmaDestroyAllocator( m_Allocator );
            } else {
                // Every allocation still alive is a leak; VMA asserts on them, so log them and leak the allocator instead.
                Logging::Wrn( "Vulkan: {} allocations ({} KB) still alive at device destruction",
                    stats.total.statistics.allocationCount, stats.total.statistics.allocationBytes / 1024 );
                char* json = nullptr;
                vmaBuildStatsString( m_Allocator, &json, VK_TRUE );
                if ( json ) {
                    Logging::Wrn( "Vulkan: leaked allocations: {}", std::string_view( json ).substr( 0, 32768 ) );
                    vmaFreeStatsString( m_Allocator, json );
                }
            }
        }
    }

    bool DeviceImpl::Init() {
        if ( !m_Vk.Init() ) return false;

        VmaAllocatorCreateInfo ci = {};
        ci.physicalDevice = m_Vk.GetPhysicalDevice();
        ci.device = m_Vk.GetDevice();
        ci.instance = m_Vk.GetInstance();
        ci.vulkanApiVersion = VK_API_VERSION_1_3;
        // Mapping maps a whole VkDeviceMemory block, so the default 256 MiB blocks would eat the 32-bit VA.
        ci.preferredLargeHeapBlockSize = 16ull * 1024 * 1024;
        if ( VkCaps().MemoryBudget ) ci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
        if ( VkCaps().MemoryPriority ) ci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;
        m_HeapMode = VkCaps().DescriptorHeap;
        if ( m_HeapMode ) ci.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
        VmaVulkanFunctions functions = {};
        if ( VkUtil::Failed( vmaImportVulkanFunctionsFromVolk( &ci, &functions ), "vmaImportVulkanFunctionsFromVolk" ) ) return false;
        ci.pVulkanFunctions = &functions;
        if ( VkUtil::Failed( vmaCreateAllocator( &ci, &m_Allocator ), "vmaCreateAllocator" ) ) {
            m_Allocator = VK_NULL_HANDLE;
            return false;
        }
        if ( !CreateBindlessLayout() ) return false;
        if ( m_HeapMode && !CreateHeapResources() ) {
            Logging::Wrn( "Vulkan: descriptor heap resources could not be created; using descriptor sets instead." );
            DestroyHeapResources();
            m_HeapMode = false;
        }
        CreateScopeMarkers();
        LoadPipelineCache();

        m_Queue.Attach( new QueueImpl( this, m_Vk.GetGraphicsQueue(), m_Vk.GetGraphicsQueueMutex() ) );
        if ( !m_Queue->Init() ) return false;
        m_Waiter.Start( Vk() );

        const VulkanDeviceCaps& vk = VkCaps();
        m_Caps.Api = Rhi::Backend::Vulkan;
        m_Caps.Shaders = Rhi::ShaderTarget::SPIRV;
        m_Caps.EnhancedBarriers = false;
        m_Caps.LayeredRendering = true;   // shaderOutputLayer is a hard requirement
        VkFormatProperties r11g11b10 = {};
        vkGetPhysicalDeviceFormatProperties( m_Vk.GetPhysicalDevice(), VK_FORMAT_B10G11R11_UFLOAT_PACK32, &r11g11b10 );
        m_Caps.TypedUAVLoadAdditionalFormats = ( r11g11b10.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT ) != 0;
        m_Caps.RootSignature11 = true;
        m_Caps.Native16BitShaderOps = vk.ShaderFloat16;
        m_Caps.HeapConstantBuffers = vk.HeapUniformBuffers;
        m_Caps.ShaderStoresAllStages = vk.VertexStoresAndAtomics && vk.FragmentStoresAndAtomics;
        m_Caps.PushLayouts = vk.MaxPushConstantsSize >= 256;
        if ( !m_Caps.PushLayouts )
            Logging::Err( "Vulkan: the device has {} push-constant bytes, 256 needed: root constants fall back to uniform buffers.",
                vk.MaxPushConstantsSize );
        m_Caps.NativeDescriptorHeapStride = m_HeapMode ? vk.HeapSlotStride : 0;
        m_Caps.Tessellation = vk.TessellationShader;
        m_Caps.TiledResourcesTier = vk.SparseResidency ? 2u : 0u;   // reserved 2D textures; unbound reads only zero if strict
        m_Caps.Integrated = vk.DeviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        // GPU_UPLOAD = device-local + host-visible + coherent: the 256 MB BAR, or all of VRAM with ReBAR.
        VkPhysicalDeviceMemoryProperties memory = {};
        vkGetPhysicalDeviceMemoryProperties( m_Vk.GetPhysicalDevice(), &memory );
        for ( uint32_t h = 0; h < memory.memoryHeapCount; ++h )
            if ( memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT )
                m_Caps.DedicatedVideoMemory = std::max<UINT64>( m_Caps.DedicatedVideoMemory, memory.memoryHeaps[h].size );
        constexpr VkMemoryPropertyFlags kGpuUpload = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
            | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        m_Caps.GpuUploadHeap = false;
        for ( uint32_t i = 0; i < memory.memoryTypeCount; ++i )
            if ( ( memory.memoryTypes[i].propertyFlags & kGpuUpload ) == kGpuUpload ) m_Caps.GpuUploadHeap = true;
        m_Caps.TearingSupported = true;   // the swapchain picks its present mode from the sync interval
        m_Caps.VendorId = vk.VendorId;
        if ( vk.HasLuid ) m_Caps.AdapterLuid = vk.Luid;
        if ( GpuDebug::VkMemLog() ) {
            m_MemLogThread = std::thread( [this] { MemLogRun(); } );
            Logging::Inf( "Vulkan mem: telemetry on (-VKMEMLOG)." );
        }
        return true;
    }

    // ---- Memory telemetry (-VKMEMLOG) -----------------------------------------------------------

    void DeviceImpl::MemLogStop() {
        if ( !m_MemLogThread.joinable() ) return;
        {
            std::lock_guard<std::mutex> lock( m_MemLogMutex );
            m_MemLogStop = true;
        }
        m_MemLogWake.notify_all();
        m_MemLogThread.join();
    }

    void DeviceImpl::MemLogRun() {
        auto mb = []( UINT64 v ) { return static_cast<unsigned>( v >> 20 ); };
        auto live = []( Live k ) { return g_Live[static_cast<size_t>( k )].load( std::memory_order_relaxed ); };
        auto liveMb = []( size_t slot ) { return static_cast<long long>( g_LiveBytes[slot].load( std::memory_order_relaxed ) >> 20 ); };
        VkPhysicalDeviceMemoryProperties props = {};
        vkGetPhysicalDeviceMemoryProperties( m_Vk.GetPhysicalDevice(), &props );
        std::string last;
        for ( ;; ) {
            {
                std::unique_lock<std::mutex> lock( m_MemLogMutex );
                if ( m_MemLogWake.wait_for( lock, std::chrono::seconds( 1 ), [this] { return m_MemLogStop; } ) ) return;
            }
            PROCESS_MEMORY_COUNTERS_EX pmc = {};
            pmc.cb = sizeof( pmc );
            GetProcessMemoryInfo( GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>( &pmc ), sizeof( pmc ) );
            UINT64 used = 0, largestFree = 0;
            {
                SYSTEM_INFO si = {};
                GetSystemInfo( &si );
                auto p = static_cast<const uint8_t*>( si.lpMinimumApplicationAddress );
                const auto end = static_cast<const uint8_t*>( si.lpMaximumApplicationAddress );
                MEMORY_BASIC_INFORMATION mbi = {};
                while ( p < end && VirtualQuery( p, &mbi, sizeof( mbi ) ) == sizeof( mbi ) ) {
                    if ( mbi.State == MEM_FREE ) largestFree = std::max<UINT64>( largestFree, mbi.RegionSize );
                    else used += mbi.RegionSize;
                    p = static_cast<const uint8_t*>( mbi.BaseAddress ) + mbi.RegionSize;
                }
            }
            VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
            vmaGetHeapBudgets( m_Allocator, budgets );
            std::string heaps;
            for ( uint32_t h = 0; h < props.memoryHeapCount; ++h ) {
                const bool device = ( props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) != 0;
                heaps += std::format( "{}{}{}: {}/{} usage {}/{}", h ? ", " : "", device ? "dev" : "host", h,
                    mb( budgets[h].statistics.blockBytes ), mb( budgets[h].statistics.allocationBytes ),
                    mb( budgets[h].usage ), mb( budgets[h].budget ) );
            }
            size_t garbage = 0, held = 0, openLists = 0, sharedPipelines = 0, names = 0, bindings = 0, objectNames = 0;
            uint32_t bufferIds = 0;
            {
                std::lock_guard<std::mutex> lock( m_GarbageMutex );
                garbage = m_Garbage.size();
                held = m_HeldGarbage.size();
                openLists = m_OpenLists.size();
            }
            {
                std::lock_guard<std::mutex> lock( m_SharedPipelineMutex );
                sharedPipelines = m_SharedPipelines.size();
            }
            {
                std::lock_guard<std::mutex> lock( m_NameMutex );
                names = m_Names.size();
            }
            {
                std::lock_guard<std::mutex> lock( m_BufferIdMutex );
                bufferIds = m_NextBufferId - 1 - static_cast<uint32_t>( m_FreeBufferIds.size() );
            }
            VulkanDevice::DebugTableSizes( bindings, objectNames );
            std::string counters = std::format( "VMA blocks/allocs MB {} | live: {} resources (MB default {}, upload {}, readback {},"
                " GPU upload {}, heaps {}), {} buffer ids, {} views, {} descriptor heaps, {} root sigs, {} PSOs ({} shared pipelines),"
                " {} cmd sigs, {} fences, {} allocators, {} lists | garbage {} pending, {} held, {} open lists | names {}, bindings {}, object names {}",
                heaps, live( Live::Resource ), liveMb( 0 ), liveMb( 1 ), liveMb( 2 ), liveMb( 3 ), liveMb( 4 ), bufferIds, live( Live::View ),
                live( Live::DescriptorHeap ), live( Live::RootSignature ), live( Live::Pipeline ), sharedPipelines, live( Live::CommandSignature ),
                live( Live::Fence ), live( Live::CommandAllocator ), live( Live::CommandList ), garbage, held, openLists, names, bindings, objectNames );
            const std::string line = std::format( "Vulkan mem: private {} MB, VA used {} MB, largest free {} MB | {}",
                mb( pmc.PrivateUsage ), mb( used ), mb( largestFree ), counters );
            if ( line == last ) continue;
            last = line;
            Logging::Inf( "{}", line );
        }
    }

    void DeviceImpl::LoadPipelineCache() {
        // RenderDoc reports its own pipelineCacheUUID; saving under it would evict the real cache.
        if ( m_Vk.GetCaps().RenderDoc ) Logging::Inf( "Vulkan: RenderDoc is attached; the pipeline cache is neither loaded nor saved." );
        else if ( Engine::GAPI ) m_PipelineCachePath = Engine::GAPI->GetStartDirectory() + R"(\system\GD3D11\cache\vulkan_pipelines.bin)";
        std::vector<char> data;
        if ( !m_PipelineCachePath.empty() ) {
            std::ifstream in( m_PipelineCachePath, std::ios::binary | std::ios::ate );
            const std::streamoff size = in ? static_cast<std::streamoff>( in.tellg() ) : 0;
            if ( size > 0 && size <= ( 64 << 20 ) ) {
                data.resize( static_cast<size_t>( size ) );
                in.seekg( 0 );
                if ( !in.read( data.data(), size ) ) data.clear();
            }
        }
        // Drivers should reject foreign data themselves; some crash instead, so check the header first.
        VkPhysicalDeviceProperties props = {};
        vkGetPhysicalDeviceProperties( m_Vk.GetPhysicalDevice(), &props );
        VkPipelineCacheHeaderVersionOne header = {};
        if ( data.size() >= sizeof( header ) ) memcpy( &header, data.data(), sizeof( header ) );
        if ( header.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || header.headerSize < sizeof( header )
            || header.vendorID != props.vendorID || header.deviceID != props.deviceID
            || memcmp( header.pipelineCacheUUID, props.pipelineCacheUUID, VK_UUID_SIZE ) != 0 ) {
            if ( !data.empty() ) Logging::Inf( "Vulkan: the pipeline cache belongs to another GPU or driver; starting empty." );
            data.clear();
        }

        VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        ci.initialDataSize = data.size();
        ci.pInitialData = data.empty() ? nullptr : data.data();
        if ( vkCreatePipelineCache( Vk(), &ci, nullptr, &m_PipelineCache ) != VK_SUCCESS && !data.empty() ) {
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            if ( vkCreatePipelineCache( Vk(), &ci, nullptr, &m_PipelineCache ) != VK_SUCCESS ) m_PipelineCache = VK_NULL_HANDLE;
        }
        if ( m_PipelineCache ) m_SavedCacheBytes = ci.initialDataSize;
        if ( m_PipelineCache && !data.empty() ) Logging::Inf( "Vulkan: loaded the pipeline cache ({} KiB).", data.size() / 1024 );
    }

    void DeviceImpl::SavePipelineCache() {
        if ( !m_PipelineCache || m_PipelineCachePath.empty() ) return;
        size_t size = 0;
        if ( vkGetPipelineCacheData( Vk(), m_PipelineCache, &size, nullptr ) != VK_SUCCESS || size == 0 ) return;
        if ( size == m_SavedCacheBytes ) return;   // caches only grow: every pipeline came out of the file
        std::vector<char> data;
        VkResult got;
        do {   // VK_INCOMPLETE: another thread added a pipeline since the size was asked
            data.resize( size += 64 * 1024 );
            got = vkGetPipelineCacheData( Vk(), m_PipelineCache, &size, data.data() );
            if ( got == VK_INCOMPLETE ) size = data.size() * 2;
        } while ( got == VK_INCOMPLETE );
        if ( got != VK_SUCCESS ) return;

        // Write aside and swap in, so a crash mid-write never leaves a truncated cache behind.
        std::error_code ec;
        std::filesystem::create_directories( std::filesystem::path( m_PipelineCachePath ).parent_path(), ec );
        const std::string temp = m_PipelineCachePath + ".tmp";
        {
            std::ofstream out( temp, std::ios::binary | std::ios::trunc );
            if ( !out || !out.write( data.data(), static_cast<std::streamsize>( size ) ) ) return;
        }
        if ( !MoveFileExA( temp.c_str(), m_PipelineCachePath.c_str(), MOVEFILE_REPLACE_EXISTING ) ) {
            Logging::Wrn( "Vulkan: could not save the pipeline cache to {}.", m_PipelineCachePath );
            return;
        }
        m_SavedCacheBytes = size;
        Logging::Inf( "Vulkan: saved the pipeline cache ({} KiB).", size / 1024 );
    }

    SharedPipeline* DeviceImpl::AcquireSharedPipeline( const std::string& key ) {
        std::lock_guard<std::mutex> lock( m_SharedPipelineMutex );
        auto it = m_SharedPipelines.find( key );
        if ( it == m_SharedPipelines.end() ) return nullptr;
        ++it->second.Users;
        m_SharedPipelineHits.fetch_add( 1, std::memory_order_relaxed );
        return &it->second;
    }

    SharedPipeline* DeviceImpl::PublishSharedPipeline( const std::string& key, VkPipeline pipeline ) {
        std::lock_guard<std::mutex> lock( m_SharedPipelineMutex );
        auto [it, inserted] = m_SharedPipelines.try_emplace( key );
        if ( inserted ) {
            it->second.Pipeline = pipeline;
            it->second.Key = &it->first;
        } else {
            DeferDestroy( [this, pipeline]() { vkDestroyPipeline( Vk(), pipeline, nullptr ); } );
        }
        ++it->second.Users;
        return &it->second;
    }

    void DeviceImpl::ReleaseSharedPipeline( SharedPipeline* shared ) {
        std::lock_guard<std::mutex> lock( m_SharedPipelineMutex );
        if ( --shared->Users ) return;
        const VkPipeline pipeline = shared->Pipeline;
        DeferDestroy( [this, pipeline]() { vkDestroyPipeline( Vk(), pipeline, nullptr ); } );
        m_SharedPipelines.erase( *shared->Key );
    }

    void DeviceImpl::AddRecordStats( const RecordStats& s ) {
        std::lock_guard<std::mutex> lock( m_StatsMutex );
        m_Stats.Draws += s.Draws;
        m_Stats.Pushes += s.Pushes;
        m_Stats.Writes += s.Writes;
        m_Stats.Scopes += s.Scopes;
        m_Stats.PushConstants += s.PushConstants;
        m_Stats.PushConstantBytes += s.PushConstantBytes;
        m_Stats.ConstUploads += s.ConstUploads;
        m_Stats.ConstUploadBytes += s.ConstUploadBytes;
        m_Stats.ConstUboReused += s.ConstUboReused;
        m_Stats.ConstUboWritesSkipped += s.ConstUboWritesSkipped;
        m_Stats.WritesConstUbo += s.WritesConstUbo;
        m_Stats.WritesRootCbv += s.WritesRootCbv;
        m_Stats.WritesRootBuffer += s.WritesRootBuffer;
        m_Stats.WritesTable += s.WritesTable;
        m_Stats.IndirectTicks += s.IndirectTicks;
        m_Stats.DrawTicks += s.DrawTicks;
        m_Stats.PushTicks += s.PushTicks;
        m_Stats.DriverDrawTicks += s.DriverDrawTicks;
    }

    void DeviceImpl::AddConstUse( const std::unordered_map<uint64_t, ConstUse>& uses ) {
        std::lock_guard<std::mutex> lock( m_StatsMutex );
        for ( const auto& kv : uses ) {
            const ConstUse& u = kv.second;
            const RootSignatureImpl::Param& p = u.Rs->m_Params[u.Param];
            ConstUseTotal& t = m_ConstUse[u.Rs->m_Name + "/" + std::to_string( u.Param )];
            t.Rs = u.Rs->m_Name;
            t.Param = u.Param;
            t.Register = p.Binding;
            t.Dwords = p.ConstDwords;
            t.PushOffset = p.PushOffset;
            t.PerDraw = p.PerDraw;
            t.Sets += u.Sets;
            t.Flushes += u.Flushes;
            for ( uint64_t v : u.Values ) t.Frame.insert( v );
        }
    }

    void DeviceImpl::NotePresent() {
        {
            // A list left unsubmitted for a whole frame was abandoned; forget it so held garbage can't pile up.
            std::lock_guard<std::mutex> lock( m_GarbageMutex );
            ++m_PresentCount;
            for ( auto it = m_OpenLists.begin(); it != m_OpenLists.end(); ) {
                if ( m_PresentCount - it->second < 2 ) { ++it; continue; }
                if ( !m_LoggedStaleList ) {
                    m_LoggedStaleList = true;
                    Logging::Wrn( "Vulkan: a command list was Reset but not submitted for a frame; no longer holding garbage for it." );
                }
                it = m_OpenLists.erase( it );
            }
            ReleaseHeldGarbageLocked();
        }
        LARGE_INTEGER now = {};
        QueryPerformanceCounter( &now );
        LARGE_INTEGER freq = {};
        QueryPerformanceFrequency( &freq );
        if ( !m_StatsStart ) m_StatsStart = now.QuadPart;
        if ( m_LastPresentTicks && m_FrameSamples < kStatsPresents ) {
            m_FrameMs[m_FrameSamples++] = static_cast<float>( ( now.QuadPart - m_LastPresentTicks ) * 1000.0 / freq.QuadPart );
        }
        m_LastPresentTicks = now.QuadPart;
        if ( GpuDebug::VkLowerLog() ) {
            // Per root-constant parameter: sets, uploads it would cost as a uniform buffer, distinct values, per frame.
            std::vector<ConstUseTotal> report;
            {
                std::lock_guard<std::mutex> lock( m_StatsMutex );
                for ( auto& kv : m_ConstUse ) {
                    kv.second.DistinctSum += kv.second.Frame.size();
                    kv.second.Frame.clear();
                }
                if ( ++m_ConstUsePresents >= kStatsPresents * 5 ) {
                    for ( auto& kv : m_ConstUse ) {
                        ConstUseTotal t = kv.second;
                        t.Frame.clear();
                        report.push_back( std::move( t ) );
                    }
                    m_ConstUse.clear();
                }
            }
            if ( !report.empty() ) {
                const double f = m_ConstUsePresents;
                m_ConstUsePresents = 0;
                std::sort( report.begin(), report.end(), []( const ConstUseTotal& a, const ConstUseTotal& b ) {
                    return a.Flushes * ( ( a.Dwords * 4 + 15 ) & ~15u ) > b.Flushes * ( ( b.Dwords * 4 + 15 ) & ~15u ); } );
                for ( const ConstUseTotal& t : report ) {
                    Logging::Inf( "VkLower use rs '{}' p{} b{} {} dwords{} {}: per frame {:.2f} sets, {:.2f} flushes ({:.0f} ring bytes as UBO), "
                        "{:.2f} distinct values", t.Rs, t.Param, t.Register, t.Dwords, t.PerDraw ? " per-draw" : "",
                        t.PushOffset != RootSignatureImpl::kNoPush ? std::format( "push@{}", t.PushOffset ) : std::string( "UBO" ),
                        t.Sets / f, t.Flushes / f, t.Flushes * ( ( t.Dwords * 4 + 15 ) & ~15u ) / f, t.DistinctSum / f );
                }
            }
        }
        if ( ++m_StatsPresents >= kStatsPresents ) {
            RecordStats s;
            {
                std::lock_guard<std::mutex> lock( m_StatsMutex );
                s = m_Stats;
                m_Stats = {};
            }
            uint32_t submits = 0;
            {
                std::lock_guard<std::mutex> lock( m_Queue->m_Mutex );
                submits = m_Queue->m_SubmitCount;
                m_Queue->m_SubmitCount = 0;
            }
            const uint32_t f = m_StatsPresents;
            auto ms = [&]( int64_t ticks ) { return static_cast<double>( ticks ) * 1000.0 / static_cast<double>( freq.QuadPart ) / f; };
            auto waited = [&]( Wait w ) { return ms( m_WaitTicks[static_cast<uint32_t>( w )].exchange( 0 ) ); };
            const double gpuMs = static_cast<double>( m_Queue->TakeGpuTicks() ) * VkCaps().TimestampPeriod / 1e6 / f;
            const uint32_t generation = m_PipelineGeneration.load( std::memory_order_relaxed );
            const uint32_t pipelines = generation - m_StatsGeneration;
            m_StatsGeneration = generation;
            Logging::Inf( "Vulkan per frame (avg of {}): {:.2f} ms, GPU busy {:.2f} ms; CPU blocked: fences {:.2f}, acquire {:.2f}, "
                "present {:.2f}, submit {:.2f}, frame latency {:.2f} ms; {} draws, {} descriptor pushes ({} descriptors), "
                "{} push-constant updates, {} render scopes, {} submits; over all {} frames: "
                "{} pipelines created ({} PSOs shared an existing one), {} resources created, {} heap descriptor writes.",
                f, ms( now.QuadPart - m_StatsStart ), gpuMs, waited( Wait::Fence ),
                waited( Wait::Acquire ), waited( Wait::Present ), waited( Wait::Submit ), waited( Wait::Latency ),
                s.Draws / f, s.Pushes / f, s.Writes / f, s.PushConstants / f, s.Scopes / f, submits / f,
                f, pipelines, m_SharedPipelineHits.exchange( 0 ), m_ResourcesCreated.exchange( 0 ), m_HeapWrites.exchange( 0 ) );
            Logging::Inf( "Vulkan root bindings per frame: {} root-constant UBO uploads ({} bytes), {} reused, {} rebinds skipped; descriptor "
                "writes: {} root-constant UBOs, {} root CBVs, {} root SRV/UAVs, {} table slots; {} push-constant bytes.",
                s.ConstUploads / f, s.ConstUploadBytes / f, s.ConstUboReused / f, s.ConstUboWritesSkipped / f, s.WritesConstUbo / f, s.WritesRootCbv / f, s.WritesRootBuffer / f,
                s.WritesTable / f, s.PushConstantBytes / f );
            if ( GpuDebug::VkRecordTicks() ) Logging::Inf( "Vulkan recording per frame, summed over threads: ExecuteIndirect {:.2f} ms, direct draws/dispatches {:.2f} ms; "
                "of both, driver push descriptors {:.2f} ms and driver draw calls {:.2f} ms.",
                ms( s.IndirectTicks ), ms( s.DrawTicks ), ms( s.PushTicks ), ms( s.DriverDrawTicks ) );
            if ( m_FrameSamples > 0 ) {
                // Averages hide missed refreshes; the spread shows them.
                float* first = m_FrameMs.data();
                float* last = first + m_FrameSamples;
                std::nth_element( first, first + m_FrameSamples / 2, last );
                const float p50 = first[m_FrameSamples / 2];
                const uint32_t slow = static_cast<uint32_t>( std::count_if( first, last, [p50]( float v ) { return v > p50 * 1.5f; } ) );
                const uint32_t fast = static_cast<uint32_t>( std::count_if( first, last, [p50]( float v ) { return v < p50 * 0.5f; } ) );
                const float maxMs = *std::max_element( first, last );
                std::nth_element( first, first + m_FrameSamples * 99 / 100, last );
                Logging::Inf( "Vulkan frame times: p50 {:.2f}, p99 {:.2f}, max {:.2f} ms; of {} frames {} over 1.5x p50, {} under 0.5x p50.",
                    p50, first[m_FrameSamples * 99 / 100], maxMs, m_FrameSamples, slow, fast );
            }
            m_FrameSamples = 0;
            m_StatsPresents = 0;
            m_StatsStart = now.QuadPart;
        }

        constexpr uint32_t kQuietPresents = 300;   // ~5 s at 60 fps without a new pipeline
        const uint32_t generation = m_PipelineGeneration.load( std::memory_order_relaxed );
        if ( generation == m_SavedGeneration ) return;
        if ( generation != m_SeenGeneration ) {
            m_SeenGeneration = generation;
            m_QuietPresents = 0;
            return;
        }
        if ( ++m_QuietPresents < kQuietPresents ) return;
        if ( m_PipelineCacheSave.valid() && m_PipelineCacheSave.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready ) return;
        // Several MiB to fetch and write: not on the render thread
        if ( Engine::WorkerThreadPool )
            m_PipelineCacheSave = Engine::WorkerThreadPool->enqueue( [this]( const std::stop_token& ) { SavePipelineCache(); } ).future;
        else
            SavePipelineCache();
        m_SavedGeneration = generation;
    }

    bool DeviceImpl::GetHdrOutput( float& maxNits, float& minNits, float& maxFullFrameNits ) const {
        // HDR state lives in DXGI on Windows; find this adapter's outputs by LUID.
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        if ( !VkCaps().HasLuid || FAILED( CreateDXGIFactory1( IID_PPV_ARGS( factory.GetAddressOf() ) ) )
            || FAILED( factory->EnumAdapterByLuid( VkCaps().Luid, IID_PPV_ARGS( adapter.GetAddressOf() ) ) ) ) {
            return false;
        }
        ComPtr<IDXGIOutput> output;
        for ( UINT i = 0; adapter->EnumOutputs( i, output.ReleaseAndGetAddressOf() ) != DXGI_ERROR_NOT_FOUND; ++i ) {
            ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 desc = {};
            if ( FAILED( output.As( &output6 ) ) || FAILED( output6->GetDesc1( &desc ) ) ) continue;
            if ( desc.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ) continue;
            maxNits = desc.MaxLuminance;
            minNits = desc.MinLuminance;
            maxFullFrameNits = desc.MaxFullFrameLuminance;
            return true;
        }
        return false;
    }

    bool DeviceImpl::CheckResult( VkResult result, const char* what ) {
        if ( result >= VK_SUCCESS ) return false;
        if ( result == VK_ERROR_DEVICE_LOST ) {
            if ( !m_DeviceLost.exchange( true ) ) {
                Logging::Err( "Vulkan: device lost ({}).", what );
                LogDeviceFault();
                LogScopeMarkers();
            }
        } else {
            VkUtil::Failed( result, what );
            // In the 32-bit game, host memory runs out as address space; say how much was left (a few lines at most).
            static std::atomic<int> s_logged{ 0 };
            if ( ( result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY ) && s_logged.fetch_add( 1 ) < 4 )
                VkUtil::LogAddressSpace( "at the allocation failure" );
        }
        return true;
    }

    void DeviceImpl::LogDeviceFault() const {
        // VK_EXT_device_fault: the driver's own account of what faulted (the counterpart of D3D12's DRED dump).
        if ( !VkCaps().DeviceFault ) {
            Logging::Wrn( "Vulkan: VK_EXT_device_fault is unavailable; no fault details." );
            return;
        }
        VkDeviceFaultCountsEXT counts = { VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT };
        if ( vkGetDeviceFaultInfoEXT( Vk(), &counts, nullptr ) < VK_SUCCESS ) return;
        std::vector<VkDeviceFaultAddressInfoEXT> addresses( counts.addressInfoCount );
        std::vector<VkDeviceFaultVendorInfoEXT> vendor( counts.vendorInfoCount );
        VkDeviceFaultInfoEXT info = { VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT };
        info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
        info.pVendorInfos = vendor.empty() ? nullptr : vendor.data();
        counts.vendorBinarySize = 0;   // the binary dump is vendor tooling input; skip it
        if ( vkGetDeviceFaultInfoEXT( Vk(), &counts, &info ) < VK_SUCCESS ) return;
        Logging::Err( "Vulkan device fault: {}", info.description );
        for ( const VkDeviceFaultAddressInfoEXT& a : addresses ) {
            Logging::Err( "  address 0x{:016X} (+/-0x{:X}), kind {}", a.reportedAddress, a.addressPrecision, static_cast<int>( a.addressType ) );
            m_Vk.LogAddressOwners( a.reportedAddress, a.addressPrecision );
            LogBufferOwners( a.reportedAddress, a.addressPrecision );
        }
        for ( const VkDeviceFaultVendorInfoEXT& v : vendor )
            Logging::Err( "  vendor: {} (code 0x{:X}, data 0x{:X})", v.description, v.vendorFaultCode, v.vendorFaultData );
    }

    void DeviceImpl::LogBufferOwners( uint64_t address, uint64_t precision ) const {
        // Live RHI buffers only (device addresses exist with descriptor heaps).
        const uint64_t lo = address > precision ? address - precision : 0;
        const uint64_t hi = address + precision;
        for ( uint32_t id = 1; id < m_NextBufferId && ( id >> kPageBits ) < kPageCount; ++id ) {
            ResourceImpl** entries = m_BufferPages[id >> kPageBits].load( std::memory_order_acquire );
            if ( !entries ) continue;
            const ResourceImpl* r = reinterpret_cast<const std::atomic<ResourceImpl*>*>( &entries[id & ( ( 1u << kPageBits ) - 1 )] )
                ->load( std::memory_order_acquire );
            if ( !r || !r->m_DeviceAddress ) continue;
            if ( r->m_DeviceAddress < hi && r->m_DeviceAddress + r->m_Size > lo )
                Logging::Err( "  live RHI buffer #{} '{}' at [0x{:X}, 0x{:X}), heap type {}", id,
                    m_Vk.GetObjectName( VkUtil::HandleToU64( r->m_Buffer ) ), r->m_DeviceAddress, r->m_DeviceAddress + r->m_Size,
                    static_cast<int>( r->m_HeapType ) );
        }
    }

    void DeviceImpl::LogHostMemory( const char* stage ) {
        auto mib = []( uint64_t v ) { return static_cast<double>( v ) / ( 1024.0 * 1024.0 ); };
        VkPhysicalDeviceMemoryProperties props = {};
        vkGetPhysicalDeviceMemoryProperties( m_Vk.GetPhysicalDevice(), &props );
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets( m_Allocator, budgets );
        // Heaps with a host-visible memory type: their blocks can be mapped, and on Windows they hold process address space.
        std::string heaps;
        for ( uint32_t h = 0; h < props.memoryHeapCount; ++h ) {
            bool hostVisible = false;
            for ( uint32_t t = 0; t < props.memoryTypeCount; ++t )
                hostVisible |= props.memoryTypes[t].heapIndex == h && ( props.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT );
            if ( !hostVisible ) continue;
            const bool device = ( props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) != 0;
            heaps += std::format( "{}{} heap {}: {:.1f} MiB in {} blocks, {:.1f} MiB allocated", heaps.empty() ? "" : "; ",
                device ? "device-local" : "system", h, mib( budgets[h].statistics.blockBytes ), budgets[h].statistics.blockCount,
                mib( budgets[h].statistics.allocationBytes ) );
        }

        // Live CPU-visible buffers, grouped by name with trailing frame/slot digits dropped ("VobInstanceRing0..2").
        struct Group { uint64_t Bytes = 0; uint32_t Count = 0; };
        std::unordered_map<std::string, Group> groups;
        uint64_t total = 0;
        {
            // Held while reading: a ResourceImpl being deleted blocks in ForgetBuffer until this is done.
            std::lock_guard<std::mutex> lock( m_BufferIdMutex );
            for ( uint32_t id = 1; id < m_NextBufferId && ( id >> kPageBits ) < kPageCount; ++id ) {
                ResourceImpl** entries = m_BufferPages[id >> kPageBits].load( std::memory_order_acquire );
                if ( !entries ) continue;
                const ResourceImpl* r = entries[id & ( ( 1u << kPageBits ) - 1 )];
                if ( !r || r->m_HeapType == D3D12_HEAP_TYPE_DEFAULT ) continue;
                std::string name = m_Vk.GetObjectName( VkUtil::HandleToU64( r->m_Buffer ) );
                if ( name.rfind( "VB:", 0 ) == 0 ) name = "VB:* (dynamic vertex buffers)";
                while ( !name.empty() && name.back() >= '0' && name.back() <= '9' ) name.pop_back();
                // Names are only kept with VK_EXT_device_address_binding_report; else group by size.
                if ( name.empty() ) name = std::format( "(unnamed, {} KiB)", r->m_Size / 1024 );
                const char* heap = r->m_HeapType == D3D12_HEAP_TYPE_UPLOAD ? "UPLOAD"
                    : r->m_HeapType == D3D12_HEAP_TYPE_READBACK ? "READBACK" : "GPU_UPLOAD";
                Group& g = groups[std::format( "{} {}", heap, name )];
                g.Bytes += r->m_Size;
                ++g.Count;
                total += r->m_Size;
            }
        }
        std::vector<std::pair<std::string, Group>> sorted( groups.begin(), groups.end() );
        std::sort( sorted.begin(), sorted.end(), []( const auto& a, const auto& b ) { return a.second.Bytes > b.second.Bytes; } );
        std::string top;
        constexpr size_t kShown = 12;
        for ( size_t i = 0; i < sorted.size() && i < kShown; ++i )
            top += std::format( "{}{} x{} {:.1f} MiB", i ? ", " : "", sorted[i].first, sorted[i].second.Count, mib( sorted[i].second.Bytes ) );
        if ( sorted.size() > kShown ) top += std::format( ", {} more groups", sorted.size() - kShown );
        Logging::Inf( "Vulkan host memory {}: {} | live CPU-visible buffers {:.1f} MiB: {}", stage, heaps, mib( total ), top );
        // Every heap: blocks are vkAllocateMemory calls (dedicated allocations included), which drivers cap and count.
        VmaTotalStatistics all = {};
        vmaCalculateStatistics( m_Allocator, &all );
        std::string perHeap;
        for ( uint32_t h = 0; h < props.memoryHeapCount; ++h ) {
            const VmaStatistics& st = all.memoryHeap[h].statistics;
            if ( !st.blockCount ) continue;
            perHeap += std::format( "{}heap {}{}: {} blocks {:.1f} MiB, {} allocations {:.1f} MiB", perHeap.empty() ? "" : "; ", h,
                ( props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) ? " (device-local)" : "", st.blockCount,
                mib( st.blockBytes ), st.allocationCount, mib( st.allocationBytes ) );
        }
        VkPhysicalDeviceProperties devProps = {};
        vkGetPhysicalDeviceProperties( m_Vk.GetPhysicalDevice(), &devProps );
        Logging::Inf( "Vulkan memory {}: {} (device limit {} allocations)", stage, perHeap, devProps.limits.maxMemoryAllocationCount );
        if ( GpuDebug::VkMemDump() ) {
            // VMA's detailed map: every block and allocation with its name, for offline sizing work.
            static int s_dumps = 0;
            char* json = nullptr;
            vmaBuildStatsString( m_Allocator, &json, VK_TRUE );
            if ( json ) {
                const std::string file = std::format( "GD3D11_vkmem_{}.json", ++s_dumps );
                std::ofstream( file, std::ios::binary ) << json;
                vmaFreeStatsString( m_Allocator, json );
                Logging::Inf( "Vulkan memory {}: detailed map written to {}.", stage, file );
            }
        }
    }

    // ---- Scope breadcrumbs ----------------------------------------------------------------------

    void DeviceImpl::CreateScopeMarkers() {
        if ( !VkCaps().BufferMarkerAMD && !VkCaps().DiagnosticCheckpointsNV ) {
            Logging::Wrn( "Vulkan: no buffer markers or diagnostic checkpoints; device-loss logs will lack scope names." );
            return;
        }
        m_MarkerNames.assign( kMarkerSlots, nullptr );
        m_DrawCrumbs = GpuDebug::VkDrawCrumbs();
        if ( m_DrawCrumbs ) Logging::Wrn( "Vulkan: -VKDRAWCRUMBS: a breadcrumb around every draw and dispatch (slower)." );
        if ( !VkCaps().BufferMarkerAMD ) return;
        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = kMarkerSlots * sizeof( uint32_t );
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        // Cached system memory: a ReBAR/VRAM mapping may not be readable once the device is gone.
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VmaAllocationInfo info = {};
        if ( VkUtil::Failed( vmaCreateBuffer( m_Allocator, &bi, &ai, &m_MarkerBuffer, &m_MarkerAllocation, &info ), "vmaCreateBuffer (scope markers)" ) ) {
            m_MarkerBuffer = VK_NULL_HANDLE;
            return;
        }
        if ( !info.pMappedData ) return;
        m_MarkerCpu = static_cast<volatile uint32_t*>( info.pMappedData );
        std::memset( info.pMappedData, 0, bi.size );
        SetObjectName( VK_OBJECT_TYPE_BUFFER, VkUtil::HandleToU64( m_MarkerBuffer ), "GpuScopeMarkers" );
    }

    uint32_t DeviceImpl::BeginScopeMarker( VkCommandBuffer cmd, const wchar_t* name ) {
        if ( m_MarkerNames.empty() ) return kNoMarker;
        const uint32_t slot = m_NextMarker.fetch_add( 1, std::memory_order_relaxed ) % kMarkerSlots;
        m_MarkerNames[slot] = name;
        if ( m_MarkerCpu ) {
            m_MarkerCpu[slot] = 0;
            vkCmdWriteBufferMarkerAMD( cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_MarkerBuffer, slot * sizeof( uint32_t ), 1 );
        }
        // Checkpoint markers are opaque pointers: 2 * slot + 1 = begun, + 2 = ended.
        if ( VkCaps().DiagnosticCheckpointsNV ) vkCmdSetCheckpointNV( cmd, reinterpret_cast<const void*>( uintptr_t( slot ) * 2 + 1 ) );
        return slot;
    }

    const wchar_t* DeviceImpl::InternName( const wchar_t* name ) {
        std::lock_guard<std::mutex> lock( m_NameMutex );
        return m_Names.emplace( name ? name : L"" ).first->c_str();
    }

    void DeviceImpl::EndScopeMarker( VkCommandBuffer cmd, uint32_t slot ) {
        if ( slot == kNoMarker ) return;
        if ( m_MarkerCpu )
            vkCmdWriteBufferMarkerAMD( cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_MarkerBuffer, slot * sizeof( uint32_t ), 2 );
        if ( VkCaps().DiagnosticCheckpointsNV ) vkCmdSetCheckpointNV( cmd, reinterpret_cast<const void*>( uintptr_t( slot ) * 2 + 2 ) );
    }

    void DeviceImpl::LogScopeMarkers() const {
        if ( m_MarkerNames.empty() ) return;
        auto name = [&]( uint32_t slot ) {
            const wchar_t* w = m_MarkerNames[slot % kMarkerSlots];
            char buffer[128] = "?";
            if ( w ) {
                const int n = WideCharToMultiByte( CP_UTF8, 0, w, -1, buffer, sizeof( buffer ), nullptr, nullptr );
                if ( n <= 0 ) buffer[0] = '\0';
                buffer[sizeof( buffer ) - 1] = '\0';
            }
            return std::string( buffer );
        };

        if ( VkCaps().DiagnosticCheckpointsNV ) {
            // The last checkpoint each pipeline stage passed; the queue isn't locked, a submit may hold it.
            uint32_t count = 0;
            vkGetQueueCheckpointDataNV( m_Queue->m_Queue, &count, nullptr );
            std::vector<VkCheckpointDataNV> data( count, { VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV } );
            if ( count ) vkGetQueueCheckpointDataNV( m_Queue->m_Queue, &count, data.data() );
            for ( uint32_t i = 0; i < count; ++i ) {
                const uintptr_t v = reinterpret_cast<uintptr_t>( data[i].pCheckpointMarker );
                const char* stage = data[i].stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT ? "top of pipe"
                    : data[i].stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT ? "bottom of pipe" : "stage";
                if ( !v ) continue;
                Logging::Err( "Vulkan checkpoint, {} (0x{:X}): {} of {}", stage, static_cast<uint32_t>( data[i].stage ),
                    ( v % 2 ) ? "begin" : "end", name( static_cast<uint32_t>( ( v - 1 ) / 2 ) ) );
            }
        }

        if ( !m_MarkerCpu ) return;
        // Scopes whose begin landed but whose end did not: what the GPU was inside when it stopped.
        constexpr uint32_t kWindow = kMarkerSlots / 2;   // only the most recent markers; older ring slots may hold stale values
        constexpr size_t kCompletedShown = 12;
        constexpr size_t kOpenShown = 24;   // with draw crumbs many draws are in flight; the newest ones matter
        const uint32_t next = m_NextMarker.load();
        const uint32_t count = std::min( next, kWindow );
        std::vector<uint32_t> open, completed;
        for ( uint32_t n = next - count; n != next; ++n ) {
            const uint32_t slot = n % kMarkerSlots;
            if ( m_MarkerCpu[slot] == 1 ) open.push_back( slot );
            else if ( m_MarkerCpu[slot] == 2 ) completed.push_back( slot );
        }
        const size_t firstShown = completed.size() > kCompletedShown ? completed.size() - kCompletedShown : 0;
        for ( size_t i = firstShown; i < completed.size(); ++i )
            Logging::Inf( "Vulkan GPU scope finished:     {}", name( completed[i] ) );
        if ( open.empty() ) {
            Logging::Wrn( "Vulkan GPU scope: none open — the GPU stopped outside any marker (or after the last one above)." );
            return;
        }
        if ( open.size() > kOpenShown )
            Logging::Err( "Vulkan GPU scope STILL OPEN:   ... {} older ones not shown", open.size() - kOpenShown );
        for ( size_t i = open.size() > kOpenShown ? open.size() - kOpenShown : 0; i < open.size(); ++i )
            Logging::Err( "Vulkan GPU scope STILL OPEN:   {}", name( open[i] ) );
    }

    bool DeviceImpl::CreateBindlessLayout() {
        // The global heap: one mutable array (set 1, binding 0) that every ResourceDescriptorHeap[] access indexes.
        VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        features.pNext = &f12;
        vkGetPhysicalDeviceFeatures2( m_Vk.GetPhysicalDevice(), &features );

        static VkDescriptorType types[4];
        uint32_t typeCount = 0;
        types[typeCount++] = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        types[typeCount++] = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        if ( TypedHeap() ) return CreateTypedBindlessLayout();
        if ( f12.descriptorBindingStorageBufferUpdateAfterBind ) types[typeCount++] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if ( VkCaps().HeapUniformBuffers ) types[typeCount++] = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;

        VkMutableDescriptorTypeListEXT list = { typeCount, types };
        VkMutableDescriptorTypeCreateInfoEXT mutableInfo = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT };
        mutableInfo.mutableDescriptorTypeListCount = 1;
        mutableInfo.pMutableDescriptorTypeLists = &list;

        const VkDescriptorBindingFlags bindingFlags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
            | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        flagsInfo.pNext = &mutableInfo;
        flagsInfo.bindingCount = 1;
        flagsInfo.pBindingFlags = &bindingFlags;

        VkDescriptorSetLayoutBinding binding = {};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
        binding.descriptorCount = VulkanDevice::kBindlessHeapSize;
        binding.stageFlags = VK_SHADER_STAGE_ALL;
        VkDescriptorSetLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        ci.pNext = &flagsInfo;
        ci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        ci.bindingCount = 1;
        ci.pBindings = &binding;
        if ( VkUtil::Failed( vkCreateDescriptorSetLayout( Vk(), &ci, nullptr, &m_BindlessLayout ), "vkCreateDescriptorSetLayout (bindless)" ) ) {
            m_BindlessLayout = VK_NULL_HANDLE;
            return false;
        }
        m_MutableTypes.assign( types, types + typeCount );
        return true;
    }

    bool DeviceImpl::CreateTypedBindlessLayout() {
        // No mutable descriptors (GTX 10xx): one array per descriptor type in set 1, all indexed with the D3D12 heap
        // index. VulkanSpirvHeapSplit.h moves each ResourceDescriptorHeap variable of the SPIR-V to its type's binding.
        // The arrays are fixed-size (only a set's last binding may have a variable count); a slot holds the descriptor
        // last written to it in the array of its type, the other arrays keep whatever they held.
        const VulkanDeviceCaps& caps = VkCaps();
        VkDescriptorSetLayoutBinding bindings[SpirvHeapSplit::Count] = {};
        VkDescriptorBindingFlags flags[SpirvHeapSplit::Count] = {};
        uint32_t count = 0;
        m_MutableTypes.clear();
        auto add = [&]( SpirvHeapSplit::Binding slot, VkDescriptorType type ) {
            VkDescriptorSetLayoutBinding& b = bindings[count];
            b.binding = slot;
            b.descriptorType = type;
            b.descriptorCount = VulkanDevice::kBindlessHeapSize;
            b.stageFlags = VK_SHADER_STAGE_ALL;
            flags[count++] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
            m_MutableTypes.push_back( type );
        };
        add( SpirvHeapSplit::SampledImages, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE );
        add( SpirvHeapSplit::StorageImages, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE );
        if ( caps.HeapStorageBuffers ) add( SpirvHeapSplit::StorageBuffers, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER );
        if ( caps.HeapUniformBuffers ) add( SpirvHeapSplit::UniformBuffers, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER );

        VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        flagsInfo.bindingCount = count;
        flagsInfo.pBindingFlags = flags;
        VkDescriptorSetLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        ci.pNext = &flagsInfo;
        ci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        ci.bindingCount = count;
        ci.pBindings = bindings;
        if ( VkUtil::Failed( vkCreateDescriptorSetLayout( Vk(), &ci, nullptr, &m_BindlessLayout ), "vkCreateDescriptorSetLayout (typed bindless)" ) ) {
            m_BindlessLayout = VK_NULL_HANDLE;
            m_MutableTypes.clear();
            return false;
        }
        Logging::Inf( "Vulkan: typed bindless heap: {} arrays of {} (sampled images, storage images{}{}).", count,
            VulkanDevice::kBindlessHeapSize, caps.HeapStorageBuffers ? ", storage buffers" : "",
            caps.HeapUniformBuffers ? ", uniform buffers" : "" );
        return true;
    }

    uint32_t DeviceImpl::TypedHeapBinding( VkDescriptorType type ) {
        switch ( type ) {
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return SpirvHeapSplit::StorageImages;
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return SpirvHeapSplit::StorageBuffers;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return SpirvHeapSplit::UniformBuffers;
        default: return SpirvHeapSplit::SampledImages;
        }
    }

    bool DeviceImpl::CreateHeapResources() {
        const VulkanDeviceCaps& caps = VkCaps();
        // The sampler heap only holds the implementation's reserved range: every sampler is an embedded static sampler.
        m_SamplerHeapSize = AlignUp( std::max<VkDeviceSize>( caps.HeapSamplerReserved, 4096 ), 4096 );
        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = m_SamplerHeapSize;
        bi.usage = VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if ( VkUtil::Failed( vmaCreateBufferWithAlignment( m_Allocator, &bi, &ai, std::max<VkDeviceSize>( caps.HeapSamplerAlignment, 1 ),
                &m_SamplerHeap, &m_SamplerHeapAllocation, nullptr ), "vmaCreateBuffer (sampler heap)" ) ) {
            m_SamplerHeap = VK_NULL_HANDLE;
            return false;
        }
        VkBufferDeviceAddressInfo addr = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        addr.buffer = m_SamplerHeap;
        m_SamplerHeapAddress = vkGetBufferDeviceAddress( Vk(), &addr );
        SetObjectName( VK_OBJECT_TYPE_BUFFER, VkUtil::HandleToU64( m_SamplerHeap ), "SamplerHeap" );

        // Root descriptors left unbound read zeros from here (D3D12 hardware returns 0 for them too).
        bi.size = 65536;
        bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info = {};
        if ( VkUtil::Failed( vmaCreateBuffer( m_Allocator, &bi, &ai, &m_NullBuffer, &m_NullBufferAllocation, &info ), "vmaCreateBuffer (null buffer)" ) ) {
            m_NullBuffer = VK_NULL_HANDLE;
            return false;
        }
        if ( info.pMappedData ) {
            std::memset( info.pMappedData, 0, static_cast<size_t>( bi.size ) );
            vmaFlushAllocation( m_Allocator, m_NullBufferAllocation, 0, VK_WHOLE_SIZE );
        }
        addr.buffer = m_NullBuffer;
        m_NullBufferAddress = vkGetBufferDeviceAddress( Vk(), &addr );
        SetObjectName( VK_OBJECT_TYPE_BUFFER, VkUtil::HandleToU64( m_NullBuffer ), "NullRootBuffer" );
        return AllocateResourceHeap( VulkanDevice::kBindlessHeapSize, m_SpareResourceHeap );
    }

    void DeviceImpl::DestroyHeapResources() {
        if ( m_SamplerHeap ) vmaDestroyBuffer( m_Allocator, m_SamplerHeap, m_SamplerHeapAllocation );
        if ( m_NullBuffer ) vmaDestroyBuffer( m_Allocator, m_NullBuffer, m_NullBufferAllocation );
        if ( m_SpareResourceHeap.Buffer ) {
            vmaUnmapMemory( m_Allocator, m_SpareResourceHeap.Allocation );
            vmaDestroyBuffer( m_Allocator, m_SpareResourceHeap.Buffer, m_SpareResourceHeap.Allocation );
        }
        m_SamplerHeap = VK_NULL_HANDLE;
        m_NullBuffer = VK_NULL_HANDLE;
        m_SpareResourceHeap = {};
    }

    bool DeviceImpl::AllocateResourceHeap( uint32_t numDescriptors, ResourceHeapMemory& out ) {
        // Slot i at i * stride (the stride the SPIR-V was compiled with), then the reserved range. Host-visible so
        // records are written straight into it; zeroed so unwritten slots are inert.
        const VulkanDeviceCaps& caps = VkCaps();
        ResourceHeapMemory heap;
        heap.ReservedOffset = AlignUp( static_cast<VkDeviceSize>( numDescriptors ) * caps.HeapSlotStride,
            std::max<VkDeviceSize>( caps.HeapDescriptorAlignment, 256 ) );
        heap.Size = heap.ReservedOffset + caps.HeapResourceReserved;
        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = heap.Size;
        bi.usage = VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;   // records are written while lists record
        if ( CheckResult( vmaCreateBufferWithAlignment( m_Allocator, &bi, &ai, std::max<VkDeviceSize>( caps.HeapResourceAlignment, 1 ),
                &heap.Buffer, &heap.Allocation, nullptr ), "vmaCreateBuffer (resource heap)" ) ) {
            return false;
        }
        void* cpu = nullptr;
        if ( CheckResult( vmaMapMemory( m_Allocator, heap.Allocation, &cpu ), "vmaMapMemory (resource heap)" ) ) {
            vmaDestroyBuffer( m_Allocator, heap.Buffer, heap.Allocation );
            return false;
        }
        heap.Cpu = static_cast<uint8_t*>( cpu );
        std::memset( heap.Cpu, 0, static_cast<size_t>( heap.ReservedOffset ) );
        VkBufferDeviceAddressInfo addr = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        addr.buffer = heap.Buffer;
        heap.Address = vkGetBufferDeviceAddress( Vk(), &addr );
        SetObjectName( VK_OBJECT_TYPE_BUFFER, VkUtil::HandleToU64( heap.Buffer ), "ResourceHeap" );
        out = heap;
        return true;
    }

    void DeviceImpl::BindDescriptorHeaps( VkCommandBuffer cmd, const DescriptorHeapImpl* heap ) const {
        VkBindHeapInfoEXT samplers = { VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT };
        samplers.heapRange = { m_SamplerHeapAddress, m_SamplerHeapSize };
        samplers.reservedRangeOffset = 0;
        samplers.reservedRangeSize = VkCaps().HeapSamplerReserved;
        vkCmdBindSamplerHeapEXT( cmd, &samplers );
        if ( !heap || !heap->m_HeapBuffer ) return;
        VkBindHeapInfoEXT resources = { VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT };
        resources.heapRange = { heap->m_HeapAddress, heap->m_HeapSize };
        resources.reservedRangeOffset = heap->m_ReservedOffset;
        resources.reservedRangeSize = VkCaps().HeapResourceReserved;
        vkCmdBindResourceHeapEXT( cmd, &resources );
    }

    // ---- Buffer addresses -----------------------------------------------------------------------

    uint32_t DeviceImpl::RegisterBuffer( ResourceImpl* resource ) {
        std::lock_guard<std::mutex> lock( m_BufferIdMutex );
        uint32_t id = 0;
        if ( !m_FreeBufferIds.empty() ) {
            id = m_FreeBufferIds.back();
            m_FreeBufferIds.pop_back();
        } else {
            if ( m_NextBufferId >= ( kPageCount << kPageBits ) ) {
                Logging::Err( "Vulkan: out of buffer address slots ({}).", kPageCount << kPageBits );
                return 0;
            }
            id = m_NextBufferId++;
        }
        const uint32_t page = id >> kPageBits;
        ResourceImpl** entries = m_BufferPages[page].load( std::memory_order_acquire );
        if ( !entries ) {
            entries = new ResourceImpl*[1u << kPageBits]();
            m_BufferPages[page].store( entries, std::memory_order_release );
        }
        reinterpret_cast<std::atomic<ResourceImpl*>*>( &entries[id & ( ( 1u << kPageBits ) - 1 )] )->store( resource, std::memory_order_release );
        return id;
    }

    void DeviceImpl::ForgetBuffer( uint32_t id ) {
        std::lock_guard<std::mutex> lock( m_BufferIdMutex );
        ResourceImpl** entries = m_BufferPages[id >> kPageBits].load( std::memory_order_acquire );
        if ( entries )
            reinterpret_cast<std::atomic<ResourceImpl*>*>( &entries[id & ( ( 1u << kPageBits ) - 1 )] )->store( nullptr, std::memory_order_release );
    }

    void DeviceImpl::UnregisterBuffer( uint32_t id ) {
        ForgetBuffer( id );
        std::lock_guard<std::mutex> lock( m_BufferIdMutex );
        m_FreeBufferIds.push_back( id );
    }

    ResourceImpl* DeviceImpl::ResolveAddress( D3D12_GPU_VIRTUAL_ADDRESS va, VkDeviceSize& outOffset ) const {
        const uint32_t id = static_cast<uint32_t>( va >> 32 );
        outOffset = static_cast<VkDeviceSize>( va & 0xFFFFFFFFull );
        if ( id == 0 || ( id >> kPageBits ) >= kPageCount ) return nullptr;
        ResourceImpl** entries = m_BufferPages[id >> kPageBits].load( std::memory_order_acquire );
        if ( !entries ) return nullptr;
        return reinterpret_cast<std::atomic<ResourceImpl*>*>( &entries[id & ( ( 1u << kPageBits ) - 1 )] )->load( std::memory_order_acquire );
    }

    // ---- Lifetime -------------------------------------------------------------------------------

    void DeviceImpl::DeferDestroy( std::function<void()> destroy ) {
        std::lock_guard<std::mutex> lock( m_GarbageMutex );
        if ( !m_OpenLists.empty() ) {
            m_HeldGarbage.push_back( std::move( destroy ) );
            return;
        }
        // +1: the next submit may still carry an init barrier for an image released before its first use.
        const uint64_t serial = m_Queue ? m_Queue->SubmittedSerial() + 1 : 0;
        m_Garbage.emplace_back( serial, std::move( destroy ) );
    }

    void DeviceImpl::ListOpened( const void* list ) {
        std::lock_guard<std::mutex> lock( m_GarbageMutex );
        m_OpenLists.try_emplace( list, m_PresentCount );
    }

    void DeviceImpl::ListSubmitted( const void* list ) {
        std::lock_guard<std::mutex> lock( m_GarbageMutex );
        if ( m_OpenLists.erase( list ) ) ReleaseHeldGarbageLocked();
    }

    void DeviceImpl::ReleaseHeldGarbageLocked() {
        if ( !m_OpenLists.empty() || m_HeldGarbage.empty() ) return;
        const uint64_t serial = m_Queue ? m_Queue->SubmittedSerial() + 1 : 0;
        for ( auto& destroy : m_HeldGarbage ) m_Garbage.emplace_back( serial, std::move( destroy ) );
        m_HeldGarbage.clear();
    }

    void DeviceImpl::CollectGarbage() {
        const uint64_t completed = m_Queue->CompletedSerial();
        std::vector<std::function<void()>> due;
        {
            std::lock_guard<std::mutex> lock( m_GarbageMutex );
            while ( !m_Garbage.empty() && m_Garbage.front().first <= completed ) {
                due.push_back( std::move( m_Garbage.front().second ) );
                m_Garbage.pop_front();
            }
        }
        for ( auto& d : due ) d();
    }

    void DeviceImpl::QueueInitialLayout( ResourceImpl* resource, VkImageLayout layout ) {
        if ( layout == VK_IMAGE_LAYOUT_UNDEFINED || !resource->m_Image ) return;
        VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = layout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = resource->m_Image;
        b.subresourceRange = { resource->m_Aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
        std::lock_guard<std::mutex> lock( m_InitMutex );
        m_InitBarriers.push_back( b );
    }

    VkCommandBuffer DeviceImpl::TakeInitCommands( uint64_t serial ) {
        std::lock_guard<std::mutex> lock( m_InitMutex );
        if ( m_InitBarriers.empty() ) return VK_NULL_HANDLE;

        const uint64_t completed = m_Queue->CompletedSerial();
        InitCommands* slot = nullptr;
        for ( InitCommands& c : m_InitCommands ) {
            if ( c.Serial <= completed ) { slot = &c; break; }
        }
        if ( slot ) {
            vkResetCommandPool( Vk(), slot->Pool, 0 );
        } else {
            InitCommands c;
            VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
            pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            pci.queueFamilyIndex = m_Vk.GetGraphicsQueueFamily();
            if ( CheckResult( vkCreateCommandPool( Vk(), &pci, nullptr, &c.Pool ), "vkCreateCommandPool (init)" ) ) return VK_NULL_HANDLE;
            VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            ai.commandPool = c.Pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            if ( CheckResult( vkAllocateCommandBuffers( Vk(), &ai, &c.Cmd ), "vkAllocateCommandBuffers (init)" ) ) {
                vkDestroyCommandPool( Vk(), c.Pool, nullptr );
                return VK_NULL_HANDLE;
            }
            m_InitCommands.push_back( c );
            slot = &m_InitCommands.back();
        }

        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer( slot->Cmd, &bi );
        const uint32_t marker = BeginScopeMarker( slot->Cmd, L"Initial image layouts" );
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.imageMemoryBarrierCount = static_cast<uint32_t>( m_InitBarriers.size() );
        dep.pImageMemoryBarriers = m_InitBarriers.data();
        vkCmdPipelineBarrier2( slot->Cmd, &dep );
        EndScopeMarker( slot->Cmd, marker );
        vkEndCommandBuffer( slot->Cmd );
        m_InitBarriers.clear();
        slot->Serial = serial;
        return slot->Cmd;
    }

    VkBuffer DeviceImpl::CopyScratch( VkDeviceSize size ) {
        std::lock_guard<std::mutex> lock( m_ScratchMutex );
        if ( m_Scratch && m_ScratchSize >= size ) return m_Scratch;
        if ( m_Scratch ) {
            VkBuffer old = m_Scratch;
            VmaAllocation oldAllocation = m_ScratchAllocation;
            DeferDestroy( [this, old, oldAllocation]() { vmaDestroyBuffer( m_Allocator, old, oldAllocation ); } );
            m_Scratch = VK_NULL_HANDLE;
        }
        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = std::max<VkDeviceSize>( size, 4ull * 1024 * 1024 );
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if ( CheckResult( vmaCreateBuffer( m_Allocator, &bi, &ai, &m_Scratch, &m_ScratchAllocation, nullptr ), "vmaCreateBuffer (copy scratch)" ) ) {
            m_Scratch = VK_NULL_HANDLE;
            m_ScratchSize = 0;
            return VK_NULL_HANDLE;
        }
        m_ScratchSize = bi.size;
        return m_Scratch;
    }

    // ---- Resources ------------------------------------------------------------------------------

    HRESULT DeviceImpl::CreateResource( D3D12_HEAP_TYPE heapType, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE*, Rhi::Resource** outResource, uint32_t ) {
        if ( !desc || !outResource ) return E_INVALIDARG;
        m_ResourcesCreated.fetch_add( 1, std::memory_order_relaxed );
        ComPtr<ResourceImpl> r;
        r.Attach( new ResourceImpl( this ) );
        r->m_Desc = *desc;
        r->m_HeapType = heapType;

        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        // Render targets and depth stay resident when device-local memory runs short; textures page out first.
        ai.priority = ( desc->Flags & ( D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL ) ) ? 1.0f : 0.5f;
        switch ( heapType ) {
        case D3D12_HEAP_TYPE_UPLOAD:
        case D3D12_HEAP_TYPE_READBACK:
            // Cached system memory: CPU reads from a write-combined ReBAR placement are PCIe round trips. (Chosen for the
            // CPU replay of indirect arguments, which is gone; UPLOAD alone could take sequential-write memory, unmeasured.)
            ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;   // Map/Unmap never flush
            break;
        case D3D12_HEAP_TYPE_GPU_UPLOAD:
            ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;   // persistently mapped rings are never flushed
            ai.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            break;
        default:                       ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE; break;
        }

        if ( desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ) {
            VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            bi.size = std::max<UINT64>( desc->Width, 4 );
            const bool addressed = m_HeapMode;
            bi.usage = kBufferUsage | ( addressed ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u );
            bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if ( CheckResult( vmaCreateBuffer( m_Allocator, &bi, &ai, &r->m_Buffer, &r->m_Allocation, nullptr ), "vmaCreateBuffer" ) )
                return E_OUTOFMEMORY;
            if ( heapType == D3D12_HEAP_TYPE_GPU_UPLOAD ) {
                VkMemoryPropertyFlags props = 0;
                vmaGetAllocationMemoryProperties( m_Allocator, r->m_Allocation, &props );
                static std::atomic<bool> s_logged{ false };
                if ( !( props & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ) && !s_logged.exchange( true ) )
                    Logging::Wrn( "Vulkan: a GPU_UPLOAD buffer ({} KiB) landed in system memory; the BAR is full.", desc->Width / 1024 );
            }
            if ( addressed ) {
                VkBufferDeviceAddressInfo ai2 = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
                ai2.buffer = r->m_Buffer;
                r->m_DeviceAddress = vkGetBufferDeviceAddress( Vk(), &ai2 );
            }
            r->m_Size = desc->Width;
            r->TrackBytes( m_Allocator, heapType );
            r->m_BufferId = RegisterBuffer( r.Get() );
            r->m_Va = static_cast<D3D12_GPU_VIRTUAL_ADDRESS>( r->m_BufferId ) << 32;
            *outResource = r.Detach();
            return S_OK;
        }

        const bool depthStencil = ( desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL ) != 0;
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.imageType = desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? VK_IMAGE_TYPE_3D
            : desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
        ii.format = ToVkImageFormat( desc->Format, depthStencil );
        if ( ii.format == VK_FORMAT_UNDEFINED ) {
            Logging::Wrn( "Vulkan: no VkFormat for DXGI format {}.", static_cast<int>( desc->Format ) );
            return E_INVALIDARG;
        }
        const bool is3D = ii.imageType == VK_IMAGE_TYPE_3D;
        ii.extent = { static_cast<uint32_t>( desc->Width ), desc->Height, is3D ? desc->DepthOrArraySize : 1u };
        ii.mipLevels = desc->MipLevels ? desc->MipLevels : FullMipCount( desc->Width, desc->Height, is3D ? desc->DepthOrArraySize : 1 );
        ii.arrayLayers = is3D ? 1u : std::max<uint32_t>( 1, desc->DepthOrArraySize );
        ii.samples = SampleCountOf( desc->SampleDesc );
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if ( !( desc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE ) ) ii.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if ( desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET ) ii.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if ( depthStencil ) ii.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if ( desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS ) ii.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if ( ii.imageType == VK_IMAGE_TYPE_2D && ii.arrayLayers >= 6 && ii.arrayLayers % 6 == 0 && ii.extent.width == ii.extent.height )
            ii.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        if ( IsTypeless( desc->Format ) && !depthStencil ) ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if ( ii.usage & VK_IMAGE_USAGE_STORAGE_BIT ) {
            VkFormatProperties3 props3 = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3 };
            VkFormatProperties2 props = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &props3 };
            vkGetPhysicalDeviceFormatProperties2( m_Vk.GetPhysicalDevice(), ii.format, &props );
            if ( !( props.formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT ) )
                ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
            // The SPIR-V declares storage images formatless, so a UAV load needs per-format support on top of the feature.
            static std::array<std::atomic<bool>, 256> s_warned{};
            if ( ( props.formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT )
                && !( props3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT )
                && static_cast<size_t>( ii.format ) < s_warned.size() && !s_warned[ii.format].exchange( true ) )
                Logging::Wrn( "Vulkan: format {} has no format-less storage reads; UAV loads from it are undefined.",
                    static_cast<int>( ii.format ) );
        }
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ViewFormatList formatList;
        formatList.Attach( ii, desc->Format );

        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        ai.flags = 0;
        if ( CheckResult( vmaCreateImage( m_Allocator, &ii, &ai, &r->m_Image, &r->m_Allocation, nullptr ), "vmaCreateImage" ) )
            return E_OUTOFMEMORY;

        r->m_Format = ii.format;
        r->m_Aspect = AspectOf( ii.format );
        r->m_Usage = ii.usage;
        r->m_Extent = ii.extent;
        r->m_Mips = ii.mipLevels;
        r->m_Layers = ii.arrayLayers;
        r->m_Desc.MipLevels = static_cast<UINT16>( ii.mipLevels );
        r->TrackBytes( m_Allocator, heapType );
        const VkImageLayout layout = MapState( initialState, r.Get() ).Layout;
        r->m_Layouts.assign( r->SubresourceCount(), layout );
        QueueInitialLayout( r.Get(), layout );
        *outResource = r.Detach();
        return S_OK;
    }

    HRESULT DeviceImpl::CreateHeap( const D3D12_HEAP_DESC* desc, Rhi::Heap** outHeap ) {
        if ( !desc || !outHeap ) return E_INVALIDARG;
        // Memory types come from a representative render target; every placed image is a colour target. A texture-only
        // heap holds tiles of sparse textures instead.
        const bool tiles = ( desc->Flags & D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES ) && VkCaps().SparseResidency;
        VkImageCreateInfo probe = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        probe.imageType = VK_IMAGE_TYPE_2D;
        probe.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        probe.extent = { 256, 256, 1 };
        probe.mipLevels = 1;
        probe.arrayLayers = 1;
        probe.samples = VK_SAMPLE_COUNT_1_BIT;
        probe.tiling = VK_IMAGE_TILING_OPTIMAL;
        probe.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if ( tiles ) {
            probe.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
            probe.extent = { 1024, 1024, 1 };
            probe.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            probe.flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
        }
        VkDeviceImageMemoryRequirements query = { VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS };
        query.pCreateInfo = &probe;
        VkMemoryRequirements2 req2 = { VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
        vkGetDeviceImageMemoryRequirements( Vk(), &query, &req2 );

        VkMemoryRequirements req = req2.memoryRequirements;
        req.size = desc->SizeInBytes;
        req.alignment = std::max<VkDeviceSize>( req.alignment, desc->Alignment ? desc->Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT );
        // vmaAllocateMemory knows no resource, so VMA's AUTO usages are invalid here: ask for device-local directly.
        VmaAllocationCreateInfo ai = {};
        ai.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        ai.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        ai.priority = tiles ? 0.5f : 1.0f;   // aliased render targets; texture tiles page out like textures
        ComPtr<HeapImpl> heap;
        heap.Attach( new HeapImpl( this ) );
        if ( CheckResult( vmaAllocateMemory( m_Allocator, &req, &ai, &heap->m_Allocation, nullptr ), "vmaAllocateMemory (heap)" ) )
            return E_OUTOFMEMORY;
        heap->m_Size = desc->SizeInBytes;
        g_LiveBytes[4].fetch_add( static_cast<int64_t>( heap->m_Size ), std::memory_order_relaxed );
        *outHeap = heap.Detach();
        return S_OK;
    }

    HRESULT DeviceImpl::CreateReservedResource( const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initialState,
        Rhi::Resource** outResource ) {
        if ( !desc || !outResource ) return E_INVALIDARG;
        if ( !VkCaps().SparseResidency || desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc->DepthOrArraySize > 1 )
            return E_NOTIMPL;
        constexpr VkDeviceSize kTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        ComPtr<ResourceImpl> r;
        r.Attach( new ResourceImpl( this ) );
        r->m_Desc = *desc;
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = ToVkImageFormat( desc->Format, false );
        ii.extent = { static_cast<uint32_t>( desc->Width ), desc->Height, 1 };
        ii.mipLevels = std::max<uint32_t>( 1, desc->MipLevels );
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if ( ii.format == VK_FORMAT_UNDEFINED || IsTypeless( desc->Format ) ) return E_INVALIDARG;
        if ( vkCreateImage( Vk(), &ii, nullptr, &r->m_Image ) != VK_SUCCESS ) return E_OUTOFMEMORY;

        // Only 64 KB blocks map onto the D3D12 tile model (one block = one tile from the pool).
        VkMemoryRequirements req = {};
        vkGetImageMemoryRequirements( Vk(), r->m_Image, &req );
        uint32_t count = 0;
        vkGetImageSparseMemoryRequirements( Vk(), r->m_Image, &count, nullptr );
        std::vector<VkSparseImageMemoryRequirements> sparse( count );
        vkGetImageSparseMemoryRequirements( Vk(), r->m_Image, &count, sparse.data() );
        const VkSparseImageMemoryRequirements* color = nullptr;
        for ( const auto& s : sparse ) if ( s.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT ) color = &s;
        if ( !color || req.alignment != kTile || ( color->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT )
            || ( color->imageMipTailSize % kTile ) ) {
            static std::atomic<bool> s_logged{ false };
            if ( !s_logged.exchange( true ) )
                Logging::Wrn( "Vulkan: sparse image of format {} has no 64 KB blocks (alignment {}, tail {}); tiled textures off for it.",
                    static_cast<int>( ii.format ), req.alignment, color ? color->imageMipTailSize : 0 );
            vkDestroyImage( Vk(), r->m_Image, nullptr );
            r->m_Image = VK_NULL_HANDLE;
            return E_NOTIMPL;
        }
        r->m_Sparse = true;
        r->m_SparseGranularity = color->formatProperties.imageGranularity;
        r->m_MipTailFirstLod = std::min( color->imageMipTailFirstLod, ii.mipLevels );
        r->m_MipTailOffset = color->imageMipTailOffset;
        r->m_MipTailSize = r->m_MipTailFirstLod < ii.mipLevels ? color->imageMipTailSize : 0;
        r->m_Format = ii.format;
        r->m_Aspect = AspectOf( ii.format );
        r->m_Usage = ii.usage;
        r->m_Extent = ii.extent;
        r->m_Mips = ii.mipLevels;
        r->m_Layers = 1;
        const VkImageLayout layout = MapState( initialState, r.Get() ).Layout;
        r->m_Layouts.assign( r->SubresourceCount(), layout );
        QueueInitialLayout( r.Get(), layout );
        *outResource = r.Detach();
        return S_OK;
    }

    void DeviceImpl::GetResourceTiling( Rhi::Resource* resource, UINT* numTiles, D3D12_PACKED_MIP_INFO* packed, D3D12_TILE_SHAPE* shape,
        UINT* numSubresourceTilings, D3D12_SUBRESOURCE_TILING* tilings ) const {
        const ResourceImpl* r = static_cast<const ResourceImpl*>( resource );
        if ( !r || !r->m_Sparse ) {
            Rhi::Device::GetResourceTiling( resource, numTiles, packed, shape, numSubresourceTilings, tilings );
            return;
        }
        constexpr UINT kTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        const VkExtent3D g = r->m_SparseGranularity;
        const UINT tailTiles = static_cast<UINT>( r->m_MipTailSize / kTile );
        UINT total = 0;
        const UINT wanted = numSubresourceTilings ? *numSubresourceTilings : 0;
        for ( uint32_t m = 0; m < r->m_Mips; ++m ) {
            D3D12_SUBRESOURCE_TILING t = {};
            if ( m < r->m_MipTailFirstLod ) {
                const uint32_t w = std::max( 1u, r->m_Extent.width >> m ), h = std::max( 1u, r->m_Extent.height >> m );
                t.WidthInTiles = ( w + g.width - 1 ) / g.width;
                t.HeightInTiles = static_cast<UINT16>( ( h + g.height - 1 ) / g.height );
                t.DepthInTiles = 1;
                t.StartTileIndexInOverallResource = total;
                total += t.WidthInTiles * t.HeightInTiles;
            } else {
                t.StartTileIndexInOverallResource = D3D12_PACKED_TILE;
            }
            if ( tilings && m < wanted ) tilings[m] = t;
        }
        if ( packed ) {
            *packed = {};
            packed->NumStandardMips = static_cast<UINT8>( r->m_MipTailFirstLod );
            packed->NumPackedMips = static_cast<UINT8>( r->m_Mips - r->m_MipTailFirstLod );
            packed->NumTilesForPackedMips = tailTiles;
            packed->StartTileIndexInOverallResource = total;
        }
        if ( shape ) *shape = { g.width, g.height, g.depth };
        if ( numTiles ) *numTiles = total + tailTiles;
        if ( numSubresourceTilings ) *numSubresourceTilings = std::min<UINT>( wanted, r->m_Mips );
    }

    HRESULT DeviceImpl::CreatePlacedRenderTarget( Rhi::Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
        const D3D12_CLEAR_VALUE*, Rhi::Resource** outResource ) {
        HeapImpl* h = static_cast<HeapImpl*>( heap );
        if ( !h || !desc || !outResource ) return E_INVALIDARG;
        m_ResourcesCreated.fetch_add( 1, std::memory_order_relaxed );
        ComPtr<ResourceImpl> r;
        r.Attach( new ResourceImpl( this ) );
        r->m_Desc = *desc;

        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = ToVkImageFormat( desc->Format, false );
        ii.extent = { static_cast<uint32_t>( desc->Width ), desc->Height, 1 };
        ii.mipLevels = std::max<uint32_t>( 1, desc->MipLevels );
        ii.arrayLayers = std::max<uint32_t>( 1, desc->DepthOrArraySize );
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if ( desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS ) ii.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if ( IsTypeless( desc->Format ) ) ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ViewFormatList formatList;
        formatList.Attach( ii, desc->Format );
        if ( CheckResult( vkCreateImage( Vk(), &ii, nullptr, &r->m_Image ), "vkCreateImage (placed)" ) ) return E_OUTOFMEMORY;
        VkMemoryRequirements req = {};
        vkGetImageMemoryRequirements( Vk(), r->m_Image, &req );
        if ( offset + req.size > h->m_Size || ( req.alignment && offset % req.alignment ) ) {
            Logging::Err( "Vulkan: placed image {}x{} ({} bytes, align {}) does not fit the heap at offset {} (heap {} bytes).",
                ii.extent.width, ii.extent.height, req.size, req.alignment, offset, h->m_Size );
            vkDestroyImage( Vk(), r->m_Image, nullptr );
            r->m_Image = VK_NULL_HANDLE;
            return E_INVALIDARG;
        }
        if ( CheckResult( vmaBindImageMemory2( m_Allocator, h->m_Allocation, offset, r->m_Image, nullptr ), "vmaBindImageMemory2" ) ) {
            vkDestroyImage( Vk(), r->m_Image, nullptr );
            r->m_Image = VK_NULL_HANDLE;
            return E_OUTOFMEMORY;
        }
        r->m_Format = ii.format;
        r->m_Aspect = AspectOf( ii.format );
        r->m_Usage = ii.usage;
        r->m_Extent = ii.extent;
        r->m_Mips = ii.mipLevels;
        r->m_Layers = ii.arrayLayers;
        // Contents are undefined until the aliasing barrier activates the image (UNDEFINED -> colour attachment).
        r->m_Layouts.assign( r->SubresourceCount(), VK_IMAGE_LAYOUT_UNDEFINED );
        *outResource = r.Detach();
        return S_OK;
    }

    UINT DeviceImpl::GetSupportedSampleCounts( DXGI_FORMAT format, bool depthStencil ) const {
        VkImageFormatProperties props = {};
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | ( depthStencil ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT );
        if ( vkGetPhysicalDeviceImageFormatProperties( m_Vk.GetPhysicalDevice(), ToVkImageFormat( format, depthStencil ), VK_IMAGE_TYPE_2D,
            VK_IMAGE_TILING_OPTIMAL, usage, 0, &props ) != VK_SUCCESS ) return 1u << 1;
        UINT mask = 1u << 1;
        for ( const UINT count : { 2u, 4u, 8u } ) if ( props.sampleCounts & count ) mask |= 1u << count;   // VkSampleCountFlagBits = the count
        return mask;
    }

    D3D12_RESOURCE_ALLOCATION_INFO DeviceImpl::GetResourceAllocationInfo( const D3D12_RESOURCE_DESC& desc ) const {
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = ToVkImageFormat( desc.Format, ( desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL ) != 0 );
        ii.extent = { static_cast<uint32_t>( desc.Width ), desc.Height, 1 };
        ii.mipLevels = std::max<uint32_t>( 1, desc.MipLevels );
        ii.arrayLayers = std::max<uint32_t>( 1, desc.DepthOrArraySize );
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if ( desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS ) ii.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if ( IsTypeless( desc.Format ) ) ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   // as CreatePlacedRenderTarget
        ViewFormatList formatList;
        formatList.Attach( ii, desc.Format );
        VkDeviceImageMemoryRequirements query = { VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS };
        query.pCreateInfo = &ii;
        VkMemoryRequirements2 req = { VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
        vkGetDeviceImageMemoryRequirements( Vk(), &query, &req );
        D3D12_RESOURCE_ALLOCATION_INFO info = {};
        info.Alignment = std::max<UINT64>( req.memoryRequirements.alignment, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT );
        info.SizeInBytes = AlignUp( req.memoryRequirements.size, info.Alignment );
        return info;
    }

    void DeviceImpl::GetCopyableFootprints( const D3D12_RESOURCE_DESC* desc, UINT firstSubresource, UINT numSubresources, UINT64 baseOffset,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* numRows, UINT64* rowSizes, UINT64* totalBytes ) const {
        // D3D12's own rules (256 B rows, 512 B subresources), so upload code written against D3D12 works unchanged;
        // CopyTextureRegion turns the row pitch back into texels.
        if ( desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ) {
            if ( layouts ) layouts[0] = { baseOffset, { DXGI_FORMAT_UNKNOWN, static_cast<UINT>( desc->Width ), 1, 1,
                static_cast<UINT>( AlignUp( desc->Width, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ) ) } };
            if ( numRows ) numRows[0] = 1;
            if ( rowSizes ) rowSizes[0] = desc->Width;
            if ( totalBytes ) *totalBytes = desc->Width;
            return;
        }
        const FormatInfo fi = GetFormatInfo( desc->Format );
        const bool is3D = desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        const uint32_t mips = desc->MipLevels ? desc->MipLevels : FullMipCount( desc->Width, desc->Height, is3D ? desc->DepthOrArraySize : 1 );
        UINT64 offset = baseOffset;
        UINT64 end = baseOffset;
        for ( UINT i = 0; i < numSubresources; ++i ) {
            const UINT sub = firstSubresource + i;
            const UINT mip = sub % mips;
            const UINT w = std::max<UINT>( 1, static_cast<UINT>( desc->Width >> mip ) );
            const UINT h = std::max<UINT>( 1, desc->Height >> mip );
            const UINT d = is3D ? std::max<UINT>( 1, desc->DepthOrArraySize >> mip ) : 1;
            const UINT bd = std::max<UINT>( 1, fi.BlockDim );
            const UINT rows = ( h + bd - 1 ) / bd;
            const UINT64 rowBytes = static_cast<UINT64>( ( w + bd - 1 ) / bd ) * fi.BlockBytes;
            const UINT64 pitch = AlignUp( rowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT );
            offset = AlignUp( offset, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT );
            if ( layouts ) {
                layouts[i].Offset = offset;
                layouts[i].Footprint = { desc->Format, ( w + bd - 1 ) / bd * bd, rows * bd, d, static_cast<UINT>( pitch ) };
            }
            if ( numRows ) numRows[i] = rows;
            if ( rowSizes ) rowSizes[i] = rowBytes;
            end = offset + pitch * ( static_cast<UINT64>( rows ) * d - 1 ) + rowBytes;
            offset = end;
        }
        if ( totalBytes ) *totalBytes = end - baseOffset;
    }

    // ---- Descriptors ----------------------------------------------------------------------------

    HRESULT DeviceImpl::CreateDescriptorHeap( const D3D12_DESCRIPTOR_HEAP_DESC* desc, Rhi::DescriptorHeap** outHeap ) {
        if ( !desc || !outHeap || desc->NumDescriptors == 0 ) return E_INVALIDARG;
        ComPtr<DescriptorHeapImpl> heap;
        heap.Attach( new DescriptorHeapImpl( this ) );
        heap->m_Desc = *desc;
        heap->m_Records.reset( new Descriptor[desc->NumDescriptors] );

        const bool bindless = desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && ( desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE );
        if ( m_HeapMode && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && ( desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ) ) {
            // The device's one sampler heap holds only embedded (static) samplers; sampler tables are not lowered.
            Logging::Err( "Vulkan: shader-visible sampler heaps are not supported with descriptor heaps (static samplers only)." );
            return E_INVALIDARG;
        }
        if ( bindless && m_HeapMode && m_ResourceHeaps.load() != 0 ) {
            Logging::Err( "Vulkan: a second shader-visible CBV/SRV/UAV heap was requested; descriptor heaps keep exactly one." );
            return E_INVALIDARG;
        }
        if ( bindless && m_HeapMode ) {
            // The device's one resource heap: the memory allocated at Init when it fits, else a new allocation.
            const VulkanDeviceCaps& caps = VkCaps();
            ResourceHeapMemory memory;
            if ( m_SpareResourceHeap.Buffer && desc->NumDescriptors <= VulkanDevice::kBindlessHeapSize ) {
                memory = std::exchange( m_SpareResourceHeap, ResourceHeapMemory{} );
            } else if ( !AllocateResourceHeap( desc->NumDescriptors, memory ) ) {
                return E_OUTOFMEMORY;
            }
            heap->m_HeapBuffer = memory.Buffer;
            heap->m_HeapAllocation = memory.Allocation;
            heap->m_HeapCpu = memory.Cpu;
            heap->m_HeapAddress = memory.Address;
            heap->m_ReservedOffset = memory.ReservedOffset;
            heap->m_HeapSize = memory.Size;
            ++m_ResourceHeaps;
            VkMemoryPropertyFlags memFlags = 0;
            vmaGetAllocationMemoryProperties( m_Allocator, heap->m_HeapAllocation, &memFlags );
            Logging::Inf( "Vulkan: resource heap {} slots x {} B = {} KiB, memory 0x{:X} ({}).", desc->NumDescriptors, caps.HeapSlotStride,
                heap->m_HeapSize / 1024, static_cast<uint32_t>( memFlags ),
                ( memFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ) ? "VRAM" : "system memory" );
        } else if ( bindless ) {
            if ( desc->NumDescriptors > VulkanDevice::kBindlessHeapSize ) {
                Logging::Err( "Vulkan: shader-visible heap of {} exceeds the bindless array ({}).", desc->NumDescriptors,
                    VulkanDevice::kBindlessHeapSize );
                return E_INVALIDARG;
            }
            VkMutableDescriptorTypeListEXT list = { static_cast<uint32_t>( m_MutableTypes.size() ), m_MutableTypes.data() };
            VkMutableDescriptorTypeCreateInfoEXT mutableInfo = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT };
            mutableInfo.mutableDescriptorTypeListCount = 1;
            mutableInfo.pMutableDescriptorTypeLists = &list;
            const bool typed = TypedHeap();
            VkDescriptorPoolSize sizes[SpirvHeapSplit::Count] = {};
            uint32_t sizeCount = 0;
            if ( typed ) {
                // Fixed-size arrays (CreateTypedBindlessLayout): the pool holds the whole layout.
                for ( VkDescriptorType type : m_MutableTypes ) sizes[sizeCount++] = { type, VulkanDevice::kBindlessHeapSize };
            } else {
                sizes[sizeCount++] = { VK_DESCRIPTOR_TYPE_MUTABLE_EXT, desc->NumDescriptors };
            }
            VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
            pci.pNext = typed ? nullptr : &mutableInfo;
            pci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
            pci.maxSets = 1;
            pci.poolSizeCount = sizeCount;
            pci.pPoolSizes = sizes;
            if ( CheckResult( vkCreateDescriptorPool( Vk(), &pci, nullptr, &heap->m_Pool ), "vkCreateDescriptorPool (heap)" ) )
                return E_OUTOFMEMORY;
            const uint32_t count = desc->NumDescriptors;
            VkDescriptorSetVariableDescriptorCountAllocateInfo variable = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO };
            variable.descriptorSetCount = 1;
            variable.pDescriptorCounts = &count;
            VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            ai.pNext = typed ? nullptr : &variable;
            ai.descriptorPool = heap->m_Pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &m_BindlessLayout;
            if ( CheckResult( vkAllocateDescriptorSets( Vk(), &ai, &heap->m_Set ), "vkAllocateDescriptorSets (heap)" ) )
                return E_OUTOFMEMORY;
        }

        std::lock_guard<std::mutex> lock( m_HeapMutex );
        uint32_t id = 0;
        for ( uint32_t i = 0; i < m_Heaps.size(); ++i )
            if ( !m_Heaps[i] ) { id = i + 1; break; }
        if ( !id ) {
            if ( m_Heaps.size() >= kMaxHeaps ) {
                Logging::Err( "Vulkan: more than {} descriptor heaps.", kMaxHeaps );
                return E_OUTOFMEMORY;
            }
            m_Heaps.push_back( nullptr );
            id = static_cast<uint32_t>( m_Heaps.size() );
        }
        m_Heaps[id - 1] = heap.Get();
        heap->m_Id = id;
        *outHeap = heap.Detach();
        return S_OK;
    }

    bool DeviceImpl::ReadGpuDescriptor( D3D12_GPU_DESCRIPTOR_HANDLE handle, Descriptor& out ) const {
        const uint32_t id = static_cast<uint32_t>( handle.ptr >> 32 );
        std::lock_guard<std::mutex> lock( m_HeapMutex );
        DescriptorHeapImpl* heap = ( id && id <= m_Heaps.size() ) ? m_Heaps[id - 1] : nullptr;
        if ( !heap ) return false;
        const uint64_t index = ( handle.ptr & 0xFFFFFFFFull ) / sizeof( Descriptor );
        if ( index >= heap->m_Desc.NumDescriptors ) return false;
        out = heap->m_Records[static_cast<size_t>( index )];
        return true;
    }

    void DeviceImpl::WriteDescriptor( D3D12_CPU_DESCRIPTOR_HANDLE dest, const Descriptor& descriptor ) {
        if ( !dest.ptr ) return;
        std::lock_guard<std::mutex> lock( m_HeapMutex );
        *reinterpret_cast<Descriptor*>( dest.ptr ) = descriptor;

        if ( m_HeapMode ) {
            for ( DescriptorHeapImpl* heap : m_Heaps ) {
                if ( !heap || !heap->m_HeapCpu || !heap->Contains( dest.ptr ) ) continue;
                WriteHeapSlot( heap, heap->IndexOf( dest.ptr ), descriptor );
                m_HeapWrites.fetch_add( 1, std::memory_order_relaxed );
                return;
            }
            return;
        }
        for ( DescriptorHeapImpl* heap : m_Heaps ) {
            if ( !heap || !heap->m_Set || !heap->Contains( dest.ptr ) ) continue;
            VkDescriptorImageInfo image = {};
            VkDescriptorBufferInfo buffer = {};
            VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w.dstSet = heap->m_Set;
            w.dstBinding = 0;   // the mutable array; the typed heap picks the binding of the type below
            w.dstArrayElement = heap->IndexOf( dest.ptr );
            w.descriptorCount = 1;
            switch ( descriptor.Type ) {
            case Descriptor::Kind::SampledImage:
                w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                image = { VK_NULL_HANDLE, descriptor.View, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL };
                w.pImageInfo = &image;
                break;
            case Descriptor::Kind::StorageImage:
                w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                image = { VK_NULL_HANDLE, descriptor.View, VK_IMAGE_LAYOUT_GENERAL };
                w.pImageInfo = &image;
                break;
            case Descriptor::Kind::UniformBuffer:
            case Descriptor::Kind::StorageBuffer: {
                VkDescriptorType type = descriptor.Type == Descriptor::Kind::UniformBuffer
                    ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                // No uniform buffers in the heap: the shaders read heap CBVs as StructuredBuffer<T> (GD_HEAP_CB).
                if ( type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && !VkCaps().HeapUniformBuffers )
                    type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                if ( std::find( m_MutableTypes.begin(), m_MutableTypes.end(), type ) == m_MutableTypes.end() ) return;
                w.descriptorType = type;
                buffer = { descriptor.Buffer, descriptor.Offset, descriptor.Range ? descriptor.Range : VK_WHOLE_SIZE };
                w.pBufferInfo = &buffer;
                break;
            }
            default:
                // A cleared / null slot: robustness2 reads zero from a null view, like a D3D12 null SRV.
                if ( !VkCaps().NullDescriptor ) return;
                w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                image = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL };
                w.pImageInfo = &image;
                break;
            }
            if ( ( w.pImageInfo && !image.imageView && !VkCaps().NullDescriptor )
                || ( w.pBufferInfo && !buffer.buffer ) ) {
                return;
            }
            if ( TypedHeap() ) w.dstBinding = TypedHeapBinding( w.descriptorType );
            vkUpdateDescriptorSets( Vk(), 1, &w, 0, nullptr );
            m_HeapWrites.fetch_add( 1, std::memory_order_relaxed );
            return;
        }
    }

    void DeviceImpl::WriteHeapSlot( DescriptorHeapImpl* heap, uint32_t index, const Descriptor& d ) {
        const uint32_t stride = VkCaps().HeapSlotStride;
        VkHostAddressRangeEXT dst = { heap->m_HeapCpu + static_cast<size_t>( index ) * stride, stride };
        VkResourceDescriptorInfoEXT info = { VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT };
        VkImageViewUsageCreateInfo usage = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO };
        VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        VkImageDescriptorInfoEXT image = { VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT };
        VkDeviceAddressRangeEXT range = {};
        const ResourceImpl* r = d.Resource;
        switch ( d.Type ) {
        case Descriptor::Kind::SampledImage:
        case Descriptor::Kind::StorageImage: {
            if ( !r || !r->m_Image ) break;
            const bool storage = d.Type == Descriptor::Kind::StorageImage;
            // The same view ResourceImpl::GetView creates for the key, described instead of created.
            usage.usage = d.Key.Usage & r->m_Usage;
            view.pNext = usage.usage ? &usage : nullptr;
            view.image = r->m_Image;
            view.viewType = d.Key.Type;
            view.format = d.Key.Format;
            view.components = d.Key.Components();
            view.subresourceRange = { d.Key.Aspect, d.Key.BaseMip, d.Key.MipCount, d.Key.BaseLayer, d.Key.LayerCount };
            image.pView = &view;
            image.layout = storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
            info.type = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            info.data.pImage = &image;
            break;
        }
        case Descriptor::Kind::UniformBuffer:
        case Descriptor::Kind::StorageBuffer: {
            if ( !r || !r->m_DeviceAddress ) break;
            const bool uniform = d.Type == Descriptor::Kind::UniformBuffer;
            const VkDeviceSize rest = r->m_Size > d.Offset ? r->m_Size - d.Offset : 0;
            range.address = r->m_DeviceAddress + d.Offset;
            range.size = std::min<VkDeviceSize>( d.Range ? d.Range : rest, rest );
            if ( uniform ) range.size = std::min<VkDeviceSize>( range.size, 65536 );
            info.type = uniform ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            info.data.pAddressRange = &range;
            break;
        }
        default:
            break;
        }
        if ( !info.data.pImage && !info.data.pAddressRange ) {
            // A cleared slot: a null image descriptor reads zero with robustness2, like a D3D12 null SRV.
            if ( VkCaps().NullDescriptor ) {
                info.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                info.data.pImage = nullptr;
            } else {
                std::memset( dst.address, 0, stride );
                return;
            }
        }
        if ( VkUtil::Failed( vkWriteResourceDescriptorsEXT( Vk(), 1, &info, &dst ), "vkWriteResourceDescriptorsEXT" ) )
            std::memset( dst.address, 0, stride );
    }

    namespace {
        VkImageViewType ViewTypeFor( const ResourceImpl* r ) {
            if ( r->m_Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ) return VK_IMAGE_VIEW_TYPE_3D;
            if ( r->m_Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ) return VK_IMAGE_VIEW_TYPE_1D;
            return r->m_Layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        }

        /** View format: depth images are always viewed through their depth format and aspect. */
        void ViewFormat( const ResourceImpl* r, DXGI_FORMAT requested, ViewKey& key ) {
            if ( IsDepthFormat( r->m_Format ) ) {
                key.Format = r->m_Format;
                key.Aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
                return;
            }
            const VkFormat f = requested == DXGI_FORMAT_UNKNOWN ? r->m_Format : ToVkFormat( requested );
            key.Format = f != VK_FORMAT_UNDEFINED ? f : r->m_Format;
            key.Aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        }
    }

    void DeviceImpl::CreateShaderResourceView( Rhi::Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dest ) {
        ResourceImpl* r = ToImpl( resource );
        Descriptor d;
        if ( !r ) {
            WriteDescriptor( dest, d );
            return;
        }
        d.Resource = r;
        if ( r->IsBuffer() ) {
            d.Type = Descriptor::Kind::StorageBuffer;
            d.Buffer = r->m_Buffer;
            if ( desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER ) {
                const UINT stride = desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride : 4;
                d.Offset = desc->Buffer.FirstElement * stride;
                d.Range = static_cast<VkDeviceSize>( desc->Buffer.NumElements ) * stride;
            } else {
                d.Range = r->m_Size;
            }
            WriteDescriptor( dest, d );
            return;
        }

        ViewKey key;
        key.Usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        key.Type = ViewTypeFor( r );
        key.MipCount = r->m_Mips;
        key.LayerCount = r->m_Layers;
        ViewFormat( r, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, key );
        auto mips = [&]( UINT most, UINT count ) {
            key.BaseMip = std::min<uint32_t>( most, r->m_Mips - 1 );
            key.MipCount = ( count == UINT( -1 ) || count == 0 ) ? r->m_Mips - key.BaseMip : std::min<uint32_t>( count, r->m_Mips - key.BaseMip );
        };
        if ( desc ) {
            switch ( desc->ViewDimension ) {
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                key.Type = VK_IMAGE_VIEW_TYPE_1D; key.LayerCount = 1;
                mips( desc->Texture1D.MostDetailedMip, desc->Texture1D.MipLevels );
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                key.Type = VK_IMAGE_VIEW_TYPE_2D; key.LayerCount = 1;
                mips( desc->Texture2D.MostDetailedMip, desc->Texture2D.MipLevels );
                // A view has no min-LOD clamp here: starting it at the clamp samples the same mips (the LOD is relative
                // to the base level), only GetDimensions sees the smaller size. Tiled textures use this.
                if ( desc->Texture2D.ResourceMinLODClamp >= 1.0f ) {
                    const uint32_t clamp = std::min<uint32_t>( static_cast<uint32_t>( desc->Texture2D.ResourceMinLODClamp ), r->m_Mips - 1 );
                    if ( clamp > key.BaseMip ) {
                        key.MipCount -= std::min( key.MipCount - 1, clamp - key.BaseMip );
                        key.BaseMip = clamp;
                    }
                }
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMS:
                key.Type = VK_IMAGE_VIEW_TYPE_2D; key.LayerCount = 1; key.MipCount = 1;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                key.Type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                key.BaseLayer = desc->Texture2DArray.FirstArraySlice;
                key.LayerCount = std::min<uint32_t>( desc->Texture2DArray.ArraySize, r->m_Layers - key.BaseLayer );
                mips( desc->Texture2DArray.MostDetailedMip, desc->Texture2DArray.MipLevels );
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                key.Type = VK_IMAGE_VIEW_TYPE_CUBE; key.LayerCount = 6;
                mips( desc->TextureCube.MostDetailedMip, desc->TextureCube.MipLevels );
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                key.Type = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
                key.BaseLayer = desc->TextureCubeArray.First2DArrayFace;
                key.LayerCount = desc->TextureCubeArray.NumCubes * 6;
                mips( desc->TextureCubeArray.MostDetailedMip, desc->TextureCubeArray.MipLevels );
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                key.Type = VK_IMAGE_VIEW_TYPE_3D; key.LayerCount = 1;
                mips( desc->Texture3D.MostDetailedMip, desc->Texture3D.MipLevels );
                break;
            default:
                break;
            }
        }
        const DXGI_FORMAT viewFormat = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : r->m_Desc.Format;
        if ( !IsDepthFormat( r->m_Format ) ) key.SetSwizzle( SrvSwizzle( viewFormat, desc ? desc->Shader4ComponentMapping : 0 ) );
        d.Type = Descriptor::Kind::SampledImage;
        d.Key = key;
        d.View = r->GetView( key );
        WriteDescriptor( dest, d );
    }

    void DeviceImpl::CreateUnorderedAccessView( Rhi::Resource* resource, Rhi::Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dest ) {
        ResourceImpl* r = ToImpl( resource );
        Descriptor d;
        if ( !r ) {
            WriteDescriptor( dest, d );
            return;
        }
        d.Resource = r;
        if ( r->IsBuffer() ) {
            d.Type = Descriptor::Kind::StorageBuffer;
            d.Buffer = r->m_Buffer;
            if ( desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER ) {
                const UINT stride = desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride : 4;
                d.Offset = desc->Buffer.FirstElement * stride;
                d.Range = static_cast<VkDeviceSize>( desc->Buffer.NumElements ) * stride;
            } else {
                d.Range = r->m_Size;
            }
            WriteDescriptor( dest, d );
            return;
        }

        ViewKey key;
        key.Usage = VK_IMAGE_USAGE_STORAGE_BIT;
        key.Type = VK_IMAGE_VIEW_TYPE_2D;
        ViewFormat( r, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, key );
        if ( desc ) {
            switch ( desc->ViewDimension ) {
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                key.BaseMip = desc->Texture2D.MipSlice;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                key.Type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                key.BaseMip = desc->Texture2DArray.MipSlice;
                key.BaseLayer = desc->Texture2DArray.FirstArraySlice;
                key.LayerCount = std::min<uint32_t>( desc->Texture2DArray.ArraySize, r->m_Layers - key.BaseLayer );
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D:
                key.Type = VK_IMAGE_VIEW_TYPE_3D;
                key.BaseMip = desc->Texture3D.MipSlice;
                break;
            default:
                break;
            }
        } else if ( r->m_Layers > 1 ) {
            key.Type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            key.LayerCount = r->m_Layers;
        }
        d.Type = Descriptor::Kind::StorageImage;
        d.Key = key;
        d.View = r->GetView( key );
        WriteDescriptor( dest, d );
    }

    void DeviceImpl::CreateRenderTargetView( Rhi::Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dest ) {
        ResourceImpl* r = ToImpl( resource );
        Descriptor d;
        if ( r ) {
            d.Type = Descriptor::Kind::RenderTarget;
            d.Resource = r;
            ViewKey& key = d.Key;
            key.Usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            ViewFormat( r, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, key );
            if ( desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY ) {
                key.Type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                key.BaseMip = desc->Texture2DArray.MipSlice;
                key.BaseLayer = desc->Texture2DArray.FirstArraySlice;
                key.LayerCount = std::min<uint32_t>( desc->Texture2DArray.ArraySize, r->m_Layers - key.BaseLayer );
            } else if ( desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ) {
                key.BaseMip = desc->Texture2D.MipSlice;
            }
        }
        WriteDescriptor( dest, d );
    }

    void DeviceImpl::CreateDepthStencilView( Rhi::Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dest ) {
        ResourceImpl* r = ToImpl( resource );
        Descriptor d;
        if ( r ) {
            d.Type = Descriptor::Kind::DepthStencil;
            d.Resource = r;
            ViewKey& key = d.Key;
            key.Usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            key.Format = r->m_Format;
            key.Aspect = r->m_Aspect;
            if ( desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY ) {
                key.Type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                key.BaseMip = desc->Texture2DArray.MipSlice;
                key.BaseLayer = desc->Texture2DArray.FirstArraySlice;
                key.LayerCount = std::min<uint32_t>( desc->Texture2DArray.ArraySize, r->m_Layers - key.BaseLayer );
            } else if ( desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ) {
                key.BaseMip = desc->Texture2D.MipSlice;
            }
        }
        WriteDescriptor( dest, d );
    }

    void DeviceImpl::CreateConstantBufferView( const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) {
        Descriptor d;
        if ( desc && desc->BufferLocation ) {
            VkDeviceSize offset = 0;
            if ( ResourceImpl* r = ResolveAddress( desc->BufferLocation, offset ) ) {
                d.Type = Descriptor::Kind::UniformBuffer;
                d.Resource = r;
                d.Buffer = r->m_Buffer;
                d.Offset = offset;
                d.Range = desc->SizeInBytes;
            }
        }
        WriteDescriptor( dest, d );
    }
}

namespace VulkanRhi {
    VulkanDevice& NativeDevice( Rhi::Device* device ) { return static_cast<DeviceImpl*>( device )->Base(); }

    template <typename Handle = VkQueryPool>
    static Handle PoolOf( uint64_t v ) {   // 32-bit: non-dispatchable handles are already uint64_t
        if constexpr ( std::is_pointer_v<Handle> ) return reinterpret_cast<Handle>( static_cast<uintptr_t>( v ) );
        else return static_cast<Handle>( v );
    }

    uint64_t CreateTimestampPool( Rhi::Device* device, uint32_t count, double& outTicksPerMs ) {
        DeviceImpl* d = static_cast<DeviceImpl*>( device );
        if ( !d || !d->VkCaps().TimestampQueries || d->VkCaps().TimestampPeriod <= 0.0f || !count ) return 0;
        VkQueryPoolCreateInfo ci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        ci.queryCount = count;
        VkQueryPool pool = VK_NULL_HANDLE;
        if ( d->CheckResult( vkCreateQueryPool( d->Vk(), &ci, nullptr, &pool ), "vkCreateQueryPool (GPU timers)" ) ) return 0;
        vkResetQueryPool( d->Vk(), pool, 0, count );
        outTicksPerMs = 1.0e6 / d->VkCaps().TimestampPeriod;   // period: ns per tick
        return VkUtil::HandleToU64( pool );
    }

    void DestroyTimestampPool( Rhi::Device* device, uint64_t pool ) {
        DeviceImpl* d = static_cast<DeviceImpl*>( device );
        if ( !d || !pool ) return;
        const VkQueryPool p = PoolOf( pool );
        d->DeferDestroy( [d, p]() { vkDestroyQueryPool( d->Vk(), p, nullptr ); } );
    }

    void WriteTimestamp( Rhi::CommandList* list, uint64_t pool, uint32_t query ) {
        VkCommandBuffer cmd = CommandBufferOf( list );
        if ( !cmd || !pool || !IsDirectList( list ) ) return;   // the pool is the graphics queue's
        vkCmdWriteTimestamp2( cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, PoolOf( pool ), query );
    }

    void CopyTimestamps( Rhi::CommandList* list, uint64_t pool, uint32_t first, uint32_t count, Rhi::Resource* dst, uint64_t dstOffset ) {
        ResourceImpl* d = ToImpl( dst );
        if ( !list || !pool || !count || !d || !d->m_Buffer || !IsDirectList( list ) ) return;
        VkCommandBuffer cmd = BeginNativeCompute( list );   // outside any rendering scope
        if ( !cmd ) return;
        const VkQueryPool p = PoolOf( pool );
        // The timestamps before this point (earlier submits are ordered by the queue) are available to the copy.
        VkMemoryBarrier2 before = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        before.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        before.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &before;
        vkCmdPipelineBarrier2( cmd, &dep );
        // { value, availability } pairs; no WAIT: a zone that never ran reads as unavailable instead of stalling.
        vkCmdCopyQueryPoolResults( cmd, p, first, count, d->m_Buffer, dstOffset, 2 * sizeof( uint64_t ),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT );
        vkCmdResetQueryPool( cmd, p, first, count );   // ordered after the copy; the next writes come next frame
        VkMemoryBarrier2 after = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        after.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        after.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        after.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        after.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        dep.pMemoryBarriers = &after;
        vkCmdPipelineBarrier2( cmd, &dep );
    }
    int VkFormatOf( DXGI_FORMAT format ) { return static_cast<int>( ToVkFormat( format ) ); }
    std::mutex& QueueMutex( Rhi::Device* device ) { return static_cast<DeviceImpl*>( device )->Base().GetGraphicsQueueMutex(); }
    void LogHostMemory( Rhi::Device* device, const char* stage ) {
        if ( device ) static_cast<DeviceImpl*>( device )->LogHostMemory( stage );
    }

    bool SampledImageOf( Rhi::Device* device, D3D12_GPU_DESCRIPTOR_HANDLE srv, ComPtr<Rhi::Resource>& outResource, uint64_t& outView,
        int& outLayout ) {
        Descriptor d;
        if ( !device || !static_cast<DeviceImpl*>( device )->ReadGpuDescriptor( srv, d ) ) return false;
        if ( d.Type != Descriptor::Kind::SampledImage || !d.Resource || !d.View ) return false;
        const uint32_t sub = d.Key.BaseMip + d.Key.BaseLayer * d.Resource->m_Mips;
        const bool general = sub < d.Resource->m_Layouts.size() && d.Resource->m_Layouts[sub] == VK_IMAGE_LAYOUT_GENERAL;
        outResource = d.Resource;
        outView = VkUtil::HandleToU64( d.View );
        outLayout = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        return true;
    }
    uint64_t NativeImage( Rhi::Resource* resource, VkImageCreateInfo* outInfo ) {
        const ResourceImpl* r = ToImpl( resource );
        if ( !r || !r->m_Image ) return 0;
        if ( outInfo ) {
            *outInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            outInfo->imageType = r->m_Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
            outInfo->format = r->m_Format;
            outInfo->extent = r->m_Extent;
            outInfo->mipLevels = r->m_Mips;
            outInfo->arrayLayers = r->m_Layers;
            outInfo->samples = SampleCountOf( r->m_Desc.SampleDesc );
            outInfo->tiling = VK_IMAGE_TILING_OPTIMAL;
            outInfo->usage = r->m_Usage;
        }
        return VkUtil::HandleToU64( r->m_Image );
    }

    Microsoft::WRL::ComPtr<Rhi::Device> CreateDevice() {
        ComPtr<DeviceImpl> device;
        device.Attach( new DeviceImpl() );
        if ( !device->Init() ) return nullptr;
        return device;
    }
}
