#include "../pch.h"
#include "D3D12TilePool.h"
#include <chrono>

bool D3D12TilePool::Allocate( uint32_t count, std::vector<Tile>& out ) {
    if ( count == 0 ) return true;
    std::unique_lock lock( m_Mutex );
    auto available = [&] {
        size_t n = 0;
        for ( const auto& f : m_Free ) n += f.size();
        return n;
    };
    while ( available() < count ) {
        // Creating a heap can take milliseconds: not under the lock the render thread needs to free tiles.
        lock.unlock();
        std::scoped_lock grow( m_GrowMutex );
        lock.lock();
        if ( available() >= count ) break;   // another loader grew the pool meanwhile
        lock.unlock();
        const auto start = std::chrono::steady_clock::now();
        D3D12_HEAP_DESC desc = {};
        desc.SizeInBytes = uint64_t( kTilesPerHeap ) * kTileBytes;
        desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        // Textures only: valid on every resource heap tier.
        desc.Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
        Microsoft::WRL::ComPtr<Rhi::Heap> heap;
        // Every tile is filled before a view reaches it, so clearing 32 MB is wasted; older Windows lacks the flag.
        D3D12_HEAP_DESC notZeroed = desc;
        notZeroed.Flags |= D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
        if ( FAILED( m_Device->CreateHeap( &notZeroed, heap.GetAddressOf() ) ) && FAILED( m_Device->CreateHeap( &desc, heap.GetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12TilePool: heap creation failed at {} MB", HeapBytes() >> 20 );
            return false;
        }
        heap->SetName( L"TextureTiles" );
        std::vector<uint32_t> free( kTilesPerHeap );
        for ( uint32_t i = 0; i < kTilesPerHeap; ++i ) free[i] = kTilesPerHeap - 1 - i;   // pop_back hands out 0, 1, 2...
        lock.lock();
        m_Heaps.push_back( std::move( heap ) );
        m_Free.push_back( std::move( free ) );
        m_HeapCount.store( static_cast<uint32_t>( m_Heaps.size() ), std::memory_order_relaxed );
        Logging::Inf( "D3D12TilePool: {} MB of texture tiles, last heap took {:.1f} ms", HeapBytes() >> 20,
            std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count() );
    }
    // Fullest heap first that can take them all, so one texture's tiles stay in one heap where possible.
    uint32_t best = UINT32_MAX;
    for ( uint32_t h = 0; h < m_Free.size(); ++h ) {
        if ( m_Free[h].size() >= count && ( best == UINT32_MAX || m_Free[h].size() < m_Free[best].size() ) ) best = h;
    }
    uint32_t left = count;
    auto take = [&]( uint32_t h ) {
        auto& f = m_Free[h];
        while ( left && !f.empty() ) {
            out.push_back( { h, f.back() } );
            f.pop_back();
            --left;
        }
    };
    if ( best != UINT32_MAX ) take( best );
    for ( uint32_t h = 0; left && h < m_Free.size(); ++h ) take( h );
    m_UsedTiles.fetch_add( count, std::memory_order_relaxed );
    return true;
}

void D3D12TilePool::Free( const std::vector<Tile>& tiles ) {
    if ( tiles.empty() ) return;
    std::scoped_lock lock( m_Mutex );
    for ( const Tile& t : tiles ) m_Free[t.Heap].push_back( t.Index );
    m_UsedTiles.fetch_sub( tiles.size(), std::memory_order_relaxed );
}

Rhi::Heap* D3D12TilePool::GetHeap( uint32_t index ) {
    std::scoped_lock lock( m_Mutex );
    return index < m_Heaps.size() ? m_Heaps[index].Get() : nullptr;
}
