/*  RayPolyIntersectionSSE: zCPolygon's two ray/polygon tests run on SSE2 instead of the x87 stack.

    What: zCPolygon::CheckRayPolyIntersection and CheckRayPolyIntersection2Sided (G2 2.6 0x005B9B20/0x005B9EB0,
    G1 1.08k 0x00598060/0x005983F0) are detoured to ports of the same algorithm. Both plane dot products are
    computed in one SSE2 reduction and the two early-outs are folded into one branch; the point-in-polygon tests
    are the engine's (barycentric for triangles, even-odd crossing otherwise).

    Why it is safe: same algorithm and the same sign-bit comparisons as the original (zIsNegative and friends
    treat -0.0 as negative), so hit/miss decisions match. Only the summation order differs from x87's 80-bit
    intermediates, so a ray that grazes an edge to within ~1e-7 can decide differently; over 260k calls in a
    sparse and a dense scene no decision differed. Hooked only while both prologues are the original ones, so a
    SystemPack/Union detour or another build keeps the engine's code. Not on the Spacer (GDX_Fixes doesn't
    recognise its exe).

    Why it helps: these sit at the leaf of every zCBspBase::CheckRayAgainstPolys* loop (NPC movement, AI line of
    sight, camera and projectile collision). About 96% of calls never get past the plane test, and the backface
    test alone rejects half of them in an order the branch predictor can't learn. New Balance, 60 frames:
    47 ms -> 18.75 ms.  */
#include "../Fixes.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <emmintrin.h>

namespace Gdx::Fixes {
    namespace {
        // Prologues: SUB ESP,20h / FLD [ECX+10h] / ... and SUB ESP,0Ch / PUSH EBX / PUSH ESI / ...
        constexpr Code kFunctions_G2[] = {
            { 0x005B9B20, "\x83\xEC\x20\xD9\x41\x10\x53\x8B\x5C\x24\x28"sv },
            { 0x005B9EB0, "\x83\xEC\x0C\x53\x56\x8B\xF1\x8B\x4C\x24\x18"sv },
        };
        constexpr Code kFunctions_G1[] = {
            { 0x00598060, "\x83\xEC\x20\xD9\x41\x10\x53\x8B\x5C\x24\x28"sv },
            { 0x005983F0, "\x83\xEC\x0C\x53\x56\x8B\xF1\x8B\x4C\x24\x18"sv },
        };

        struct Float3 { float x, y, z; };
        struct Vertex { Float3 Position; };
        struct Plane { float Distance; Float3 Normal; };

        // zCPolygon, the same in G1 1.08k and G2 2.6
        struct Polygon {
            Vertex** Vertices() const { return *reinterpret_cast<Vertex** const*>( this ); }
            const Plane& PolyPlane() const { return *reinterpret_cast<const Plane*>( reinterpret_cast<const char*>( this ) + 0x08 ); }
            int NumVertices() const { return *( reinterpret_cast<const unsigned char*>( this ) + 0x30 ); }
        };

        using RayPolyFn = int( __fastcall* )( Polygon*, const Float3&, const Float3&, Float3&, float& );
        RayPolyFn g_oneSided, g_twoSided;

        /** ZenGin's sign-bit tests (zTools.h): -0.0f counts as negative. */
        bool zIsNegative( float f ) {
            return std::bit_cast<unsigned int>( f ) >= 0x80000000u;
        }

        bool zIsInRange01( float f ) {
            const unsigned int bits = std::bit_cast<unsigned int>( f );
            return bits < 0x80000000u && bits <= 0x3F800000u;
        }

        /** [x,y,z,0] without reading past the float3 (caller stack temporaries). */
        __m128 LoadFloat3( const float* v ) {
            return _mm_movelh_ps( _mm_castpd_ps( _mm_load_sd( reinterpret_cast<const double*>( v ) ) ), _mm_load_ss( v + 2 ) );
        }

        /** dot(normal, ray) in lane 0, dot(normal, rayOrigin) in lane 2; plane keeps distance in lane 0. */
        void PlaneDots( const Polygon* poly, const Float3& rayOrigin, const Float3& ray,
            __m128& plane, __m128& ray4, __m128& org4, __m128& dots ) {
            plane = _mm_loadu_ps( &poly->PolyPlane().Distance );

            const __m128 rot = _mm_shuffle_ps( plane, plane, _MM_SHUFFLE( 0, 3, 2, 1 ) ); // [nx,ny,nz,distance]
            const __m128 n4 = _mm_and_ps( rot, _mm_castsi128_ps( _mm_set_epi32( 0, -1, -1, -1 ) ) );

            ray4 = LoadFloat3( &ray.x );
            org4 = LoadFloat3( &rayOrigin.x );

            const __m128 ma = _mm_mul_ps( n4, ray4 );
            const __m128 mb = _mm_mul_ps( n4, org4 );
            dots = _mm_add_ps( _mm_shuffle_ps( ma, mb, _MM_SHUFFLE( 1, 0, 1, 0 ) ),
                               _mm_shuffle_ps( ma, mb, _MM_SHUFFLE( 3, 2, 3, 2 ) ) );
            dots = _mm_add_ps( dots, _mm_shuffle_ps( dots, dots, _MM_SHUFFLE( 2, 3, 0, 1 ) ) );
        }

        /** inters = rayOrigin + alpha * ray, written as 8+4 bytes. */
        void StoreIntersection( Float3& inters, __m128 org4, __m128 ray4, __m128 alpha ) {
            const __m128 iv = _mm_add_ps( org4, _mm_mul_ps( _mm_shuffle_ps( alpha, alpha, 0 ), ray4 ) );
            _mm_store_sd( reinterpret_cast<double*>( &inters.x ), _mm_castps_pd( iv ) );
            _mm_store_ss( &inters.z, _mm_shuffle_ps( iv, iv, _MM_SHUFFLE( 2, 2, 2, 2 ) ) );
        }

        /** Drops the axis the normal is largest in (zAbsApprox/zIsSmallerPositive as plain float math). */
        void SelectProjectionAxes( const Float3& normal, int& vx, int& vy ) {
            const float ax = std::fabs( normal.x );
            const float ay = std::fabs( normal.y );
            const float az = std::fabs( normal.z );

            int vz = (ax < ay) ? 1 : 0;
            if ( ((vz == 1) ? ay : ax) < az ) vz = 2;

            vx = vz + 1; if ( vx > 2 ) vx = 0;
            vy = vx + 1; if ( vy > 2 ) vy = 0;
        }

        /** Barycentric point-in-triangle on the projected axes. */
        int TriangleContains( const Polygon* poly, const Float3& inters, int vx, int vy, bool div0Safe ) {
            Vertex** vertex = poly->Vertices();
            const float* v0 = &vertex[0]->Position.x;
            const float* v1 = &vertex[1]->Position.x;
            const float* v2 = &vertex[2]->Position.x;

            const float a_c0 = v0[vx] - v2[vx];
            const float a_c1 = v0[vy] - v2[vy];
            const float b_c0 = v1[vx] - v2[vx];
            const float b_c1 = v1[vy] - v2[vy];
            const float p_c0 = (&inters.x)[vx] - v2[vx];
            const float p_c1 = (&inters.x)[vy] - v2[vy];

            const float denom = a_c0 * b_c1 - a_c1 * b_c0;
            if ( div0Safe && denom == 0 ) return FALSE;

            const float denomInv = 1.0f / denom;
            const float u = (p_c0 * b_c1 - p_c1 * b_c0) * denomInv;
            const float v = (a_c0 * p_c1 - a_c1 * p_c0) * denomInv;

            return (u + v < 1) && (u < 1) && (v < 1) && !zIsNegative( u ) && !zIsNegative( v ) ? TRUE : FALSE;
        }

        /** Triangles get the special case, everything else the even-odd crossing test. */
        int PointInPoly( const Polygon* poly, const Float3& inters, int vx, int vy ) {
            const int numVert = poly->NumVertices();
            if ( numVert == 3 ) {
                return TriangleContains( poly, inters, vx, vy, /*div0Safe=*/true );
            }

            Vertex** vertex = poly->Vertices();
            bool inside = false;
            for ( int i = 0, j = numVert - 1; i < numVert; j = i++ ) {
                const float* u = &vertex[i]->Position.x;
                const float* v = &vertex[j]->Position.x;
                if ( (u[vy] <= (&inters.x)[vy] && (&inters.x)[vy] < v[vy] && (v[vy] - u[vy]) * ((&inters.x)[vx] - u[vx]) < (v[vx] - u[vx]) * ((&inters.x)[vy] - u[vy]))
                    || (v[vy] <= (&inters.x)[vy] && (&inters.x)[vy] < u[vy] && (v[vy] - u[vy]) * ((&inters.x)[vx] - u[vx]) > (v[vx] - u[vx]) * ((&inters.x)[vy] - u[vy])) ) {
                    inside = !inside;
                }
            }
            return inside ? TRUE : FALSE;
        }

        int __fastcall CheckRayPolyIntersection( Polygon* thisptr, const Float3& rayOrigin,
            const Float3& ray, Float3& inters, float& alpha ) {
            // 1) Ray/plane intersection with backface culling
            __m128 plane, ray4, org4, dots;
            PlaneDots( thisptr, rayOrigin, ray, plane, ray4, org4, dots );

            const __m128 dnV = dots;                                                          // dot( normal, ray )
            const __m128 alV = _mm_sub_ss( plane, _mm_shuffle_ps( dots, dots, _MM_SHUFFLE( 2, 2, 2, 2 ) ) );
            _mm_store_ss( &alpha, alV ); // ZenGin writes the unscaled value here too, before bailing

            // Reject unless dn and alpha are both negative and alpha >= dn; cmpnlt keeps a NaN alpha (as ZenGin).
            const __m128 accept = _mm_and_ps( _mm_and_ps( dnV, alV ), _mm_cmpnlt_ss( alV, dnV ) );
            if ( (_mm_movemask_ps( accept ) & 1) == 0 ) return FALSE;

            // dn and alpha are both negative, so the ratio lands in 0..1
            const __m128 a = _mm_mul_ss( alV, _mm_div_ss( _mm_set_ss( 1.0f ), dnV ) );
            _mm_store_ss( &alpha, a );
            StoreIntersection( inters, org4, ray4, a );

            // 2) Project onto the plane the normal points away from the least, then 3) point-in-poly
            int vx, vy;
            SelectProjectionAxes( thisptr->PolyPlane().Normal, vx, vy );
            return PointInPoly( thisptr, inters, vx, vy );
        }

        int __fastcall CheckRayPolyIntersection2Sided( Polygon* thisptr, const Float3& rayOrigin,
            const Float3& ray, Float3& inters, float& alpha ) {
            // 1) Ray/plane intersection, no backface culling (used for bbox checks and diagonals)
            __m128 plane, ray4, org4, dots;
            PlaneDots( thisptr, rayOrigin, ray, plane, ray4, org4, dots );

            const __m128 dnV = dots;
            if ( _mm_comieq_ss( dnV, _mm_setzero_ps() ) ) return FALSE; // parallel?

            const __m128 a = _mm_div_ss( _mm_sub_ss( plane, _mm_shuffle_ps( dots, dots, _MM_SHUFFLE( 2, 2, 2, 2 ) ) ), dnV );
            _mm_store_ss( &alpha, a );
            if ( !zIsInRange01( alpha ) ) return FALSE;

            StoreIntersection( inters, org4, ray4, a );

            int vx, vy;
            SelectProjectionAxes( thisptr->PolyPlane().Normal, vx, vy );
            if ( thisptr->NumVertices() == 3 ) {
                return TriangleContains( thisptr, inters, vx, vy, /*div0Safe=*/false );
            }

            // ZenGin uses a different (and cheaper) crossing test in the 2-sided n-gon case
            Vertex** vertex = thisptr->Vertices();
            const int numVert = thisptr->NumVertices();
            bool inside = false;
            for ( int i = 0, j = numVert - 1; i < numVert; j = i++ ) {
                const float* u = &vertex[i]->Position.x;
                const float* v = &vertex[j]->Position.x;

                if ( (u[vy] >= (&inters.x)[vy]) != (v[vy] >= (&inters.x)[vy]) ) {
                    bool right = u[vx] >= (&inters.x)[vx];
                    if ( right != (v[vx] >= (&inters.x)[vx]) ) {
                        float t = (u[vy] - (&inters.x)[vy]) / (u[vy] - v[vy]);
                        if ( u[vx] + (v[vx] - u[vx]) * t >= (&inters.x)[vx] ) inside = !inside;
                    } else if ( right ) {
                        inside = !inside;
                    }
                }
            }
            return inside ? TRUE : FALSE;
        }

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            g_oneSided = reinterpret_cast<RayPolyFn>( f[0].Address );
            g_twoSided = reinterpret_cast<RayPolyFn>( f[1].Address );
            HookTransaction tx( "RayPolyIntersectionSSE" );
            tx.Attach( reinterpret_cast<void**>( &g_oneSided ), reinterpret_cast<void*>( &CheckRayPolyIntersection ), f[0].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_twoSided ), reinterpret_cast<void*>( &CheckRayPolyIntersection2Sided ), f[1].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef RayPolyIntersectionSSE = {
        "RayPolyIntersectionSSE", "Collision: ray/polygon tests on SSE2 instead of x87 (same decisions)",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
