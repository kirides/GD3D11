#pragma once

/** zstd for the on-disk blob caches (WorldMeshCache, MeshOptimizeCache): a payload is split into chunks of
    at most kChunkBytes uncompressed, each one independent standard zstd frame. That size is what
    DirectStorage recommends per Zstd request, so a later D3D12 path could read chunks straight to GPU memory.

    Layout: u32 payload size, u32 chunk count, u32 compressed size per chunk, then the frames back to back. */

#include <cstdint>
#include <cstring>
#include <vector>

#include <zstd.h>

namespace ZstdChunks {
    constexpr size_t kChunkBytes = 256u << 10;
    constexpr int kLevel = 3;   // ~85 MB/s to compress (once, on a worker), ~0.5 GB/s to decompress; level 6+ saves only 2-3%

    /** Appends the packed form of `payload` to `out`; false if zstd failed (out is then left as it was). */
    inline bool Pack( const std::vector<uint8_t>& payload, std::vector<uint8_t>& out ) {
        const size_t start = out.size();
        const uint32_t size = static_cast<uint32_t>( payload.size() );
        const uint32_t chunks = static_cast<uint32_t>( ( payload.size() + kChunkBytes - 1 ) / kChunkBytes );
        out.resize( start + 8 + 4 * chunks );
        memcpy( out.data() + start, &size, 4 );
        memcpy( out.data() + start + 4, &chunks, 4 );
        for ( uint32_t c = 0; c < chunks; ++c ) {
            const size_t offset = c * kChunkBytes;
            const size_t bytes = ( std::min )( kChunkBytes, payload.size() - offset );
            const size_t frameStart = out.size();
            out.resize( frameStart + ZSTD_compressBound( bytes ) );
            const size_t packed = ZSTD_compress( out.data() + frameStart, out.size() - frameStart, payload.data() + offset, bytes, kLevel );
            if ( ZSTD_isError( packed ) ) {
                out.resize( start );
                return false;
            }
            out.resize( frameStart + packed );
            const uint32_t packed32 = static_cast<uint32_t>( packed );
            memcpy( out.data() + start + 8 + 4 * c, &packed32, 4 );
        }
        return true;
    }

    /** Unpacks what Pack wrote at [p, end) into `payload`; false on any size mismatch or zstd error. */
    inline bool Unpack( const uint8_t* p, const uint8_t* end, std::vector<uint8_t>& payload, uint32_t maxSize ) {
        uint32_t size = 0, chunks = 0;
        if ( end - p < 8 ) return false;
        memcpy( &size, p, 4 );
        memcpy( &chunks, p + 4, 4 );
        if ( size > maxSize || chunks != ( size + kChunkBytes - 1 ) / kChunkBytes || static_cast<size_t>( end - p - 8 ) < 4ull * chunks ) return false;
        const uint8_t* sizes = p + 8;
        const uint8_t* frame = sizes + 4 * chunks;
        payload.resize( size );
        for ( uint32_t c = 0; c < chunks; ++c ) {
            uint32_t packed = 0;
            memcpy( &packed, sizes + 4 * c, 4 );
            const size_t bytes = ( std::min )( kChunkBytes, static_cast<size_t>( size ) - c * kChunkBytes );
            if ( static_cast<size_t>( end - frame ) < packed ) return false;
            const size_t got = ZSTD_decompress( payload.data() + c * kChunkBytes, bytes, frame, packed );
            if ( ZSTD_isError( got ) || got != bytes ) return false;
            frame += packed;
        }
        return true;
    }
}
