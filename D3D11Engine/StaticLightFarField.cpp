#include "pch.h"
#include "StaticLightFarField.h"
#include "CompiledLightmaps.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "zCBspTree.h"
#include "WorldObjects.h"
#include "WorldMeshSection.h"
#include "ThreadPool.h"
#include "VertexPacking.h"
#include "zCVob.h"
#include "zCVobLight.h"
#include "zCModel.h"
#include "oCMobInter.h"
#include "WorldConverter.h"
#include "SkeletalNodeAttachments.h"
#include "zCMaterial.h"
#include "zCTexture.h"
#include "CacheKey.h"
#include "SqliteBlobStore.h"
#include "ZstdChunks.h"
#include <mutex>
#include <condition_variable>
#include <array>

namespace {
    constexpr uint32_t kCacheMagic = 0x46464C53;   // 'SLFF'
    constexpr uint32_t kMaxCacheEntries = 8u << 20;   // sanity cap against a corrupted record
    constexpr uint32_t kCacheVersion = 10;   // bump with every change to what the bake computes
    constexpr float kLightFactor = 1.2f;           // BuildFrameLightBuffer / CullLights RGB scale
    constexpr uint32_t kWorldOwner = UINT32_MAX;     // Tri::Owner of world-mesh triangles (VOBs: their index)
    constexpr uint32_t kSkipNone = UINT32_MAX - 1;   // Occluded(): no owner is skipped
    constexpr uint32_t kModelOwner = 0x40000000u;    // set in the owner of furniture triangles, on top of the index
    constexpr float kSurfaceBias = 4.0f;           // ray start off the surface, world units
    constexpr float kLightRadius = 20.0f;          // soft shadows: shadow rays aim at points this far around the flame
    constexpr int kLightSamples = 16;              // centre + 15 sphere points; 4 first, all only where those disagree
    constexpr float kCornerPull = 15.0f;           // corner samples move this far into their triangle
    constexpr float kLightClearance = 8.0f;        // ignore hits this close to the light; wall torches sit ~20 from the wall
    constexpr float kMaxLampVobSize = 300.0f;      // bbox diagonal: a VOB this small around the light is its lamp
    constexpr float kLargeVobSize = 400.0f;        // bbox diagonal: sampled around its shell, not at its centre
    constexpr float kShellOffset = 20.0f;          // shell samples sit this far outside the bbox
    constexpr float kVobOmniFactor = 0.5f;         // a VOB has no normal: average facing
    constexpr float kVobFarMax = 4.0f;             // VOB irradiance range of the 8-bit sqrt encoding
    constexpr float kGridCell = 2000.0f;
    constexpr float kMinOccluderVobSize = 150.0f;  // bbox diagonal; props smaller than this cast nothing
    constexpr size_t kRecheckFrames = 120;
    constexpr double kMinRebakeSeconds = 5.0;
    constexpr size_t kMaxUnmatchedVertices = 32;   // more geometry than this changed: re-bake

    /** Wall clock: ZenGin's timer stands still during a world load. */
    double NowSeconds() {
        return std::chrono::duration<double>( std::chrono::steady_clock::now().time_since_epoch() ).count();
    }

    uint32_t PackRGB9E5( float r, float g, float b ) {
        constexpr float kMax = 65408.0f;
        r = std::clamp( r, 0.0f, kMax ); g = std::clamp( g, 0.0f, kMax ); b = std::clamp( b, 0.0f, kMax );
        const float m = std::max( r, std::max( g, b ) );
        if ( m < 1.0e-6f ) return 0;
        int e = std::max( -16, static_cast<int>( std::floor( std::log2( m ) ) ) ) + 16;
        float denom = std::exp2( static_cast<float>( e - 15 - 9 ) );
        if ( static_cast<int>( std::floor( m / denom + 0.5f ) ) == 512 ) { denom *= 2.0f; ++e; }
        auto q = [denom]( float v ) { return std::min( 511u, static_cast<uint32_t>( std::floor( v / denom + 0.5f ) ) ); };
        return q( r ) | ( q( g ) << 9 ) | ( q( b ) << 18 ) | ( static_cast<uint32_t>( e ) << 27 );
    }

    /** Bytes of the instance color the D3D12 VOB shader decodes; green (byte 1) stays the ground light. */
    constexpr uint32_t kVobTagBaked = 0x80, kVobTagCompiled = 0x40;   // the latter: MoverLight, byte 1 = its direction
    uint32_t PackVob( const XMFLOAT3& e, uint32_t tag = kVobTagBaked ) {
        auto enc = []( float v, float levels ) {
            return static_cast<uint32_t>( std::sqrt( std::clamp( v / kVobFarMax, 0.0f, 1.0f ) ) * levels + 0.5f );
        };
        // byte 0 = blue, byte 2 = red, byte 3 = 2-bit tag + 6-bit green (a plain 0xFF alpha never decodes)
        return enc( e.z, 255.0f ) | ( enc( e.x, 255.0f ) << 16 ) | ( ( tag | enc( e.y, 63.0f ) ) << 24 );
    }

    XMFLOAT3 DecodeOct( uint32_t packed ) {
        const float x = static_cast<int16_t>( packed & 0xFFFF ) / 32767.0f;
        const float y = static_cast<int16_t>( packed >> 16 ) / 32767.0f;
        XMFLOAT3 n( x, y, 1.0f - std::abs( x ) - std::abs( y ) );
        const float t = std::clamp( -n.z, 0.0f, 1.0f );
        n.x += n.x >= 0.0f ? -t : t;
        n.y += n.y >= 0.0f ? -t : t;
        XMStoreFloat3( &n, XMVector3Normalize( XMLoadFloat3( &n ) ) );
        return n;
    }

    // --- Cache: entries keyed by content, not by index. The wrapped vertex order follows a map keyed by material
    // pointers, so it differs on every launch; validity is an order-independent hash of what the bake read.
    uint64_t Mix( uint64_t x ) {   // splitmix64 finalizer
        x += 0x9E3779B97F4A7C15ull;
        x = ( x ^ ( x >> 30 ) ) * 0xBF58476D1CE4E5B9ull;
        x = ( x ^ ( x >> 27 ) ) * 0x94D049BB133111EBull;
        return x ^ ( x >> 31 );
    }
    int32_t Quantize( float v ) { return static_cast<int32_t>( std::lround( v * 4.0f ) ); }

    struct CacheEntry {
        int32_t X, Y, Z;
        uint32_t Tag;     // vertex: oct normal; VOB: quantized bbox diagonal
        uint32_t Value;
    };
    CacheEntry MakeEntry( const XMFLOAT3& p, uint32_t tag ) { return { Quantize( p.x ), Quantize( p.y ), Quantize( p.z ), tag, 0 }; }
    bool EntryLess( const CacheEntry& a, const CacheEntry& b ) {
        if ( a.X != b.X ) return a.X < b.X;
        if ( a.Y != b.Y ) return a.Y < b.Y;
        if ( a.Z != b.Z ) return a.Z < b.Z;
        return a.Tag < b.Tag;
    }
    bool EntrySame( const CacheEntry& a, const CacheEntry& b ) { return a.X == b.X && a.Y == b.Y && a.Z == b.Z && a.Tag == b.Tag; }
    uint64_t EntryHash( const CacheEntry& e ) {
        const uint64_t yz = ( static_cast<uint64_t>( static_cast<uint32_t>( e.Y ) ) << 32 ) | static_cast<uint32_t>( e.Z );
        return Mix( Mix( static_cast<uint32_t>( e.X ) ) ^ yz ) ^ Mix( e.Tag );
    }

    /** The entry at the same position whose normal is closest, or null: welding can round a normal differently
        from launch to launch. `t` is the lower bound of `k` in `table`. */
    const CacheEntry* NearestNormal( const CacheEntry& k, const std::vector<CacheEntry>& table, size_t t ) {
        auto samePos = [&]( const CacheEntry& e ) { return e.X == k.X && e.Y == k.Y && e.Z == k.Z; };
        while ( t > 0 && samePos( table[t - 1] ) ) --t;
        const XMFLOAT3 n = DecodeOct( k.Tag );
        const CacheEntry* best = nullptr;
        float bestDot = 0.99f;
        for ( ; t < table.size() && samePos( table[t] ); ++t ) {
            const XMFLOAT3 e = DecodeOct( table[t].Tag );
            const float dot = n.x * e.x + n.y * e.y + n.z * e.z;
            if ( dot > bestDot ) { bestDot = dot; best = &table[t]; }
        }
        return best;
    }

    /** Fills `values` (indexed like `keys`) from a sorted cache table; returns how many keys found no entry.
        `normals`: the tags are normals, a nearly equal one matches too. `missed` collects the unmatched keys. */
    size_t MatchEntries( const std::vector<CacheEntry>& keys, const std::vector<CacheEntry>& table, std::vector<uint32_t>& values,
        bool normals, std::vector<uint32_t>* missed = nullptr ) {
        // Sort copies that carry their index in Value: sorting an index array through `keys` missed the cache
        std::vector<CacheEntry> sorted( keys );
        for ( uint32_t i = 0; i < sorted.size(); ++i ) sorted[i].Value = i;
        std::sort( sorted.begin(), sorted.end(), EntryLess );
        values.assign( keys.size(), 0 );
        size_t missing = 0, t = 0;
        for ( const CacheEntry& k : sorted ) {
            while ( t < table.size() && EntryLess( table[t], k ) ) ++t;
            if ( t < table.size() && EntrySame( table[t], k ) ) values[k.Value] = table[t].Value;
            else if ( const CacheEntry* e = normals ? NearestNormal( k, table, t ) : nullptr ) values[k.Value] = e->Value;
            else {
                ++missing;
                if ( missed ) missed->push_back( k.Value );
            }
        }
        return missing;
    }

    std::string SanitizeFileName( std::string s ) {
        for ( char& c : s ) if ( !std::isalnum( static_cast<unsigned char>( c ) ) && c != '-' ) c = '_';
        return s;
    }

    /** One database per mod (cache\farfield_<game>.db); every state of a world's lights and occluders is a row.
        Record: magic, version, check half of the key, then both entry tables packed by ZstdChunks. */
    SqliteBlobStore& GetStore() {
        static SqliteBlobStore s_store( Engine::GAPI->GetStartDirectory() + "\\system\\GD3D11\\cache\\farfield_"
            + SanitizeFileName( Engine::GAPI->GetGameName() ) + ".db" );
        return s_store;
    }

    void StoreTables( const CacheKey& key, std::vector<CacheEntry> vertices, std::vector<CacheEntry> vobs ) {
        const uint32_t counts[2] = { static_cast<uint32_t>( vertices.size() ), static_cast<uint32_t>( vobs.size() ) };
        std::vector<uint8_t> payload( sizeof( counts ) + ( vertices.size() + vobs.size() ) * sizeof( CacheEntry ) );
        memcpy( payload.data(), counts, sizeof( counts ) );
        uint8_t* p = payload.data() + sizeof( counts );
        if ( !vertices.empty() ) memcpy( p, vertices.data(), vertices.size() * sizeof( CacheEntry ) );
        if ( !vobs.empty() ) memcpy( p + vertices.size() * sizeof( CacheEntry ), vobs.data(), vobs.size() * sizeof( CacheEntry ) );
        vertices = {};   // ~15 MB in Khorinis, not needed next to the compressed copy
        vobs = {};
        std::vector<uint8_t> blob( 16 );
        memcpy( blob.data(), &kCacheMagic, 4 );
        memcpy( blob.data() + 4, &kCacheVersion, 4 );
        memcpy( blob.data() + 8, &key.Check, 8 );
        if ( !ZstdChunks::Pack( payload, blob ) ) return;
        GetStore().Put( key.Row, blob.data(), blob.size() );
        GetStore().FlushUsage();   // the load's own flush is over by now
    }

    /** False on a miss or a damaged record; `result` says which. */
    bool LoadTables( const CacheKey& key, std::vector<CacheEntry>& vertices, std::vector<CacheEntry>& vobs, std::string& result ) {
        std::vector<uint8_t> blob, payload;
        if ( !GetStore().TryGet( key.Row, blob ) ) return false;
        result = "damaged cache record";
        uint32_t head[2] = {}, counts[2] = {};
        uint64_t check = 0;
        if ( blob.size() < 16 ) return false;
        memcpy( head, blob.data(), 8 );
        memcpy( &check, blob.data() + 8, 8 );
        if ( head[0] != kCacheMagic || head[1] != kCacheVersion || check != key.Check
            || !ZstdChunks::Unpack( blob.data() + 16, blob.data() + blob.size(), payload, kMaxCacheEntries * sizeof( CacheEntry ) )
            || payload.size() < sizeof( counts ) ) return false;
        memcpy( counts, payload.data(), sizeof( counts ) );
        if ( payload.size() != sizeof( counts ) + ( static_cast<uint64_t>( counts[0] ) + counts[1] ) * sizeof( CacheEntry ) ) return false;
        const CacheEntry* e = reinterpret_cast<const CacheEntry*>( payload.data() + sizeof( counts ) );
        vertices.assign( e, e + counts[0] );
        vobs.assign( e + counts[0], e + counts[0] + counts[1] );
        return true;
    }

    /** Order-independent within a triangle (rotated indices) and exact: welding never moves a position. */
    uint64_t PositionHash( const XMFLOAT3& p ) {
        uint32_t b[3];
        memcpy( b, &p, sizeof( b ) );
        return Mix( ( static_cast<uint64_t>( b[0] ) << 32 | b[1] ) ^ Mix( b[2] ) );
    }

    struct Aabb {
        XMFLOAT3 Min{ FLT_MAX, FLT_MAX, FLT_MAX }, Max{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
        void Add( const XMFLOAT3& p ) {
            Min = { std::min( Min.x, p.x ), std::min( Min.y, p.y ), std::min( Min.z, p.z ) };
            Max = { std::max( Max.x, p.x ), std::max( Max.y, p.y ), std::max( Max.z, p.z ) };
        }
        bool Overlaps( const Aabb& o ) const {
            return Min.x <= o.Max.x && Max.x >= o.Min.x && Min.y <= o.Max.y && Max.y >= o.Min.y
                && Min.z <= o.Max.z && Max.z >= o.Min.z;
        }
        bool Contains( const XMFLOAT3& p ) const {
            return p.x >= Min.x && p.x <= Max.x && p.y >= Min.y && p.y <= Max.y && p.z >= Min.z && p.z <= Max.z;
        }
    };

    struct Tri { XMFLOAT3 V0, E1, E2; uint32_t Owner; };

    /** Bytes the bake jobs may hold at once for their per-light triangles, BVHs and sample lists. The process is
        32-bit and the bake runs during the world load, next to everything else loading: with a big modded world,
        a few wide-range lights baked side by side took the address space past 4 GB. A light larger than this
        runs alone. */
    class BakeMemoryBudget {
    public:
        explicit BakeMemoryBudget( uint64_t cap ) : m_Cap( cap ) {}
        void Acquire( uint64_t bytes ) {
            std::unique_lock lock( m_Mutex );
            m_Cv.wait( lock, [&] { return m_Used == 0 || m_Used + bytes <= m_Cap; } );
            m_Used += bytes;
        }
        void Release( uint64_t bytes ) {
            {
                std::scoped_lock lock( m_Mutex );
                m_Used -= bytes;
            }
            m_Cv.notify_all();
        }
    private:
        std::mutex m_Mutex;
        std::condition_variable m_Cv;
        uint64_t m_Used = 0;
        const uint64_t m_Cap;
    };
    constexpr uint64_t kBakeMemoryBudget = 160ull << 20;

    /** Shadow-ray BVH over one light's occluders; built per light and thrown away. */
    class TriBvh {
    public:
        /** Reorders the triangles in place (no index or centroid arrays: a wide-range light in a large world
            has millions of occluders, and the bake runs in a 32-bit process). */
        void Build( std::vector<Tri>&& tris ) {
            m_Tris = std::move( tris );
            m_Nodes.clear();
            if ( m_Tris.empty() ) return;
            m_Nodes.reserve( m_Tris.size() / 2 + 1 );
            m_Nodes.emplace_back();
            Subdivide( 0, 0, static_cast<uint32_t>( m_Tris.size() ) );
        }

        /** Any hit along origin + dir * t, t in (0, tMax), ignoring the triangles of `skipOwner` (and all furniture). */
        bool Occluded( const XMFLOAT3& o, const XMFLOAT3& d, float tMax, uint32_t skipOwner, bool skipModels = false ) const {
            if ( m_Nodes.empty() ) return false;
            const XMFLOAT3 inv( 1.0f / ( d.x != 0.0f ? d.x : 1e-20f ), 1.0f / ( d.y != 0.0f ? d.y : 1e-20f ),
                1.0f / ( d.z != 0.0f ? d.z : 1e-20f ) );
            uint32_t stack[64];
            uint32_t sp = 0;
            stack[sp++] = 0;
            while ( sp ) {
                const Node& n = m_Nodes[stack[--sp]];
                if ( !RayBox( n, o, inv, tMax ) ) continue;
                if ( n.Count ) {
                    for ( uint32_t i = 0; i < n.Count; ++i ) {
                        const Tri& t = m_Tris[n.First + i];
                        if ( t.Owner != skipOwner && !( skipModels && t.Owner >> 30 == kModelOwner >> 30 ) && RayTri( t, o, d, tMax ) ) return true;
                    }
                } else if ( sp + 2 <= 64 ) {
                    stack[sp++] = n.First;
                    stack[sp++] = n.First + 1;
                }
            }
            return false;
        }

    private:
        struct Node { XMFLOAT3 Min; uint32_t First; XMFLOAT3 Max; uint32_t Count; };

        static XMFLOAT3 Centroid( const Tri& t ) {
            return XMFLOAT3( t.V0.x + ( t.E1.x + t.E2.x ) / 3.0f, t.V0.y + ( t.E1.y + t.E2.y ) / 3.0f,
                t.V0.z + ( t.E1.z + t.E2.z ) / 3.0f );
        }

        void Subdivide( uint32_t nodeIndex, uint32_t first, uint32_t count ) {
            Aabb box, cbox;
            for ( uint32_t i = first; i < first + count; ++i ) {
                const Tri& t = m_Tris[i];
                box.Add( t.V0 );
                box.Add( XMFLOAT3( t.V0.x + t.E1.x, t.V0.y + t.E1.y, t.V0.z + t.E1.z ) );
                box.Add( XMFLOAT3( t.V0.x + t.E2.x, t.V0.y + t.E2.y, t.V0.z + t.E2.z ) );
                cbox.Add( Centroid( t ) );
            }
            m_Nodes[nodeIndex].Min = box.Min;
            m_Nodes[nodeIndex].Max = box.Max;
            if ( count <= 4 ) {
                m_Nodes[nodeIndex].First = first;
                m_Nodes[nodeIndex].Count = count;
                return;
            }
            const XMFLOAT3 ext( cbox.Max.x - cbox.Min.x, cbox.Max.y - cbox.Min.y, cbox.Max.z - cbox.Min.z );
            const int axis = ext.x > ext.y && ext.x > ext.z ? 0 : ( ext.y > ext.z ? 1 : 2 );
            auto key = [axis]( const Tri& t ) {
                const XMFLOAT3 c = Centroid( t );
                return axis == 0 ? c.x : ( axis == 1 ? c.y : c.z );
            };
            const uint32_t mid = first + count / 2;
            std::nth_element( m_Tris.begin() + first, m_Tris.begin() + mid, m_Tris.begin() + first + count,
                [&]( const Tri& a, const Tri& b ) { return key( a ) < key( b ); } );
            const uint32_t left = static_cast<uint32_t>( m_Nodes.size() );
            m_Nodes.emplace_back();
            m_Nodes.emplace_back();
            m_Nodes[nodeIndex].First = left;
            m_Nodes[nodeIndex].Count = 0;
            Subdivide( left, first, mid - first );
            Subdivide( left + 1, mid, first + count - mid );
        }

        static bool RayBox( const Node& n, const XMFLOAT3& o, const XMFLOAT3& inv, float tMax ) {
            float t0 = 0.0f, t1 = tMax;
            const float lo[3] = { ( n.Min.x - o.x ) * inv.x, ( n.Min.y - o.y ) * inv.y, ( n.Min.z - o.z ) * inv.z };
            const float hi[3] = { ( n.Max.x - o.x ) * inv.x, ( n.Max.y - o.y ) * inv.y, ( n.Max.z - o.z ) * inv.z };
            for ( int a = 0; a < 3; ++a ) {
                t0 = std::max( t0, std::min( lo[a], hi[a] ) );
                t1 = std::min( t1, std::max( lo[a], hi[a] ) );
            }
            return t0 <= t1;
        }

        static bool RayTri( const Tri& t, const XMFLOAT3& o, const XMFLOAT3& d, float tMax ) {
            const XMVECTOR D = XMLoadFloat3( &d ), E1 = XMLoadFloat3( &t.E1 ), E2 = XMLoadFloat3( &t.E2 );
            const XMVECTOR P = XMVector3Cross( D, E2 );
            const float det = XMVectorGetX( XMVector3Dot( E1, P ) );
            if ( std::abs( det ) < 1e-8f ) return false;
            const float invDet = 1.0f / det;
            const XMVECTOR T = XMVectorSubtract( XMLoadFloat3( &o ), XMLoadFloat3( &t.V0 ) );
            const float u = XMVectorGetX( XMVector3Dot( T, P ) ) * invDet;
            if ( u < 0.0f || u > 1.0f ) return false;
            const XMVECTOR Q = XMVector3Cross( T, E1 );
            const float v = XMVectorGetX( XMVector3Dot( D, Q ) ) * invDet;
            if ( v < 0.0f || u + v > 1.0f ) return false;
            const float dist = XMVectorGetX( XMVector3Dot( E2, Q ) ) * invDet;
            return dist > 0.0f && dist < tMax;
        }

        std::vector<Tri> m_Tris;
        std::vector<Node> m_Nodes;
    };

    struct LightSnap {
        zCVobLight* Vob;
        XMFLOAT3 Pos;
        float Range;
        XMFLOAT3 Color;   // linear-ish, already scaled by kLightFactor like the GPU light
    };

    struct ClusterRef {
        const WorldMeshInfo* Mesh;
        uint32_t IndexOffset, IndexCount;
        Aabb Bounds;
        bool Occluder;
    };

    struct MeshRef { const MeshInfo* Mesh; XMFLOAT4X4 World; };

    struct VobRef {
        DWORD* FarFieldColor;   // the VobInfo's or SkeletalVobInfo's
        zCVob* Vob;
        XMFLOAT4X4 World;
        Aabb Bounds;
        XMFLOAT3 Center;
        float Diagonal;
        bool Moving;
        bool Occluder;
        bool HasVisual;
        bool Model = false;   // furniture (a SkeletalVobInfo)
        std::vector<MeshRef> Meshes;   // opaque sub-meshes, only for occluders
    };

    /** Uniform XZ grid of item indices; an item is listed in every cell its box overlaps. */
    class Grid {
    public:
        void Insert( const Aabb& b, uint32_t item ) {
            const int x0 = Cell( b.Min.x ), x1 = Cell( b.Max.x ), z0 = Cell( b.Min.z ), z1 = Cell( b.Max.z );
            for ( int x = x0; x <= x1; ++x )
                for ( int z = z0; z <= z1; ++z ) m_Cells[Key( x, z )].push_back( item );
        }
        void Query( const Aabb& b, std::vector<uint32_t>& out ) const {
            out.clear();
            const int x0 = Cell( b.Min.x ), x1 = Cell( b.Max.x ), z0 = Cell( b.Min.z ), z1 = Cell( b.Max.z );
            for ( int x = x0; x <= x1; ++x )
                for ( int z = z0; z <= z1; ++z ) {
                    auto it = m_Cells.find( Key( x, z ) );
                    if ( it != m_Cells.end() ) out.insert( out.end(), it->second.begin(), it->second.end() );
                }
            std::sort( out.begin(), out.end() );
            out.erase( std::unique( out.begin(), out.end() ), out.end() );
        }
        void Clear() { m_Cells.clear(); }
    private:
        static int Cell( float v ) { return static_cast<int>( std::floor( v / kGridCell ) ); }
        static uint64_t Key( int x, int z ) { return ( static_cast<uint64_t>( static_cast<uint32_t>( x ) ) << 32 ) | static_cast<uint32_t>( z ); }
        gtl::flat_hash_map<uint64_t, std::vector<uint32_t>> m_Cells;
    };

    // Alpha-tested surfaces occlude too: many opaque walls carry an alpha channel, and a leak is worse than a
    // fence that shadows a little too much. Only water-like and blended materials let light through.
    bool IsOccluderMaterial( const MeshKey& key ) {
        if ( key.Info && key.Info->MaterialType != MaterialInfo::MT_None ) return false;   // water, lava, ...
        if ( key.Material ) {
            const int f = key.Material->GetAlphaFunc();
            if ( f == zMAT_ALPHA_FUNC_BLEND || f == zMAT_ALPHA_FUNC_ADD ) return false;
        }
        return true;
    }

    XMFLOAT3 Xform( const XMFLOAT4X4& m, const XMFLOAT3& p ) {
        // ZenGin matrices are column-vector: row k dotted with (p, 1)
        return XMFLOAT3( m._11 * p.x + m._12 * p.y + m._13 * p.z + m._14,
            m._21 * p.x + m._22 * p.y + m._23 * p.z + m._24,
            m._31 * p.x + m._32 * p.y + m._33 * p.z + m._34 );
    }

    void AddOccluderMeshes( const MeshVisualInfo& visual, const XMFLOAT4X4& world, std::vector<MeshRef>& out ) {
        for ( auto& [key, meshes] : visual.MeshesByTexture )
            if ( IsOccluderMaterial( key ) )
                for ( const MeshInfo* mi : meshes ) if ( mi && !mi->Indices.empty() ) out.push_back( { mi, world } );
    }

    /** The model of a MOB made of .3DS node meshes only (beds, stoves, chests), else null: skinned and morphing
        ones deform. Queues the node meshes that nothing has drawn yet. */
    zCModel* PrepareRigidModel( SkeletalVobInfo& vi ) {
        zCModel* model = vi.VisualInfo && vi.Vob ? static_cast<zCModel*>( vi.Vob->GetVisual() ) : nullptr;
        zCArray<zCModelNodeInst*>* nodes = model ? model->GetNodeList() : nullptr;
        if ( !nodes || model->GetMeshSoftSkinList()->NumInArray > 0 ) return nullptr;
        bool any = false;
        for ( int n = 0; n < nodes->NumInArray; ++n ) {
            const zCModelNodeInst* node = nodes->Array[n];
            if ( !node || !node->ProtoNode ) return nullptr;
            if ( !node->NodeVisual ) continue;
            if ( strcmp( node->NodeVisual->GetFileExtension( 0 ), ".3DS" ) != 0 ) return nullptr;
            any = true;
        }
        if ( !any ) return nullptr;
        for ( int n = 0; n < nodes->NumInArray; ++n ) {
            zCModelNodeInst* node = nodes->Array[n];
            if ( !node->NodeVisual ) continue;
            const auto it = vi.NodeAttachments->find( n );
            const MeshVisualInfo* mvi = it != vi.NodeAttachments->end() && !it->second.empty() ? it->second[0] : nullptr;
            if ( !mvi || ( mvi->GetIsReady() && mvi->Visual != node->NodeVisual ) )
                WorldConverter::ExtractNodeVisualAsync( n, node, *vi.NodeAttachments );
        }
        return model;
    }

    float Falloff( float dist, float range ) {
        const float nd = std::clamp( 1.0f - dist / range, 0.0f, 1.0f );
        return nd * ( nd * 0.2f + 0.8f );   // PLS_ComputeRangeFalloff, as ApplyTiledLight
    }
}

struct StaticLightFarField::Impl {
    std::vector<uint32_t> Normals;        // oct-encoded, wrapped vertex order
    std::vector<uint32_t> EngineLight;    // indoor worlds: the compiled light in m_VertexIrradiance's format
    std::vector<LightSnap> Lights;        // what the current bake contains
    bool Baked = false;
    size_t LastCheckFrame = 0;
    double LastBakeTime = -1.0e9;
    bool RebakePending = false;
    bool Attempted = false;   // Bake() ran for this world: the vobs are all registered
    bool ForceRebake = false; // RequestRebake: bake now and ignore the cache
    // The last bake's validity hash and VOB table: a same-world savegame load reuses it without the cache file
    uint64_t KeptHash = 0;
    std::vector<CacheEntry> KeptVobTable;
};

StaticLightFarField::StaticLightFarField() : m( std::make_unique<Impl>() ) {}
StaticLightFarField::~StaticLightFarField() = default;

StaticLightFarField& GetStaticLightFarField() {
    static StaticLightFarField s_FarField;
    return s_FarField;
}

static XMFLOAT3 VertexLight( uint32_t bgra ) {
    constexpr float s = 1.0f / 255.0f;
    return XMFLOAT3( ( ( bgra >> 16 ) & 0xFF ) * s, ( ( bgra >> 8 ) & 0xFF ) * s, ( bgra & 0xFF ) * s );
}

/** The compiled light on the ground polygon below a VOB, as displayed: its lightmap, else the light at its corners,
    weighted by closeness. ZenGin's GetLightStatAtPos can't be used, it never got the lightmap. */
static bool GroundLight( zCVob* vob, XMFLOAT3& light ) {
    const zCPolygon* poly = vob ? vob->GetGroundPoly() : nullptr;
    if ( !poly || poly->GetNumPolyVertices() < 3 ) return false;
    const XMFLOAT3 pos = vob->GetPositionWorld();
    if ( CompiledLightmaps::Sample( poly, pos, light ) ) return true;
    light = XMFLOAT3( 0.0f, 0.0f, 0.0f );
    float total = 0.0f;
    for ( int v = 0; v < poly->GetNumPolyVertices(); ++v ) {
        const float3& p = poly->getVertices()[v]->Position;
        const float dx = p.x - pos.x, dz = p.z - pos.z;
        const float w = 1.0f / ( dx * dx + dz * dz + 100.0f );
        const XMFLOAT3 c = VertexLight( poly->getFeatures()[v]->lightStatic );
        light.x += w * c.x;
        light.y += w * c.y;
        light.z += w * c.z;
        total += w;
    }
    light = XMFLOAT3( light.x / total, light.y / total, light.z / total );
    return true;
}

float StaticLightFarField::EngineAmbient() {
    return Engine::IsModernBackend() ? 0.25f : 0.5f;   // GroundLevel saturates at a light of about 0.5
}

constexpr float kVobLightAverage = 0.65f;   // of EngineVobShade in the shaders, over a surface

float StaticLightFarField::GroundLevel( zCVob* vob ) {
    const XMFLOAT4 c = MoverLight( vob );
    const float lum = kVobLightAverage * ( 0.299f * c.x + 0.587f * c.y + 0.114f * c.z );
    return std::clamp( ( Engine::IsModernBackend() ? std::pow( lum, 2.2f ) : lum ) / EngineAmbient(), 0.0f, 1.0f );
}

/** Where a VOB's light comes from, octahedral in 4+4 bits: away from the light position ZenGin keeps per BSP leaf. */
static uint32_t EngineLightDirection( zCVob* vob ) {
    XMFLOAT3 d( -2.0f, 1.0f, 2.0f );   // ZenGin's default light
#ifdef BUILD_GOTHIC_1_08k
    const XMFLOAT3 pos = vob->GetPositionWorld();
    zCBspTree* tree = Engine::GAPI->GetLoadedWorldInfo()->BspTree;
    zCBspBase* base = tree ? tree->GetRootNode() : nullptr;
    while ( base && base->IsNode() ) {
        const zCBspNode* node = static_cast<zCBspNode*>( base );
        const XMFLOAT3& n = node->Plane.Normal;
        base = n.x * pos.x + n.y * pos.y + n.z * pos.z > node->Plane.Distance ? node->Front : node->Back;
    }
    if ( base ) {
        const XMFLOAT3 light = *reinterpret_cast<const XMFLOAT3*>( reinterpret_cast<const char*>( base ) + 0x50 );
        if ( light.x != -99.0f ) d = XMFLOAT3( light.x - pos.x, light.y - pos.y, light.z - pos.z );   // -99: none
    }
#endif
    const float sum = std::abs( d.x ) + std::abs( d.y ) + std::abs( d.z );
    if ( sum < 1e-3f ) d = XMFLOAT3( 0.0f, 1.0f, 0.0f );
    float x = d.x / std::max( sum, 1e-3f ), y = d.y / std::max( sum, 1e-3f );
    if ( d.z < 0.0f ) {
        const float ox = x;
        x = ( 1.0f - std::abs( y ) ) * ( ox >= 0.0f ? 1.0f : -1.0f );
        y = ( 1.0f - std::abs( ox ) ) * ( y >= 0.0f ? 1.0f : -1.0f );
    }
    auto q = []( float v ) { return static_cast<uint32_t>( std::clamp( v * 0.5f + 0.5f, 0.0f, 1.0f ) * 15.0f + 0.5f ); };
    return q( x ) | ( q( y ) << 4 );
}

#if defined(BUILD_GOTHIC_1_08k) && GD_HAVE_VOB_CALC_STATIC_LIGHT
/** Over dark ground ZenGin takes the light of the VOB the mover stands on, such as a bridge. */
struct FloorVobLight {
    XMFLOAT3 Pos;
    XMFLOAT3 Light;
    bool Found;
};
static gtl::flat_hash_map<uintptr_t, FloorVobLight> s_FloorVobLights;   // by VOB address, never dereferenced

static bool FloorLight( zCVob* vob, XMFLOAT3& light ) {
    zCWorld* world = vob->GetHomeWorld();
    if ( !world ) return false;
    const XMFLOAT3 pos = vob->GetPositionWorld();
    FloorVobLight& f = s_FloorVobLights.try_emplace( reinterpret_cast<uintptr_t>( vob ), FloorVobLight{ XMFLOAT3( FLT_MAX, 0, 0 ), {}, false } ).first->second;
    if ( std::abs( f.Pos.x - pos.x ) + std::abs( f.Pos.y - pos.y ) + std::abs( f.Pos.z - pos.z ) > 20.0f ) {
        const zTBBox3D box = vob->GetBBox();
        const XMFLOAT3 start( ( box.Min.x + box.Max.x ) * 0.5f, ( box.Min.y + box.Max.y ) * 0.5f, ( box.Min.z + box.Max.z ) * 0.5f );
        const XMFLOAT3 ray( 0.0f, -3000.0f, 0.0f );
        using TraceFn = int( __fastcall* )( zCWorld*, const XMFLOAT3&, const XMFLOAT3&, const zCVob*, int );
        const bool hit = reinterpret_cast<TraceFn>( GothicMemoryLocations::zCWorld::TraceRayNearestHit )( world, start, ray, vob, 0x10 ) != 0;
        zCVob* floor = hit ? *reinterpret_cast<zCVob**>( reinterpret_cast<char*>( world ) + GothicMemoryLocations::zCWorld::Offset_TraceRayFoundVob ) : nullptr;
        f = { pos, {}, floor && floor->IsStaticVob() };
        if ( f.Found ) {
            const float3 c = floor->CalcStaticLight();
            f.Light = XMFLOAT3( c.x / 255.0f, c.y / 255.0f, c.z / 255.0f );
        }
    }
    if ( f.Found ) light = f.Light;
    return f.Found;
}
#endif

XMFLOAT4 StaticLightFarField::MoverLight( zCVob* vob ) {
    XMFLOAT3 c;
    if ( GroundLight( vob, c ) ) {
#if defined(BUILD_GOTHIC_1_08k) && GD_HAVE_VOB_CALC_STATIC_LIGHT
        if ( 0.299f * c.x + 0.587f * c.y + 0.114f * c.z < 30.0f / 255.0f ) FloorLight( vob, c );
#endif
    } else c = XMFLOAT3( 160.0f / 255.0f, 160.0f / 255.0f, 160.0f / 255.0f );   // as CalcStaticLight
    return XMFLOAT4( c.x, c.y, c.z, ( EngineLightDirection( vob ) + 0.5f ) / 1024.0f );
}

static uint32_t PackCompiled( const XMFLOAT4& light ) {
    const uint32_t dir = static_cast<uint32_t>( light.w * 1024.0f );
    return PackVob( XMFLOAT3( light.x, light.y, light.z ), kVobTagCompiled ) | ( dir << 8 );
}

uint32_t StaticLightFarField::MoverFarField( zCVob* vob ) {
    return PackCompiled( MoverLight( vob ) );
}

uint32_t StaticLightFarField::VobFarField( zCVob* vob ) {
#if GD_HAVE_VOB_CALC_STATIC_LIGHT
    if ( vob->IsStaticVob() && vob->GetHomeWorld() ) {   // of a moving one it samples a lightmap that was never loaded
        const float3 c = vob->CalcStaticLight();
        constexpr float s = 1.0f / 255.0f;
        return PackCompiled( XMFLOAT4( c.x * s, c.y * s, c.z * s, ( EngineLightDirection( vob ) + 0.5f ) / 1024.0f ) );
    }
#endif
    return MoverFarField( vob );
}

void StaticLightFarField::CaptureWorldVertices( const std::vector<ExVertexStruct>& wrapped, bool indoorWorld ) {
    // A world compiled without light is one flat color: nothing to use
    m->EngineLight.clear();
    if ( indoorWorld ) {
        m->EngineLight.resize( wrapped.size() );
        size_t lit = 0;
        for ( size_t i = 0; i < wrapped.size(); ++i ) {
            const uint32_t c = wrapped[i].Color & 0x00FFFFFFu;
            const bool lightmapped = CompiledLightmaps::GetNumLayers() && wrapped[i].TexCoord2.x >= 1.0f;
            if ( lightmapped ) {
                m->EngineLight[i] = CompiledLightmaps::PackVertex( wrapped[i].TexCoord2 );
            } else {
                const XMFLOAT3 e = VertexLight( c );
                m->EngineLight[i] = PackRGB9E5( e.x, e.y, e.z );
            }
            if ( lightmapped || ( c != 0 && c != 0x00FFFFFFu ) ) ++lit;
        }
        if ( lit * 10 < wrapped.size() ) m->EngineLight = {};
    }
    m->Normals.resize( wrapped.size() );
    for ( size_t i = 0; i < wrapped.size(); ++i ) {
        float ox, oy;
        VertexPacking::EncodeOctNormal( wrapped[i].Normal, ox, oy );
        const auto q = []( float v ) { return static_cast<uint32_t>( static_cast<uint16_t>( static_cast<int16_t>( std::lround( std::clamp( v, -1.0f, 1.0f ) * 32767.0f ) ) ) ); };
        m->Normals[i] = q( ox ) | ( q( oy ) << 16 );
    }
}

static void ClearLightFlags() {
    for ( auto& [vob, info] : Engine::GAPI->GetVobLightMap() )
        if ( info ) info->FarFieldBaked = false;
}

void StaticLightFarField::Reset() {
    ClearLightFlags();
    m->Lights.clear();
    m->Normals.clear();
    m->Normals.shrink_to_fit();
    m->EngineLight = {};
    CompiledLightmaps::Reset();
#if defined(BUILD_GOTHIC_1_08k) && GD_HAVE_VOB_CALC_STATIC_LIGHT
    s_FloorVobLights.clear();
#endif
    m_EngineLight = false;
    m->Baked = false;
    m->RebakePending = false;
    m->Attempted = false;
    m->KeptHash = 0;
    m->KeptVobTable = {};
    m_VertexIrradiance.clear();
    m_VertexIrradiance.shrink_to_fit();
    ++m_Version;
}

void StaticLightFarField::Crossfade( bool active, float& nearRadius, float& invFade ) {
    const GothicRendererSettings& s = Engine::GAPI->GetRendererState().RendererSettings;
    nearRadius = s.StaticLightBakedOnly || GetStaticLightFarField().UsesEngineLight() ? -1.0e7f : s.StaticLightNearRadius;   // baked only: the bake everywhere
    invFade = active ? 1.0f / std::max( 1.0f, s.StaticLightFadeWidth ) : 0.0f;
}

bool StaticLightFarField::IsActive() const {
    return m->Baked && Engine::GAPI->GetRendererState().RendererSettings.StaticLightFarField;
}

void StaticLightFarField::Bake( const std::vector<VobInfo*>& vobs, const std::vector<SkeletalVobInfo*>& models ) {
    ZoneScopedN( "StaticLightFarField::Bake" );
    m->RebakePending = false;
    m->Attempted = true;
    m->LastBakeTime = NowSeconds();
    ClearLightFlags();
    for ( VobInfo* vi : vobs ) vi->FarFieldColor = 0;
    for ( SkeletalVobInfo* vi : models ) vi->FarFieldColor = 0;
    m->Lights.clear();
    // Kept aside: still valid if the hash below matches the last bake (same world, same lights)
    std::vector<uint32_t> keptIrradiance;
    if ( m->Baked ) keptIrradiance.swap( m_VertexIrradiance );
    m->Baked = false;
    m_EngineLight = false;
    m_VertexIrradiance.clear();
    ++m_Version;
    if ( !Engine::GAPI->GetRendererState().RendererSettings.StaticLightFarField || m->Normals.empty() ) return;

    const auto t0 = std::chrono::steady_clock::now();

    // Static level lights: never moved, not carried, not a PFX
    std::vector<VobLightInfo*> lightInfos;
    for ( auto& [vob, info] : Engine::GAPI->GetVobLightMap() ) {
        if ( !info || !vob || !info->InWorld || info->IsPFXVobLight || !vob->IsStatic() || !vob->IsEnabled() || vob->GetVobParent() ) continue;
        const float range = vob->GetLightRange();
        if ( range <= 1.0f || vob->IsRangeTooLarge() ) continue;
        const DWORD c = vob->GetLightColor();
        LightSnap s;
        s.Vob = vob;
        s.Pos = vob->GetPositionWorld();
        s.Range = range;
        s.Color = XMFLOAT3( ( ( c >> 16 ) & 0xFF ) / 255.0f * kLightFactor, ( ( c >> 8 ) & 0xFF ) / 255.0f * kLightFactor,
            ( c & 0xFF ) / 255.0f * kLightFactor );
        m->Lights.push_back( s );
        lightInfos.push_back( info );
    }

    // World clusters, in GPU vertex order terms (mesh base vertex + local index). Alongside: every vertex's cache
    // key, and the geometry hash - over the triangles' positions, since vertex welding varies between launches
    // (keys and clusters only when the result isn't kept from the last load)
    std::vector<ClusterRef> clusters;
    std::vector<CacheEntry> vertexKeys;
    uint64_t geometryHash = 0;
    std::vector<uint64_t> positionHashes;
    auto scanWorld = [&]( bool full ) {
        if ( full ) vertexKeys.assign( m->Normals.size(), CacheEntry{} );
        for ( auto& [x, row] : Engine::GAPI->GetWorldSections() ) {
            for ( auto& [z, section] : row ) {
                for ( auto& [key, mesh] : section.WorldMeshes ) {
                    if ( !mesh || mesh->Indices.empty() || mesh->CpuVertices.empty() ) continue;
                    const bool occluder = IsOccluderMaterial( key );
                    if ( !full ) {
                        positionHashes.resize( mesh->CpuVertices.size() );
                        for ( size_t i = 0; i < positionHashes.size(); ++i ) positionHashes[i] = PositionHash( mesh->CpuVertices[i].Position );
                        for ( size_t i = 0; i + 2 < mesh->Indices.size(); i += 3 ) {
                            uint64_t t = occluder ? 1 : 0;
                            for ( size_t k = 0; k < 3; ++k )
                                if ( mesh->Indices[i + k] < positionHashes.size() ) t += positionHashes[mesh->Indices[i + k]];
                            geometryHash += Mix( t );
                        }
                        continue;
                    }
                    for ( size_t i = 0; i < mesh->CpuVertices.size(); ++i ) {
                        const size_t id = mesh->BaseVertexLocation + i;
                        if ( id >= vertexKeys.size() ) break;
                        vertexKeys[id] = MakeEntry( mesh->CpuVertices[i].Position, m->Normals[id] );
                    }
                    auto add = [&]( uint32_t off, uint32_t cnt ) {
                        ClusterRef c{ mesh, off, cnt, {}, occluder };
                        for ( uint32_t i = off; i < off + cnt && i < mesh->Indices.size(); ++i )
                            if ( mesh->Indices[i] < mesh->CpuVertices.size() ) c.Bounds.Add( mesh->CpuVertices[mesh->Indices[i]].Position );
                        clusters.push_back( c );
                    };
                    if ( mesh->Clusters.empty() ) add( 0, static_cast<uint32_t>( mesh->Indices.size() ) );
                    else for ( const MeshCluster& mc : mesh->Clusters ) add( mc.IndexOffset, mc.IndexCount );
                }
            }
        }
    };
    scanWorld( false );

    // VOBs: every one is a target, the large opaque static ones also occlude
    std::vector<VobRef> vobRefs;
    vobRefs.reserve( vobs.size() + models.size() );
    size_t occludingModels = 0;
    const double waitUntil = NowSeconds() + 10.0;
    for ( VobInfo* vi : vobs ) {
        if ( !vi || !vi->Vob ) continue;
        VobRef r;
        r.FarFieldColor = &vi->FarFieldColor;
        r.Vob = vi->Vob;
        r.World = *vi->Vob->GetWorldMatrixPtr();
        const zTBBox3D& bb = vi->Vob->GetBBox();
        r.Bounds.Min = bb.Min;
        r.Bounds.Max = bb.Max;
        r.Center = XMFLOAT3( ( bb.Min.x + bb.Max.x ) * 0.5f, ( bb.Min.y + bb.Max.y ) * 0.5f, ( bb.Min.z + bb.Max.z ) * 0.5f );
        const float diag = XMVectorGetX( XMVector3Length( XMVectorSubtract( XMLoadFloat3( &bb.Max ), XMLoadFloat3( &bb.Min ) ) ) );
        auto* visual = static_cast<MeshVisualInfo*>( vi->VisualInfo );
        r.Diagonal = diag;
        r.HasVisual = visual != nullptr;
        const bool item = vi->Vob->GetVobType() == zVOB_TYPE_ITEM;
        r.Moving = !item && vi->Vob->GetSleepingMode() != 0;   // awake: rocking boats, windmill sails, a door just opening
        // In a BSP leaf = placed in the level; Gothic's staticVob flag isn't reliable on buildings.
        // What moves or can be taken casts nothing: its pose differs on every load, and so would the cache key.
        r.Occluder = visual && diag >= kMinOccluderVobSize && !r.Moving && !item
            && ( !vi->ParentBSPNodes.empty() || vi->Vob->GetFlags().StaticVob )
            && !visual->MorphMeshVisual;
        if ( r.Occluder ) {
            // Extraction was queued during the vob traversal; it finishes on the worker pool shortly
            while ( !visual->GetIsReady() && NowSeconds() < waitUntil ) std::this_thread::yield();
            if ( !visual->GetIsReady() ) r.Occluder = false;
        }
        if ( r.Occluder ) {
            AddOccluderMeshes( *visual, r.World, r.Meshes );
            r.Occluder = !r.Meshes.empty();
        }
        vobRefs.push_back( std::move( r ) );
    }
    // Furniture that is a model only so that it can be used. In the rest pose, box included: the live pose (a chest
    // left open) differs between savegames. Doors cast nothing, and neither do models that aren't usable objects.
    std::vector<std::pair<SkeletalVobInfo*, zCModel*>> rigidModels;
    for ( SkeletalVobInfo* vi : models )
        if ( zCModel* model = PrepareRigidModel( *vi ) ) rigidModels.emplace_back( vi, model );
    if ( !rigidModels.empty() ) WorldConverter::WaitForAllPendingNodeVisuals();
    std::vector<XMFLOAT4X4> restPose;
    for ( const auto& [vi, model] : rigidModels ) {
        const zCArray<zCModelNodeInst*>& nodes = *model->GetNodeList();
        VobRef r;
        r.FarFieldColor = &vi->FarFieldColor;
        r.Vob = vi->Vob;
        r.World = *vi->Vob->GetWorldMatrixPtr();
        r.Moving = false;
        r.HasVisual = true;
        r.Model = true;
        const XMMATRIX modelWorld = XMLoadFloat4x4( &r.World ) * XMMatrixScalingFromVector( model->GetModelScaleXM() );
        restPose.resize( nodes.NumInArray );
        for ( int n = 0; n < nodes.NumInArray; ++n ) {
            const zCModelNodeInst* node = nodes.Array[n];
            XMMATRIX pose = XMLoadFloat4x4( &node->ProtoNode->Transform );
            for ( int p = 0; p < n && node->ParentNode; ++p )
                if ( nodes.Array[p] == node->ParentNode ) { pose = XMLoadFloat4x4( &restPose[p] ) * pose; break; }
            XMStoreFloat4x4( &restPose[n], pose );
            const auto it = vi->NodeAttachments->find( n );
            if ( !node->NodeVisual || it == vi->NodeAttachments->end() || it->second.empty() ) continue;
            const MeshVisualInfo* visual = it->second[0];
            if ( !visual || !visual->GetIsReady() || visual->MeshesByTexture.empty() ) continue;
            XMFLOAT4X4 nodeWorld;
            XMStoreFloat4x4( &nodeWorld, modelWorld * pose );
            const XMFLOAT3 mn = visual->BBox.Min, mx = visual->BBox.Max;
            for ( int c = 0; c < 8; ++c )
                r.Bounds.Add( Xform( nodeWorld, XMFLOAT3( c & 1 ? mx.x : mn.x, c & 2 ? mx.y : mn.y, c & 4 ? mx.z : mn.z ) ) );
            AddOccluderMeshes( *visual, nodeWorld, r.Meshes );
        }
        if ( r.Bounds.Min.x > r.Bounds.Max.x ) continue;
        const XMFLOAT3 &lo = r.Bounds.Min, &hi = r.Bounds.Max;
        r.Center = XMFLOAT3( ( lo.x + hi.x ) * 0.5f, ( lo.y + hi.y ) * 0.5f, ( lo.z + hi.z ) * 0.5f );
        r.Diagonal = XMVectorGetX( XMVector3Length( XMVectorSubtract( XMLoadFloat3( &hi ), XMLoadFloat3( &lo ) ) ) );
        // By scheme name, as ZenGin picks a mob's animations: Khorinis' beds are of class oCMobDoor
        const bool door = model->GetModelName().starts_with( "DOOR" );
        r.Occluder = !r.Meshes.empty() && r.Diagonal >= kMinOccluderVobSize && !door && vi->Vob->As<oCMobInter>()
            && ( !vi->ParentBSPNodes.empty() || vi->Vob->GetFlags().StaticVob );
        if ( !r.Occluder ) r.Meshes = {};
        else ++occludingModels;
        vobRefs.push_back( std::move( r ) );
    }
    // Stable order for the cache: by position
    std::sort( vobRefs.begin(), vobRefs.end(), []( const VobRef& a, const VobRef& b ) {
        if ( a.Center.x != b.Center.x ) return a.Center.x < b.Center.x;
        if ( a.Center.y != b.Center.y ) return a.Center.y < b.Center.y;
        return a.Center.z < b.Center.z;
        } );

    // Validity: bake version, lights, world geometry and the occluding VOBs - all order-independent
    uint64_t hash = Mix( kCacheVersion ) ^ Mix( geometryHash );
    for ( const LightSnap& l : m->Lights ) {
        const CacheEntry e = MakeEntry( l.Pos, static_cast<uint32_t>( Quantize( l.Range ) ) );
        const uint64_t rgb = ( static_cast<uint64_t>( Quantize( l.Color.x * 255.0f ) ) << 40 )
            ^ ( static_cast<uint64_t>( Quantize( l.Color.y * 255.0f ) ) << 20 ) ^ static_cast<uint64_t>( Quantize( l.Color.z * 255.0f ) );
        hash += Mix( EntryHash( e ) ^ Mix( rgb ) );
    }
    std::vector<CacheEntry> vobKeys;
    vobKeys.reserve( vobRefs.size() );
    for ( const VobRef& r : vobRefs ) {
        vobKeys.push_back( MakeEntry( r.Center, static_cast<uint32_t>( Quantize( r.Diagonal ) ) ) );
        if ( !r.Occluder ) continue;
        uint64_t tris = 0;
        for ( const MeshRef& ref : r.Meshes ) tris += ref.Mesh->Indices.size();
        const uint64_t rot = ( static_cast<uint64_t>( static_cast<uint32_t>( Quantize( r.World._11 * 1000.0f ) ) ) << 32 )
            | static_cast<uint32_t>( Quantize( r.World._13 * 1000.0f ) );
        hash += Mix( EntryHash( vobKeys.back() ) ^ Mix( tris ) ^ Mix( rot ) );
    }

    const WorldInfo* world = Engine::GAPI->GetLoadedWorldInfo();
    const std::string worldName = world ? world->WorldName : std::string( "unknown" );
    CacheKeyHasher keyHasher( kCacheVersion );
    keyHasher.Add( worldName.data(), worldName.size() );
    keyHasher.AddPod( hash );
    const CacheKey cacheKey = keyHasher.Finish();
    // The one-file-per-world caches before the database
    DeleteFileA( ( std::string( ENGINE_BASE_DIR ) + "cache\\FarField_" + SanitizeFileName( Engine::GAPI->GetGameName() ) + "_"
        + SanitizeFileName( worldName ) + ".bin" ).c_str() );
    const uint32_t vertexCount = static_cast<uint32_t>( m->Normals.size() );
    const uint32_t vobCount = static_cast<uint32_t>( vobRefs.size() );

    std::vector<uint32_t> vobPacked( vobCount, 0 );
    std::vector<uint32_t> missedVobs;
    bool fromCache = false;
    const bool ignoreCache = m->ForceRebake;
    m->ForceRebake = false;
    std::string cacheResult = ignoreCache ? "rebake requested" : "not in the cache";
    const bool kept = !ignoreCache && hash == m->KeptHash && keptIrradiance.size() == vertexCount;
    if ( kept ) {
        // Same world and lights as the last bake (a savegame load without a world change)
        m_VertexIrradiance.swap( keptIrradiance );
        MatchEntries( vobKeys, m->KeptVobTable, vobPacked, false, &missedVobs );
        fromCache = true;
        cacheResult = "kept from the last load";
    } else if ( !ignoreCache ) {
        std::vector<CacheEntry> vertexTable, vobTable;
        if ( LoadTables( cacheKey, vertexTable, vobTable, cacheResult ) ) {
            scanWorld( true );
            const size_t missing = MatchEntries( vertexKeys, vertexTable, m_VertexIrradiance, true );
            if ( missing > kMaxUnmatchedVertices ) {
                cacheResult = std::format( "{} vertices not in the cache", missing );
                m_VertexIrradiance.clear();
            } else {
                MatchEntries( vobKeys, vobTable, vobPacked, false, &missedVobs );
                fromCache = true;
                cacheResult = "cache hit";
                m->KeptVobTable = std::move( vobTable );
            }
        }
    }
    // VOBs the cached bake didn't have (dropped items, script inserts) are baked alone, except moving ones:
    // OnVobMoved clears theirs anyway
    std::vector<uint8_t> bakeVob( vobCount, fromCache ? 0 : 1 );
    size_t newVobs = 0;
    for ( uint32_t i : missedVobs )
        if ( fromCache && vobRefs[i].HasVisual && !vobRefs[i].Moving ) { bakeVob[i] = 1; ++newVobs; }
    if ( !fromCache || newVobs ) {
        if ( clusters.empty() ) scanWorld( true );
        Grid clusterGrid, vobGrid;
        for ( uint32_t i = 0; i < clusters.size(); ++i ) clusterGrid.Insert( clusters[i].Bounds, i );
        for ( uint32_t i = 0; i < vobRefs.size(); ++i ) vobGrid.Insert( vobRefs[i].Bounds, i );

        std::vector<XMFLOAT3> vertexAccum( fromCache ? 0 : vertexCount, XMFLOAT3( 0, 0, 0 ) );
        std::vector<XMFLOAT3> vobAccum( vobCount, XMFLOAT3( 0, 0, 0 ) );
        std::mutex accumMutex;
        BakeMemoryBudget memoryBudget( kBakeMemoryBudget );
        const std::vector<uint32_t>& normals = m->Normals;

        auto bakeLight = [&]( const LightSnap& L, std::vector<uint32_t>& scratch ) {
            Aabb sphereBox;
            sphereBox.Min = XMFLOAT3( L.Pos.x - L.Range, L.Pos.y - L.Range, L.Pos.z - L.Range );
            sphereBox.Max = XMFLOAT3( L.Pos.x + L.Range, L.Pos.y + L.Range, L.Pos.z + L.Range );
            const float rangeSq = L.Range * L.Range;
            auto inRange = [&]( const XMFLOAT3& p ) {
                const float dx = p.x - L.Pos.x, dy = p.y - L.Pos.y, dz = p.z - L.Pos.z;
                return dx * dx + dy * dy + dz * dz < rangeSq;
            };

            if ( fromCache ) {   // only lights that may reach a new VOB
                bool any = false;
                vobGrid.Query( sphereBox, scratch );
                for ( uint32_t vi : scratch ) any = any || ( bakeVob[vi] && vobRefs[vi].Bounds.Overlaps( sphereBox ) );
                if ( !any ) return;
            }

            std::vector<Tri> tris;
            // One sample per triangle corner, pulled into that triangle: a vertex on a wall seam is shared by
            // (or sits beside) surfaces on both sides, and must only be lit if every one of them sees the light
            struct VertTarget { uint32_t Id; XMFLOAT3 Pos; XMFLOAT3 ToCentroid; };
            std::vector<VertTarget> targets;
            std::vector<uint32_t> vobTargets;

            // Twice over the same geometry: first only counting, so the memory is reserved (and waited for, see
            // BakeMemoryBudget) before anything is allocated, then collecting into vectors of the exact size.
            bool hasModels = false;
            size_t triCount = 0, targetCount = 0, vobTargetCount = 0;
            auto gather = [&]( bool emit ) {
                clusterGrid.Query( sphereBox, scratch );
                for ( uint32_t ci : scratch ) {
                    const ClusterRef& c = clusters[ci];
                    if ( !c.Bounds.Overlaps( sphereBox ) ) continue;
                    const auto& verts = c.Mesh->CpuVertices;
                    const auto& idx = c.Mesh->Indices;
                    for ( uint32_t i = c.IndexOffset; i + 2 < c.IndexOffset + c.IndexCount && i + 2 < idx.size(); i += 3 ) {
                        if ( idx[i] >= verts.size() || idx[i + 1] >= verts.size() || idx[i + 2] >= verts.size() ) continue;
                        const XMFLOAT3& p0 = verts[idx[i]].Position;
                        const XMFLOAT3& p1 = verts[idx[i + 1]].Position;
                        const XMFLOAT3& p2 = verts[idx[i + 2]].Position;
                        Aabb tb; tb.Add( p0 ); tb.Add( p1 ); tb.Add( p2 );
                        if ( !tb.Overlaps( sphereBox ) ) continue;
                        if ( c.Occluder ) {
                            if ( emit ) tris.push_back( { p0, XMFLOAT3( p1.x - p0.x, p1.y - p0.y, p1.z - p0.z ),
                                XMFLOAT3( p2.x - p0.x, p2.y - p0.y, p2.z - p0.z ), kWorldOwner } );
                            else ++triCount;
                        }
                        if ( fromCache ) continue;
                        const XMFLOAT3 centroid( ( p0.x + p1.x + p2.x ) / 3.0f, ( p0.y + p1.y + p2.y ) / 3.0f, ( p0.z + p1.z + p2.z ) / 3.0f );
                        for ( int k = 0; k < 3; ++k ) {
                            const XMFLOAT3& p = verts[idx[i + k]].Position;
                            if ( !inRange( p ) ) continue;
                            if ( !emit ) { ++targetCount; continue; }
                            targets.push_back( { c.Mesh->BaseVertexLocation + idx[i + k], p,
                                XMFLOAT3( centroid.x - p.x, centroid.y - p.y, centroid.z - p.z ) } );
                        }
                    }
                }
                vobGrid.Query( sphereBox, scratch );
                for ( uint32_t vi : scratch ) {
                    const VobRef& r = vobRefs[vi];
                    if ( !r.Bounds.Overlaps( sphereBox ) ) continue;
                    if ( bakeVob[vi] && ( r.Diagonal > kLargeVobSize || inRange( r.Center ) ) ) {
                        if ( emit ) vobTargets.push_back( vi );
                        else ++vobTargetCount;
                    }
                    if ( !r.Occluder || ( r.Diagonal <= kMaxLampVobSize && r.Bounds.Contains( L.Pos ) ) ) continue;   // its lamp, not its house
                    for ( const auto& [mi, meshWorld] : r.Meshes ) {
                        const size_t vertexCount = mi->Vertices.size();
                        for ( size_t i = 0; i + 2 < mi->Indices.size(); i += 3 ) {
                            if ( mi->Indices[i] >= vertexCount || mi->Indices[i + 1] >= vertexCount || mi->Indices[i + 2] >= vertexCount ) continue;
                            const XMFLOAT3 p0 = Xform( meshWorld, mi->Vertices[mi->Indices[i]].Position );
                            const XMFLOAT3 p1 = Xform( meshWorld, mi->Vertices[mi->Indices[i + 1]].Position );
                            const XMFLOAT3 p2 = Xform( meshWorld, mi->Vertices[mi->Indices[i + 2]].Position );
                            Aabb tb; tb.Add( p0 ); tb.Add( p1 ); tb.Add( p2 );
                            if ( !tb.Overlaps( sphereBox ) ) continue;
                            if ( emit ) tris.push_back( { p0, XMFLOAT3( p1.x - p0.x, p1.y - p0.y, p1.z - p0.z ),
                                XMFLOAT3( p2.x - p0.x, p2.y - p0.y, p2.z - p0.z ), r.Model ? vi | kModelOwner : vi } );
                            else ++triCount;
                            hasModels = hasModels || r.Model;
                        }
                    }
                }
            };
            gather( false );
            if ( targetCount == 0 && vobTargetCount == 0 ) return;
            if ( triCount > 1000000 )
                Logging::Inf( "StaticLightFarField: light at ({:.0f}, {:.0f}, {:.0f}) range {:.0f} covers {} triangles, {} vertex and {} VOB samples",
                    L.Pos.x, L.Pos.y, L.Pos.z, L.Range, triCount, targetCount, vobTargetCount );

            // Triangles + BVH nodes, the corner samples and their results, the VOB samples
            const uint64_t bytes = triCount * ( sizeof( Tri ) + 16 )
                + targetCount * ( sizeof( VertTarget ) + sizeof( std::pair<uint32_t, XMFLOAT3> ) )
                + vobTargetCount * ( sizeof( uint32_t ) + sizeof( std::pair<uint32_t, XMFLOAT3> ) );
            memoryBudget.Acquire( bytes );
            struct Release {
                BakeMemoryBudget& B; uint64_t N;
                ~Release() { B.Release( N ); }
            } release{ memoryBudget, bytes };
            tris.reserve( triCount );
            targets.reserve( targetCount );
            vobTargets.reserve( vobTargetCount );
            gather( true );

            std::sort( targets.begin(), targets.end(), []( const VertTarget& a, const VertTarget& b ) { return a.Id < b.Id; } );

            TriBvh bvh;
            bvh.Build( std::move( tris ) );

            // Traced from the light outward, so the clearance skips the lamp's own geometry
            // Points on the flame for soft shadows: the centre, plus the sphere points the centre itself can see,
            // so none of them ends up behind the wall a torch hangs on
            static const std::array<XMFLOAT3, kLightSamples - 1> s_sphere = [] {
                std::array<XMFLOAT3, kLightSamples - 1> d{};
                for ( int k = 0; k < kLightSamples - 1; ++k ) {   // Fibonacci sphere
                    const float y = 1.0f - 2.0f * ( k + 0.5f ) / ( kLightSamples - 1 );
                    const float r = std::sqrt( std::max( 0.0f, 1.0f - y * y ) );
                    const float phi = k * 2.39996323f;
                    d[k] = XMFLOAT3( r * std::cos( phi ), y, r * std::sin( phi ) );
                }
                return d;
            }();
            XMFLOAT3 lightPts[kLightSamples];
            int lightPtCount = 0;
            lightPts[lightPtCount++] = L.Pos;
            for ( const XMFLOAT3& d : s_sphere )
                if ( !bvh.Occluded( L.Pos, d, kLightRadius, kSkipNone ) )
                    lightPts[lightPtCount++] = XMFLOAT3( L.Pos.x + d.x * kLightRadius, L.Pos.y + d.y * kLightRadius, L.Pos.z + d.z * kLightRadius );

            // Traced from the light outward, so the clearance skips the lamp's own geometry
            auto visibleFrom = [&]( const XMFLOAT3& from, const XMFLOAT3& p, uint32_t owner, bool skipModels ) {
                XMFLOAT3 dir( p.x - from.x, p.y - from.y, p.z - from.z );
                const float dist = std::sqrt( dir.x * dir.x + dir.y * dir.y + dir.z * dir.z );
                if ( dist < 1.0f ) return true;
                dir = XMFLOAT3( dir.x / dist, dir.y / dist, dir.z / dist );
                const float start = std::min( kLightClearance, dist * 0.5f );
                const XMFLOAT3 o( from.x + dir.x * start, from.y + dir.y * start, from.z + dir.z * start );
                return !bvh.Occluded( o, dir, dist - start, owner, skipModels );
            };
            // Fraction of the flame p sees: 4 spread samples, all of them only in a penumbra
            auto visible = [&]( const XMFLOAT3& p, uint32_t owner, bool skipModels = false ) -> float {
                static constexpr int kFirst[4] = { 0, 1, 6, 11 };
                int hits = 0, tested = 0;
                for ( int k : kFirst ) {
                    if ( k >= lightPtCount ) continue;
                    hits += visibleFrom( lightPts[k], p, owner, skipModels ) ? 1 : 0;
                    ++tested;
                }
                if ( hits == 0 || hits == tested ) return hits ? 1.0f : 0.0f;
                for ( int k = 0; k < lightPtCount; ++k ) {
                    if ( k == 0 || k == 1 || k == 6 || k == 11 ) continue;
                    hits += visibleFrom( lightPts[k], p, owner, skipModels ) ? 1 : 0;
                    ++tested;
                }
                return static_cast<float>( hits ) / static_cast<float>( tested );
            };

            std::vector<std::pair<uint32_t, XMFLOAT3>> vertOut;
            vertOut.reserve( targets.size() );
            for ( size_t g = 0; g < targets.size(); ) {
                size_t end = g + 1;
                while ( end < targets.size() && targets[end].Id == targets[g].Id ) ++end;
                const VertTarget& t = targets[g];
                const size_t first = g;
                g = end;
                if ( t.Id >= normals.size() ) continue;
                const XMFLOAT3 n = DecodeOct( normals[t.Id] );
                const XMFLOAT3 lp( L.Pos.x - t.Pos.x, L.Pos.y - t.Pos.y, L.Pos.z - t.Pos.z );
                const float dist = std::sqrt( lp.x * lp.x + lp.y * lp.y + lp.z * lp.z );
                if ( dist < 1.0f || dist >= L.Range ) continue;
                const float ndl = ( n.x * lp.x + n.y * lp.y + n.z * lp.z ) / dist;
                if ( ndl <= 0.0f ) continue;
                auto length = []( const XMFLOAT3& v ) { return std::sqrt( v.x * v.x + v.y * v.y + v.z * v.z ); };
                auto sample = [&]( const XMFLOAT3& in, float f ) {   // f of the way from the corner to the centroid
                    return XMFLOAT3( t.Pos.x + in.x * f + n.x * kSurfaceBias, t.Pos.y + in.y * f + n.y * kSurfaceBias,
                        t.Pos.z + in.z * f + n.z * kSurfaceBias );
                };
                // The darkest corner wins, so a seam vertex never carries light past its wall
                float vis = 1.0f;
                bool furniture = false;
                for ( size_t c = first; c < end && vis > 0.0f; ++c ) {
                    const float len = length( targets[c].ToCentroid );
                    const XMFLOAT3 p = sample( targets[c].ToCentroid, len > 1e-3f ? std::min( kCornerPull, len * 0.5f ) / len : 0.0f );
                    float v = visible( p, kSkipNone );
                    if ( v < 1.0f && hasModels ) {
                        const float open = visible( p, kSkipNone, true );
                        furniture = furniture || open > v;
                        v = open;
                    }
                    vis = std::min( vis, v );
                }
                if ( vis <= 0.0f ) continue;
                // Furniture darkens by the share of the surrounding triangles it covers: one corner under a bed must
                // not black out a whole wall
                if ( furniture ) {
                    float lit = 0.0f, all = 0.0f;
                    for ( size_t c = first; c < end; ++c ) {
                        const XMFLOAT3& in = targets[c].ToCentroid;
                        const float area = in.x * in.x + in.y * in.y + in.z * in.z;
                        for ( float f : { 0.1f, 0.4f, 0.7f, 1.0f } ) {
                            const XMFLOAT3 p = sample( in, f );
                            lit += area * f * visible( p, kSkipNone );
                            all += area * f * visible( p, kSkipNone, true );
                        }
                    }
                    if ( all > 0.0f ) vis *= lit / all;
                    if ( vis <= 0.0f ) continue;
                }
                const float w = Falloff( dist, L.Range ) * ndl * vis;
                vertOut.emplace_back( t.Id, XMFLOAT3( L.Color.x * w, L.Color.y * w, L.Color.z * w ) );
            }
            std::vector<std::pair<uint32_t, XMFLOAT3>> vobOut;
            for ( uint32_t vi : vobTargets ) {
                const VobRef& r = vobRefs[vi];
                float w = 0.0f;
                if ( r.Diagonal > kLargeVobSize ) {
                    // A building's centre is inside it: average 8 corners + 6 face centres just outside its shell,
                    // with its own walls occluding, so interior lights stay inside
                    const XMFLOAT3 half( ( r.Bounds.Max.x - r.Bounds.Min.x ) * 0.5f + kShellOffset,
                        ( r.Bounds.Max.y - r.Bounds.Min.y ) * 0.5f + kShellOffset, ( r.Bounds.Max.z - r.Bounds.Min.z ) * 0.5f + kShellOffset );
                    static const float kDirs[14][3] = {
                        { -1, -1, -1 }, { 1, -1, -1 }, { -1, 1, -1 }, { 1, 1, -1 }, { -1, -1, 1 }, { 1, -1, 1 }, { -1, 1, 1 }, { 1, 1, 1 },
                        { -1, 0, 0 }, { 1, 0, 0 }, { 0, -1, 0 }, { 0, 1, 0 }, { 0, 0, -1 }, { 0, 0, 1 } };
                    for ( const auto& d : kDirs ) {
                        const XMFLOAT3 p( r.Center.x + d[0] * half.x, r.Center.y + d[1] * half.y, r.Center.z + d[2] * half.z );
                        const XMFLOAT3 lp( L.Pos.x - p.x, L.Pos.y - p.y, L.Pos.z - p.z );
                        const float dist = std::sqrt( lp.x * lp.x + lp.y * lp.y + lp.z * lp.z );
                        if ( dist >= L.Range ) continue;
                        w += Falloff( dist, L.Range ) * visible( p, kSkipNone );
                    }
                    w *= kVobOmniFactor / 14.0f;
                } else {
                    const XMFLOAT3& p = r.Center;
                    const XMFLOAT3 lp( L.Pos.x - p.x, L.Pos.y - p.y, L.Pos.z - p.z );
                    const float dist = std::sqrt( lp.x * lp.x + lp.y * lp.y + lp.z * lp.z );
                    if ( dist >= L.Range ) continue;
                    w = Falloff( dist, L.Range ) * kVobOmniFactor * visible( p, r.Model ? vi | kModelOwner : vi );
                }
                if ( w > 0.0f ) vobOut.emplace_back( vi, XMFLOAT3( L.Color.x * w, L.Color.y * w, L.Color.z * w ) );
            }

            std::scoped_lock lock( accumMutex );
            for ( const auto& [id, c] : vertOut ) {
                XMFLOAT3& a = vertexAccum[id];
                a.x += c.x; a.y += c.y; a.z += c.z;
            }
            for ( const auto& [id, c] : vobOut ) {
                XMFLOAT3& a = vobAccum[id];
                a.x += c.x; a.y += c.y; a.z += c.z;
            }
        };

        // Lights in a strided split so neighbours (similar cost) spread across the workers
        const size_t lightCount = m->Lights.size();
        const size_t jobs = std::max<size_t>( 1, std::min<size_t>( lightCount, Engine::WorkerThreadPool->getNumThreads() * 2 ) );
        std::vector<std::future<void>> futures;
        futures.reserve( jobs );
        for ( size_t j = 0; j < jobs; ++j ) {
            futures.emplace_back( Engine::WorkerThreadPool->enqueue( [&, j]( const std::stop_token& ) {
                ZoneScopedN( "StaticLightFarField bake job" );
                std::vector<uint32_t> scratch;
                for ( size_t i = j; i < lightCount; i += jobs ) bakeLight( m->Lights[i], scratch );
                } ).future );
        }
        for ( auto& f : futures ) if ( f.valid() ) f.wait();

        for ( uint32_t i = 0; i < vobCount; ++i ) if ( bakeVob[i] ) vobPacked[i] = PackVob( vobAccum[i] );
        if ( !fromCache ) {
            m_VertexIrradiance.resize( vertexCount );
            for ( uint32_t i = 0; i < vertexCount; ++i )
                m_VertexIrradiance[i] = PackRGB9E5( vertexAccum[i].x, vertexAccum[i].y, vertexAccum[i].z );
            vertexAccum = {};

            // Sorted content-keyed tables
            std::vector<CacheEntry> vobTable = vobKeys;
            for ( uint32_t i = 0; i < vertexCount; ++i ) vertexKeys[i].Value = m_VertexIrradiance[i];
            for ( uint32_t i = 0; i < vobCount; ++i ) vobTable[i].Value = vobPacked[i];
            std::sort( vertexKeys.begin(), vertexKeys.end(), EntryLess );
            std::sort( vobTable.begin(), vobTable.end(), EntryLess );
            m->KeptVobTable = vobTable;
            // Compressing takes ~0.2 s in Khorinis
            Engine::WorkerThreadPool->enqueue( [cacheKey, vertices = std::move( vertexKeys ), vobTable = std::move( vobTable )]( const std::stop_token& ) mutable {
                StoreTables( cacheKey, std::move( vertices ), std::move( vobTable ) );
                } );
        }
    }

    if ( !m->EngineLight.empty() && m->EngineLight.size() == vertexCount ) {
        // Indoor world: the light it was compiled with instead of our bake
        m_VertexIrradiance = m->EngineLight;
        for ( uint32_t i = 0; i < vobCount; ++i ) vobPacked[i] = VobFarField( vobRefs[i].Vob );
        m_EngineLight = true;
        hash = 0;   // m_VertexIrradiance is not the bake any more: nothing to keep for the next load
    }
    for ( uint32_t i = 0; i < vobCount; ++i ) *vobRefs[i].FarFieldColor = vobPacked[i];
    for ( VobLightInfo* info : lightInfos ) info->FarFieldBaked = true;
    m->Baked = true;
    m->KeptHash = hash;
    ++m_Version;

    const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
    Logging::Inf( "StaticLightFarField: {} lights, {} vertices, {} vobs ({} models, {} cast) {} in {:.0f} ms ({}, {} new vobs baked{})",
        m->Lights.size(), vertexCount, vobCount, rigidModels.size(), occludingModels, fromCache ? "loaded from cache" : "baked", ms, cacheResult, newVobs, m_EngineLight ? ", indoor world: compiled light" : "" );
}

void StaticLightFarField::RequestRebake() {
    m->ForceRebake = true;
}

bool StaticLightFarField::NeedsRebake() {
    const GothicRendererSettings& s = Engine::GAPI->GetRendererState().RendererSettings;
    if ( !s.StaticLightFarField ) {
        // Switched off: forget the bake so every light shades normally again
        if ( m->Baked ) {
            ClearLightFlags();
            m->Baked = false;
            m->Lights.clear();
            m_VertexIrradiance.clear();
            ++m_Version;
        }
        return false;
    }
    if ( m->Normals.empty() || !m->Attempted ) return false;   // no world, or still loading it
    if ( m->ForceRebake ) return true;
    const double now = NowSeconds();
    if ( !m->Baked ) return now - m->LastBakeTime >= kMinRebakeSeconds;

    const size_t frame = Engine::GAPI->GetFrameNumber();
    if ( frame - m->LastCheckFrame >= kRecheckFrames ) {
        m->LastCheckFrame = frame;
        const auto& lightMap = Engine::GAPI->GetVobLightMap();
        for ( const LightSnap& l : m->Lights ) {
            const auto it = lightMap.find( l.Vob );
            bool changed = it == lightMap.end() || !it->second;
            if ( !changed ) {
                zCVobLight* vob = l.Vob;
                const XMFLOAT3 p = vob->GetPositionWorld();
                // Not the range: range animations change it every frame
                changed = !it->second->InWorld || !vob->IsEnabled() || std::abs( p.x - l.Pos.x ) > 1.0f || std::abs( p.y - l.Pos.y ) > 1.0f
                    || std::abs( p.z - l.Pos.z ) > 1.0f;
                // Until the re-bake it shades as a normal light; the stale bake still holds it
                if ( changed ) it->second->FarFieldBaked = false;
            }
            if ( changed ) m->RebakePending = true;
        }
    }
    return m->RebakePending && now - m->LastBakeTime >= kMinRebakeSeconds;
}
