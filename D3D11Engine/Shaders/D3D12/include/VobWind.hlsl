#ifndef D3D12_VOBWIND_HLSL
#define D3D12_VOBWIND_HLSL
// Wind sway of instanced VOBs (flags/foliage), shared by Vob.hlsl (from its WindCB) and VisGBuffer.hlsl (which
// rebuilds the swayed triangle of a pixel, with the per-visual heights from the draw command).
#include "Wind.hlsl"

struct VobWindParams
{
    float3 Dir;
    float3 PlayerPos;
    float  MinHeight;   // the visual's bbox, the sway's height mask
    float  MaxHeight;
};

float3 VobWindDisplaceEx( float3 pos, float2 iwind, float3x4 iworld, float time, bool smooth, VobWindParams w )
{
    float3 localPos = pos;

    // "Hero moves the bushes": push away from the player, height-masked + distance-falloff. Always evaluated at
    // the CURRENT player position even when `time` is WindPrevGlobalTime (no previous-frame player position is
    // tracked) — see VSDepthGBuf for why that's an acceptable, much smaller error than dropping tree sway motion.
    if ( iwind.y > 0 )
        localPos += ApplyHeroInfluenceEx( w.PlayerPos, localPos, w.MinHeight, w.MaxHeight, iworld, smooth );

    // Tree/flag/leaf sway.
    if ( iwind.x > 0 )
    {
        float heightRange = max( w.MaxHeight - w.MinHeight, 0.001 );
        float heightNorm  = saturate( ( pos.y - w.MinHeight ) / heightRange );
        localPos += ApplyTreeWindEx( pos, normalize( w.Dir ), heightNorm, time, iworld, w.MaxHeight, iwind.x, smooth );
    }

    return localPos;
}

float3 VobWindDisplace( float3 pos, float2 iwind, float3x4 iworld, float time, VobWindParams w )
{
    return VobWindDisplaceEx( pos, iwind, iworld, time, false, w );
}

// Object-space normal of the swayed surface: finite differences of the displacement field along an orthonormal
// tangent pair (no neighbour vertices needed). Probes use the smooth field (no per-vertex noise terms), eps in
// object units (~cm): <= 1/4 of the narrowest smooth feature (hero mask, 0.02 * bbox height) yet far above fp32 noise.
static const float kWindNormalEps = 0.25f;
float3 VobWindNormal( float3 pos, float3 nrm, float2 iwind, float3x4 iworld, float time, VobWindParams w )
{
    if ( iwind.x <= 0 && iwind.y <= 0 )
        return nrm;
    if ( dot( nrm, nrm ) < 1e-8 )
        return nrm;
    // Duff et al. branchless orthonormal basis
    const float sgn = nrm.z >= 0 ? 1.0 : -1.0;
    const float a = -1.0 / ( sgn + nrm.z );
    const float b = nrm.x * nrm.y * a;
    const float3 T = float3( 1.0 + sgn * nrm.x * nrm.x * a, sgn * b, -sgn * nrm.x );
    const float3 B = float3( b, sgn + nrm.y * nrm.y * a, -nrm.y );
    const float3 d0 = VobWindDisplaceEx( pos, iwind, iworld, time, true, w );
    const float3 dT = VobWindDisplaceEx( pos + kWindNormalEps * T, iwind, iworld, time, true, w ) - ( pos + kWindNormalEps * T ) - ( d0 - pos );
    const float3 dB = VobWindDisplaceEx( pos + kWindNormalEps * B, iwind, iworld, time, true, w ) - ( pos + kWindNormalEps * B ) - ( d0 - pos );
    float3 n = cross( T + dT * ( 1.0 / kWindNormalEps ), B + dB * ( 1.0 / kWindNormalEps ) );
    const float l2 = dot( n, n );
    if ( l2 < 1e-12 )
        return nrm;
    n *= rsqrt( l2 );
    return dot( n, nrm ) < 0 ? -n : n;
}

#endif // D3D12_VOBWIND_HLSL
