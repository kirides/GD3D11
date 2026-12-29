#include "../pch.h"
#include "D3D12AliasedTextureArena.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12StateCache.h"
#include "../Logger.h"

namespace {
    D3D12_RESOURCE_DESC MakeDesc( UINT width, UINT height, DXGI_FORMAT format, bool needsUav ) {
        D3D12_RESOURCE_DESC dd = {};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = width;
        dd.Height = height;
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.Format = format;
        dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if ( needsUav ) dd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return dd;
    }
}

bool D3D12AliasedTextureArena::Attach( D3D12GraphicsEngine& engine, bool aliasing ) {
    m_Engine = &engine;
    m_Device = engine.GetRhi();
    m_Aliasing = aliasing;
    if ( !m_Device ) return false;
    if ( !m_Aliasing ) {
        Logging::Inf( "D3D12AliasedTextureArena: transient aliasing off, render-graph textures are committed." );
        return m_RtvHeap.Init( engine.GetRhi(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kMaxSlots, L"D3D12AliasedTextureArena_RTV" );
    }

    // The first chunk now, so a device that can't place render targets at all still falls back at Attach.
    if ( !AddChunk( kChunkBytes ) ) return false;
    return m_RtvHeap.Init( engine.GetRhi(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kMaxSlots, L"D3D12AliasedTextureArena_RTV" );
}

bool D3D12AliasedTextureArena::AddChunk( UINT64 minSize ) {
    const UINT64 base = m_Chunks.empty() ? 0 : m_Chunks.back().Base + m_Chunks.back().Size;
    // Whole multiples of the heap alignment, so an offset aligned within its chunk is aligned in its heap.
    constexpr UINT64 kHeapAlign = D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;
    const UINT64 size = std::max( kChunkBytes, ( minSize + kHeapAlign - 1 ) / kHeapAlign * kHeapAlign );

    D3D12_HEAP_DESC heapDesc = {};
    heapDesc.SizeInBytes = size;
    heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    // RT/DS-category textures only: every transient graph texture carries ALLOW_RENDER_TARGET, so this
    // is the correct (and, on a resource-heap-tier-1 device, the ONLY legal) category for a heap they
    // get placed into — mixing it with buffers or non-RT/DS textures would need ALLOW_ALL_BUFFERS_AND_
    // TEXTURES, which not every GPU this mod ships to supports.
    heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
    heapDesc.Alignment = D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;

    Chunk chunk;
    if ( FAILED( m_Device->CreateHeap( &heapDesc, chunk.Heap.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12AliasedTextureArena: failed to create a {} MB aliasing heap.", size >> 20 );
        return false;
    }
    chunk.Heap->SetName( L"D3D12RenderGraph_AliasArena" );
    chunk.Base = base;
    chunk.Size = size;
    m_Chunks.push_back( std::move( chunk ) );
    Logging::Inf( "D3D12AliasedTextureArena: heap {} of {} MB ({} MB in all).", m_Chunks.size(), size >> 20, ( base + size ) >> 20 );
    return true;
}

const D3D12AliasedTextureArena::Chunk* D3D12AliasedTextureArena::ChunkAt( UINT64 offset ) const {
    for ( const Chunk& c : m_Chunks )
        if ( offset >= c.Base && offset < c.Base + c.Size ) return &c;
    return nullptr;
}

UINT64 D3D12AliasedTextureArena::ReserveNamedRange( const std::wstring& name, UINT64 size, UINT64 alignment ) {
    auto it = m_NamedRanges.find( name );
    if ( it != m_NamedRanges.end() && it->second.Size >= size ) return it->second.Offset;

    // A grown name (e.g. AO Half -> Full without a resize) moves to a fresh range rather than spilling into its
    // neighbour; the old range stays unused until Clear().
    auto alignUp = [alignment]( UINT64 v ) { return alignment ? ( v + alignment - 1 ) / alignment * alignment : v; };
    UINT64 offset = UINT64_MAX;
    if ( !m_Aliasing ) {
        offset = m_NextCommittedOffset;
        m_NextCommittedOffset += size;
    } else {
        auto fits = [&]( const Chunk& c ) { return alignUp( c.Used ) + size <= c.Size; };
        auto chunk = std::find_if( m_Chunks.begin(), m_Chunks.end(), fits );
        if ( chunk == m_Chunks.end() && AddChunk( size ) ) chunk = m_Chunks.end() - 1;
        if ( chunk != m_Chunks.end() ) {
            const UINT64 local = alignUp( chunk->Used );
            chunk->Used = local + size;
            offset = chunk->Base + local;
        }
    }

    // A failure is kept as well: asking the device again every frame would only stall and fill the log.
    m_NamedRanges[name] = { offset, size };
    if ( offset == UINT64_MAX ) {
        Logging::Wrn( "D3D12AliasedTextureArena: no memory for '{}' ({} KiB), the pass goes without it until the next resolution change.",
            Toolbox::ToMultiByte( name ), size >> 10 );
        return offset;
    }
    Logging::Inf( "D3D12AliasedTextureArena: '{}' {} KiB at {} KiB.", Toolbox::ToMultiByte( name ), size >> 10, offset >> 10 );
    return offset;
}

void D3D12AliasedTextureArena::GetAllocationInfo( UINT width, UINT height, DXGI_FORMAT format, bool needsUav, UINT64& outSize, UINT64& outAlignment ) const {
    outSize = 0;
    outAlignment = 0;
    if ( !m_Device ) return;
    const D3D12_RESOURCE_DESC desc = MakeDesc( width, height, format, needsUav );
    const D3D12_RESOURCE_ALLOCATION_INFO info = m_Device->GetResourceAllocationInfo( desc );
    outSize = info.SizeInBytes;
    outAlignment = info.Alignment;
}

D3D12AliasedTextureArena::Slot* D3D12AliasedTextureArena::FindOrCreateSlot( UINT64 offset ) {
    for ( auto& s : m_Slots ) {
        if ( s->Offset == offset ) return s.get();
    }
    m_Slots.push_back( std::make_unique<Slot>() );
    Slot* slot = m_Slots.back().get();
    slot->Offset = offset;
    return slot;
}

D3D12RenderTarget* D3D12AliasedTextureArena::Acquire( UINT64 slotOffset, UINT width, UINT height, DXGI_FORMAT format,
    bool needsUav, D3D12CmdList& cmdList ) {
    const Chunk* chunk = m_Aliasing ? ChunkAt( slotOffset ) : nullptr;
    if ( !m_Device || ( m_Aliasing && !chunk ) ) return nullptr;

    Slot* slot = FindOrCreateSlot( slotOffset );
    const bool matches = slot->Texture && slot->Width == width && slot->Height == height
        && slot->Format == format && slot->NeedsUav == needsUav;
    if ( matches ) return slot->Texture.get();

    const D3D12_RESOURCE_DESC desc = MakeDesc( width, height, format, needsUav );
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = format;

    Microsoft::WRL::ComPtr<Rhi::Resource> newResource;
    // Layout-tracked from creation on enhanced-barrier devices (see Rhi::Device::CreatePlacedRenderTarget).
    const HRESULT hr = m_Aliasing
        ? m_Device->CreatePlacedRenderTarget( chunk->Heap.Get(), slotOffset - chunk->Base, &desc, &clear, newResource.ReleaseAndGetAddressOf() )
        : m_Device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
            newResource.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT );
    if ( FAILED( hr ) ) {
        if ( !m_LoggedExhaustion ) {
            Logging::Wrn( "D3D12AliasedTextureArena: failed to place a {}x{} transient texture at offset {}.", width, height, slotOffset );
            m_LoggedExhaustion = true;
        }
        return nullptr;
    }
    newResource->SetName( L"D3D12RenderGraph_Aliased" );

    if ( !slot->Texture ) {
        // First-ever resource at this offset: nothing to alias against, but it still needs initializing. Aliasing
        // off too: D3D12MA puts small targets (FogSkyVis is 1x1) into shared heaps, where they start as garbage.
        slot->Texture = std::make_unique<D3D12RenderTarget>();
        if ( !slot->Texture->InitPlaced( m_Device, newResource.Get(), m_Engine, &m_RtvHeap, width, height, format, needsUav, L"D3D12RenderGraph_Aliased" ) ) {
            slot->Texture.reset();
            return nullptr;
        }
        cmdList.AliasingBarrier( nullptr, D3D12_RESOURCE_STATE_COMMON, newResource.Get() );
    } else {
        Rhi::Resource* oldResource = slot->Texture->GetResource();
        const D3D12_RESOURCE_STATES oldState = slot->Texture->State;
        if ( !slot->Texture->ReplaceResource( m_Device, newResource.Get(), width, height, format, needsUav ) )
            return nullptr;   // old resource/views stay bound to what was there before — still valid, just stale
        // oldResource is kept alive by ReplaceResource's deferred-release queue, so it is still a valid
        // pointer here even though slot->Texture no longer holds its own reference to it.
        cmdList.AliasingBarrier( m_Aliasing ? oldResource : nullptr, oldState, newResource.Get() );
    }

    slot->Width = width;
    slot->Height = height;
    slot->Format = format;
    slot->NeedsUav = needsUav;
    return slot->Texture.get();
}

void D3D12AliasedTextureArena::Clear() {
    m_Slots.clear();
    m_NamedRanges.clear();
    m_NextCommittedOffset = 0;
    m_LoggedExhaustion = false;
    if ( m_Chunks.empty() ) return;
    // The slots above queued their textures through QueueSrvResourceForRelease, which defers twice. Queued after
    // them with the same two steps, the heaps go right behind the last texture placed in them.
    m_Engine->QueueAfterFrameRetired( [engine = m_Engine, chunks = std::move( m_Chunks )]() mutable {
        engine->QueueAfterFrameRetired( [chunks = std::move( chunks )]() {} );
    } );
    m_Chunks.clear();
}
