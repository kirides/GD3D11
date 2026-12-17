// Point lights at a ray hit (DDGI.hlsl, WaterRT.hlsl): GatherRtLights' list, falloff as PBRLighting's ApplyTiledLight.
#ifndef D3D12_RTHITLIGHTS_HLSL
#define D3D12_RTHITLIGHTS_HLSL

static const float kRtLightNearClip = 15.0;   // as RtShadows.hlsl: the lamp around a light must not block it
static const uint  kRtLightTraceMask = 0x03u;  // world + static VOBs: a carrier must not shadow its own torch

// Falloff * N.L of one light at a hit, 0 out of reach; l and dist aim the shadow ray
float RtLightWeight( GPULight L, float3 wpos, float3 N, out float3 l, out float dist )
{
    float3 toLight = L.PositionWorld - wpos;
    dist = length( toLight );
    l = toLight / max( dist, 1e-4 );
    if ( dist >= L.Range || dist < 1.0 ) return 0.0;
    float nl = saturate( dot( N, l ) );
    float nd = saturate( 1.0 - dist / L.Range );
    return nl * nd * ( nd * 0.2 + 0.8 );
}

// Shadow ray from a hit (already pushed off the surface) toward a light
RayDesc RtLightShadowRay( float3 origin, float3 l, float dist )
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = l;
    ray.TMin = 1.0;
    ray.TMax = max( dist - kRtLightNearClip, 1.0 );
    return ray;
}

#endif // D3D12_RTHITLIGHTS_HLSL
