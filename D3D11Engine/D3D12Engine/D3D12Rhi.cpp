#include "../pch.h"
#include "D3D12Rhi.h"
#include "../AddressSpace.h"
#include "../RHI/PipelineCompileGate.h"
#include "D3D12Device.h"
#include "D3D12Barrier.h"
#include "D3D12ResourceCreate.h"
#include "D3D12StateCache.h"
#include "D3D12TracyDebug.h"
#include "D3D12EngineCommon.h"
#include "GpuMemoryReport.h"
#include "../Toolbox.h"
#include "../RHI/ShaderNames.h"
#include "../RHI/GpuDebug.h"
#include <d3dx12_barriers.h>

#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
    /** Live resources and heaps for GpuMemoryReport::Write; only filled with -D3D12MEMLOG. */
    struct LiveMemory {
        std::mutex Mutex;
        std::unordered_map<ID3D12Pageable*, D3D12_HEAP_TYPE> Objects;
        ComPtr<IDXGIAdapter3> Adapter;
        void Add( ID3D12Pageable* object, D3D12_HEAP_TYPE heap ) {
            std::lock_guard lock( Mutex );
            Objects[object] = heap;
        }
        void Remove( ID3D12Pageable* object ) {
            std::lock_guard lock( Mutex );
            Objects.erase( object );
        }
    };
    LiveMemory g_LiveMemory;

    // ---- Simple wrappers ------------------------------------------------------------------------

    class ResourceImpl final : public Rhi::Resource {
    public:
        ResourceImpl( ComPtr<ID3D12Resource> resource, ComPtr<D3D12MA::Allocation> allocation )
            : m_Resource( std::move( resource ) ), m_Allocation( std::move( allocation ) ) {}
        // The resource goes before the allocation that owns its memory.
        ~ResourceImpl() override {
            if ( GpuDebug::D3D12MemLog() ) g_LiveMemory.Remove( m_Resource.Get() );
            m_Resource.Reset();
            m_Allocation.Reset();
        }

        D3D12_RESOURCE_DESC GetDesc() const override { return m_Resource->GetDesc(); }
        D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const override { return m_Resource->GetGPUVirtualAddress(); }
        HRESULT Map( UINT subresource, const D3D12_RANGE* readRange, void** data ) override {
            return m_Resource->Map( subresource, readRange, data );
        }
        void Unmap( UINT subresource, const D3D12_RANGE* writtenRange ) override { m_Resource->Unmap( subresource, writtenRange ); }
        void SetName( LPCWSTR name ) override { m_Resource->SetName( name ); }
        void SetNameA( const char* name, UINT length ) override {
            m_Resource->SetPrivateData( WKPDID_D3DDebugObjectName, length, name );
        }

        ComPtr<ID3D12Resource> m_Resource;
        ComPtr<D3D12MA::Allocation> m_Allocation;
        /** Placed render target / depth texture not yet initialised: an async clear can't do that (legacy clear first). */
        std::atomic<bool> m_RasterInitPending{ false };
    };

    class DescriptorHeapImpl final : public Rhi::DescriptorHeap {
    public:
        explicit DescriptorHeapImpl( ComPtr<ID3D12DescriptorHeap> heap ) : m_Heap( std::move( heap ) ) {}
        D3D12_DESCRIPTOR_HEAP_DESC GetDesc() const override { return m_Heap->GetDesc(); }
        D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandleForHeapStart() const override { return m_Heap->GetCPUDescriptorHandleForHeapStart(); }
        D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandleForHeapStart() const override { return m_Heap->GetGPUDescriptorHandleForHeapStart(); }
        void SetName( LPCWSTR name ) override { m_Heap->SetName( name ); }
        ComPtr<ID3D12DescriptorHeap> m_Heap;
    };

    template <typename Base, typename NativeT>
    class NativeObject final : public Base {
    public:
        explicit NativeObject( ComPtr<NativeT> native ) : m_Native( std::move( native ) ) {}
        void SetName( LPCWSTR name ) override { m_Native->SetName( name ); }
        ComPtr<NativeT> m_Native;
    };
    using RootSignatureImpl = NativeObject<Rhi::RootSignature, ID3D12RootSignature>;

    class PipelineStateImpl final : public Rhi::PipelineState {
    public:
        explicit PipelineStateImpl( ComPtr<ID3D12PipelineState> native, ID3D12RootSignature* rootSig )
            : m_Native( std::move( native ) ), m_RootSig( rootSig ) {}
        void SetName( LPCWSTR name ) override { m_Native->SetName( name ); }
        ComPtr<ID3D12PipelineState> m_Native;
        ComPtr<ID3D12RootSignature> m_RootSig;   // what it was built against (debug builds check draws against it)
    };

#ifdef DEBUG_D3D11
    std::string DebugNameOf( ID3D12Object* object ) {
        wchar_t name[128] = {};
        UINT size = sizeof( name ) - sizeof( wchar_t );
        if ( !object || FAILED( object->GetPrivateData( WKPDID_D3DDebugObjectNameW, &size, name ) ) ) return "?";
        return Toolbox::ToMultiByte( name );
    }

    /** Debug builds: names the PSO / root-signature pair behind debug-layer error #201, once per PSO. */
    void CheckDrawRootSignature( const PipelineStateImpl* pso, ID3D12RootSignature* bound, void* caller ) {
        if ( !pso || pso->m_RootSig.Get() == bound ) return;
        static std::mutex mutex;
        static std::unordered_set<const void*> reported;
        std::lock_guard lock( mutex );
        if ( !reported.insert( pso ).second ) return;
        HMODULE module = nullptr;
        GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCSTR>( caller ), &module );
        Logging::Err( "D3D12: draw with a PSO built on root signature '{}' ({}) while '{}' ({}) is bound; caller ddraw.dll+0x{:x}",
            DebugNameOf( pso->m_RootSig.Get() ), static_cast<const void*>( pso->m_RootSig.Get() ), DebugNameOf( bound ),
            static_cast<const void*>( bound ), reinterpret_cast<uintptr_t>( caller ) - reinterpret_cast<uintptr_t>( module ) );
    }
#endif
    using CommandSignatureImpl = NativeObject<Rhi::CommandSignature, ID3D12CommandSignature>;
    using HeapImpl = NativeObject<Rhi::Heap, ID3D12Heap>;

    class FenceImpl final : public Rhi::Fence {
    public:
        explicit FenceImpl( ComPtr<ID3D12Fence> fence ) : m_Fence( std::move( fence ) ) {}
        UINT64 GetCompletedValue() const override { return m_Fence->GetCompletedValue(); }
        HRESULT SetEventOnCompletion( UINT64 value, HANDLE event ) override { return m_Fence->SetEventOnCompletion( value, event ); }
        void SetName( LPCWSTR name ) override { m_Fence->SetName( name ); }
        ComPtr<ID3D12Fence> m_Fence;
    };

    class CommandAllocatorImpl final : public Rhi::CommandAllocator {
    public:
        CommandAllocatorImpl( ComPtr<ID3D12CommandAllocator> allocator, ID3D12Device* fenceBarrierDevice )
            : m_Allocator( std::move( allocator ) ), m_FenceDevice( fenceBarrierDevice ) {}
        HRESULT Reset() override {
            m_NextScopedFence = 0;   // everything recorded from this allocator has completed
            return m_Allocator->Reset();
        }
        void SetName( LPCWSTR name ) override { m_Allocator->SetName( name ); }

        /** A command-list scoped fence for one recording; free again after the next Reset(). Null when exhausted. */
        ID3D12Fence* AcquireScopedFence( UINT64*& value ) {
            if ( !m_FenceDevice || m_NextScopedFence >= kMaxScopedFences ) return nullptr;
            ScopedFence& f = m_ScopedFences[m_NextScopedFence];
            if ( !f.Fence && FAILED( m_FenceDevice->CreateFence( 0, D3D12_FENCE_FLAG_ALLOW_COMMAND_LIST_BARRIERS,
                IID_PPV_ARGS( f.Fence.GetAddressOf() ) ) ) ) return nullptr;
            ++m_NextScopedFence;
            value = &f.Value;
            return f.Fence.Get();
        }

        ComPtr<ID3D12CommandAllocator> m_Allocator;
    private:
        // One per list recording since the last Reset: a fence still used by an in-flight recording must not be signalled.
        static constexpr UINT kMaxScopedFences = 8;
        struct ScopedFence { ComPtr<ID3D12Fence> Fence; UINT64 Value = 0; };
        ID3D12Device* m_FenceDevice;   // null without fence barriers
        ScopedFence m_ScopedFences[kMaxScopedFences];
        UINT m_NextScopedFence = 0;
    };

    ID3D12Resource* N( Rhi::Resource* r ) { return r ? static_cast<ResourceImpl*>( r )->m_Resource.Get() : nullptr; }

    class QueryHeapImpl final : public Rhi::QueryHeap {
    public:
        explicit QueryHeapImpl( ComPtr<ID3D12QueryHeap> heap ) : m_Heap( std::move( heap ) ) {}
        ComPtr<ID3D12QueryHeap> m_Heap;
    };

    // ---- Command list ---------------------------------------------------------------------------

    class CommandListImpl final : public Rhi::CommandList {
    public:
        CommandListImpl( ComPtr<ID3D12GraphicsCommandList> list, CommandAllocatorImpl* allocator, const Rhi::Caps& caps, ID3D12DescriptorHeap* samplerHeap )
            : m_List( std::move( list ) ), m_SamplerHeap( samplerHeap ), m_Allocator( allocator ) {
            if ( caps.EnhancedBarriers ) m_List.As( &m_List7 );   // stays null on a runtime without the interface
            if ( caps.RayQuery ) m_List.As( &m_List4 );
            if ( caps.AsyncClears ) m_List.As( &m_List12 );
            if ( caps.FenceBarriers ) m_List.As( &m_List11 );
            if ( !GpuDebug::D3D12GbvPasses().empty() || !GpuDebug::D3D12GbvSkips().empty() ) m_List.As( &m_GbvDebug );   // null without the debug layer
        }

        HRESULT Close() override {
            for ( UINT i = 0; i < m_SplitCount; ++i ) WaitSplit( m_Splits[i] );   // nothing may stay half-transitioned
            m_SplitCount = 0;
            for ( UINT i = 0; i < m_InitCount; ++i ) m_Inited[i]->m_RasterInitPending.store( false, std::memory_order_relaxed );
            m_InitCount = 0;
            return m_List->Close();
        }
        HRESULT Reset( Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState ) override {
            m_Pso = static_cast<PipelineStateImpl*>( initialState );
            m_GfxRootSig = nullptr;
            m_Allocator = static_cast<CommandAllocatorImpl*>( allocator );
            m_SplitFence = nullptr;
            m_SplitFenceValue = nullptr;
            m_SplitFenceTried = false;
            m_SplitCount = 0;
            m_InitCount = 0;
            m_BoundRtvCount = 0;
            m_BoundDsv = 0;
            const HRESULT hr = m_List->Reset( D3D12Rhi::Native( allocator ), D3D12Rhi::Native( initialState ) );
            if ( m_GbvDebug ) {
                m_GbvScopes.clear();
                m_GbvSelectedDepth = 0;
                SetGbvPatchMode( !GpuDebug::D3D12GbvSkips().empty() );   // -GBVSKIP: validated until a skipped scope opens
            }
            return hr;
        }
        void SetName( LPCWSTR name ) override { m_List->SetName( name ); }

        void SetPipelineState( Rhi::PipelineState* pso ) override {
            m_Pso = static_cast<PipelineStateImpl*>( pso );
            m_List->SetPipelineState( D3D12Rhi::Native( pso ) );
        }
        void SetGraphicsRootSignature( Rhi::RootSignature* rs ) override {
            m_GfxRootSig = D3D12Rhi::Native( rs );
            m_List->SetGraphicsRootSignature( m_GfxRootSig );
        }
        void SetComputeRootSignature( Rhi::RootSignature* rs ) override { m_List->SetComputeRootSignature( D3D12Rhi::Native( rs ) ); }
        void SetDescriptorHeaps( UINT numHeaps, Rhi::DescriptorHeap* const* heaps ) override {
            ID3D12DescriptorHeap* native[2] = {};
            numHeaps = std::min<UINT>( numHeaps, 1 );   // CBV_SRV_UAV; the material sampler's heap goes with it
            for ( UINT i = 0; i < numHeaps; ++i ) native[i] = D3D12Rhi::Native( heaps[i] );
            native[numHeaps++] = m_SamplerHeap;
            m_List->SetDescriptorHeaps( numHeaps, native );
        }
        void IASetPrimitiveTopology( D3D12_PRIMITIVE_TOPOLOGY topology ) override { m_List->IASetPrimitiveTopology( topology ); }
        void RSSetViewports( UINT num, const D3D12_VIEWPORT* viewports ) override { m_List->RSSetViewports( num, viewports ); }
        void RSSetScissorRects( UINT num, const D3D12_RECT* rects ) override { m_List->RSSetScissorRects( num, rects ); }
        void OMSetRenderTargets( UINT numRTs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv ) override {
            m_List->OMSetRenderTargets( numRTs, rtvs, single, dsv );
            // What a ClearBound* call clears; a handle range is not tracked (those clears take the legacy path).
            m_BoundRtvCount = single ? 0 : std::min<UINT>( numRTs, 8 );
            for ( UINT i = 0; i < m_BoundRtvCount; ++i ) m_BoundRtvs[i] = rtvs[i].ptr;
            m_BoundDsv = dsv ? dsv->ptr : 0;
        }
        void IASetIndexBuffer( const D3D12_INDEX_BUFFER_VIEW* view ) override { m_List->IASetIndexBuffer( view ); }
        void IASetVertexBuffers( UINT startSlot, UINT numViews, const D3D12_VERTEX_BUFFER_VIEW* views ) override {
            m_List->IASetVertexBuffers( startSlot, numViews, views );
        }

        void SetGraphicsRoot32BitConstants( UINT param, UINT num, const void* data, UINT destOffset ) override {
            m_List->SetGraphicsRoot32BitConstants( param, num, data, destOffset );
        }
        void SetComputeRoot32BitConstants( UINT param, UINT num, const void* data, UINT destOffset ) override {
            m_List->SetComputeRoot32BitConstants( param, num, data, destOffset );
        }
        void SetGraphicsRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE handle ) override { m_List->SetGraphicsRootDescriptorTable( param, handle ); }
        void SetComputeRootDescriptorTable( UINT param, D3D12_GPU_DESCRIPTOR_HANDLE handle ) override { m_List->SetComputeRootDescriptorTable( param, handle ); }
        void SetGraphicsRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { m_List->SetGraphicsRootConstantBufferView( param, a ); }
        void SetComputeRootConstantBufferView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { m_List->SetComputeRootConstantBufferView( param, a ); }
        void SetGraphicsRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { m_List->SetGraphicsRootShaderResourceView( param, a ); }
        void SetComputeRootShaderResourceView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { m_List->SetComputeRootShaderResourceView( param, a ); }
        void SetComputeRootUnorderedAccessView( UINT param, D3D12_GPU_VIRTUAL_ADDRESS a ) override { m_List->SetComputeRootUnorderedAccessView( param, a ); }

        void TransitionBarriers( const Rhi::ResourceTransition* transitions, UINT count ) override {
            // Converted in stack chunks; D3D12Barriers re-chunks to its own batch size internally.
            constexpr UINT kChunk = 64;
            D3D12NativeTransition native[kChunk];
            for ( UINT offset = 0; offset < count; offset += kChunk ) {
                const UINT n = std::min( count - offset, kChunk );
                for ( UINT i = 0; i < n; ++i ) {
                    const Rhi::ResourceTransition& t = transitions[offset + i];
                    native[i] = { N( t.Resource ), t.Before, t.After, t.Subresource, t.SyncBefore, t.SyncAfter };
                }
                if ( n == 1 ) {
                    const D3D12NativeTransition& t = native[0];
                    D3D12Barriers::Transition( m_List.Get(), m_List7.Get(), t.Resource, t.Before, t.After, t.Subresource, t.SyncBefore, t.SyncAfter );
                } else {
                    D3D12Barriers::Transitions( m_List.Get(), m_List7.Get(), native, n );
                }
            }
        }
        void UAVBarriers( Rhi::Resource* const* resources, UINT count, D3D12_BARRIER_SYNC syncHint ) override {
            constexpr UINT kChunk = 64;
            ID3D12Resource* native[kChunk];
            for ( UINT offset = 0; offset < count; offset += kChunk ) {
                const UINT n = std::min( count - offset, kChunk );
                for ( UINT i = 0; i < n; ++i ) native[i] = N( resources[offset + i] );
                if ( n == 1 ) D3D12Barriers::UAV( m_List.Get(), m_List7.Get(), native[0], syncHint );
                else D3D12Barriers::UAVs( m_List.Get(), m_List7.Get(), native, n, syncHint );
            }
        }
        void AliasingBarrier( Rhi::Resource* before, D3D12_RESOURCE_STATES beforeState, Rhi::Resource* after ) override {
            D3D12Barriers::Aliasing( m_List.Get(), m_List7.Get(), N( before ), beforeState, N( after ) );
            if ( after ) static_cast<ResourceImpl*>( after )->m_RasterInitPending.store( false, std::memory_order_relaxed );   // discarded
        }

        uint32_t BeginTransitions( const Rhi::ResourceTransition* transitions, UINT count ) override {
            if ( !m_List11 || count == 0 || count > kMaxSplitBarriers || m_SplitCount == kMaxSplits || !SplitFence() ) {
                TransitionBarriers( transitions, count );
                return 0;
            }
            D3D12NativeTransition native[kMaxSplitBarriers];
            for ( UINT i = 0; i < count; ++i ) {
                const Rhi::ResourceTransition& t = transitions[i];
                native[i] = { N( t.Resource ), t.Before, t.After, t.Subresource, t.SyncBefore, t.SyncAfter };
            }
            Split& split = m_Splits[m_SplitCount];
            D3D12_TEXTURE_BARRIER signalTex[kMaxSplitBarriers];
            D3D12_BUFFER_BARRIER signalBuf[kMaxSplitBarriers];
            if ( !D3D12Barriers::BuildSplit( native, count, signalTex, split.Tex, split.NumTex, signalBuf, split.Buf, split.NumBuf ) ) {
                TransitionBarriers( transitions, count );
                return 0;
            }
            D3D12_BARRIER_GROUP groups[2];
            UINT numGroups = 0;
            if ( split.NumTex ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( split.NumTex, signalTex );
            if ( split.NumBuf ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( split.NumBuf, signalBuf );
            split.Value = ++*m_SplitFenceValue;
            m_List11->SignalBarrier( numGroups, groups, m_SplitFence, split.Value );
            split.Token = ++m_SplitTokens ? m_SplitTokens : ++m_SplitTokens;   // never 0
            ++m_SplitCount;
            return split.Token;
        }
        void FinishTransitions( uint32_t token ) override {
            for ( UINT i = 0; i < m_SplitCount; ++i ) {
                if ( m_Splits[i].Token != token ) continue;
                WaitSplit( m_Splits[i] );
                m_Splits[i] = m_Splits[--m_SplitCount];
                return;
            }
        }

        void DrawInstanced( UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance ) override {
#ifdef DEBUG_D3D11
            CheckDrawRootSignature( m_Pso, m_GfxRootSig, _ReturnAddress() );
#endif
            m_List->DrawInstanced( vertexCount, instanceCount, startVertex, startInstance );
        }
        void DrawIndexedInstanced( UINT indexCount, UINT instanceCount, UINT startIndex, INT baseVertex, UINT startInstance ) override {
#ifdef DEBUG_D3D11
            CheckDrawRootSignature( m_Pso, m_GfxRootSig, _ReturnAddress() );
#endif
            m_List->DrawIndexedInstanced( indexCount, instanceCount, startIndex, baseVertex, startInstance );
        }
        void Dispatch( UINT x, UINT y, UINT z ) override { m_List->Dispatch( x, y, z ); }
        void ExecuteIndirect( Rhi::CommandSignature* sig, UINT maxCount, Rhi::Resource* args, UINT64 argOffset,
            Rhi::Resource* count, UINT64 countOffset ) override {
            m_List->ExecuteIndirect( D3D12Rhi::Native( sig ), maxCount, N( args ), argOffset, N( count ), countOffset );
        }

        void ClearRenderTargetView( D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4], UINT numRects, const D3D12_RECT* rects ) override {
            m_List->ClearRenderTargetView( rtv, color, numRects, rects );
        }
        void ClearDepthStencilView( D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
            UINT numRects, const D3D12_RECT* rects ) override {
            m_List->ClearDepthStencilView( dsv, flags, depth, stencil, numRects, rects );
        }
        void ClearBoundRenderTargets( UINT count, const Rhi::BoundRenderTargetClear* clears ) override {
            UINT mask = 0;
            D3D12_CLEAR_DATA values[8] = {};
            for ( UINT i = 0; i < count; ++i ) {
                const Rhi::BoundRenderTargetClear& c = clears[i];
                if ( m_List12 && c.Slot < m_BoundRtvCount && m_BoundRtvs[c.Slot] == c.Rtv.ptr && !InitPending( c.Target ) ) {
                    mask |= 1u << c.Slot;
                    for ( int k = 0; k < 4; ++k ) {
                        if ( c.Integer ) values[c.Slot].Uints[k] = static_cast<UINT>( std::max( 0.0f, c.Color[k] ) );
                        else values[c.Slot].Floats[k] = c.Color[k];
                    }
                } else {
                    m_List->ClearRenderTargetView( c.Rtv, c.Color, 0, nullptr );
                    Inited( c.Target );
                }
            }
            if ( mask ) m_List12->ClearBoundRenderTargetViews( mask, values, nullptr, nullptr );
        }
        void ClearBoundDepthStencil( Rhi::Resource* target, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth,
            UINT8 stencil, UINT numRegions, const D3D12_BOX* regions ) override {
            if ( CanClearBoundDepthSlices( target, dsv ) ) {
                m_List12->ClearBoundDepthStencilView( flags, depth, stencil, numRegions, numRegions ? regions : nullptr );
                return;
            }
            Rhi::CommandList::ClearBoundDepthStencil( target, dsv, flags, depth, stencil, numRegions, regions );
            Inited( target );
        }
        bool CanClearBoundDepthSlices( Rhi::Resource* target, D3D12_CPU_DESCRIPTOR_HANDLE dsv ) const override {
            return m_List12 && dsv.ptr && m_BoundDsv == dsv.ptr && !InitPending( target );
        }
        void DiscardResource( Rhi::Resource* resource ) override { m_List->DiscardResource( N( resource ), nullptr ); }
        void CopyResource( Rhi::Resource* dst, Rhi::Resource* src ) override { m_List->CopyResource( N( dst ), N( src ) ); }
        void CopyBufferRegion( Rhi::Resource* dst, UINT64 dstOffset, Rhi::Resource* src, UINT64 srcOffset, UINT64 bytes ) override {
            m_List->CopyBufferRegion( N( dst ), dstOffset, N( src ), srcOffset, bytes );
        }
        void CopyTextureRegion( const Rhi::TextureCopyLocation* dst, UINT dstX, UINT dstY, UINT dstZ,
            const Rhi::TextureCopyLocation* src, const D3D12_BOX* srcBox ) override {
            auto toNative = []( const Rhi::TextureCopyLocation& l ) {
                D3D12_TEXTURE_COPY_LOCATION n = {};
                n.pResource = N( l.pResource );
                n.Type = l.Type;
                if ( l.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ) n.PlacedFootprint = l.PlacedFootprint;
                else n.SubresourceIndex = l.SubresourceIndex;
                return n;
            };
            const D3D12_TEXTURE_COPY_LOCATION d = toNative( *dst ), s = toNative( *src );
            m_List->CopyTextureRegion( &d, dstX, dstY, dstZ, &s, srcBox );
        }

        void BeginEvent( const wchar_t* wide, UINT wideLength, const char* ) override {
            BeginDXMarker( m_List.Get(), wide, wideLength );
            if ( m_GbvDebug ) {
                if ( GpuDebug::TakeGbvSkipScope( wide, wideLength ) ) Logging::Wrn( "D3D12: {}", std::filesystem::path( std::wstring( wide, wideLength ) ).string() );
                const bool skips = !GpuDebug::D3D12GbvSkips().empty();
                const bool selected = GpuDebug::ScopeMatches( skips ? GpuDebug::D3D12GbvSkips() : GpuDebug::D3D12GbvPasses(), wide, wideLength );
                m_GbvScopes.push_back( selected );
                if ( selected && m_GbvSelectedDepth++ == 0 ) SetGbvPatchMode( !skips );
                if ( selected && skips ) LogUnpatched( wide, wideLength );
            }
        }
        void EndEvent() override {
            EndDXMarker( m_List.Get() );
            if ( m_GbvDebug && !m_GbvScopes.empty() ) {   // a scope opened on an earlier recording is not ours
                const bool selected = m_GbvScopes.back();
                m_GbvScopes.pop_back();
                if ( selected && m_GbvSelectedDepth > 0 && --m_GbvSelectedDepth == 0 ) SetGbvPatchMode( !GpuDebug::D3D12GbvSkips().empty() );
            }
        }
        /** Each scope -GBVSKIP leaves unvalidated, once. */
        static void LogUnpatched( const wchar_t* wide, UINT length ) {
            static std::mutex mutex;
            static std::set<std::wstring> seen;
            std::lock_guard lock( mutex );
            if ( const auto [it, added] = seen.emplace( wide, length ); added )
                Logging::Wrn( "D3D12: -GBVSKIP: scope {} runs with unpatched shaders.", std::filesystem::path( *it ).string() );
        }
        /** -D3D12GBVPASSES: draws and dispatches recorded inside a selected scope are validated, the rest are not. */
        void SetGbvPatchMode( bool selected ) {
            D3D12_DEBUG_COMMAND_LIST_GPU_BASED_VALIDATION_SETTINGS settings = {};
            settings.ShaderPatchMode = !selected ? D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_NONE
                : GpuDebug::D3D12GbvFull() ? D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_GUARDED_VALIDATION
                : D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_UNGUARDED_VALIDATION;
            m_GbvDebug->SetDebugParameter( D3D12_DEBUG_COMMAND_LIST_PARAMETER_GPU_BASED_VALIDATION_SETTINGS, &settings, sizeof( settings ) );
        }

        bool IsDirect() const override { return m_List->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT; }
        void WriteTimestamp( Rhi::QueryHeap* heap, UINT index ) override {
            m_List->EndQuery( static_cast<QueryHeapImpl*>( heap )->m_Heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index );
        }
        void ResolveTimestamps( Rhi::QueryHeap* heap, UINT first, UINT count, Rhi::Resource* dst, UINT64 dstOffset ) override {
            m_List->ResolveQueryData( static_cast<QueryHeapImpl*>( heap )->m_Heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, count, N( dst ), dstOffset );
        }

        void BuildRaytracingAccelerationStructure( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& desc,
            UINT numPostbuildInfo, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postbuildInfo ) override {
            if ( m_List4 ) m_List4->BuildRaytracingAccelerationStructure( &desc, numPostbuildInfo, postbuildInfo );
        }
        void CopyRaytracingAccelerationStructure( D3D12_GPU_VIRTUAL_ADDRESS dst, D3D12_GPU_VIRTUAL_ADDRESS src,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode ) override {
            if ( m_List4 ) m_List4->CopyRaytracingAccelerationStructure( dst, src, mode );
        }
        void AccelerationStructureBarrier() override {
            if ( m_List7 ) {
                // Builds and copies write through AS_WRITE; the next build or ray query (compute or the
                // transparent pixel shaders) reads through AS_READ.
                D3D12_GLOBAL_BARRIER barrier = {};
                barrier.SyncBefore = D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE
                    | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE;
                barrier.SyncAfter = D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE
                    | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_ALL_SHADING;
                barrier.AccessBefore = D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
                barrier.AccessAfter = D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ;
                D3D12_BARRIER_GROUP group = {};
                group.Type = D3D12_BARRIER_TYPE_GLOBAL;
                group.NumBarriers = 1;
                group.pGlobalBarriers = &barrier;
                m_List7->Barrier( 1, &group );
                return;
            }
            D3D12_RESOURCE_BARRIER barrier = {};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            m_List->ResourceBarrier( 1, &barrier );
        }

        ComPtr<ID3D12GraphicsCommandList> m_List;
        ID3D12DescriptorHeap* m_SamplerHeap;   // the device's
        PipelineStateImpl* m_Pso = nullptr;             // last bound, for the debug root-signature check
        ID3D12RootSignature* m_GfxRootSig = nullptr;
        ComPtr<ID3D12GraphicsCommandList7> m_List7;   // non-null only with enhanced barriers
        ComPtr<ID3D12DebugCommandList1> m_GbvDebug;      // non-null only with -D3D12GBVPASSES and the debug layer
        std::vector<bool> m_GbvScopes;                   // per open scope: selected by -D3D12GBVPASSES
        UINT m_GbvSelectedDepth = 0;
        ComPtr<ID3D12GraphicsCommandList4> m_List4;   // non-null only with ray queries
        ComPtr<ID3D12GraphicsCommandList12> m_List12; // non-null only with native async clears
        ComPtr<ID3D12GraphicsCommandList11> m_List11; // non-null only with fence barriers

    private:
        bool InitPending( Rhi::Resource* r ) const {
            return r && static_cast<ResourceImpl*>( r )->m_RasterInitPending.load( std::memory_order_relaxed );
        }
        /** A legacy clear initialised `r`; every view of it may be cleared the legacy way until this list closes. */
        void Inited( Rhi::Resource* r ) {
            if ( !InitPending( r ) || m_InitCount == kMaxInited ) return;
            for ( UINT i = 0; i < m_InitCount; ++i ) if ( m_Inited[i] == r ) return;
            m_Inited[m_InitCount++] = static_cast<ResourceImpl*>( r );
        }
        ID3D12Fence* SplitFence() {
            if ( !m_SplitFenceTried && m_Allocator ) {
                m_SplitFenceTried = true;
                m_SplitFence = m_Allocator->AcquireScopedFence( m_SplitFenceValue );
            }
            return m_SplitFence;
        }

        static constexpr UINT kMaxSplitBarriers = 16;
        static constexpr UINT kMaxSplits = 4;
        struct Split {
            uint32_t Token = 0;
            UINT64 Value = 0;
            D3D12_TEXTURE_BARRIER Tex[kMaxSplitBarriers];
            D3D12_BUFFER_BARRIER Buf[kMaxSplitBarriers];
            UINT NumTex = 0;
            UINT NumBuf = 0;
        };
        void WaitSplit( const Split& split ) {
            D3D12_BARRIER_GROUP groups[2];
            UINT numGroups = 0;
            if ( split.NumTex ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( split.NumTex, split.Tex );
            if ( split.NumBuf ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( split.NumBuf, split.Buf );
            ID3D12Fence* fence = m_SplitFence;
            m_List11->WaitBarrier( numGroups, groups, 1, &fence, &split.Value );
        }

        CommandAllocatorImpl* m_Allocator = nullptr;    // of the current recording
        ID3D12Fence* m_SplitFence = nullptr;            // the recording's scoped fence (owned by m_Allocator)
        UINT64* m_SplitFenceValue = nullptr;
        bool m_SplitFenceTried = false;
        Split m_Splits[kMaxSplits];
        UINT m_SplitCount = 0;
        uint32_t m_SplitTokens = 0;
        SIZE_T m_BoundRtvs[8] = {};
        UINT m_BoundRtvCount = 0;
        SIZE_T m_BoundDsv = 0;
        static constexpr UINT kMaxInited = 16;
        ResourceImpl* m_Inited[kMaxInited] = {};        // alive until Close: in-flight resources are released late
        UINT m_InitCount = 0;
    };

    // ---- Memory telemetry counters (-D3D12MEMLOG; untouched otherwise) --------------------------

    struct MemLogCounters {
        bool On = false;
        std::atomic<uint32_t> Submits{ 0 };
        std::atomic<uint32_t> CommandLists{ 0 };
        std::atomic<uint32_t> Allocators{ 0 };
        std::atomic<uint32_t> SlowestSubmitUs{ 0 };   // longest ExecuteCommandLists call: GBV does its patching there
    };
    MemLogCounters g_MemLog;

    // ---- Queue ----------------------------------------------------------------------------------

    class CommandQueueImpl final : public Rhi::CommandQueue {
    public:
        explicit CommandQueueImpl( ID3D12CommandQueue* queue ) : m_Queue( queue ) {}
        void ExecuteCommandLists( UINT count, Rhi::CommandList* const* lists ) override {
            constexpr UINT kMaxLists = 16;
            ID3D12CommandList* native[kMaxLists];
            LARGE_INTEGER start = {};
            if ( g_MemLog.On ) QueryPerformanceCounter( &start );
            for ( UINT offset = 0; offset < count; offset += kMaxLists ) {
                const UINT n = std::min( count - offset, kMaxLists );
                for ( UINT i = 0; i < n; ++i ) native[i] = D3D12Rhi::Native( lists[offset + i] );
                m_Queue->ExecuteCommandLists( n, native );
            }
            if ( g_MemLog.On ) {
                LARGE_INTEGER end = {}, freq = {};
                QueryPerformanceCounter( &end );
                QueryPerformanceFrequency( &freq );
                const uint32_t us = static_cast<uint32_t>( ( end.QuadPart - start.QuadPart ) * 1000000 / freq.QuadPart );
                g_MemLog.Submits.fetch_add( 1, std::memory_order_relaxed );
                uint32_t prev = g_MemLog.SlowestSubmitUs.load( std::memory_order_relaxed );
                while ( us > prev && !g_MemLog.SlowestSubmitUs.compare_exchange_weak( prev, us, std::memory_order_relaxed ) ) {}
            }
        }
        HRESULT Signal( Rhi::Fence* fence, UINT64 value ) override { return m_Queue->Signal( D3D12Rhi::Native( fence ), value ); }
        HRESULT Wait( Rhi::Fence* fence, UINT64 value ) override { return m_Queue->Wait( D3D12Rhi::Native( fence ), value ); }
        void UpdateTileMappings( Rhi::Resource* resource, UINT numRegions, const D3D12_TILED_RESOURCE_COORDINATE* coords,
            const D3D12_TILE_REGION_SIZE* sizes, Rhi::Heap* heap, UINT numRanges, const D3D12_TILE_RANGE_FLAGS* rangeFlags,
            const UINT* heapStartOffsets, const UINT* rangeTileCounts ) override {
            m_Queue->UpdateTileMappings( D3D12Rhi::Native( resource ), numRegions, coords, sizes, heap ? D3D12Rhi::Native( heap ) : nullptr,
                numRanges, rangeFlags, heapStartOffsets, rangeTileCounts, D3D12_TILE_MAPPING_FLAG_NONE );
        }
        void SetName( LPCWSTR name ) override { m_Queue->SetName( name ); }
        ID3D12CommandQueue* m_Queue;   // owned by D3D12Device
    };

    // ---- Swapchain ------------------------------------------------------------------------------

    class SwapchainImpl final : public Rhi::Swapchain {
    public:
        explicit SwapchainImpl( ComPtr<IDXGISwapChain3> swapchain ) : m_Swapchain( std::move( swapchain ) ) {}
        HRESULT GetBuffer( UINT index, Rhi::Resource** outBuffer ) override {
            ComPtr<ID3D12Resource> buffer;
            const HRESULT hr = m_Swapchain->GetBuffer( index, IID_PPV_ARGS( buffer.GetAddressOf() ) );
            if ( FAILED( hr ) ) return hr;
            *outBuffer = D3D12Rhi::WrapResource( buffer.Get() ).Detach();
            return S_OK;
        }
        UINT GetBufferCount() override {
            DXGI_SWAP_CHAIN_DESC1 desc = {};
            return SUCCEEDED( m_Swapchain->GetDesc1( &desc ) ) ? desc.BufferCount : 0;
        }
        UINT GetCurrentBackBufferIndex() override { return m_Swapchain->GetCurrentBackBufferIndex(); }
        HRESULT Present( UINT syncInterval, UINT flags ) override { return m_Swapchain->Present( syncInterval, flags ); }
        HRESULT ResizeBuffers( UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags ) override {
            return m_Swapchain->ResizeBuffers( count, width, height, format, flags );
        }
        HANDLE GetFrameLatencyWaitableObject() override { return m_Swapchain->GetFrameLatencyWaitableObject(); }
        HRESULT SetMaximumFrameLatency( UINT maxLatency ) override { return m_Swapchain->SetMaximumFrameLatency( maxLatency ); }
        void WaitForFrameLatency( DWORD ) override {}
        bool SetHdr10( const DXGI_HDR_METADATA_HDR10* metadata ) override {
            constexpr DXGI_COLOR_SPACE_TYPE kHdr10 = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            UINT support = 0;
            if ( FAILED( m_Swapchain->CheckColorSpaceSupport( kHdr10, &support ) )
                || !( support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT )
                || FAILED( m_Swapchain->SetColorSpace1( kHdr10 ) ) ) {
                return false;
            }
            // IDXGISwapChain4 is Windows 10 1703+; the colour space alone still works without it.
            ComPtr<IDXGISwapChain4> swapChain4;
            if ( metadata && SUCCEEDED( m_Swapchain.As( &swapChain4 ) ) ) {
                swapChain4->SetHDRMetaData( DXGI_HDR_METADATA_TYPE_HDR10, sizeof( *metadata ), const_cast<DXGI_HDR_METADATA_HDR10*>( metadata ) );
            }
            return true;
        }
        bool GetContainingOutputHdr( float& maxNits, float& minNits, float& maxFullFrameNits ) override {
            ComPtr<IDXGIOutput> output;
            ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 desc = {};
            if ( FAILED( m_Swapchain->GetContainingOutput( output.GetAddressOf() ) ) || FAILED( output.As( &output6 ) )
                || FAILED( output6->GetDesc1( &desc ) ) || desc.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ) {
                return false;
            }
            maxNits = desc.MaxLuminance;
            minNits = desc.MinLuminance;
            maxFullFrameNits = desc.MaxFullFrameLuminance;
            return true;
        }
        ComPtr<IDXGISwapChain3> m_Swapchain;
    };

    // ---- Root signature serialization -----------------------------------------------------------

    // Both serialize entry points are exported from the already-loaded d3d12.dll (we don't link d3d12.lib —
    // see D3D12Device.cpp). Resolved once for the process rather than per root signature.
    typedef HRESULT( WINAPI* PFN_SERIALIZE_ROOT_SIG )( const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob** );
    typedef HRESULT( WINAPI* PFN_SERIALIZE_VERSIONED_ROOT_SIG )( const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob** );

    HMODULE D3D12Module() {
        static HMODULE s_module = LoadLibraryA( "d3d12.dll" );
        return s_module;
    }

    PFN_SERIALIZE_ROOT_SIG SerializeRootSignatureProc() {
        static PFN_SERIALIZE_ROOT_SIG s_pfn = D3D12Module()
            ? reinterpret_cast<PFN_SERIALIZE_ROOT_SIG>( GetProcAddress( D3D12Module(), "D3D12SerializeRootSignature" ) )
            : nullptr;
        return s_pfn;
    }

    // Present since the 1.1 root signature was introduced (Win10 1511 / any Agility SDK d3d12.dll).
    // Absent only on a d3d12.dll old enough that 1.1 doesn't exist at all, which the version query
    // below independently reports as 1_0 — either check alone is enough to force the fallback.
    PFN_SERIALIZE_VERSIONED_ROOT_SIG SerializeVersionedRootSignatureProc() {
        static PFN_SERIALIZE_VERSIONED_ROOT_SIG s_pfn = D3D12Module()
            ? reinterpret_cast<PFN_SERIALIZE_VERSIONED_ROOT_SIG>( GetProcAddress( D3D12Module(), "D3D12SerializeVersionedRootSignature" ) )
            : nullptr;
        return s_pfn;
    }

    D3D_ROOT_SIGNATURE_VERSION QueryHighestRootSignatureVersion( ID3D12Device* device ) {
        D3D12_FEATURE_DATA_ROOT_SIGNATURE feature = {};
        feature.HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1_1;
        if ( !device || FAILED( D3D12CheckFeature( device, D3D12_FEATURE_ROOT_SIGNATURE, feature ) ) ) {
            // The query rejects the struct outright when the runtime predates 1.1.
            Logging::Inf( "D3D12: root signature 1.1 unavailable; falling back to 1.0 (all root parameters stay fully volatile — no descriptor/data preload)." );
            return D3D_ROOT_SIGNATURE_VERSION_1_0;
        }
        if ( feature.HighestVersion < D3D_ROOT_SIGNATURE_VERSION_1_1 )
            Logging::Inf( "D3D12: driver reports root signature 1.0 only; static-data promises will be dropped." );
        return feature.HighestVersion;
    }

    HRESULT SerializeRootSignature( const D3D12_ROOT_SIGNATURE_DESC1& desc1, bool useVersioned, const char* name,
        ComPtr<ID3DBlob>& outBlob ) {
        ComPtr<ID3DBlob> rsErr;
        HRESULT serializeHr = E_FAIL;
        if ( useVersioned ) {
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned = {};
            versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            versioned.Desc_1_1 = desc1;
            serializeHr = SerializeVersionedRootSignatureProc()( &versioned, outBlob.ReleaseAndGetAddressOf(), rsErr.GetAddressOf() );
            if ( FAILED( serializeHr ) ) {
                Logging::Wrn( "D3D12: root signature '{}' 1.1 serialize failed (flags 0x{:x}); retrying unversioned 1.0.",
                    name, static_cast<uint32_t>( desc1.Flags ) );
                if ( rsErr )
                    Logging::Wrn( "D3D12: root signature '{}' serialize error: {}", name, static_cast<const char*>( rsErr->GetBufferPointer() ) );
            }
        }

        // Unversioned 1.0 fallback — used both when 1.1 is unavailable and when its serializer rejected the
        // desc. The exported serializer lives in the *global* D3D12 state, which can be older than the Agility
        // core the device came from, and such a serializer rejects the whole desc over one unknown flag bit.
        // The parameter layout is always valid under 1.0 (1.1's promises only ever narrow it), the flags are
        // not, so the retry first keeps only the bits the original D3D12 release defined, then drops them all.
        if ( FAILED( serializeHr ) && SerializeRootSignatureProc() ) {
            std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
            std::vector<size_t> firstRange( desc1.NumParameters, 0 );
            for ( UINT i = 0; i < desc1.NumParameters; ++i ) {
                const D3D12_ROOT_PARAMETER1& p = desc1.pParameters[i];
                if ( p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ) continue;
                firstRange[i] = ranges.size();
                for ( UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r ) {
                    const D3D12_DESCRIPTOR_RANGE1& src = p.DescriptorTable.pDescriptorRanges[r];
                    D3D12_DESCRIPTOR_RANGE dst = {};
                    dst.RangeType = src.RangeType;
                    dst.NumDescriptors = src.NumDescriptors;
                    dst.BaseShaderRegister = src.BaseShaderRegister;
                    dst.RegisterSpace = src.RegisterSpace;
                    dst.OffsetInDescriptorsFromTableStart = src.OffsetInDescriptorsFromTableStart;
                    ranges.push_back( dst );
                }
            }
            std::vector<D3D12_ROOT_PARAMETER> params( desc1.NumParameters );
            for ( UINT i = 0; i < desc1.NumParameters; ++i ) {
                const D3D12_ROOT_PARAMETER1& src = desc1.pParameters[i];
                D3D12_ROOT_PARAMETER& dst = params[i];
                dst = {};
                dst.ParameterType = src.ParameterType;
                dst.ShaderVisibility = src.ShaderVisibility;
                switch ( src.ParameterType ) {
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                    dst.Constants = src.Constants;
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                    dst.DescriptorTable.NumDescriptorRanges = src.DescriptorTable.NumDescriptorRanges;
                    dst.DescriptorTable.pDescriptorRanges = src.DescriptorTable.NumDescriptorRanges ? &ranges[firstRange[i]] : nullptr;
                    break;
                default:   // CBV / SRV / UAV root descriptors; 1.0 is implicitly volatile
                    dst.Descriptor.ShaderRegister = src.Descriptor.ShaderRegister;
                    dst.Descriptor.RegisterSpace = src.Descriptor.RegisterSpace;
                    break;
                }
            }

            constexpr D3D12_ROOT_SIGNATURE_FLAGS legacyMask =
                D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                | D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS
                | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS
                | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS
                | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS
                | D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS
                | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;

            const D3D12_ROOT_SIGNATURE_FLAGS flags = desc1.Flags;
            const D3D12_ROOT_SIGNATURE_FLAGS attempts[] = { flags, flags & legacyMask, D3D12_ROOT_SIGNATURE_FLAG_NONE };
            D3D12_ROOT_SIGNATURE_FLAGS tried = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>( ~0u );   // no legal flag set
            for ( D3D12_ROOT_SIGNATURE_FLAGS attempt : attempts ) {
                if ( attempt == tried ) continue;   // identical to the previous try — nothing new to learn
                tried = attempt;

                D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
                rsDesc.NumParameters = desc1.NumParameters;
                rsDesc.pParameters = params.empty() ? nullptr : params.data();
                rsDesc.NumStaticSamplers = desc1.NumStaticSamplers;
                rsDesc.pStaticSamplers = desc1.pStaticSamplers;
                rsDesc.Flags = attempt;

                outBlob.Reset();
                rsErr.Reset();
                serializeHr = SerializeRootSignatureProc()( &rsDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                    outBlob.GetAddressOf(), rsErr.GetAddressOf() );
                if ( SUCCEEDED( serializeHr ) ) {
                    if ( attempt != flags ) {
                        // A layout that lost CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED still serializes, but any SM6.6
                        // ResourceDescriptorHeap[...] shader bound to it is rejected at PSO creation.
                        Logging::Wrn( "D3D12: root signature '{}' serialized as 1.0 with reduced flags 0x{:x} (dropped 0x{:x}) — this runtime's serializer is older than the flags requested.",
                            name, static_cast<uint32_t>( attempt ), static_cast<uint32_t>( flags & ~attempt ) );
                    } else if ( useVersioned ) {
                        Logging::Inf( "D3D12: root signature '{}' serialized as 1.0 (1.1 rejected it).", name );
                    }
                    break;
                }
                if ( rsErr )
                    Logging::Inf( "D3D12: root signature '{}' 1.0 serialize (flags 0x{:x}) failed: {}",
                        name, static_cast<uint32_t>( attempt ), static_cast<const char*>( rsErr->GetBufferPointer() ) );
            }
        }

        if ( FAILED( serializeHr ) ) {
            if ( rsErr )
                Logging::Wrn( "D3D12: root signature '{}' serialize error: {}", name, static_cast<const char*>( rsErr->GetBufferPointer() ) );
            else
                Logging::Wrn( "D3D12: root signature '{}' failed to serialize.", name );
        }
        return serializeHr;
    }

    // ---- Memory telemetry (-D3D12MEMLOG) ----------------------------------------------------------

    /** Samples process memory and the allocator every 500 ms on its own thread, so world loading (no frames) is covered
        too. Private bytes that move without the D3D12MA numbers moving are CPU-side, driver or debug-layer memory. */
    class MemTelemetry {
    public:
        static constexpr UINT64 kBigAllocation = 16ull << 20;

        void Start( D3D12MA::Allocator* allocator ) {
            m_Allocator = allocator;
            m_Thread = std::thread( [this] { Run(); } );
        }
        void Stop() {
            if ( !m_Thread.joinable() ) return;
            {
                std::lock_guard<std::mutex> lock( m_Mutex );
                m_Stop = true;
            }
            m_Wake.notify_all();
            m_Thread.join();
        }
        void OnResource( D3D12_HEAP_TYPE heap, const D3D12_RESOURCE_DESC& desc, D3D12MA::Allocation* allocation ) {
            const UINT64 bytes = allocation ? allocation->GetSize() : 0;
            m_Resources.fetch_add( 1, std::memory_order_relaxed );
            m_ResourceBytes.fetch_add( bytes, std::memory_order_relaxed );
            if ( bytes >= kBigAllocation )
                Logging::Inf( "D3D12 mem: {} MB {} on the {} heap ({}x{}x{}, format {}, {}).", bytes >> 20,
                    desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? "buffer" : "texture", HeapName( heap ),
                    desc.Width, desc.Height, desc.DepthOrArraySize, static_cast<int>( desc.Format ),
                    allocation && allocation->GetHeap() ? "placed" : "committed" );
        }
        void OnPipeline() { m_Pipelines.fetch_add( 1, std::memory_order_relaxed ); }

    private:
        static const char* HeapName( D3D12_HEAP_TYPE heap ) {
            switch ( heap ) {
            case D3D12_HEAP_TYPE_DEFAULT: return "default";
            case D3D12_HEAP_TYPE_UPLOAD: return "upload";
            case D3D12_HEAP_TYPE_READBACK: return "readback";
            case D3D12_HEAP_TYPE_GPU_UPLOAD: return "GPU upload";
            default: return "custom";
            }
        }
        /** Used address space and the largest free block below the process's highest address. */
        static void AddressSpace( UINT64& used, UINT64& largestFree ) {
            SYSTEM_INFO si = {};
            GetSystemInfo( &si );
            used = 0;
            largestFree = 0;
            auto p = static_cast<const uint8_t*>( si.lpMinimumApplicationAddress );
            const auto end = static_cast<const uint8_t*>( si.lpMaximumApplicationAddress );
            MEMORY_BASIC_INFORMATION mbi = {};
            while ( p < end && VirtualQuery( p, &mbi, sizeof( mbi ) ) == sizeof( mbi ) ) {
                if ( mbi.State == MEM_FREE ) largestFree = std::max<UINT64>( largestFree, mbi.RegionSize );
                else used += mbi.RegionSize;
                p = static_cast<const uint8_t*>( mbi.BaseAddress ) + mbi.RegionSize;
            }
        }
        void Run() {
            UINT64 lastPrivate = 0, lastUsed = 0, lastBlocks = 0;
            for ( ;; ) {
                {
                    std::unique_lock<std::mutex> lock( m_Mutex );
                    if ( m_Wake.wait_for( lock, std::chrono::milliseconds( 500 ), [this] { return m_Stop; } ) ) return;
                }
                PROCESS_MEMORY_COUNTERS_EX pmc = {};
                pmc.cb = sizeof( pmc );
                GetProcessMemoryInfo( GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>( &pmc ), sizeof( pmc ) );
                UINT64 used = 0, largestFree = 0;
                AddressSpace( used, largestFree );
                D3D12MA::TotalStatistics stats = {};
                m_Allocator->CalculateStatistics( &stats );
                const UINT64 blocks = stats.Total.Stats.BlockBytes;
                const uint32_t resources = m_Resources.exchange( 0, std::memory_order_relaxed );
                const UINT64 resourceBytes = m_ResourceBytes.exchange( 0, std::memory_order_relaxed );
                const uint32_t pipelines = m_Pipelines.exchange( 0, std::memory_order_relaxed );
                const uint32_t submits = g_MemLog.Submits.exchange( 0, std::memory_order_relaxed );
                const uint32_t lists = g_MemLog.CommandLists.exchange( 0, std::memory_order_relaxed );
                const uint32_t allocators = g_MemLog.Allocators.exchange( 0, std::memory_order_relaxed );
                const uint32_t slowestUs = g_MemLog.SlowestSubmitUs.exchange( 0, std::memory_order_relaxed );
                auto moved = []( UINT64 a, UINT64 b ) { return ( a > b ? a - b : b - a ) >= ( 8ull << 20 ); };
                if ( !moved( pmc.PrivateUsage, lastPrivate ) && !moved( used, lastUsed ) && !moved( blocks, lastBlocks )
                    && resourceBytes < ( 8ull << 20 ) && pipelines == 0 && lists == 0 && allocators == 0 && slowestUs < 50000 )
                    continue;
                lastPrivate = pmc.PrivateUsage;
                lastUsed = used;
                lastBlocks = blocks;
                auto mb = []( UINT64 v ) { return static_cast<unsigned>( v >> 20 ); };
                const auto& h = stats.HeapType;
                Logging::Inf( "D3D12 mem: private {} MB, VA used {} MB, largest free {} MB | D3D12MA blocks/allocs MB:"
                    " default {}/{}, upload {}/{}, readback {}/{}, GPU upload {}/{} | +{} resources ({} MB), +{} pipelines,"
                    " +{} command lists, +{} allocators | {} submits, slowest {:.1f} ms",
                    mb( pmc.PrivateUsage ), mb( used ), mb( largestFree ),
                    mb( h[0].Stats.BlockBytes ), mb( h[0].Stats.AllocationBytes ), mb( h[1].Stats.BlockBytes ), mb( h[1].Stats.AllocationBytes ),
                    mb( h[2].Stats.BlockBytes ), mb( h[2].Stats.AllocationBytes ), mb( h[4].Stats.BlockBytes ), mb( h[4].Stats.AllocationBytes ),
                    resources, mb( resourceBytes ), pipelines, lists, allocators, submits, slowestUs / 1000.0 );
            }
        }

        D3D12MA::Allocator* m_Allocator = nullptr;
        std::thread m_Thread;
        std::mutex m_Mutex;
        std::condition_variable m_Wake;
        bool m_Stop = false;
        std::atomic<uint32_t> m_Resources{ 0 };
        std::atomic<UINT64> m_ResourceBytes{ 0 };
        std::atomic<uint32_t> m_Pipelines{ 0 };
    };

    // ---- Device ---------------------------------------------------------------------------------

    class DeviceImpl final : public Rhi::Device {
    public:
        bool Init() {
            if ( !m_D3D.Init() ) return false;

            const D3D12_DESCRIPTOR_HEAP_DESC samplers = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
            if ( FAILED( Native()->CreateDescriptorHeap( &samplers, IID_PPV_ARGS( m_SamplerHeap.GetAddressOf() ) ) ) ) {
                Logging::Err( "D3D12: failed to create the sampler heap." );
                return false;
            }
            m_SamplerHeap->SetName( L"Material sampler heap" );

            D3D12MA::ALLOCATOR_DESC allocatorDesc{};
            allocatorDesc.pDevice = m_D3D.GetDevice();
            allocatorDesc.pAdapter = m_D3D.GetAdapter();
            allocatorDesc.Flags = D3D12MA::ALLOCATOR_FLAG_DEFAULT_POOLS_NOT_ZEROED;
            // As on Vulkan: the default 64 MB blocks left ~170 MB unused after a world load, and mapped ones cost address space.
            allocatorDesc.PreferredBlockSize = 16ull * 1024 * 1024;
            if ( GetModuleHandleA( "renderdoc.dll" ) != NULL ) {
                allocatorDesc.Flags |= D3D12MA::ALLOCATOR_FLAGS::ALLOCATOR_FLAG_ALWAYS_COMMITTED;
            }
            if ( FAILED( D3D12MA::CreateAllocator( &allocatorDesc, m_Allocator.ReleaseAndGetAddressOf() ) ) ) {
                Logging::Err( "D3D12: failed to create the memory allocator." );
                return false;
            }

            m_DirectQueue.Attach( new CommandQueueImpl( m_D3D.GetDirectQueue() ) );
            m_CopyQueue.Attach( new CommandQueueImpl( m_D3D.GetCopyQueue() ) );
            ID3D12Device* d = m_D3D.GetDevice();
            m_Caps.Api = Rhi::Backend::D3D12;
            m_Caps.Shaders = Rhi::ShaderTarget::DXIL;
            m_Caps.EnhancedBarriers = m_D3D.EnhancedBarriersSupported();
            m_Caps.LayeredRendering = m_D3D.LayeredRenderingSupported();
            m_Caps.TypedUAVLoadAdditionalFormats = m_D3D.TypedUAVLoadAdditionalFormatsSupported();
            m_Caps.Native16BitShaderOps = m_D3D.Native16BitShaderOpsSupported();
            m_Caps.RootSignature11 = SerializeVersionedRootSignatureProc() != nullptr
                && QueryHighestRootSignatureVersion( d ) >= D3D_ROOT_SIGNATURE_VERSION_1_1;
            m_Caps.GpuUploadHeap = m_Allocator->IsGPUUploadHeapSupported();
            if ( GpuDebug::D3D12MemLog() ) {
                g_MemLog.On = true;
                m_MemLog = std::make_unique<MemTelemetry>();
                m_MemLog->Start( m_Allocator.Get() );
                Logging::Inf( "D3D12 mem: telemetry on (-D3D12MEMLOG)." );
            }
            D3D12_FEATURE_DATA_ARCHITECTURE1 architecture = {};
            if ( SUCCEEDED( D3D12CheckFeature( d, D3D12_FEATURE_ARCHITECTURE1, architecture ) ) ) {
                m_Caps.Integrated = architecture.UMA == TRUE;
                m_Caps.CacheCoherentUma = architecture.UMA == TRUE && architecture.CacheCoherentUMA == TRUE;
            }
            m_Caps.AdapterLuid = d->GetAdapterLuid();
            DXGI_ADAPTER_DESC1 adapterDesc = {};
            if ( m_D3D.GetAdapter() && SUCCEEDED( m_D3D.GetAdapter()->GetDesc1( &adapterDesc ) ) ) {
                m_Caps.VendorId = adapterDesc.VendorId;
                m_Caps.DedicatedVideoMemory = adapterDesc.DedicatedVideoMemory;
            }
            // DXGI_ADAPTER_DESC1 sizes are SIZE_T, capped at 4 GB in this 32-bit process. The local segment's budget
            // is 64-bit (the OS's share of VRAM for us, a little under the card's size).
            ComPtr<IDXGIAdapter3> adapter3;
            DXGI_QUERY_VIDEO_MEMORY_INFO local = {};
            if ( m_D3D.GetAdapter() && SUCCEEDED( m_D3D.GetAdapter()->QueryInterface( IID_PPV_ARGS( adapter3.GetAddressOf() ) ) )
                && SUCCEEDED( adapter3->QueryVideoMemoryInfo( 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local ) ) )
                m_Caps.DedicatedVideoMemory = std::max<UINT64>( m_Caps.DedicatedVideoMemory, local.Budget );
            if ( m_MemLog ) g_LiveMemory.Adapter = adapter3;
            BOOL tearing = FALSE;
            ComPtr<IDXGIFactory5> factory5;
            if ( m_D3D.GetFactory() && SUCCEEDED( m_D3D.GetFactory()->QueryInterface( IID_PPV_ARGS( factory5.GetAddressOf() ) ) ) )
                factory5->CheckFeatureSupport( DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof( tearing ) );
            m_Caps.TearingSupported = tearing == TRUE;
            if ( m_Caps.EnhancedBarriers ) d->QueryInterface( IID_PPV_ARGS( m_Device10.GetAddressOf() ) );
            D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
            if ( SUCCEEDED( D3D12CheckFeature( d, D3D12_FEATURE_D3D12_OPTIONS, options ) ) )
                m_Caps.TiledResourcesTier = static_cast<UINT>( options.TiledResourcesTier );
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
            if ( SUCCEEDED( D3D12CheckFeature( d, D3D12_FEATURE_D3D12_OPTIONS5, options5 ) )
                && options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1
                && SUCCEEDED( d->QueryInterface( IID_PPV_ARGS( m_Device5.GetAddressOf() ) ) ) ) {
                m_Caps.RayQuery = true;
            }
            Logging::Inf( "D3D12: inline ray queries {} (raytracing tier 0x{:x}).", m_Caps.RayQuery ? "available" : "unavailable",
                static_cast<uint32_t>( options5.RaytracingTier ) );
            // Batched async clears, native only (never the runtime fallback); they use enhanced-barrier layouts.
            // Opt-in: the point-cube ClearBoundDepthStencilView hung an RTX 5070 Ti (driver 32.0.16.2101) on the first frame.
            D3D12_FEATURE_DATA_ASYNC_COMMANDS asyncCommands = {};
            const bool asyncQueried = SUCCEEDED( D3D12CheckFeature( d, D3D12_FEATURE_ASYNC_COMMANDS, asyncCommands ) );
            m_Caps.AsyncClears = m_Caps.EnhancedBarriers && asyncQueried && asyncCommands.Impl == D3D12_ASYNC_COMMANDS_IMPL_NATIVE
                && GpuDebug::CommandLineHas( "-D3D12ASYNCCLEAR" );
            D3D12_FEATURE_DATA_FENCE_BARRIERS fenceBarriers = {};
            fenceBarriers.CommandListType = D3D12_COMMAND_LIST_TYPE_DIRECT;
            const bool fenceQueried = SUCCEEDED( D3D12CheckFeature( d, D3D12_FEATURE_FENCE_BARRIERS, fenceBarriers ) );
            m_Caps.FenceBarriers = m_Caps.EnhancedBarriers && fenceQueried && fenceBarriers.FenceBarriersTier >= D3D12_FENCE_BARRIERS_TIER_1
                && !GpuDebug::CommandLineHas( "-D3D12NOFENCEBARRIERS" );
            Logging::Inf( "D3D12: async commands {} -> async clears {}; fence barriers tier {} -> {}.",
                asyncQueried ? static_cast<int>( asyncCommands.Impl ) : -1, m_Caps.AsyncClears ? "on"
                    : asyncCommands.Impl == D3D12_ASYNC_COMMANDS_IMPL_NATIVE ? "off (-D3D12ASYNCCLEAR turns them on)" : "off",
                fenceQueried ? static_cast<int>( fenceBarriers.FenceBarriersTier ) : -1, m_Caps.FenceBarriers ? "on" : "off" );
            // What the 64-bit render host does not forward; the same switch-off in this process makes the two comparable.
            if ( GpuDebug::CommandLineHas( "-GRENDERHOST" ) || GpuDebug::CommandLineHas( "-RENDERHOSTPARITY" ) ) {
                m_Caps.NativeAccess = false;
                m_Caps.GpuUploadHeap = m_Caps.AsyncClears = false;
            }
            return true;
        }

        ID3D12Device* Native() const { return m_D3D.GetDevice(); }

        const Rhi::Caps& GetCaps() const override { return m_Caps; }
        const char* GetDescription() const override { return m_D3D.GetDeviceDescription().c_str(); }
        HRESULT GetDeviceRemovedReason() const override { return Native()->GetDeviceRemovedReason(); }
        UINT GetSupportedSampleCounts( DXGI_FORMAT format, bool /*depthStencil*/ ) const override {
            UINT mask = 1u << 1;
            for ( const UINT count : { 2u, 4u, 8u } ) {
                D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels = { format, count };
                if ( SUCCEEDED( D3D12CheckFeature( Native(), D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, levels ) ) && levels.NumQualityLevels > 0 )
                    mask |= 1u << count;
            }
            return mask;
        }
        bool GetHdrOutput( float& maxNits, float& minNits, float& maxFullFrameNits ) const override {
            IDXGIAdapter1* adapter = m_D3D.GetAdapter();
            if ( !adapter ) return false;
            ComPtr<IDXGIOutput> output;
            for ( UINT i = 0; adapter->EnumOutputs( i, output.ReleaseAndGetAddressOf() ) != DXGI_ERROR_NOT_FOUND; ++i ) {
                ComPtr<IDXGIOutput6> output6;
                if ( FAILED( output.As( &output6 ) ) ) continue;   // pre-Windows-10-1703: no HDR metadata at all
                DXGI_OUTPUT_DESC1 desc = {};
                if ( FAILED( output6->GetDesc1( &desc ) ) ) continue;
                if ( desc.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ) continue;   // display not in HDR mode
                maxNits = desc.MaxLuminance;
                minNits = desc.MinLuminance;
                maxFullFrameNits = desc.MaxFullFrameLuminance;
                return true;
            }
            return false;
        }
        Rhi::CommandQueue* GetDirectQueue() const override { return m_DirectQueue.Get(); }
        Rhi::CommandQueue* GetCopyQueue() const override { return m_CopyQueue.Get(); }

        HRESULT CreateResource( D3D12_HEAP_TYPE heapType, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initialState,
            const D3D12_CLEAR_VALUE* clearValue, Rhi::Resource** outResource, uint32_t flags ) override {
            D3D12MA::ALLOCATION_DESC allocDesc = {};
            allocDesc.HeapType = heapType;
            // Screen-size targets come and go with settings; in shared blocks they left half-empty ones behind.
            constexpr D3D12_RESOURCE_FLAGS kTargetFlags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if ( desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && ( desc->Flags & kTargetFlags )
                && desc->Width * desc->Height >= 512 * 512 )
                allocDesc.Flags = D3D12MA::ALLOCATION_FLAG_COMMITTED;
            ComPtr<D3D12MA::Allocation> allocation;
            ComPtr<ID3D12Resource> resource;
            HRESULT hr;
            if ( flags & Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) {
                hr = D3D12ResourceCreate::CreateTexture( m_Allocator.Get(), allocDesc, *desc, initialState, clearValue,
                    allocation.GetAddressOf(), IID_PPV_ARGS( resource.GetAddressOf() ), m_Caps.EnhancedBarriers );
            } else {
                hr = m_Allocator->CreateResource( &allocDesc, desc, initialState, clearValue, allocation.GetAddressOf(),
                    IID_PPV_ARGS( resource.GetAddressOf() ) );
            }
            if ( FAILED( hr ) ) return hr;
            if ( m_MemLog ) {
                m_MemLog->OnResource( heapType, *desc, allocation.Get() );
                g_LiveMemory.Add( resource.Get(), heapType );
            }
            const bool placedRaster = allocation && allocation->GetHeap()
                && ( desc->Flags & ( D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL ) );
            ResourceImpl* impl = new ResourceImpl( std::move( resource ), std::move( allocation ) );
            impl->m_RasterInitPending.store( placedRaster, std::memory_order_relaxed );
            *outResource = impl;
            return S_OK;
        }
        HRESULT CreateHeap( const D3D12_HEAP_DESC* desc, Rhi::Heap** outHeap ) override {
            ComPtr<ID3D12Heap> heap;
            const HRESULT hr = Native()->CreateHeap( desc, IID_PPV_ARGS( heap.GetAddressOf() ) );
            if ( SUCCEEDED( hr ) ) {
                if ( m_MemLog ) {
                    m_LoggedHeaps.push_back( heap );
                    g_LiveMemory.Add( heap.Get(), desc->Properties.Type );
                }
                *outHeap = new HeapImpl( std::move( heap ) );
            }
            return hr;
        }
        HRESULT CreateReservedResource( const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES initialState,
            Rhi::Resource** outResource ) override {
            ComPtr<ID3D12Resource> resource;
            const HRESULT hr = Native()->CreateReservedResource( desc, initialState, nullptr, IID_PPV_ARGS( resource.GetAddressOf() ) );
            if ( SUCCEEDED( hr ) ) *outResource = new ResourceImpl( std::move( resource ), nullptr );
            return hr;
        }
        void GetResourceTiling( Rhi::Resource* resource, UINT* numTiles, D3D12_PACKED_MIP_INFO* packed, D3D12_TILE_SHAPE* shape,
            UINT* numSubresourceTilings, D3D12_SUBRESOURCE_TILING* tilings ) const override {
            Native()->GetResourceTiling( D3D12Rhi::Native( resource ), numTiles, packed, shape, numSubresourceTilings, 0, tilings );
        }
        HRESULT CreatePlacedRenderTarget( Rhi::Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
            const D3D12_CLEAR_VALUE* clearValue, Rhi::Resource** outResource ) override {
            ComPtr<ID3D12Resource> resource;
            HRESULT hr;
            // Enhanced-barrier devices need it layout-tracked from creation: a legacy RENDER_TARGET initial state
            // can't be touched by enhanced barriers (debug layer #1350).
            if ( m_Device10 ) {
                const D3D12_RESOURCE_DESC1 desc1 = D3D12ResourceCreate::ToDesc1( *desc );
                hr = m_Device10->CreatePlacedResource2( D3D12Rhi::Native( heap ), offset, &desc1, D3D12_BARRIER_LAYOUT_RENDER_TARGET,
                    clearValue, 0, nullptr, IID_PPV_ARGS( resource.GetAddressOf() ) );
            } else {
                hr = Native()->CreatePlacedResource( D3D12Rhi::Native( heap ), offset, desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    clearValue, IID_PPV_ARGS( resource.GetAddressOf() ) );
            }
            if ( SUCCEEDED( hr ) ) {
                ResourceImpl* impl = new ResourceImpl( std::move( resource ), nullptr );
                impl->m_RasterInitPending.store( true, std::memory_order_relaxed );   // until its aliasing barrier
                *outResource = impl;
            }
            return hr;
        }
        D3D12_RESOURCE_ALLOCATION_INFO GetResourceAllocationInfo( const D3D12_RESOURCE_DESC& desc ) const override {
            return Native()->GetResourceAllocationInfo( 0, 1, &desc );
        }
        void GetCopyableFootprints( const D3D12_RESOURCE_DESC* desc, UINT first, UINT num, UINT64 baseOffset,
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* numRows, UINT64* rowSizes, UINT64* totalBytes ) const override {
            Native()->GetCopyableFootprints( desc, first, num, baseOffset, layouts, numRows, rowSizes, totalBytes );
        }
        void GetRaytracingAccelerationStructurePrebuildInfo( const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& inputs,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO& info ) const override {
            info = {};
            if ( m_Device5 ) m_Device5->GetRaytracingAccelerationStructurePrebuildInfo( &inputs, &info );
        }

        HRESULT CreateDescriptorHeap( const D3D12_DESCRIPTOR_HEAP_DESC* desc, Rhi::DescriptorHeap** outHeap ) override {
            ComPtr<ID3D12DescriptorHeap> heap;
            const HRESULT hr = Native()->CreateDescriptorHeap( desc, IID_PPV_ARGS( heap.GetAddressOf() ) );
            if ( SUCCEEDED( hr ) ) *outHeap = new DescriptorHeapImpl( std::move( heap ) );
            return hr;
        }
        UINT GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE type ) const override {
            return Native()->GetDescriptorHandleIncrementSize( type );
        }
        void CreateShaderResourceView( Rhi::Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            Native()->CreateShaderResourceView( N( r ), desc, dest );
        }
        void CreateUnorderedAccessView( Rhi::Resource* r, Rhi::Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
            D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            Native()->CreateUnorderedAccessView( N( r ), N( counter ), desc, dest );
        }
        void CreateRenderTargetView( Rhi::Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            Native()->CreateRenderTargetView( N( r ), desc, dest );
        }
        void CreateDepthStencilView( Rhi::Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            Native()->CreateDepthStencilView( N( r ), desc, dest );
        }
        void CreateConstantBufferView( const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest ) override {
            Native()->CreateConstantBufferView( desc, dest );
        }

        bool SetMaterialSampler( const D3D12_STATIC_SAMPLER_DESC& s ) override {
            const D3D12_SAMPLER_DESC desc = { s.Filter, s.AddressU, s.AddressV, s.AddressW, s.MipLODBias, s.MaxAnisotropy, s.ComparisonFunc, {}, s.MinLOD, s.MaxLOD };
            Native()->CreateSampler( &desc, m_SamplerHeap->GetCPUDescriptorHandleForHeapStart() );
            return true;
        }
        HRESULT CreateRootSignature( const D3D12_ROOT_SIGNATURE_DESC1& desc, const char* debugName, Rhi::RootSignature** outRootSig,
            uint32_t, const uint32_t* ) override {
            const char* name = debugName ? debugName : "<unnamed>";
            if ( !m_Caps.RootSignature11 && !SerializeRootSignatureProc() ) {
                Logging::Wrn( "D3D12: no root signature serialize entry point available ({}).", name );
                return E_FAIL;
            }
            ComPtr<ID3DBlob> blob;
            HRESULT hr = SerializeRootSignature( desc, m_Caps.RootSignature11, name, blob );
            if ( FAILED( hr ) ) return hr;
            ComPtr<ID3D12RootSignature> rootSig;
            hr = Native()->CreateRootSignature( 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS( rootSig.GetAddressOf() ) );
            if ( FAILED( hr ) ) {
                // The HRESULT tells a rejected signature (E_INVALIDARG; the debug layer names the reason) from a device
                // that is already gone (DXGI_ERROR_DEVICE_REMOVED, e.g. a TDR under GPU-based validation).
                Logging::Wrn( "D3D12: CreateRootSignature failed for '{}' (0x{:08X}, device removed reason 0x{:08X}).", name,
                    static_cast<uint32_t>( hr ), static_cast<uint32_t>( Native()->GetDeviceRemovedReason() ) );
                Logging::Flush();
                return hr;
            }
#ifdef DEBUG_D3D11
            // Names the object for PIX / the debug layer, so a validation message points at a pass name.
            wchar_t wide[128];
            if ( MultiByteToWideChar( CP_UTF8, 0, name, -1, wide, _countof( wide ) ) > 0 ) rootSig->SetName( wide );
#endif
            *outRootSig = new RootSignatureImpl( std::move( rootSig ) );
            return S_OK;
        }
        HRESULT CreateGraphicsPipelineState( const Rhi::GraphicsPipelineStateDesc* desc, Rhi::PipelineState** outPso ) override {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC n = {};
            n.pRootSignature = D3D12Rhi::Native( desc->pRootSignature );
            n.VS = desc->VS;
            n.PS = desc->PS;
            n.DS = desc->DS;
            n.HS = desc->HS;
            n.GS = desc->GS;
            n.StreamOutput = desc->StreamOutput;
            n.BlendState = desc->BlendState;
            n.SampleMask = desc->SampleMask;
            n.RasterizerState = desc->RasterizerState;
            n.DepthStencilState = desc->DepthStencilState;
            n.InputLayout = desc->InputLayout;
            n.IBStripCutValue = desc->IBStripCutValue;
            n.PrimitiveTopologyType = desc->PrimitiveTopologyType;
            n.NumRenderTargets = desc->NumRenderTargets;
            for ( UINT i = 0; i < 8; ++i ) n.RTVFormats[i] = desc->RTVFormats[i];
            n.DSVFormat = desc->DSVFormat;
            n.SampleDesc = desc->SampleDesc;
            n.NodeMask = desc->NodeMask;
            n.CachedPSO = desc->CachedPSO;
            n.Flags = desc->Flags;
            ComPtr<ID3D12PipelineState> pso;
            HRESULT hr;
            {
                const PipelineCompileGate::Turn turn( PipelineCompileGate::EstimateDxil( { n.VS, n.HS, n.DS, n.GS, n.PS } ) );
                hr = Native()->CreateGraphicsPipelineState( &n, IID_PPV_ARGS( pso.GetAddressOf() ) );
            }
            if ( FAILED( hr ) ) {
                LogPipelineFailure( hr, ShaderNames::Describe( n.VS.pShaderBytecode, n.VS.BytecodeLength, n.PS.pShaderBytecode, n.PS.BytecodeLength ) );
                return hr;
            }
            if ( m_MemLog ) m_MemLog->OnPipeline();
            NameFromShaders( pso.Get(), ShaderNames::Describe( n.VS.pShaderBytecode, n.VS.BytecodeLength, n.PS.pShaderBytecode, n.PS.BytecodeLength ) );
            *outPso = new PipelineStateImpl( std::move( pso ), n.pRootSignature );
            return hr;
        }
        HRESULT CreateComputePipelineState( const Rhi::ComputePipelineStateDesc* desc, Rhi::PipelineState** outPso ) override {
            D3D12_COMPUTE_PIPELINE_STATE_DESC n = {};
            n.pRootSignature = D3D12Rhi::Native( desc->pRootSignature );
            n.CS = desc->CS;
            n.NodeMask = desc->NodeMask;
            n.CachedPSO = desc->CachedPSO;
            n.Flags = desc->Flags;
            ComPtr<ID3D12PipelineState> pso;
            HRESULT hr;
            {
                const PipelineCompileGate::Turn turn( PipelineCompileGate::EstimateDxil( { n.CS } ) );
                hr = Native()->CreateComputePipelineState( &n, IID_PPV_ARGS( pso.GetAddressOf() ) );
            }
            if ( FAILED( hr ) ) {
                LogPipelineFailure( hr, ShaderNames::Lookup( n.CS.pShaderBytecode, n.CS.BytecodeLength ) );
                return hr;
            }
            if ( m_MemLog ) m_MemLog->OnPipeline();
            NameFromShaders( pso.Get(), ShaderNames::Lookup( n.CS.pShaderBytecode, n.CS.BytecodeLength ) );
            *outPso = new PipelineStateImpl( std::move( pso ), n.pRootSignature );
            return hr;
        }
        /** E_OUTOFMEMORY (the driver's shader compiler ran out of address space) and E_INVALIDARG (a rejected pipeline)
         *  need different fixes, so the log says which one it was. */
        void LogPipelineFailure( HRESULT hr, const std::string& name ) const {
            const AddressSpace::Usage u = AddressSpace::Query();
            Logging::Wrn( "D3D12: the driver refused pipeline '{}' (0x{:08X}, device removed reason 0x{:08X}); address space: {} MiB free, largest free block {} MiB.",
                name, static_cast<uint32_t>( hr ), static_cast<uint32_t>( Native()->GetDeviceRemovedReason() ),
                AddressSpace::Mib( u.FreeBytes ), AddressSpace::Mib( u.LargestFree ) );
        }
        /** Debug-layer, GBV and DRED messages then name the shaders (D3D12ShaderBackend registers them). */
        static void NameFromShaders( ID3D12PipelineState* pso, const std::string& name ) {
            if ( !name.empty() ) pso->SetName( std::wstring( name.begin(), name.end() ).c_str() );
        }
        HRESULT CreateCommandSignature( const D3D12_COMMAND_SIGNATURE_DESC* desc, Rhi::RootSignature* rootSig,
            Rhi::CommandSignature** outSig ) override {
            ComPtr<ID3D12CommandSignature> sig;
            const HRESULT hr = Native()->CreateCommandSignature( desc, D3D12Rhi::Native( rootSig ), IID_PPV_ARGS( sig.GetAddressOf() ) );
            if ( SUCCEEDED( hr ) ) *outSig = new CommandSignatureImpl( std::move( sig ) );
            return hr;
        }

        HRESULT CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator** outAllocator ) override {
            ComPtr<ID3D12CommandAllocator> allocator;
            const HRESULT hr = Native()->CreateCommandAllocator( type, IID_PPV_ARGS( allocator.GetAddressOf() ) );
            if ( g_MemLog.On ) g_MemLog.Allocators.fetch_add( 1, std::memory_order_relaxed );
            if ( SUCCEEDED( hr ) ) *outAllocator = new CommandAllocatorImpl( std::move( allocator ), m_Caps.FenceBarriers ? Native() : nullptr );
            return hr;
        }
        HRESULT CreateCommandList( D3D12_COMMAND_LIST_TYPE type, Rhi::CommandAllocator* allocator, Rhi::PipelineState* initialState,
            Rhi::CommandList** outList ) override {
            ComPtr<ID3D12GraphicsCommandList> list;
            const HRESULT hr = Native()->CreateCommandList( 0, type, D3D12Rhi::Native( allocator ), D3D12Rhi::Native( initialState ),
                IID_PPV_ARGS( list.GetAddressOf() ) );
            if ( g_MemLog.On ) g_MemLog.CommandLists.fetch_add( 1, std::memory_order_relaxed );
            if ( SUCCEEDED( hr ) ) *outList = new CommandListImpl( std::move( list ), static_cast<CommandAllocatorImpl*>( allocator ), m_Caps, m_SamplerHeap.Get() );
            return hr;
        }
        HRESULT CreateTimestampHeap( UINT count, Rhi::QueryHeap** outHeap, UINT64* frequency ) override {
            const D3D12_QUERY_HEAP_DESC desc = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, count };
            ComPtr<ID3D12QueryHeap> heap;
            HRESULT hr = D3D12Rhi::Native( m_DirectQueue.Get() )->GetTimestampFrequency( frequency );
            if ( SUCCEEDED( hr ) ) hr = Native()->CreateQueryHeap( &desc, IID_PPV_ARGS( heap.GetAddressOf() ) );
            if ( SUCCEEDED( hr ) ) *outHeap = new QueryHeapImpl( std::move( heap ) );
            return hr;
        }
        HRESULT CreateFence( UINT64 initialValue, Rhi::Fence** outFence ) override {
            ComPtr<ID3D12Fence> fence;
            const HRESULT hr = Native()->CreateFence( initialValue, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS( fence.GetAddressOf() ) );
            if ( SUCCEEDED( hr ) ) *outFence = new FenceImpl( std::move( fence ) );
            return hr;
        }
        HRESULT CreateSwapchain( const Rhi::SwapchainDesc& desc, Rhi::Swapchain** outSwapchain ) override {
            DXGI_SWAP_CHAIN_DESC1 scd = {};
            scd.Width = desc.Width;
            scd.Height = desc.Height;
            scd.Format = desc.Format;
            scd.SampleDesc.Count = 1;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = desc.BufferCount;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scd.Flags = desc.Flags;
            scd.Scaling = DXGI_SCALING_STRETCH;
            scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            ComPtr<IDXGISwapChain1> swapChain1;
            HRESULT hr = m_D3D.GetFactory()->CreateSwapChainForHwnd( m_D3D.GetDirectQueue(), desc.Window, &scd, nullptr, nullptr,
                swapChain1.GetAddressOf() );
            if ( FAILED( hr ) ) return hr;
            // GD3D11 manages fullscreen itself; disable DXGI's Alt+Enter handling.
            m_D3D.GetFactory()->MakeWindowAssociation( desc.Window, DXGI_MWA_NO_ALT_ENTER );
            ComPtr<IDXGISwapChain3> swapChain3;
            hr = swapChain1.As( &swapChain3 );
            if ( FAILED( hr ) ) return hr;
            *outSwapchain = new SwapchainImpl( std::move( swapChain3 ) );
            return S_OK;
        }

        ~DeviceImpl() override {
            if ( m_MemLog ) {
                m_MemLog->Stop();
                g_LiveMemory.Adapter.Reset();   // a static destructor would release it after DXGI has shut down
            }
            if ( !m_Allocator ) return;
            D3D12MA::TotalStatistics stats = {};
            m_Allocator->CalculateStatistics( &stats );
            if ( stats.Total.Stats.AllocationCount == 0 ) return;

            // Every allocation still alive is a leak; D3D12MA asserts on them, so log them and leak the allocator instead.
            Logging::Wrn( "D3D12: {} allocations ({} KB) still alive at device destruction",
                stats.Total.Stats.AllocationCount, stats.Total.Stats.AllocationBytes / 1024 );
            WCHAR* json = nullptr;
            m_Allocator->BuildStatsString( &json, TRUE );
            if ( json ) {
                std::wstring_view view( json );
                Logging::Wrn( "D3D12: leaked allocations: {}", Toolbox::ToMultiByte( std::wstring( view.substr( 0, 32768 ) ) ) );
                m_Allocator->FreeStatsString( json );
            }
            m_Allocator.Detach();
        }

        // The allocator is released before the device it allocates from.
        D3D12Device m_D3D;
        ComPtr<D3D12MA::Allocator> m_Allocator;
        ComPtr<ID3D12DescriptorHeap> m_SamplerHeap;   // SetMaterialSampler; bound with every SRV heap
        std::unique_ptr<MemTelemetry> m_MemLog;   // -D3D12MEMLOG; stopped before the allocator goes
        ComPtr<ID3D12Device10> m_Device10;   // CreatePlacedResource2; null without enhanced barriers
        std::vector<ComPtr<ID3D12Heap>> m_LoggedHeaps;   // -D3D12MEMLOG: tile pool and transient arena, which never shrink
        ComPtr<ID3D12Device5> m_Device5;     // acceleration-structure prebuild info; null without ray queries
        ComPtr<Rhi::CommandQueue> m_DirectQueue;
        ComPtr<Rhi::CommandQueue> m_CopyQueue;
        Rhi::Caps m_Caps;
    };
}

std::string GpuMemoryReport::Write( const char* path ) {
    struct Row { UINT64 Bytes = 0; uint32_t Count = 0; };
    std::map<std::string, Row> rows;
    static constexpr const char* kHeaps[] = { "?", "default", "upload", "readback", "custom", "gpu_upload" };
    UINT64 total[_countof( kHeaps )] = {};
    ComPtr<ID3D12Device> device;
    {
        std::lock_guard lock( g_LiveMemory.Mutex );
        if ( g_LiveMemory.Objects.empty() ) return "ERR needs D3D12 with -D3D12MEMLOG";
        for ( const auto& [object, heap] : g_LiveMemory.Objects ) {
            wchar_t wide[128] = {};
            UINT size = sizeof( wide ) - sizeof( wchar_t );
            std::string name = SUCCEEDED( object->GetPrivateData( WKPDID_D3DDebugObjectNameW, &size, wide ) )
                ? Toolbox::ToMultiByte( wide ) : "";
            if ( name.empty() ) {   // SetNameA stores the narrow name on its own
                char narrow[128] = {};
                size = sizeof( narrow ) - 1;
                name = SUCCEEDED( object->GetPrivateData( WKPDID_D3DDebugObjectName, &size, narrow ) ) ? narrow : "unnamed";
            }
            UINT64 bytes = 0;
            std::string shape = "heap";
            ComPtr<ID3D12Resource> resource;
            ComPtr<ID3D12Heap> memory;
            if ( SUCCEEDED( object->QueryInterface( IID_PPV_ARGS( resource.GetAddressOf() ) ) ) ) {
                if ( !device ) resource->GetDevice( IID_PPV_ARGS( device.GetAddressOf() ) );
                const D3D12_RESOURCE_DESC desc = resource->GetDesc();
                bytes = device->GetResourceAllocationInfo( 0, 1, &desc ).SizeInBytes;
                shape = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? "buffer" : std::format( "{}x{}x{} mips{} fmt{}",
                    desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels, static_cast<int>( desc.Format ) );
            } else if ( SUCCEEDED( object->QueryInterface( IID_PPV_ARGS( memory.GetAddressOf() ) ) ) ) {
                bytes = memory->GetDesc().SizeInBytes;
            }
            const size_t h = heap < static_cast<int>( _countof( kHeaps ) ) ? heap : 0;
            Row& row = rows[std::format( "{}\t{}\t{}", kHeaps[h], name, shape )];
            row.Bytes += bytes;
            row.Count++;
            total[h] += bytes;
        }
    }
    std::string text = "bytes\tcount\theap\tname\tshape\n";
    for ( const auto& [key, row] : rows ) text += std::format( "{}\t{}\t{}\n", row.Bytes, row.Count, key );
    FILE* file = nullptr;
    if ( fopen_s( &file, path, "wb" ) != 0 || !file ) return "ERR can't write the report";
    fwrite( text.data(), 1, text.size(), file );
    fclose( file );

    // What the OS charges this process: also holds the swapchain, pipelines, descriptor heaps and driver memory.
    DXGI_QUERY_VIDEO_MEMORY_INFO local = {}, shared = {};
    if ( ComPtr<IDXGIAdapter3> adapter = g_LiveMemory.Adapter; adapter ) {
        adapter->QueryVideoMemoryInfo( 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local );
        adapter->QueryVideoMemoryInfo( 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared );
    }
    return std::format( "OK default={} upload={} readback={} gpu_upload={} os_local={} os_nonlocal={} budget={} (MB)", total[1] >> 20,
        total[2] >> 20, total[3] >> 20, total[5] >> 20, local.CurrentUsage >> 20, shared.CurrentUsage >> 20, local.Budget >> 20 );
}

namespace D3D12Rhi {
    ComPtr<Rhi::Device> CreateDevice() {
        ComPtr<DeviceImpl> device;
        device.Attach( new DeviceImpl() );
        if ( !device->Init() ) return nullptr;
        return device;
    }

    ComPtr<Rhi::Resource> WrapResource( ID3D12Resource* resource, D3D12MA::Allocation* allocation ) {
        ComPtr<Rhi::Resource> wrapped;
        if ( resource ) wrapped.Attach( new ResourceImpl( resource, allocation ) );
        return wrapped;
    }

    ComPtr<Rhi::Swapchain> WrapSwapchain( IDXGISwapChain3* swapchain ) {
        ComPtr<Rhi::Swapchain> wrapped;
        if ( swapchain ) wrapped.Attach( new SwapchainImpl( swapchain ) );
        return wrapped;
    }

    ID3D12Resource* Native( Rhi::Resource* resource ) { return N( resource ); }
    ID3D12DescriptorHeap* Native( Rhi::DescriptorHeap* heap ) { return heap ? static_cast<DescriptorHeapImpl*>( heap )->m_Heap.Get() : nullptr; }
    ID3D12RootSignature* Native( Rhi::RootSignature* rootSig ) { return rootSig ? static_cast<RootSignatureImpl*>( rootSig )->m_Native.Get() : nullptr; }
    ID3D12PipelineState* Native( Rhi::PipelineState* pso ) { return pso ? static_cast<PipelineStateImpl*>( pso )->m_Native.Get() : nullptr; }
    ID3D12CommandSignature* Native( Rhi::CommandSignature* sig ) { return sig ? static_cast<CommandSignatureImpl*>( sig )->m_Native.Get() : nullptr; }
    ID3D12Heap* Native( Rhi::Heap* heap ) { return heap ? static_cast<HeapImpl*>( heap )->m_Native.Get() : nullptr; }
    ID3D12Fence* Native( Rhi::Fence* fence ) { return fence ? static_cast<FenceImpl*>( fence )->m_Fence.Get() : nullptr; }
    ID3D12CommandAllocator* Native( Rhi::CommandAllocator* a ) { return a ? static_cast<CommandAllocatorImpl*>( a )->m_Allocator.Get() : nullptr; }
    ID3D12GraphicsCommandList* Native( Rhi::CommandList* list ) { return list ? static_cast<CommandListImpl*>( list )->m_List.Get() : nullptr; }
    ID3D12CommandQueue* Native( Rhi::CommandQueue* queue ) { return queue ? static_cast<CommandQueueImpl*>( queue )->m_Queue : nullptr; }
    ID3D12Device* NativeDevice( Rhi::Device* device ) { return device ? static_cast<DeviceImpl*>( device )->Native() : nullptr; }
    D3D12MA::Allocator* NativeAllocator( Rhi::Device* device ) { return device ? static_cast<DeviceImpl*>( device )->m_Allocator.Get() : nullptr; }
}
