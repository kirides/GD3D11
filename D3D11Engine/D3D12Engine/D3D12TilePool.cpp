#include "../pch.h"
#include "D3D12TilePool.h"

bool D3D12TilePool::Allocate( uint32_t count, std::vector<Tile>& out ) {
    if ( count == 0 ) return true;
    std::scoped_lock lock( m_Mutex );
    uint32_t available = 0;
    for ( const auto& f : m_Free ) available += static_cast<uint32_t>( f.size() );
    while ( available < count ) {
        D3D12_HEAP_DESC desc = {};
        desc.SizeInBytes = uint64_t( kTilesPerHeap ) * kTileBytes;
        desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        // Textures only: valid on every resource heap tier.
        desc.Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
        Microsoft::WRL::ComPtr<Rhi::Heap> heap;
        if ( FAILED( m_Device->CreateHeap( &desc, heap.GetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12TilePool: heap creation failed at {} MB", HeapBytes() >> 20 );
            return false;
        }
        heap->SetName( L"TextureTiles" );
        std::vector<uint32_t> free( kTilesPerHeap );
        for ( uint32_t i = 0; i < kTilesPerHeap; ++i ) free[i] = kTilesPerHeap - 1 - i;   // pop_back hands out 0, 1, 2...
        m_Heaps.push_back( std::move( heap ) );
        m_Free.push_back( std::move( free ) );
        m_HeapCount.store( static_cast<uint32_t>( m_Heaps.size() ), std::memory_order_relaxed );
        available += kTilesPerHeap;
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
