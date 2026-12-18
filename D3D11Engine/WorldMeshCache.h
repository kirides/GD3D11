#pragma once

/** On-disk cache of the finished world-section meshes (WorldConverter's BuildWorldMeshBuffers): welded
    vertices with tangents, optimized indices, shadow indices and triangle clusters. A world loaded before
    skips that work and only uploads the buffers.

    One SQLite file per mod (cache\worldmesh_<game>.db), keyed by a hash of the mesh's input triangle list
    plus the settings that change the output, so a changed world or setting just misses. Gated by
    GothicRendererSettings::WorldMeshCache. Bump kFormatVersion whenever the build steps change their output.
    Record: "GWMC", version, the key's check half, then the payload (the four vectors) packed by ZstdChunks. */

#include "VertexTypes.h"
#include "WorldObjects.h"
#include "SqliteBlobStore.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "ZstdChunks.h"
#include "CacheKey.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace WorldMeshCache {
    constexpr uint32_t kFormatVersion = 4;
    constexpr uint32_t kMaxElements = 16u << 20;   // sanity cap against a corrupted record
    inline std::atomic<uint32_t> g_Hits{ 0 }, g_Misses{ 0 };   // per world conversion, logged by ConvertWorldMesh

    inline CacheKey Key( const std::vector<ExVertexStruct>& vertices, uint32_t flags ) {
        CacheKeyHasher h( ( static_cast<uint64_t>( kFormatVersion ) << 32 ) | flags );
        h.Add( vertices.data(), vertices.size() * sizeof( ExVertexStruct ) );
        return h.Finish();
    }

    inline SqliteBlobStore& GetStore() {
        // The mod is fixed for the whole session
        static SqliteBlobStore s_store( [] {
            std::string game = Engine::GAPI->GetGameName();
            for ( char& c : game ) if ( !std::isalnum( static_cast<unsigned char>( c ) ) && c != '-' ) c = '_';
            return Engine::GAPI->GetStartDirectory() + R"(\system\GD3D11\cache\worldmesh_)" + game + ".db";
        }() );
        return s_store;
    }

    template<typename T> void AppendVector( std::vector<uint8_t>& buf, const std::vector<T>& v ) {
        const uint32_t n = static_cast<uint32_t>( v.size() );
        buf.insert( buf.end(), reinterpret_cast<const uint8_t*>( &n ), reinterpret_cast<const uint8_t*>( &n ) + 4 );
        if ( n ) buf.insert( buf.end(), reinterpret_cast<const uint8_t*>( v.data() ), reinterpret_cast<const uint8_t*>( v.data() ) + n * sizeof( T ) );
    }
    template<typename T> bool ReadVector( const uint8_t*& p, const uint8_t* end, std::vector<T>& out ) {
        uint32_t n = 0;
        if ( end - p < 4 ) return false;
        memcpy( &n, p, 4 );
        p += 4;
        if ( n > kMaxElements || static_cast<size_t>( end - p ) < n * sizeof( T ) ) return false;
        out.resize( n );
        if ( n ) memcpy( out.data(), p, n * sizeof( T ) );
        p += n * sizeof( T );
        return true;
    }

    /** Fills the mesh's Vertices/Indices/ShadowIndices/Clusters from the cache; false (mesh untouched) on a miss. */
    inline bool TryLoad( const CacheKey& key, WorldMeshInfo* mesh ) {
        std::vector<uint8_t> blob;
        if ( !GetStore().TryGet( key.Row, blob ) || blob.size() < 16 || memcmp( blob.data(), "GWMC", 4 ) != 0 ) return false;
        uint32_t version = 0;
        uint64_t storedKey = 0;
        memcpy( &version, blob.data() + 4, 4 );
        memcpy( &storedKey, blob.data() + 8, 8 );
        std::vector<uint8_t> payload;
        if ( version != kFormatVersion || storedKey != key.Check
            || !ZstdChunks::Unpack( blob.data() + 16, blob.data() + blob.size(), payload, kMaxElements * 64u ) ) return false;
        const uint8_t* p = payload.data();
        const uint8_t* end = payload.data() + payload.size();
        std::vector<ExVertexStruct> vertices;
        std::vector<VERTEX_INDEX> indices, shadowIndices;
        std::vector<MeshCluster> clusters;
        if ( !ReadVector( p, end, vertices ) || !ReadVector( p, end, indices ) || !ReadVector( p, end, shadowIndices )
            || !ReadVector( p, end, clusters ) || vertices.empty() || indices.empty() ) return false;
        mesh->Vertices = std::move( vertices );
        mesh->Indices = std::move( indices );
        mesh->ShadowIndices = std::move( shadowIndices );
        mesh->Clusters = std::move( clusters );
        return true;
    }

    inline void Store( const CacheKey& key, const WorldMeshInfo* mesh ) {
        if ( mesh->Vertices.empty() || mesh->Indices.empty() ) return;
        std::vector<uint8_t> payload;
        payload.reserve( 16 + mesh->Vertices.size() * sizeof( ExVertexStruct )
            + ( mesh->Indices.size() + mesh->ShadowIndices.size() ) * sizeof( VERTEX_INDEX ) + mesh->Clusters.size() * sizeof( MeshCluster ) );
        AppendVector( payload, mesh->Vertices );
        AppendVector( payload, mesh->Indices );
        AppendVector( payload, mesh->ShadowIndices );
        AppendVector( payload, mesh->Clusters );

        std::vector<uint8_t> blob( 16 );
        memcpy( blob.data(), "GWMC", 4 );
        memcpy( blob.data() + 4, &kFormatVersion, 4 );
        memcpy( blob.data() + 8, &key.Check, 8 );
        if ( !ZstdChunks::Pack( payload, blob ) ) return;
        GetStore().Put( key.Row, blob.data(), blob.size() );
    }
}
