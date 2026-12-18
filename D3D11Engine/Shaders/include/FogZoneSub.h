// Darkening fog zones (zCZoneZFog named *_SUB<percent>): renderer-neutral math, mirrored by FogZones::SubLightAt.
// A slot is the zone's ellipsoid: CenterAmount = centre + share of light removed, InvRadiusInner = 1 / radii + inner.
#ifndef FOG_ZONE_SUB_H
#define FOG_ZONE_SUB_H

#define FOG_SUB_MAX 3

// Light left at p by one zone: full darkening inside innerRangePerc, none at the ellipsoid edge
float FogSubZoneLight( float4 centerAmount, float4 invRadiusInner, float3 p )
{
    float r = length( ( p - centerAmount.xyz ) * invRadiusInner.xyz );
    return 1.0f - centerAmount.w * ( 1.0f - smoothstep( min( invRadiusInner.w, 0.9f ), 1.0f, r ) );
}

// Product over the slots; an unused slot has amount 0
#define FOG_SUB_LIGHT( centerAmounts, invRadiusInners, p ) \
    ( FogSubZoneLight( centerAmounts[0], invRadiusInners[0], p ) \
    * FogSubZoneLight( centerAmounts[1], invRadiusInners[1], p ) \
    * FogSubZoneLight( centerAmounts[2], invRadiusInners[2], p ) )

#endif
