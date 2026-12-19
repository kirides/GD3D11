/*  FloorCeilSSE: the exe's CRT floor() and ceil() run on SSE instead of switching the x87 rounding mode per call.

    What: _floor and _ceil of the statically linked MSVC 6 CRT (G2 2.6 0x007D3FCC/0x007D361C, G1 1.08k
    0x0077A594/0x00779C7C) are detoured. The CRT saves the x87 control word, sets round-down (or up) through
    __ctrlfp, runs FRNDINT, checks for an inexact result and restores the control word: two FLDCW per call, each
    of which drains the FPU pipeline. Ours rounds in an SSE2 register with the 2^52 trick and a correction step,
    which gives the same result in any MXCSR rounding mode (no faster with SSE4.1 ROUNDSD).

    Accuracy: exact. floor/ceil of a double is a double, so there is nothing to approximate and no fast variant.
    Same results bit for bit, including -0.0, +-inf and integral values above 2^52; NaN and +-inf
    pass through (the CRT returns them too, through its _matherr path). -GFLOORVERIFY runs both on every call, counts
    mismatches and times a million calls of each at start.

    Why it is safe: pure functions of their argument; nothing else reads the x87 control word they touched
    (they restore it). Hooked only while both prologues are the original ones.

    Why it helps: zCParticleFX::GetNumParticlesThisFrame and GetShapeScaleThisFrame call floor() per emitter and
    frame, zCVobLight::DoAnimation, zCModel::AdvanceAnis and the mover keyframes too. In the Khorinis market
    (-GDXPROFILE) _floor, __ctrlfp and __frnd were ~10% of the samples inside Gothic2.exe. A call costs ~137 ns in
    the CRT and ~5 ns here (-GFLOORVERIFY, G1 and G2); ~80k calls per second there, so ~10 ms per second saved.  */
#include "../Fixes.h"

#include <atomic>
#include <bit>
#include <vector>
#include <cmath>
#include <emmintrin.h>

namespace Gdx::Fixes {
    namespace {
        // PUSH EBP / MOV EBP,ESP / PUSH ECX / PUSH ECX / PUSH EBX / PUSH ESI / MOV ESI,0FFFFh
        constexpr Code kFunctions_G2[] = {
            { 0x007D3FCC, "\x55\x8B\xEC\x51\x51\x53\x56\xBE\xFF\xFF\x00\x00"sv },
            { 0x007D361C, "\x55\x8B\xEC\x51\x51\x53\x56\xBE\xFF\xFF\x00\x00"sv },
        };
        constexpr Code kFunctions_G1[] = {
            { 0x0077A594, "\x55\x8B\xEC\x51\x51\x53\x56\xBE\xFF\xFF\x00\x00"sv },
            { 0x00779C7C, "\x55\x8B\xEC\x51\x51\x53\x56\xBE\xFF\xFF\x00\x00"sv },
        };

        using RoundFn = double( __cdecl* )( double );
        RoundFn g_floor, g_ceil;
        bool g_verify;
        std::atomic<uint32_t> g_calls, g_mismatches;

        double FloorSse2( double x ) {
            const __m128d v = _mm_set_sd( x );
            const __m128d sign = _mm_set_sd( -0.0 );
            const __m128d a = _mm_andnot_pd( sign, v );
            if ( !_mm_comilt_sd( a, _mm_set_sd( 4503599627370496.0 ) ) ) return x;   // >= 2^52, inf, NaN: integral or NaN
            const __m128d big = _mm_set_sd( 4503599627370496.0 );
            __m128d r = _mm_sub_sd( _mm_add_sd( a, big ), big );                       // |x| rounded in the MXCSR mode
            r = _mm_or_pd( r, _mm_and_pd( v, sign ) );                                 // sign back: -0.0 stays -0.0
            const __m128d over = _mm_cmpgt_sd( r, v );
            r = _mm_sub_sd( r, _mm_and_pd( over, _mm_set_sd( 1.0 ) ) );
            return _mm_cvtsd_f64( r );
        }

        double __cdecl FloorSse( double x ) { return FloorSse2( x ); }
        double __cdecl CeilSse( double x ) { return -FloorSse2( -x ); }

        bool Same( double a, double b ) {
            return std::bit_cast<uint64_t>( a ) == std::bit_cast<uint64_t>( b ) || ( std::isnan( a ) && std::isnan( b ) );
        }

        void SelfTest();

        void Check( double x, double ours, double theirs, const char* name ) {
            const uint32_t n = ++g_calls;
            if ( n == 1 ) SelfTest();   // not at install: the exe's CRT isn't initialised yet
            if ( !Same( ours, theirs ) && ++g_mismatches <= 20 )
                Wrn( "FloorCeilSSE verify: {}({:a}) = {:a}, CRT {:a}", name, x, ours, theirs );
            if ( ( n & 0xFFFFF ) == 0 ) Inf( "FloorCeilSSE verify: {} calls, {} mismatches", n, g_mismatches.load() );
        }

        double __cdecl FloorVerify( double x ) {
            const double ours = FloorSse( x );
            Check( x, ours, g_floor( x ), "floor" );
            return ours;
        }

        double __cdecl CeilVerify( double x ) {
            const double ours = CeilSse( x );
            Check( x, ours, g_ceil( x ), "ceil" );
            return ours;
        }

        /** Edge cases plus a timing of a million mixed values through both. */
        void SelfTest() {
            const double edge[] = { 0.0, -0.0, 0.5, -0.5, 1.0, -1.0, 1.5, -1.5, 2.5, -2.5, 0.49999999999999994, -0.49999999999999994,
                4503599627370495.5, -4503599627370495.5, 4503599627370496.0, 9007199254740993.0, -9007199254740993.0, 1e300, -1e300,
                5e-324, -5e-324, 123456.789, -123456.789, 2147483648.5, -2147483649.5 };
            int bad = 0;
            for ( double x : { INFINITY, -INFINITY, NAN } )   // the CRT's error path for these raises; they pass through
                bad += !Same( FloorSse( x ), x ) + !Same( CeilSse( x ), x );
            for ( double x : edge ) {
                bad += !Same( FloorSse( x ), g_floor( x ) ) + !Same( CeilSse( x ), g_ceil( x ) );
            }
            std::vector<double> values( 1 << 20 );
            uint32_t s = 12345;
            for ( double& v : values ) { s = s * 1664525u + 1013904223u; v = ( static_cast<int32_t>( s ) / 65536.0 ) * ( ( s & 7 ) ? 1.0 : 1e-3 ); }
            LARGE_INTEGER f, t0, t1, t2;
            QueryPerformanceFrequency( &f );
            double sinkA = 0, sinkB = 0;
            QueryPerformanceCounter( &t0 );
            for ( double v : values ) sinkA += g_floor( v );
            QueryPerformanceCounter( &t1 );
            for ( double v : values ) sinkB += FloorSse( v );
            QueryPerformanceCounter( &t2 );
            const double ns = 1e9 / f.QuadPart / values.size();
            Inf( "FloorCeilSSE verify: {} edge-case mismatches; {} M floor calls: CRT {:.1f} ns, ours {:.1f} ns, sums {}",
                bad, values.size() >> 20, ( t1.QuadPart - t0.QuadPart ) * ns, ( t2.QuadPart - t1.QuadPart ) * ns,
                sinkA == sinkB ? "equal" : "DIFFER" );
        }

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            if ( FixResult check = CheckCode( f ); !check.Applied ) return check;
            g_verify = CommandLineHas( "-GFLOORVERIFY" );
            HookTransaction tx( "FloorCeilSSE" );
            g_floor = reinterpret_cast<RoundFn>( f[0].Address );
            g_ceil = reinterpret_cast<RoundFn>( f[1].Address );
            tx.Attach( reinterpret_cast<void**>( &g_floor ), reinterpret_cast<void*>( g_verify ? &FloorVerify : &FloorSse ), f[0].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_ceil ), reinterpret_cast<void*>( g_verify ? &CeilVerify : &CeilSse ), f[1].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef FloorCeilSSE = {
        "FloorCeilSSE", "floor()/ceil() on SSE instead of two x87 rounding-mode switches per call (exact)",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
