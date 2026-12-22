#pragma once
#include "../RHI/Rhi.h"
#include <wrl/client.h>
#include <mutex>
#include <vector>
#include <atomic>

/** 64 KB tiles for reserved (tiled) textures, carved out of fixed-size heaps that are created on demand.
    Thread safe: loader threads allocate, the per-frame cleanup frees. Heaps are kept once created (a reserved
    resource may still name a freed tile until it is remapped or destroyed, and those mappings must not outlive
    their heap), so the pool's size is the peak residency. */
class D3D12TilePool {
public:
    static constexpr UINT kTileBytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    static constexpr UINT kTilesPerHeap = 512;   // 32 MB heaps

    struct Tile {
        uint32_t Heap;
        uint32_t Index;   // tile offset inside the heap
    };

    explicit D3D12TilePool( Rhi::Device* device ) : m_Device( device ) {}

    /** Appends `count` tiles to `out`, from as few heaps as it can; false (nothing taken) if a heap can't be created. */
    bool Allocate( uint32_t count, std::vector<Tile>& out );
    void Free( const std::vector<Tile>& tiles );
    Rhi::Heap* GetHeap( uint32_t index );

    uint64_t HeapBytes() const { return m_HeapCount.load( std::memory_order_relaxed ) * uint64_t( kTilesPerHeap ) * kTileBytes; }
    uint64_t UsedBytes() const { return m_UsedTiles.load( std::memory_order_relaxed ) * uint64_t( kTileBytes ); }

private:
    Rhi::Device* m_Device;
    std::mutex m_Mutex;       // short: the render thread takes it too
    std::mutex m_GrowMutex;   // loader threads only, held while a heap is created; taken before m_Mutex
    std::vector<Microsoft::WRL::ComPtr<Rhi::Heap>> m_Heaps;
    std::vector<std::vector<uint32_t>> m_Free;   // per heap, free tile indices
    std::atomic<uint32_t> m_HeapCount{ 0 };
    std::atomic<uint64_t> m_UsedTiles{ 0 };
};

/** One UpdateTileMappings call, recorded by a loader thread and issued on the copy queue ahead of the copy batch
    that fills those tiles (D3D12GraphicsEngine::QueueTileMapping). Null Heap = unmap. */
struct D3D12TileMapping {
    Microsoft::WRL::ComPtr<Rhi::Resource> Resource;
    Rhi::Heap* Heap = nullptr;   // owned by the pool, which outlives every mapping
    std::vector<D3D12_TILED_RESOURCE_COORDINATE> Coords;
    std::vector<D3D12_TILE_REGION_SIZE> Sizes;
    std::vector<D3D12_TILE_RANGE_FLAGS> Flags;
    std::vector<UINT> Offsets;
    std::vector<UINT> Counts;
};
