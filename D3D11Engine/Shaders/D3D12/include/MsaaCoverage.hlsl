// Alpha test of the depth prepass. The MSAA set (GD_MSAA = samples) writes a coverage mask from the alpha sharpened to
// one pixel instead of clipping; its lit passes then test depth EQUAL per sample and need no alpha test of their own.
#ifndef D3D12_MSAACOVERAGE_HLSL
#define D3D12_MSAACOVERAGE_HLSL
#include "HeapCheck.hlsl"   // GD_INVARIANT

#ifdef GD_MSAA
uint AlphaCoverage( float a )   // a: signed, 0 at the cutoff
{
    const float c = saturate( a / max( fwidth( a ), 1e-4 ) + 0.5 );
    return ( 1u << (uint)round( c * GD_MSAA ) ) - 1u;
}
#define MSAA_COVERAGE_OUT , out uint msaaCoverage : SV_Coverage
#define ALPHA_TEST( a ) { msaaCoverage = AlphaCoverage( a ); if ( msaaCoverage == 0u ) discard; }
#define MSAA_PRECISE GD_INVARIANT precise   // positions the EQUAL test compares
#else
#define MSAA_COVERAGE_OUT
#define ALPHA_TEST( a ) clip( a )
#define MSAA_PRECISE
#endif

#endif // D3D12_MSAACOVERAGE_HLSL
