/*  UnpackQuatSSE: decoding an animation sample's packed rotation on SSE2 instead of x87.

    What: zTMdl_AniSample::UnpackQuat (G2 2.6 0x00585070, G1 1.08k 0x0056A7C0, the same code) is detoured. A
    sample stores x, y, z as 16-bit values, (v - 0x7FFF) * scale with scale a global the engine computes at start;
    w is rebuilt as sqrt(1 - x^2-y^2-z^2), or, if that sum is above 1, x, y, z are normalised and w = 0.

    Levels (GDX_Fixes.ini UnpackQuatSSE=1|2):
    1  The same operations in the same order in single precision (SQRTSS, DIVSS): what x87 computes in the 24-bit
       precision mode Direct3D 7 sets, which the game runs in (GD3D11 too), so bit for bit the same there. In
       53/64-bit mode x87 rounds later; w = sqrt(1 - sum) then differs by up to ~1.5e-5 for w near 0.
    2  Single precision with RSQRTSS and one Newton-Raphson step for both square roots: up to ~2e-7 absolute
       error (3 ulp), rotations off by < 0.00002 deg, far below what a keyframe can show. The branch (w = 0 or not)
       is decided on the same float sum.
    -GUNPACKQUATVERIFY runs the engine's code next to the chosen level on every call and logs the bit-exact
    share, the largest absolute error, NaN/Inf counts and branch mismatches, plus a timing of all three.
    Measured (G2, Khorinis market, 3 M calls each): level 1 100% bit-exact; level 2 56% bit-exact, max error
    1.8e-7, 0 branch mismatches, 0 new NaN/Inf.

    Why it is safe: a pure function of the sample and a read of the scale global. Hooked only while the
    prologue is the original one.

    Why it is off by default: the gain is too small to matter. Every animated model decodes one rotation per bone
    and blended key (~140k per second in the market), but the engine's x87 code already takes only ~7.1 ns; level
    1 takes ~5.7 ns and level 2 ~4.6 ns, i.e. ~0.2-0.35 ms per second of game time. The 2% of Gothic2.exe's time
    the profile shows there is mostly waiting for the animation data, which no instruction set changes.  */
#include "../Fixes.h"

#include <atomic>
#include <bit>
#include <cmath>
#include <emmintrin.h>
#include <vector>

namespace Gdx::Fixes {
    namespace {
        // PUSH ECX / MOVZX EAX,word [ECX] / SUB EAX,7FFFh / MOV [ESP],EAX / FILD dword [ESP]
        constexpr Code kFunctions_G2[] = {
            { 0x00585070, "\x51\x0F\xB7\x01\x2D\xFF\x7F\x00\x00\x89\x44\x24\x00\xDB\x44\x24\x00"sv },
        };
        constexpr Code kFunctions_G1[] = {
            { 0x0056A7C0, "\x51\x0F\xB7\x01\x2D\xFF\x7F\x00\x00\x89\x44\x24\x00\xDB\x44\x24\x00"sv },
        };
        constexpr uintptr_t kScale_G2 = 0x008D8BD0, kScale_G1 = 0x00873D70;   // FMUL dword [scale] in the function

        struct Quat { float x, y, z, w; };
        using UnpackFn = void( __fastcall* )( const uint16_t*, Quat& );
        UnpackFn g_original;
        const float* g_scale;

        /** The engine's operations in its order, each rounded to float: what x87 does in 24-bit precision mode. */
        void __fastcall UnpackPrecise( const uint16_t* s, Quat& q ) {
            const float scale = *g_scale;
            const float x = static_cast<float>( s[0] - 0x7FFF ) * scale;
            const float y = static_cast<float>( s[1] - 0x7FFF ) * scale;
            const float z = static_cast<float>( s[2] - 0x7FFF ) * scale;
            const float sum = ( x * x + y * y ) + z * z;
            if ( !( sum > 1.0f ) ) {   // NaN takes this branch too, as FCOM's unordered result does
                q = { x, y, z, std::sqrt( 1.0f - sum ) };
                return;
            }
            const float inv = 1.0f / std::sqrt( sum );
            q = { inv * x, inv * y, inv * z, 0.0f };
        }

        /** 1/sqrt(v) from RSQRTSS plus one Newton-Raphson step. */
        float RsqrtNr( float v ) {
            const __m128 a = _mm_set_ss( v );
            const __m128 r = _mm_rsqrt_ss( a );
            const __m128 nr = _mm_mul_ss( _mm_mul_ss( _mm_set_ss( 0.5f ), r ),
                _mm_sub_ss( _mm_set_ss( 3.0f ), _mm_mul_ss( _mm_mul_ss( a, r ), r ) ) );
            return _mm_cvtss_f32( nr );
        }

        void __fastcall UnpackFast( const uint16_t* s, Quat& q ) {
            const __m128 scale = _mm_set1_ps( *g_scale );
            const __m128i packed = _mm_cvtsi32_si128( *reinterpret_cast<const int*>( s ) );
            const __m128i words = _mm_insert_epi16( _mm_unpacklo_epi16( packed, _mm_setzero_si128() ), s[2], 4 );
            const __m128 v = _mm_mul_ps( _mm_cvtepi32_ps( _mm_sub_epi32( words, _mm_set1_epi32( 0x7FFF ) ) ), scale );
            const __m128 sq = _mm_mul_ps( v, v );
            const float sum = _mm_cvtss_f32( _mm_add_ss( _mm_add_ss( sq, _mm_shuffle_ps( sq, sq, 1 ) ), _mm_movehl_ps( sq, sq ) ) );
            alignas( 16 ) float out[4];
            if ( !( sum > 1.0f ) ) {
                _mm_store_ps( out, v );
                const float rest = 1.0f - sum;
                out[3] = rest > 0.0f ? rest * RsqrtNr( rest ) : std::sqrt( rest );   // 0 stays 0, NaN stays NaN
            } else {
                _mm_store_ps( out, _mm_mul_ps( v, _mm_set1_ps( RsqrtNr( sum ) ) ) );
                out[3] = 0.0f;
            }
            q = { out[0], out[1], out[2], out[3] };
        }

        UnpackFn g_chosen;
        std::atomic<uint32_t> g_calls;
        uint32_t g_exact, g_branch, g_nonFinite;
        float g_maxAbs;

        void SelfTiming() {
            std::vector<uint16_t> samples( 3 << 18 );
            uint32_t r = 777;
            for ( size_t i = 0; i < samples.size(); i += 3 ) {   // mostly unit quaternions, as the animations hold
                for ( int k = 0; k < 3; ++k ) { r = r * 1664525u + 1013904223u; samples[i + k] = static_cast<uint16_t>( 0x7FFF + ( static_cast<int32_t>( r ) >> 17 ) ); }
            }
            LARGE_INTEGER f, t[4];
            QueryPerformanceFrequency( &f );
            Quat q{}; float sink = 0;
            const UnpackFn fns[3] = { g_original, &UnpackPrecise, &UnpackFast };
            for ( int k = 0; k < 3; ++k ) {
                QueryPerformanceCounter( &t[k] );
                for ( size_t i = 0; i < samples.size(); i += 3 ) { fns[k]( &samples[i], q ); sink += q.w; }
            }
            QueryPerformanceCounter( &t[3] );
            const double ns = 1e9 / f.QuadPart / ( samples.size() / 3 );
            Inf( "UnpackQuatSSE verify: {} K decodes: engine {:.1f} ns, level 1 {:.1f} ns, level 2 {:.1f} ns{}", samples.size() / 3 / 1024,
                ( t[1].QuadPart - t[0].QuadPart ) * ns, ( t[2].QuadPart - t[1].QuadPart ) * ns, ( t[3].QuadPart - t[2].QuadPart ) * ns,
                sink == 0.123f ? " " : "" );
        }

        void __fastcall UnpackVerify( const uint16_t* s, Quat& q ) {
            Quat theirs{};
            g_original( s, theirs );
            g_chosen( s, q );
            const uint32_t n = ++g_calls;
            if ( n == 1 ) {
                unsigned short cw;
                __asm { fnstcw cw }
                Inf( "UnpackQuatSSE verify: x87 precision control {} ({})", ( cw >> 8 ) & 3,
                    ( ( cw >> 8 ) & 3 ) == 0 ? "24-bit" : ( ( cw >> 8 ) & 3 ) == 2 ? "53-bit" : "64-bit" );
                SelfTiming();
            }
            const float* a = &q.x;
            const float* b = &theirs.x;
            bool exact = true;
            for ( int k = 0; k < 4; ++k ) {
                exact &= std::bit_cast<uint32_t>( a[k] ) == std::bit_cast<uint32_t>( b[k] );
                if ( std::isfinite( b[k] ) && !std::isfinite( a[k] ) ) ++g_nonFinite;
                if ( std::isfinite( a[k] ) && std::isfinite( b[k] ) ) g_maxAbs = std::max( g_maxAbs, std::fabs( a[k] - b[k] ) );
            }
            g_exact += exact;
            g_branch += ( q.w == 0.0f ) != ( theirs.w == 0.0f );
            if ( ( n & 0x3FFFF ) == 0 )
                Inf( "UnpackQuatSSE verify: {} calls, {:.4f}% bit-exact, max abs error {:.3g}, {} branch mismatches, {} new NaN/Inf",
                    n, 100.0 * g_exact / n, g_maxAbs, g_branch, g_nonFinite );
        }

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            if ( FixResult check = CheckCode( f ); !check.Applied ) return check;
            g_scale = reinterpret_cast<const float*>( game == GameG2_26 ? kScale_G2 : kScale_G1 );
            g_chosen = FixLevel() == 2 ? &UnpackFast : &UnpackPrecise;
            const bool verify = CommandLineHas( "-GUNPACKQUATVERIFY" );
            g_original = reinterpret_cast<UnpackFn>( f[0].Address );
            HookTransaction tx( "UnpackQuatSSE" );
            tx.Attach( reinterpret_cast<void**>( &g_original ), reinterpret_cast<void*>( verify ? &UnpackVerify : g_chosen ), f[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef UnpackQuatSSE = {
        "UnpackQuatSSE", "Animation: decode packed bone rotations on SSE2 instead of x87 (2/fast: rsqrt, few-ulp error)",
        false, GameG2_26 | GameG1_108k, &Install, nullptr, true };
}
