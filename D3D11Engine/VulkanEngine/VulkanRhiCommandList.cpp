#include "../pch.h"
#include "VulkanRhi.h"
#include "VulkanRhiInternal.h"
#include "../Logger.h"
#include "../RHI/GpuDebug.h"

#include <algorithm>
#include <cstring>

namespace VulkanRhi {

    namespace {
        constexpr uint32_t kMaxParams = 32;
        constexpr uint32_t kMaxConstDwords = 256;
        constexpr uint32_t kMaxVertexBuffers = 16;
        constexpr uint32_t kMaxRenderTargets = 8;
        constexpr uint32_t kMaxBatch = 64;
        constexpr VkAccessFlags2 kWriteAccess = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
            | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
            | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT;

        VkPrimitiveTopology TopologyOf( D3D12_PRIMITIVE_TOPOLOGY t ) {
            switch ( t ) {
            case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:         return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
            case D3D_PRIMITIVE_TOPOLOGY_LINELIST:          return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
            case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:         return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
            case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:     return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
            case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:      return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
            case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:     return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
            case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
            case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
            case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST: return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
            default:                                       return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            }
        }

        VkExtent2D MipExtent( const ResourceImpl* r, uint32_t mip ) {
            return { std::max( 1u, r->m_Extent.width >> mip ), std::max( 1u, r->m_Extent.height >> mip ) };
        }

        /** Layout a pushed SRV reads the image in: its tracked one when that's sampleable. */
        VkImageLayout SampledLayout( const Descriptor& d ) {
            const ResourceImpl* r = d.Resource;
            const uint32_t sub = d.Key.BaseMip + d.Key.BaseLayer * ( r ? r->m_Mips : 1 );
            const VkImageLayout l = r && sub < r->m_Layouts.size() ? r->m_Layouts[sub] : VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
            return l == VK_IMAGE_LAYOUT_GENERAL ? l : VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        }

        /** The attachment's current layout (a read-only DSV sits in READ_ONLY_OPTIMAL); `fallback` if untracked. */
        VkImageLayout AttachmentLayout( const Descriptor& d, VkImageLayout fallback ) {
            const ResourceImpl* r = d.Resource;
            const uint32_t sub = d.Key.BaseMip + d.Key.BaseLayer * r->m_Mips;
            const VkImageLayout l = sub < r->m_Layouts.size() ? r->m_Layouts[sub] : fallback;
            return l == VK_IMAGE_LAYOUT_UNDEFINED || l == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ? fallback : l;
        }

        bool IsReadOnlyLayout( VkImageLayout l ) {
            return l == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                || l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
        }

        void SubresourceOf( const ResourceImpl* r, UINT sub, uint32_t& mip, uint32_t& layer ) {
            const uint32_t s = sub % std::max( 1u, r->SubresourceCount() );   // depth/stencil planes share a layout
            mip = s % r->m_Mips;
            layer = s / r->m_Mips;
        }
    }

    /** Records D3D12-style commands into a VkCommandBuffer. See VULKAN_IMPLEMENTATION_PLAN.md 5.5 for the implicit
        rendering scopes: targets are only recorded, the first draw opens vkCmdBeginRendering, and anything that can't
        live inside a render pass (barriers, copies, dispatches, a target change) closes it. */
    class CommandListImpl final : public Rhi::CommandList {
    public:
        CommandListImpl( DeviceImpl* device, D3D12_COMMAND_LIST_TYPE type ) : m_Device( device ), m_Type( type ) {}
        ~CommandListImpl() override { m_Device->ListSubmitted( static_cast<Rhi::CommandList*>( this ) ); }

        HRESULT Close() override;
        HRESULT Reset( Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState ) override;
        /** Reset without holding garbage for the list: CreateCommandList's open list is often closed unused. */
        HRESULT Begin( Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState );
        void SetName( LPCWSTR name ) override { m_Name = m_Device->InternName( name ); }

        void SetPipelineState( Rhi::PipelineState* pso ) override;
        void SetGraphicsRootSignature( Rhi::RootSignature* rs ) override { SetRootSignature( m_Gfx, rs ); }
        void SetComputeRootSignature( Rhi::RootSignature* rs ) override { SetRootSignature( m_Compute, rs ); }
        void SetDescriptorHeaps( UINT numHeaps, Rhi::DescriptorHeap* const* heaps ) override;
        void IASetPrimitiveTopology( D3D12_PRIMITIVE_TOPOLOGY topology ) override { m_Topology = topology; m_TopologyDirty = true; }
        void RSSetViewports( UINT num, const D3D12_VIEWPORT* viewports ) override;
        void RSSetScissorRects( UINT num, const D3D12_RECT* rects ) override;
        void OMSetRenderTargets( UINT numRTs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv ) override;
        void IASetIndexBuffer( const D3D12_INDEX_BUFFER_VIEW* view ) override;
        void IASetVertexBuffers( UINT startSlot, UINT numViews, const D3D12_VERTEX_BUFFER_VIEW* views ) override;

        void SetGraphicsRoot32BitConstants( UINT param, UINT num, const void* data, UINT destOffset ) override { SetConstants( m_Gfx, param, num, data, destOffset ); }
        void SetComputeRoot32BitConstants( UINT param, UINT num, const void* data, UINT destOffset ) override { SetConstants( m_Compute, param, num, data, destOffset ); }
        void SetGraphicsRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE h ) override { SetTable( m_Gfx, param, h ); }
        void SetComputeRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE h ) override { SetTable( m_Compute, param, h ); }
        void SetGraphicsRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { SetRootVa( m_Gfx, param, a ); }
        void SetComputeRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { SetRootVa( m_Compute, param, a ); }
        void SetGraphicsRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { SetRootVa( m_Gfx, param, a ); }
        void SetComputeRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { SetRootVa( m_Compute, param, a ); }
        void SetComputeRootUnorderedAccessView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { SetRootVa( m_Compute, param, a ); }

        void TransitionBarriers( const Rhi::ResourceTransition* transitions, UINT count ) override;
        void UAVBarriers( Rhi::Resource* const* resources, UINT count, D3D12_BARRIER_SYNC syncHint ) override;
        void AliasingBarrier( Rhi::Resource* before, D3D12_RESOURCE_STATES beforeState, Rhi::Resource* after ) override;

        void DrawInstanced( UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance ) override;
        void DrawIndexedInstanced( UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance ) override;
        void Dispatch( UINT x, UINT y, UINT z ) override;
        void ExecuteIndirect( Rhi::CommandSignature* sig, UINT maxCount, Rhi::Resource* args, UINT64 argOffset,
            Rhi::Resource* count, UINT64 countOffset ) override;

        void ClearRenderTargetView( D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4], UINT numRects, const D3D12_RECT* rects ) override;
        void ClearDepthStencilView( D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
            UINT numRects, const D3D12_RECT* rects ) override;
        void DiscardResource( Rhi::Resource* ) override {}
        void CopyResource( Rhi::Resource* dst, Rhi::Resource* src ) override { CopyResourceImpl( dst, src ); DecayPromoted(); }
        void CopyBufferRegion( Rhi::Resource* dst, UINT64 dstOffset, Rhi::Resource* src, UINT64 srcOffset, UINT64 bytes ) override;
        void CopyTextureRegion( const Rhi::TextureCopyLocation* dst, UINT dstX, UINT dstY, UINT dstZ,
            const Rhi::TextureCopyLocation* src, const D3D12_BOX* srcBox ) override {
            CopyTextureRegionImpl( dst, dstX, dstY, dstZ, src, srcBox );
            DecayPromoted();
        }

        void BeginEvent( const wchar_t* wide, UINT wideLength, const char* narrow ) override;
        void EndEvent() override;

        VkCommandBuffer BeginNative();
        void EndNative();
        VkCommandBuffer BeginNativeCompute() { EndRenderingScope(); return m_Cmd; }
        void SetLayout( ResourceImpl* r, VkImageLayout layout );

        VkCommandBuffer m_Cmd = VK_NULL_HANDLE;
        D3D12_COMMAND_LIST_TYPE Type() const { return m_Type; }

    private:
        struct BindState {
            RootSignatureImpl* RootSig = nullptr;
            PipelineStateImpl* Pso = nullptr;
            bool PsoDirty = true;
            bool HeapDirty = true;
            uint32_t DirtyParams = ~0u;   // root parameters to re-push; push descriptors update incrementally
            bool SetPushed = false;       // set 0 pushed since the root signature was set (it holds the static samplers)
            uint32_t Consts[kMaxConstDwords] = {};
            bool ConstDirty[kMaxParams] = {};
            VkBuffer ConstBuffer[kMaxParams] = {};
            VkDeviceSize ConstOffset[kMaxParams] = {};
            uint32_t ConstBound = 0;      // params whose uniform binding holds ConstBuffer/ConstOffset under this root signature
            D3D12_GPU_VIRTUAL_ADDRESS RootVa[kMaxParams] = {};
            D3D12_GPU_DESCRIPTOR_HANDLE Tables[kMaxParams] = {};
            // Descriptor heaps: the bind point's push data (RootSignatureImpl::m_PushDataBytes) and the uniform copies' addresses.
            VkDeviceAddress ConstAddress[kMaxParams] = {};
            alignas( 8 ) uint8_t PushData[kMaxHeapPushData] = {};
        };

        struct BarrierBatch {
            VkImageMemoryBarrier2 Images[kMaxBatch];
            uint32_t ImageCount = 0;
            VkMemoryBarrier2 Global = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
            bool HasGlobal = false;
        };

        void ResetState();
        void SetRootSignature( BindState& b, Rhi::RootSignature* rs );
        void SetConstants( BindState& b, UINT param, UINT num, const void* data, UINT destOffset );
        void SetTable( BindState& b, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE h );
        void SetRootVa( BindState& b, UINT param, D3D12_GPU_VIRTUAL_ADDRESS a );
        bool FlushBindings( BindState& b, VkPipelineBindPoint point );
        /** Sets the pipeline's dynamic graphics state, skipping what the command buffer already has. */
        void ApplyDynamicState( const PipelineStateImpl& pso );
        bool PrepareDraw();
        void ReplayIndirect( const CommandSignatureImpl& s, UINT maxCount, ResourceImpl* args, UINT64 argOffset,
            ResourceImpl* count, UINT64 countOffset );
        /** vkCmdExecuteGeneratedCommandsEXT for a signature with a generated layout; false to fall back to replay. */
        bool ExecuteGenerated( const CommandSignatureImpl& s, UINT maxCount, ResourceImpl* args, UINT64 argOffset,
            ResourceImpl* count, UINT64 countOffset );

        void BeginRenderingScope( const Descriptor* colors, uint32_t colorCount, const Descriptor* depth,
            const VkAttachmentLoadOp* colorLoad, const VkClearValue* colorClear, VkAttachmentLoadOp depthLoad,
            VkAttachmentLoadOp stencilLoad, const VkClearValue* depthClear );
        void EndRenderingScope();

        void AddImageTransition( BarrierBatch& batch, ResourceImpl* r, const Rhi::ResourceTransition& t, const StateSync& before,
            const StateSync& after );
        /** Logs a transition whose Before doesn't match the tracked layout (renderer state bookkeeping drifted). */
        void ReportStaleBefore( const ResourceImpl* r, const Rhi::ResourceTransition& t, VkImageLayout tracked, VkImageLayout claimed ) const;
        void FlushBarriers( BarrierBatch& batch );
        /** Implicit D3D12 promotion: puts the touched subresources into `layout` for a copy if they aren't already. */
        void EnsureLayout( ResourceImpl* r, uint32_t mip, uint32_t mipCount, uint32_t layer, uint32_t layerCount, VkImageLayout layout,
            VkPipelineStageFlags2 stage, VkAccessFlags2 access );
        /** D3D12's implicit decay: subresources a copy promoted return to where they rested. */
        void DecayPromoted();
        /** Copy-queue lists: everything they touched decays to COMMON when they finish, like on D3D12. */
        void TouchedOnCopyList( ResourceImpl* r );
        void DecayCopyListImages();
        void CopyResourceImpl( Rhi::Resource* dst, Rhi::Resource* src );
        void CopyTextureRegionImpl( const Rhi::TextureCopyLocation* dst, UINT dstX, UINT dstY, UINT dstZ,
            const Rhi::TextureCopyLocation* src, const D3D12_BOX* srcBox );
        /** Depth <-> colour copy (no vkCmdCopyImage between them in core 1.3): image -> scratch buffer -> image. */
        void CopyViaBuffer( ResourceImpl* s, uint32_t sMip, uint32_t sLayer, VkOffset3D sOffset,
            ResourceImpl* d, uint32_t dMip, uint32_t dLayer, VkOffset3D dOffset, VkExtent3D extent );

        DeviceImpl* m_Device;
        D3D12_COMMAND_LIST_TYPE m_Type;
        ComPtr<CommandAllocatorImpl> m_Allocator;

        BindState m_Gfx;
        BindState m_Compute;
        DescriptorHeapImpl* m_Heap = nullptr;
        // Descriptor heaps: bound once per list (and after raw recording); push data is shared by both bind points,
        // so a bind point that did not push last re-pushes its whole range.
        bool m_HeapsBound = false;
        DescriptorHeapImpl* m_BoundHeap = nullptr;
        int m_PushOwner = -1;   // 0 graphics, 1 compute, -1 nobody (undefined)
        bool FlushHeapBindings( BindState& b, VkPipelineBindPoint point );

        D3D12_PRIMITIVE_TOPOLOGY m_Topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        bool m_TopologyDirty = true;
        VkViewport m_Viewport = {};
        VkRect2D m_Scissor = {};
        bool m_ViewportDirty = true;
        bool m_ScissorDirty = true;
        bool m_StaticDynamicsSet = false;
        PipelineStateImpl::Dynamic m_Dyn;   // what ApplyDynamicState last set; m_DynValid / m_DynBlendValid say how much
        bool m_DynValid = false;
        uint32_t m_DynBlendValid = 0;

        D3D12_VERTEX_BUFFER_VIEW m_Vbs[kMaxVertexBuffers] = {};
        uint32_t m_VbDirtyMask = 0;
        D3D12_INDEX_BUFFER_VIEW m_Ib = {};
        bool m_IbDirty = false;

        Descriptor m_Rtvs[kMaxRenderTargets];
        uint32_t m_RtvCount = 0;
        Descriptor m_Dsv;
        bool m_HasDsv = false;
        bool m_TargetsDirty = true;
        bool m_InRendering = false;
        uint32_t m_ScopeColorCount = 0;
        bool m_ScopeHasDepth = false;
        VkRect2D m_RenderArea = {};
        uint32_t m_RenderLayers = 1;

        struct Promotion { ResourceImpl* Resource; uint32_t Subresource; VkImageLayout Rest; VkImageLayout Copy; };
        static constexpr uint32_t kMaxPromotions = 64;
        Promotion m_Promoted[kMaxPromotions] = {};
        uint32_t m_PromotedCount = 0;
        std::vector<ComPtr<ResourceImpl>> m_CopyTouched;   // COPY lists only; keeps its capacity across resets

        uint32_t m_LabelDepth = 0;   // open BeginEvent scopes of this list
        static constexpr uint32_t kMaxMarkerDepth = 64;
        uint32_t m_MarkerSlots[kMaxMarkerDepth] = {};   // their breadcrumb slots
        const wchar_t* m_Name = L"unnamed command list";
        uint32_t m_ListMarker = DeviceImpl::kNoMarker;   // whole-list breadcrumb, so device loss names the submit
        RecordStats m_Stats;   // handed to the device at Close
        std::unordered_map<uint64_t, ConstUse> m_ConstUse;   // -VKLOWERLOG, handed to the device at Close
        ConstUse& Use( const RootSignatureImpl* rs, uint32_t param ) {
            ConstUse& u = m_ConstUse[( static_cast<uint64_t>( reinterpret_cast<uintptr_t>( rs ) ) << 8 ) | param];
            u.Rs = rs;
            u.Param = param;
            return u;
        }
        /** Root-constant uniform copies uploaded by this list, by content: a block set to the same bytes again (frame
            constants re-set after a root-signature switch, the same values on another signature) reuses the copy.
            The upload ring keeps them until the allocator resets, which is after this list's Close. */
        struct UboCopy { VkBuffer Buffer; VkDeviceSize Offset; uint32_t DataBegin; uint32_t Dwords; VkDeviceAddress Address; };
        std::unordered_multimap<uint64_t, UboCopy> m_UboCopies;
        std::vector<uint32_t> m_UboCopyData;   // the copies' bytes, for an exact match
        static constexpr size_t kMaxUboCopies = 4096;
        bool UploadConstUbo( const uint32_t* data, uint32_t dwords, VkDeviceSize size, VkDeviceSize align, VkBuffer& buffer,
            VkDeviceSize& offset, VkDeviceAddress* address = nullptr );
        std::vector<uint8_t> m_ReplayScratch;   // ExecuteIndirect commands copied out of host memory; grows only
        LiveTag<Live::CommandList> m_LiveTag;
        bool m_InIndirect = false;     // draws replayed by ExecuteIndirect count as its time
        int64_t m_UntimedTicks = 0;
        bool m_LoggedIndirect = false;
        bool m_LoggedDgcFallback = false;
        bool m_LoggedBinding = false;
    };

    VkCommandBuffer CommandBufferOf( Rhi::CommandList* list ) {
        return list ? static_cast<CommandListImpl*>( list )->m_Cmd : VK_NULL_HANDLE;
    }

    bool IsDirectList( Rhi::CommandList* list ) {
        return list && static_cast<CommandListImpl*>( list )->Type() == D3D12_COMMAND_LIST_TYPE_DIRECT;
    }

    VkCommandBuffer_T* BeginNativeRendering( Rhi::CommandList* list ) {
        return list ? static_cast<CommandListImpl*>( list )->BeginNative() : nullptr;
    }

    void EndNativeRendering( Rhi::CommandList* list ) {
        if ( list ) static_cast<CommandListImpl*>( list )->EndNative();
    }

    VkCommandBuffer_T* BeginNativeCompute( Rhi::CommandList* list ) {
        return list ? static_cast<CommandListImpl*>( list )->BeginNativeCompute() : nullptr;
    }

    void SetImageLayout( Rhi::CommandList* list, Rhi::Resource* image, int layout ) {
        ResourceImpl* r = ToImpl( image );
        if ( list && r && r->m_Image ) static_cast<CommandListImpl*>( list )->SetLayout( r, static_cast<VkImageLayout>( layout ) );
    }

    HRESULT DeviceImpl::CreateCommandList( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState,
        Rhi::CommandList** outList ) {
        if ( !allocator || !outList ) return E_INVALIDARG;
        ComPtr<CommandListImpl> list;
        list.Attach( new CommandListImpl( this, type ) );
        const HRESULT hr = list->Begin( allocator, initialState );
        if ( FAILED( hr ) ) return hr;
        *outList = list.Detach();
        return S_OK;
    }

    // ---- Lifetime -------------------------------------------------------------------------------

    void CommandListImpl::ResetState() {
        m_Gfx = BindState();
        m_Compute = BindState();
        m_Heap = nullptr;
        m_HeapsBound = false;
        m_BoundHeap = nullptr;
        m_PushOwner = -1;
        m_Topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        m_TopologyDirty = m_ViewportDirty = m_ScissorDirty = true;
        m_StaticDynamicsSet = false;
        m_DynValid = false;
        m_DynBlendValid = 0;
        m_VbDirtyMask = 0;
        m_IbDirty = false;
        for ( auto& v : m_Vbs ) v = {};
        m_Ib = {};
        m_RtvCount = 0;
        m_HasDsv = false;
        m_TargetsDirty = true;
        m_InRendering = false;
        m_LabelDepth = 0;
        m_PromotedCount = 0;
        m_CopyTouched.clear();
        m_UboCopies.clear();
        m_UboCopyData.clear();
    }

    bool CommandListImpl::UploadConstUbo( const uint32_t* data, uint32_t dwords, VkDeviceSize size, VkDeviceSize align, VkBuffer& buffer,
        VkDeviceSize& offset, VkDeviceAddress* address ) {
        uint64_t h = 1469598103934665603ull ^ dwords;   // FNV-1a over the dwords
        for ( uint32_t k = 0; k < dwords; ++k ) h = ( h ^ data[k] ) * 1099511628211ull;
        auto range = m_UboCopies.equal_range( h );
        for ( auto it = range.first; it != range.second; ++it ) {
            const UboCopy& c = it->second;
            if ( c.Dwords != dwords || std::memcmp( &m_UboCopyData[c.DataBegin], data, dwords * 4 ) ) continue;
            buffer = c.Buffer;
            offset = c.Offset;
            if ( address ) *address = c.Address;
            ++m_Stats.ConstUboReused;
            return true;
        }
        void* cpu = nullptr;
        VkDeviceAddress where = 0;
        if ( !m_Allocator->AllocateUpload( size, align, buffer, offset, cpu, &where ) ) return false;
        if ( address ) *address = where;
        std::memcpy( cpu, data, dwords * 4 );
        ++m_Stats.ConstUploads;
        m_Stats.ConstUploadBytes += static_cast<uint32_t>( size );
        if ( m_UboCopies.size() < kMaxUboCopies ) {
            m_UboCopies.emplace( h, UboCopy{ buffer, offset, static_cast<uint32_t>( m_UboCopyData.size() ), dwords, where } );
            m_UboCopyData.insert( m_UboCopyData.end(), data, data + dwords );
        }
        return true;
    }

    HRESULT CommandListImpl::Reset( Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState ) {
        m_Device->ListOpened( static_cast<Rhi::CommandList*>( this ) );
        return Begin( allocator, initialState );
    }

    HRESULT CommandListImpl::Begin( Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState ) {
        m_Allocator = static_cast<CommandAllocatorImpl*>( allocator );
        m_Cmd = m_Allocator->AcquireCommandBuffer();
        if ( !m_Cmd ) return E_OUTOFMEMORY;
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if ( m_Device->CheckResult( vkBeginCommandBuffer( m_Cmd, &bi ), "vkBeginCommandBuffer" ) ) return E_FAIL;
        ResetState();
        m_ListMarker = m_Device->BeginScopeMarker( m_Cmd, m_Name );
        if ( initialState ) SetPipelineState( initialState );
        return S_OK;
    }

    HRESULT CommandListImpl::Close() {
        EndRenderingScope();
        DecayCopyListImages();
        m_Device->AddRecordStats( m_Stats );
        m_Stats = {};
        if ( !m_ConstUse.empty() ) {
            m_Device->AddConstUse( m_ConstUse );
            m_ConstUse.clear();
        }
        while ( m_LabelDepth > 0 ) EndEvent();   // a scope still open continues unrecorded in the next list
        m_Device->EndScopeMarker( m_Cmd, m_ListMarker );
        m_ListMarker = DeviceImpl::kNoMarker;
        return m_Device->CheckResult( vkEndCommandBuffer( m_Cmd ), "vkEndCommandBuffer" ) ? E_FAIL : S_OK;
    }

    // ---- State ----------------------------------------------------------------------------------

    void CommandListImpl::SetPipelineState( Rhi::PipelineState* pso ) {
        PipelineStateImpl* p = static_cast<PipelineStateImpl*>( pso );
        if ( !p ) return;
        BindState& b = p->m_BindPoint == VK_PIPELINE_BIND_POINT_COMPUTE ? m_Compute : m_Gfx;
        if ( b.Pso != p ) {
            b.Pso = p;
            b.PsoDirty = true;
            b.DirtyParams |= p->m_UboFallback;   // its uniform copies may not have been pushed for the previous pipeline
        }
    }

    void CommandListImpl::SetRootSignature( BindState& b, Rhi::RootSignature* rs ) {
        RootSignatureImpl* r = static_cast<RootSignatureImpl*>( rs );
        if ( b.RootSig == r ) return;
        if ( r && r->m_ConstDwords > kMaxConstDwords ) {
            Logging::Err( "Vulkan: a root signature holds {} constant DWORDs (max {}).", r->m_ConstDwords, kMaxConstDwords );
            r = nullptr;
        }
        b.RootSig = r;
        b.DirtyParams = ~0u;   // a new set layout leaves every push descriptor undefined
        b.ConstBound = 0;
        b.SetPushed = false;
        b.HeapDirty = true;
        for ( uint32_t i = 0; i < kMaxParams; ++i ) {
            b.ConstDirty[i] = true;
            b.ConstBuffer[i] = VK_NULL_HANDLE;
            b.ConstAddress[i] = 0;
            b.RootVa[i] = 0;
            b.Tables[i] = {};
        }
    }

    void CommandListImpl::SetConstants( BindState& b, UINT param, UINT num, const void* data, UINT destOffset ) {
        if ( !b.RootSig || param >= b.RootSig->m_Params.size() || param >= kMaxParams ) return;
        const RootSignatureImpl::Param& p = b.RootSig->m_Params[param];
        if ( destOffset + num > p.ConstDwords ) return;
        std::memcpy( &b.Consts[p.ConstOffset + destOffset], data, num * sizeof( uint32_t ) );
        b.ConstDirty[param] = true;
        b.DirtyParams |= 1u << param;
        if ( GpuDebug::VkLowerLog() ) ++Use( b.RootSig, param ).Sets;
    }

    void CommandListImpl::SetTable( BindState& b, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE h ) {
        if ( param >= kMaxParams ) return;
        b.Tables[param] = h;
        b.DirtyParams |= 1u << param;
    }

    void CommandListImpl::SetRootVa( BindState& b, UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) {
        if ( param >= kMaxParams ) return;
        b.RootVa[param] = a;
        b.DirtyParams |= 1u << param;
    }

    void CommandListImpl::SetDescriptorHeaps( UINT numHeaps, Rhi::DescriptorHeap* const* heaps ) {
        for ( UINT i = 0; i < numHeaps; ++i ) {
            DescriptorHeapImpl* h = static_cast<DescriptorHeapImpl*>( heaps[i] );
            if ( h && h->ShaderVisible() && h != m_Heap ) {
                m_Heap = h;
                m_Gfx.HeapDirty = m_Compute.HeapDirty = true;
            }
        }
    }

    void CommandListImpl::RSSetViewports( UINT num, const D3D12_VIEWPORT* viewports ) {
        if ( !num || !viewports ) return;
        const D3D12_VIEWPORT& v = viewports[0];
        // Negative height keeps D3D's y-down window convention (no shader y flip).
        m_Viewport = { v.TopLeftX, v.TopLeftY + v.Height, v.Width, -v.Height, v.MinDepth, v.MaxDepth };
        m_ViewportDirty = true;
    }

    void CommandListImpl::RSSetScissorRects( UINT num, const D3D12_RECT* rects ) {
        if ( !num || !rects ) return;
        const D3D12_RECT& r = rects[0];
        m_Scissor = { { std::max<LONG>( 0, r.left ), std::max<LONG>( 0, r.top ) },
            { static_cast<uint32_t>( std::max<LONG>( 0, r.right - std::max<LONG>( 0, r.left ) ) ),
              static_cast<uint32_t>( std::max<LONG>( 0, r.bottom - std::max<LONG>( 0, r.top ) ) ) } };
        m_ScissorDirty = true;
    }

    void CommandListImpl::OMSetRenderTargets( UINT numRTs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single,
        const D3D12_CPU_DESCRIPTOR_HANDLE* dsv ) {
        // D3D12 snapshots the descriptor contents at record time; so do we.
        m_RtvCount = std::min<UINT>( numRTs, kMaxRenderTargets );
        for ( uint32_t i = 0; i < m_RtvCount; ++i ) {
            const SIZE_T ptr = single ? rtvs[0].ptr + i * sizeof( Descriptor ) : rtvs[i].ptr;
            m_Rtvs[i] = ptr ? *reinterpret_cast<const Descriptor*>( ptr ) : Descriptor();
        }
        m_HasDsv = dsv && dsv->ptr;
        m_Dsv = m_HasDsv ? *reinterpret_cast<const Descriptor*>( dsv->ptr ) : Descriptor();
        m_TargetsDirty = true;
    }

    void CommandListImpl::IASetIndexBuffer( const D3D12_INDEX_BUFFER_VIEW* view ) {
        m_Ib = view ? *view : D3D12_INDEX_BUFFER_VIEW{};
        m_IbDirty = true;
    }

    void CommandListImpl::IASetVertexBuffers( UINT startSlot, UINT numViews, const D3D12_VERTEX_BUFFER_VIEW* views ) {
        for ( UINT i = 0; i < numViews && startSlot + i < kMaxVertexBuffers; ++i ) {
            m_Vbs[startSlot + i] = views ? views[i] : D3D12_VERTEX_BUFFER_VIEW{};
            m_VbDirtyMask |= 1u << ( startSlot + i );
        }
    }

    // ---- Rendering scopes -----------------------------------------------------------------------

    void CommandListImpl::BeginRenderingScope( const Descriptor* colors, uint32_t colorCount, const Descriptor* depth,
        const VkAttachmentLoadOp* colorLoad, const VkClearValue* colorClear, VkAttachmentLoadOp depthLoad,
        VkAttachmentLoadOp stencilLoad, const VkClearValue* depthClear ) {
        VkRenderingAttachmentInfo colorInfos[kMaxRenderTargets] = {};
        VkRenderingAttachmentInfo depthInfo = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        VkRenderingAttachmentInfo stencilInfo = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        uint32_t width = UINT32_MAX, height = UINT32_MAX, layers = UINT32_MAX;
        auto extentOf = [&]( const Descriptor& d ) {
            const VkExtent2D e = MipExtent( d.Resource, d.Key.BaseMip );
            width = std::min( width, e.width );
            height = std::min( height, e.height );
            layers = std::min( layers, d.Key.LayerCount );
        };
        for ( uint32_t i = 0; i < colorCount; ++i ) {
            VkRenderingAttachmentInfo& a = colorInfos[i];
            a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            const Descriptor& d = colors[i];
            if ( d.Type != Descriptor::Kind::RenderTarget || !d.Resource ) continue;
            a.imageView = d.Resource->GetView( d.Key );
            a.imageLayout = AttachmentLayout( d, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL );
            a.loadOp = colorLoad ? colorLoad[i] : VK_ATTACHMENT_LOAD_OP_LOAD;
            a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            if ( colorClear ) a.clearValue = colorClear[i];
            extentOf( d );
        }
        const bool hasDepth = depth && depth->Type == Descriptor::Kind::DepthStencil && depth->Resource;
        if ( hasDepth ) {
            ResourceImpl* r = depth->Resource;
            depthInfo.imageView = r->GetView( depth->Key );
            depthInfo.imageLayout = AttachmentLayout( *depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL );
            depthInfo.loadOp = depthLoad;
            // A read-only attachment is sampled in the same pass; STORE would count as a write against those reads.
            depthInfo.storeOp = depthInfo.imageLayout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL
                ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
            if ( depthClear ) depthInfo.clearValue = *depthClear;
            if ( HasStencil( r->m_Format ) ) {
                stencilInfo = depthInfo;
                stencilInfo.loadOp = stencilLoad;
            }
            extentOf( *depth );
        }
        if ( width == UINT32_MAX ) {   // no attachments: a UAV-only raster pass sizes itself by the viewport
            width = static_cast<uint32_t>( std::max( 1.0f, m_Viewport.width ) );
            height = static_cast<uint32_t>( std::max( 1.0f, -m_Viewport.height ) );
            layers = 1;
        }

        VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea = { { 0, 0 }, { width, height } };
        ri.layerCount = std::max( 1u, layers );
        ri.colorAttachmentCount = colorCount;
        ri.pColorAttachments = colorInfos;
        ri.pDepthAttachment = hasDepth ? &depthInfo : nullptr;
        ri.pStencilAttachment = hasDepth && HasStencil( depth->Resource->m_Format ) ? &stencilInfo : nullptr;
        vkCmdBeginRendering( m_Cmd, &ri );
        ++m_Stats.Scopes;
        m_InRendering = true;
        m_ScopeColorCount = colorCount;
        m_ScopeHasDepth = hasDepth;
        m_RenderArea = ri.renderArea;
        m_RenderLayers = ri.layerCount;
    }

    void CommandListImpl::EndRenderingScope() {
        if ( !m_InRendering ) return;
        vkCmdEndRendering( m_Cmd );
        m_InRendering = false;
        m_TargetsDirty = true;
    }

    // ---- Draw-time flush ------------------------------------------------------------------------

    bool CommandListImpl::FlushBindings( BindState& b, VkPipelineBindPoint point ) {
        RootSignatureImpl* rs = b.RootSig;
        if ( !rs || !b.Pso ) return false;
        if ( b.PsoDirty ) {
            vkCmdBindPipeline( m_Cmd, point, b.Pso->m_Pipeline );
            if ( point == VK_PIPELINE_BIND_POINT_GRAPHICS ) ApplyDynamicState( *b.Pso );
            // A static-stride pipeline discards the strides; rebind the vertex buffers before the next draw.
            if ( point == VK_PIPELINE_BIND_POINT_GRAPHICS && !b.Pso->m_DynamicStride ) {
                for ( uint32_t i = 0; i < kMaxVertexBuffers; ++i )
                    if ( m_Vbs[i].BufferLocation ) m_VbDirtyMask |= 1u << i;
            }
            b.PsoDirty = false;
        }
        if ( m_Device->HeapMode() ) return FlushHeapBindings( b, point );
        if ( b.HeapDirty && m_Heap ) {
            vkCmdBindDescriptorSets( m_Cmd, point, rs->m_Layout, 1, 1, &m_Heap->m_Set, 0, nullptr );
            b.HeapDirty = false;
        }
        if ( !b.DirtyParams ) return true;

        constexpr uint32_t kMaxWrites = 64;
        VkWriteDescriptorSet writes[kMaxWrites];
        VkDescriptorImageInfo images[kMaxWrites];
        VkDescriptorBufferInfo buffers[kMaxWrites];
        uint32_t n = 0;
        const VkDeviceSize uboAlign = std::max<VkDeviceSize>( 16, m_Device->VkCaps().MinUniformBufferOffsetAlignment );
        const bool nullDescriptors = m_Device->VkCaps().NullDescriptor;

        auto write = [&]( uint32_t binding, VkDescriptorType type ) -> VkWriteDescriptorSet& {
            VkWriteDescriptorSet& w = writes[n];
            w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = type;
            w.pImageInfo = &images[n];
            w.pBufferInfo = &buffers[n];
            return w;
        };
        auto warnOnce = [&]( const char* what ) {
            if ( !m_LoggedBinding ) {
                m_LoggedBinding = true;
                Logging::Wrn( "Vulkan: {} (further binding warnings suppressed).", what );
            }
        };

        // A root constant's uniform-buffer copy: found or uploaded when its data changed, then written to its binding
        // unless the binding already holds it.
        auto writeConstUbo = [&]( uint32_t i ) -> bool {
            const RootSignatureImpl::Param& p = rs->m_Params[i];
            const VkDeviceSize size = ( p.ConstDwords * 4 + 15 ) & ~15u;
            if ( b.ConstDirty[i] || !b.ConstBuffer[i] ) {
                VkBuffer buffer = VK_NULL_HANDLE;
                VkDeviceSize offset = 0;
                if ( !UploadConstUbo( &b.Consts[p.ConstOffset], p.ConstDwords, size, uboAlign, buffer, offset ) ) return false;
                b.ConstDirty[i] = false;
                if ( buffer != b.ConstBuffer[i] || offset != b.ConstOffset[i] ) b.ConstBound &= ~( 1u << i );
                b.ConstBuffer[i] = buffer;
                b.ConstOffset[i] = offset;
            }
            if ( b.ConstBound & ( 1u << i ) ) {
                ++m_Stats.ConstUboWritesSkipped;
                return true;
            }
            b.ConstBound |= 1u << i;
            write( p.Binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER );
            ++m_Stats.WritesConstUbo;
            buffers[n++] = { b.ConstBuffer[i], b.ConstOffset[i], size };
            return true;
        };

        for ( uint32_t i = 0; i < rs->m_Params.size() && i < kMaxParams && n < kMaxWrites; ++i ) {
            if ( !( b.DirtyParams & ( 1u << i ) ) ) continue;
            const RootSignatureImpl::Param& p = rs->m_Params[i];
            switch ( p.Kind ) {
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
                if ( GpuDebug::VkLowerLog() ) {   // flushed: set since the last draw, or the signature changed
                    ConstUse& u = Use( rs, i );
                    ++u.Flushes;
                    uint64_t h = 1469598103934665603ull;   // FNV-1a of the block
                    const uint8_t* bytes = reinterpret_cast<const uint8_t*>( &b.Consts[p.ConstOffset] );
                    for ( uint32_t k = 0; k < p.ConstDwords * 4; ++k ) h = ( h ^ bytes[k] ) * 1099511628211ull;
                    u.Values.push_back( h );
                }
                if ( p.PushOffset != RootSignatureImpl::kNoPush ) {
                    vkCmdPushConstants( m_Cmd, rs->m_Layout, p.PushCmdStages, p.PushOffset, p.ConstDwords * 4, &b.Consts[p.ConstOffset] );
                    ++m_Stats.PushConstants;
                    m_Stats.PushConstantBytes += p.ConstDwords * 4;
                    if ( !( b.Pso->m_UboFallback & ( 1u << i ) ) ) break;
                }
                if ( !writeConstUbo( i ) ) return false;
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV: {
                VkDeviceSize offset = 0;
                ResourceImpl* r = m_Device->ResolveAddress( b.RootVa[i], offset );
                if ( !r || !r->m_Buffer ) {
                    // Unbound reads return 0 like on D3D12 hardware; an unwritten push descriptor is garbage on NVIDIA.
                    if ( !nullDescriptors ) { warnOnce( "a draw left a root buffer parameter unbound" ); break; }
                    write( p.Binding, p.Type );
                    buffers[n++] = { VK_NULL_HANDLE, 0, VK_WHOLE_SIZE };
                    ++( p.Kind == D3D12_ROOT_PARAMETER_TYPE_CBV ? m_Stats.WritesRootCbv : m_Stats.WritesRootBuffer );
                    break;
                }
                write( p.Binding, p.Type );
                ++( p.Kind == D3D12_ROOT_PARAMETER_TYPE_CBV ? m_Stats.WritesRootCbv : m_Stats.WritesRootBuffer );
                VkDeviceSize range = r->m_Size > offset ? r->m_Size - offset : 0;
                if ( p.Type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ) range = std::min<VkDeviceSize>( range, 65536 );
                buffers[n++] = { r->m_Buffer, offset, range };
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                for ( const RootSignatureImpl::TableSlot& slot : p.Table ) {
                    if ( n >= kMaxWrites ) break;
                    Descriptor record;
                    const Descriptor* d = b.Tables[i].ptr
                        && m_Device->ReadGpuDescriptor( { b.Tables[i].ptr + slot.Offset * sizeof( Descriptor ) }, record ) ? &record : nullptr;
                    if ( slot.Type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ) {
                        const bool bound = d && d->Type == Descriptor::Kind::UniformBuffer;
                        if ( !bound && !nullDescriptors ) { warnOnce( "a CBV table slot is empty" ); continue; }
                        write( slot.Binding, slot.Type );
                        ++m_Stats.WritesTable;
                        buffers[n++] = bound ? VkDescriptorBufferInfo{ d->Buffer, d->Offset, d->Range ? d->Range : VK_WHOLE_SIZE }
                                             : VkDescriptorBufferInfo{ VK_NULL_HANDLE, 0, VK_WHOLE_SIZE };
                        continue;
                    }
                    const bool storage = slot.Type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    const Descriptor::Kind want = storage ? Descriptor::Kind::StorageImage : Descriptor::Kind::SampledImage;
                    VkImageView view = ( d && d->Type == want ) ? d->View : VK_NULL_HANDLE;
                    if ( !view && !nullDescriptors ) { warnOnce( "a texture table slot is empty or of the wrong type" ); continue; }
                    write( slot.Binding, slot.Type );
                    ++m_Stats.WritesTable;
                    // A null view (empty slot, null descriptors on) ignores the layout, and `d` may be null then.
                    const VkImageLayout layout = storage ? VK_IMAGE_LAYOUT_GENERAL : view ? SampledLayout( *d ) : VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
                    images[n++] = { VK_NULL_HANDLE, view, layout };
                }
                break;
            default:
                break;
            }
        }
        // Set 0 counts as bound only once something was pushed into it with this layout, and the pipeline's static
        // samplers live there. A signature whose root constants are all push constants may have nothing else to
        // write: push the first constant's uniform copy once, so the set is bound (VUID-vkCmdDraw-None-08600).
        if ( !n && !b.SetPushed ) {
            for ( uint32_t i = 0; i < rs->m_Params.size() && i < kMaxParams; ++i ) {
                if ( rs->m_Params[i].Kind != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ) continue;
                if ( !writeConstUbo( i ) ) return false;
                break;
            }
        }
        if ( n ) {
            b.SetPushed = true;
            {
                TickScope timer( m_Stats.PushTicks );
                vkCmdPushDescriptorSetKHR( m_Cmd, point, rs->m_Layout, 0, n, writes );
            }
            ++m_Stats.Pushes;
            m_Stats.Writes += n;
        }
        b.DirtyParams = 0;
        return true;
    }

    bool CommandListImpl::FlushHeapBindings( BindState& b, VkPipelineBindPoint point ) {
        RootSignatureImpl* rs = b.RootSig;
        if ( !m_HeapsBound || m_BoundHeap != m_Heap ) {
            m_Device->BindDescriptorHeaps( m_Cmd, m_Heap );
            m_HeapsBound = true;
            m_BoundHeap = m_Heap;
        }
        const int owner = point == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : 0;
        const bool whole = m_PushOwner != owner;
        if ( !b.DirtyParams && !whole ) return true;

        const VkDeviceSize uboAlign = std::max<VkDeviceSize>( 16, m_Device->VkCaps().MinUniformBufferOffsetAlignment );
        uint32_t lo = UINT32_MAX, hi = 0;
        auto put = [&]( uint32_t at, const void* data, uint32_t size ) {
            if ( at == RootSignatureImpl::kNoPush || at + size > kMaxHeapPushData ) return;
            std::memcpy( &b.PushData[at], data, size );
            lo = std::min( lo, at );
            hi = std::max( hi, at + size );
        };
        for ( uint32_t i = 0; i < rs->m_Params.size() && i < kMaxParams; ++i ) {
            if ( !( b.DirtyParams & ( 1u << i ) ) ) continue;
            const RootSignatureImpl::Param& p = rs->m_Params[i];
            switch ( p.Kind ) {
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                if ( p.PushOffset != RootSignatureImpl::kNoPush ) {
                    put( p.PushOffset, &b.Consts[p.ConstOffset], p.ConstDwords * 4 );
                    ++m_Stats.PushConstants;
                    m_Stats.PushConstantBytes += p.ConstDwords * 4;
                    break;
                }
                if ( b.ConstDirty[i] || !b.ConstAddress[i] ) {
                    VkBuffer buffer = VK_NULL_HANDLE;
                    VkDeviceSize offset = 0;
                    VkDeviceAddress address = 0;
                    const VkDeviceSize size = ( p.ConstDwords * 4 + 15 ) & ~15u;
                    if ( !UploadConstUbo( &b.Consts[p.ConstOffset], p.ConstDwords, size, uboAlign, buffer, offset, &address ) ) return false;
                    b.ConstDirty[i] = false;
                    b.ConstAddress[i] = address;
                    ++m_Stats.WritesConstUbo;
                }
                put( p.DataOffset, &b.ConstAddress[i], 8 );
                break;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV: {
                VkDeviceSize offset = 0;
                ResourceImpl* r = b.RootVa[i] ? m_Device->ResolveAddress( b.RootVa[i], offset ) : nullptr;
                // Unbound: a zero-filled buffer, so reads return 0 like on D3D12 hardware (push addresses have no null).
                const VkDeviceAddress address = r && r->m_DeviceAddress ? r->m_DeviceAddress + offset : m_Device->NullBufferAddress();
                put( p.DataOffset, &address, 8 );
                ++( p.Kind == D3D12_ROOT_PARAMETER_TYPE_CBV ? m_Stats.WritesRootCbv : m_Stats.WritesRootBuffer );
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                // GPU handles are (heap id << 32) | slot * sizeof( Descriptor ); the bound heap is the table's.
                const uint32_t index = static_cast<uint32_t>( ( b.Tables[i].ptr & 0xffffffffull ) / sizeof( Descriptor ) );
                put( p.DataOffset, &index, 4 );
                ++m_Stats.WritesTable;
                break;
            }
            default:
                break;
            }
        }
        b.DirtyParams = 0;
        if ( whole ) {
            lo = 0;
            hi = std::min( rs->m_PushDataBytes, kMaxHeapPushData );
        }
        if ( hi > lo ) {
            VkPushDataInfoEXT info = { VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
            info.offset = lo;
            info.data = { &b.PushData[lo], hi - lo };
            {
                TickScope timer( m_Stats.PushTicks );
                vkCmdPushDataEXT( m_Cmd, &info );
            }
            ++m_Stats.Pushes;
        }
        m_PushOwner = owner;
        return true;
    }

    void CommandListImpl::ApplyDynamicState( const PipelineStateImpl& pso ) {
        const PipelineStateImpl::Dynamic& d = pso.m_Dynamic;
        PipelineStateImpl::Dynamic& s = m_Dyn;
        const bool all = !m_DynValid;
        const VulkanDeviceCaps& caps = m_Device->VkCaps();
        auto sameStencil = []( const VkStencilOpState& a, const VkStencilOpState& b ) {
            return a.failOp == b.failOp && a.passOp == b.passOp && a.depthFailOp == b.depthFailOp && a.compareOp == b.compareOp
                && a.compareMask == b.compareMask && a.writeMask == b.writeMask;
        };

        if ( all || s.CullMode != d.CullMode ) vkCmdSetCullMode( m_Cmd, d.CullMode );
        if ( all || s.FrontFace != d.FrontFace ) vkCmdSetFrontFace( m_Cmd, d.FrontFace );
        if ( all || s.DepthTest != d.DepthTest ) vkCmdSetDepthTestEnable( m_Cmd, d.DepthTest );
        if ( all || s.DepthWrite != d.DepthWrite ) vkCmdSetDepthWriteEnable( m_Cmd, d.DepthWrite );
        if ( all || s.DepthCompare != d.DepthCompare ) vkCmdSetDepthCompareOp( m_Cmd, d.DepthCompare );
        if ( all || s.StencilTest != d.StencilTest ) vkCmdSetStencilTestEnable( m_Cmd, d.StencilTest );
        auto stencil = [&]( VkStencilFaceFlags face, const VkStencilOpState& now, const VkStencilOpState& before ) {
            if ( !all && sameStencil( now, before ) ) return;
            vkCmdSetStencilOp( m_Cmd, face, now.failOp, now.passOp, now.depthFailOp, now.compareOp );
            vkCmdSetStencilCompareMask( m_Cmd, face, now.compareMask );
            vkCmdSetStencilWriteMask( m_Cmd, face, now.writeMask );
        };
        stencil( VK_STENCIL_FACE_FRONT_BIT, d.Front, s.Front );
        stencil( VK_STENCIL_FACE_BACK_BIT, d.Back, s.Back );
        if ( all || s.DepthBias != d.DepthBias ) vkCmdSetDepthBiasEnable( m_Cmd, d.DepthBias );
        if ( all || s.BiasConstant != d.BiasConstant || s.BiasClamp != d.BiasClamp || s.BiasSlope != d.BiasSlope )
            vkCmdSetDepthBias( m_Cmd, d.BiasConstant, d.BiasClamp, d.BiasSlope );
        if ( caps.DynamicDepthClamp && ( all || s.DepthClamp != d.DepthClamp ) ) vkCmdSetDepthClampEnableEXT( m_Cmd, d.DepthClamp );
        if ( caps.DynamicPolygonMode && ( all || s.PolygonMode != d.PolygonMode ) ) vkCmdSetPolygonModeEXT( m_Cmd, d.PolygonMode );
        if ( caps.DynamicAlphaToCoverage && ( all || s.AlphaToCoverage != d.AlphaToCoverage ) )
            vkCmdSetAlphaToCoverageEnableEXT( m_Cmd, d.AlphaToCoverage );

        if ( caps.DynamicBlend && d.ColorCount ) {
            const uint32_t mask = ( 1u << d.ColorCount ) - 1;
            const bool blendValid = !all && ( m_DynBlendValid & mask ) == mask;
            auto differs = [&]( const auto& a, const auto& b ) { return !blendValid || memcmp( a, b, sizeof( a[0] ) * d.ColorCount ) != 0; };
            if ( differs( d.BlendEnable, s.BlendEnable ) ) vkCmdSetColorBlendEnableEXT( m_Cmd, 0, d.ColorCount, d.BlendEnable );
            if ( differs( d.Blend, s.Blend ) ) vkCmdSetColorBlendEquationEXT( m_Cmd, 0, d.ColorCount, d.Blend );
            if ( differs( d.WriteMask, s.WriteMask ) ) vkCmdSetColorWriteMaskEXT( m_Cmd, 0, d.ColorCount, d.WriteMask );
            m_DynBlendValid = ( all ? 0u : m_DynBlendValid ) | mask;
        } else if ( all ) {
            m_DynBlendValid = 0;
        }

        // Attachments past this pipeline's count keep what the command buffer still has for them.
        const PipelineStateImpl::Dynamic before = s;
        s = d;
        for ( uint32_t i = d.ColorCount; i < 8; ++i ) {
            s.BlendEnable[i] = before.BlendEnable[i];
            s.Blend[i] = before.Blend[i];
            s.WriteMask[i] = before.WriteMask[i];
        }
        m_DynValid = true;
    }

    bool CommandListImpl::PrepareDraw() {
        // Vulkan wants the scope's attachments to match the pipeline's formats; D3D12 lets a PSO without a
        // depth format draw with a DSV bound. So the scope follows the bound pipeline.
        const PipelineStateImpl* pso = m_Gfx.Pso;
        const uint32_t colors = pso ? std::min( pso->m_ColorCount, kMaxRenderTargets ) : m_RtvCount;
        const bool depth = m_HasDsv && ( !pso || pso->m_HasDepth );
        if ( m_TargetsDirty || !m_InRendering || colors != m_ScopeColorCount || depth != m_ScopeHasDepth ) {
            EndRenderingScope();
            Descriptor targets[kMaxRenderTargets];
            for ( uint32_t i = 0; i < colors; ++i ) targets[i] = i < m_RtvCount ? m_Rtvs[i] : Descriptor();
            BeginRenderingScope( targets, colors, depth ? &m_Dsv : nullptr, nullptr, nullptr,
                VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_LOAD, nullptr );
            m_TargetsDirty = false;
        }
        if ( !m_StaticDynamicsSet ) {
            const float blend[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            vkCmdSetBlendConstants( m_Cmd, blend );
            vkCmdSetStencilReference( m_Cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0 );
            vkCmdSetPrimitiveRestartEnable( m_Cmd, VK_FALSE );
            m_StaticDynamicsSet = true;
        }
        if ( m_ViewportDirty ) { vkCmdSetViewport( m_Cmd, 0, 1, &m_Viewport ); m_ViewportDirty = false; }
        if ( m_ScissorDirty ) { vkCmdSetScissor( m_Cmd, 0, 1, &m_Scissor ); m_ScissorDirty = false; }
        if ( m_TopologyDirty ) { vkCmdSetPrimitiveTopology( m_Cmd, TopologyOf( m_Topology ) ); m_TopologyDirty = false; }

        // A pipeline without vertex bindings has no dynamic stride, and setting strides under it is invalid
        // (VUID-vkCmdDraw-None-08608); the buffers stay dirty for the next pipeline that reads them.
        if ( m_VbDirtyMask && ( !pso || pso->m_DynamicStride ) ) {
            for ( uint32_t slot = 0; slot < kMaxVertexBuffers; ++slot ) {
                if ( !( m_VbDirtyMask & ( 1u << slot ) ) ) continue;
                VkDeviceSize offset = 0;
                ResourceImpl* r = m_Vbs[slot].BufferLocation ? m_Device->ResolveAddress( m_Vbs[slot].BufferLocation, offset ) : nullptr;
                if ( !r || !r->m_Buffer ) continue;
                const VkDeviceSize size = m_Vbs[slot].SizeInBytes;
                const VkDeviceSize stride = m_Vbs[slot].StrideInBytes;
                vkCmdBindVertexBuffers2( m_Cmd, slot, 1, &r->m_Buffer, &offset, &size, &stride );
            }
            m_VbDirtyMask = 0;
        }
        if ( m_IbDirty ) {
            VkDeviceSize offset = 0;
            ResourceImpl* r = m_Ib.BufferLocation ? m_Device->ResolveAddress( m_Ib.BufferLocation, offset ) : nullptr;
            const VkIndexType type = m_Ib.Format == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
            // Sized like the D3D12 view, so reads past it return zero instead of the rest of the buffer.
            const VkDeviceSize rest = r && r->m_Size > offset ? r->m_Size - offset : 0;
            if ( r && r->m_Buffer && m_Device->VkCaps().Maintenance5 && m_Ib.SizeInBytes && rest )
                vkCmdBindIndexBuffer2KHR( m_Cmd, r->m_Buffer, offset, std::min<VkDeviceSize>( m_Ib.SizeInBytes, rest ), type );
            else if ( r && r->m_Buffer )
                vkCmdBindIndexBuffer( m_Cmd, r->m_Buffer, offset, type );
            m_IbDirty = false;
        }
        if ( !FlushBindings( m_Gfx, VK_PIPELINE_BIND_POINT_GRAPHICS ) ) return false;
        ++m_Stats.Draws;
        return true;
    }

    namespace {
        /** -VKDRAWCRUMBS: a breadcrumb named after the pipeline around one draw, dispatch or indirect batch. */
        struct DrawCrumb {
            DeviceImpl* Device;
            VkCommandBuffer Cmd;
            uint32_t Slot = DeviceImpl::kNoMarker;
            DrawCrumb( DeviceImpl* device, VkCommandBuffer cmd, const PipelineStateImpl* pso ) : Device( device ), Cmd( cmd ) {
                if ( device->DrawCrumbs() )
                    Slot = device->BeginScopeMarker( cmd, pso && pso->m_CrumbName ? pso->m_CrumbName : L"draw (unnamed pipeline)" );
            }
            ~DrawCrumb() { Device->EndScopeMarker( Cmd, Slot ); }
            DrawCrumb( const DrawCrumb& ) = delete;
            DrawCrumb& operator=( const DrawCrumb& ) = delete;
        };
    }

    void CommandListImpl::DrawInstanced( UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance ) {
        TickScope timer( m_InIndirect ? m_UntimedTicks : m_Stats.DrawTicks );
        if ( !PrepareDraw() ) return;
        const DrawCrumb crumb( m_Device, m_Cmd, m_Gfx.Pso );
        TickScope driver( m_Stats.DriverDrawTicks );
        vkCmdDraw( m_Cmd, vertexCount, instanceCount, startVertex, startInstance );
    }

    void CommandListImpl::DrawIndexedInstanced( UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance ) {
        TickScope timer( m_InIndirect ? m_UntimedTicks : m_Stats.DrawTicks );
        if ( !PrepareDraw() ) return;
        const DrawCrumb crumb( m_Device, m_Cmd, m_Gfx.Pso );
        TickScope driver( m_Stats.DriverDrawTicks );
        vkCmdDrawIndexed( m_Cmd, indexCount, instanceCount, startIndex, baseVertex, startInstance );
    }

    void CommandListImpl::Dispatch( UINT x, UINT y, UINT z ) {
        TickScope timer( m_InIndirect ? m_UntimedTicks : m_Stats.DrawTicks );
        EndRenderingScope();
        if ( !FlushBindings( m_Compute, VK_PIPELINE_BIND_POINT_COMPUTE ) ) return;
        const DrawCrumb crumb( m_Device, m_Cmd, m_Compute.Pso );
        TickScope driver( m_Stats.DriverDrawTicks );
        vkCmdDispatch( m_Cmd, x, y, z );
    }

    void CommandListImpl::ExecuteIndirect( Rhi::CommandSignature* sig, UINT maxCount, Rhi::Resource* args, UINT64 argOffset,
        Rhi::Resource* count, UINT64 countOffset ) {
        CommandSignatureImpl* s = static_cast<CommandSignatureImpl*>( sig );
        ResourceImpl* argBuf = ToImpl( args );
        ResourceImpl* countBuf = ToImpl( count );
        if ( !s || !argBuf || !argBuf->m_Buffer ) return;
        TickScope timer( m_Stats.IndirectTicks );
        // CPU replay crumbs each draw too; this one names the batch and covers DGC and native indirect.
        const bool dispatch = !s->m_Args.empty() && s->m_Args.back().Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        const DrawCrumb crumb( m_Device, m_Cmd, dispatch ? m_Compute.Pso : m_Gfx.Pso );
        m_InIndirect = true;
        struct Leave { bool& Flag; ~Leave() { Flag = false; } } leave{ m_InIndirect };
        if ( s->m_Args.size() != 1 ) {
            if ( s->m_Generated && ExecuteGenerated( *s, maxCount, argBuf, argOffset, countBuf, countOffset ) ) return;
            ReplayIndirect( *s, maxCount, argBuf, argOffset, countBuf, countOffset );
            return;
        }
        TickScope driver( m_Stats.DriverDrawTicks );
        switch ( s->m_Args[0].Type ) {
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
            if ( !PrepareDraw() ) return;
            if ( countBuf ) vkCmdDrawIndexedIndirectCount( m_Cmd, argBuf->m_Buffer, argOffset, countBuf->m_Buffer, countOffset, maxCount, s->m_Stride );
            else vkCmdDrawIndexedIndirect( m_Cmd, argBuf->m_Buffer, argOffset, maxCount, s->m_Stride );
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
            if ( !PrepareDraw() ) return;
            if ( countBuf ) vkCmdDrawIndirectCount( m_Cmd, argBuf->m_Buffer, argOffset, countBuf->m_Buffer, countOffset, maxCount, s->m_Stride );
            else vkCmdDrawIndirect( m_Cmd, argBuf->m_Buffer, argOffset, maxCount, s->m_Stride );
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            EndRenderingScope();
            if ( FlushBindings( m_Compute, VK_PIPELINE_BIND_POINT_COMPUTE ) ) vkCmdDispatchIndirect( m_Cmd, argBuf->m_Buffer, argOffset );
            break;
        default:
            break;
        }
    }

    bool CommandListImpl::ExecuteGenerated( const CommandSignatureImpl& s, UINT maxCount, ResourceImpl* args, UINT64 argOffset,
        ResourceImpl* count, UINT64 countOffset ) {
        // The layout's tokens target the signature's root signature; D3D12 requires the bound one to match anyway.
        if ( !maxCount || m_Gfx.RootSig != s.m_RootSig.Get() || !m_Gfx.Pso || !args->m_DeviceAddress
            || ( count && !count->m_DeviceAddress ) || argOffset >= args->m_Size ) {
            return false;
        }
        // Tokens only write push constants. A stage that still reads one of them as a uniform buffer (a shader that
        // disagrees with its layout header, logged at pipeline creation) would draw with stale values: replay instead.
        if ( m_Gfx.Pso->m_UboFallback & s.m_ConstantParams ) {
            ++m_Stats.DgcUboFallbacks;
            if ( !m_LoggedDgcFallback ) {
                m_LoggedDgcFallback = true;
                Logging::Inf( "Vulkan: ExecuteIndirect replays on the CPU where a shader reads its root constants as uniform buffers "
                    "(parameters 0x{:x}).", m_Gfx.Pso->m_UboFallback & s.m_ConstantParams );
            }
            return false;
        }
        const UINT64 fits = ( args->m_Size - argOffset ) / s.m_Stride;
        const uint32_t sequences = static_cast<uint32_t>( std::min<UINT64>( { maxCount, fits, m_Device->VkCaps().DgcMaxSequenceCount } ) );
        if ( !sequences ) return true;

        VkMemoryRequirements mem;
        VkDeviceAddress preprocess = 0;
        {
            TickScope setup( m_Stats.DgcSetupTicks );
            mem = m_Gfx.Pso->PreprocessRequirements( s.m_Generated, sequences );
            if ( mem.size && !m_Allocator->AllocatePreprocess( mem.size, mem.alignment, preprocess ) ) return false;
        }
        {
            TickScope prepare( m_Stats.DgcPrepareTicks );
            if ( !PrepareDraw() ) return true;
        }

        VkGeneratedCommandsPipelineInfoEXT pipeline = { VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT };
        pipeline.pipeline = m_Gfx.Pso->m_Pipeline;
        VkGeneratedCommandsInfoEXT info = { VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT };
        info.pNext = &pipeline;
        info.shaderStages = m_Device->VkCaps().DgcShaderStages;
        info.indirectCommandsLayout = s.m_Generated;
        info.indirectAddress = args->m_DeviceAddress + argOffset;
        info.indirectAddressSize = static_cast<VkDeviceSize>( sequences ) * s.m_Stride;
        info.preprocessAddress = preprocess;
        info.preprocessSize = mem.size;
        info.maxSequenceCount = sequences;
        info.sequenceCountAddress = count ? count->m_DeviceAddress + countOffset : 0;
        {
            TickScope driver( m_Stats.DriverDrawTicks );
            TickScope exec( m_Stats.DgcExecTicks );
            vkCmdExecuteGeneratedCommandsEXT( m_Cmd, VK_FALSE, &info );
        }
        // Push constants (push data) the tokens wrote are undefined afterwards.
        m_Gfx.DirtyParams |= s.m_RootSig->m_PushConstantParams;
        m_PushOwner = -1;
        ++m_Stats.Generated;
        ++m_Stats.Draws;
        return true;
    }

    void CommandListImpl::ReplayIndirect( const CommandSignatureImpl& s, UINT maxCount, ResourceImpl* args, UINT64 argOffset,
        ResourceImpl* count, UINT64 countOffset ) {
        // Per-draw root arguments have no core Vulkan equivalent: CPU-written commands are read back at record time
        // and replayed. A device-local copy replays from its host source, drawing from the GPU buffer (the cull patches it).
        const uint8_t* cmds = nullptr;
        UINT64 available = 0;
        bool gpuDraws = false;
        if ( const uint8_t* host = args->HostPointer() ) {
            cmds = host + argOffset;
            available = args->m_Size > argOffset ? args->m_Size - argOffset : 0;
        } else {
            gpuDraws = args->MirroredHostPointer( argOffset, cmds, available );
        }
        const uint8_t* countPtr = count ? count->HostPointer() : nullptr;
        if ( !cmds || ( count && !countPtr ) ) {
            if ( !m_LoggedIndirect ) {
                m_LoggedIndirect = true;
                Logging::Wrn( "Vulkan: ExecuteIndirect with per-draw root arguments in GPU-only memory fell back to CPU replay; skipped." );
            }
            return;
        }
        UINT n = maxCount;
        if ( countPtr && countOffset + sizeof( UINT ) <= count->m_Size ) {
            UINT gpuCount = 0;
            std::memcpy( &gpuCount, countPtr + countOffset, sizeof( gpuCount ) );
            n = std::min( n, gpuCount );
        }
        // One bulk read into cached memory; host-visible memory may be write-combined, where small reads crawl.
        const size_t bytes = static_cast<size_t>( std::min<UINT64>( available, static_cast<UINT64>( n ) * s.m_Stride ) );
        if ( m_ReplayScratch.size() < bytes ) m_ReplayScratch.resize( bytes );
        std::memcpy( m_ReplayScratch.data(), cmds, bytes );
        cmds = m_ReplayScratch.data();
        available = bytes;
        const bool compute = s.m_Args.back().Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        BindState& b = compute ? m_Compute : m_Gfx;
        for ( UINT i = 0; i < n; ++i ) {
            const UINT64 at = static_cast<UINT64>( i ) * s.m_Stride;
            if ( at + s.m_Stride > available ) break;
            ++m_Stats.Replayed;
            const uint8_t* cmd = cmds + at;
            const uint8_t* p = cmd;
            const VkDeviceSize gpuAt = argOffset + at;   // this command inside the GPU buffer
            for ( const D3D12_INDIRECT_ARGUMENT_DESC& a : s.m_Args ) {
                switch ( a.Type ) {
                case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                    SetConstants( b, a.Constant.RootParameterIndex, a.Constant.Num32BitValuesToSet, p, a.Constant.DestOffsetIn32BitValues );
                    p += a.Constant.Num32BitValuesToSet * sizeof( uint32_t );
                    break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: {
                    D3D12_VERTEX_BUFFER_VIEW v;
                    std::memcpy( &v, p, sizeof( v ) );
                    IASetVertexBuffers( a.VertexBuffer.Slot, 1, &v );
                    p += sizeof( v );
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: {
                    D3D12_INDEX_BUFFER_VIEW v;
                    std::memcpy( &v, p, sizeof( v ) );
                    IASetIndexBuffer( &v );
                    p += sizeof( v );
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
                    D3D12_GPU_VIRTUAL_ADDRESS va;
                    std::memcpy( &va, p, sizeof( va ) );
                    // The three views share the RootParameterIndex position in the union.
                    SetRootVa( b, a.ConstantBufferView.RootParameterIndex, va );
                    p += sizeof( va );
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: {
                    D3D12_DRAW_INDEXED_ARGUMENTS d;
                    std::memcpy( &d, p, sizeof( d ) );
                    if ( gpuDraws ) {
                        if ( PrepareDraw() ) {
                            TickScope driver( m_Stats.DriverDrawTicks );
                            vkCmdDrawIndexedIndirect( m_Cmd, args->m_Buffer, gpuAt + ( p - cmd ), 1, sizeof( VkDrawIndexedIndirectCommand ) );
                        }
                    } else if ( d.IndexCountPerInstance && d.InstanceCount ) {
                        DrawIndexedInstanced( d.IndexCountPerInstance, d.InstanceCount, d.StartIndexLocation, d.BaseVertexLocation, d.StartInstanceLocation );
                    }
                    p += sizeof( d );
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: {
                    D3D12_DRAW_ARGUMENTS d;
                    std::memcpy( &d, p, sizeof( d ) );
                    if ( gpuDraws ) {
                        if ( PrepareDraw() ) vkCmdDrawIndirect( m_Cmd, args->m_Buffer, gpuAt + ( p - cmd ), 1, sizeof( VkDrawIndirectCommand ) );
                    } else if ( d.VertexCountPerInstance && d.InstanceCount ) {
                        DrawInstanced( d.VertexCountPerInstance, d.InstanceCount, d.StartVertexLocation, d.StartInstanceLocation );
                    }
                    p += sizeof( d );
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: {
                    D3D12_DISPATCH_ARGUMENTS d;
                    std::memcpy( &d, p, sizeof( d ) );
                    if ( gpuDraws ) {
                        EndRenderingScope();
                        if ( FlushBindings( m_Compute, VK_PIPELINE_BIND_POINT_COMPUTE ) )
                            vkCmdDispatchIndirect( m_Cmd, args->m_Buffer, gpuAt + ( p - cmd ) );
                    } else if ( d.ThreadGroupCountX && d.ThreadGroupCountY && d.ThreadGroupCountZ ) {
                        Dispatch( d.ThreadGroupCountX, d.ThreadGroupCountY, d.ThreadGroupCountZ );
                    }
                    p += sizeof( d );
                    break;
                }
                default:
                    return;
                }
            }
        }
    }

    // ---- Barriers -------------------------------------------------------------------------------

    void CommandListImpl::FlushBarriers( BarrierBatch& batch ) {
        if ( !batch.ImageCount && !batch.HasGlobal ) return;
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.memoryBarrierCount = batch.HasGlobal ? 1 : 0;
        dep.pMemoryBarriers = &batch.Global;
        dep.imageMemoryBarrierCount = batch.ImageCount;
        dep.pImageMemoryBarriers = batch.Images;
        vkCmdPipelineBarrier2( m_Cmd, &dep );
        batch.ImageCount = 0;
        batch.HasGlobal = false;
        batch.Global = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    }

    void CommandListImpl::ReportStaleBefore( const ResourceImpl* r, const Rhi::ResourceTransition& t, VkImageLayout tracked,
        VkImageLayout claimed ) const {
#ifdef DEBUG_D3D11
        // COMMON stands for "wherever implicit promotion left it"; only explicit states are expected to match.
        if ( t.Before == D3D12_RESOURCE_STATE_COMMON ) return;
        static std::atomic<uint32_t> s_Reports{ 0 };
        if ( s_Reports.fetch_add( 1, std::memory_order_relaxed ) >= 64 ) return;
        std::string name = m_Device->ObjectName( VkUtil::HandleToU64( r->m_Image ) );
        if ( name.empty() ) name = std::format( "image 0x{:x}", VkUtil::HandleToU64( r->m_Image ) );
        Logging::Wrn( "Vulkan: transition of '{}' (sub {}) claims Before 0x{:x} (layout {}) but it is in layout {}; widened.",
            name, t.Subresource, static_cast<UINT>( t.Before ), static_cast<int>( claimed ), static_cast<int>( tracked ) );
#else
        (void)r;
        (void)t;
        (void)tracked;
        (void)claimed;
#endif
    }

    void CommandListImpl::AddImageTransition( BarrierBatch& batch, ResourceImpl* r, const Rhi::ResourceTransition& t,
        const StateSync& before, const StateSync& after ) {
        const UINT subresource = t.Subresource;
        auto emit = [&]( uint32_t mip, uint32_t mipCount, uint32_t layer, uint32_t layerCount, VkImageLayout oldLayout ) {
            // The caller's Before disagrees with the tracked layout: it may hide a write, so wait on everything.
            // Two read-only layouts can't (FSR hands FFX its inputs in SHADER_READ_ONLY_OPTIMAL).
            const bool stale = oldLayout != before.Layout && oldLayout != VK_IMAGE_LAYOUT_UNDEFINED
                && !( IsReadOnlyLayout( oldLayout ) && IsReadOnlyLayout( before.Layout ) );
            if ( stale ) ReportStaleBefore( r, t, oldLayout, before.Layout );
            const VkAccessFlags2 srcAccess = stale ? VK_ACCESS_2_MEMORY_WRITE_BIT : before.Access & kWriteAccess;
            if ( oldLayout == after.Layout && !srcAccess && !( after.Access & kWriteAccess ) ) return;
            if ( batch.ImageCount == kMaxBatch ) FlushBarriers( batch );
            VkImageMemoryBarrier2& b = batch.Images[batch.ImageCount++];
            b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            b.srcStageMask = stale ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : before.Stages;
            b.srcAccessMask = srcAccess;
            b.dstStageMask = after.Stages;
            b.dstAccessMask = after.Access;
            b.oldLayout = oldLayout;
            b.newLayout = after.Layout;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = r->m_Image;
            b.subresourceRange = { r->m_Aspect, mip, mipCount, layer, layerCount };
        };

        if ( subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ) {
            const VkImageLayout first = r->m_Layouts.empty() ? VK_IMAGE_LAYOUT_UNDEFINED : r->m_Layouts[0];
            const bool uniform = std::all_of( r->m_Layouts.begin(), r->m_Layouts.end(), [first]( VkImageLayout l ) { return l == first; } );
            if ( uniform ) {
                emit( 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS, first );
            } else {
                for ( uint32_t s = 0; s < r->SubresourceCount(); ++s )
                    emit( s % r->m_Mips, 1, s / r->m_Mips, 1, r->m_Layouts[s] );
            }
            std::fill( r->m_Layouts.begin(), r->m_Layouts.end(), after.Layout );
            TouchedOnCopyList( r );
            return;
        }
        uint32_t mip = 0, layer = 0;
        SubresourceOf( r, subresource, mip, layer );
        const uint32_t index = mip + layer * r->m_Mips;
        if ( index >= r->m_Layouts.size() ) return;
        emit( mip, 1, layer, 1, r->m_Layouts[index] );
        r->m_Layouts[index] = after.Layout;
        TouchedOnCopyList( r );
    }

    void CommandListImpl::TransitionBarriers( const Rhi::ResourceTransition* transitions, UINT count ) {
        EndRenderingScope();
        BarrierBatch batch;
        for ( UINT i = 0; i < count; ++i ) {
            ResourceImpl* r = ToImpl( transitions[i].Resource );
            if ( !r ) continue;
            const StateSync before = MapState( transitions[i].Before, r );
            const StateSync after = MapState( transitions[i].After, r );
            if ( r->IsBuffer() ) {
                batch.Global.srcStageMask |= before.Stages;
                batch.Global.srcAccessMask |= before.Access & kWriteAccess;
                batch.Global.dstStageMask |= after.Stages;
                batch.Global.dstAccessMask |= after.Access;
                batch.HasGlobal = true;
            } else {
                AddImageTransition( batch, r, transitions[i], before, after );
            }
        }
        FlushBarriers( batch );
    }

    void CommandListImpl::UAVBarriers( Rhi::Resource* const*, UINT, D3D12_BARRIER_SYNC ) {
        EndRenderingScope();
        VkMemoryBarrier2 b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT
            | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2( m_Cmd, &dep );
    }

    void CommandListImpl::AliasingBarrier( Rhi::Resource*, D3D12_RESOURCE_STATES, Rhi::Resource* after ) {
        // Activating a placed target: its old contents are garbage, so UNDEFINED -> colour attachment (D3D12 RENDER_TARGET).
        EndRenderingScope();
        ResourceImpl* r = ToImpl( after );
        if ( !r || !r->m_Image ) return;
        VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        b.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = r->m_Image;
        b.subresourceRange = { r->m_Aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2( m_Cmd, &dep );
        std::fill( r->m_Layouts.begin(), r->m_Layouts.end(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL );
    }

    void CommandListImpl::EnsureLayout( ResourceImpl* r, uint32_t mip, uint32_t mipCount, uint32_t layer, uint32_t layerCount,
        VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access ) {
        BarrierBatch batch;
        for ( uint32_t l = layer; l < layer + layerCount && l < r->m_Layers; ++l ) {
            for ( uint32_t m = mip; m < mip + mipCount && m < r->m_Mips; ++m ) {
                VkImageLayout& current = r->m_Layouts[m + l * r->m_Mips];
                if ( current == layout || current == VK_IMAGE_LAYOUT_GENERAL ) continue;
                if ( batch.ImageCount == kMaxBatch ) FlushBarriers( batch );
                VkImageMemoryBarrier2& b = batch.Images[batch.ImageCount++];
                b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
                b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                b.dstStageMask = stage;
                b.dstAccessMask = access;
                b.oldLayout = current;
                b.newLayout = layout;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = r->m_Image;
                b.subresourceRange = { r->m_Aspect, m, 1, l, 1 };
                if ( m_PromotedCount < kMaxPromotions ) m_Promoted[m_PromotedCount++] = { r, m + l * r->m_Mips, current, layout };
                current = layout;
            }
        }
        FlushBarriers( batch );
        TouchedOnCopyList( r );
    }

    void CommandListImpl::SetLayout( ResourceImpl* r, VkImageLayout layout ) {
        EndRenderingScope();
        BarrierBatch batch;
        for ( uint32_t sub = 0; sub < r->m_Layouts.size(); ++sub ) {
            VkImageLayout& current = r->m_Layouts[sub];
            if ( current == layout ) continue;
            if ( batch.ImageCount == kMaxBatch ) FlushBarriers( batch );
            VkImageMemoryBarrier2& b = batch.Images[batch.ImageCount++];
            b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = current;
            b.newLayout = layout;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = r->m_Image;
            b.subresourceRange = { r->m_Aspect, sub % r->m_Mips, 1, sub / r->m_Mips, 1 };
            current = layout;
        }
        FlushBarriers( batch );
    }

    void CommandListImpl::TouchedOnCopyList( ResourceImpl* r ) {
        if ( m_Type != D3D12_COMMAND_LIST_TYPE_COPY || !r || r->IsBuffer() ) return;
        for ( const auto& t : m_CopyTouched )
            if ( t.Get() == r ) return;
        m_CopyTouched.emplace_back( r );
    }

    void CommandListImpl::DecayCopyListImages() {
        if ( m_CopyTouched.empty() ) return;
        BarrierBatch batch;
        for ( const auto& t : m_CopyTouched ) {
            ResourceImpl* r = t.Get();
            const VkImageLayout rest = MapState( D3D12_RESOURCE_STATE_COMMON, r ).Layout;
            for ( uint32_t sub = 0; sub < r->m_Layouts.size(); ++sub ) {
                VkImageLayout& current = r->m_Layouts[sub];
                if ( current == rest ) continue;
                if ( batch.ImageCount == kMaxBatch ) FlushBarriers( batch );
                VkImageMemoryBarrier2& b = batch.Images[batch.ImageCount++];
                b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
                b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                b.oldLayout = current;
                b.newLayout = rest;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = r->m_Image;
                b.subresourceRange = { r->m_Aspect, sub % r->m_Mips, 1, sub / r->m_Mips, 1 };
                current = rest;
            }
        }
        FlushBarriers( batch );
        m_CopyTouched.clear();
    }

    void CommandListImpl::DecayPromoted() {
        BarrierBatch batch;
        for ( uint32_t i = 0; i < m_PromotedCount; ++i ) {
            const Promotion& p = m_Promoted[i];
            VkImageLayout& current = p.Resource->m_Layouts[p.Subresource];
            if ( current != p.Copy ) continue;   // an explicit barrier moved it meanwhile
            if ( batch.ImageCount == kMaxBatch ) FlushBarriers( batch );
            VkImageMemoryBarrier2& b = batch.Images[batch.ImageCount++];
            b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = p.Copy;
            b.newLayout = p.Rest;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = p.Resource->m_Image;
            b.subresourceRange = { p.Resource->m_Aspect, p.Subresource % p.Resource->m_Mips, 1, p.Subresource / p.Resource->m_Mips, 1 };
            current = p.Rest;
        }
        FlushBarriers( batch );
        m_PromotedCount = 0;
    }

    // ---- Clears ---------------------------------------------------------------------------------

    void CommandListImpl::ClearRenderTargetView( D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4], UINT numRects, const D3D12_RECT* rects ) {
        if ( !rtv.ptr ) return;
        const Descriptor d = *reinterpret_cast<const Descriptor*>( rtv.ptr );
        if ( d.Type != Descriptor::Kind::RenderTarget || !d.Resource ) return;
        VkClearValue clear = {};
        std::memcpy( clear.color.float32, color, sizeof( float ) * 4 );
        // D3D12 converts the float colour for integer targets; Vulkan reads the union member of the format's type.
        switch ( d.Key.Format ) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
            for ( int i = 0; i < 4; ++i ) clear.color.uint32[i] = static_cast<uint32_t>( std::max( 0.0f, color[i] ) );
            break;
        case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32A32_SINT:
            for ( int i = 0; i < 4; ++i ) clear.color.int32[i] = static_cast<int32_t>( color[i] );
            break;
        default:
            break;
        }

        // Inside an open scope that renders to this target: clear in place.
        int attachment = -1;
        if ( m_InRendering && !m_TargetsDirty ) {
            for ( uint32_t i = 0; i < std::min( m_RtvCount, m_ScopeColorCount ); ++i )
                if ( m_Rtvs[i].Resource == d.Resource && m_Rtvs[i].Key == d.Key ) { attachment = static_cast<int>( i ); break; }
        }
        if ( attachment < 0 ) {
            EndRenderingScope();
            const VkAttachmentLoadOp load = numRects ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            BeginRenderingScope( &d, 1, nullptr, &load, &clear, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_LOAD, nullptr );
            if ( !numRects ) {
                EndRenderingScope();
                return;
            }
            attachment = 0;
        }
        VkClearAttachment ca = { VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>( attachment ), clear };
        VkClearRect cr[8];
        const uint32_t n = numRects ? std::min<UINT>( numRects, 8 ) : 1;
        for ( uint32_t i = 0; i < n; ++i ) {
            cr[i].rect = numRects ? VkRect2D{ { rects[i].left, rects[i].top },
                { static_cast<uint32_t>( rects[i].right - rects[i].left ), static_cast<uint32_t>( rects[i].bottom - rects[i].top ) } } : m_RenderArea;
            cr[i].baseArrayLayer = 0;
            cr[i].layerCount = m_RenderLayers;
        }
        vkCmdClearAttachments( m_Cmd, 1, &ca, n, cr );
        if ( m_TargetsDirty ) EndRenderingScope();   // the temporary clear scope
    }

    void CommandListImpl::ClearDepthStencilView( D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
        UINT numRects, const D3D12_RECT* rects ) {
        if ( !dsv.ptr ) return;
        const Descriptor d = *reinterpret_cast<const Descriptor*>( dsv.ptr );
        if ( d.Type != Descriptor::Kind::DepthStencil || !d.Resource ) return;
        VkClearValue clear = {};
        clear.depthStencil = { depth, stencil };
        const bool clearDepth = ( flags & D3D12_CLEAR_FLAG_DEPTH ) != 0;
        const bool clearStencil = ( flags & D3D12_CLEAR_FLAG_STENCIL ) != 0 && HasStencil( d.Resource->m_Format );

        const bool bound = m_InRendering && !m_TargetsDirty && m_ScopeHasDepth && m_Dsv.Resource == d.Resource && m_Dsv.Key == d.Key;
        if ( !bound ) {
            EndRenderingScope();
            const VkAttachmentLoadOp depthLoad = !numRects && clearDepth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            const VkAttachmentLoadOp stencilLoad = !numRects && clearStencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            BeginRenderingScope( nullptr, 0, &d, nullptr, nullptr, depthLoad, stencilLoad, &clear );
            if ( !numRects ) {
                EndRenderingScope();
                return;
            }
        }
        VkClearAttachment ca = {};
        ca.aspectMask = ( clearDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u ) | ( clearStencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u );
        ca.clearValue = clear;
        if ( ca.aspectMask ) {
            VkClearRect cr[8];
            const uint32_t n = numRects ? std::min<UINT>( numRects, 8 ) : 1;
            for ( uint32_t i = 0; i < n; ++i ) {
                cr[i].rect = numRects ? VkRect2D{ { rects[i].left, rects[i].top },
                    { static_cast<uint32_t>( rects[i].right - rects[i].left ), static_cast<uint32_t>( rects[i].bottom - rects[i].top ) } } : m_RenderArea;
                cr[i].baseArrayLayer = 0;
                cr[i].layerCount = m_RenderLayers;
            }
            vkCmdClearAttachments( m_Cmd, 1, &ca, n, cr );
        }
        if ( !bound ) EndRenderingScope();
    }

    // ---- Copies ---------------------------------------------------------------------------------

    void CommandListImpl::CopyResourceImpl( Rhi::Resource* dst, Rhi::Resource* src ) {
        ResourceImpl* d = ToImpl( dst );
        ResourceImpl* s = ToImpl( src );
        if ( !d || !s ) return;
        EndRenderingScope();
        if ( d->IsBuffer() && s->IsBuffer() ) {
            const VkBufferCopy region = { 0, 0, std::min( d->m_Size, s->m_Size ) };
            vkCmdCopyBuffer( m_Cmd, s->m_Buffer, d->m_Buffer, 1, &region );
            return;
        }
        if ( d->IsBuffer() || s->IsBuffer() ) return;
        EnsureLayout( s, 0, s->m_Mips, 0, s->m_Layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT );
        if ( IsDepthFormat( s->m_Format ) != IsDepthFormat( d->m_Format ) ) {
            EnsureLayout( d, 0, d->m_Mips, 0, d->m_Layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT );
            for ( uint32_t l = 0; l < std::min( s->m_Layers, d->m_Layers ); ++l ) {
                for ( uint32_t m = 0; m < std::min( s->m_Mips, d->m_Mips ); ++m ) {
                    const VkExtent2D e = MipExtent( s, m );
                    CopyViaBuffer( s, m, l, {}, d, m, l, {}, { e.width, e.height, 1 } );
                }
            }
            return;
        }
        EnsureLayout( d, 0, d->m_Mips, 0, d->m_Layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT );
        VkImageCopy2 regions[16];
        const uint32_t mips = std::min( { d->m_Mips, s->m_Mips, 16u } );
        for ( uint32_t m = 0; m < mips; ++m ) {
            VkImageCopy2& r = regions[m];
            r = { VK_STRUCTURE_TYPE_IMAGE_COPY_2 };
            r.srcSubresource = { s->m_Aspect, m, 0, std::min( s->m_Layers, d->m_Layers ) };
            r.dstSubresource = { d->m_Aspect, m, 0, std::min( s->m_Layers, d->m_Layers ) };
            const VkExtent2D e = MipExtent( s, m );
            r.extent = { e.width, e.height, std::max( 1u, s->m_Extent.depth >> m ) };
        }
        VkCopyImageInfo2 ci = { VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2 };
        ci.srcImage = s->m_Image;
        ci.srcImageLayout = s->m_Layouts.empty() ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : s->m_Layouts[0];
        ci.dstImage = d->m_Image;
        ci.dstImageLayout = d->m_Layouts.empty() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : d->m_Layouts[0];
        ci.regionCount = mips;
        ci.pRegions = regions;
        vkCmdCopyImage2( m_Cmd, &ci );
    }

    void CommandListImpl::CopyBufferRegion( Rhi::Resource* dst, UINT64 dstOffset, Rhi::Resource* src, UINT64 srcOffset, UINT64 bytes ) {
        ResourceImpl* d = ToImpl( dst );
        ResourceImpl* s = ToImpl( src );
        if ( !d || !s || !d->m_Buffer || !s->m_Buffer || !bytes ) return;
        EndRenderingScope();
        const VkBufferCopy region = { srcOffset, dstOffset, bytes };
        vkCmdCopyBuffer( m_Cmd, s->m_Buffer, d->m_Buffer, 1, &region );
        // Staged indirect arguments: a CPU replay reads their root arguments from the host copy. With every
        // signature device-generated nothing reads it back, so the copy stays GPU-only.
        if ( d->m_HeapType == D3D12_HEAP_TYPE_DEFAULT && !m_Device->IndirectGpuOnly() ) {
            d->SetHostMirror( s->HostPointer() ? s : nullptr, srcOffset, dstOffset, bytes );
            ++m_Stats.HostMirrors;
        }
    }

    void CommandListImpl::CopyTextureRegionImpl( const Rhi::TextureCopyLocation* dst, UINT dstX, UINT dstY, UINT dstZ,
        const Rhi::TextureCopyLocation* src, const D3D12_BOX* srcBox ) {
        ResourceImpl* d = ToImpl( dst->pResource );
        ResourceImpl* s = ToImpl( src->pResource );
        if ( !d || !s ) return;
        EndRenderingScope();

        auto footprintCopy = [&]( const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, ResourceImpl* image, UINT sub, VkOffset3D offset,
            VkExtent3D extent ) {
            const FormatInfo fi = GetFormatInfo( fp.Footprint.Format );
            uint32_t mip = 0, layer = 0;
            SubresourceOf( image, sub, mip, layer );
            VkBufferImageCopy2 region = { VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2 };
            region.bufferOffset = fp.Offset;
            region.bufferRowLength = fi.BlockBytes ? fp.Footprint.RowPitch / fi.BlockBytes * std::max( 1u, fi.BlockDim ) : 0;
            region.bufferImageHeight = fp.Footprint.Height;
            region.imageSubresource = { IsDepthFormat( image->m_Format ) ? VkImageAspectFlags( VK_IMAGE_ASPECT_DEPTH_BIT ) : image->m_Aspect, mip, layer, 1 };
            region.imageOffset = offset;
            // Footprints are rounded up to whole blocks; Vulkan wants the copy to stop at the mip's edge.
            const VkExtent2D e = MipExtent( image, mip );
            region.imageExtent = { std::min( extent.width, e.width - static_cast<uint32_t>( offset.x ) ),
                std::min( extent.height, e.height - static_cast<uint32_t>( offset.y ) ), std::max( 1u, extent.depth ) };
            return std::make_pair( region, mip + layer * image->m_Mips );
        };

        if ( src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ) {
            if ( !s->m_Buffer || !d->m_Image ) return;
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = src->PlacedFootprint;
            VkExtent3D extent = { fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.Depth };
            if ( srcBox ) extent = { srcBox->right - srcBox->left, srcBox->bottom - srcBox->top, srcBox->back - srcBox->front };
            auto [region, index] = footprintCopy( fp, d, dst->SubresourceIndex, { static_cast<int32_t>( dstX ), static_cast<int32_t>( dstY ),
                static_cast<int32_t>( dstZ ) }, extent );
            if ( index >= d->m_Layouts.size() ) return;
            EnsureLayout( d, index % d->m_Mips, 1, index / d->m_Mips, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT );
            VkCopyBufferToImageInfo2 ci = { VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2 };
            ci.srcBuffer = s->m_Buffer;
            ci.dstImage = d->m_Image;
            ci.dstImageLayout = d->m_Layouts[index];
            ci.regionCount = 1;
            ci.pRegions = &region;
            vkCmdCopyBufferToImage2( m_Cmd, &ci );
            return;
        }
        if ( src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ) {
            if ( !s->m_Image || !d->m_Buffer ) return;
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = dst->PlacedFootprint;
            VkOffset3D offset = {};
            VkExtent3D extent = { fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.Depth };
            if ( srcBox ) {
                offset = { static_cast<int32_t>( srcBox->left ), static_cast<int32_t>( srcBox->top ), static_cast<int32_t>( srcBox->front ) };
                extent = { srcBox->right - srcBox->left, srcBox->bottom - srcBox->top, srcBox->back - srcBox->front };
            }
            auto [region, index] = footprintCopy( fp, s, src->SubresourceIndex, offset, extent );
            if ( index >= s->m_Layouts.size() ) return;
            EnsureLayout( s, index % s->m_Mips, 1, index / s->m_Mips, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT );
            VkCopyImageToBufferInfo2 ci = { VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2 };
            ci.srcImage = s->m_Image;
            ci.srcImageLayout = s->m_Layouts[index];
            ci.dstBuffer = d->m_Buffer;
            ci.regionCount = 1;
            ci.pRegions = &region;
            vkCmdCopyImageToBuffer2( m_Cmd, &ci );
            return;
        }
        if ( src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ) {
            if ( !s->m_Image || !d->m_Image ) return;
            uint32_t sMip = 0, sLayer = 0, dMip = 0, dLayer = 0;
            SubresourceOf( s, src->SubresourceIndex, sMip, sLayer );
            SubresourceOf( d, dst->SubresourceIndex, dMip, dLayer );
            EnsureLayout( s, sMip, 1, sLayer, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT );
            EnsureLayout( d, dMip, 1, dLayer, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT );
            if ( IsDepthFormat( s->m_Format ) != IsDepthFormat( d->m_Format ) ) {
                VkOffset3D srcOffset = {};
                VkExtent3D extent = {};
                if ( srcBox ) {
                    srcOffset = { static_cast<int32_t>( srcBox->left ), static_cast<int32_t>( srcBox->top ), static_cast<int32_t>( srcBox->front ) };
                    extent = { srcBox->right - srcBox->left, srcBox->bottom - srcBox->top, srcBox->back - srcBox->front };
                } else {
                    const VkExtent2D e = MipExtent( s, sMip );
                    extent = { e.width, e.height, 1 };
                }
                CopyViaBuffer( s, sMip, sLayer, srcOffset, d, dMip, dLayer,
                    { static_cast<int32_t>( dstX ), static_cast<int32_t>( dstY ), static_cast<int32_t>( dstZ ) }, extent );
                return;
            }
            VkImageCopy2 region = { VK_STRUCTURE_TYPE_IMAGE_COPY_2 };
            region.srcSubresource = { s->m_Aspect, sMip, sLayer, 1 };
            region.dstSubresource = { d->m_Aspect, dMip, dLayer, 1 };
            region.dstOffset = { static_cast<int32_t>( dstX ), static_cast<int32_t>( dstY ), static_cast<int32_t>( dstZ ) };
            if ( srcBox ) {
                region.srcOffset = { static_cast<int32_t>( srcBox->left ), static_cast<int32_t>( srcBox->top ), static_cast<int32_t>( srcBox->front ) };
                region.extent = { srcBox->right - srcBox->left, srcBox->bottom - srcBox->top, srcBox->back - srcBox->front };
            } else {
                const VkExtent2D e = MipExtent( s, sMip );
                region.extent = { e.width, e.height, 1 };
            }
            VkCopyImageInfo2 ci = { VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2 };
            ci.srcImage = s->m_Image;
            ci.srcImageLayout = s->m_Layouts[sMip + sLayer * s->m_Mips];
            ci.dstImage = d->m_Image;
            ci.dstImageLayout = d->m_Layouts[dMip + dLayer * d->m_Mips];
            ci.regionCount = 1;
            ci.pRegions = &region;
            vkCmdCopyImage2( m_Cmd, &ci );
        }
    }

    // ---- Raw recording --------------------------------------------------------------------------

    VkCommandBuffer CommandListImpl::BeginNative() {
        if ( m_TargetsDirty || !m_InRendering ) {
            EndRenderingScope();
            BeginRenderingScope( m_Rtvs, m_RtvCount, m_HasDsv ? &m_Dsv : nullptr, nullptr, nullptr,
                VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_LOAD, nullptr );
            m_TargetsDirty = false;
        }
        return m_Cmd;
    }

    void CommandListImpl::EndNative() {
        // The raw recorder bound its own pipeline, descriptor sets, buffers and dynamic state.
        for ( BindState* b : { &m_Gfx, &m_Compute } ) {
            b->PsoDirty = b->HeapDirty = true;
            b->DirtyParams = ~0u;   // its descriptor sets disturbed our push set
        }
        m_HeapsBound = false;   // its descriptor sets and push constants unbound the heaps and push data
        m_PushOwner = -1;
        m_ViewportDirty = m_ScissorDirty = m_TopologyDirty = true;
        m_StaticDynamicsSet = false;
        m_DynValid = false;   // the raw recorder's pipelines had these states static
        m_DynBlendValid = 0;
        for ( uint32_t i = 0; i < kMaxVertexBuffers; ++i )
            if ( m_Vbs[i].BufferLocation ) m_VbDirtyMask |= 1u << i;
        m_IbDirty = m_Ib.BufferLocation != 0;
    }

    void CommandListImpl::CopyViaBuffer( ResourceImpl* s, uint32_t sMip, uint32_t sLayer, VkOffset3D sOffset,
        ResourceImpl* d, uint32_t dMip, uint32_t dLayer, VkOffset3D dOffset, VkExtent3D extent ) {
        auto texelBytes = []( VkFormat f ) -> VkDeviceSize {
            switch ( f ) {
            case VK_FORMAT_D16_UNORM: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UINT: return 2;
            default: return 4;   // D32 / D24 depth aspect / R32 - the pairs the renderer copies
            }
        };
        const VkDeviceSize size = static_cast<VkDeviceSize>( extent.width ) * extent.height * std::max( 1u, extent.depth ) * texelBytes( s->m_Format );
        VkBuffer scratch = m_Device->CopyScratch( size );
        if ( !scratch ) return;
        auto transferBarrier = [&]( VkAccessFlags2 src, VkAccessFlags2 dst ) {
            VkMemoryBarrier2 b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
            b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            b.srcAccessMask = src;
            b.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            b.dstAccessMask = dst;
            VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers = &b;
            vkCmdPipelineBarrier2( m_Cmd, &dep );
        };
        // The scratch is shared: order against its previous use, then write -> read.
        transferBarrier( VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT );
        VkBufferImageCopy2 down = { VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2 };
        down.imageSubresource = { IsDepthFormat( s->m_Format ) ? VkImageAspectFlags( VK_IMAGE_ASPECT_DEPTH_BIT ) : s->m_Aspect, sMip, sLayer, 1 };
        down.imageOffset = sOffset;
        down.imageExtent = extent;
        VkCopyImageToBufferInfo2 toBuffer = { VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2 };
        toBuffer.srcImage = s->m_Image;
        toBuffer.srcImageLayout = s->m_Layouts[sMip + sLayer * s->m_Mips];
        toBuffer.dstBuffer = scratch;
        toBuffer.regionCount = 1;
        toBuffer.pRegions = &down;
        vkCmdCopyImageToBuffer2( m_Cmd, &toBuffer );
        transferBarrier( VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT );
        VkBufferImageCopy2 up = down;
        up.imageSubresource = { IsDepthFormat( d->m_Format ) ? VkImageAspectFlags( VK_IMAGE_ASPECT_DEPTH_BIT ) : d->m_Aspect, dMip, dLayer, 1 };
        up.imageOffset = dOffset;
        VkCopyBufferToImageInfo2 toImage = { VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2 };
        toImage.srcBuffer = scratch;
        toImage.dstImage = d->m_Image;
        toImage.dstImageLayout = d->m_Layouts[dMip + dLayer * d->m_Mips];
        toImage.regionCount = 1;
        toImage.pRegions = &up;
        vkCmdCopyBufferToImage2( m_Cmd, &toImage );
    }

    // ---- Debug labels ---------------------------------------------------------------------------

    void CommandListImpl::BeginEvent( const wchar_t* wide, UINT wideLength, const char* narrow ) {
        const uint32_t slot = m_Device->BeginScopeMarker( m_Cmd, wide );
        if ( m_LabelDepth < kMaxMarkerDepth ) m_MarkerSlots[m_LabelDepth] = slot;
        ++m_LabelDepth;
        if ( !m_Device->VkCaps().DebugUtils ) return;
        char buffer[128];
        if ( !narrow ) {
            const int n = wide ? WideCharToMultiByte( CP_UTF8, 0, wide, static_cast<int>( wideLength ), buffer, sizeof( buffer ) - 1, nullptr, nullptr ) : 0;
            buffer[std::max( 0, n )] = '\0';
            narrow = buffer;
        }
        VkDebugUtilsLabelEXT label = { VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
        label.pLabelName = narrow;
        vkCmdBeginDebugUtilsLabelEXT( m_Cmd, &label );
    }

    void CommandListImpl::EndEvent() {
        if ( m_LabelDepth == 0 ) return;   // opened in a list that was closed since
        --m_LabelDepth;
        if ( m_LabelDepth < kMaxMarkerDepth ) m_Device->EndScopeMarker( m_Cmd, m_MarkerSlots[m_LabelDepth] );
        if ( m_Device->VkCaps().DebugUtils ) vkCmdEndDebugUtilsLabelEXT( m_Cmd );
    }
}
