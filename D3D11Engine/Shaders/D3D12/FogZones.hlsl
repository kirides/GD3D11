// Gothic's fog zones (zCZoneZFog) as drifting volumetric mist: each zone is the ellipsoid inscribed in its box, the
// shape Gothic weighs the camera by. CSGenerate marches the half-resolution layer, PSComposite blends it onto the
// linear HDR scene after the height fog. The density is the low clouds' 3D noise, scrolled by wind and slow churn.

#include "include/AtmosphericScattering.hlsl"   // the Atmosphere cbuffer (b1)
#include "../include/FogZoneSub.h"

// Generate: Idx0 = scene depth SRV, Idx1 = layer UAV, Idx2 = footprint depth UAV
// Composite: Idx0 = layer SRV, Idx1 = footprint depth SRV, Idx2 = scene depth SRV, Idx3 = 1 when the layer was marched
cbuffer FogZonePassCB : register( b0 ) { uint Idx0; uint Idx1; uint Idx2; uint Idx3; };

#define FOG_ZONE_MAX 16
struct FogZoneVolume
{
    float4 CenterSigma;   // xyz = centre, w = extinction per world unit at density 1
    float4 RadiusInner;   // xyz = radii, w = innerRangePerc
    float4 ColorFade;     // rgb = fog colour, w = distance fade
    float4 Ground;        // x = ground height, y = 1 / scale height of the mist above it, z = scattering albedo
};

cbuffer FogZoneCB : register( b2 )
{
    float4x4 FZ_InvView;
    float2 FZ_InvProj;    float FZ_Time;    float FZ_Frame;
    float3 FZ_CameraPos;  uint FZ_Count;
    uint FZ_NoiseIndex;   float FZ_Speed;   float FZ_InsideFade;  float FZ_SubCamera;   // light the _SUB zones leave at the camera
    float3 FZ_NightFog;   float FZ_Pad1;
    FogZoneVolume FZ_Zones[FOG_ZONE_MAX];
    float4 FZ_SubCenterAmount[FOG_SUB_MAX];
    float4 FZ_SubInvRadiusInner[FOG_SUB_MAX];
};

SamplerState FZ_NoiseSampler : register( s0 );   // linear WRAP

static const float FOG_ZONE_SKY_DEPTH = 0.00001f;

float4 FogZoneNoise( float3 uvw ) { Texture3D t = GD_HEAP( FZ_NoiseIndex ); return t.SampleLevel( FZ_NoiseSampler, uvw, 0.0f ); }

// Reversed-Z infinite projection: sky (depth 0) lands 1e8 units out.
float3 FogZoneWorldPosition( float rawDepth, float2 uv )
{
    float viewZ = rcp( max( rawDepth, 1e-8f ) );
    float2 ndc = uv * float2( 2.0f, -2.0f ) + float2( -1.0f, 1.0f );
    return mul( float4( ndc * FZ_InvProj * viewZ, viewZ, 1.0f ), FZ_InvView ).xyz;
}

float FogZoneJitter( float2 pixel )
{
    pixel += 5.588238f * FZ_Frame;
    return frac( 52.9829189f * frac( dot( pixel, float2( 0.06711056f, 0.00583715f ) ) ) );
}

// Ray parameter range inside the ellipsoid; empty when x > y
float2 FogZoneIntersect( FogZoneVolume z, float3 origin, float3 dir )
{
    float3 o = ( origin - z.CenterSigma.xyz ) / z.RadiusInner.xyz;
    float3 d = dir / z.RadiusInner.xyz;
    float a = dot( d, d );
    float b = dot( o, d );
    float c = dot( o, o ) - 1.0f;
    float disc = b * b - a * c;
    if ( disc <= 0.0f ) return float2( 1.0f, 0.0f );
    float s = sqrt( disc );
    return float2( -b - s, -b + s ) / a;
}

// Mist density at p: drifting Perlin-Worley clumps, a wobbly soft edge, thick on the ground and thinning above it
float FogZoneDensity( FogZoneVolume z, float3 p, out float heightN )
{
    float3 q = ( p - z.CenterSigma.xyz ) / z.RadiusInner.xyz;
    float aboveGround = max( p.y - z.Ground.x, 0.0f ) * z.Ground.y;
    heightN = saturate( aboveGround * 0.5f );
    float t = FZ_Time * FZ_Speed;

    // Slow domain warp: the clumps wobble and churn instead of sliding rigidly
    float3 wind = float3( 52.0f, 0.0f, 23.0f ) * t;
    float4 warp = FogZoneNoise( ( p + wind * 0.35f ) / 14000.0f + float3( 0.0f, t * 0.004f, 0.0f ) );
    float3 pw = p + ( warp.rgb - 0.5f ) * 1400.0f + float3( 0.0f, sin( t * 0.11f + warp.g * 6.2832f ) * 160.0f, 0.0f );

    float4 base = FogZoneNoise( ( pw + wind ) / 7800.0f + float3( 0.0f, t * 0.0021f, 0.0f ) );
    float4 detail = FogZoneNoise( ( pw + wind * 1.7f + float3( 0.0f, t * 9.0f, 0.0f ) ) / 2300.0f );

    // The edge is displaced by the noise, so the volume has no box or ball outline
    float r = length( q ) + ( base.g - 0.5f ) * 0.45f + ( detail.b - 0.5f ) * 0.12f;
    // innerRangePerc: full thickness inside it, so a low value thickens slowly all the way to the centre
    float edge = 1.0f - smoothstep( min( z.RadiusInner.w, 0.9f ), 1.0f, r );
    [branch] if ( edge <= 0.0f ) return 0.0f;

    float clumps = saturate( ( base.r * 0.65f + base.g * 0.35f - 0.38f ) * 2.4f );
    clumps = saturate( clumps - ( 1.0f - detail.a ) * 0.35f ) * 0.85f + 0.15f * base.g;
    float height = exp( -aboveGround );
    return clumps * edge * height;
}

// The zone's haze colour along this ray, lit like the height fog (scattering, night haze, darkness factor)
float3 FogZoneHaze( FogZoneVolume z, float3 midPoint, float3 rayDir )
{
    float3 color = ApplyAtmosphericScatteringGround( GetAtmosphere(), midPoint, z.ColorFade.rgb, true );
    color = lerp( color, FZ_NightFog, saturate( -AC_LightPos.y * 4.0f ) );
    float darkness = 2.5f - max( AC_LightPos.y, 0.0f ) * 0.8f;
    color = saturate( color / darkness );
    // Soft forward scattering toward a low sun
    float sunUp = smoothstep( -0.05f, 0.15f, AC_LightPos.y );
    float forward = pow( saturate( dot( rayDir, normalize( AC_LightPos.xyz ) ) ), 6.0f );
    return color * ( 1.0f + forward * 0.35f * sunUp );
}

// Premultiplied colour and alpha of all zones between the camera and sceneDistance along rayDir
float4 MarchFogZones( float3 rayDir, float sceneDistance, int steps, float jitter )
{
    float3 scattering = 0.0f;
    float transmittance = 1.0f;
    [loop]
    for ( uint i = 0; i < FZ_Count; ++i )
    {
        FogZoneVolume z = FZ_Zones[i];
        float2 hit = FogZoneIntersect( z, FZ_CameraPos, rayDir );
        hit.x = max( hit.x, 0.0f );
        hit.y = min( hit.y, sceneDistance );
        if ( hit.y <= hit.x ) continue;

        float stepLength = ( hit.y - hit.x ) / steps;
        // Albedo below 1: the mist swallows part of the light it blocks, so a zone darkens what lies in and behind it
        float3 mid = FZ_CameraPos + rayDir * ( 0.5f * ( hit.x + hit.y ) );
        float3 haze = FogZoneHaze( z, mid, rayDir ) * ( z.Ground.z * FOG_SUB_LIGHT( FZ_SubCenterAmount, FZ_SubInvRadiusInner, mid ) );
        float sigma = z.CenterSigma.w * z.ColorFade.w;
        [loop]
        for ( int s = 0; s < steps; ++s )
        {
            float3 p = FZ_CameraPos + rayDir * ( hit.x + ( s + jitter ) * stepLength );
            float heightN;
            float density = FogZoneDensity( z, p, heightN );
            if ( density <= 0.0f ) continue;
            float alpha = 1.0f - exp( -density * sigma * stepLength );
            // Thick cores a little darker, tops a little brighter: reads as volume, not a flat veil
            float shade = lerp( 0.78f, 1.08f, heightN ) * lerp( 1.05f, 0.82f, saturate( density * 1.4f ) );
            scattering += haze * shade * alpha * transmittance;
            transmittance *= 1.0f - alpha;
        }
        if ( transmittance < 0.004f ) break;
    }
    float alpha = ( 1.0f - transmittance ) * FZ_InsideFade;
    return float4( scattering * FZ_InsideFade, alpha );
}

float4 MarchFogZonesAt( float2 uv, float rawDepth, int steps, float2 pixel )
{
    float3 world = FogZoneWorldPosition( rawDepth, uv );
    float3 ray = world - FZ_CameraPos;
    float distance = length( ray );
    return MarchFogZones( ray / max( distance, 1e-3f ), distance, steps, FogZoneJitter( pixel ) );
}

[numthreads( 8, 8, 1 )]
void CSGenerate( uint3 id : SV_DispatchThreadID )
{
    RWTexture2D<float4> layerOut = GD_HEAP( Idx1 );
    RWTexture2D<float>  depthOut = GD_HEAP( Idx2 );
    uint width, height;
    layerOut.GetDimensions( width, height );
    if ( id.x >= width || id.y >= height ) return;

    Texture2D<float> depthTex = GD_HEAP( Idx0 );
    uint depthWidth, depthHeight;
    depthTex.GetDimensions( depthWidth, depthHeight );
    float2 uv = ( float2( id.xy ) + 0.5f ) / float2( width, height );
    int2 maxPixel = int2( depthWidth, depthHeight ) - 1;
    int2 base = int2( floor( uv * float2( depthWidth, depthHeight ) + 0.5f ) ) - 1;
    float4 footprint = float4(
        depthTex.Load( int3( clamp( base, 0, maxPixel ), 0 ) ),
        depthTex.Load( int3( clamp( base + int2( 1, 0 ), 0, maxPixel ), 0 ) ),
        depthTex.Load( int3( clamp( base + int2( 0, 1 ), 0, maxPixel ), 0 ) ),
        depthTex.Load( int3( clamp( base + int2( 1, 1 ), 0, maxPixel ), 0 ) ) );
    // The nearest surface of the 2x2 block: the composite re-marches where it doesn't match
    float closest = max( max( footprint.x, footprint.y ), max( footprint.z, footprint.w ) );

    layerOut[id.xy] = MarchFogZonesAt( uv, closest, 12, float2( id.xy ) + 0.5f );
    depthOut[id.xy] = closest;
}

float FogZoneLayerDepthWeight( float targetDepth, float sourceDepth )
{
    bool targetIsSky = targetDepth < FOG_ZONE_SKY_DEPTH;
    bool sourceIsSky = sourceDepth < FOG_ZONE_SKY_DEPTH;
    if ( targetIsSky != sourceIsSky ) return 0.0f;
    if ( targetIsSky ) return 1.0f;
    float delta = abs( targetDepth - sourceDepth ) / max( max( targetDepth, sourceDepth ), FOG_ZONE_SKY_DEPTH );
    return delta >= 0.18f ? 0.0f : exp2( -delta * 32.0f );
}

struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VS_OUT VSFullscreen( uint vid : SV_VertexID )
{
    VS_OUT o;
    o.uv = float2( ( vid << 1 ) & 2, vid & 2 );
    o.pos = float4( o.uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

// 3x3 depth-aware upsample, re-marched at full resolution where too few half-res texels share this depth.
float4 FogZoneLayerAt( VS_OUT i, float targetDepth )
{
    Texture2D layer = GD_HEAP( Idx0 );
    Texture2D<float> layerDepth = GD_HEAP( Idx1 );

    uint w, h;
    layer.GetDimensions( w, h );
    int2 size = max( int2( w, h ), int2( 1, 1 ) );
    float2 position = i.uv * float2( size ) - 0.5f;
    int2 center = int2( floor( position + 0.5f ) );
    float4 sum = 0.0f;
    float totalWeight = 0.0f;
    float spatialWeight = 0.0f;
    [unroll] for ( int y = -1; y <= 1; ++y )
    {
        [unroll] for ( int x = -1; x <= 1; ++x )
        {
            int2 texel = clamp( center + int2( x, y ), int2( 0, 0 ), size - 1 );
            float2 d = float2( texel ) - position;
            float spatial = exp2( -dot( d, d ) * 0.9f );
            float weight = spatial * FogZoneLayerDepthWeight( targetDepth, layerDepth.Load( int3( texel, 0 ) ) );
            sum += layer.Load( int3( texel, 0 ) ) * weight;
            totalWeight += weight;
            spatialWeight += spatial;
        }
    }
    float4 fog = sum / max( totalWeight, 0.00001f );
    float confidence = totalWeight / max( spatialWeight, 0.00001f );
    [branch] if ( confidence < 0.6f )
    {
        float4 refined = MarchFogZonesAt( i.uv, targetDepth, 6, i.pos.xy );
        fog = totalWeight > 0.00001f ? lerp( refined, fog, smoothstep( 0.45f, 0.6f, confidence ) ) : refined;
    }
    return fog;
}

// Premultiplied ONE / INV_SRC_ALPHA onto the scene: the mist, and inside a _SUB zone the dimmed view
float4 PSComposite( VS_OUT i ) : SV_TARGET
{
    Texture2D<float> sceneDepth = GD_HEAP( Idx2 );
    float targetDepth = sceneDepth.Load( int3( int2( i.pos.xy ), 0 ) );
    float4 fog = 0.0f;
    [branch] if ( Idx3 != 0u ) fog = FogZoneLayerAt( i, targetDepth );

    [branch] if ( FZ_SubCamera < 0.999f )
    {
        // Surfaces in the zone already lost that light in their shading; the rest (sky, the view out) is dimmed here
        float surfaceLight = targetDepth < FOG_ZONE_SKY_DEPTH ? 1.0f
            : FOG_SUB_LIGHT( FZ_SubCenterAmount, FZ_SubInvRadiusInner, FogZoneWorldPosition( targetDepth, i.uv ) );
        float behind = saturate( FZ_SubCamera / max( surfaceLight, 0.001f ) );
        fog.a = 1.0f - ( 1.0f - fog.a ) * behind;
    }
    return fog;
}
