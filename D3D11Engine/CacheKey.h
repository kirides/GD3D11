#pragma once

/** 128-bit content key for the on-disk blob caches: two independent 64-bit word hashes in one pass.
    Row is the SQLite row key, Check is stored in the record and compared on load, so a 64-bit collision
    of Row alone is a miss, not someone else's mesh. */

#include <cstddef>
#include <cstdint>
#include <cstring>

struct CacheKey {
    uint64_t Row = 0;
    uint64_t Check = 0;
    bool operator==( const CacheKey& o ) const { return Row == o.Row && Check == o.Check; }
};

class CacheKeyHasher {
public:
    explicit CacheKeyHasher( uint64_t seed = 0 ) : m_a( 0x9E3779B97F4A7C15ull ^ seed ), m_b( 0xC2B2AE3D27D4EB4Full + seed ) {}

    void Add( const void* data, size_t size ) {
        const uint8_t* p = static_cast<const uint8_t*>( data );
        m_length += size;
        size_t i = 0;
        for ( ; i + 8 <= size; i += 8 ) {
            uint64_t w;
            memcpy( &w, p + i, 8 );
            Mix( w );
        }
        if ( i < size ) {
            uint64_t w = 0;
            memcpy( &w, p + i, size - i );
            Mix( w ^ ( static_cast<uint64_t>( size - i ) << 56 ) );
        }
    }
    template<typename T> void AddPod( const T& v ) { Add( &v, sizeof( T ) ); }

    CacheKey Finish() const {
        return { Final( m_a ^ m_length ), Final( m_b ^ ( m_length * 0x9E3779B97F4A7C15ull ) ) };
    }

private:
    void Mix( uint64_t w ) {
        m_a = ( m_a ^ ( w * 0x87C37B91114253D5ull ) ) * 0x4CF5AD432745937Full;
        m_a ^= m_a >> 31;
        m_b = ( m_b + ( w ^ ( w >> 29 ) ) * 0xBF58476D1CE4E5B9ull ) * 0x94D049BB133111EBull;
        m_b ^= m_b >> 32;
    }
    static uint64_t Final( uint64_t h ) {
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33;
        h *= 0xC4CEB9FE1A85EC53ull;
        return h ^ ( h >> 33 );
    }

    uint64_t m_a, m_b;
    uint64_t m_length = 0;
};
