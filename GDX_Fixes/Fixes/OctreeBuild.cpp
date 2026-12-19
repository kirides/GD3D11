/*  OctreeBuild: zCRayTurbo's octrees are built with each polygon's center computed once and sorted into all 8
    children in one SIMD pass.

    What: the two calls of zCMeshOctreeNode::Build (0x0053B550) in the zCRayTurbo constructor (0x0053AAD9) and in
    zCRayTurboAdmin::CreateRayTurboItem, where the constructor is inlined (0x0053AF1D), call our rebuild of
    zCMeshOctreeNode::Build (zBsp.cpp) instead. G2 2.6 only: G1 1.08k has no zCRayTurbo and no mesh octrees
    (none in Union's Gothic_I_Classic names), its rays walk the BSP. Each call site is patched only while it still calls
    0x0053B550.

    Why it is safe: it is the game's algorithm step for step (same box splits from the same floats, same leaf
    limit, same polygon order, the same per-vertex 0.01 root box padding as EnlargeBox; inclusive compares with
    NaN out as in zTBBox3D::IsTrivIn), allocating the nodes with the game's own operator new and
    zCArray::AllocDelta, so the game frees them as before. -GOCTREEVERIFY builds every tree both ways and
    compares them field by field: 0 of 150 trees differed on G2, 0 of 1350/1050 on Gothic2NB (AVX2/SSE2).

    Why it helps: zCRayTurbo builds an octree for every BSP leaf with more than 500 polygons on the first ray
    through it and again after every world load. The game recomputes zCPolygon::GetCenter at every level and
    tests each center against the 8 child boxes one by one; here 6 compares per axis classify four centers at a
    time (SSE2; eight with AVX2 builds), with no allocation per node.  */
#include "../Fixes.h"
#include <intrin.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cstring>
#include <immintrin.h>
#include <vector>

class zCPolygon;

namespace Gdx::Fixes {
namespace {
    // zCMeshOctreeNode (0x48 bytes): children[8], zTBBox3D box (mins +0x20, maxs +0x2C), flags +0x38 (bit 0 root,
    // 1 node, 2 leaf), zCArray<zCPolygon*> polys +0x3C (array, numAlloc, numInArray).
    struct OctreeNode {
        OctreeNode* Children[8];
        float Mins[3], Maxs[3];
        uint8_t Flags, Pad[3];
        zCPolygon** Polys;
        int PolysAlloc, PolysNum;
    };
    static_assert( sizeof( OctreeNode ) == 0x48 );
    struct PolyArray { zCPolygon** Array; int NumAlloc, NumInArray; };

    using GameNew = void* ( __cdecl* )( size_t );
    using GameBuild = void( __thiscall* )( void*, const void*, int );
    using EnlargeBox = void( __thiscall* )( void*, const void* );
    using GetCenter = float* ( __thiscall* )( zCPolygon*, float* );
    using AllocDelta = void( __thiscall* )( void*, int );
    using NodeCtor = void* ( __thiscall* )( void*, int );
    using NodeDelete = void* ( __thiscall* )( void*, int );

    /** Polygon centers as structure of arrays (index = position in the root's list), and the index lists of all
        nodes on the current path: a node writes its children's lists at `top`, above everything its ancestors
        still need, and its children write theirs above those. Nothing is allocated per node. */
    struct OctreeScratch {
        std::vector<float> X, Y, Z;
        std::vector<uint32_t> Lists;
    };

    /** Bit k (= x * 4 + y * 2 + z, the game's child order) set if the center is inside child k's box. The children's
        boxes are made of three values per axis (mins, mins + half, mins + 2 * half - the same floats the game puts
        in them), so 6 compares per axis replace 8 box tests. Inclusive, NaN is out (zTBBox3D::IsTrivIn). */
    uint32_t ChildMask( uint32_t lo, uint32_t hi ) {   // lo/hi: 3 bits each, bit a = inside the lower/upper half on axis a
        uint32_t mask = 0;
        for ( uint32_t k = 0; k < 8; ++k ) {
            const uint32_t x = ( k >> 2 ) & 1, y = ( k >> 1 ) & 1, z = k & 1;
            const uint32_t in = ( ( x ? hi : lo ) & 1 ) & ( ( ( y ? hi : lo ) >> 1 ) & 1 ) & ( ( ( z ? hi : lo ) >> 2 ) & 1 );
            mask |= in << k;
        }
        return mask;
    }

    /** AVX2 + OS YMM support (cpuid leaf 7 EBX bit 5, OSXSAVE and XCR0 bits 1-2); checked once at runtime. */
    bool HasAvx2() {
        static const bool has = [] {
            int r[4];
            __cpuid( r, 0 );
            if ( r[0] < 7 ) return false;
            __cpuid( r, 1 );
            if ( !( r[2] & ( 1 << 27 ) ) || !( r[2] & ( 1 << 28 ) ) ) return false;   // OSXSAVE, AVX
            if ( ( _xgetbv( 0 ) & 6 ) != 6 ) return false;
            __cpuidex( r, 7, 0 );
            return ( r[1] & ( 1 << 5 ) ) != 0;
        }();
        return has;
    }

    /** Eight centers at a time; only called when HasAvx2(). Returns how many were done. */
    size_t ClassifyChildrenAvx2( const float* const axis[3], const float split[3][3], const uint32_t* list, size_t count,
                                 const std::array<uint8_t, 64>& table, uint8_t* masks ) {
        size_t i = 0;
        for ( ; i + 8 <= count; i += 8 ) {
            const __m256i idx = _mm256_loadu_si256( reinterpret_cast<const __m256i*>( list + i ) );
            __m256i code = _mm256_setzero_si256();
            for ( int a = 0; a < 3; ++a ) {
                const __m256 c = _mm256_i32gather_ps( axis[a], idx, 4 );
                const __m256 s0 = _mm256_set1_ps( split[a][0] ), s1 = _mm256_set1_ps( split[a][1] ), s2 = _mm256_set1_ps( split[a][2] );
                const __m256 lo = _mm256_and_ps( _mm256_cmp_ps( s0, c, _CMP_LE_OQ ), _mm256_cmp_ps( c, s1, _CMP_LE_OQ ) );
                const __m256 hi = _mm256_and_ps( _mm256_cmp_ps( s1, c, _CMP_LE_OQ ), _mm256_cmp_ps( c, s2, _CMP_LE_OQ ) );
                code = _mm256_or_si256( code, _mm256_and_si256( _mm256_castps_si256( lo ), _mm256_set1_epi32( 1 << a ) ) );
                code = _mm256_or_si256( code, _mm256_and_si256( _mm256_castps_si256( hi ), _mm256_set1_epi32( 8 << a ) ) );
            }
            alignas( 32 ) uint32_t codes[8];
            _mm256_store_si256( reinterpret_cast<__m256i*>( codes ), code );
            for ( int k = 0; k < 8; ++k ) masks[i + k] = table[codes[k]];
        }
        _mm256_zeroupper();
        return i;
    }

    /** Masks for list[0..count) into masks[]: SSE2 four centers at a time (AVX2 eight, when the CPU has it). */
    void ClassifyChildren( const float split[3][3], const uint32_t* list, size_t count, const OctreeScratch& sc, uint8_t* masks ) {
        static const auto table = [] {   // (lo bits | hi bits << 3) -> child mask
            std::array<uint8_t, 64> t{};
            for ( uint32_t v = 0; v < 64; ++v ) t[v] = static_cast<uint8_t>( ChildMask( v & 7, v >> 3 ) );
            return t;
        }();
        const float* axis[3] = { sc.X.data(), sc.Y.data(), sc.Z.data() };
        size_t i = 0;
        if ( HasAvx2() ) i = ClassifyChildrenAvx2( axis, split, list, count, table, masks );
        for ( ; i + 4 <= count; i += 4 ) {
            __m128i code = _mm_setzero_si128();
            for ( int a = 0; a < 3; ++a ) {
                const float* v = axis[a];
                const __m128 c = _mm_setr_ps( v[list[i]], v[list[i + 1]], v[list[i + 2]], v[list[i + 3]] );
                const __m128 s0 = _mm_set1_ps( split[a][0] ), s1 = _mm_set1_ps( split[a][1] ), s2 = _mm_set1_ps( split[a][2] );
                const __m128 lo = _mm_and_ps( _mm_cmple_ps( s0, c ), _mm_cmple_ps( c, s1 ) );
                const __m128 hi = _mm_and_ps( _mm_cmple_ps( s1, c ), _mm_cmple_ps( c, s2 ) );
                code = _mm_or_si128( code, _mm_and_si128( _mm_castps_si128( lo ), _mm_set1_epi32( 1 << a ) ) );
                code = _mm_or_si128( code, _mm_and_si128( _mm_castps_si128( hi ), _mm_set1_epi32( 8 << a ) ) );
            }
            alignas( 16 ) uint32_t codes[4];
            _mm_store_si128( reinterpret_cast<__m128i*>( codes ), code );
            for ( int k = 0; k < 4; ++k ) masks[i + k] = table[codes[k]];
        }
        for ( ; i < count; ++i ) {
            uint32_t lo = 0, hi = 0;
            for ( int a = 0; a < 3; ++a ) {
                const float c = axis[a][list[i]];
                lo |= static_cast<uint32_t>( split[a][0] <= c && c <= split[a][1] ) << a;
                hi |= static_cast<uint32_t>( split[a][1] <= c && c <= split[a][2] ) << a;
            }
            masks[i] = table[lo | hi << 3];
        }
    }

    /** zCMeshOctreeNode::Build (zBsp.cpp) step for step. Lists[begin, begin + count) are the polygons whose center is
        inside this node's box: the parent sorted them out for all 8 children in one pass. */
    void BuildNode( OctreeNode* node, size_t begin, size_t count, size_t top, zCPolygon* const* polys, OctreeScratch& sc, int vertexLimit ) {
        if ( count == 0 ) { node->Flags |= 4; return; }
        if ( static_cast<int>( count ) * 3 > vertexLimit ) {
            node->Flags |= 2;
            float d[3];
            for ( int a = 0; a < 3; ++a ) d[a] = node->Maxs[a] - node->Mins[a];
            const float half = 0.5f * std::max( std::max( d[0], d[1] ), d[2] );   // zTBBox3D::GetMaxExtent
            float split[3][3];
            for ( int a = 0; a < 3; ++a ) {
                split[a][0] = node->Mins[a] + 0 * half;
                split[a][1] = node->Mins[a] + 1 * half;
                split[a][2] = node->Mins[a] + 2 * half;
            }
            for ( int i = 7; i >= 0; --i ) {
                auto* child = static_cast<OctreeNode*>( reinterpret_cast<GameNew>( 0x00565F50 )( sizeof( OctreeNode ) ) );
                memset( child, 0, offsetof( OctreeNode, Flags ) );
                child->Polys = nullptr; child->PolysAlloc = child->PolysNum = 0;
                child->Flags &= 0xF8;
                node->Children[i] = child;
            }
            int c = 0;
            for ( int x = 0; x < 2; ++x ) for ( int y = 0; y < 2; ++y ) for ( int z = 0; z < 2; ++z ) {
                const int k[3] = { x, y, z };
                OctreeNode* child = node->Children[c++];
                for ( int a = 0; a < 3; ++a ) {
                    child->Mins[a] = split[a][k[a]];
                    child->Maxs[a] = split[a][k[a] + 1];
                }
            }

            // One pass for all 8 children: masks, then each child's list in the original order above ours
            std::vector<uint8_t> masks( count );
            ClassifyChildren( split, sc.Lists.data() + begin, count, sc, masks.data() );
            size_t childCount[8] = {}, total = 0;
            for ( size_t i = 0; i < count; ++i )
                for ( uint32_t m = masks[i]; m; m &= m - 1 ) ++childCount[std::countr_zero( m )];
            size_t childBegin[8];
            for ( int k = 0; k < 8; ++k ) { childBegin[k] = top + total; total += childCount[k]; }
            if ( sc.Lists.size() < top + total ) sc.Lists.resize( top + total );
            size_t fill[8];
            for ( int k = 0; k < 8; ++k ) fill[k] = childBegin[k];
            for ( size_t i = 0; i < count; ++i ) {
                const uint32_t index = sc.Lists[begin + i];
                for ( uint32_t m = masks[i]; m; m &= m - 1 ) sc.Lists[fill[std::countr_zero( m )]++] = index;
            }
            masks = {};
            for ( int k = 0; k < 8; ++k ) BuildNode( node->Children[k], childBegin[k], childCount[k], top + total, polys, sc, vertexLimit );
            for ( OctreeNode* child : node->Children ) {   // zTBBox3D::CalcGreaterBBox3D
                for ( int a = 0; a < 3; ++a ) {
                    if ( child->Mins[a] < node->Mins[a] ) node->Mins[a] = child->Mins[a];
                    if ( child->Maxs[a] > node->Maxs[a] ) node->Maxs[a] = child->Maxs[a];
                }
            }
            return;
        }

        node->Flags |= 4;
        const int n = static_cast<int>( count );
        reinterpret_cast<AllocDelta>( 0x0053C260 )( &node->Polys, n - node->PolysAlloc );
        for ( int i = 0; i < n; ++i ) node->Polys[i] = polys[sc.Lists[begin + i]];
        node->PolysNum = n;
        for ( int i = 0; i < n; ++i ) {
            zCPolygon* poly = node->Polys[i];
            const auto* p = reinterpret_cast<const uint8_t*>( poly );
            const int numVert = p[0x30];
            float** verts = *reinterpret_cast<float** const*>( p );   // zCVertex**, position at +0
            for ( int j = numVert - 1; j >= 0; --j ) {   // zTBBox3D::AddPoint
                const float* v = verts[j];
                for ( int a = 0; a < 3; ++a ) {
                    if ( v[a] > node->Maxs[a] ) node->Maxs[a] = v[a];
                    if ( v[a] < node->Mins[a] ) node->Mins[a] = v[a];
                }
            }
            for ( int a = 0; a < 3; ++a ) { node->Mins[a] -= 0.01f; node->Maxs[a] += 0.01f; }   // per polygon, as the game does
        }
    }

    /** zCMeshOctreeNode::EnlargeBox: each of the first three vertices adds the cube corners (max + 0.01, min - 0.01)
        of its largest and smallest coordinate. */
    void EnlargeRootBox( OctreeNode* root, const PolyArray& list ) {
        auto add = [root]( float v ) {
            for ( int a = 0; a < 3; ++a ) {
                if ( v > root->Maxs[a] ) root->Maxs[a] = v;
                if ( v < root->Mins[a] ) root->Mins[a] = v;
            }
        };
        for ( int i = list.NumInArray - 1; i >= 0; --i ) {
            float** verts = *reinterpret_cast<float** const*>( list.Array[i] );
            for ( int j = 2; j >= 0; --j ) {
                const float* v = verts[j];
                float hi = v[0] > v[1] ? v[0] : v[1];   // zMax
                hi = v[2] > hi ? v[2] : hi;
                add( hi + 0.01f );
                float lo = v[0] < v[1] ? v[0] : v[1];   // zMin
                lo = v[2] < lo ? v[2] : lo;
                add( lo - 0.01f );
            }
        }
    }

    void BuildRoot( OctreeNode* root, const PolyArray& list, int vertexLimit ) {
        static OctreeScratch sc;   // main thread: zCRayTurbo builds on the first ray through a BSP leaf
        if ( root->Flags & 1 ) EnlargeRootBox( root, list );
        const size_t n = static_cast<size_t>( std::max( list.NumInArray, 0 ) );
        sc.X.resize( n ); sc.Y.resize( n ); sc.Z.resize( n );
        sc.Lists.resize( std::max<size_t>( sc.Lists.size(), n * 4 ) );
        size_t inside = 0;
        for ( size_t i = 0; i < n; ++i ) {
            float c[3];
            reinterpret_cast<GetCenter>( 0x005BA2F0 )( list.Array[i], c );
            sc.X[i] = c[0]; sc.Y[i] = c[1]; sc.Z[i] = c[2];
            bool in = true;   // the root's own box test (zTBBox3D::IsTrivIn)
            for ( int a = 0; a < 3; ++a ) if ( !( root->Mins[a] <= c[a] && c[a] <= root->Maxs[a] ) ) in = false;
            if ( in ) sc.Lists[inside++] = static_cast<uint32_t>( i );
        }
        BuildNode( root, 0, inside, inside, list.Array, sc, vertexLimit );
        if ( sc.Lists.size() > ( 1u << 20 ) ) { sc.Lists = {}; sc.X = {}; sc.Y = {}; sc.Z = {}; }   // keep the scratch small between builds
    }

    /** -GOCTREEVERIFY: compares a tree built here with the game's own, field by field. */
    bool SameTree( const OctreeNode* a, const OctreeNode* b, int depth = 0 ) {
        for ( int i = 0; i < 8; ++i ) {   // children first: report the deepest difference
            if ( !a->Children[i] != !b->Children[i] ) return false;
            if ( a->Children[i] && !SameTree( a->Children[i], b->Children[i], depth + 1 ) ) return false;
        }
        if ( ( a->Flags & 7 ) != ( b->Flags & 7 ) || memcmp( a->Mins, b->Mins, sizeof( float ) * 6 ) != 0
            || a->PolysNum != b->PolysNum || a->PolysAlloc != b->PolysAlloc
            || ( a->PolysNum > 0 && memcmp( a->Polys, b->Polys, sizeof( zCPolygon* ) * a->PolysNum ) != 0 ) ) {
            static int s_logged = 0;
            if ( ++s_logged <= 10 )
                Wrn( "OctreeVerify: depth {} flags {}/{} polys {}/{} alloc {}/{} min {} {} {}/{} {} {} max {} {} {}/{} {} {}",
                    depth, a->Flags & 7, b->Flags & 7, a->PolysNum, b->PolysNum, a->PolysAlloc, b->PolysAlloc,
                    a->Mins[0], a->Mins[1], a->Mins[2], b->Mins[0], b->Mins[1], b->Mins[2],
                    a->Maxs[0], a->Maxs[1], a->Maxs[2], b->Maxs[0], b->Maxs[1], b->Maxs[2] );
            return false;
        }
        return true;
    }
}

/** zCRayTurbo builds an octree over every BSP leaf with more than zRayTurboPolyTreshold (500) polygons, on the
    first ray through it, and again after every world load (~550 ms per Gothic2NB world change). Same tree as
    zCMeshOctreeNode::Build, but each polygon's center is computed once instead of at every level. */
void __fastcall hooked_MeshOctreeBuild( void* node, void* edx, const void* polyList, int vertexLimit ) {
    auto* root = static_cast<OctreeNode*>( node );
    const auto& list = *static_cast<const PolyArray*>( polyList );
    static const bool verify = CommandLineHas( "-GOCTREEVERIFY" );
    if ( !verify ) {
        BuildRoot( root, list, vertexLimit );
        return;
    }
    static int s_trees = 0, s_mismatches = 0;
    void* game = reinterpret_cast<NodeCtor>( 0x0053B190 )( reinterpret_cast<GameNew>( 0x00565F50 )( sizeof( OctreeNode ) ), TRUE );
    reinterpret_cast<GameBuild>( 0x0053B550 )( game, polyList, vertexLimit );
    BuildRoot( root, list, vertexLimit );
    ++s_trees;
    if ( !SameTree( root, static_cast<const OctreeNode*>( game ) ) && ++s_mismatches <= 5 )
        Wrn( "OctreeVerify: tree {} ({} polygons) differs from the game's", s_trees, list.NumInArray );
    reinterpret_cast<NodeDelete>( 0x0053B260 )( game, 1 );
    if ( s_trees % 50 == 0 ) Inf( "OctreeVerify: {} trees compared, {} differ", s_trees, s_mismatches );
}

namespace {
    // CALL zCMeshOctreeNode::Build (0x0053B550)
    constexpr Code kCallSites_G2[] = {
        { 0x0053AAD9, "\xE8\x72\x0A\x00\x00"sv },
        { 0x0053AF1D, "\xE8\x2E\x06\x00\x00"sv },
    };

    FixResult Install( Game ) {
        if ( FixResult check = CheckCode( kCallSites_G2 ); !check.Applied ) return check;
        for ( const Code& site : kCallSites_G2 ) WriteCall( site.Address, reinterpret_cast<const void*>( &hooked_MeshOctreeBuild ) );
        return FixResult::Ok();
    }
}

extern const FixDef OctreeBuild = {
    "OctreeBuild", "Ray-cast octrees: centers computed once, children sorted in one SIMD pass",
    true, GameG2_26, &Install, nullptr };
}
