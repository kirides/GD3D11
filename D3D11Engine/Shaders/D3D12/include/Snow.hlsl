#pragma once

// FEAT_SNOW 0 (only ever set with IGPU_TUNING, while no snow has settled yet; see D3D12ShaderBackend): the snow
// code is compiled out of the lit shaders. 1 = snow follows ShadowCB's SnowCover at runtime.
#ifndef FEAT_SNOW
#define FEAT_SNOW 1
#endif

// Ground snow for the D3D12 Forward+ lit passes and the visibility-buffer resolves: the shared snow shading
// (Shaders/include/SnowSurface.hlsl, also used by D3D11) on this renderer's constant buffers and bindless footprint map.
// Needs ShadowCB (SnowCover, SnowPrint*, RainViewProj, RainShadowIndex), FogCB's CamPosWS and the comparison sampler
// shadowCmp.

#include "../../include/SnowSurface.hlsl"

float SnowPatchNoise( float3 wpos ) { return SnowPatchNoiseFrom( wpos, CamPosWS ); }

float SnowAmount( float3 wpos, float3 geomN, float reach, uint surface )
{
    return SnowAmountAt( SnowCover, CamPosWS, wpos, geomN, reach, surface );
}

SnowPrint SampleSnowPrint( float3 wpos )
{
    if ( SnowPrintIndex == 0xffffffffu ) return NoSnowPrint();
    Texture2D<uint> map = GD_HEAP( SnowPrintIndex );
    SnowPrintMap pm;
    pm.fill = SnowPrintFill;
    pm.depth = SnowPrintDepth;
    pm.origin = SnowPrintOrigin;
    return SampleSnowPrintFrom( map, pm, CamPosWS, wpos );
}

float SnowAfterPrint( float snow, SnowPrint pr ) { return SnowAfterPrintOf( snow, pr, SnowCover ); }

void ApplySnowPrint( SnowPrint pr, float snow, inout float3 N, inout float3 albedo, inout float3 orm )
{
    ApplySnowPrintOf( pr, snow, SnowPrintDepth, N, albedo, orm );
}

void ApplySnowSurface( float snow, float3 wpos, float3 geomN, uint surface, inout float3 N, inout float3 albedo, inout float3 orm )
{
    ApplySnowSurfaceAt( CamPosWS, snow, wpos, geomN, surface, N, albedo, orm );
}

// Grass blades (Vegetation.hlsl): one rain-map tap instead of SampleRainReach's 25 (grass is heavy overdraw)
void ApplyGrassSnow( float3 wpos, inout float3 albedo )
{
#if FEAT_SNOW
    [branch]
    if ( SnowCover <= 0.0 || RainShadowIndex == 0xffffffffu ) return;
    Texture2D rainMap = GD_HEAP( RainShadowIndex );
    float4 clip = mul( float4( wpos, 1.0 ), RainViewProj );
    float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    float reach = 1.0;   // outside the rain camera: open sky, as SampleRainReach
    if ( all( uv >= 0.0 ) && all( uv <= 1.0 ) && clip.z >= 0.0 && clip.z <= 1.0 )
    {
        float zPerWorld = length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) );
        reach = rainMap.SampleCmpLevelZero( shadowCmp, uv, clip.z - ( 0.0001 + 100.0 * zPerWorld ) );
    }
    ApplyGrassSnowAt( SnowCover, reach, CamPosWS, wpos, albedo );
#endif
}
