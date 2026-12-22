#include "DS_Defines.h"
#include "DepthReconstruction.h"
#include "include/PointLightShadows.h"
#include "include/RainWetnessSample.h"
#include "include/FarField.h"

#define TILE_SIZE 16

struct TiledPointLight {
    float3 PositionView;
    float Range;
    float4 Color;
    float3 PositionWorld;
    int ShadowCubeIndex; // 0 = no shadow, else HI-LO slot pair (see PLS_SHADOW_SLOT_SHIFT)
    float ShadowRange;   // cube far-plane basis (far = ShadowRange*2); NOT Range - see TiledPointLight
    float WetCoatScale;  // wet-ground reflection gate; Color.w only gates material highlights
    float FarFieldFade;  // 1 = in the static-light bake: fades out where the far field fades in
    float _pad;
};

// Clustered grid - layout-identical to CS_LightCulling.hlsl's and the C++ LightGrid.
#define NUM_Z_SLICES 16u
#define MASK_WORDS 16u

struct LightGrid {
    uint WordOccupancy;
    uint Mask[MASK_WORDS];
};

cbuffer TiledShadingConstantBuffer : register( b0 ) {
    float2 ViewportSize;
    float2 JitterOffset;
    float4 ProjParams; // x = 1/P._11, y = 1/P._22, z = P._43, w = P._33
    uint LimitLightIntensity;
    uint NumTilesX;
    float ClusterNearZ;   // must match what CS_LightCulling was dispatched with
    float ClusterFarZ;
    matrix InvView; // For world-space reconstruction (shadow sampling)

    // Rain wetness, frame-constant (see ApplyPointLightWetness / RainWetnessSample.h).
    matrix RainViewProj;
    float SceneWettness;
    float WetLightReflections;
    float RainTime;
    float RainFxWeight;
    float4 FarField;      // static-light far field: x = near radius, y = 1 / fade width, z = 1 while active
};

SamplerState SS_Linear : register( s0 );
SamplerComparisonState SS_Comp : register( s2 );
Texture2D TX_Diffuse : register( t0 );
Texture2D TX_Nrm : register( t1 );
Texture2D TX_Depth : register( t2 );
Texture2D TX_SI_SP : register( t7 );
Texture2D TX_RainShadowmap : register( t4 );
Texture2D TX_Distortion : register( t6 );

StructuredBuffer<TiledPointLight> SB_Lights : register( t8 );
StructuredBuffer<LightGrid> SB_LightGrid : register( t9 );

// Overlay tier: only this frame's movers, min'd with the static core cube. HI half of ShadowCubeIndex.
TextureCubeArray TX_ShadowDynCubeArray : register( t12 );
TextureCubeArray TX_ShadowStaticCubeArray : register( t13 ); // core tier, LO half of ShadowCubeIndex

Texture2D TX_FarField : register( t21 );   // static-light far field G-buffer, w = covered

RWTexture2D<float4> RW_HDR : register( u0 );

float3 VSPositionFromDepth( float depth, uint2 pixelCoord ) {
    // Remove camera jitter (TAA/FSR) baked into the depth buffer's projection.
    float2 texcoord = (float2( pixelCoord ) + 0.5f) / ViewportSize - JitterOffset;
    return ReconstructVSPositionFromDepthReverseZInfinite( depth, texcoord, ProjParams.xy );
}

float3 LoadVSPosition( int2 p ) {
    p = clamp( p, int2( 0, 0 ), int2( ViewportSize ) - 1 );
    return VSPositionFromDepth( TX_Depth.Load( int3( p, 0 ) ).r, uint2( p ) );
}

// Geometric view-space normal from the depth neighbours, taking the smaller depth step per axis.
float3 GeomNormalFromDepthVS( int2 p, float3 vsPosition, float3 N ) {
    float3 r = LoadVSPosition( p + int2( 1, 0 ) ) - vsPosition;
    float3 l = vsPosition - LoadVSPosition( p - int2( 1, 0 ) );
    float3 d = LoadVSPosition( p + int2( 0, 1 ) ) - vsPosition;
    float3 u = vsPosition - LoadVSPosition( p - int2( 0, 1 ) );
    float3 dx = abs( r.z ) < abs( l.z ) ? r : l;
    float3 dy = abs( d.z ) < abs( u.z ) ? d : u;
    float3 n = cross( dx, dy );
    n = normalize( n * sign( dot( n, N ) ) );
    return dot( n, N ) >= 0.5f ? n : N;   // also catches NaN from sky neighbours
}

[numthreads( TILE_SIZE, TILE_SIZE, 1 )]
void CSMain( uint3 groupID : SV_GroupID, uint3 threadID : SV_GroupThreadID, uint3 dispatchThreadID : SV_DispatchThreadID ) {
    uint2 pixelCoord = dispatchThreadID.xy;

    if ( pixelCoord.x >= (uint)ViewportSize.x || pixelCoord.y >= (uint)ViewportSize.y )
        return;

    // Read GBuffer via integer Load — exact pixel, no sampler filtering
    float4 diffuse = TX_Diffuse.Load( int3( pixelCoord, 0 ) );
    float3 normal = DecodeNormalGBuffer( TX_Nrm.Load( int3( pixelCoord, 0 ) ).xy );
    float4 gb3 = TX_SI_SP.Load( int3( pixelCoord, 0 ) );
    float specIntensity = gb3.x;
    float snowLit;
    float specPower = DecodeSpecPower( gb3.y, snowLit );   // negative: ignoreSunLight; snow (DS_Defines.h)

    float expDepth = TX_Depth.Load( int3( pixelCoord, 0 ) ).r;
    float3 vsPosition = VSPositionFromDepth( expDepth, pixelCoord );

    // World-space position for shadow sampling (computed once, shared by all shadowed lights)
    float3 wsPosition = mul( float4( vsPosition, 1 ), InvView ).xyz;
    float3 wsNormal = normalize( mul( float4( normal, 0 ), InvView ).xyz );

    // Rain wetness, once per pixel: the same wet surface (albedo, puddles, water film) the sun pass shaded.
    float3 wsGeomNormal = wsNormal;
    [branch]
    if ( SceneWettness > 0.0f )
        wsGeomNormal = normalize( mul( float4( GeomNormalFromDepthVS( int2( pixelCoord ), vsPosition, normal ), 0 ), InvView ).xyz );
    WetSurface wet = ApplyPointLightWetness( wsPosition, wsNormal, wsGeomNormal, length( vsPosition ),
        TX_RainShadowmap, SS_Comp, RainViewProj, SceneWettness * ( 1.0f - snowLit ), TX_Distortion, SS_Linear, RainTime, RainFxWeight,
        diffuse.rgb, specIntensity, specPower );
    float3 litN = normalize( mul( (float3x3)InvView, wet.rippleN ) );   // G-buffer normal plus rain ripples/drop rings
    float3 coatN = normalize( mul( (float3x3)InvView, wet.coatN ) );

    // Compute tile index
    uint tileX = pixelCoord.x / TILE_SIZE;
    uint tileY = pixelCoord.y / TILE_SIZE;
    uint tileIndex = tileY * NumTilesX + tileX;

    // Log-distributed slice from view Z. MUST match CS_LightCulling's SliceOfViewZ.
    float zView = abs( vsPosition.z );
    float tz = log2( max( zView, ClusterNearZ ) / ClusterNearZ ) / log2( ClusterFarZ / ClusterNearZ );
    uint slice = (uint)clamp( floor( tz * (float)NUM_Z_SLICES ), 0.0f, (float)( NUM_Z_SLICES - 1 ) );
    uint cluster = tileIndex * NUM_Z_SLICES + slice;

    // Hoist per-pixel constants outside the light loop
    float3 V = normalize( -vsPosition );
    float specMod = PLS_ComputeSpecMod( diffuse.rgb );

    float3 totalLighting = float3( 0, 0, 0 );
    float3 maxLighting = float3( 0, 0, 0 );
    // Baked lights hand over to the far field (added by the sun pass) with distance
    const float farFieldWeight = FarField.z > 0.5f
        ? FF_Weight( length( vsPosition ), FarField.x, FarField.y, TX_FarField.Load( int3( pixelCoord, 0 ) ).w ) : 0.0f;

    // Walk only the mask words WordOccupancy flags as non-empty.
    uint wm = SB_LightGrid[cluster].WordOccupancy;
    while ( wm != 0 ) {
        uint w = firstbitlow( wm );
        wm &= wm - 1;
        uint m = SB_LightGrid[cluster].Mask[w];
        while ( m != 0 ) {
            uint bitIdx = firstbitlow( m );
            m &= m - 1;
            uint lightIdx = w * 32u + bitIdx;
            TiledPointLight light = SB_Lights[lightIdx];

            float3 lightDir = light.PositionView - vsPosition;
            float distance = length( lightDir );

            const float realShare = light.FarFieldFade > 0.5f ? 1.0f - farFieldWeight : 1.0f;
            if ( distance >= light.Range || realShare <= 0.0f )
                continue;

            lightDir /= distance;

            float ndl = max( 0, dot( lightDir, litN ) );
            float falloff = PLS_ComputeRangeFalloff( distance, light.Range );

            float3 H = normalize( lightDir + V );
            float spec = PLS_CalcBlinnPhongLighting( litN, H ) * light.Color.w;
            float3 lighting = saturate( PLS_ComputePointLightLighting( diffuse.rgb, light.Color.rgb, ndl, falloff, spec, specIntensity, specPower, specMod ) );

            // Wet ground: water-film reflection, kept out of the clamp above so it can go HDR.
            [branch]
            if ( wet.wetness > 0.0f && WetLightReflections > 0.0f )
                lighting += light.Color.rgb * WetCoatRolloff( WetCoatSpecular( coatN, V, lightDir, distance, wet.roughness )
                    * falloff * wet.wetness * light.WetCoatScale * WetLightReflections );

            // Apply shadow if this light has a shadow cubemap and contribution is non-negligible.
            // [branch]: guards a real cube-shadow sample, so force a branch instead of flattening.
            // In max mode a light that can't raise the running maximum even unshadowed needs no lookup.
            const bool canContribute = !LimitLightIntensity || any( lighting * realShare > maxLighting );
            [branch]
            if ( light.ShadowCubeIndex != 0 && canContribute && any( lighting > 0.001f ) ) {
                bool taaActive = JitterOffset.x != 0.0f || JitterOffset.y != 0.0f;
                float shadow = PLS_SampleShadowCubeArray( TX_ShadowStaticCubeArray, TX_ShadowDynCubeArray, SS_Comp, wsPosition, wsNormal, light.PositionWorld, light.ShadowRange, light.ShadowCubeIndex, taaActive );
                lighting *= shadow;
            }

            lighting *= realShare;
            totalLighting += lighting;
            maxLighting = max( maxLighting, lighting );
        }
    }

    float3 activeLighting;
    [branch]
    if ( LimitLightIntensity ) {
        activeLighting = maxLighting;
    } else {
        activeLighting = totalLighting;
    }

    if ( any( activeLighting > 0 ) ) {
        float4 existing = RW_HDR[pixelCoord];
        [branch]
        if ( LimitLightIntensity ) {
            // Match legacy MAX blend: each light uses max(light, existing) individually.
            // Since we see all lights at once, take the per-light max.
            RW_HDR[pixelCoord] = float4( max( existing.rgb, maxLighting ), existing.a );
        } else {
            RW_HDR[pixelCoord] = float4( existing.rgb + totalLighting, existing.a );
        }
    }
}
