#include "pch.h"
#include "WorldConverter.h"
#include "SkeletalNodeAttachments.h"
#include "TextureHeaders.h"
#include "Engine.h"
#include "BaseGraphicsEngine.h"
#include "D3D11VertexBuffer.h"
#include "zCPolygon.h"
#include "zCMaterial.h"
#include "zCTexture.h"
#include "zCVisual.h"
#include "zCVob.h"
#include "zCProgMeshProto.h"
#include "zCMeshSoftSkin.h"
#include "zCModel.h"
#include "zCMorphMesh.h"
#include "MaterialFx.h"
#include <array>
#include <atomic>
#include <bit>
#include <set>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <DirectXPackedVector.h>
#include "ConstantBufferStructs.h"
#include "zCMesh.h"
#include "zCLightmap.h"
#include "GMesh.h"
#include "WaterProfile.h"
#include "MeshModifier.h"
#include "D3D11Texture.h"
#include "D3D7\MyDirectDrawSurface7.h"
#include "zCQuadMark.h"
#include <meshoptimizer/src/meshoptimizer.h>
#include "SpatialBVH.h"
#include "MeshManager.h"
#include "MeshOptimizeCache.h"
#include "WorldMeshCache.h"
#include "SharedVisualRegistry.h"
#include "AsyncVisualExtractor.h"
#include "MorphBlend.h"
#include "MorphGpu.h"
#include "ThreadPool.h"
#include "vendor/mikktspace.h"

namespace {
    /** SkeletalMeshInfo::IndexClass: a small id per distinct skinned index list, so the D3D12 skinned instancing
        can group by a counting sort instead of hashing per frame. Content-keyed (64-bit FNV-1a over the indices
        plus their count), so it holds across NPCs, armor swaps and reloads. Extraction runs on worker threads. */
    uint32_t SkinIndexClassOf( const std::vector<VERTEX_INDEX>& indices ) {
        if ( indices.empty() ) return 0;
        uint64_t h = 1469598103934665603ull;
        const auto* bytes = reinterpret_cast<const uint8_t*>( indices.data() );
        for ( size_t i = 0, n = indices.size() * sizeof( VERTEX_INDEX ); i < n; ++i ) {
            h ^= bytes[i];
            h *= 1099511628211ull;
        }
        h ^= static_cast<uint64_t>( indices.size() ) << 40;
        static std::mutex s_Mutex;
        static std::unordered_map<uint64_t, uint32_t> s_Classes;
        std::lock_guard lock( s_Mutex );
        auto [it, added] = s_Classes.try_emplace( h, static_cast<uint32_t>( s_Classes.size() + 1 ) );
        return it->second;
    }
}
#include "VertexPacking.h"
#include "WorldMeshSection.h"
#include "StaticLightFarField.h"
#include "CompiledLightmaps.h"
#include "WorldTessOverrides.h"
#include "RHI/GpuDebug.h"
#include <chrono>
#include <thread>

extern MeshManager* s_MeshManager;

namespace {
    /** Longest edge (world units) of a sea triangle once the simulated ocean is on; the hull shader tessellates up to 64x within it. */
    constexpr float kOceanMaxEdge = 8192.0f;
    /** Longest edge of a water triangle with WaterTessellation: 64 segments of 60 units, the spacing that samples the shortest swell (~470 units) ~8 times. */
    constexpr float kWaterTessMaxEdge = 3840.0f;
    constexpr size_t kOceanSplitVertexBudget = 3000000;

    ExVertexStruct LerpVertex( const ExVertexStruct& a, const ExVertexStruct& b ) {
        ExVertexStruct r;
        r.Position = float3( ( a.Position.x + b.Position.x ) * 0.5f, ( a.Position.y + b.Position.y ) * 0.5f, ( a.Position.z + b.Position.z ) * 0.5f );
        r.Normal = float3( ( a.Normal.x + b.Normal.x ) * 0.5f, ( a.Normal.y + b.Normal.y ) * 0.5f, ( a.Normal.z + b.Normal.z ) * 0.5f );
        r.TexCoord = float2( ( a.TexCoord.x + b.TexCoord.x ) * 0.5f, ( a.TexCoord.y + b.TexCoord.y ) * 0.5f );
        r.TexCoord2 = float2( ( a.TexCoord2.x + b.TexCoord2.x ) * 0.5f, ( a.TexCoord2.y + b.TexCoord2.y ) * 0.5f );
        r.Tangent = float4( ( a.Tangent.x + b.Tangent.x ) * 0.5f, ( a.Tangent.y + b.Tangent.y ) * 0.5f, ( a.Tangent.z + b.Tangent.z ) * 0.5f, a.Tangent.w );
        r.Color = 0;
        for ( int i = 0; i < 4; ++i ) {
            reinterpret_cast<BYTE*>( &r.Color )[i] = static_cast<BYTE>( ( reinterpret_cast<const BYTE*>( &a.Color )[i] + reinterpret_cast<const BYTE*>( &b.Color )[i] ) / 2 );
        }
        return r;
    }

    /** Midpoint of an edge, computed from the endpoints in a fixed order so both triangles sharing it get bit-identical vertices. */
    ExVertexStruct EdgeMid( const ExVertexStruct& a, const ExVertexStruct& b ) {
        const bool swap = std::tie( b.Position.x, b.Position.y, b.Position.z ) < std::tie( a.Position.x, a.Position.y, a.Position.z );
        return swap ? LerpVertex( b, a ) : LerpVertex( a, b );
    }

    float EdgeLengthSq( const ExVertexStruct& a, const ExVertexStruct& b ) {
        const float dx = a.Position.x - b.Position.x, dy = a.Position.y - b.Position.y, dz = a.Position.z - b.Position.z;
        return dx * dx + dy * dy + dz * dz;
    }

    /** Splits every edge of the triangle list [first, end) longer than maxEdge at its midpoint, until none is. An edge is split
        by its own length alone, so triangles sharing it stay conforming (no T-junctions for the displaced sea). */
    void SplitLongTriangles( std::vector<ExVertexStruct>& list, size_t first, float maxEdge ) {
        std::vector<ExVertexStruct> cur( list.begin() + first, list.end() ), out;
        const float maxSq = maxEdge * maxEdge;
        for ( int pass = 0; pass < 16; ++pass ) {
            out.clear();
            out.reserve( cur.size() );
            bool any = false;
            for ( size_t i = 0; i + 2 < cur.size(); i += 3 ) {
                const ExVertexStruct &a = cur[i], &b = cur[i + 1], &c = cur[i + 2];
                const bool ab = EdgeLengthSq( a, b ) > maxSq, bc = EdgeLengthSq( b, c ) > maxSq, ca = EdgeLengthSq( c, a ) > maxSq;
                if ( !ab && !bc && !ca ) { out.push_back( a ); out.push_back( b ); out.push_back( c ); continue; }
                any = true;
                const ExVertexStruct mab = ab ? EdgeMid( a, b ) : a, mbc = bc ? EdgeMid( b, c ) : a, mca = ca ? EdgeMid( c, a ) : a;
                auto tri = [&]( const ExVertexStruct& p, const ExVertexStruct& q, const ExVertexStruct& r ) { out.push_back( p ); out.push_back( q ); out.push_back( r ); };
                if ( ab && bc && ca ) { tri( a, mab, mca ); tri( mab, b, mbc ); tri( mca, mbc, c ); tri( mab, mbc, mca ); }
                else if ( ab && bc ) { tri( mab, b, mbc ); tri( a, mab, mbc ); tri( a, mbc, c ); }
                else if ( bc && ca ) { tri( mbc, c, mca ); tri( a, b, mbc ); tri( a, mbc, mca ); }
                else if ( ca && ab ) { tri( a, mab, mca ); tri( mab, b, c ); tri( mab, c, mca ); }
                else if ( ab ) { tri( a, mab, c ); tri( mab, b, c ); }
                else if ( bc ) { tri( a, b, mbc ); tri( a, mbc, c ); }
                else { tri( a, b, mca ); tri( mca, b, c ); }
            }
            cur.swap( out );
            if ( !any ) break;
            if ( cur.size() > kOceanSplitVertexBudget ) {
                Logging::Wrn( "WorldConverter: ocean triangle split stopped at {} vertices (budget); the sea stays coarser than the simulation wants.", cur.size() );
                break;
            }
        }
        list.resize( first );
        list.insert( list.end(), cur.begin(), cur.end() );
    }
}

WorldConverter::WorldConverter() {}

WorldConverter::~WorldConverter() {}

namespace {
    /** The modern renderer draws the world from the wrapped mesh and everything else from its arenas, so section
        and VOB meshes get no GPU buffers of their own there; a morph mesh keeps its vertex buffer, the deform target. */
    bool MeshesOwnBuffers() {
        return !Engine::IsModernBackend();
    }

    /** The attachment arena (D3D12MeshArena) draws full indices only. */
    bool AttachmentDrawnFromArena( const MeshVisualInfo* visual ) {
        return visual->NodeAttachment && Engine::IsModernBackend();
    }

    /** After OptimizeMeshBuffers, which is all a mesh without buffers of its own needs the objects for. */
    void DropMeshBuffers( MeshInfo* mesh ) {
        mesh->MeshVertexBuffer.reset();
        mesh->MeshIndexBuffer.reset();
    }

    void CreateShadowIndexBuffer( MeshInfo* meshInfo ) {
        if ( !meshInfo || meshInfo->ShadowIndices.empty() ) {
            return;
        }

        Engine::GraphicsEngine->CreateVertexBuffer( meshInfo->MeshShadowIndexBuffer );
        meshInfo->MeshShadowIndexBuffer->Init( meshInfo->ShadowIndices.data(),
            meshInfo->ShadowIndices.size() * sizeof( VERTEX_INDEX ),
            D3D11VertexBuffer::B_INDEXBUFFER,
            D3D11VertexBuffer::U_IMMUTABLE );
    }

    /** Runs OptimizeFaces + OptimizeVertices for one sub-mesh, honoring RendererSettings.
        EnableMeshOptimization/EnableShadowIndexBuffers and reusing a prior lookup's result for
        byte-identical input this session (MeshOptimizeCache.h) - the sole call site for both.

        Turning EnableMeshOptimization off leaves indices/vertices in their as-authored order (correct,
        just worse GPU vertex-cache/fetch locality) and shadowIndices/lodIndices empty, which every
        consumer already reads as "use the render buffer / no reduced level" - see
        MeshShadowIndexBuilder.h and MeshLodBuilder.h. `lodIndices` is passed through as-is (null on
        every D3D11 call site, matching LodIndices being D3D12-only - see WorldObjects.h). */
    void OptimizeMeshBuffers( GfxVertexBuffer* vertexBuffer, std::vector<VERTEX_INDEX>& indices,
        std::vector<ExVertexStruct>& vertices, std::vector<VERTEX_INDEX>* shadowIndices,
        std::vector<VERTEX_INDEX>* lodIndices ) {
        if ( shadowIndices ) {
            shadowIndices->clear();
        }
        if ( lodIndices ) {
            lodIndices->clear();
        }

        const auto& s = Engine::GAPI->GetRendererState().RendererSettings;
        if ( !s.EnableMeshOptimization || indices.empty() || vertices.empty() ) {
            return;
        }

        std::vector<VERTEX_INDEX>* const wantShadow = s.EnableShadowIndexBuffers ? shadowIndices : nullptr;

        const CacheKey key = MeshOptimizeCache::Hash( indices, vertices, wantShadow != nullptr, lodIndices != nullptr );
        if ( MeshOptimizeCache::TryGet( key, indices, vertices, wantShadow, lodIndices, s.MeshOptimizeCacheFlags ) ) {
            return;
        }

        vertexBuffer->OptimizeFaces( indices.data(), reinterpret_cast<byte*>(vertices.data()),
            indices.size(), vertices.size(), sizeof( ExVertexStruct ) );
        vertexBuffer->OptimizeVertices( indices.data(), reinterpret_cast<byte*>(vertices.data()),
            indices.size(), vertices.size(), sizeof( ExVertexStruct ), wantShadow, lodIndices );

        MeshOptimizeCache::Put( key, indices, vertices, wantShadow, lodIndices, s.MeshOptimizeCacheFlags );
    }

    /** ZENGIN's zPMINDEX_NONE: terminator of a WedgeMap collapse chain. */
    constexpr VERTEX_INDEX PM_INDEX_NONE = 0xFFFF;

    /** Builds a reduced index list for one sub-mesh out of ZENGIN's own progressive-mesh data, at
        SHADOW_LOD_VERTEX_FRACTION of that mesh's collapse sequence.

        The .MRM/.MDM formats store a Hoppe-style edge collapse: VertexUpdates[n] gives the number of
        triangles and wedges still live once n vertex positions are active, and WedgeMap chains every
        dead wedge onto the wedge it collapsed into. Rebuilding a level is therefore just "keep the first
        numTri triangles, and pull each of their wedge indices down below numWedge" - which is exactly
        what zCProgMeshProto::RenderStaticLOD does per frame in the original engine. Because a collapse
        only ever redirects indices onto wedges that already exist, the result indexes the caller's
        unchanged vertex buffer; it is a second index buffer, not a second mesh. Winding matches the
        caller's (wedge 2,1,0).

        Returns false when the visual ships no LOD data (~2% of the vanilla .MRMs), when the sub-mesh is
        too small to be worth a buffer, or when the collapse data does not check out. */
    bool BuildProgMeshLodIndices( zCSubMesh* submesh, std::vector<VERTEX_INDEX>& outIndices ) {
        outIndices.clear();
        if ( !submesh ) {
            return false;
        }

        const int numUpdates = submesh->VertexUpdates.NumInArray;
        const int numWedges = submesh->WedgeList.NumInArray;
        const int numTris = submesh->TriList.NumInArray;

        // numUpdates <= 1 is ZENGIN's own "no LOD" marker (zCProgMeshProto::HasLOD).
        if ( numUpdates <= 1 || numWedges <= 0 || numTris < SHADOW_LOD_MIN_TRIANGLES ) {
            return false;
        }
        if ( !submesh->VertexUpdates.Array || !submesh->WedgeMap.Array
            || submesh->WedgeMap.NumInArray < numWedges ) {
            return false;
        }

        int posIndex = static_cast<int>(SHADOW_LOD_VERTEX_FRACTION * (numUpdates - 1));
        if ( posIndex < 0 ) posIndex = 0;
        if ( posIndex > numUpdates - 1 ) posIndex = numUpdates - 1;
        const zTPMVertexUpdate& update = submesh->VertexUpdates.Array[posIndex];
        const int lodTris = update.numNewTri;
        const int lodWedges = update.numNewWedge;

        // Collapsed to nothing, or no saving to be had - either way there is no point in a second buffer.
        if ( lodTris <= 0 || lodTris >= numTris || lodWedges <= 0 || lodWedges > numWedges ) {
            return false;
        }

        // Wedges below lodWedges survive as themselves; the rest follow their collapse chain down.
        static thread_local std::vector<VERTEX_INDEX> wedgeRemap;
        wedgeRemap.resize( numWedges );
        for ( int i = 0; i < lodWedges; ++i ) {
            wedgeRemap[i] = static_cast<VERTEX_INDEX>(i);
        }
        for ( int i = lodWedges; i < numWedges; ++i ) {
            int wedge = i;
            int guard = 0;
            while ( wedge >= lodWedges ) {
                const VERTEX_INDEX next = submesh->WedgeMap.Array[wedge];
                // A chain that terminates, loops, or leaves the array means the collapse data does not
                // describe this mesh - drop the whole level rather than emit indices we can't justify.
                if ( next == PM_INDEX_NONE || next >= numWedges || ++guard > numWedges ) {
                    return false;
                }
                wedge = next;
            }
            wedgeRemap[i] = static_cast<VERTEX_INDEX>(wedge);
        }

        outIndices.reserve( static_cast<size_t>(lodTris) * 3 );
        for ( int t = 0; t < lodTris; ++t ) {
            const zTPMTriangle& tri = submesh->TriList.Array[t];
            if ( tri.wedge[0] >= numWedges || tri.wedge[1] >= numWedges || tri.wedge[2] >= numWedges ) {
                return false;
            }

            const VERTEX_INDEX a = wedgeRemap[tri.wedge[2]];
            const VERTEX_INDEX b = wedgeRemap[tri.wedge[1]];
            const VERTEX_INDEX c = wedgeRemap[tri.wedge[0]];

            // Triangles whose corners collapsed onto each other have no area left. ZENGIN still submits
            // them; we drop them, which is free silhouette-neutral savings in a depth-only pass.
            if ( a == b || b == c || a == c ) {
                continue;
            }

            outIndices.emplace_back( a );
            outIndices.emplace_back( b );
            outIndices.emplace_back( c );
        }

        return !outIndices.empty();
    }

    /** Builds a position-only (float3) companion buffer in the same vertex ordering as the source
        interleaved vertices. Bound for opaque depth/shadow passes; indices remain valid because the
        ordering matches the mesh/shadow index buffers built from the same array. */
    void BuildWrappedPositionBuffer( MeshInfo* meshInfo, const std::vector<ExVertexStruct>& vertices ) {
        // D3D12 and Vulkan pull positions from the packed stream.
        if ( !meshInfo || vertices.empty() || !MeshesOwnBuffers() ) {
            return;
        }

        std::vector<float3> positions;
        positions.reserve( vertices.size() );
        for ( const auto& v : vertices ) {
            positions.emplace_back( v.Position );
        }

        Engine::GraphicsEngine->CreateVertexBuffer( meshInfo->MeshPositionBuffer );
        meshInfo->MeshPositionBuffer->Init( positions.data(),
            static_cast<unsigned int>(positions.size() * sizeof( float3 )),
            D3D11VertexBuffer::B_VERTEXBUFFER,
            D3D11VertexBuffer::U_IMMUTABLE );
    }

    // Roundness thresholds for the welded tessellation stream (cosines).
    constexpr float kTessCreaseFlat = 0.766f;    // vertex normals more than ~40 deg apart: a crease, flat
    constexpr float kTessCreaseSmooth = 0.966f;  // within ~15 deg: fully smooth
    constexpr float kTessFaceFlat = 0.0f;        // smoothing normal 90 deg off an incident face: garbage, flat
    constexpr float kTessFaceSmooth = 0.35f;     // within ~70 deg of every incident face: fully smooth

    float TessSmoothstep( float a, float b, float x ) {
        const float t = std::clamp( (x - a) / (b - a), 0.0f, 1.0f );
        return t * t * (3.0f - 2.0f * t);
    }

    constexpr float kTessMaxCurvature = 1.0f / 50.0f;  // clamp |k| (radius >= 50 cm)
    constexpr float kTessDominantQuant = 0.05f;        // dominance dot quantization, so coplanar ties fall to the mesh index


    /** Returns 1 per welded group (numbered in `order` run order) that ends an open edge (used by one triangle). Those
        positions tessellate flat so T-junctions and unwelded seams stay closed. Transient memory only. */
    std::vector<uint8_t> FindOpenEdgePins( const std::vector<ExVertexStruct>& vertices, const std::vector<unsigned int>& indices,
        const std::vector<uint32_t>& order ) {
        const auto t0 = std::chrono::steady_clock::now();
        const size_t count = vertices.size();
        const auto same = []( const float3& a, const float3& b ) {
            return std::bit_cast<uint32_t>( a.x ) == std::bit_cast<uint32_t>( b.x ) && std::bit_cast<uint32_t>( a.y ) == std::bit_cast<uint32_t>( b.y )
                && std::bit_cast<uint32_t>( a.z ) == std::bit_cast<uint32_t>( b.z );
        };

        std::vector<uint32_t> groupOf( count );
        std::vector<float3> gpos;
        for ( size_t i = 0; i < count; ++i ) {
            if ( i == 0 || !same( vertices[order[i]].Position, vertices[order[i - 1]].Position ) ) gpos.push_back( vertices[order[i]].Position );
            groupOf[order[i]] = static_cast<uint32_t>( gpos.size() - 1 );
        }
        std::vector<uint8_t> pinned( gpos.size(), 0 );

        // Unique undirected group edges as (min << 32 | max).
        std::vector<uint64_t> edges;
        edges.reserve( indices.size() );
        for ( size_t t = 0; t + 2 < indices.size(); t += 3 ) {
            const unsigned int idx[3] = { indices[t], indices[t + 1], indices[t + 2] };
            if ( idx[0] >= count || idx[1] >= count || idx[2] >= count ) continue;
            for ( int e = 0; e < 3; ++e ) {
                const uint32_t a = groupOf[idx[e]], b = groupOf[idx[( e + 1 ) % 3]];
                if ( a != b ) edges.push_back( ( static_cast<uint64_t>( std::min( a, b ) ) << 32 ) | std::max( a, b ) );
            }
        }
        std::sort( edges.begin(), edges.end() );
        // An edge only one triangle uses is open: a T-junction side, near-duplicate (unwelded) vertices or a border
        // against separate geometry. Displacing or rounding there tears the surface, so its endpoints are pinned flat.
        size_t openEdges = 0;
        for ( size_t i = 0; i < edges.size(); ) {
            size_t j = i + 1;
            while ( j < edges.size() && edges[j] == edges[i] ) ++j;
            if ( j - i == 1 ) {
                pinned[static_cast<uint32_t>( edges[i] >> 32 )] = 1;
                pinned[static_cast<uint32_t>( edges[i] )] = 1;
                ++openEdges;
            }
            i = j;
        }
        const size_t edgeCount = static_cast<size_t>( std::unique( edges.begin(), edges.end() ) - edges.begin() );

        const size_t pinCount = static_cast<size_t>( std::count( pinned.begin(), pinned.end(), uint8_t{ 1 } ) );
        Logging::Inf( "World tessellation pins: {} unique edges, {} open edges, {} pinned positions, {:.0f} ms", edgeCount, openEdges, pinCount,
            std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count() );
        return pinned;
    }

    /** Builds the welded tessellation side stream (kWorldTessStreamStride bytes per wrapped vertex): smoothing normal
        (oct snorm2x16), roundness (unorm8, bits 0-7 of dword1; bits 8-31 = WorldTessOverrides table index of the owning
        mesh or boundary entry), the dominant vertex's UV (dwords 2-3) and per-vertex curvature half kT | half kB << 16.
        Welded values are identical for every vertex at one exact position, which keeps tessellated edges crack-free.
        sectionRefs is parallel to allMeshes (the table's meshes, in wrapped vertex order). */
    void BuildWrappedTessStream( MeshInfo* meshInfo, const std::vector<ExVertexStruct>& vertices, const std::vector<unsigned int>& indices,
        const std::vector<WorldMeshInfo*>& allMeshes, std::vector<WorldTessMeshRef> sectionRefs ) {
        if ( !meshInfo || vertices.empty() ) {
            return;
        }
        const size_t count = vertices.size();
        const uint32_t meshCount = static_cast<uint32_t>( allMeshes.size() );

        // Wrapped vertex ranges are contiguous in allMeshes order; a vertex's mesh is the last start <= its id.
        std::vector<uint32_t> meshStarts( meshCount );
        for ( uint32_t i = 0; i < meshCount; ++i ) {
            meshStarts[i] = allMeshes[i]->BaseVertexLocation;
            allMeshes[i]->TessMeshIndex = i;
        }
        const auto meshOfVertex = [&]( uint32_t v ) {
            return static_cast<uint32_t>( std::upper_bound( meshStarts.begin(), meshStarts.end(), v ) - meshStarts.begin() ) - 1;
        };
        std::vector<uint32_t> groupOwner;                                // table index per welded group
        std::map<std::tuple<std::vector<uint32_t>, bool, uint32_t, bool>, uint32_t> boundaryIds;  // (mesh set, UV seam, canonical mesh, pinned) -> boundary id
        size_t seamEntries = 0;
        std::vector<const std::vector<uint32_t>*> boundarySets;
        std::vector<uint32_t> boundaryCanon;
        std::vector<uint8_t> boundaryPinned;
        std::vector<float2> groupUv;      // canonical (dominant vertex) UV per group
        std::vector<float> groupRound;    // roundness 0..1 per group
        const float dl = 1.0f / std::sqrt( 0.57f * 0.57f + 0.31f * 0.31f + 0.76f * 0.76f );
        const float domX = 0.57f * dl, domY = 0.31f * dl, domZ = 0.76f * dl;  // fixed skewed direction: axis-aligned walls never tie
        std::vector<uint32_t> runMeshes;

        // Sort by exact position bits; contiguous runs are one welded position.
        std::vector<uint32_t> order( count );
        for ( size_t i = 0; i < count; ++i ) order[i] = static_cast<uint32_t>( i );
        const auto bits = []( const ExVertexStruct& v ) {
            return std::array<uint32_t, 3>{ std::bit_cast<uint32_t>( v.Position.x ), std::bit_cast<uint32_t>( v.Position.y ), std::bit_cast<uint32_t>( v.Position.z ) };
        };
        std::sort( order.begin(), order.end(), [&]( uint32_t a, uint32_t b ) { return bits( vertices[a] ) < bits( vertices[b] ); } );

        const auto normalized = []( float x, float y, float z, float fallbackLenSq, float& ox, float& oy, float& oz ) {
            const float l2 = x * x + y * y + z * z;
            if ( l2 < fallbackLenSq ) return false;
            const float inv = 1.0f / std::sqrt( l2 );
            ox = x * inv; oy = y * inv; oz = z * inv;
            return true;
        };

        // Ends of open edges (T-junctions, unwelded seams, borders) tessellate flat (pinned), per group in run order.
        const std::vector<uint8_t> groupPinned = meshCount > 0 ? FindOpenEdgePins( vertices, indices, order ) : std::vector<uint8_t>();

        std::vector<uint32_t> groupOf( count );
        std::vector<float3> groupN;
        std::vector<float> minVertDot, minFaceDot;
        for ( size_t i = 0; i < count; ) {
            size_t j = i + 1;
            const auto key = bits( vertices[order[i]] );
            while ( j < count && bits( vertices[order[j]] ) == key ) ++j;

            float sx = 0, sy = 0, sz = 0;
            for ( size_t k = i; k < j; ++k ) {
                const float3& n = vertices[order[k]].Normal;
                float nx, ny, nz;
                if ( normalized( n.x, n.y, n.z, 1e-12f, nx, ny, nz ) ) { sx += nx; sy += ny; sz += nz; }
            }
            float3 gn{ 0, 0, 0 };
            if ( !normalized( sx, sy, sz, 1e-8f, gn.x, gn.y, gn.z ) ) {
                const float3& n = vertices[order[i]].Normal;
                if ( !normalized( n.x, n.y, n.z, 1e-12f, gn.x, gn.y, gn.z ) ) gn = float3( 0, 1, 0 );
            }

            // Dominant vertex: key ( -quantized dot( N, dominantDir ), mesh, uv bits ), lowest wins.
            std::array<int64_t, 4> domKey{ INT64_MAX, 0, 0, 0 };
            uint32_t domMesh = 0;
            float2 domUv = vertices[order[i]].TexCoord;
            for ( size_t k = i; k < j; ++k ) {
                const ExVertexStruct& vx = vertices[order[k]];
                float nx, ny, nz;
                if ( !normalized( vx.Normal.x, vx.Normal.y, vx.Normal.z, 1e-12f, nx, ny, nz ) ) { nx = gn.x; ny = gn.y; nz = gn.z; }
                const uint32_t m = meshCount > 0 ? meshOfVertex( order[k] ) : 0;
                const std::array<int64_t, 4> key4{ -static_cast<int64_t>( std::floor( (nx * domX + ny * domY + nz * domZ) / kTessDominantQuant + 0.5f ) ),
                    m, std::bit_cast<uint32_t>( vx.TexCoord.x ), std::bit_cast<uint32_t>( vx.TexCoord.y ) };
                if ( key4 < domKey ) { domKey = key4; domMesh = m; domUv = vx.TexCoord; }
            }
            groupUv.push_back( domUv );

            uint32_t owner = 0;
            if ( meshCount > 0 ) {
                runMeshes.clear();
                for ( size_t k = i; k < j; ++k ) {
                    const uint32_t m = meshOfVertex( order[k] );
                    if ( std::find( runMeshes.begin(), runMeshes.end(), m ) == runMeshes.end() ) runMeshes.push_back( m );
                }
                // A UV seam: some vertex at this position carries different texcoords (displacement must be 0 there).
                bool seam = false;
                if ( runMeshes.size() == 1 ) {
                    const float2& t0 = vertices[order[i]].TexCoord;
                    for ( size_t k = i + 1; k < j && !seam; ++k ) {
                        const float2& t = vertices[order[k]].TexCoord;
                        seam = std::bit_cast<uint32_t>( t.x ) != std::bit_cast<uint32_t>( t0.x ) || std::bit_cast<uint32_t>( t.y ) != std::bit_cast<uint32_t>( t0.y );
                    }
                }
                const bool pin = groupPinned[groupN.size()] != 0;
                if ( runMeshes.size() == 1 && !seam && !pin ) {
                    owner = runMeshes[0];
                } else {
                    std::sort( runMeshes.begin(), runMeshes.end() );
                    auto [bit, inserted] = boundaryIds.try_emplace( std::make_tuple( runMeshes, seam, domMesh, pin ), static_cast<uint32_t>( boundarySets.size() ) );
                    if ( inserted ) {
                        boundarySets.push_back( &std::get<0>( bit->first ) );
                        boundaryCanon.push_back( domMesh );
                        boundaryPinned.push_back( pin ? 1 : 0 );
                        if ( seam ) ++seamEntries;
                    }
                    owner = meshCount + bit->second;
                }
            }
            groupOwner.push_back( owner );

            float minDot = 1.0f;
            for ( size_t k = i; k < j; ++k ) {
                const float3& n = vertices[order[k]].Normal;
                float nx, ny, nz;
                if ( normalized( n.x, n.y, n.z, 1e-12f, nx, ny, nz ) ) minDot = std::min( minDot, nx * gn.x + ny * gn.y + nz * gn.z );
                groupOf[order[k]] = static_cast<uint32_t>( groupN.size() );
            }
            groupN.push_back( gn );
            minVertDot.push_back( minDot );
            i = j;
        }
        minFaceDot.assign( groupN.size(), 1.0f );

        // Face check: how far the smoothing normal strays from every incident triangle's plane normal.
        for ( size_t t = 0; t + 2 < indices.size(); t += 3 ) {
            const unsigned int ia = indices[t], ib = indices[t + 1], ic = indices[t + 2];
            if ( ia >= count || ib >= count || ic >= count ) continue;
            const float3 &a = vertices[ia].Position, &b = vertices[ib].Position, &c = vertices[ic].Position;
            const float e1x = b.x - a.x, e1y = b.y - a.y, e1z = b.z - a.z;
            const float e2x = c.x - a.x, e2y = c.y - a.y, e2z = c.z - a.z;
            float fx, fy, fz;
            if ( !normalized( e1y * e2z - e1z * e2y, e1z * e2x - e1x * e2z, e1x * e2y - e1y * e2x, 1e-20f, fx, fy, fz ) ) continue;
            for ( unsigned int v : { ia, ib, ic } ) {
                const uint32_t g = groupOf[v];
                minFaceDot[g] = std::min( minFaceDot[g], fx * groupN[g].x + fy * groupN[g].y + fz * groupN[g].z );
            }
        }

        // Per-vertex normal curvature along the vertex's own T and B: weighted mean of k_e over incident edges (transient).
        std::vector<std::array<float, 4>> curvAcc( count, std::array<float, 4>{ 0, 0, 0, 0 } );  // numT, denT, numB, denB
        const auto accumulate = [&]( uint32_t v, uint32_t w ) {
            const float3 &pv = vertices[v].Position, &pw = vertices[w].Position;
            const float dx = pv.x - pw.x, dy = pv.y - pw.y, dz = pv.z - pw.z;
            const float l2 = dx * dx + dy * dy + dz * dz;
            if ( l2 < 1e-6f ) return;
            const float3 &nv = groupN[groupOf[v]], &nw = groupN[groupOf[w]];
            const float k = ((nv.x - nw.x) * dx + (nv.y - nw.y) * dy + (nv.z - nw.z) * dz) / l2;
            const float invL = -1.0f / std::sqrt( l2 );  // e = normalize( P_w - P_v )
            const float ex = dx * invL, ey = dy * invL, ez = dz * invL;
            const float4& tg = vertices[v].Tangent;
            const float td = tg.x * nv.x + tg.y * nv.y + tg.z * nv.z;
            float tx, ty, tz;
            if ( !normalized( tg.x - nv.x * td, tg.y - nv.y * td, tg.z - nv.z * td, 1e-8f, tx, ty, tz ) ) return;
            const float sgn = tg.w < 0.0f ? -1.0f : 1.0f;
            const float bx = (nv.y * tz - nv.z * ty) * sgn, by = (nv.z * tx - nv.x * tz) * sgn, bz = (nv.x * ty - nv.y * tx) * sgn;
            const float et = ex * tx + ey * ty + ez * tz, eb = ex * bx + ey * by + ez * bz;
            auto& a = curvAcc[v];
            a[0] += k * et * et; a[1] += et * et;
            a[2] += k * eb * eb; a[3] += eb * eb;
        };
        for ( size_t t = 0; t + 2 < indices.size(); t += 3 ) {
            const unsigned int i0 = indices[t], i1 = indices[t + 1], i2 = indices[t + 2];
            if ( i0 >= count || i1 >= count || i2 >= count ) continue;
            accumulate( i0, i1 ); accumulate( i1, i0 );
            accumulate( i1, i2 ); accumulate( i2, i1 );
            accumulate( i2, i0 ); accumulate( i0, i2 );
        }

        std::vector<uint32_t> stream( count * (kWorldTessStreamStride / 4) );
        const auto q = []( float v ) { return static_cast<uint32_t>( static_cast<uint16_t>( static_cast<int16_t>( std::lround( std::clamp( v, -1.0f, 1.0f ) * 32767.0f ) ) ) ); };
        size_t flat = 0;
        bool tableOverflow = false;
        std::vector<uint32_t> groupWord0( groupN.size() ), groupWord1( groupN.size() );
        for ( size_t g = 0; g < groupN.size(); ++g ) {
            float ox, oy;
            VertexPacking::EncodeOctNormal( groupN[g], ox, oy );
            groupWord0[g] = q( ox ) | (q( oy ) << 16);
            const float r = !groupPinned.empty() && groupPinned[g] ? 0.0f : TessSmoothstep( kTessCreaseFlat, kTessCreaseSmooth, minVertDot[g] ) * TessSmoothstep( kTessFaceFlat, kTessFaceSmooth, minFaceDot[g] );
            groupRound.push_back( std::clamp( r, 0.0f, 1.0f ) );
            uint32_t owner = groupOwner[g];
            if ( owner > 0xFFFFFFu ) {
                if ( !tableOverflow ) Logging::Err( "World tessellation: table index {} exceeds 24 bits, falling back to entry 0", owner );
                tableOverflow = true;
                owner = 0;
            }
            groupWord1[g] = static_cast<uint32_t>( std::lround( std::clamp( r, 0.0f, 1.0f ) * 255.0f ) ) | (owner << 8);
        }
        for ( size_t v = 0; v < count; ++v ) {
            const uint32_t g = groupOf[v];
            uint32_t* s = &stream[v * (kWorldTessStreamStride / 4)];
            s[0] = groupWord0[g];
            s[1] = groupWord1[g];
            s[2] = std::bit_cast<uint32_t>( groupUv[g].x );
            s[3] = std::bit_cast<uint32_t>( groupUv[g].y );
            const auto& a = curvAcc[v];
            const float r = groupRound[g];
            const float kT = a[1] > 1e-6f ? std::clamp( a[0] / a[1], -kTessMaxCurvature, kTessMaxCurvature ) * r : 0.0f;
            const float kB = a[3] > 1e-6f ? std::clamp( a[2] / a[3], -kTessMaxCurvature, kTessMaxCurvature ) * r : 0.0f;
            s[4] = static_cast<uint32_t>( DirectX::PackedVector::XMConvertFloatToHalf( kT ) ) | (static_cast<uint32_t>( DirectX::PackedVector::XMConvertFloatToHalf( kB ) ) << 16);
            if ( (groupWord1[g] & 0xFF) < 128 ) ++flat;
        }

        Engine::GraphicsEngine->CreateVertexBuffer( meshInfo->MeshTessBuffer );
        meshInfo->MeshTessBuffer->Init( stream.data(), static_cast<unsigned int>( stream.size() * sizeof( uint32_t ) ),
            D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );

        Logging::Inf( "World tessellation stream: {} vertices, {} welded positions, {:.1f}% with roundness < 0.5, {} UV-seam boundary entries",
            count, groupN.size(), 100.0 * flat / count, seamEntries );

        // Boundary mesh sets as CSR; WorldTessOverrides keeps them and builds the GPU table from them.
        std::vector<uint32_t> bOffsets, bMeshes;
        if ( !boundarySets.empty() ) {
            bOffsets.reserve( boundarySets.size() + 1 );
            bOffsets.push_back( 0 );
            for ( const auto* set : boundarySets ) {
                bMeshes.insert( bMeshes.end(), set->begin(), set->end() );
                bOffsets.push_back( static_cast<uint32_t>( bMeshes.size() ) );
            }
        }
        sectionRefs.resize( meshCount );
        for ( uint32_t i = 0; i < meshCount; ++i ) {
            sectionRefs[i].Mesh = allMeshes[i];
            const std::vector<ExVertexStruct>& mv = allMeshes[i]->Vertices;
            const std::vector<VERTEX_INDEX>& mi = allMeshes[i]->Indices;
            double uvLen = 0.0, posLen = 0.0;
            for ( size_t t = 0; t + 2 < mi.size(); t += 3 ) {
                for ( int e = 0; e < 3; ++e ) {
                    const VERTEX_INDEX a = mi[t + e], b = mi[t + ( e + 1 ) % 3];
                    if ( a >= mv.size() || b >= mv.size() ) continue;
                    const float du = mv[a].TexCoord.x - mv[b].TexCoord.x, dv = mv[a].TexCoord.y - mv[b].TexCoord.y;
                    const float dx = mv[a].Position.x - mv[b].Position.x, dy = mv[a].Position.y - mv[b].Position.y, dz = mv[a].Position.z - mv[b].Position.z;
                    uvLen += std::sqrt( du * du + dv * dv );
                    posLen += std::sqrt( dx * dx + dy * dy + dz * dz );
                }
            }
            sectionRefs[i].UvDensity = posLen > 0.0 ? static_cast<float>( uvLen / posLen ) : 0.0f;
        }
        GetWorldTessOverrides().Build( std::move( sectionRefs ), bOffsets, bMeshes, boundaryCanon, boundaryPinned );
    }

    // --- MikkTSpace tangent generation ---------------------------------------------------
    // Operates on an indexed triangle mesh. MikkTSpace welds internally; because our index
    // buffer only merges vertices that already share position/normal/UV (see the meshopt key
    // buffer), writing per-corner results back through the shared index is safe here.
    struct MikkMeshData {
        std::vector<ExVertexStruct>* Vertices;
        const std::vector<VERTEX_INDEX>* Indices;
    };

    inline ExVertexStruct& MikkVert( const SMikkTSpaceContext* ctx, int face, int vert ) {
        auto* d = static_cast<MikkMeshData*>(ctx->m_pUserData);
        return (*d->Vertices)[(*d->Indices)[face * 3 + vert]];
    }

    int Mikk_GetNumFaces( const SMikkTSpaceContext* ctx ) {
        auto* d = static_cast<MikkMeshData*>(ctx->m_pUserData);
        return static_cast<int>(d->Indices->size() / 3);
    }
    int Mikk_GetNumVerticesOfFace( const SMikkTSpaceContext*, const int ) { return 3; }
    void Mikk_GetPosition( const SMikkTSpaceContext* ctx, float out[], const int f, const int v ) {
        const float3& p = MikkVert( ctx, f, v ).Position;
        out[0] = p.x; out[1] = p.y; out[2] = p.z;
    }
    void Mikk_GetNormal( const SMikkTSpaceContext* ctx, float out[], const int f, const int v ) {
        const float3& n = MikkVert( ctx, f, v ).Normal;
        out[0] = n.x; out[1] = n.y; out[2] = n.z;
    }
    void Mikk_GetTexCoord( const SMikkTSpaceContext* ctx, float out[], const int f, const int v ) {
        const float2& t = MikkVert( ctx, f, v ).TexCoord;  // UV0 (the texture UV used for normal mapping)
        out[0] = t.x; out[1] = t.y;
    }
    void Mikk_SetTSpaceBasic( const SMikkTSpaceContext* ctx, const float tangent[], const float sign, const int f, const int v ) {
        MikkVert( ctx, f, v ).Tangent = float4( tangent[0], tangent[1], tangent[2], sign );
    }

    /** Fills ExVertexStruct::Tangent for an indexed mesh using MikkTSpace. */
    void GenerateTangents( std::vector<ExVertexStruct>& vertices, const std::vector<VERTEX_INDEX>& indices ) {
        if ( indices.size() < 3 || vertices.empty() ) {
            return;
        }

        MikkMeshData data{ &vertices, &indices };

        SMikkTSpaceInterface iface = {};
        iface.m_getNumFaces = Mikk_GetNumFaces;
        iface.m_getNumVerticesOfFace = Mikk_GetNumVerticesOfFace;
        iface.m_getPosition = Mikk_GetPosition;
        iface.m_getNormal = Mikk_GetNormal;
        iface.m_getTexCoord = Mikk_GetTexCoord;
        iface.m_setTSpaceBasic = Mikk_SetTSpaceBasic;

        SMikkTSpaceContext ctx = {};
        ctx.m_pInterface = &iface;
        ctx.m_pUserData = &data;
        genTangSpaceDefault( &ctx );
    }

    void ComputeWorldMeshBounds( WorldMeshInfo* meshInfo ) {
        if ( !meshInfo || meshInfo->Vertices.empty() ) {
            if ( meshInfo ) {
                meshInfo->HasBoundingBox = false;
            }
            return;
        }

        XMFLOAT3 bbMin( FLT_MAX, FLT_MAX, FLT_MAX );
        XMFLOAT3 bbMax( -FLT_MAX, -FLT_MAX, -FLT_MAX );
        for ( const auto& v : meshInfo->Vertices ) {
            bbMin.x = std::min( bbMin.x, v.Position.x );
            bbMin.y = std::min( bbMin.y, v.Position.y );
            bbMin.z = std::min( bbMin.z, v.Position.z );
            bbMax.x = std::max( bbMax.x, v.Position.x );
            bbMax.y = std::max( bbMax.y, v.Position.y );
            bbMax.z = std::max( bbMax.z, v.Position.z );
        }

        meshInfo->BoundingBox.Min = bbMin;
        meshInfo->BoundingBox.Max = bbMax;
        meshInfo->HasBoundingBox = true;
    }

    void RepairZeroLengthVertexNormals( std::vector<ExVertexStruct>& vertices, const std::vector<VERTEX_INDEX>& indices );

    /** Target triangle count per cluster leaf - tight enough for point-light range queries, coarse
        enough to keep the global cluster BVH leaf count reasonable for a whole level. */
    constexpr uint32_t WORLD_MESH_CLUSTER_TARGET_TRIANGLES = 128;

    /** Meshes at or below this triangle count are left unclustered (empty Clusters list = "draw whole
        mesh") - a one-leaf "cluster BVH" would just be overhead. */
    constexpr uint32_t WORLD_MESH_CLUSTER_MIN_TRIANGLES = WORLD_MESH_CLUSTER_TARGET_TRIANGLES * 2;

    struct TriangleClusterPrimitive {
        DirectX::BoundingBox Bounds{};
        DirectX::XMFLOAT3 Center{};
        VERTEX_INDEX I0 = 0, I1 = 0, I2 = 0;
    };

    /** Spatially reorders `mesh`'s triangles (pure index permutation) into contiguous clusters,
        recorded as `mesh->Clusters`. Must run AFTER OptimizeMeshBuffers and BEFORE shadow-index
        derivation, so the shadow index buffer (position-preserving) inherits the same valid ranges. */
    void ClusterWorldMeshTriangles( WorldMeshInfo* mesh ) {
        const size_t numTris = mesh->Indices.size() / 3;
        if ( numTris <= WORLD_MESH_CLUSTER_MIN_TRIANGLES ) {
            return; // Whole mesh stays one implicit range - see WORLD_MESH_CLUSTER_MIN_TRIANGLES.
        }

        std::vector<TriangleClusterPrimitive> tris;
        tris.reserve( numTris );
        for ( size_t t = 0; t < numTris; ++t ) {
            TriangleClusterPrimitive p;
            p.I0 = mesh->Indices[t * 3 + 0];
            p.I1 = mesh->Indices[t * 3 + 1];
            p.I2 = mesh->Indices[t * 3 + 2];

            const XMFLOAT3& v0 = mesh->Vertices[p.I0].Position;
            const XMFLOAT3& v1 = mesh->Vertices[p.I1].Position;
            const XMFLOAT3& v2 = mesh->Vertices[p.I2].Position;

            const XMFLOAT3 bbMin( std::min( { v0.x, v1.x, v2.x } ), std::min( { v0.y, v1.y, v2.y } ), std::min( { v0.z, v1.z, v2.z } ) );
            const XMFLOAT3 bbMax( std::max( { v0.x, v1.x, v2.x } ), std::max( { v0.y, v1.y, v2.y } ), std::max( { v0.z, v1.z, v2.z } ) );
            p.Bounds.Center = XMFLOAT3( (bbMin.x + bbMax.x) * 0.5f, (bbMin.y + bbMax.y) * 0.5f, (bbMin.z + bbMax.z) * 0.5f );
            p.Bounds.Extents = XMFLOAT3( (bbMax.x - bbMin.x) * 0.5f, (bbMax.y - bbMin.y) * 0.5f, (bbMax.z - bbMin.z) * 0.5f );
            p.Center = XMFLOAT3( (v0.x + v1.x + v2.x) / 3.0f, (v0.y + v1.y + v2.y) / 3.0f, (v0.z + v1.z + v2.z) / 3.0f );
            tris.push_back( p );
        }

        // The internal split tree is a build-time throwaway here - only the final leaf grouping
        // (a permutation of Indices) and each leaf's own bounds/range are kept.
        SpatialBVH::BuildResult<TriangleClusterPrimitive> tree =
            SpatialBVH::Build( std::move( tris ), WORLD_MESH_CLUSTER_TARGET_TRIANGLES );
        if ( !tree.IsValid() ) {
            return;
        }

        std::vector<VERTEX_INDEX> reordered;
        reordered.reserve( tree.Leaves.size() * 3 );
        for ( const TriangleClusterPrimitive& p : tree.Leaves ) {
            reordered.push_back( p.I0 );
            reordered.push_back( p.I1 );
            reordered.push_back( p.I2 );
        }
        mesh->Indices = std::move( reordered );

        mesh->Clusters.clear();
        mesh->Clusters.reserve( tree.Nodes.size() );
        for ( const SpatialBVH::Node& node : tree.Nodes ) {
            if ( !node.IsLeaf() ) {
                continue;
            }

            MeshCluster cluster;
            cluster.Bounds.Min = XMFLOAT3( node.Bounds.Center.x - node.Bounds.Extents.x,
                                            node.Bounds.Center.y - node.Bounds.Extents.y,
                                            node.Bounds.Center.z - node.Bounds.Extents.z );
            cluster.Bounds.Max = XMFLOAT3( node.Bounds.Center.x + node.Bounds.Extents.x,
                                            node.Bounds.Center.y + node.Bounds.Extents.y,
                                            node.Bounds.Center.z + node.Bounds.Extents.z );
            // Leaf ranges are in triangle units (one TriangleClusterPrimitive per triangle);
            // Indices/ShadowIndices count in index units, 3 per triangle.
            cluster.IndexOffset = node.LeafStart * 3;
            cluster.IndexCount = node.LeafCount * 3;
            mesh->Clusters.push_back( cluster );
        }
        // Leaf nodes are discovered in Nodes' preorder (parent-before-children), not LeafStart
        // order - sort so consumers can assume ranges tile [0, Indices.size()) contiguously and
        // merge adjacent ones without an extra pass.
        std::sort( mesh->Clusters.begin(), mesh->Clusters.end(),
            []( const MeshCluster& a, const MeshCluster& b ) { return a.IndexOffset < b.IndexOffset; } );
    }

    void BuildWorldMeshBuffers( WorldMeshInfo* mesh ) {
        ZoneScoped;
        Engine::GraphicsEngine->CreateVertexBuffer( mesh->MeshVertexBuffer );
        Engine::GraphicsEngine->CreateVertexBuffer( mesh->MeshIndexBuffer );

        // A world loaded before (this mod, same input and settings): everything below comes from the disk cache
        const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
        const bool wantShadow = !Engine::IsModernBackend();
        CacheKey cacheKey;
        if ( rs.WorldMeshCache ) {
            const uint32_t flags = ( rs.EnableMeshOptimization ? 1u : 0u ) | ( rs.EnableShadowIndexBuffers ? 2u : 0u ) | ( wantShadow ? 4u : 0u );
            cacheKey = WorldMeshCache::Key( mesh->Vertices, flags );
            if ( WorldMeshCache::TryLoad( cacheKey, mesh ) ) {
                ++WorldMeshCache::g_Hits;
                ComputeWorldMeshBounds( mesh );
                if ( !MeshesOwnBuffers() ) {
                    DropMeshBuffers( mesh );
                    return;
                }
                mesh->MeshVertexBuffer->Init( &mesh->Vertices[0], mesh->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                mesh->MeshIndexBuffer->Init( &mesh->Indices[0], mesh->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                CreateShadowIndexBuffer( mesh );
                return;
            }
        }

        std::vector<ExVertexStruct> indexedVertices;
        std::vector<VERTEX_INDEX> indices;
        WorldConverter::IndexVertices( &mesh->Vertices[0], mesh->Vertices.size(), indexedVertices, indices );

        mesh->Vertices = std::move( indexedVertices );
        mesh->Indices = std::move( indices );
        ComputeWorldMeshBounds( mesh );

        // Keep ZenGin's own per-wedge vertex normals (zCVertFeature::vertNormal).
        // The level compiler produced them with crease-angle smoothing across BSP
        // neighbors (zCMesh::CalcVertexNormals in MAT mode, using the material's
        // smoothAngle), so they smooth across UV seams, material changes and
        // section boundaries alike. Recomputing them here could only ever do worse:
        // this mesh is a single (section x material) bucket, so every seam the
        // bucketing introduces would turn into a hard shading edge.
        // Only patch up degenerate normals from broken source data.
        RepairZeroLengthVertexNormals( mesh->Vertices, mesh->Indices );

        // Precompute MikkTSpace tangents (after final normals; survives the remap passes below
        // because they move the whole ExVertexStruct stride, including Tangent).
        GenerateTangents( mesh->Vertices, mesh->Indices );

        // Optimize faces/vertices (optional - see RendererSettings.EnableMeshOptimization). The welded shadow
        // indices are D3D11's: D3D12 and Vulkan draw world shadows from the wrapped mesh's own indices.
        OptimizeMeshBuffers( mesh->MeshVertexBuffer.get(), mesh->Indices, mesh->Vertices,
            wantShadow ? &mesh->ShadowIndices : nullptr, nullptr );

        // Must run after OptimizeMeshBuffers and before shadow-index derivation below - see
        // ClusterWorldMeshTriangles's comment.
        ClusterWorldMeshTriangles( mesh );
        if ( rs.WorldMeshCache ) {
            ++WorldMeshCache::g_Misses;
            WorldMeshCache::Store( cacheKey, mesh );
        }

        if ( !MeshesOwnBuffers() ) {
            DropMeshBuffers( mesh );
            return;
        }

        // Init and fill them
        mesh->MeshVertexBuffer->Init( &mesh->Vertices[0], mesh->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
        mesh->MeshIndexBuffer->Init( &mesh->Indices[0], mesh->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
        CreateShadowIndexBuffer( mesh );
    }

    /** Some authored VOB meshes (tree/foliage assets) ship wedges with a zero-length normal. Unlike
     *  world-section geometry, VOB normals are copied verbatim and never regenerated, so the zero survives
     *  the whole pipeline and shades pure black. Recompute a fallback from the surrounding face normals for
     *  just those vertices. */
    // Written as "not > threshold" rather than "<= threshold" so NaN, which compares false against
    // everything, is caught as bad instead of slipping through.
    bool IsDegenerateNormal( FXMVECTOR n ) {
        float len2 = XMVectorGetX( XMVector3LengthSq( n ) );
        return !(len2 > 1e-12f) || !(len2 < 1e12f);
    }

    void RepairZeroLengthVertexNormals( std::vector<ExVertexStruct>& vertices, const std::vector<VERTEX_INDEX>& indices ) {
        bool anyZero = false;
        for ( auto const& vx : vertices ) {
            if ( IsDegenerateNormal( XMLoadFloat3( &vx.Normal ) ) ) {
                anyZero = true;
                break;
            }
        }
        if ( !anyZero )
            return;

        std::vector<XMFLOAT3> accum( vertices.size(), XMFLOAT3( 0, 0, 0 ) );
        for ( size_t i = 0; i + 2 < indices.size(); i += 3 ) {
            VERTEX_INDEX i0 = indices[i], i1 = indices[i + 1], i2 = indices[i + 2];
            XMVECTOR p0 = XMLoadFloat3( &vertices[i0].Position );
            XMVECTOR p1 = XMLoadFloat3( &vertices[i1].Position );
            XMVECTOR p2 = XMLoadFloat3( &vertices[i2].Position );
            XMVECTOR faceNormal = XMVector3Cross( p1 - p0, p2 - p0 );
            if ( IsDegenerateNormal( faceNormal ) )
                continue;

            for ( VERTEX_INDEX idx : { i0, i1, i2 } ) {
                if ( IsDegenerateNormal( XMLoadFloat3( &vertices[idx].Normal ) ) ) {
                    XMFLOAT3 sum;
                    XMStoreFloat3( &sum, XMLoadFloat3( &accum[idx] ) + faceNormal );
                    accum[idx] = sum;
                }
            }
        }

        for ( size_t i = 0; i < vertices.size(); i++ ) {
            if ( !IsDegenerateNormal( XMLoadFloat3( &vertices[i].Normal ) ) )
                continue;

            XMVECTOR n = XMLoadFloat3( &accum[i] );
            n = IsDegenerateNormal( n )
                ? XMVectorSet( 0.0f, 1.0f, 0.0f, 0.0f )
                : XMVector3Normalize( n );

            XMFLOAT3 result;
            XMStoreFloat3( &result, n );
            vertices[i].Normal = result;
        }
    }
}

/** Converts a loaded custommesh to be the worldmesh */
XRESULT WorldConverter::LoadWorldMeshFromFile( const std::string& file, std::map<int, std::map<int, WorldMeshSectionInfo>>* outSections, WorldInfo* info, MeshInfo** outWrappedMesh ) {
    ZoneScoped;

    GMesh* mesh = new GMesh();

    const float worldScale = 100.0f;

    // Check if we have this file cached
    bool loadedFromCache = false;
    std::string fileName = file + ".mcache";
    if ( Toolbox::FileExists( fileName ) ) {
        // Load the meshfile, cached
        if ( mesh->LoadMesh( fileName, worldScale ) == XR_SUCCESS ) {
            loadedFromCache = true;
        } else {
            // Incompatible/stale cache (e.g. vertex-format version bump): discard and rebuild.
            delete mesh;
            mesh = new GMesh();
        }
    }

    if ( !loadedFromCache ) {
        // Create cache-file
        mesh->LoadMesh( file, worldScale );

        std::vector<MeshInfo*>& meshes = mesh->GetMeshes();
        std::vector<std::string>& textures = mesh->GetTextures();
        std::map<std::string, std::vector<std::pair<std::vector<ExVertexStruct>, std::vector<VERTEX_INDEX>>>> gm;

        for ( unsigned int m = 0; m < meshes.size(); m++ ) {
            auto& meshData = gm[textures[m]];

            meshData.emplace_back( std::make_pair( meshes[m]->Vertices, meshes[m]->Indices ) );
        }

        CacheMesh( gm, file + ".mcache" );
    }


    std::vector<MeshInfo*>& meshes = mesh->GetMeshes();
    std::vector<std::string>& textures = mesh->GetTextures();
    std::map<std::string, D3D11Texture*> loadedTextures;
    gtl::flat_hash_set<std::string> missingTextures;

    // run through meshes and pack them into sections
    for ( unsigned int m = 0; m < meshes.size(); m++ ) {
        D3D11Texture* customTexture = nullptr;
        zCMaterial* mat = Engine::GAPI->GetMaterialByTextureName( textures[m] );
        MeshKey key;
        key.Material = mat;
        key.Texture = mat != nullptr ? mat->GetTextureSingle() : nullptr;

        // Save missing textures
        if ( !mat ) {
            missingTextures.insert( textures[m] );
        } else {
            if ( mat->GetMatGroup() == zMAT_GROUP_WATER ) {
                // Give water surfaces a water-shader
                MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom( mat);
                if ( info ) {
                    info->PixelShader = PShaderID::PS_Water;
                    info->MaterialType = IsOceanWaterMaterial( mat ) ? MaterialInfo::MT_Ocean : MaterialInfo::MT_Water;
                }
            }
        }

        //key.Lightmap = poly->GetLightmap();

        for ( unsigned int i = 0; i < meshes[m]->Vertices.size(); i++ ) {
            // Mesh needs to be rotated differently
            meshes[m]->Vertices[i].Position = float3( meshes[m]->Vertices[i].Position.x,
                meshes[m]->Vertices[i].Position.y,
                -meshes[m]->Vertices[i].Position.z );

            // Fix disoriented texcoords
            meshes[m]->Vertices[i].TexCoord = float2( meshes[m]->Vertices[i].TexCoord.x, -meshes[m]->Vertices[i].TexCoord.y );
        }

        for ( unsigned int i = 0; i < meshes[m]->Indices.size(); i += 3 ) {

            if ( meshes[m]->Indices[i] > meshes[m]->Vertices.size() ||
                meshes[m]->Indices[i + 1] > meshes[m]->Vertices.size() ||
                meshes[m]->Indices[i + 2] > meshes[m]->Vertices.size() )
                break; // Catch broken meshes

            ExVertexStruct* v[3] = { &meshes[m]->Vertices[meshes[m]->Indices[i]],
                                        &meshes[m]->Vertices[meshes[m]->Indices[i + 2]],
                                        &meshes[m]->Vertices[meshes[m]->Indices[i + 1]] };


            // Calculate midpoint of this triange to get the section
            XMFLOAT3 avgPos;
            XMStoreFloat3( &avgPos, XMLoadFloat3( &v[0]->Position ) + XMLoadFloat3( &v[1]->Position ) + XMLoadFloat3( &v[2]->Position ) / 3.0f );
            INT2 sxy = GetSectionOfPos( avgPos );

            WorldMeshSectionInfo& section = (*outSections)[sxy.x][sxy.y];
            section.WorldCoordinates = sxy;

            XMFLOAT3& bbmin = section.BoundingBox.Min;
            XMFLOAT3& bbmax = section.BoundingBox.Max;

            // Check bounding box
            bbmin.x = bbmin.x > v[0]->Position.x ? v[0]->Position.x : bbmin.x;
            bbmin.y = bbmin.y > v[0]->Position.y ? v[0]->Position.y : bbmin.y;
            bbmin.z = bbmin.z > v[0]->Position.z ? v[0]->Position.z : bbmin.z;

            bbmax.x = bbmax.x < v[0]->Position.x ? v[0]->Position.x : bbmax.x;
            bbmax.y = bbmax.y < v[0]->Position.y ? v[0]->Position.y : bbmax.y;
            bbmax.z = bbmax.z < v[0]->Position.z ? v[0]->Position.z : bbmax.z;

            if (!section.WorldMeshes.contains( key ) ) {
                key.Info = Engine::GAPI->GetMaterialInfoFrom( key.Material );

                section.WorldMeshes[key] = new WorldMeshInfo;

            }

            for ( int i = 0; i < 3; i++ ) {
                section.WorldMeshes[key]->Vertices.emplace_back( *v[i] );
            }
        }
    }

    // Print textures we couldn't find any materials for if there are any
    if ( !missingTextures.empty() ) {
        std::string ms = "\nMissing materials for custom-mesh:\n";

        for ( auto it = missingTextures.begin(); it != missingTextures.end(); ++it ) {
            ms += "\t" + (*it) + "\n";
        }

        Logging::Wrn( "{}", ms );
    }

    // Dont need that anymore
    delete mesh;

    XMVECTOR avgSections = XMVectorZero();
    int numSections = 0;

    std::list<std::vector<ExVertexStruct>*> vertexBuffers;
    std::list<std::vector<VERTEX_INDEX>*> indexBuffers;
    std::list<std::vector<VERTEX_INDEX>*> shadowIndexBuffers;

    // Create the vertexbuffers for every material
    for ( auto const& itx : *outSections ) {
        for ( auto const& ity : itx.second ) {
            numSections++;
            avgSections += XMVectorSet( static_cast<float>(itx.first), static_cast<float>(ity.first), 0, 0 );

            for ( auto const& it : ity.second.WorldMeshes ) {
                std::vector<ExVertexStruct> indexedVertices;
                std::vector<VERTEX_INDEX> indices;
                IndexVertices( &it.second->Vertices[0], it.second->Vertices.size(), indexedVertices, indices );

                it.second->Vertices = std::move( indexedVertices );
                it.second->Indices = std::move( indices );
                ComputeWorldMeshBounds( it.second );

                // Precompute MikkTSpace tangents (cached-mesh load path; normals come from the cache).
                GenerateTangents( it.second->Vertices, it.second->Indices );

                // Create the buffers
                Engine::GraphicsEngine->CreateVertexBuffer( it.second->MeshVertexBuffer );
                Engine::GraphicsEngine->CreateVertexBuffer( it.second->MeshIndexBuffer );

                // Optimize faces/vertices (optional - see RendererSettings.EnableMeshOptimization)
                OptimizeMeshBuffers( it.second->MeshVertexBuffer.get(), it.second->Indices, it.second->Vertices,
                    &it.second->ShadowIndices, nullptr );

                // Init and fill them
                if ( MeshesOwnBuffers() ) {
                    it.second->MeshVertexBuffer->Init( &it.second->Vertices[0], it.second->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                    it.second->MeshIndexBuffer->Init( &it.second->Indices[0], it.second->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                    CreateShadowIndexBuffer( it.second );
                } else {
                    DropMeshBuffers( it.second );
                }

                // Remember them, to wrap then up later
                vertexBuffers.emplace_back( &it.second->Vertices );
                indexBuffers.emplace_back( &it.second->Indices );
                shadowIndexBuffers.emplace_back( it.second->ShadowIndices.empty()
                    ? &it.second->Indices
                    : &it.second->ShadowIndices );
            }
        }
    }

    std::vector<ExVertexStruct> wrappedVertices;
    std::vector<unsigned int> wrappedIndices;
    std::vector<unsigned int> offsets;
    std::vector<ExVertexStruct> wrappedShadowVertices;
    std::vector<unsigned int> wrappedShadowIndices;
    std::vector<unsigned int> shadowOffsets;

    // Calculate fat vertexbuffer
    WorldConverter::WrapVertexBuffers( vertexBuffers, indexBuffers, wrappedVertices, wrappedIndices, offsets );
    WorldConverter::WrapVertexBuffers( vertexBuffers, shadowIndexBuffers, wrappedShadowVertices, wrappedShadowIndices, shadowOffsets );

    // Propergate the offsets
    int i = 0;
    for ( auto& itx : *outSections ) {
        for ( auto& ity : itx.second ) {
            int numIndices = 0;
            for ( auto const& it : ity.second.WorldMeshes ) {
                it.second->BaseIndexLocation = offsets[i];
                numIndices += it.second->Indices.size();
                it.second->BaseShadowIndexLocation = shadowOffsets[i];

                i++;
            }

            ity.second.NumIndices = numIndices;

            if ( !ity.second.WorldMeshes.empty() )
                ity.second.BaseIndexLocation = (*ity.second.WorldMeshes.begin()).second->BaseIndexLocation;
        }
    }

    // Create the buffers for wrapped mesh
    MeshInfo* wmi = new MeshInfo;
    Engine::GraphicsEngine->CreateVertexBuffer( wmi->MeshVertexBuffer );
    Engine::GraphicsEngine->CreateVertexBuffer( wmi->MeshIndexBuffer );
    Engine::GraphicsEngine->CreateVertexBuffer( wmi->MeshShadowIndexBuffer );

    // Init and fill them. The wrapped world mesh is uploaded in the packed 36-byte GPU format
    // (see VertexPacking.h); it is drawn by VS_ExPacked (color) / the packed alpha depth-shadow path.
    {
        std::vector<ExVertexStructGPU> packed = VertexPacking::Pack( wrappedVertices.data(), wrappedVertices.size() );
        wmi->MeshVertexBuffer->Init( packed.data(), static_cast<unsigned int>(packed.size() * sizeof( ExVertexStructGPU )), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
    }
    wmi->MeshIndexBuffer->Init( &wrappedIndices[0], wrappedIndices.size() * sizeof( unsigned int ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
    wmi->MeshShadowIndexBuffer->Init( &wrappedShadowIndices[0], wrappedShadowIndices.size() * sizeof( unsigned int ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );

    // Position-only companion stream for opaque depth/shadow passes (same ordering as above).
    BuildWrappedPositionBuffer( wmi, wrappedVertices );

    *outWrappedMesh = wmi;

    // Same trade as ConvertWorldMesh - the readers below key on CpuVertices, so this dead cached-mesh
    // path has to leave the sections in the same shape the live one does.
    for ( auto& itx : *outSections ) {
        for ( auto& ity : itx.second ) {
            for ( auto const& it : ity.second.WorldMeshes ) {
                it.second->ShrinkCpuVertices();
            }
        }
    }

    // Calculate the approx midpoint of the world
    avgSections /= static_cast<float>(numSections);

    if ( info ) {
        WorldInfo i{};
        XMStoreFloat2( &i.MidPoint, avgSections * WORLD_SECTION_SIZE );
        i.LowestVertex = 0;
        i.HighestVertex = 0;

        *info = std::move(i);
    }


    return XR_SUCCESS;
}

static bool findStringIC( const std::string_view strHaystack, const std::string_view strNeedle )
{
    const auto it = std::search(
      strHaystack.begin(), strHaystack.end(),
      strNeedle.begin(), strNeedle.end(),
      []( unsigned char ch1, unsigned char ch2 ) { return std::toupper( ch1 ) == std::toupper( ch2 ); }
    );
    return (it != strHaystack.end());
}

static bool AdditionalCheckWaterFall(const zCTexture* texture)
{
    if ( !texture ) {
        return false;
    }
    const std::string_view textureName = texture->GetNameView();
#ifdef BUILD_GOTHIC_2_6_fix
    if ( findStringIC( textureName, "FALL" )
        && findStringIC( textureName, "_A0" ) 
        && ( !findStringIC( textureName, "SURFACE" ) || findStringIC( textureName, "HITSURFACE" ) )
        && !findStringIC( textureName, "STONE" )
        && !findStringIC( textureName, "LAVA" )
        && !findStringIC( textureName, "MAGMA" )
        && !findStringIC( textureName, "FIRE" )
        // Fix for "Waterfalls" in snow areas, else they get the water shader
        && !findStringIC( textureName, "WINTER" ) 
    ) {
#else
    if ( findStringIC( textureName, "FALL" ) && (findStringIC( textureName, "SURFACE" ) || findStringIC( textureName, "STONE" )) && !findStringIC( textureName, "LAVA" )) {
#endif
        // Let's make it work at least with og waterfall foam
        return true;
    }
    return false;
}

static bool IsPortalMaterial( std::string_view matName )
{
    return matName.starts_with( "P" ) &&
        (matName.starts_with( "P:" )
        || matName.starts_with( "PN:" )
        || matName.starts_with( "PI:" ));
}

/** SUN_BLOCKER, SUN_BLOCKER_2000, ...: see MaterialInfo::MT_SunBlocker. ZenGin object names are upper case. */
static bool IsSunBlockerMaterial( std::string_view matName )
{
    return matName.starts_with( "SUN_BLOCKER" );
}

/** Converts the worldmesh into a more usable format */
HRESULT WorldConverter::ConvertWorldMesh( zCPolygon** polys, unsigned int numPolygons, std::map<int, std::map<int, WorldMeshSectionInfo>>* outSections, WorldInfo* info, MeshInfo** outWrappedMesh, bool indoorLocation ) {
    ZoneScoped;
    
    CompiledLightmaps::BeginWorld();

    // Go through every polygon and put it into its section
    std::vector<ExVertexStruct> polyVertices;

    std::unordered_map<const zCTexture*, bool> waterFallCheckCache;
    auto checkWaterFallCached = [&waterFallCheckCache]( const zCTexture* texture ) -> bool {
        auto [it, inserted] = waterFallCheckCache.try_emplace( texture, false );
        if ( inserted ) {
            it->second = AdditionalCheckWaterFall( texture );
        }
        return it->second;
    };

    // ZenGin moves each shared zCVertex once, so water touching a waving material waves with it. Remember the
    // packed wave bytes (color .xyzw) per vertex position and give them to every water vertex there.
    struct PosKey {
        UINT x, y, z;
        bool operator==( const PosKey& o ) const { return x == o.x && y == o.y && z == o.z; }
    };
    struct PosKeyHash {
        size_t operator()( const PosKey& k ) const { return ( k.x * 73856093u ) ^ ( k.y * 19349663u ) ^ ( k.z * 83492791u ); }
    };
    auto makeKey = []( const XMFLOAT3& p ) { return PosKey{ std::bit_cast<UINT>( p.x ), std::bit_cast<UINT>( p.y ), std::bit_cast<UINT>( p.z ) }; };
    auto packWave = []( zCMaterial* m ) -> DWORD {
        DWORD c = 0;
        BYTE* b = reinterpret_cast<BYTE*>( &c );
        b[2] = static_cast<BYTE>( m->GetWaveMaxAmplitude() / 5.f );
        b[3] = static_cast<BYTE>( m->GetWaveSpeed() * 10.f );
        // Grid size + wall flag; alpha-tested water draws with PS_Diffuse, which reads .y as vertex light
        if ( !m->HasAlphaTest() ) {
            const UINT grid = static_cast<UINT>( std::clamp( m->GetWaveGridSize() + 0.5f, 1.0f, 32767.0f ) );
            const UINT packed = grid | ( m->GetWaveMode() >= zTMode_AMBIENT_WALL ? 0x8000u : 0u );
            b[0] = static_cast<BYTE>( packed & 0xFF );
            b[1] = static_cast<BYTE>( packed >> 8 );
        }
        return c;
    };
    std::unordered_map<PosKey, DWORD, PosKeyHash> waveByPos;
    // The same for the other waving materials (MaterialFx waves): a vertex they share with a non-waving material
    // moves with them there too, so a still strip stretches with the flag it holds instead of tearing off it.
    std::unordered_map<PosKey, zCMaterial*, PosKeyHash> waveSourceByPos;
    for ( unsigned int i = 0; i < numPolygons; i++ ) {
        zCPolygon* poly = polys[i];
        zCMaterial* mat = poly->GetMaterial();
        if ( !mat || poly->GetPolyFlags()->GhostOccluder ) {
            continue;
        }
        if ( mat->GetMatGroup() != zMAT_GROUP_WATER && MaterialFx::HasWaves( mat ) && !checkWaterFallCached( mat->GetTextureSingle() ) ) {
            for ( int v = 0; v < poly->GetNumPolyVertices(); v++ ) {
                waveSourceByPos.try_emplace( makeKey( poly->getVertices()[v]->Position ), mat );   // ZenGin: the first poly to morph it
            }
            continue;
        }
        if ( mat->GetMatGroup() != zMAT_GROUP_WATER || mat->GetWaveMode() == zTMode_NONE ) {
            continue;
        }
        const DWORD packed = packWave( mat );
        for ( int v = 0; v < poly->GetNumPolyVertices(); v++ ) {
            waveByPos.try_emplace( makeKey( poly->getVertices()[v]->Position ), packed );
        }
    }

    // Water of an indoor world gets the light it was compiled with, unless there is none (see CaptureWorldVertices)
    size_t litVertices = 0, numVertices = 0;
    for ( unsigned int i = 0; indoorLocation && i < numPolygons; i++ ) {
        XMFLOAT3 light;
        const int count = polys[i]->GetNumPolyVertices();
        numVertices += count;
        if ( count > 0 && CompiledLightmaps::Sample( polys[i], polys[i]->getVertices()[0]->Position, light ) ) {
            litVertices += count;
            continue;
        }
        for ( int v = 0; v < count; v++ ) {
            const DWORD rgb = polys[i]->getFeatures()[v]->lightStatic & 0x00FFFFFFu;
            if ( rgb != 0 && rgb != 0x00FFFFFFu ) ++litVertices;
        }
    }
    const bool waterLit = litVertices > 0 && litVertices * 10 >= numVertices;
    auto waterLight = [waterLit]( zCPolygon* p, int v ) -> DWORD {
        XMFLOAT3 l;
        if ( !waterLit ) return 0x00FFFFFFu;
        if ( !CompiledLightmaps::Sample( p, p->getVertices()[v]->Position, l ) ) return p->getFeatures()[v]->lightStatic & 0x00FFFFFFu;
        return static_cast<DWORD>( l.x * 255.0f + 0.5f ) << 16 | static_cast<DWORD>( l.y * 255.0f + 0.5f ) << 8 | static_cast<DWORD>( l.z * 255.0f + 0.5f );
    };

    // Exact duplicate triangles z-fight, and the GPU world's draw order changes every frame: the first poly keeps them.
    // 64-bit hash of the position bits, rotated, winding kept (a two-sided poly's back face is not a duplicate).
    auto triHash = [&makeKey]( const XMFLOAT3& a, const XMFLOAT3& b, const XMFLOAT3& c ) {
        const std::array<PosKey, 3> p = { makeKey( a ), makeKey( b ), makeKey( c ) };
        auto less = []( const PosKey& l, const PosKey& r ) { return std::tie( l.x, l.y, l.z ) < std::tie( r.x, r.y, r.z ); };
        const size_t s = less( p[1], p[0] ) ? ( less( p[2], p[1] ) ? 2 : 1 ) : ( less( p[2], p[0] ) ? 2 : 0 );
        uint64_t h = 0xCBF29CE484222325ull;
        for ( size_t k = 0; k < 3; k++ ) {
            const PosKey& q = p[( s + k ) % 3];
            for ( UINT x : { q.x, q.y, q.z } ) h = ( h ^ x ) * 0x100000001B3ull ^ ( h >> 29 );
        }
        return h;
    };
    gtl::flat_hash_map<uint64_t, zCMaterial*> seenTris;
    {
        size_t numTris = 0;
        for ( unsigned int i = 0; i < numPolygons; i++ ) numTris += std::max( polys[i]->GetNumPolyVertices() - 2, 0 );
        seenTris.reserve( numTris );
    }
    std::vector<uint8_t> dropTri;
    size_t droppedTris = 0, droppedOtherMat = 0, droppedLogged = 0;

    for ( unsigned int i = 0; i < numPolygons; i++ ) {
        zCPolygon* poly = polys[i];

        // Ghost occluders are portal polys marked occluder-only, never drawn - drop them from the
        // render mesh.
        if ( poly->GetPolyFlags()->GhostOccluder ) {
            continue;
        }

        zCMaterial* mat = poly->GetMaterial();
        if ( !mat ) {
            continue;
        }

        std::string_view matName = mat->GetNameView();
        // std::string_view textureName = mat->GetTextureSingle() ? mat->GetTextureSingle()->__GetName().ToChar() : "";

        // Flag portals so that we can apply a different PS shader later
        zCTexture* _tex = nullptr;
        if ( poly->GetPolyFlags()->PortalPoly || IsPortalMaterial( matName ) ) {
            if ( const zCTexture* tex = mat->GetTextureSingle() ) {
                std::string_view textureName = tex->GetNameView();
                if ( textureName.starts_with("OWODFLWOODGROUND.") ) {
                    continue; // this is a ground texture that is sometimes re-used for visual tricks to darken tunnels, etc. We don't want to treat this as a portal.
                } else {
                    // unsafe hack to avoid portal polys assigning material for valid normal polygons
                    // it only work because DrawMeshInfoListAlphablended use texture from material
                    _tex = reinterpret_cast<zCTexture*>(reinterpret_cast<DWORD>(tex) + 1);

                    MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom( mat );
                    info->MaterialType = MaterialInfo::MT_Portal;
                }
            } else {
                continue;
            }
        }

        // Calculate midpoint of this triange to get the section
        const auto verts = poly->getVertices();
        XMFLOAT3 avgPos;
        XMStoreFloat3( &avgPos, (XMLoadFloat3( &verts[0]->Position ) + XMLoadFloat3( &verts[1]->Position ) + XMLoadFloat3( &verts[2]->Position )) / 3.0f );
 
        INT2 section = GetSectionOfPos( avgPos );
        WorldMeshSectionInfo& sectionInfo = (*outSections)[section.x][section.y];
        sectionInfo.WorldCoordinates = section;

        XMFLOAT3& bbmin = sectionInfo.BoundingBox.Min;
        XMFLOAT3& bbmax = sectionInfo.BoundingBox.Max;

        if ( poly->GetNumPolyVertices() < 3 ) {
            Logging::Wrn( "Poly with less than 3 vertices!" );
        }

        // Mark the fan triangles that exactly repeat an earlier opaque-world triangle; a poly with none left is skipped.
        const int numPolyVerts = poly->GetNumPolyVertices();
        dropTri.assign( numPolyVerts > 2 ? numPolyVerts - 2 : 0, 0 );
        size_t polyDropped = 0;
        // Blended polys stack on purpose; water and portals have passes of their own.
        const int dupAlphaFunc = mat->GetAlphaFunc();
        const bool dupCandidate = !_tex && mat->GetMatGroup() != zMAT_GROUP_WATER
            && ( dupAlphaFunc <= zMAT_ALPHA_FUNC_NONE || dupAlphaFunc == zMAT_ALPHA_FUNC_TEST )
            && !( dupAlphaFunc == zMAT_ALPHA_FUNC_MAT_DEFAULT && zColor( mat->GetColor() ).bgra.alpha < 255 );
        if ( dupCandidate ) {
            for ( int t = 1; t + 1 < numPolyVerts; t++ ) {
                auto [seen, inserted] = seenTris.try_emplace( triHash( verts[0]->Position, verts[t]->Position, verts[t + 1]->Position ), mat );
                if ( inserted ) continue;
                dropTri[t - 1] = 1;
                ++polyDropped;
                if ( seen->second != mat ) {
                    ++droppedOtherMat;
                    if ( droppedLogged < 8 ) {
                        ++droppedLogged;
                        Logging::Inf( "Worldmesh: duplicate triangle of '{}' dropped, kept '{}'", matName, seen->second->GetNameView() );
                    }
                }
            }
        }
        droppedTris += polyDropped;
        if ( polyDropped && polyDropped == dropTri.size() ) {
            continue;
        }

        // Use the map to put the polygon to those using the same material
        MeshKey key;
        key.Texture = _tex ? _tex : mat->GetTextureSingle();
        key.Material = mat;

        auto it = sectionInfo.WorldMeshes.find( key );
        if ( it == sectionInfo.WorldMeshes.end() ) {
            key.Info = Engine::GAPI->GetMaterialInfoFrom( mat );
            if ( key.Info->MaterialType == MaterialInfo::MT_None && IsSunBlockerMaterial( matName ) )
                key.Info->MaterialType = MaterialInfo::MT_SunBlocker;
            it = sectionInfo.WorldMeshes.emplace( key, new WorldMeshInfo ).first;
        }

        int matGroup = mat->GetMatGroup();
#ifdef BUILD_GOTHIC_2_6_fix
        if ( matGroup != zMAT_GROUP_WATER && !_tex ) {
            if ( checkWaterFallCached( key.Texture ) ) {
                matGroup = zMAT_GROUP_WATER;
            }
        }
#endif
        // ZenGin lights ignoreSunLight polys of an outdoor world a flat 200 grey. Opaque ones tell the shaders
        // to skip sun and sky through vertex alpha 0, which only the blended passes read otherwise.
        const bool ignoreSun = !indoorLocation && matGroup != zMAT_GROUP_WATER && mat->GetIgnoreSunLight();
        const int alphaFunc = mat->GetAlphaFunc();
        const bool opaque = !_tex
            && ( it->first.Info->MaterialType == MaterialInfo::MT_None || it->first.Info->MaterialType == MaterialInfo::MT_SunBlocker )
            && ( alphaFunc <= zMAT_ALPHA_FUNC_NONE || alphaFunc == zMAT_ALPHA_FUNC_TEST )
            && !( alphaFunc == zMAT_ALPHA_FUNC_MAT_DEFAULT && zColor( mat->GetColor() ).bgra.alpha < 255 );

        // Waterfall foam is drawn blended, not by the water shader (the material flags follow below)
        bool waterFoam = matGroup == zMAT_GROUP_WATER && !mat->HasAlphaTest() && checkWaterFallCached( key.Texture );
#ifndef BUILD_GOTHIC_1_08k
        waterFoam = waterFoam && key.Texture && findStringIC( key.Texture->GetNameView(), "HITSURFACE" );
#endif

        // Extract poly vertices
        polyVertices.clear();
        polyVertices.reserve( poly->GetNumPolyVertices() );
        for ( int v = 0; v < poly->GetNumPolyVertices(); v++ ) {
            zCVertex* vertex = poly->getVertices()[v];
            zCVertFeature* feature = poly->getFeatures()[v];

            polyVertices.emplace_back();
            ExVertexStruct& t = polyVertices.back();
            t.Position = vertex->Position;
            t.TexCoord = feature->texCoord;
            t.Normal = feature->normal;
            t.Color = feature->lightStatic;

            // Check bounding box
            bbmin.x = bbmin.x > vertex->Position.x ? vertex->Position.x : bbmin.x;
            bbmin.y = bbmin.y > vertex->Position.y ? vertex->Position.y : bbmin.y;
            bbmin.z = bbmin.z > vertex->Position.z ? vertex->Position.z : bbmin.z;

            bbmax.x = bbmax.x < vertex->Position.x ? vertex->Position.x : bbmax.x;
            bbmax.y = bbmax.y < vertex->Position.y ? vertex->Position.y : bbmax.y;
            bbmax.z = bbmax.z < vertex->Position.z ? vertex->Position.z : bbmax.z;

            if ( indoorLocation && matGroup != zMAT_GROUP_WATER && CompiledLightmaps::GetUV( poly, t.Position, t.TexCoord2 ) ) {
                // TexCoord2 names the layer too (StaticLightFarField::CaptureWorldVertices)
            } else if ( poly->GetLightmap() ) {
                t.TexCoord2 = poly->GetLightmap()->GetLightmapUV( t.Position );
                if ( !indoorLocation || matGroup == zMAT_GROUP_WATER ) t.Color = DEFAULT_LIGHTMAP_POLY_COLOR;
            } else if ( indoorLocation ) {
                t.TexCoord2 = float2( 0.0f, 0.0f );
                if ( matGroup == zMAT_GROUP_WATER ) t.Color = DEFAULT_LIGHTMAP_POLY_COLOR;   // else lightStatic (StaticLightFarField)
            } else {
                t.TexCoord2 = float2( 0.0f, 0.0f );
                if ( matGroup == zMAT_GROUP_WATER ) {
                    t.Color = 0xFFFFFFFF;
                }
            }

            if ( matGroup == zMAT_GROUP_WATER ) {
                if ( mat->HasTexAniMap() ) {
                    t.TexCoord2 = mat->GetTexAniMapDelta();
                } else {
                    t.TexCoord2 = float2( 0.0f, 0.0f );
                }

                // Wave bytes come from the first waving water poly at this position, so shared edges move together
                const auto waveIt = waveByPos.find( makeKey( vertex->Position ) );
                if ( waterFoam ) {
                    t.Color = 0xFF000000u | waterLight( poly, v );
                } else if ( waveIt != waveByPos.end() && reinterpret_cast<const BYTE*>(&waveIt->second)[2] != 0 ) {
                    reinterpret_cast<BYTE*>(&t.Color)[2] = reinterpret_cast<const BYTE*>(&waveIt->second)[2];
                    reinterpret_cast<BYTE*>(&t.Color)[3] = reinterpret_cast<const BYTE*>(&waveIt->second)[3];
                    if ( !mat->HasAlphaTest() ) {
                        reinterpret_cast<BYTE*>(&t.Color)[0] = reinterpret_cast<const BYTE*>(&waveIt->second)[0];
                        reinterpret_cast<BYTE*>(&t.Color)[1] = reinterpret_cast<const BYTE*>(&waveIt->second)[1];
                    }
                } else {
                    // Without waves .xy is the light as R5G6B5 (WaterVertexLight in WaterVertexWaves.hlsl)
                    const DWORD l = waterLight( poly, v );
                    t.Color &= 0x0000FFFFu;
                    if ( !mat->HasAlphaTest() ) t.Color = ( l >> 8 & 0xF800u ) | ( l >> 5 & 0x07E0u ) | ( l >> 3 & 0x001Fu );
                }
            } else {
                const DWORD rgb = ignoreSun ? kIgnoreSunVertexRgb : ( t.Color & 0x00FFFFFFu );
                const DWORD alpha = opaque ? ( ignoreSun ? 0u : 0xFFu ) : std::max<DWORD>( t.Color >> 24, 1u );
                t.Color = rgb | ( alpha << 24 );
            }
        }

        it->second->Vertices.reserve( polyVertices.size() * 3 );
        const size_t firstNewVertex = it->second->Vertices.size();
        TriangleFanToList( &polyVertices[0], polyVertices.size(), &it->second->Vertices );
        if ( polyDropped ) {
            auto& out = it->second->Vertices;
            size_t w = firstNewVertex;
            for ( size_t t = 0; t < dropTri.size(); t++ ) {
                if ( dropTri[t] ) continue;
                for ( size_t k = 0; k < 3; k++ ) out[w++] = out[firstNewVertex + t * 3 + k];
            }
            out.resize( w );
        }
        // The simulated sea tessellates the original triangles; split the huge ones first so the hull shader's cap suffices
        if ( matGroup == zMAT_GROUP_WATER && !mat->HasAlphaTest() ) {
            const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
            if ( IsOceanWaterMaterial( mat ) && rs.WaterSimulation != GothicRendererSettings::WATER_SIM_OFF )
                SplitLongTriangles( it->second->Vertices, firstNewVertex, kOceanMaxEdge );
            else if ( rs.WaterTessellation && Engine::IsModernBackend() )
                SplitLongTriangles( it->second->Vertices, firstNewVertex, kWaterTessMaxEdge );
        }
        if ( matGroup == zMAT_GROUP_WATER && !mat->HasAlphaTest() ) {
#ifdef BUILD_GOTHIC_1_08k
            MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom( mat );
            if ( !(checkWaterFallCached( key.Texture )) ) {
                // Give water surfaces a water-shader
                if ( info ) {
                    info->PixelShader = PShaderID::PS_Water;
                    info->MaterialType = IsOceanWaterMaterial( mat ) ? MaterialInfo::MT_Ocean : MaterialInfo::MT_Water;
                }
            }
            else {
                //apply alpha blend to waterfall foam and flag it as water fall foam to apply shader later
                if ( info ) {
                    poly->GetMaterial()->SetAlphaFunc( zMAT_ALPHA_FUNC_BLEND );
                    info->MaterialType = MaterialInfo::MT_WaterfallFoam;
                }
            }
#else
            // Give water surfaces a water-shader
            MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom( mat );
            if ( info ) {
                if ( key.Texture && findStringIC( key.Texture->GetNameView(), "HITSURFACE" ) && checkWaterFallCached( key.Texture ) ) {
                    // Waterfall impact sheet is alpha-blended foam, not water
                    mat->SetAlphaFunc( zMAT_ALPHA_FUNC_BLEND );
                    info->MaterialType = MaterialInfo::MT_WaterfallFoam;
                } else {
                    info->PixelShader = PShaderID::PS_Water;
                    info->MaterialType = IsOceanWaterMaterial( mat ) ? MaterialInfo::MT_Ocean : MaterialInfo::MT_Water;
                }
            }
#endif
        }
    }

    if ( droppedTris ) {
        Logging::Inf( "Worldmesh: dropped {} exact duplicate triangles, {} of them under a different material", droppedTris, droppedOtherMat );
    }
    gtl::flat_hash_map<uint64_t, zCMaterial*>().swap( seenTris );

    XMVECTOR avgSections = XMVectorZero();
    int numSections = 0;

    std::list<std::vector<ExVertexStruct>*> vertexBuffers;
    std::list<std::vector<VERTEX_INDEX>*> indexBuffers;
    std::list<std::vector<VERTEX_INDEX>*> shadowIndexBuffers;

    // Flatten all meshes into a single list in deterministic map-iteration order.
    // The buffer-collection order below must match this order, because WrapVertexBuffers
    // returns offsets in insertion order and they get propagated back by re-iterating
    // the section maps in the same order.
    std::vector<WorldMeshInfo*> allMeshes;
    std::vector<WorldTessMeshRef> tessRefs;   // parallel to allMeshes
    for ( auto const& itx : *outSections ) {
        for ( auto const& ity : itx.second ) {
            numSections++;
            avgSections += XMVectorSet( (float)itx.first, (float)ity.first, 0, 0 );

            for ( auto const& it : ity.second.WorldMeshes ) {
                allMeshes.emplace_back( it.second );
                // .wts key from the material's texture: MeshKey::Texture is a tagged (+1) pointer for portal materials
                zCMaterial* tessMat = it.first.Material;
                zCTexture* tessTex = tessMat ? tessMat->GetTextureSingle() : nullptr;
                std::string tessKey = tessTex ? std::string( tessTex->GetNameWithoutExtView() )
                    : ( tessMat ? std::string( tessMat->GetNameView() ) : std::string() );
                tessRefs.push_back( { nullptr, std::move( tessKey ), it.first.Material, itx.first, ity.first } );
            }
        }
    }

    // Build the vertex/index buffers for every mesh concurrently. Each mesh only
    // touches its own data, so we batch them into a small number of contiguous
    // chunks to keep the pool busy without drowning it in tiny tasks
    const size_t total = allMeshes.size();
    WorldMeshCache::g_Hits = 0;
    WorldMeshCache::g_Misses = 0;
    const auto buildStart = std::chrono::steady_clock::now();
    if ( total > 0 && !UseWorkerExtraction() ) {
        for ( WorldMeshInfo* mesh : allMeshes ) {
            BuildWorldMeshBuffers( mesh );
        }
    } else if ( total > 0 ) {
        // Largest meshes first, handed out one by one: contiguous chunks left a few slow batches running
        // while the rest of the pool idled. The main thread builds too instead of only waiting.
        std::vector<uint32_t> order( total );
        for ( size_t i = 0; i < total; ++i ) order[i] = static_cast<uint32_t>( i );
        std::sort( order.begin(), order.end(), [&allMeshes]( uint32_t a, uint32_t b ) {
            return allMeshes[a]->Vertices.size() > allMeshes[b]->Vertices.size(); } );
        std::atomic<size_t> next{ 0 };
        auto build = [&allMeshes, &order, &next, total]() {
            for ( size_t i; (i = next.fetch_add( 1, std::memory_order_relaxed )) < total; ) {
                BuildWorldMeshBuffers( allMeshes[order[i]] );
            }
        };

        const size_t numThreads = std::max<size_t>( 1, Engine::WorkerThreadPool->getNumThreads() );
        std::vector<std::future<void>> jobs;
        jobs.reserve( numThreads );
        for ( size_t t = 0; t < std::min( numThreads, total ); ++t ) {
            jobs.emplace_back( Engine::WorkerThreadPool->enqueue( [&build]( const std::stop_token& ) {
                ZoneScopedN( "WorldMesh buffer batch" );
                build();
            } ).future );
        }
        build();
        for ( auto& j : jobs ) {
            if ( j.valid() ) {
                j.wait();
            }
        }
    }

    Logging::Inf( "Worldmesh: {} meshes built in {:.0f} ms, {} from the world mesh cache, {} computed", total,
        std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - buildStart ).count(),
        WorldMeshCache::g_Hits.load(), WorldMeshCache::g_Misses.load() );

    size_t totalWorldVertices = 0;
    size_t totalWorldIndices = 0;
    for ( WorldMeshInfo* mesh : allMeshes ) {
        mesh->BaseVertexLocation = static_cast<unsigned int>( totalWorldVertices );   // WrapVertexBuffers concatenates in this order
        mesh->VertexCount = static_cast<unsigned int>( mesh->Vertices.size() );
        vertexBuffers.emplace_back( &mesh->Vertices );
        indexBuffers.emplace_back( &mesh->Indices );
        shadowIndexBuffers.emplace_back( mesh->ShadowIndices.empty()
            ? &mesh->Indices
            : &mesh->ShadowIndices );

        totalWorldVertices += mesh->Vertices.size();
        totalWorldIndices += mesh->Indices.size();
    }

    // Wave sources of the wrapped vertices, in WrapVertexBuffers' order (see waveSourceByPos)
    {
        std::vector<zCMaterial*> waveSources;
        std::vector<zCMaterial*> waveBorder;
        if ( !waveSourceByPos.empty() ) {
            for ( size_t m = 0; m < allMeshes.size(); ++m ) {
                zCMaterial* mat = tessRefs[m].Material;
                if ( !mat || MaterialFx::HasWaves( mat ) ) continue;
                const MaterialInfo* matInfo = Engine::GAPI->GetMaterialInfoFrom( mat );
                if ( matInfo && ( matInfo->MaterialType == MaterialInfo::MT_Water || matInfo->MaterialType == MaterialInfo::MT_Ocean
                        || matInfo->MaterialType == MaterialInfo::MT_WaterfallFoam ) ) {
                    continue;   // the water shaders don't run MaterialFx waves
                }
                const WorldMeshInfo* mesh = allMeshes[m];
                bool border = false;
                for ( size_t v = 0; v < mesh->Vertices.size(); ++v ) {
                    const auto src = waveSourceByPos.find( makeKey( mesh->Vertices[v].Position ) );
                    if ( src == waveSourceByPos.end() ) continue;
                    if ( waveSources.empty() ) waveSources.assign( totalWorldVertices, nullptr );
                    waveSources[mesh->BaseVertexLocation + v] = src->second;
                    border = true;
                }
                if ( border && std::find( waveBorder.begin(), waveBorder.end(), mat ) == waveBorder.end() ) waveBorder.push_back( mat );
            }
            if ( !waveBorder.empty() ) {
                Logging::Inf( "Worldmesh: {} non-waving materials share vertices with waving ones", waveBorder.size() );
            }
        }
        MaterialFx::SetWorldWaveSources( waveSources, waveBorder );
    }

    // Worth watching in a 32-bit process: the vertex count follows the weld key
    // in CmpClass, which keeps wedges apart when their normal or baked color differs.
    Logging::Inf( "Worldmesh: {} meshes, {} vertices ({} MB CPU-side), {} indices",
        allMeshes.size(), totalWorldVertices, (totalWorldVertices * sizeof( ExVertexStruct )) / (1024 * 1024), totalWorldIndices );

    std::vector<ExVertexStruct> wrappedVertices;
    std::vector<unsigned int> wrappedIndices;
    std::vector<unsigned int> offsets;
    std::vector<ExVertexStruct> wrappedShadowVertices;
    std::vector<unsigned int> wrappedShadowIndices;
    std::vector<unsigned int> shadowOffsets;

    // Calculate fat vertexbuffer. The shadow-index pass is D3D11's alone; it also built a second full copy of
    // every vertex only to throw it away, the largest allocation of the whole world load.
    const bool shadowIndexBuffer = !Engine::IsModernBackend();
    WorldConverter::WrapVertexBuffers( vertexBuffers, indexBuffers, wrappedVertices, wrappedIndices, offsets );
    if ( shadowIndexBuffer ) {
        WorldConverter::WrapVertexBuffers( vertexBuffers, shadowIndexBuffers, wrappedShadowVertices, wrappedShadowIndices, shadowOffsets );
        std::vector<ExVertexStruct>().swap( wrappedShadowVertices );
    } else {
        shadowOffsets = offsets;
    }

    // Propergate the offsets
    int i = 0;
    for ( auto const& itx : *outSections ) {
        for ( auto const& ity : itx.second ) {
            for ( auto const& it : ity.second.WorldMeshes ) {
                it.second->BaseIndexLocation = offsets[i];
                it.second->BaseShadowIndexLocation = shadowOffsets[i];

                i++;
            }
        }
    }

    // Create the buffers for wrapped mesh
    MeshInfo* wmi = new MeshInfo();
    Engine::GraphicsEngine->CreateVertexBuffer( wmi->MeshVertexBuffer );
    Engine::GraphicsEngine->CreateVertexBuffer( wmi->MeshIndexBuffer );
    if ( shadowIndexBuffer ) Engine::GraphicsEngine->CreateVertexBuffer( wmi->MeshShadowIndexBuffer );

    // Init and fill them. The wrapped world mesh is uploaded in the packed 36-byte GPU format
    // (see VertexPacking.h); it is drawn by VS_ExPacked (color) / the packed alpha depth-shadow path.
    {
        std::vector<ExVertexStructGPU> packed = VertexPacking::Pack( wrappedVertices.data(), wrappedVertices.size() );
        wmi->MeshVertexBuffer->Init( packed.data(), static_cast<unsigned int>(packed.size() * sizeof( ExVertexStructGPU )), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
    }
    wmi->MeshIndexBuffer->Init( &wrappedIndices[0], wrappedIndices.size() * sizeof( unsigned int ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
    if ( shadowIndexBuffer )
        wmi->MeshShadowIndexBuffer->Init( &wrappedShadowIndices[0], wrappedShadowIndices.size() * sizeof( unsigned int ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );

    // Position-only companion stream for opaque depth/shadow passes (same ordering as above).
    BuildWrappedPositionBuffer( wmi, wrappedVertices );
    // Only world tessellation and height-map shading read this stream; public builds force both off at
    // startup (automation may keep them), so the costly weld is skipped there unless one is on.
    {
        const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
#ifdef PUBLIC_RELEASE
        const bool wantTessStream = rs.WorldTessellation || rs.HeightMapShading;
#else
        const bool wantTessStream = true;
#endif
        if ( Engine::IsModernBackend() && wantTessStream ) BuildWrappedTessStream( wmi, wrappedVertices, wrappedIndices, allMeshes, std::move( tessRefs ) );
    }

    *outWrappedMesh = wmi;
    GetStaticLightFarField().CaptureWorldVertices( wrappedVertices, indoorLocation );

    // Everything that needed the full 60-byte vertices has run (section buffers uploaded, both
    // WrapVertexBuffers passes done); trade them for the 28-byte slim copy. See WorldVertexCPU.
    {
        size_t slimBytes = 0;
        for ( WorldMeshInfo* mesh : allMeshes ) {
            mesh->ShrinkCpuVertices();
            slimBytes += mesh->CpuVertices.size() * sizeof( WorldVertexCPU );
        }
        Logging::Inf( "Worldmesh: CPU vertex copy shrunk to {} MB (was {} MB)",
            (slimBytes / (1024 * 1024)), ((totalWorldVertices * sizeof( ExVertexStruct )) / (1024 * 1024)) );
    }

    // Calculate the approx midpoint of the world
    avgSections /= (float)numSections;

    if ( info ) {
        /*WorldInfo i;
        i.MidPoint = avgSections * WORLD_SECTION_SIZE;
        i.LowestVertex = 0;
        i.HighestVertex = 0;

        memcpy(info, &i, sizeof(WorldInfo));*/

        XMStoreFloat2( &info->MidPoint, avgSections * WORLD_SECTION_SIZE );
        info->LowestVertex = 0;
        info->HighestVertex = 0;
    }
    //SaveSectionsToObjUnindexed("Test.obj", (*outSections));

    return XR_SUCCESS;
}

/** Creates the FullSectionMesh for the given section */
void WorldConverter::GenerateFullSectionMesh( WorldMeshSectionInfo& section ) {
    ZoneScoped;

    std::vector<ExVertexStruct> vx;

    // Pre-calculate total triangle count to avoid reallocations
    size_t totalVerts = 0;
    for ( auto const& it : section.WorldMeshes ) {
        if ( !it.first.Material || it.first.Material->HasAlphaTest() ) continue;
        totalVerts += it.second->Indices.size();
    }
    for ( auto const& it : section.Vobs ) {
        if ( it->IsIndoorVob ) continue;
        for ( auto const& itm : it->VisualInfo->Meshes ) {
            if ( !itm.first || itm.first->HasAlphaTest() ) continue;
            for ( unsigned int m = 0; m < itm.second.size(); m++ )
                totalVerts += itm.second[m]->Indices.size();
        }
    }
    vx.reserve( totalVerts );

    for ( auto const& it : section.WorldMeshes ) {
        if ( !it.first.Material ||
            it.first.Material->HasAlphaTest() )
            continue;

        // Slim CPU copy; this path only ever wanted Position anyway.
        const std::vector<WorldVertexCPU>& src = it.second->CpuVertices;
        for ( unsigned int i = 0; i < it.second->Indices.size(); i += 3 ) {
            // Push all triangles
            vx.emplace_back( src[it.second->Indices[i]].Position );
            vx.emplace_back( src[it.second->Indices[i + 1]].Position );
            vx.emplace_back( src[it.second->Indices[i + 2]].Position );
        }
    }

    // Get VOBs
    for ( auto const& it : section.Vobs ) {
        if ( it->IsIndoorVob )
            continue;

        XMFLOAT4X4 world; it->Vob->GetWorldMatrix( world );
        XMMATRIX XMM_world = XMMatrixTranspose( XMLoadFloat4x4( &world ) );

        // Insert the vob
        for ( auto const& itm : it->VisualInfo->Meshes ) {
            if ( !itm.first ||
                itm.first->HasAlphaTest() )
                continue;

            for ( unsigned int m = 0; m < itm.second.size(); m++ ) {
                for ( unsigned int i = 0; i < itm.second[m]->Indices.size(); i++ ) {
                    ExVertexStruct v = itm.second[m]->Vertices[itm.second[m]->Indices[i]];

                    // Transform everything into world space
                    XMFLOAT3 Position;
                    Position.x = v.Position.x;
                    Position.y = v.Position.y;
                    Position.z = v.Position.z;
                    XMStoreFloat3( &Position, XMVector3TransformCoord( XMLoadFloat3( &Position ), XMM_world ) );
                    v.Position = Position;
                    vx.emplace_back( v );
                }
            }
        }
    }

    // Catch empty section
    if ( vx.empty() )
        return;

    // Index the mesh
    std::vector<ExVertexStruct> indexedVertices;
    std::vector<VERTEX_INDEX> indices;

    section.FullStaticMesh = new MeshInfo;
    section.FullStaticMesh->Vertices = std::move( vx );

    // Create the buffers
    Engine::GraphicsEngine->CreateVertexBuffer( section.FullStaticMesh->MeshVertexBuffer );

    // Init and fill them
    section.FullStaticMesh->MeshVertexBuffer->Init( &section.FullStaticMesh->Vertices[0], section.FullStaticMesh->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
    Engine::GAPI->GetRendererState().RendererInfo.SkeletalVerticesDataSize += section.FullStaticMesh->Vertices.size() * sizeof( ExVertexStruct );
}

/** Returns what section the given position is in */
INT2 WorldConverter::GetSectionOfPos( const float3& pos ) {
    // Find out where it belongs
    int px = static_cast<int>((pos.x / WORLD_SECTION_SIZE) + 0.5f);
    int py = static_cast<int>((pos.z / WORLD_SECTION_SIZE) + 0.5f);

    // Fix the centerpiece
    /*if (pos.x < 0)
        px-=1;

    if (pos.z < 0)
        py-=1;*/

    return INT2( px, py );
}

/** Converts a triangle fan to a list */
void WorldConverter::TriangleFanToList( ExVertexStruct* input, unsigned int numInputVertices, std::vector<ExVertexStruct>* outVertices ) {
    for ( UINT i = 1; i < numInputVertices - 1; i++ ) {
        outVertices->emplace_back( input[0] );
        outVertices->emplace_back( input[i + 1] );
        outVertices->emplace_back( input[i] );
    }
}

/** Saves the given section-array to an obj file */
void WorldConverter::SaveSectionsToObjUnindexed( const char* file, const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections ) {
    FILE* f = fopen( file, "w" );

    if ( !f ) {
        Logging::Err( "Failed to open file {} for writing!", file );
        return;
    }

    fputs( "o World\n", f );

    for ( auto const& itx : sections ) {
        for ( auto const& ity : itx.second ) {
            for ( auto const& it : ity.second.WorldMeshes ) {
                for ( auto const& vtx : it.second->CpuVertices ) {
                    std::string ln = "v " + std::to_string( vtx.Position.x ) + " " + std::to_string( vtx.Position.y ) + " " + std::to_string( vtx.Position.z ) + "\n";
                    fputs( ln.c_str(), f );
                }
            }
        }
    }

    fclose( f );
}

/** Extracts a 3DS-Mesh from a zCVisual */
void WorldConverter::Extract3DSMeshFromVisual( zCProgMeshProto* visual, MeshVisualInfo* meshInfo ) {
    ZoneScoped;

    std::vector<ExVertexStruct> vertices;

    // Get the data out for all submeshes
    visual->ConstructVertexBuffer( &vertices );

    // This visual can hold multiple submeshes, each with it's own indices
    for ( int i = 0; i < visual->GetNumSubmeshes(); i++ ) {
        zCSubMesh* m = visual->GetSubmesh( i );

        // Get the data from the indices
        for ( int n = 0; n < m->WedgeList.NumInArray; n++ ) {
            const auto& wedge = m->WedgeList.Get( n );
            int idx = wedge.position;

            vertices[idx].TexCoord.x = wedge.texUV.x; // This produces wrong results
            vertices[idx].TexCoord.y = wedge.texUV.y;
            vertices[idx].Color = 0xFFFFFFFF;
            vertices[idx].Normal = wedge.normal;
        }

        // Get indices
        std::vector<VERTEX_INDEX> indices;
        indices.reserve( m->TriList.NumInArray * 3 );
        for ( int n = 0; n < m->TriList.NumInArray; n++ ) {
            const auto& triWedge = m->TriList.Get( n ).wedge;
            indices.emplace_back( m->WedgeList.Get( triWedge[0] ).position );
            indices.emplace_back( m->WedgeList.Get( triWedge[1] ).position );
            indices.emplace_back( m->WedgeList.Get( triWedge[2] ).position );
        }

        RepairZeroLengthVertexNormals( vertices, indices );

        zCMaterial* mat = m->Material;

        MeshInfo* mi = new MeshInfo;

        // WTF. These meshes all have incrementally MORE vertices the further this goes.
        // all meshes share the same vertex-vector
        mi->Vertices = vertices;
        mi->Indices = std::move(indices);
        mi->meshId = s_MeshManager->RecordMesh( m );

        // Create the buffers
        Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshVertexBuffer );
        Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshIndexBuffer );

        // Optimize static submesh ordering for better cache and vertex fetch locality (optional).
        OptimizeMeshBuffers( mi->MeshVertexBuffer.get(), mi->Indices, mi->Vertices, &mi->ShadowIndices, nullptr );

        // Init and fill it
        if ( MeshesOwnBuffers() ) {
            mi->MeshVertexBuffer->Init( &mi->Vertices[0], mi->Vertices.size() * sizeof( ExVertexStruct ) );
            mi->MeshIndexBuffer->Init( &mi->Indices[0], mi->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER );
            CreateShadowIndexBuffer( mi );
        } else {
            DropMeshBuffers( mi );
        }

        meshInfo->Meshes[mat].emplace_back( mi );
    }

    meshInfo->Visual = visual;
}

/** Extracts a skeletal mesh from a zCMeshSoftSkin. Reads the live softskin list, so main thread only
    - the background path uses the span overload with a snapshot it holds references on. */
void WorldConverter::ExtractSkeletalMeshFromVob( zCModel* model, SkeletalMeshVisualInfo* skeletalMeshInfo ) {
    zCArray<zCMeshSoftSkin*>* list = model->GetMeshSoftSkinList();
    ExtractSkeletalMeshFromVob( model, std::span<zCMeshSoftSkin* const>( list->Array, list->NumInArray ), skeletalMeshInfo );
}

void WorldConverter::ExtractSkeletalMeshFromVob( zCModel* model, std::span<zCMeshSoftSkin* const> softSkins, SkeletalMeshVisualInfo* skeletalMeshInfo ) {
    ZoneScoped;

    // This type has multiple skinned meshes inside
    for ( size_t skin = 0; skin < softSkins.size(); skin++ ) {
        zCMeshSoftSkin* s = softSkins[skin];

        // A softskin being torn down still reports its old submesh count while its submesh array is already
        // null, and GetSubmesh is plain arithmetic off that base, so it hands out bogus addresses. Dropping
        // the mesh costs one NPC's geometry until the next re-extract; dereferencing it costs the process.
        if ( !s || !s->GetSubmeshes() || !s->GetVertWeightStream() ) {
            // GetModelName() is a plain read of the prototype's own string - no ZENGIN call, no allocation -
            // so it is safe from a worker thread.
            static std::atomic<bool> loggedTornSoftSkin = false;
            if ( !loggedTornSoftSkin.exchange( true ) ) {
                Logging::Wrn( "Skipped a zCMeshSoftSkin with no submesh/weight data on '{}' (skin {}) - skipping further reports",
                    model->GetModelName(), skin );
            }
            continue;
        }

        std::vector<ExSkelVertexStruct> posList;

        // This stream is built as the following:
        // 4byte int - Num of nodes
        // sizeof(zTWeightEntry) - The entry
        char* stream = s->GetVertWeightStream();

        // Get bone weights for each vertex
        for ( int i = 0; i < s->GetPositionList()->NumInArray; i++ ) {
            // Get num of nodes
            int numNodes = *reinterpret_cast<int*>(stream);
            stream += 4;

            ExSkelVertexStruct& vx = posList.emplace_back();
            //vx.Position = s->GetPositionList()->Array[i];
            vx.Normal = float3( 0, 0, 0 );
            ZeroMemory( vx.weights, sizeof( vx.weights ) );
            ZeroMemory( vx.Position, sizeof( vx.Position ) );
            ZeroMemory( vx.boneIndices, sizeof( vx.boneIndices ) );

            for ( int n = 0; n < numNodes; n++ ) {
                // Get entry
                zTWeightEntry weightEntry = *reinterpret_cast<zTWeightEntry*>(stream);
                stream += sizeof( zTWeightEntry );

                //if (s->GetNormalsList() && i < s->GetNormalsList()->NumInArray)
                //	(*vx.Normal.toMFLOAT3()) += weightEntry.Weight * (*s->GetNormalsList()->Array[i]);

                // Get index and weight
                if ( n < 4 ) {
                    alignas(16) float floats[4] = { weightEntry.VertexPosition.x, weightEntry.VertexPosition.y,
                                                    weightEntry.VertexPosition.z, weightEntry.Weight };
                    alignas(16) unsigned short halfs[4];
                    QuantizeHalfFloat_X4( floats, halfs );

                    vx.weights[n] = halfs[3];
                    vx.boneIndices[n] = weightEntry.NodeIndex;
                    vx.Position[n][0] = halfs[0];
                    vx.Position[n][1] = halfs[1];
                    vx.Position[n][2] = halfs[2];
                }
            }
        }

        // The rest is the same as a zCProgMeshProto, but with a different vertex type
        for ( int i = 0; i < s->GetNumSubmeshes(); i++ ) {
            std::vector<ExSkelVertexStruct> vertices;
            std::vector<ExVertexStruct> bindPoseVertices;
            std::vector<VERTEX_INDEX> indices;
            // Get the data out
            zCSubMesh* m = s->GetSubmesh( i );
            zCArrayAdapt<float3>* nr = s->GetNormalsList();

            // Get indices
            indices.reserve( m->TriList.NumInArray * 3 );
            for ( int t = 0; t < m->TriList.NumInArray; t++ ) {
                zTPMTriangle& triangle = m->TriList.Array[t];
                indices.emplace_back( triangle.wedge[2] );
                indices.emplace_back( triangle.wedge[1] );
                indices.emplace_back( triangle.wedge[0] );
            }

            // Get vertices
            vertices.reserve( m->WedgeList.NumInArray );
            bindPoseVertices.reserve( m->WedgeList.NumInArray );
            for ( int v = 0; v < m->WedgeList.NumInArray; v++ ) {
                zTPMWedge& wedge = m->WedgeList.Array[v];
                vertices.push_back( posList[wedge.position] );

                ExSkelVertexStruct& vx = vertices.back();
                int normalPosition = static_cast<int>(wedge.position);
                if ( normalPosition < nr->NumInArray ) {
                    vx.Normal = nr->Array[normalPosition];
                } else {
                    vx.Normal = wedge.normal;
                }

                vx.BindPoseNormal = wedge.normal;
                vx.TexCoord = wedge.texUV;

                // Save vertexpos in bind pose, to run PNAEN on it
                ExVertexStruct& pvx = bindPoseVertices.emplace_back();
                pvx.Position = s->GetPositionList()->Array[wedge.position];
                pvx.Normal = vx.Normal;
                pvx.TexCoord = vx.TexCoord;
                pvx.Color = 0xFFFFFFFF;
            }

            zCMaterial* mat = m->Material;

            SkeletalMeshInfo* mi = new SkeletalMeshInfo;
            mi->Vertices = std::move(vertices);
            mi->Indices = std::move(indices);
            mi->meshId = s_MeshManager->RecordMesh( m );
            mi->IndexClass = SkinIndexClassOf( mi->Indices );

            MeshInfo* bmi = new MeshInfo;
            bmi->Indices = mi->Indices; // copy them
            bmi->Vertices = std::move(bindPoseVertices);

            // The modern renderer draws skinned meshes from its skeletal arena (D3D12MeshArena) and never
            // draws the bind pose, so neither gets per-mesh GPU buffers there.
            if ( !Engine::IsModernBackend() ) {
                Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshVertexBuffer );
                Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshIndexBuffer );
                mi->MeshVertexBuffer->Init( &mi->Vertices[0], mi->Vertices.size() * sizeof( ExSkelVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                mi->MeshIndexBuffer->Init( &mi->Indices[0], mi->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );

                Engine::GraphicsEngine->CreateVertexBuffer( bmi->MeshVertexBuffer );
                Engine::GraphicsEngine->CreateVertexBuffer( bmi->MeshIndexBuffer );
                bmi->MeshVertexBuffer->Init( &bmi->Vertices[0], bmi->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                bmi->MeshIndexBuffer->Init( &bmi->Indices[0], bmi->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
            }

            Engine::GAPI->GetRendererState().RendererInfo.SkeletalVerticesDataSize += mi->Vertices.size() * sizeof( ExVertexStruct );
            Engine::GAPI->GetRendererState().RendererInfo.SkeletalVerticesDataSize += mi->Indices.size() * sizeof( VERTEX_INDEX );

            skeletalMeshInfo->SkeletalMeshes[mat].emplace_back( mi );
            skeletalMeshInfo->Meshes[mat].emplace_back( bmi );
        }
    }

    // From the snapshot, not model->GetVisualName(): that re-reads the live softskin list, which is
    // exactly the thing the caller took a snapshot to stop touching.
    if ( !softSkins.empty() && softSkins[0] )
        skeletalMeshInfo->VisualName = softSkins[0]->GetObjectNameView();
}

/** Extracts a zCProgMeshProto from a zCModel */
namespace {
    /** A softskin's vertices in the model's current pose, indexed like its position list. */
    struct SoftSkinPose {
        std::vector<XMFLOAT3> Positions;
        std::vector<XMFLOAT3> Normals;
    };

    /** Skins 'skin' on the CPU with the model-space node transforms. False if there is nothing to draw. */
    bool PoseSoftSkin( zCMeshSoftSkin* skin, const std::vector<XMFLOAT4X4>& nodeTransforms, SoftSkinPose& pose ) {
        if ( !skin || !skin->GetSubmeshes() || !skin->GetVertWeightStream() ) return false;

        const int numPositions = skin->GetPositionList()->NumInArray;
        const zCArrayAdapt<float3>* normals = skin->GetNormalsList();
        pose.Positions.resize( numPositions );
        pose.Normals.resize( numPositions );

        const char* stream = skin->GetVertWeightStream();   // per position: int count, then count zTWeightEntry
        for ( int i = 0; i < numPositions; i++ ) {
            const int numNodes = *reinterpret_cast<const int*>(stream);
            stream += sizeof( int );

            XMVECTOR position = XMVectorZero();
            XMVECTOR normal = XMVectorZero();
            for ( int n = 0; n < numNodes; n++, stream += sizeof( zTWeightEntry ) ) {
                const zTWeightEntry entry = *reinterpret_cast<const zTWeightEntry*>(stream);
                if ( entry.NodeIndex >= nodeTransforms.size() ) continue;

                const XMMATRIX trafo = XMMatrixTranspose( XMLoadFloat4x4( &nodeTransforms[entry.NodeIndex] ) );
                position += entry.Weight * XMVector3TransformCoord( XMLoadFloat3( &entry.VertexPosition ), trafo );
                // The normal is stored in the first node's space only (see VS_ExSkeletal.hlsl).
                if ( n == 0 && i < normals->NumInArray )
                    normal = XMVector3TransformNormal( XMLoadFloat3( &normals->Array[i] ), trafo );
            }
            XMStoreFloat3( &pose.Positions[i], position );
            XMStoreFloat3( &pose.Normals[i], normal );
        }
        return true;
    }

    /** Converts one node's submeshes (indices/vertices, meshopt optimization, buffer creation) and appends
        the result into meshInfo/vertexBuffers/indexBuffers/meshInfos. Shared by ExtractProgMeshProtoFromModel
        (main thread) and ExtractProgMeshProtoFromModelAsync's worker job - 'nodeTrafoObjToModel' is
        a snapshot rather than the live node, since the async path may run this after the node
        list has moved on (see ExtractProgMeshProtoFromModelAsync). Nothing in here touches ZENGIN state,
        matching what Extract3DSMeshFromVisual2 (also worker-called) already relies on for CreateVertexBuffer/
        GetRendererState/GetMaterialInfoFrom. 'pose' replaces the positions and normals of a softskin. */
    void ConvertModelNodeSubmeshes( zCProgMeshProto* visual, const XMFLOAT4X4& nodeTrafoObjToModel,
            const std::string& visualName, MeshVisualInfo* meshInfo,
            std::list<std::vector<ExVertexStruct>*>& vertexBuffers,
            std::list<std::vector<VERTEX_INDEX>*>& indexBuffers,
            std::list<MeshInfo*>& meshInfos,
            XMFLOAT3& bbmin, XMFLOAT3& bbmax, const SoftSkinPose* pose = nullptr ) {
        const XMFLOAT3* posList = pose ? pose->Positions.data() : visual->GetPositionList()->Array;
        XMMATRIX nodeTrafo = XMMatrixTranspose( XMLoadFloat4x4( &nodeTrafoObjToModel ) );

        std::vector<ExVertexStruct> vertices;
        std::vector<VERTEX_INDEX> indices;
        for ( int i = 0; i < visual->GetNumSubmeshes(); i++ ) {
            //std::vector<ExSkelVertexStruct> vertices;
            // Get the data out
            zCSubMesh* m = visual->GetSubmesh( i );
            vertices.clear();
            indices.clear();

            // Get indices
            indices.reserve( m->TriList.NumInArray * 3 );
            for ( int t = 0; t < m->TriList.NumInArray; t++ ) {
                zTPMTriangle& triangle = m->TriList.Array[t];
                indices.emplace_back( triangle.wedge[2] );
                indices.emplace_back( triangle.wedge[1] );
                indices.emplace_back( triangle.wedge[0] );
            }

            // Get vertices
            vertices.reserve( m->WedgeList.NumInArray );
            for ( int v = 0; v < m->WedgeList.NumInArray; v++ ) {
                zTPMWedge& wedge = m->WedgeList.Array[v];
                vertices.emplace_back();

                ExVertexStruct& vx = vertices.back();
                XMStoreFloat3( &vx.Position, XMVector3TransformCoord( XMLoadFloat3( &posList[wedge.position] ), nodeTrafo ) );
                vx.TexCoord = wedge.texUV;
                // The position bakes the node's bind-pose transform in (above); the normal must rotate by the SAME
                // transform or it stays in the attachment's raw local mesh space while position moves into node/
                // model space. At draw time both then get the outer per-instance world matrix (PrepareFrameSkeletals'
                // attWorld = modelWorld * boneCache[n]) applied identically to position and normal — if the normal
                // never got this node-local rotation, it ends up in the wrong space entirely, so N.L (and thus the
                // CSM shadow test's occlusion sampling and the direct sun term) come out wrong/near-zero regardless
                // of the attachment's actual orientation or shadow state, leaving only the flat ambient floor visible
                // — exactly "same brightness in sun or in shadow".
                const XMFLOAT3& normal = pose ? pose->Normals[wedge.position] : wedge.normal;
                XMStoreFloat3( &vx.Normal, XMVector3Normalize( XMVector3TransformNormal( XMLoadFloat3( &normal ), nodeTrafo ) ) );
                vx.Color = 0xFFFFFFFF;

                // Check bounding box
                bbmin.x = bbmin.x > vx.Position.x ? vx.Position.x : bbmin.x;
                bbmin.y = bbmin.y > vx.Position.y ? vx.Position.y : bbmin.y;
                bbmin.z = bbmin.z > vx.Position.z ? vx.Position.z : bbmin.z;

                bbmax.x = bbmax.x < vx.Position.x ? vx.Position.x : bbmax.x;
                bbmax.y = bbmax.y < vx.Position.y ? vx.Position.y : bbmax.y;
                bbmax.z = bbmax.z < vx.Position.z ? vx.Position.z : bbmax.z;
            }


            // Create the indexed mesh
            if ( vertices.empty() ) {
                Logging::Wrn( "Empty submesh (#{}) on Visual {}", i, visualName );
                continue;
            }

            RepairZeroLengthVertexNormals( vertices, indices );

            // Create the buffers and sort the mesh into the structure
            MeshInfo* mi = new MeshInfo;
            mi->Vertices = vertices;
            mi->Indices = indices;
            mi->meshId = s_MeshManager->RecordMesh( m );

            // Create the buffers
            const bool arenaOnly = AttachmentDrawnFromArena( meshInfo );
            Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshVertexBuffer );

            // Optimize faces/vertices (optional - see RendererSettings.EnableMeshOptimization)
            OptimizeMeshBuffers( mi->MeshVertexBuffer.get(), mi->Indices, mi->Vertices,
                arenaOnly ? nullptr : &mi->ShadowIndices, nullptr );

            // Init and fill it
            if ( !MeshesOwnBuffers() ) {
                DropMeshBuffers( mi );
            } else {
                Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshIndexBuffer );
                mi->MeshVertexBuffer->Init( &mi->Vertices[0], mi->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                mi->MeshIndexBuffer->Init( &mi->Indices[0], mi->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
                CreateShadowIndexBuffer( mi );
            }

            Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += mi->Vertices.size() * sizeof( ExVertexStruct );
            Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += mi->Indices.size() * sizeof( VERTEX_INDEX );

            zCMaterial* mat = m->Material;
            meshInfo->Meshes[mat].emplace_back( mi );

            MeshKey key;
            key.Material = mat;
            key.Texture = mat->GetTextureSingle();
            key.Info = Engine::GAPI->GetMaterialInfoFrom( mat );

            meshInfo->MeshesByTexture[key].emplace_back( mi );
            if ( key.Texture && ( Engine::IsModernBackend() ? TextureHeaders::HasAlpha( key.Texture ) : key.Texture->HasAlphaChannel() ) ) {
                meshInfo->NeedsAlphaTesting = true;
            }

            vertexBuffers.emplace_back( &mi->Vertices );
            indexBuffers.emplace_back( &mi->Indices );
            meshInfos.emplace_back( mi );
        }
    }

    /** Wraps up a MeshVisualInfo once every node's submeshes have been converted: builds the fat
        vertex/index buffer offsets and the bounding box/Visual/VisualName fields. Shared tail of
        ExtractProgMeshProtoFromModel and ExtractProgMeshProtoFromModelAsync's worker job. */
    void FinishProgMeshProtoFromModel( MeshVisualInfo* meshInfo, zCVisual* visual, const std::string& visualName,
            std::list<std::vector<ExVertexStruct>*>& vertexBuffers,
            std::list<std::vector<VERTEX_INDEX>*>& indexBuffers,
            std::list<MeshInfo*>& meshInfos,
            XMFLOAT3 bbmin, XMFLOAT3 bbmax ) {
        std::vector<ExVertexStruct> wrappedVertices;
        std::vector<unsigned int> wrappedIndices;
        std::vector<unsigned int> offsets;

        if ( !vertexBuffers.empty() ) {
            // Calculate fat vertexbuffer
            WorldConverter::WrapVertexBuffers( vertexBuffers, indexBuffers, wrappedVertices, wrappedIndices, offsets );

            // Propergate the offsets
            int i = 0;
            for ( auto const& it : meshInfos ) {
                it->BaseIndexLocation = offsets[i++];
            }

            // FullMesh's buffers are gone - see the note in Extract3DSMeshFromVisual2. Nothing ever bound
            // them; only BaseIndexLocation above is actually consumed.
        }

        // No usable node visual at all: leave a degenerate-but-finite box. The ±FLT_MAX
        // seeds would otherwise survive into MeshSize as an infinity, and MeshSize drives
        // the small-vob/draw-distance and pointlight-shadow cull radii.
        if ( vertexBuffers.empty() ) {
            bbmin = XMFLOAT3( 0, 0, 0 );
            bbmax = XMFLOAT3( 0, 0, 0 );
        }

        meshInfo->BBox.Min = bbmin;
        meshInfo->BBox.Max = bbmax;
        XMStoreFloat( &meshInfo->MeshSize, XMVector3Length( (XMLoadFloat3( &bbmin ) - XMLoadFloat3( &bbmax )) ) );
        XMStoreFloat3( &meshInfo->MidPoint, 0.5f * (XMLoadFloat3( &bbmin ) + XMLoadFloat3( &bbmax )) );

        meshInfo->Visual = visual;
        meshInfo->VisualName = visualName;
    }
}

void WorldConverter::ExtractProgMeshProtoFromModel( zCModel* model, MeshVisualInfo* meshInfo ) {
    ZoneScoped;

    XMFLOAT3 bbmin = XMFLOAT3( FLT_MAX, FLT_MAX, FLT_MAX );
    XMFLOAT3 bbmax = XMFLOAT3( -FLT_MAX, -FLT_MAX, -FLT_MAX );

    std::list<std::vector<ExVertexStruct>*> vertexBuffers;
    std::list<std::vector<VERTEX_INDEX>*> indexBuffers;
    std::list<MeshInfo*> meshInfos;

    model->UpdateAttachedVobs();
    model->UpdateMeshLibTexAniState();

    const std::string visualName( model->GetModelName() );
    zCArray<zCModelNodeInst*>* nodeList = model->GetNodeList();
    std::vector<XMFLOAT4X4> nodeTransforms;
    model->GetBoneTransformsTo( nodeTransforms );
    for ( int i = 0; i < nodeList->NumInArray; i++ ) {
        zCModelNodeInst* node = nodeList->Array[i];
        if ( !node->NodeVisual )
            continue;

        const char* ext = node->NodeVisual->GetFileExtension( 0 );

        bool isMMS = strcmp( ext, ".MMS" ) == 0;
        if ( !isMMS && strcmp( ext, ".3DS" ) != 0 )
            continue;

        zCProgMeshProto* visual = static_cast<zCProgMeshProto*>(node->NodeVisual);
        if ( isMMS ) {
            visual = reinterpret_cast<zCMorphMesh*>(node->NodeVisual)->GetMorphMesh();
        }

        ConvertModelNodeSubmeshes( visual, nodeTransforms[i], visualName, meshInfo,
            vertexBuffers, indexBuffers, meshInfos, bbmin, bbmax );
    }

    XMFLOAT4X4 identity;
    XMStoreFloat4x4( &identity, XMMatrixIdentity() );
    SoftSkinPose pose;
    const zCArray<zCMeshSoftSkin*>* softSkins = model->GetMeshSoftSkinList();
    for ( int i = 0; i < softSkins->NumInArray; i++ ) {
        if ( !PoseSoftSkin( softSkins->Array[i], nodeTransforms, pose ) ) continue;
        ConvertModelNodeSubmeshes( softSkins->Array[i], identity, visualName, meshInfo,
            vertexBuffers, indexBuffers, meshInfos, bbmin, bbmax, &pose );
    }

    FinishProgMeshProtoFromModel( meshInfo, model, visualName, vertexBuffers, indexBuffers, meshInfos, bbmin, bbmax );
}

/** Extracts a zCProgMeshProto from a zCMesh */
void WorldConverter::ExtractProgMeshProtoFromMesh( zCMesh* mesh, MeshVisualInfo* meshInfo ) {
    ZoneScoped;

    zCPolygon** polys = mesh->GetPolygons();
    int numPolys = mesh->GetNumPolygons();
    zCMaterial* mat = (numPolys > 0 ? polys[0]->GetMaterial() : nullptr);

    int numPolyVertsTotal = 0;
    for ( int i = 0; i < numPolys; i++ ) {
        zCPolygon* poly = polys[i];
        numPolyVertsTotal += poly->GetNumPolyVertices();
    }

    std::vector<ExVertexStruct> vertices;
    vertices.reserve( numPolyVertsTotal * 3 /* 3x due to TriangleFanToList */);

    std::vector<VERTEX_INDEX> indices;
    std::vector<ExVertexStruct> polyVertices;

    for ( int i = 0; i < numPolys; i++ ) {
        zCPolygon* poly = polys[i];
        zCVertex** const polyVerticies = poly->getVertices();
        zCVertFeature** const polyFeatures = poly->getFeatures();

        // Extract poly vertices
        polyVertices.clear();
        const auto numPolyVeritcies = poly->GetNumPolyVertices();
        polyVertices.reserve( numPolyVeritcies );

        for ( int v = 0; v < numPolyVeritcies; v++ ) {
            const zCVertex* vertex = polyVerticies[v];
            const zCVertFeature* feature = poly->getFeatures()[v];

            ExVertexStruct& t = polyVertices.emplace_back();
            t.Position = vertex->Position;
            t.TexCoord = feature->texCoord;
            t.Normal = feature->normal;
            t.Color = feature->lightStatic;
        }

        // Make triangles
        TriangleFanToList( &polyVertices[0], polyVertices.size(), &vertices );
    }

    indices.reserve( vertices.size() );
    for ( VERTEX_INDEX i = 0; i < static_cast<VERTEX_INDEX>(vertices.size()); ++i ) {
        indices.push_back( i );
    }

    RepairZeroLengthVertexNormals( vertices, indices );

    MeshInfo* mi = new MeshInfo;
    mi->Vertices = std::move(vertices);
    mi->Indices = std::move(indices);

    // Create the buffers
    Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshVertexBuffer );
    Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshIndexBuffer );

    // Optimize static mesh ordering for better cache and vertex fetch locality (optional).
    OptimizeMeshBuffers( mi->MeshVertexBuffer.get(), mi->Indices, mi->Vertices, &mi->ShadowIndices, nullptr );

    // Init and fill it
    if ( MeshesOwnBuffers() ) {
        mi->MeshVertexBuffer->Init( &mi->Vertices[0], mi->Vertices.size() * sizeof( ExVertexStruct ) );
        mi->MeshIndexBuffer->Init( &mi->Indices[0], mi->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER );
        CreateShadowIndexBuffer( mi );
    } else {
        DropMeshBuffers( mi );
    }

    meshInfo->Meshes[mat].emplace_back( mi );
    meshInfo->Visual = reinterpret_cast<zCVisual*>(mesh);
}

namespace {
    /** Rest-mesh source for a morph attachment. Resolved on the game thread - StartAni can install a
        refShapeAni at any time, which changes the rest pose. */
    struct MorphRestSource {
        const void* Key = nullptr;          // null means "no rest mesh for this one"
        const float3* Positions = nullptr;  // pristine, never written by the engine after load
        int NumVert = 0;
    };

    MorphRestSource ResolveMorphRestSource( zCMorphMesh* mm ) {
        MorphRestSource src;
        if ( !mm ) {
            return src;
        }

        // refShape instances get their own key, hence their own rest mesh. Only safe because attachment
        // batching keys on the MeshInfo pointer - on meshId, two rest poses of one head would collide.
        const void* key = mm->GetRestPoseKey();
        if ( !key ) {
            return src;
        }
        int numVert = 0;
        const float3* positions = mm->GetRestPositions( numVert );
        if ( !positions || numVert <= 0 ) {
            return src;
        }
        src.Key = key;
        src.Positions = positions;
        src.NumVert = numVert;
        return src;
    }

    /** Acquires (and fills, if we are the first) the shared rest mesh. Worker-thread safe. */
    void AttachMorphRestVisual( MeshVisualInfo* morphVisual, zCProgMeshProto* pm, const MorphRestSource& src ) {
        if ( !src.Key || !pm || morphVisual->RestVisual ) {
            return;
        }

        bool needsFill = false;
        MeshVisualInfo* rest = s_SharedVisualRegistry->Acquire( src.Key, needsFill );
        if ( needsFill ) {
            WorldConverter::Extract3DSMeshFromVisual2( pm, rest, src.Positions, src.NumVert );
            rest->Ready.store( true, std::memory_order_release );
        }
        morphVisual->RestVisual = rest;
    }
}

/** Drops this node's attachment(s) back to the shared registry and empties the slot. The slot itself
    stays in the map - callers read find() != end() as "extraction already attempted for this node". */
void WorldConverter::ReleaseNodeAttachments( SkeletalNodeAttachments& attachments, int index ) {
    auto& slot = attachments[index];
    for ( MeshVisualInfo* mvi : slot ) {
        s_SharedVisualRegistry->Release( mvi );
    }
    slot.clear();
}

void WorldConverter::ReleaseAllNodeAttachments( SkeletalNodeAttachments& attachments ) {
    for ( auto& [index, slot] : attachments ) {
        for ( MeshVisualInfo* mvi : slot ) {
            s_SharedVisualRegistry->Release( mvi );
        }
    }
    attachments.clear();
}

/** Extracts a node-visual */
void WorldConverter::ExtractNodeVisual( int index, zCModelNodeInst* node, SkeletalNodeAttachments& attachments ) {
    ZoneScoped;

    // Only allow 1 attachment
    ReleaseNodeAttachments( attachments, index );

    // Extract node visuals
    if ( node->NodeVisual ) {
        const char* ext = node->NodeVisual->GetFileExtension( 0 );

        bool isMMS = strcmp( ext, ".MMS" ) == 0;
        if ( isMMS || strcmp( ext, ".3DS" ) == 0 ) {
            zCProgMeshProto* pm = static_cast<zCProgMeshProto*>(node->NodeVisual);
            if ( isMMS ) {
                pm = reinterpret_cast<zCMorphMesh*>(node->NodeVisual)->GetMorphMesh();
            }

            if ( pm->GetNumSubmeshes() == 0 ) {
                return;
            }

            // Every other vob with this visual gets the same object back; only the first converts.
            bool needsFill = false;
            MeshVisualInfo* mi = s_SharedVisualRegistry->Acquire( node->NodeVisual, needsFill );
            if ( needsFill ) {
                if ( isMMS && !mi->MorphMeshVisual ) {
                    mi->MorphMeshVisual = reinterpret_cast<void*>(node->NodeVisual);
                    zCObject_AddRef( mi->MorphMeshVisual );
                }

                Extract3DSMeshFromVisual2( pm, mi );
                if ( isMMS ) {
                    mi->Visual = node->NodeVisual;
                    AttachMorphRestVisual( mi, pm, ResolveMorphRestSource( reinterpret_cast<zCMorphMesh*>(node->NodeVisual) ) );
                }
                mi->Ready.store( true, std::memory_order_release );
            }

            attachments[index].emplace_back( mi );
        } else if ( strcmp( ext, ".MDS" ) == 0 || strcmp( ext, ".ASC" ) == 0 ) {
            bool needsFill = false;
            MeshVisualInfo* mi = s_SharedVisualRegistry->Acquire( node->NodeVisual, needsFill );
            if ( needsFill ) {
                ExtractProgMeshProtoFromModel( static_cast<zCModel*>(node->NodeVisual), mi );
                mi->Ready.store( true, std::memory_order_release );
            }
            attachments[index].emplace_back( mi );
        }
    }
}

namespace {
    /** In-flight ExtractNodeVisualAsync jobs. Registered and pruned on the main thread only; the worker
        job itself never touches this list, so a waiter can hold the mutex while waiting on a job without
        ever deadlocking against it. Never more than a handful of entries (one per attachment currently
        popping in), so a flat vector beats a map here.

        'Visual' is held with a zCObject reference for as long as the job runs - see AsyncVisualExtractor
        for why waiting on the job instead cannot work. Released through that same class, so the release
        lands at a safe point rather than inside the pruner. */
    struct PendingNodeVisual {
        MeshVisualInfo* MeshInfo;
        zCVisual* Visual;
        TaskHandle<void> Task;
    };
    std::mutex s_PendingNodeVisualsMutex;
    std::vector<PendingNodeVisual> s_PendingNodeVisuals;

    /** Drops entries whose job has run to completion. Caller must hold s_PendingNodeVisualsMutex. */
    void PruneFinishedNodeVisualsLocked() {
        std::erase_if( s_PendingNodeVisuals, []( const PendingNodeVisual& p ) {
            if ( p.Task.future.valid()
                && p.Task.future.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready ) {
                return false;
            }
            // Never released inline: dropping the last reference runs the visual's destructor, which
            // re-enters OnVisualDeleted -> WaitForPendingNodeVisuals -> s_PendingNodeVisualsMutex,
            // which we are holding right now. That is a deadlock, not a race.
            s_AsyncVisualExtractor->QueueRelease( p.Visual );
            return true;
        } );
    }
}

/** Blocks until a background node-visual extraction targeting this MeshVisualInfo has finished. */
void WaitForPendingNodeVisualExtraction( MeshVisualInfo* meshInfo ) {
    std::scoped_lock lock( s_PendingNodeVisualsMutex );
    for ( auto& pending : s_PendingNodeVisuals ) {
        if ( pending.MeshInfo == meshInfo && pending.Task.future.valid() ) {
            pending.Task.future.wait();
        }
    }
    PruneFinishedNodeVisualsLocked();
}

void WorldConverter::WaitForPendingNodeVisuals( zCVisual* visual ) {
    std::scoped_lock lock( s_PendingNodeVisualsMutex );
    for ( auto& pending : s_PendingNodeVisuals ) {
        if ( pending.Visual == visual ) {
            // Every entry holds a reference on its visual until it is pruned, so the visual cannot be dying while
            // listed: if it is, something released a reference it did not own. Still joined, so the job does not
            // read the visual after we return, but reported, because the pin that should have made this
            // impossible was broken.
            Logging::Wrn( "EngineLifetime: visual {} is being destroyed while an extraction holding a reference to it "
                "is still listed; a reference was released twice", static_cast<const void*>( visual ) );
            if ( pending.Task.future.valid() ) pending.Task.future.wait();
        }
    }
    PruneFinishedNodeVisualsLocked();
}

void WorldConverter::WaitForAllPendingNodeVisuals() {
    std::scoped_lock lock( s_PendingNodeVisualsMutex );
    for ( auto& pending : s_PendingNodeVisuals ) {
        if ( pending.Task.future.valid() ) {
            pending.Task.future.wait();
        }
        s_AsyncVisualExtractor->QueueRelease( pending.Visual );
    }
    s_PendingNodeVisuals.clear();
}

void WorldConverter::PruneFinishedNodeVisuals() {
    std::scoped_lock lock( s_PendingNodeVisualsMutex );
    PruneFinishedNodeVisualsLocked();
}

bool WorldConverter::UseWorkerExtraction() {
    return Engine::WorkerThreadPool
        && !Engine::GAPI->GetRendererState().RendererSettings.SynchronousMeshExtraction;
}


namespace {
    /** -GSTRESSSLOWEXTRACT (debug/testing only, off by default): every background visual extraction job
        sleeps before it starts, so visuals stay not-Ready for many frames. That widens every "visual is still
        being extracted" window - most importantly a visual being destroyed (world/save load, vob removal)
        while a backend still tracks it as pending, which is how a freed visual once crashed D3D12's
        VOB arena retry list. Costs nothing without the switch beyond one cached bool. */
    bool SlowExtractStress() {
        static const bool s = [] {
            const bool on = GpuDebug::CommandLineHas( "-GSTRESSSLOWEXTRACT" );
            if ( on ) Logging::Wrn( "-GSTRESSSLOWEXTRACT: background visual extraction is artificially delayed (lifetime stress test)" );
            return on;
        }();
        return s;
    }
    void StallExtractionForStress() {
        if ( SlowExtractStress() ) std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
    }
}

/** Extracts a node-visual on a worker thread. See the header for the contract. */
void WorldConverter::ExtractNodeVisualAsync( int index, zCModelNodeInst* node, SkeletalNodeAttachments& attachments ) {
    ZoneScoped;

    if ( !node->NodeVisual || !UseWorkerExtraction() ) {
        ExtractNodeVisual( index, node, attachments );
        return;
    }

    const char* ext = node->NodeVisual->GetFileExtension( 0 );
    const bool isMMS = strcmp( ext, ".MMS" ) == 0;
    if ( !isMMS && strcmp( ext, ".3DS" ) != 0 ) {
        // .MDS/.ASC (and anything else): ExtractProgMeshProtoFromModel mutates ZENGIN state, so it has to
        // stay on the game thread. These are rare compared to the 3DS/MMS weapons, heads and held items.
        ExtractNodeVisual( index, node, attachments );
        return;
    }

    zCProgMeshProto* pm = isMMS
        ? reinterpret_cast<zCMorphMesh*>(node->NodeVisual)->GetMorphMesh()
        : static_cast<zCProgMeshProto*>(node->NodeVisual);
    if ( !pm || pm->GetNumSubmeshes() == 0 ) {
        return;
    }

    // Only allow 1 attachment (same rule as the synchronous path). The MeshVisualInfo destructor blocks
    // on this visual's own job, so replacing an attachment that is still being extracted is safe.
    ReleaseNodeAttachments( attachments, index );

    // If somebody already built (or is building) this visual we are done - no second worker job.
    bool needsFill = false;
    MeshVisualInfo* mi = s_SharedVisualRegistry->Acquire( node->NodeVisual, needsFill );
    attachments[index].emplace_back( mi );
    if ( !needsFill ) {
        return;
    }

    // Build the shell on this thread so the caller can already identify the attachment (Visual is what
    // the "did the visual change?" check compares against), then let a worker fill in the meshes.
    mi->Visual = node->NodeVisual;
    if ( isMMS && !mi->MorphMeshVisual ) {
        mi->MorphMeshVisual = reinterpret_cast<void*>(node->NodeVisual);
        zCObject_AddRef( mi->MorphMeshVisual );
    }
    mi->Ready.store( false, std::memory_order_relaxed );

    // Resolved here, not in the job: StartAni can install a refShapeAni at any time. The arrays it
    // points at are written once at load, so the worker can read them freely.
    const MorphRestSource restSource = isMMS
        ? ResolveMorphRestSource( reinterpret_cast<zCMorphMesh*>(node->NodeVisual) )
        : MorphRestSource{};

    // 'pm' lives inside nodeVisual (for .MMS it is the zCMorphMesh's inner progmesh), so the job may
    // only read it for as long as nodeVisual is alive. Handed back when the entry is pruned.
    zCVisual* nodeVisual = node->NodeVisual;
    zCObject_AddRef( nodeVisual );

    auto task = Engine::WorkerThreadPool->enqueue( [pm, mi, isMMS, restSource]( const std::stop_token& token ) {
        StallExtractionForStress();
        if ( token.stop_requested() ) {
            // Cancelled before a worker picked it up (world change / shutdown flush). Clear Visual so
            // the next frame notices the mismatch and re-extracts instead of rendering an empty
            // attachment forever.
            mi->Visual = nullptr;
            mi->Ready.store( true, std::memory_order_release );
            return;
        }
        Extract3DSMeshFromVisual2( pm, mi );
        if ( isMMS ) {
            // Extract3DSMeshFromVisual2 sets Visual to the morph mesh's inner progmesh; the attachment
            // identity is the outer zCMorphMesh (mirrors ExtractNodeVisual).
            mi->Visual = reinterpret_cast<zCVisual*>(mi->MorphMeshVisual);
            // A second conversion, but only for the first morph mesh resolving to this rest pose.
            AttachMorphRestVisual( mi, pm, restSource );
        }
        mi->Ready.store( true, std::memory_order_release );
    } );

    std::scoped_lock lock( s_PendingNodeVisualsMutex );
    PruneFinishedNodeVisualsLocked();
    s_PendingNodeVisuals.emplace_back( mi, nodeVisual, std::move( task ) );
}

/** Same as ExtractProgMeshProtoFromModel, but hands the meshoptimizer/buffer-creation part to a worker
    thread. See the header for the contract. */
void WorldConverter::ExtractProgMeshProtoFromModelAsync( zCModel* model, MeshVisualInfo* meshInfo ) {
    ZoneScoped;

    if ( !UseWorkerExtraction() ) {
        ExtractProgMeshProtoFromModel( model, meshInfo );
        return;
    }

    model->UpdateAttachedVobs();
    model->UpdateMeshLibTexAniState();

    // Snapshot every eligible node's (visual, model-space transform) up front: reading the nodes from a
    // worker would race the animation system. The submesh conversion itself only reads
    // the visual's own wedge/position arrays, which - like Extract3DSMeshFromVisual2's - are written
    // once at load and safe to read off-thread.
    struct ModelNodeMeshSource {
        zCProgMeshProto* Visual;
        XMFLOAT4X4 Trafo;
    };
    std::vector<ModelNodeMeshSource> sources;

    const std::string visualName( model->GetModelName() );
    zCArray<zCModelNodeInst*>* nodeList = model->GetNodeList();
    std::vector<XMFLOAT4X4> nodeTransforms;
    model->GetBoneTransformsTo( nodeTransforms );
    for ( int i = 0; i < nodeList->NumInArray; i++ ) {
        zCModelNodeInst* node = nodeList->Array[i];
        if ( !node->NodeVisual )
            continue;

        const char* ext = node->NodeVisual->GetFileExtension( 0 );

        bool isMMS = strcmp( ext, ".MMS" ) == 0;
        if ( !isMMS && strcmp( ext, ".3DS" ) != 0 )
            continue;

        zCProgMeshProto* visual = static_cast<zCProgMeshProto*>(node->NodeVisual);
        if ( isMMS ) {
            visual = reinterpret_cast<zCMorphMesh*>(node->NodeVisual)->GetMorphMesh();
        }

        sources.push_back( { visual, nodeTransforms[i] } );
    }

    meshInfo->Ready.store( false, std::memory_order_relaxed );

    // Keep the model (and therefore every node visual it still owns) alive for the worker's duration.
    zCObject_AddRef( model );

    auto task = Engine::WorkerThreadPool->enqueue( [sources = std::move( sources ), meshInfo, visualName, model]
            ( const std::stop_token& token ) {
        StallExtractionForStress();
        // Unlike ExtractNodeVisualAsync's job, 'meshInfo' lives in a long-lived map (GothicAPI::
        // ParticleEffectProgMeshes / StaticMeshVisuals) that only (re-)triggers extraction when no entry
        // exists yet - see Extract3DSMeshFromVisual2Async for why cancellation must not skip the work.
        XMFLOAT3 bbmin = XMFLOAT3( FLT_MAX, FLT_MAX, FLT_MAX );
        XMFLOAT3 bbmax = XMFLOAT3( -FLT_MAX, -FLT_MAX, -FLT_MAX );

        std::list<std::vector<ExVertexStruct>*> vertexBuffers;
        std::list<std::vector<VERTEX_INDEX>*> indexBuffers;
        std::list<MeshInfo*> meshInfos;

        for ( const auto& source : sources ) {
            ConvertModelNodeSubmeshes( source.Visual, source.Trafo, visualName, meshInfo,
                vertexBuffers, indexBuffers, meshInfos, bbmin, bbmax );
        }

        FinishProgMeshProtoFromModel( meshInfo, model, visualName, vertexBuffers, indexBuffers, meshInfos, bbmin, bbmax );
        meshInfo->Ready.store( true, std::memory_order_release );
    } );

    std::scoped_lock lock( s_PendingNodeVisualsMutex );
    PruneFinishedNodeVisualsLocked();
    s_PendingNodeVisuals.emplace_back( meshInfo, static_cast<zCVisual*>( model ), std::move( task ) );
}

void WorldConverter::Extract3DSMeshFromVisual2Async( zCVisual* holdVisual, zCProgMeshProto* pm, MeshVisualInfo* meshInfo ) {
    ZoneScoped;

    if ( !UseWorkerExtraction() ) {
        Extract3DSMeshFromVisual2( pm, meshInfo );
        return;
    }

    meshInfo->Ready.store( false, std::memory_order_relaxed );

    zCObject_AddRef( holdVisual );

    auto task = Engine::WorkerThreadPool->enqueue( [pm, meshInfo]( const std::stop_token& token ) {
        StallExtractionForStress();
        // Unlike ExtractNodeVisualAsync's job, 'meshInfo' here is NOT about to be deleted by the caller -
        // it lives in a long-lived map (StaticMeshVisuals / ParticleEffectProgMeshes) that OnAddVob /
        // AddParticleEffect only (re-)triggers extraction for when no entry exists yet. Bailing out on
        // cancellation and still marking Ready would leave a permanently hollow entry - nobody would ever
        // retry it, since as far as the map is concerned this visual is already "loaded" (just with zero
        // meshes). So extract unconditionally; a cancellation here only ever means "a world
        // reset/clearAndFlush caught this job mid-queue", not "the result no longer matters".
        Extract3DSMeshFromVisual2( pm, meshInfo );
        meshInfo->Ready.store( true, std::memory_order_release );
    } );

    std::scoped_lock lock( s_PendingNodeVisualsMutex );
    PruneFinishedNodeVisualsLocked();
    s_PendingNodeVisuals.emplace_back( meshInfo, holdVisual, std::move( task ) );
}

/** Updates a Morph-Mesh visual */
void WorldConverter::UpdateMorphMeshVisual( void* v, MeshVisualInfo* meshInfo ) {
    ZoneScoped;

    zCMorphMesh* visual = reinterpret_cast<zCMorphMesh*>(v);
    visual->GetTexAniState()->UpdateTexList(); // always update tex list, otherwise texture corrupt (very rarely).

    const auto now = Engine::GAPI->GetFrameNumber();
    if ( meshInfo->LastAniUpdateFrame == now ) {
        return;
    }
    meshInfo->LastAniUpdateFrame = now;

    // Always the engine's: AdvanceAnis is the animation STATE machine (weights, frames, channel
    // lifetime, random anis), not the deform. Only the deform below has an alternative.
    visual->AdvanceAnis();

    zCProgMeshProto* morphMesh = visual->GetMorphMesh();
    if ( !morphMesh )
        return;

    MorphBlend::LogPrototypeBudget( visual );

    // GPU fold: everything below - the deform, the per-wedge ExVertexStruct expansion and the vertex-buffer
    // re-upload - becomes one Dispatch per submesh the backend records later this frame. All that happens
    // here is snapshotting the channel state.
    //
    // No CPU fallback inside this mode: the vertex buffers are GPU-written DEFAULT-heap UAVs, so nothing here
    // could write them. An instance Register() refuses (see MorphGpu.cpp) keeps the undeformed conversion
    // pose, which is what every out-of-range morph attachment already draws.
    if ( MorphGpu::IsActive() ) {
        MorphGpu::Register( visual, meshInfo );
        return;
    }

    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( settings.VerifyMorphBlend ) {
        // Runs both deforms and reports the worst disagreement. Deliberately rate-limited rather than
        // per-mesh-per-frame; one bad visual will still show up within a second or two.
        const float deviation = MorphBlend::CompareAgainstEngine( visual );
        static size_t s_lastReportFrame = 0;
        static float s_worstSeen = 0.0f;
        if ( deviation >= 0.0f ) {
            s_worstSeen = std::max( s_worstSeen, deviation );
        }
        if ( now - s_lastReportFrame > 300 ) {
            s_lastReportFrame = now;
            Logging::Inf( "MorphBlend verify: worst deviation {} units over the last 300 frames", s_worstSeen );
            s_worstSeen = 0.0f;
        }
    }

    // The deform. 'posList' ends up pointing at whichever one produced this frame's positions.
    const float3* posList = nullptr;
    static std::vector<float3> reimplementedPositions;
    if ( settings.UseReimplementedMorphBlend && !settings.VerifyMorphBlend ) {
        int restCount = 0;
        const float3* rest = visual->GetRestPositions( restCount );
        zCArrayAdapt<float3>* livePositions = morphMesh->GetPositionList();
        if ( rest && restCount >= livePositions->NumInArray && livePositions->NumInArray > 0 ) {
            static std::vector<MorphBlend::ChannelState> channels;
            MorphBlend::CaptureChannels( visual, channels );
            reimplementedPositions.resize( livePositions->NumInArray );
            MorphBlend::Apply( channels, rest, livePositions->NumInArray, reimplementedPositions.data() );
            posList = reimplementedPositions.data();
        }
    }
    if ( !posList ) {
        // Engine deform (also the fallback when the rest positions aren't available). VerifyMorphBlend
        // already called this inside CompareAgainstEngine, but it is idempotent for a given state.
        visual->CalcVertexPositions();
        posList = morphMesh->GetPositionList()->Array;
    }
    static std::vector<ExVertexStruct> vertices;
    for ( int i = 0; i < morphMesh->GetNumSubmeshes(); i++ ) {
        vertices.clear();

        zCSubMesh* s = morphMesh->GetSubmesh( i );
        vertices.reserve( s->WedgeList.NumInArray );
        for ( int v = 0; v < s->WedgeList.NumInArray; v++ ) {
            zTPMWedge& wedge = s->WedgeList.Array[v];

            ExVertexStruct& vx = vertices.emplace_back();
            vx.Position = posList[wedge.position];
            vx.Normal = wedge.normal;
            vx.TexCoord = wedge.texUV;
            vx.Color = 0xFFFFFFFF;
        }

        for ( auto const& it : meshInfo->Meshes ) {
            for ( auto& mi : it.second ) {
                if ( mi->MeshIndex == i ) {
                    // Accessor, not the member: an instance that has been out of morph range for a while
                    // has had its dynamic buffer handed back, and this is the draw that needs it again.
                    if ( GfxVertexBuffer* vb = mi->GetMeshVertexBuffer() ) {
                        vb->UpdateBuffer( &vertices[0], vertices.size() * sizeof( ExVertexStruct ) );
                    }
                    goto Out_Of_Nested_Loop;
                }
            }
        }
        Out_Of_Nested_Loop:;
    }
}

/** Extracts a 3DS-Mesh from a zCVisual */
void WorldConverter::Extract3DSMeshFromVisual2( zCProgMeshProto* visual, MeshVisualInfo* meshInfo, const float3* positionOverride, int positionOverrideCount ) {
    ZoneScoped;

    XMFLOAT3 bbmin = XMFLOAT3( FLT_MAX, FLT_MAX, FLT_MAX );
    XMFLOAT3 bbmax = XMFLOAT3( -FLT_MAX, -FLT_MAX, -FLT_MAX );

    // Wedges index the full position list, so a short override would read out of bounds - ignore it.
    zCArrayAdapt<float3>* livePositions = visual->GetPositionList();
    const float3* posList = ( positionOverride && positionOverrideCount >= livePositions->NumInArray )
        ? positionOverride
        : livePositions->Array;

    std::list<std::vector<ExVertexStruct>*> vertexBuffers;
    std::list<std::vector<VERTEX_INDEX>*> indexBuffers;
    std::list<MeshInfo*> meshInfos;

    // Construct unindexed mesh
    std::vector<ExVertexStruct> vertices;
    std::vector<VERTEX_INDEX> indices;
    const auto numSubmeshes = visual->GetNumSubmeshes();
    for ( int i = 0; i < numSubmeshes; i++ ) {
        zCSubMesh* s = visual->GetSubmesh( i );
        vertices.clear();
        indices.clear();

        // Get vertices
        indices.reserve( s->TriList.NumInArray * 3 );
        for ( int t = 0; t < s->TriList.NumInArray; t++ ) {
            zTPMTriangle& triangle = s->TriList.Array[t];
            indices.emplace_back( triangle.wedge[2] );
            indices.emplace_back( triangle.wedge[1] );
            indices.emplace_back( triangle.wedge[0] );
        }

        vertices.reserve( s->WedgeList.NumInArray );
        for ( int v = 0; v < s->WedgeList.NumInArray; v++ ) {
            zTPMWedge& wedge = s->WedgeList.Array[v];
            vertices.emplace_back();
            ExVertexStruct& vx = vertices.back();
            vx.Position = posList[wedge.position];
            vx.Normal = wedge.normal;
            vx.TexCoord = wedge.texUV;
            vx.Color = 0xFFFFFFFF;
            //if (visual->GetSubmeshes()[i].Material)
            //	vx.Color = visual->GetSubmeshes()[i].Material->GetColor(); // Bake materialcolor into the mesh. This is ok for the most meshes.

            // Check bounding box
            bbmin.x = bbmin.x > vx.Position.x ? vx.Position.x : bbmin.x;
            bbmin.y = bbmin.y > vx.Position.y ? vx.Position.y : bbmin.y;
            bbmin.z = bbmin.z > vx.Position.z ? vx.Position.z : bbmin.z;

            bbmax.x = bbmax.x < vx.Position.x ? vx.Position.x : bbmax.x;
            bbmax.y = bbmax.y < vx.Position.y ? vx.Position.y : bbmax.y;
            bbmax.z = bbmax.z < vx.Position.z ? vx.Position.z : bbmax.z;
        }


        // Create the indexed mesh
        if ( vertices.empty() ) {
            Logging::Wrn( "Empty submesh (#{}) on Visual {}", i, visual->GetObjectName() );
            continue;
        }

        RepairZeroLengthVertexNormals( vertices, indices );

        // Create the buffers and sort the mesh into the structure
        MeshInfo* mi = new MeshInfo;
        mi->Vertices = std::move( vertices );
        mi->Indices = std::move( indices );
        mi->MeshIndex = i;
        mi->meshId = s_MeshManager->RecordMesh( s );

        // Create the buffers
        const bool arenaOnly = AttachmentDrawnFromArena( meshInfo );
        Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshVertexBuffer );
        if ( MeshesOwnBuffers() ) Engine::GraphicsEngine->CreateVertexBuffer( mi->MeshIndexBuffer );

        if ( meshInfo->MorphMeshVisual ) {
            // A morph submesh deliberately skips OptimizeFaces/OptimizeVertices: both deform paths address
            // this buffer by WEDGE INDEX, so the wedge numbering has to survive.
            if ( MorphGpu::IsActive() ) {
                // GPU fold: a DEFAULT-heap UAV written by MorphFold.hlsl, never by the CPU. Initialized with
                // this conversion's pose, so it is drawable before its first fold; the fold only ever
                // rewrites the leading 12-byte Position of each vertex.
                mi->MeshVertexBuffer->Init( &mi->Vertices[0], mi->Vertices.size() * sizeof( ExVertexStruct ),
                    static_cast<GfxVertexBuffer::EBindFlags>( GfxVertexBuffer::B_VERTEXBUFFER | GfxVertexBuffer::B_UNORDERED_ACCESS ),
                    GfxVertexBuffer::U_DEFAULT );
            } else {
                // CPU deform: re-uploaded whole by UpdateMorphMeshVisual every animation frame this instance
                // is inside kMorphMeshMaxDistance, so it has to stay CPU-writable.
                mi->MeshVertexBuffer->Init( &mi->Vertices[0], mi->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
            }
        } else {
            // The reduced level is built by OptimizeVertices below (MeshLodBuilder.h). D3D12 ONLY: the VOB
            // arena is its sole consumer, and on D3D11 it would mean one more per-sub-mesh index buffer on
            // the backend closest to the 32-bit VA ceiling. Asking for no LOD skips the meshopt
            // simplification pass and leaves LodIndices empty, so nothing downstream allocates.

            // Optimize faces/vertices (optional - see RendererSettings.EnableMeshOptimization). The attachment
            // arena draws full indices only, so an arena-only mesh skips the shadow and LOD levels.
            OptimizeMeshBuffers( mi->MeshVertexBuffer.get(), mi->Indices, mi->Vertices,
                arenaOnly ? nullptr : &mi->ShadowIndices,
                ( Engine::IsModernBackend() && !arenaOnly ) ? &mi->LodIndices : nullptr );

            // Init and fill it
            if ( !MeshesOwnBuffers() ) {
                DropMeshBuffers( mi );
            } else {
                mi->MeshVertexBuffer->Init( &mi->Vertices[0], mi->Vertices.size() * sizeof( ExVertexStruct ), D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
            }
        }
        if ( MeshesOwnBuffers() ) {
            mi->MeshIndexBuffer->Init( &mi->Indices[0], mi->Indices.size() * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER, D3D11VertexBuffer::U_IMMUTABLE );
            CreateShadowIndexBuffer( mi );
        }

        Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += mi->Vertices.size() * sizeof( ExVertexStruct );
        Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += mi->Indices.size() * sizeof( VERTEX_INDEX );
        Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += mi->LodIndices.size() * sizeof( VERTEX_INDEX );

        zCMaterial* mat = s->Material;
        meshInfo->Meshes[mat].emplace_back( mi );

        MeshKey key;
        key.Material = mat;
        key.Texture = mat->GetTextureSingle();
        key.Info = Engine::GAPI->GetMaterialInfoFrom( mat );

        meshInfo->MeshesByTexture[key].emplace_back( mi );
        if ( key.Texture && ( Engine::IsModernBackend() ? TextureHeaders::HasAlpha( key.Texture ) : key.Texture->HasAlphaChannel() ) ) {
            meshInfo->NeedsAlphaTesting = true;
        }

        vertexBuffers.emplace_back( &mi->Vertices );
        indexBuffers.emplace_back( &mi->Indices );
        meshInfos.emplace_back( mi );
    }

    std::vector<ExVertexStruct> wrappedVertices;
    std::vector<unsigned int> wrappedIndices;
    std::vector<unsigned int> offsets;

    if ( visual->GetNumSubmeshes() ) {
        // Calculate fat vertexbuffer
        WorldConverter::WrapVertexBuffers( vertexBuffers, indexBuffers, wrappedVertices, wrappedIndices, offsets );

        // Propergate the offsets
        int i = 0;
        for ( auto const& it : meshInfos ) {
            it->BaseIndexLocation = offsets[i];

            i++;
        }

        // MeshVisualInfo::FullMesh is gone: it was write-only, two IMMUTABLE buffers per converted visual
        // costing only VRAM and address space. WrapVertexBuffers still runs - the draw paths read
        // BaseIndexLocation above.
    }

    // Every submesh was empty: don't let the ±FLT_MAX seeds turn MeshSize into an infinity.
    if ( vertexBuffers.empty() ) {
        bbmin = XMFLOAT3( 0, 0, 0 );
        bbmax = XMFLOAT3( 0, 0, 0 );
    }

    meshInfo->BBox.Min = bbmin;
    meshInfo->BBox.Max = bbmax;
    XMStoreFloat( &meshInfo->MeshSize, XMVector3Length( (XMLoadFloat3( &bbmin ) - XMLoadFloat3( &bbmax )) ) );
    XMStoreFloat3( &meshInfo->MidPoint, 0.5f * (XMLoadFloat3( &bbmin ) + XMLoadFloat3( &bbmax )) );

    meshInfo->Visual = visual;
    meshInfo->VisualName = visual->GetObjectName();
}

const float eps = 0.001f;

struct CmpClass // class comparing vertices in the set
{
    bool operator() ( const std::pair<ExVertexStruct, int>& p1, const std::pair<ExVertexStruct, int>& p2 ) const {
        if ( fabs( p1.first.Position.x - p2.first.Position.x ) > eps ) return p1.first.Position.x < p2.first.Position.x;
        if ( fabs( p1.first.Position.y - p2.first.Position.y ) > eps ) return p1.first.Position.y < p2.first.Position.y;
        if ( fabs( p1.first.Position.z - p2.first.Position.z ) > eps ) return p1.first.Position.z < p2.first.Position.z;

        if ( fabs( p1.first.TexCoord.x - p2.first.TexCoord.x ) > eps ) return p1.first.TexCoord.x < p2.first.TexCoord.x;
        if ( fabs( p1.first.TexCoord.y - p2.first.TexCoord.y ) > eps ) return p1.first.TexCoord.y < p2.first.TexCoord.y;

        // Normal and Color are part of the key: these are per-wedge values from
        // ZenGin (crease-smoothed vertNormal / baked lightStatic), and merging two
        // wedges that only agree on position+UV would silently throw one of them
        // away - which used to flatten shading across creases and destroy baked
        // light. Color additionally carries the wave amplitude/speed bytes for
        // water materials, so it must never be merged away either.
        if ( fabs( p1.first.Normal.x - p2.first.Normal.x ) > eps ) return p1.first.Normal.x < p2.first.Normal.x;
        if ( fabs( p1.first.Normal.y - p2.first.Normal.y ) > eps ) return p1.first.Normal.y < p2.first.Normal.y;
        if ( fabs( p1.first.Normal.z - p2.first.Normal.z ) > eps ) return p1.first.Normal.z < p2.first.Normal.z;

        if ( p1.first.Color != p2.first.Color ) return p1.first.Color < p2.first.Color;

        // Lightmap coordinates: neighbouring polys can lie on different lightmaps
        if ( fabs( p1.first.TexCoord2.x - p2.first.TexCoord2.x ) > eps ) return p1.first.TexCoord2.x < p2.first.TexCoord2.x;
        if ( fabs( p1.first.TexCoord2.y - p2.first.TexCoord2.y ) > eps ) return p1.first.TexCoord2.y < p2.first.TexCoord2.y;

        return false;
    }
};

/** Indexes the given vertex array */
void WorldConverter::IndexVertices( ExVertexStruct* input, unsigned int numInputVertices, std::vector<ExVertexStruct>& outVertices, std::vector<VERTEX_INDEX>& outIndices ) {
    std::set<std::pair<ExVertexStruct, int>, CmpClass> vertices;
    int index = 0;

    // Take the index from the insert result, not a separate counter: CmpClass is an epsilon comparator and
    // therefore not a strict weak ordering, so a find() can miss an element insert() then rejects as
    // equivalent, emitting an index >= outVertices.size(). meshopt's buildTriangleAdjacency indexes its
    // counts[] by it with the bounds assert compiled out, so that corrupts the heap rather than failing.
    for ( unsigned int i = 0; i < numInputVertices; i++ ) {
        auto [it, inserted] = vertices.insert( std::make_pair( input[i], index ) );
        outIndices.emplace_back( static_cast<VERTEX_INDEX>(it->second) );
        if ( inserted ) ++index;
    }

    // 16-bit indices: a mesh merged from many sources can exceed this ceiling.
    if ( static_cast<size_t>(index) > static_cast<size_t>(std::numeric_limits<VERTEX_INDEX>::max()) + 1 ) {
        Logging::Err( "IndexVertices: {} unique vertices exceeds the 16-bit index range - mesh truncated", index );
    }

    // Check for overlaying triangles and throw them out
    // Some mods do that for the worldmesh for example
    gtl::flat_hash_set<std::tuple<VERTEX_INDEX, VERTEX_INDEX, VERTEX_INDEX>> triangles;
    triangles.reserve( outIndices.size() / 3 );
    for ( size_t i = 0; i < outIndices.size(); i += 3 ) {
        // Insert every combination of indices here. Duplicates will be ignored
        triangles.insert( std::make_tuple( outIndices[i + 0], outIndices[i + 1], outIndices[i + 2] ) );
    }

    // Extract the cleaned triangles to the indices vector
    outIndices.clear();
    outIndices.reserve( triangles.size() );

    for ( auto const& it : triangles ) {
        outIndices.emplace_back( std::get<0>( it ) );
        outIndices.emplace_back( std::get<1>( it ) );
        outIndices.emplace_back( std::get<2>( it ) );
    }

    // Notice that the vertices in the set are not sorted by the index
    // so you'll have to rearrange them like this:
    outVertices.clear();
    outVertices.resize( vertices.size() );
    // No range guard needed anymore: every stored index came from an insert that actually happened,
    // so it is < vertices.size() by construction.
    for ( auto const& it : vertices ) {
        outVertices[it.second] = it.first;
    }
}

void WorldConverter::IndexVertices( ExVertexStruct* input, unsigned int numInputVertices, std::vector<ExVertexStruct>& outVertices, std::vector<unsigned int>& outIndices ) {
    std::set<std::pair<ExVertexStruct, int>, CmpClass> vertices;
    int index = 0;

    // Same invariant as the VERTEX_INDEX overload above - see the comment there.
    for ( unsigned int i = 0; i < numInputVertices; i++ ) {
        auto [it, inserted] = vertices.insert( std::make_pair( input[i], index ) );
        outIndices.emplace_back( static_cast<unsigned int>(it->second) );
        if ( inserted ) ++index;
    }

    // Notice that the vertices in the set are not sorted by the index
    // so you'll have to rearrange them like this:
    outVertices.clear();
    outVertices.resize( vertices.size() );
    for ( auto const& it : vertices )
        outVertices[it.second] = it.first;
}

/** Marks the edges of the mesh */
void WorldConverter::MarkEdges( std::vector<ExVertexStruct>& vertices, std::vector<VERTEX_INDEX>& indices ) {

}

/** Builds a big vertexbuffer from the world sections */
void WorldConverter::WrapVertexBuffers( const std::list<std::vector<ExVertexStruct>*>& vertexBuffers,
    const std::list<std::vector<VERTEX_INDEX>*>& indexBuffers,
    std::vector<ExVertexStruct>& outVertices,
    std::vector<unsigned int>& outIndices,
    std::vector<unsigned int>& outOffsets ) {
    // Pre-calculate totals to avoid reallocations
    size_t totalVertices = 0;
    size_t totalIndices = 0;
    for ( auto const& itv : vertexBuffers ) totalVertices += itv->size();
    for ( auto const& iti : indexBuffers )  totalIndices  += iti->size();

    std::vector<unsigned int> vxOffsets;
    vxOffsets.reserve( vertexBuffers.size() + 1 );
    vxOffsets.emplace_back( 0 );

    outVertices.reserve( outVertices.size() + totalVertices );
    outIndices.reserve( outIndices.size() + totalIndices );
    outOffsets.reserve( indexBuffers.size() + 1 );

    // Pack vertices
    for ( auto const& itv : vertexBuffers ) {
        outVertices.insert( outVertices.end(), itv->begin(), itv->end() );

        vxOffsets.emplace_back( vxOffsets.back() + itv->size() );
    }

    // Pack indices
    outOffsets.emplace_back( 0 );
    int off = 0;
    for ( auto const& iti : indexBuffers ) {
        for ( auto&& vi = iti->begin(); vi != iti->end(); ++vi ) {
            outIndices.emplace_back( static_cast<unsigned int>( *vi ) + vxOffsets[off] );
        }
        off++;

        outOffsets.emplace_back( outOffsets.back() + iti->size() );
    }
}

/** Caches a mesh */
void WorldConverter::CacheMesh( const std::map<std::string, std::vector<std::pair<std::vector<ExVertexStruct>, std::vector<VERTEX_INDEX>>>> geometry, const std::string& file ) {
    FILE* f = fopen( file.c_str(), "wb" );
    // Write version
    int Version = MESH_CACHE_VERSION;
    fwrite( &Version, sizeof( Version ), 1, f );

    // Write num textures
    size_t numTextures = geometry.size();
    fwrite( &numTextures, sizeof( numTextures ), 1, f );

    for ( auto const& it : geometry ) {
        // Save texture name
        uint8_t numTxNameChars = static_cast<uint8_t>(it.first.size());
        fwrite( &numTxNameChars, sizeof( numTxNameChars ), 1, f );
        fwrite( &it.first[0], numTxNameChars, 1, f );

        // Save num submeshes
        uint8_t numSubmeshes = static_cast<uint8_t>(it.second.size());
        fwrite( &numSubmeshes, sizeof( numSubmeshes ), 1, f );

        for ( uint8_t i = 0; i < numSubmeshes; i++ ) {
            // Save vertices
            size_t numVertices = it.second[i].first.size();
            fwrite( &numVertices, sizeof( numVertices ), 1, f );
            fwrite( &it.second[i].first[0], sizeof( ExVertexStruct ) * it.second[i].first.size(), 1, f );

            // Save indices
            size_t numIndices = it.second[i].second.size();
            fwrite( &numIndices, sizeof( numIndices ), 1, f );
            fwrite( &it.second[i].second[0], sizeof( VERTEX_INDEX ) * it.second[i].second.size(), 1, f );
        }
    }

    fclose( f );
}

namespace {
    ExVertexStruct LerpQuadMarkVertex( const ExVertexStruct& a, const ExVertexStruct& b, float t ) {
        auto lerp = [t]( float x, float y ) { return x + ( y - x ) * t; };
        ExVertexStruct v = a;
        v.Position = float3( lerp( a.Position.x, b.Position.x ), lerp( a.Position.y, b.Position.y ), lerp( a.Position.z, b.Position.z ) );
        v.Normal = float3( lerp( a.Normal.x, b.Normal.x ), lerp( a.Normal.y, b.Normal.y ), lerp( a.Normal.z, b.Normal.z ) );
        v.TexCoord = float2( lerp( a.TexCoord.x, b.TexCoord.x ), lerp( a.TexCoord.y, b.TexCoord.y ) );
        DWORD color = 0;
        for ( int c = 0; c < 32; c += 8 ) {
            const float ca = static_cast<float>( ( a.Color >> c ) & 0xFF ), cb = static_cast<float>( ( b.Color >> c ) & 0xFF );
            color |= static_cast<DWORD>( lerp( ca, cb ) + 0.5f ) << c;
        }
        v.Color = color;
        return v;
    }

    /** Sutherland-Hodgman against one edge of the uv unit square: keeps sign * (uv[axis] - edge) >= 0. */
    void ClipQuadMarkPolyToUv( std::vector<ExVertexStruct>& poly, std::vector<ExVertexStruct>& scratch, int axis, float edge, float sign ) {
        scratch.clear();
        const size_t n = poly.size();
        for ( size_t i = 0; i < n; ++i ) {
            const ExVertexStruct& a = poly[i];
            const ExVertexStruct& b = poly[( i + 1 ) % n];
            const float da = sign * ( ( axis ? a.TexCoord.y : a.TexCoord.x ) - edge );
            const float db = sign * ( ( axis ? b.TexCoord.y : b.TexCoord.x ) - edge );
            if ( da >= 0.0f ) scratch.push_back( a );
            if ( ( da >= 0.0f ) != ( db >= 0.0f ) ) scratch.push_back( LerpQuadMarkVertex( a, b, da / ( da - db ) ) );
        }
        poly.swap( scratch );
    }
}

/** Updates a quadmark info */
void WorldConverter::UpdateQuadMarkInfo( QuadMarkInfo* info, zCQuadMark* mark, const float3& position ) {
    zCMesh* mesh = mark->GetQuadMesh();

    int numPolys = mesh->GetNumPolygons();
    zCPolygon** polys = mesh->GetPolygons();
    zCMaterial* mat = (numPolys > 0 ? polys[0]->GetMaterial() : mark->GetMaterial());

    // Main thread only (CreateQuadMark hook, GothicAPI::AnimateQuadMarks); reused so animation doesn't allocate
    static std::vector<ExVertexStruct> quadVertices;
    static std::vector<ExVertexStruct> polyVertices;
    static std::vector<ExVertexStruct> clipScratch;
    quadVertices.clear();

    // Clipping to the uv square adds at most one vertex per edge
    int maxVertices = 0;
    for ( int i = 0; i < numPolys; i++ )
        maxVertices += ( polys[i]->GetNumPolyVertices() + 4 - 2 ) * 3;

    for ( int i = 0; i < numPolys; i++ ) {
        zCPolygon* poly = polys[i];

        // Extract poly vertices
        polyVertices.clear();
        for ( int v = 0; v < poly->GetNumPolyVertices(); v++ ) {
            zCVertex* vertex = poly->getVertices()[v];
            zCVertFeature* feature = poly->getFeatures()[v];

            polyVertices.emplace_back();
            ExVertexStruct& t = polyVertices.back();
            t.Position = vertex->Position;
            t.TexCoord = feature->texCoord;
            t.Normal = feature->normal;
            if ( mat && (mat->GetAlphaFunc() == zMAT_ALPHA_FUNC_MUL || mat->GetAlphaFunc() == zMAT_ALPHA_FUNC_MUL2) )
                t.Color = 0xFFFFFFFF;
            else
                t.Color = feature->lightStatic;   // alpha = zTQuadMarkAniState::alpha while fading
        }

        // ZenGin draws the texture clamped; a scaling-up mark's uvs reach far outside [0, 1], where the
        // clamped edge texels are transparent. Cut those parts off instead of clamping the vertex uvs.
        for ( int axis = 0; axis < 2 && polyVertices.size() >= 3; ++axis ) {
            ClipQuadMarkPolyToUv( polyVertices, clipScratch, axis, 0.0f, 1.0f );
            if ( polyVertices.size() >= 3 ) ClipQuadMarkPolyToUv( polyVertices, clipScratch, axis, 1.0f, -1.0f );
        }
        if ( polyVertices.size() < 3 ) continue;
        for ( ExVertexStruct& t : polyVertices ) {
            t.TexCoord.x = std::min( 1.0f, std::max( 0.0f, t.TexCoord.x ) );
            t.TexCoord.y = std::min( 1.0f, std::max( 0.0f, t.TexCoord.y ) );
        }

        // Make triangles
        TriangleFanToList( &polyVertices[0], polyVertices.size(), &quadVertices );
    }

    info->Position = position;
    if ( quadVertices.empty() ) {
        info->Mesh.reset();
        info->NumVertices = 0;
        return;
    }

    const unsigned int bytes = static_cast<unsigned int>( quadVertices.size() * sizeof( ExVertexStruct ) );
    if ( mark->IsAnimating() ) {
        // Rewritten every frame until the animation ends; sized for the unclipped worst case
        const unsigned int capacity = static_cast<unsigned int>( maxVertices * sizeof( ExVertexStruct ) );
        if ( !info->Mesh || !info->Dynamic || info->Mesh->GetSizeInBytes() < bytes ) {
            info->Mesh.reset();
            Engine::GraphicsEngine->CreateVertexBuffer( info->Mesh );
            info->Mesh->Init( nullptr, std::max( capacity, bytes ), GfxVertexBuffer::B_VERTEXBUFFER, GfxVertexBuffer::U_DYNAMIC, GfxVertexBuffer::CA_WRITE );
            info->Dynamic = true;
        }
        info->Mesh->UpdateBuffer( quadVertices.data(), bytes );
    } else {
        info->Mesh.reset();
        Engine::GraphicsEngine->CreateVertexBuffer( info->Mesh );
        info->Mesh->Init( quadVertices.data(), bytes );
        info->Dynamic = false;
    }
    info->NumVertices = static_cast<int>( quadVertices.size() );
}

/** Converts ExVertexStruct into a zCPolygon*-Attay */
void WorldConverter::ConvertExVerticesTozCPolygons( const std::vector<ExVertexStruct>& vertices, const std::vector<VERTEX_INDEX>& indices, zCMaterial* material, std::vector<zCPolygon*>& polyArray ) {
    for ( size_t i = 0; i < indices.size(); i += 3 ) {
        // Create and init polyong
        zCPolygon* poly = new zCPolygon();
        poly->Constructor();
        poly->AllocVertPointers( 3 );
        poly->AllocVertData();
        poly->SetMaterial( material );

        // Fill data
        zCVertex** vx = poly->getVertices();
        for ( int v = 0; v < 3; v++ ) {

            vx[v]->MyIndex = v;
            vx[v]->TransformedIndex = 0;
            vx[v]->Position = vertices[indices[i + v]].Position;

            poly->getFeatures()[v]->lightStatic = 0xFFFFFFFF;
            poly->getFeatures()[v]->normal = vertices[indices[i + v]].Normal;
            poly->getFeatures()[v]->texCoord = vertices[indices[i + v]].TexCoord;
        }

        zCVertex* vtmp = vx[1];
        zCVertFeature* ftmp = poly->getFeatures()[1];

        vx[1] = vx[2];
        poly->getFeatures()[1] = poly->getFeatures()[2];

        vx[2] = vtmp;
        poly->getFeatures()[2] = ftmp;

        poly->CalcNormal();

        // Add to array
        polyArray.emplace_back( poly );
    }
}
