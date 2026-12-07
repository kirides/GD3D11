#include "../pch.h"
#include "VulkanRhiInternal.h"
#include "../Logger.h"
#include "../D3D12Engine/UploadPeaks.h"

#include <algorithm>

namespace VulkanRhi {

    bool WaitTimeline( DeviceImpl* device, VkSemaphore timeline, uint64_t value, const char* what ) {
        VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline;
        wi.pValues = &value;
        constexpr uint64_t kSliceNs = 4000000000ull;   // dxvk: 5 s
        for ( uint32_t slice = 1; !device->IsDeviceLost(); ++slice ) {
            const VkResult r = vkWaitSemaphores( device->Vk(), &wi, kSliceNs );
            if ( r == VK_SUCCESS ) return true;
            if ( r != VK_TIMEOUT ) {
                device->CheckResult( r, what );
                return false;
            }
            uint64_t reached = 0;
            vkGetSemaphoreCounterValue( device->Vk(), timeline, &reached );
            Logging::Wrn( "Vulkan: {}: the GPU has not reached {} after {} s (at {}).", what, value, slice * 4, reached );
        }
        return false;
    }

    // ---- Fence ----------------------------------------------------------------------------------

    FenceImpl::~FenceImpl() {
        m_Device->Waiter().Remove( this );
        DeviceImpl* device = m_Device;
        VkSemaphore timeline = m_Timeline;
        device->DeferDestroy( [device, timeline]() { vkDestroySemaphore( device->Vk(), timeline, nullptr ); } );
    }

    void FenceImpl::SetName( LPCWSTR ) {}

    void FenceImpl::Poll() const {
        uint64_t reached = 0;
        const VkResult r = vkGetSemaphoreCounterValue( m_Device->Vk(), m_Timeline, &reached );
        if ( r == VK_ERROR_DEVICE_LOST || m_Device->IsDeviceLost() ) {
            // D3D12 reports UINT64_MAX once the device is removed, so every wait falls through.
            m_Device->CheckResult( VK_ERROR_DEVICE_LOST, "vkGetSemaphoreCounterValue" );
            m_Completed = UINT64_MAX;
            m_Pending.clear();
            return;
        }
        while ( !m_Pending.empty() && m_Pending.front().first <= reached ) {
            m_Completed = m_Pending.front().second;
            m_CompletedPoint = m_Pending.front().first;
            m_Pending.pop_front();
        }
    }

    UINT64 FenceImpl::GetCompletedValue() const {
        std::lock_guard<std::mutex> lock( m_Mutex );
        Poll();
        return m_Completed;
    }

    uint64_t FenceImpl::PrepareSignal( UINT64 value, const QueueImpl* queue ) {
        uint64_t point = 0;
        {
            std::lock_guard<std::mutex> lock( m_Mutex );
            point = ++m_NextInternal;
            m_Pending.emplace_back( point, value );
            if ( m_SignalQueue && m_SignalQueue != queue ) m_MultiQueue = true;
            m_SignalQueue = queue;
        }
        m_Device->Waiter().NoteSignalQueued();
        return point;
    }

    bool FenceImpl::OnlySignalledBy( const QueueImpl* queue ) const {
        std::lock_guard<std::mutex> lock( m_Mutex );
        return !m_MultiQueue && ( !m_SignalQueue || m_SignalQueue == queue );
    }

    uint64_t FenceImpl::InternalPointFor( UINT64 value ) const {
        std::lock_guard<std::mutex> lock( m_Mutex );
        Poll();
        if ( m_Completed >= value ) return m_CompletedPoint;
        for ( const auto& p : m_Pending )
            if ( p.second >= value ) return p.first;
        return 0;
    }

    HRESULT FenceImpl::SetEventOnCompletion( UINT64 value, HANDLE event ) {
        if ( GetCompletedValue() >= value ) {
            if ( event ) SetEvent( event );
            return S_OK;
        }
        if ( !event ) {
            // D3D12: a null event blocks until the fence reaches the value.
            while ( GetCompletedValue() < value ) {
                const uint64_t point = InternalPointFor( value );
                if ( !point ) { Sleep( 1 ); continue; }
                if ( !WaitTimeline( m_Device, m_Timeline, point, "fence wait" ) ) break;
            }
            return S_OK;
        }
        m_Device->Waiter().Add( this, value, event );
        return S_OK;
    }

    HRESULT DeviceImpl::CreateFence( UINT64 initialValue, Rhi::Fence** outFence ) {
        ComPtr<FenceImpl> fence;
        fence.Attach( new FenceImpl( this ) );
        VkSemaphoreTypeCreateInfo type = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo ci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        ci.pNext = &type;
        if ( CheckResult( vkCreateSemaphore( Vk(), &ci, nullptr, &fence->m_Timeline ), "vkCreateSemaphore (fence)" ) )
            return E_OUTOFMEMORY;
        fence->m_Completed = initialValue;
        *outFence = fence.Detach();
        return S_OK;
    }

    // ---- Fence waiter ---------------------------------------------------------------------------

    void FenceWaiter::Start( VkDevice device ) {
        m_Device = device;
        m_Quit = false;
        VkSemaphoreTypeCreateInfo type = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo ci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        ci.pNext = &type;
        if ( vkCreateSemaphore( m_Device, &ci, nullptr, &m_Wake ) != VK_SUCCESS ) m_Wake = VK_NULL_HANDLE;
        m_WakeValue = 0;
        m_Thread = std::thread( [this]() { Run(); } );
    }

    void FenceWaiter::Stop() {
        {
            std::lock_guard<std::mutex> lock( m_Mutex );
            if ( !m_Thread.joinable() ) return;
            m_Quit = true;
            WakeLocked();
        }
        m_Cv.notify_all();
        m_Thread.join();
        if ( m_Wake ) vkDestroySemaphore( m_Device, m_Wake, nullptr );
        m_Wake = VK_NULL_HANDLE;
    }

    void FenceWaiter::WakeLocked() {
        if ( !m_Wake || !m_Waiting ) return;
        VkSemaphoreSignalInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO };
        si.semaphore = m_Wake;
        si.value = ++m_WakeValue;
        vkSignalSemaphore( m_Device, &si );
    }

    void FenceWaiter::Add( const FenceImpl* fence, UINT64 value, HANDLE event ) {
        {
            std::lock_guard<std::mutex> lock( m_Mutex );
            m_Entries.push_back( { fence, value, event, QpcNow() } );
            WakeLocked();
        }
        m_Cv.notify_all();
    }

    void FenceWaiter::Remove( const FenceImpl* fence ) {
        std::unique_lock<std::mutex> lock( m_Mutex );
        m_Entries.erase( std::remove_if( m_Entries.begin(), m_Entries.end(), [fence]( const Entry& e ) { return e.Fence == fence; } ),
            m_Entries.end() );
        // The thread may be inside vkWaitSemaphores on this fence's semaphore; interrupt it and let it return.
        WakeLocked();
        m_Cv.wait( lock, [this]() { return !m_Waiting; } );
    }

    void FenceWaiter::NoteSignalQueued() {
        if ( !m_AwaitingSignal.load() ) return;
        std::lock_guard<std::mutex> lock( m_Mutex );
        WakeLocked();
    }

    void FenceWaiter::Run() {
        constexpr uint32_t kMaxWait = 32;
        std::unique_lock<std::mutex> lock( m_Mutex );
        while ( !m_Quit ) {
            if ( m_Entries.empty() ) {
                m_Cv.wait( lock );
                continue;
            }
            for ( size_t i = 0; i < m_Entries.size(); ) {
                if ( m_Entries[i].Fence->GetCompletedValue() >= m_Entries[i].Value ) {
                    // The caller blocks on the event right after registering, so this is its wait.
                    m_Entries[i].Fence->m_Device->AddWait( DeviceImpl::Wait::Fence, QpcNow() - m_Entries[i].Registered );
                    SetEvent( m_Entries[i].Event );
                    m_Entries[i] = m_Entries.back();
                    m_Entries.pop_back();
                } else {
                    ++i;
                }
            }
            if ( m_Entries.empty() ) continue;

            // One wait on every pending point plus the wake semaphore: returns on the first signal, no polling.
            VkSemaphore semaphores[kMaxWait + 1];
            uint64_t values[kMaxWait + 1];
            uint32_t n = 0;
            bool awaiting = false;
            // Raised before the scan, so a signal queued after its fence was scanned still wakes the wait below.
            m_AwaitingSignal.store( true );
            for ( const Entry& e : m_Entries ) {
                const uint64_t point = e.Fence->InternalPointFor( e.Value );
                if ( !point ) { awaiting = true; continue; }
                if ( n < kMaxWait ) { semaphores[n] = e.Fence->m_Timeline; values[n++] = point; }
            }
            if ( !awaiting ) m_AwaitingSignal.store( false );
            const bool canWake = m_Wake != VK_NULL_HANDLE;
            if ( canWake ) { semaphores[n] = m_Wake; values[n++] = m_WakeValue + 1; }
            m_Waiting = true;
            lock.unlock();
            if ( n > 0 ) {
                VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
                wi.flags = VK_SEMAPHORE_WAIT_ANY_BIT;
                wi.semaphoreCount = n;
                wi.pSemaphores = semaphores;
                wi.pValues = values;
                // The wake semaphore makes the timeout a safety net only; without it, stay responsive to new entries.
                vkWaitSemaphores( m_Device, &wi, canWake ? 100000000ull : 2000000ull );
            } else {
                Sleep( 1 );
            }
            lock.lock();
            m_Waiting = false;
            m_Cv.notify_all();
        }
    }

    // ---- Command allocator ----------------------------------------------------------------------

    CommandAllocatorImpl::~CommandAllocatorImpl() {
        DeviceImpl* device = m_Device;
        VkCommandPool pool = m_Pool;
        std::vector<Chunk> chunks = std::move( m_Chunks );
        std::vector<PreprocessChunk> preprocess = std::move( m_Preprocess );
        device->DeferDestroy( [device, pool, chunks = std::move( chunks ), preprocess = std::move( preprocess )]() {
            if ( pool ) vkDestroyCommandPool( device->Vk(), pool, nullptr );
            for ( const Chunk& c : chunks ) {
                vmaUnmapMemory( device->Allocator(), c.Allocation );
                vmaDestroyBuffer( device->Allocator(), c.Buffer, c.Allocation );
            }
            for ( const PreprocessChunk& c : preprocess ) vmaDestroyBuffer( device->Allocator(), c.Buffer, c.Allocation );
        } );
    }

    void CommandAllocatorImpl::SetName( LPCWSTR ) {}

    HRESULT CommandAllocatorImpl::Reset() {
        if ( m_Device->CheckResult( vkResetCommandPool( m_Device->Vk(), m_Pool, 0 ), "vkResetCommandPool" ) ) return E_FAIL;
        m_NextCommandBuffer = 0;
        if ( m_CurrentChunk < m_Chunks.size() )
            UploadPeaks::Note( UploadPeaks::Ring::VkRootConstants, m_CurrentChunk * kChunkSize + m_Chunks[m_CurrentChunk].Offset,
                m_Chunks.size() * kChunkSize );
        for ( Chunk& c : m_Chunks ) c.Offset = 0;
        for ( PreprocessChunk& c : m_Preprocess ) c.Offset = 0;
        m_CurrentChunk = 0;
        return S_OK;
    }

    bool CommandAllocatorImpl::AllocatePreprocess( VkDeviceSize size, VkDeviceSize alignment, VkDeviceAddress& outAddress ) {
        alignment = std::max<VkDeviceSize>( alignment, 4 );
        for ( PreprocessChunk& c : m_Preprocess ) {
            const VkDeviceSize offset = ( c.Offset + alignment - 1 ) / alignment * alignment;
            if ( offset + size > c.Size ) continue;
            c.Offset = offset + size;
            outAddress = c.Address + offset;
            return true;
        }
        if ( m_Preprocess.size() >= kMaxPreprocessChunks ) {
            if ( !m_LoggedPreprocessCap ) {
                m_LoggedPreprocessCap = true;
                Logging::Wrn( "Vulkan: a command allocator hit its {} preprocess chunks; ExecuteIndirect falls back to CPU replay.",
                    kMaxPreprocessChunks );
            }
            return false;
        }
        PreprocessChunk c;
        c.Size = std::max( kPreprocessChunkSize, ( size + alignment - 1 ) / alignment * alignment );
        VkBufferUsageFlags2CreateInfoKHR usage = { VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR };
        usage.usage = VK_BUFFER_USAGE_2_PREPROCESS_BUFFER_BIT_EXT | VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT_KHR;
        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.pNext = &usage;
        bi.size = c.Size;
        bi.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;   // ignored by Vulkan with the flags2 struct; guides VMA
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if ( m_Device->CheckResult( vmaCreateBuffer( m_Device->Allocator(), &bi, &ai, &c.Buffer, &c.Allocation, nullptr ),
            "vmaCreateBuffer (preprocess)" ) ) {
            return false;
        }
        VkBufferDeviceAddressInfo ai2 = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        ai2.buffer = c.Buffer;
        c.Address = vkGetBufferDeviceAddress( m_Device->Vk(), &ai2 );
        c.Offset = size;
        outAddress = c.Address;
        m_Preprocess.push_back( c );
        return true;
    }

    VkCommandBuffer CommandAllocatorImpl::AcquireCommandBuffer() {
        if ( m_NextCommandBuffer < m_CommandBuffers.size() ) return m_CommandBuffers[m_NextCommandBuffer++];
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = m_Pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if ( m_Device->CheckResult( vkAllocateCommandBuffers( m_Device->Vk(), &ai, &cmd ), "vkAllocateCommandBuffers" ) )
            return VK_NULL_HANDLE;
        m_CommandBuffers.push_back( cmd );
        m_NextCommandBuffer = m_CommandBuffers.size();
        return cmd;
    }

    bool CommandAllocatorImpl::AllocateUpload( VkDeviceSize size, VkDeviceSize alignment, VkBuffer& outBuffer, VkDeviceSize& outOffset,
        void*& outCpu, VkDeviceAddress* outAddress ) {
        if ( size > kChunkSize ) return false;
        for ( ;; ) {
            if ( m_CurrentChunk < m_Chunks.size() ) {
                Chunk& c = m_Chunks[m_CurrentChunk];
                const VkDeviceSize offset = ( c.Offset + alignment - 1 ) / alignment * alignment;
                if ( offset + size <= kChunkSize ) {
                    c.Offset = offset + size;
                    outBuffer = c.Buffer;
                    outOffset = offset;
                    outCpu = c.Cpu + offset;
                    if ( outAddress ) *outAddress = c.Address ? c.Address + offset : 0;
                    return true;
                }
                ++m_CurrentChunk;
                continue;
            }
            if ( m_Chunks.size() >= kMaxChunks ) {
                if ( !m_LoggedCap ) {
                    m_LoggedCap = true;
                    Logging::Wrn( "Vulkan: a command allocator hit its {} x {} KiB root-constant cap; draws are dropped.",
                        kMaxChunks, kChunkSize / 1024 );
                }
                return false;
            }
            Chunk c;
            VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            bi.size = kChunkSize;
            bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            if ( m_Device->HeapMode() ) bi.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            VmaAllocationCreateInfo ai = {};
            ai.usage = VMA_MEMORY_USAGE_AUTO;
            ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo info = {};
            if ( m_Device->CheckResult( vmaCreateBuffer( m_Device->Allocator(), &bi, &ai, &c.Buffer, &c.Allocation, &info ), "vmaCreateBuffer (upload ring)" ) )
                return false;
            // The extra map keeps the refcount symmetric with the unmap on destroy; a 32-bit process can fail either.
            void* cpu = nullptr;
            if ( !info.pMappedData || m_Device->CheckResult( vmaMapMemory( m_Device->Allocator(), c.Allocation, &cpu ), "vmaMapMemory (upload ring)" ) ) {
                vmaDestroyBuffer( m_Device->Allocator(), c.Buffer, c.Allocation );
                return false;
            }
            c.Cpu = static_cast<uint8_t*>( cpu );
            if ( m_Device->HeapMode() ) {
                VkBufferDeviceAddressInfo addr = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
                addr.buffer = c.Buffer;
                c.Address = vkGetBufferDeviceAddress( m_Device->Vk(), &addr );
            }
            m_Chunks.push_back( c );
        }
    }

    HRESULT DeviceImpl::CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator** outAllocator ) {
        ComPtr<CommandAllocatorImpl> allocator;
        allocator.Attach( new CommandAllocatorImpl( this ) );
        allocator->m_Type = type;
        VkCommandPoolCreateInfo ci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        ci.queueFamilyIndex = m_Vk.GetGraphicsQueueFamily();   // copies run on the graphics queue for now
        if ( CheckResult( vkCreateCommandPool( Vk(), &ci, nullptr, &allocator->m_Pool ), "vkCreateCommandPool" ) )
            return E_OUTOFMEMORY;
        *outAllocator = allocator.Detach();
        return S_OK;
    }

    // ---- Queue ----------------------------------------------------------------------------------

    QueueImpl::~QueueImpl() {
        if ( m_Device->Vk() ) vkQueueWaitIdle( m_Queue );
        if ( m_TimePool ) vkDestroyQueryPool( m_Device->Vk(), m_TimePool, nullptr );
        if ( m_BoundaryPool ) vkDestroyCommandPool( m_Device->Vk(), m_BoundaryPool, nullptr );
        if ( m_SerialTimeline ) vkDestroySemaphore( m_Device->Vk(), m_SerialTimeline, nullptr );
        if ( m_BindTimeline ) vkDestroySemaphore( m_Device->Vk(), m_BindTimeline, nullptr );
    }

    void QueueImpl::SetName( LPCWSTR ) {}

    bool QueueImpl::Init() {
        VkSemaphoreTypeCreateInfo type = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo ci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        ci.pNext = &type;
        if ( m_Device->CheckResult( vkCreateSemaphore( m_Device->Vk(), &ci, nullptr, &m_SerialTimeline ), "vkCreateSemaphore (queue)" ) )
            return false;
        if ( m_Device->VkCaps().SparseResidency
            && m_Device->CheckResult( vkCreateSemaphore( m_Device->Vk(), &ci, nullptr, &m_BindTimeline ), "vkCreateSemaphore (sparse)" ) )
            return false;

        VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        pci.queueFamilyIndex = m_Device->Base().GetGraphicsQueueFamily();
        if ( m_Device->CheckResult( vkCreateCommandPool( m_Device->Vk(), &pci, nullptr, &m_BoundaryPool ), "vkCreateCommandPool (boundary)" ) )
            return false;
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = m_BoundaryPool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if ( m_Device->CheckResult( vkAllocateCommandBuffers( m_Device->Vk(), &ai, &m_Boundary ), "vkAllocateCommandBuffers (boundary)" ) )
            return false;
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        vkBeginCommandBuffer( m_Boundary, &bi );
        VkMemoryBarrier2 b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2( m_Boundary, &dep );
        if ( m_Device->CheckResult( vkEndCommandBuffer( m_Boundary ), "vkEndCommandBuffer (boundary)" ) ) return false;

        // GPU busy time for the per-frame log; optional.
        if ( m_Device->VkCaps().TimestampQueries ) {
            VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = kTimePairs * 2;
            VkCommandBuffer cmds[kTimePairs * 2] = {};
            ai.commandBufferCount = kTimePairs * 2;
            if ( vkCreateQueryPool( m_Device->Vk(), &qi, nullptr, &m_TimePool ) != VK_SUCCESS
                || vkAllocateCommandBuffers( m_Device->Vk(), &ai, cmds ) != VK_SUCCESS ) {
                if ( m_TimePool ) vkDestroyQueryPool( m_Device->Vk(), m_TimePool, nullptr );
                m_TimePool = VK_NULL_HANDLE;
                return true;
            }
            for ( uint32_t i = 0; i < kTimePairs; ++i ) {
                TimePair& p = m_TimePairs[i];
                p.Begin = cmds[i * 2];
                p.End = cmds[i * 2 + 1];
                vkBeginCommandBuffer( p.Begin, &bi );
                vkCmdResetQueryPool( p.Begin, m_TimePool, i * 2, 2 );
                vkCmdWriteTimestamp2( p.Begin, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, m_TimePool, i * 2 );
                vkEndCommandBuffer( p.Begin );
                vkBeginCommandBuffer( p.End, &bi );
                vkCmdWriteTimestamp2( p.End, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, m_TimePool, i * 2 + 1 );
                vkEndCommandBuffer( p.End );
            }
        }
        return true;
    }

    void QueueImpl::HarvestTimesLocked() {
        struct alignas(8) uint64_2A8_t { uint64_t x, y; };
        const uint64_t completed = CompletedSerial();
        uint64_2A8_t t = {};

        for ( uint32_t i = 0; i < kTimePairs; ++i ) {
            TimePair& p = m_TimePairs[i];
            if ( !p.Pending || p.Serial > completed ) continue;
            if ( vkGetQueryPoolResults( m_Device->Vk(), m_TimePool, i * 2, 2, sizeof( t ), &t.x, sizeof( t.x ), VK_QUERY_RESULT_64_BIT ) == VK_SUCCESS
                && t.y > t.x ) {
                m_GpuTicks += t.y - t.x;
            }
            p.Pending = false;
        }
    }

    uint64_t QueueImpl::TakeGpuTicks() {
        std::lock_guard<std::mutex> lock( m_Mutex );
        if ( !m_TimePool ) return 0;
        HarvestTimesLocked();
        const uint64_t ticks = m_GpuTicks;
        m_GpuTicks = 0;
        return ticks;
    }

    uint64_t QueueImpl::CompletedSerial() const {
        uint64_t value = 0;
        const VkResult r = vkGetSemaphoreCounterValue( m_Device->Vk(), m_SerialTimeline, &value );
        if ( r != VK_SUCCESS ) {
            m_Device->CheckResult( r, "vkGetSemaphoreCounterValue (queue serial)" );
            return UINT64_MAX;
        }
        return value;
    }

    bool QueueImpl::WaitSerial( uint64_t value ) const {
        return WaitTimeline( m_Device, m_SerialTimeline, value, "queue serial wait" );
    }

    VkResult QueueImpl::Submit( const VkCommandBuffer* cmds, uint32_t cmdCount, const VkSemaphoreSubmitInfo* waits, uint32_t waitCount,
        const VkSemaphoreSubmitInfo* signals, uint32_t signalCount, FenceImpl* fence, UINT64 fenceValue ) {
        const int64_t start = QpcNow();
        constexpr uint32_t kMaxCmds = 32, kMaxWaits = 16, kMaxSignals = 8;
        VkCommandBufferSubmitInfo cbs[kMaxCmds + 4];
        VkSemaphoreSubmitInfo w[kMaxWaits + kMaxPendingWaits];
        VkSemaphoreSubmitInfo s[kMaxSignals + 2];
        uint32_t nc = 0, nw = 0, ns = 0;

        std::lock_guard<std::mutex> lock( m_Mutex );
        const uint64_t serial = m_Serial.load() + 1;
        if ( cmdCount && m_Boundary )
            cbs[nc++] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, m_Boundary, 0 };
        if ( VkCommandBuffer init = m_Device->TakeInitCommands( serial ) )
            cbs[nc++] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, init, 0 };
        TimePair* timed = nullptr;
        if ( cmdCount && m_TimePool ) {
            TimePair& p = m_TimePairs[serial % kTimePairs];
            if ( p.Pending ) HarvestTimesLocked();
            if ( !p.Pending ) {
                timed = &p;
                cbs[nc++] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, p.Begin, 0 };
            }
        }
        for ( uint32_t i = 0; i < cmdCount && i < kMaxCmds; ++i )
            cbs[nc++] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmds[i], 0 };
        if ( timed ) cbs[nc++] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, timed->End, 0 };
        for ( uint32_t i = 0; i < m_PendingWaitCount; ++i ) w[nw++] = m_PendingWaits[i];
        m_PendingWaitCount = 0;
        for ( uint32_t i = 0; i < waitCount && i < kMaxWaits; ++i ) w[nw++] = waits[i];
        for ( uint32_t i = 0; i < signalCount && i < kMaxSignals; ++i ) s[ns++] = signals[i];
        if ( fence ) {
            s[ns++] = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, fence->m_Timeline, fence->PrepareSignal( fenceValue, this ),
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };
        }
        s[ns++] = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, m_SerialTimeline, serial, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 };

        VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
        si.waitSemaphoreInfoCount = nw;
        si.pWaitSemaphoreInfos = w;
        si.commandBufferInfoCount = nc;
        si.pCommandBufferInfos = cbs;
        si.signalSemaphoreInfoCount = ns;
        si.pSignalSemaphoreInfos = s;
        const VkResult r = vkQueueSubmit2( m_Queue, 1, &si, VK_NULL_HANDLE );
        ++m_SubmitCount;
        if ( r == VK_SUCCESS ) {
            m_Serial.store( serial );
            if ( timed ) {
                timed->Serial = serial;
                timed->Pending = true;
            }
        } else {
            m_Device->CheckResult( r, "vkQueueSubmit2" );
        }
        m_Device->AddWait( DeviceImpl::Wait::Submit, QpcNow() - start );
        return r;
    }

    void QueueImpl::UpdateTileMappings( Rhi::Resource* resource, UINT numRegions, const D3D12_TILED_RESOURCE_COORDINATE* coords,
        const D3D12_TILE_REGION_SIZE* sizes, Rhi::Heap* heap, UINT numRanges, const D3D12_TILE_RANGE_FLAGS* rangeFlags,
        const UINT* heapStartOffsets, const UINT* rangeTileCounts ) {
        ResourceImpl* r = static_cast<ResourceImpl*>( resource );
        if ( !r || !r->m_Sparse || !m_BindTimeline || !numRegions ) return;
        constexpr VkDeviceSize kTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize memoryBase = 0;
        if ( heap ) {
            VmaAllocationInfo info = {};
            vmaGetAllocationInfo( m_Device->Allocator(), static_cast<HeapImpl*>( heap )->m_Allocation, &info );
            memory = info.deviceMemory;
            memoryBase = info.offset;
        }

        // The heap tile of the n-th region tile, walking the ranges in order like D3D12 does.
        UINT range = 0, inRange = 0;
        auto nextTile = [&]( VkDeviceMemory& mem, VkDeviceSize& offset ) {
            while ( range < numRanges && rangeTileCounts[range] == inRange ) { ++range; inRange = 0; }
            const D3D12_TILE_RANGE_FLAGS flag = rangeFlags && range < numRanges ? rangeFlags[range] : D3D12_TILE_RANGE_FLAG_NONE;
            const UINT start = heapStartOffsets && range < numRanges ? heapStartOffsets[range] : 0;
            mem = ( flag & D3D12_TILE_RANGE_FLAG_NULL ) || !memory ? VK_NULL_HANDLE : memory;
            offset = mem ? memoryBase + kTile * ( start + ( ( flag & D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE ) ? 0 : inRange ) ) : 0;
            if ( range < numRanges ) ++inRange;
        };

        std::vector<VkSparseImageMemoryBind> imageBinds;
        std::vector<VkSparseMemoryBind> tailBinds;
        const VkExtent3D g = r->m_SparseGranularity;
        for ( UINT i = 0; i < numRegions; ++i ) {
            const D3D12_TILED_RESOURCE_COORDINATE c = coords[i];
            const UINT n = sizes ? ( sizes[i].UseBox ? sizes[i].Width * sizes[i].Height * sizes[i].Depth : sizes[i].NumTiles ) : 1;
            const uint32_t mip = c.Subresource % r->m_Mips;
            if ( mip >= r->m_MipTailFirstLod ) {   // the mip tail: tile X of its opaque range
                for ( UINT t = 0; t < n; ++t ) {
                    VkSparseMemoryBind b = {};
                    b.resourceOffset = r->m_MipTailOffset + kTile * ( c.X + t );
                    if ( b.resourceOffset >= r->m_MipTailOffset + r->m_MipTailSize ) { VkDeviceMemory m; VkDeviceSize o; nextTile( m, o ); continue; }
                    b.size = std::min<VkDeviceSize>( kTile, r->m_MipTailOffset + r->m_MipTailSize - b.resourceOffset );
                    nextTile( b.memory, b.memoryOffset );
                    tailBinds.push_back( b );
                }
                continue;
            }
            const uint32_t w = std::max( 1u, r->m_Extent.width >> mip ), h = std::max( 1u, r->m_Extent.height >> mip );
            const uint32_t tilesX = ( w + g.width - 1 ) / g.width, tilesY = ( h + g.height - 1 ) / g.height;
            for ( UINT t = 0; t < n; ++t ) {
                uint32_t x, y;
                if ( sizes && sizes[i].UseBox ) {
                    x = c.X + t % sizes[i].Width;
                    y = c.Y + ( t / sizes[i].Width ) % sizes[i].Height;
                } else {   // linear through the mip's tiles, row by row
                    const uint32_t linear = c.Y * tilesX + c.X + t;
                    x = linear % tilesX;
                    y = linear / tilesX;
                }
                VkSparseImageMemoryBind b = {};
                b.subresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, 0 };
                b.offset = { static_cast<int32_t>( x * g.width ), static_cast<int32_t>( y * g.height ), 0 };
                b.extent = { std::min( g.width, w - x * g.width ), std::min( g.height, h - y * g.height ), 1 };
                nextTile( b.memory, b.memoryOffset );
                if ( y < tilesY ) imageBinds.push_back( b );
            }
        }

        VkSparseImageMemoryBindInfo imageInfo = { r->m_Image, static_cast<uint32_t>( imageBinds.size() ), imageBinds.data() };
        VkSparseImageOpaqueMemoryBindInfo tailInfo = { r->m_Image, static_cast<uint32_t>( tailBinds.size() ), tailBinds.data() };
        std::lock_guard<std::mutex> lock( m_Mutex );
        const uint64_t value = ++m_BindValue;
        VkTimelineSemaphoreSubmitInfo timeline = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
        timeline.signalSemaphoreValueCount = 1;
        timeline.pSignalSemaphoreValues = &value;
        VkBindSparseInfo bind = { VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, &timeline };
        bind.imageBindCount = imageBinds.empty() ? 0u : 1u;
        bind.pImageBinds = &imageInfo;
        bind.imageOpaqueBindCount = tailBinds.empty() ? 0u : 1u;
        bind.pImageOpaqueBinds = &tailInfo;
        bind.signalSemaphoreCount = 1;
        bind.pSignalSemaphores = &m_BindTimeline;
        if ( m_Device->CheckResult( vkQueueBindSparse( m_Queue, 1, &bind, VK_NULL_HANDLE ), "vkQueueBindSparse" ) ) return;
        // One pending wait on the bind timeline covers every bind so far.
        for ( uint32_t i = 0; i < m_PendingWaitCount; ++i ) {
            if ( m_PendingWaits[i].semaphore == m_BindTimeline ) {
                m_PendingWaits[i].value = value;
                return;
            }
        }
        VkSemaphoreSubmitInfo wait = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
        wait.semaphore = m_BindTimeline;
        wait.value = value;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        if ( m_PendingWaitCount < kMaxPendingWaits ) m_PendingWaits[m_PendingWaitCount++] = wait;
        else Logging::Wrn( "Vulkan: more than {} queued waits; dropping the sparse-bind wait.", kMaxPendingWaits );
    }

    void QueueImpl::AddPendingWait( const VkSemaphoreSubmitInfo& wait ) {
        std::lock_guard<std::mutex> lock( m_Mutex );
        if ( m_PendingWaitCount < kMaxPendingWaits ) m_PendingWaits[m_PendingWaitCount++] = wait;
        else Logging::Wrn( "Vulkan: more than {} queued waits; dropping one.", kMaxPendingWaits );
    }

    void QueueImpl::ExecuteCommandLists( UINT count, Rhi::CommandList* const* lists ) {
        ExecuteCommandListsAndSignal( count, lists, nullptr, 0 );
    }

    HRESULT QueueImpl::ExecuteCommandListsAndSignal( UINT count, Rhi::CommandList* const* lists, Rhi::Fence* fence, UINT64 value ) {
        constexpr UINT kMax = 32;
        VkCommandBuffer cmds[kMax];
        uint32_t n = 0;
        for ( UINT i = 0; i < count && n < kMax; ++i )
            if ( VkCommandBuffer cmd = CommandBufferOf( lists[i] ) ) cmds[n++] = cmd;
        const VkResult r = Submit( cmds, n, nullptr, 0, nullptr, 0, static_cast<FenceImpl*>( fence ), value );
        for ( UINT i = 0; i < count; ++i ) m_Device->ListSubmitted( lists[i] );
        m_Device->CollectGarbage();
        return r == VK_SUCCESS ? S_OK : DXGI_ERROR_DEVICE_REMOVED;
    }

    HRESULT QueueImpl::Signal( Rhi::Fence* fence, UINT64 value ) {
        if ( !fence ) return E_INVALIDARG;
        return Submit( nullptr, 0, nullptr, 0, nullptr, 0, static_cast<FenceImpl*>( fence ), value ) == VK_SUCCESS
            ? S_OK : DXGI_ERROR_DEVICE_REMOVED;
    }

    HRESULT QueueImpl::Wait( Rhi::Fence* fence, UINT64 value ) {
        FenceImpl* f = static_cast<FenceImpl*>( fence );
        if ( !f ) return E_INVALIDARG;
        // Our own signals need no semaphore wait: the boundary barrier heading every submit orders later work
        // after them, while a timeline wait can hold the submit back in the OS scheduler.
        if ( f->OnlySignalledBy( this ) ) return S_OK;
        const uint64_t point = f->InternalPointFor( value );
        if ( !point ) return S_OK;   // never signalled: a GPU wait on it would deadlock this queue
        AddPendingWait( { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, f->m_Timeline, point, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0 } );
        return S_OK;
    }
}
