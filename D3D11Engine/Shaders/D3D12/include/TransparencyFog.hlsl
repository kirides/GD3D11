// Self-fog for surfaces drawn after the height-fog pass (port of D3D11's TransparencyFog.h/Heightfog.h):
// each surface fogs from its own position, since the fullscreen pass only saw the depth behind it.
// Everything arrives through one per-frame heap CBV (TransparencyFrameData); no root parameters.
#ifndef D3D12_TRANSPARENCY_FOG_HLSL
#define D3D12_TRANSPARENCY_FOG_HLSL

#define ATMOSPHERE_BINDLESS 1
#include "AtmosphericScattering.hlsl"
#include "GammaSpaceAdd.hlsl"
#include "../../include/LowCloudVeil.hlsl"

// What the fog fades toward, picked by the draw's blend mode (D3D11 ETransparencyFog).
#define TF_MODE_OFF      0
#define TF_MODE_BLEND    1   // fog color
#define TF_MODE_ADD      2   // black: additive light is only attenuated
#define TF_MODE_MODULATE 3   // white: a multiply fades to a no-op
#define TF_MODE_MODULATE2 4  // half grey: the no-op of 2 * src * dst

// Layout shared with D3D12Fog.cpp's TransparencyFrameCB (static_assert there).
struct TransparencyFrameData {
    uint OpaqueSceneIndex;   // this frame's opaque scene copy, 0xFFFFFFFF = unavailable
    uint HeightfogIndex;     // CBV of HeightfogData
    uint AtmosphereIndex;    // CBV of AtmosphereData
    uint FogActive;          // the height-fog pass ran this frame
    // Weather for alpha-blended particles (Particle.hlsl). Filled every frame, unlike the atmosphere block,
    // which only the fog pass refreshes.
    float4x4 RainViewProj;   // rain/sky occlusion map camera, as Wetness.hlsl
    uint RainMapIndex;       // its SRV, 0xFFFFFFFF = no map this frame (everything counts as open sky)
    float RainFx;            // GetRainFXWeight: rain or snow falling now
    float Overcast;          // GSky overcast (AC_Weather.x)
    float SunHeight;         // AC_LightPos.y
    float3 WeatherTint;      // GSky weather tint (AC_Weather.yzw), multiplies a grey
    uint WeatherActive;      // outdoor world with a sky; 0 = leave particles alone
    // Reflective blended surfaces (include/TransparentReflection.hlsl): the backdrop's depth and how to march it.
    float4x4 ReflViewProj;   // the camera's world->clip, as the transparent VS
    uint ReflDepthIndex;     // backdrop depth (R32_FLOAT), 0xFFFFFFFF = no reflections this frame
    uint ReflSteps;          // march steps | refine steps << 16
    uint ReflSkyIndex;       // sky-IBL radiance cube (linear), 0xFFFFFFFF = none
    float ReflSsprPlaneY;    // the plane ReflSsprIndex mirrors across
    float3 ReflCameraPos;
    float ReflProjA;         // linear depth = ReflProjB / ( raw - ReflProjA )
    uint ReflViewport;       // width | height << 16
    uint ReflSsprIndex;      // planar reflection (Sspr.hlsl), half res; 0xFFFFFFFF = none
    float ReflProjB;
    uint ReflRtScene;        // D3D12RayTracing::PixelScene + 1, 0 = screen space only
    float3 ReflSunDir;       // toward the sun (or moon), for ray-traced hits off screen
    float ReflAmbient;       // the sky irradiance's scale, or the flat ambient without it
    float3 ReflSunRadiance;  // linear color * intensity
    uint ReflIrradianceIndex;   // sky-IBL irradiance cube, 0xFFFFFFFF = flat ambient
    uint MistLayerIndex;     // FogZones.hlsl's half-res mist (premultiplied), 0xFFFFFFFF = none
    uint MistDepthIndex;     // the raw depth each of its texels was marched to
    uint CloudLayerIndex;    // LowClouds.hlsl's half-res clouds (premultiplied, gamma space), 0xFFFFFFFF = none
    uint CloudDepthIndex;    // as MistDepthIndex
    uint GodRayIndex;        // GodRays.hlsl's quarter-res rays, 0xFFFFFFFF = none this frame
    uint3 Pad;
};

struct TransparencyWeather {
    float4x4 RainViewProj;
    uint RainMapIndex;
    float RainFx;
    float Overcast;
    float SunHeight;
    float3 WeatherTint;
    uint WeatherActive;
};

TransparencyWeather LoadTransparencyWeather( uint index )
{
    GD_HEAP_CB( TransparencyFrameData, cb, index );
    TransparencyWeather w;
    w.RainViewProj = cb.RainViewProj;
    w.RainMapIndex = cb.RainMapIndex;
    w.RainFx = cb.RainFx;
    w.Overcast = cb.Overcast;
    w.SunHeight = cb.SunHeight;
    w.WeatherTint = cb.WeatherTint;
    w.WeatherActive = cb.WeatherActive;
    return w;
}

// Mirrors HeightFog.hlsl's PFXBuffer (ConstantBufferStructs.h HeightfogConstantBuffer).
struct HeightfogData {
    float4 ProjParams;
    float4x4 InvView;
    float3 CameraPosition;
    float FogHeight;
    float HeightFalloff;
    float GlobalDensity;
    float WeightZNear;
    float WeightZFar;
    float3 FogColorMod;
    float Pad2;
    float2 ProjAB;
    float2 JitterOffset;
    float4 SunGlow;
    float4 NightFog;
    float4 SkyHaze;
    float4 Glaze;
};

TransparencyFrameData LoadTransparencyFrame( uint index )
{
    GD_HEAP_CB( TransparencyFrameData, cb, index );
    TransparencyFrameData d;
    d.OpaqueSceneIndex = cb.OpaqueSceneIndex;
    d.HeightfogIndex = cb.HeightfogIndex;
    d.AtmosphereIndex = cb.AtmosphereIndex;
    d.FogActive = cb.FogActive;
    return d;
}

// The fog's alpha at a surface: HeightFog.hlsl's ComputeVolumetricFog.
float TransparencyFogCoverage( HeightfogData hf, float3 worldPos )
{
    float3 rel = worldPos - hf.CameraPosition;
    rel.y -= hf.FogHeight;

    float lenOrig = distance( worldPos, hf.CameraPosition );
    float fogInt = length( rel ) * exp( -hf.HeightFalloff );
    float w = saturate( ( lenOrig - hf.WeightZNear ) / ( hf.WeightZFar - hf.WeightZNear ) );
    if ( abs( rel.y ) > 0.01 )
    {
        float t = hf.HeightFalloff * rel.y * w;
        fogInt *= ( abs( t ) > 0.0001 ? ( ( 1.0 - exp( -t ) ) / t ) : 1.0 );
    }
    return saturate( 1.0 - exp( -hf.GlobalDensity * w * fogInt ) ) * 0.85;   // HEIGHTFOG_MAX_OPACITY
}

// Same math as HeightFog.hlsl's ComputeHeightFog, evaluated at the surface instead of the depth buffer.
float3 TransparencyFogColor( HeightfogData hf, AtmosphereData atmo, float3 worldPos, float3 sunGlow )
{
    // World position minus the FogHeight shift, as HeightFog.hlsl: the scattering function subtracts the camera itself.
    float3 fogColor = ApplyAtmosphericScatteringGround( atmo, worldPos - float3( 0.0, hf.FogHeight, 0.0 ), hf.FogColorMod, true );
    fogColor = lerp( fogColor, hf.NightFog.w > 0.5 ? hf.NightFog.rgb : float3( 0.12, 0.18, 0.27 ), saturate( -atmo.AC_LightPos.y * 4.0 ) );
    const float darkness = 2.5 - max( atmo.AC_LightPos.y, 0.0 ) * 0.8;
    const float3 fogRgb = SkyCoupledHaze( atmo, saturate( fogColor / darkness ), worldPos - hf.CameraPosition, hf.SkyHaze, 1.0 );
    return saturate( fogRgb + sunGlow );
}

float3 ApplyTransparencyFog( TransparencyFrameData tf, uint mode, float3 color, float3 worldPos )
{
    [branch]
    if ( tf.FogActive == 0 || mode == TF_MODE_OFF )
        return color;

    GD_HEAP_CB( HeightfogData, hf, tf.HeightfogIndex );
    const float coverage = TransparencyFogCoverage( hf, worldPos );

    [branch]
    if ( mode == TF_MODE_ADD )      return color * ( 1.0 - coverage );
    [branch]
    if ( mode == TF_MODE_MODULATE || mode == TF_MODE_MODULATE2 )
        return lerp( color, mode == TF_MODE_MODULATE ? 1.0 : 0.5, coverage );

    GD_HEAP_CB( AtmosphereData, atmo, tf.AtmosphereIndex );
    const float3 sunGlow = TimeOfDaySunGlow( hf.SunGlow.rgb, atmo.AC_LightPos, worldPos - hf.CameraPosition );
    return lerp( color, TransparencyFogColor( hf, atmo, worldPos, sunGlow ), coverage );
}

// MUL2 multiplies stored colors by 2 * src; over the linear target that is 2 * this, and half grey stays neutral.
float3 Modulate2Source( float3 srgb )
{
    return 0.5 * GSA_ToLinear( 2.0 * srgb );
}

// Final color of a transparent draw: DX7's gamma-space add for ADD, then self-fog. linearColor is the
// draw's normal output, srgbColor the same color before linearization. Invalid frameIndex = unchanged.
float3 FinishTransparentColor( uint frameIndex, uint mode, float2 pixel, float3 worldPos,
                               float3 srgbColor, float3 linearColor, float alpha )
{
    [branch]
    if ( mode == TF_MODE_MODULATE2 )
        linearColor = Modulate2Source( srgbColor );

    // Mode OFF also covers callers that leave the index 0: nothing may be loaded through it then.
    [branch]
    if ( frameIndex == 0xFFFFFFFFu || mode == TF_MODE_OFF )
        return linearColor;

    TransparencyFrameData tf = LoadTransparencyFrame( frameIndex );
    float3 rgb = linearColor;
    [branch]
    if ( mode == TF_MODE_ADD && tf.OpaqueSceneIndex != 0xFFFFFFFFu && alpha > ( 1.0 / 255.0 ) )
        rgb = GammaSpaceAddSource( tf.OpaqueSceneIndex, pixel, srgbColor, alpha );
    return ApplyTransparencyFog( tf, mode, rgb, worldPos );
}

// ApplyTransparencyFog (TF_MODE_BLEND) plus the light the fog pass adds on top of the scene: god rays and the golden
// glaze. A surface blended over pixels that already hold it must carry it too, or it shows as a dark outline.
float3 TransparencyFogAndLight( uint frameIndex, float2 pixel, float3 worldPos, float3 color, SamplerState smpLinear )
{
    [branch] if ( frameIndex == 0xFFFFFFFFu ) return color;
    GD_HEAP_CB( TransparencyFrameData, cb, frameIndex );
    float3 light = 0.0;
    [branch] if ( cb.GodRayIndex != 0xFFFFFFFFu )
    {
        Texture2D<float4> rays = GD_HEAP( cb.GodRayIndex );
        float2 size;
        rays.GetDimensions( size.x, size.y );
        const float2 uv = pixel / float2( cb.ReflViewport & 0xFFFFu, cb.ReflViewport >> 16 );
        light = rays.SampleLevel( smpLinear, clamp( uv, 0.5 / size, 1.0 - 0.5 / size ), 0 ).rgb;   // the sampler wraps
    }
    [branch] if ( cb.FogActive == 0u ) return color + light;

    GD_HEAP_CB( HeightfogData, hf, cb.HeightfogIndex );
    GD_HEAP_CB( AtmosphereData, atmo, cb.AtmosphereIndex );
    const float3 view = worldPos - hf.CameraPosition;
    const float coverage = TransparencyFogCoverage( hf, worldPos );
    const float3 sunGlow = TimeOfDaySunGlow( hf.SunGlow.rgb, atmo.AC_LightPos, view );
    [branch] if ( hf.SkyHaze.x > 0.0 )
        light += HazeGlaze( sunGlow, hf.SunGlow.rgb, hf.Glaze, hf.SkyHaze.x, atmo.AC_LightPos, view, coverage, 1.0 );
    return lerp( color, TransparencyFogColor( hf, atmo, worldPos, sunGlow ), coverage ) + light;
}

// What a half-res layer (fog zone mist or low clouds) holds in front of a surface, premultiplied, from the texels marched
// to about its depth. matched = 0 where none was: what covers the surface is unknown there.
float4 TransparencyLayer( uint layerIndex, uint depthIndex, float2 pixel, float rawDepth, out float matched )
{
    matched = 1.0;
    [branch] if ( layerIndex == 0xFFFFFFFFu ) return 0.0;

    Texture2D<float4> layer = GD_HEAP( layerIndex );
    Texture2D<float> layerDepth = GD_HEAP( depthIndex );
    uint w, h;
    layer.GetDimensions( w, h );
    const float2 position = pixel * 0.5 - 0.5;
    const int2 center = int2( floor( position + 0.5 ) );
    float4 sum = 0.0;
    float total = 0.0;
    float densest = 0.0;
    [unroll] for ( int y = -1; y <= 1; ++y )
    {
        [unroll] for ( int x = -1; x <= 1; ++x )
        {
            const int2 texel = clamp( center + int2( x, y ), int2( 0, 0 ), int2( w, h ) - 1 );
            const float2 d = float2( texel ) - position;
            const float z = layerDepth.Load( int3( texel, 0 ) );
            const float delta = abs( rawDepth - z ) / max( max( rawDepth, z ), 1e-5 );
            // FogZones.hlsl's FogZoneLayerDepthWeight
            const float weight = delta >= 0.18 ? 0.0 : exp2( -dot( d, d ) * 0.9 - delta * 32.0 );
            const float4 texelLayer = layer.Load( int3( texel, 0 ) );
            sum += texelLayer * weight;
            total += weight;
            densest = max( densest, texelLayer.a );
        }
    }
    matched = densest < 0.004 ? 1.0 : saturate( total * 8.0 );   // an empty layer matches any depth
    return sum / max( total, 1e-5 );
}

// The low clouds and the fog zone mist in front of a surface, blended in the frame's order: clouds, then mist.
float4 TransparencyVeil( uint frameIndex, float2 pixel, float rawDepth, out float matched )
{
    matched = 1.0;
    [branch] if ( frameIndex == 0xFFFFFFFFu ) return 0.0;
    GD_HEAP_CB( TransparencyFrameData, cb, frameIndex );
    float cloudMatched, mistMatched;
    float4 clouds = TransparencyLayer( cb.CloudLayerIndex, cb.CloudDepthIndex, pixel, rawDepth, cloudMatched );
    const float4 mist = TransparencyLayer( cb.MistLayerIndex, cb.MistDepthIndex, pixel, rawDepth, mistMatched );
    matched = min( cloudMatched, mistMatched );
    const float cloudAlpha = clouds.a * LowCloudWeatherScale( cb.RainFx, cb.SunHeight );
    clouds.rgb = pow( max( clouds.rgb / max( clouds.a, 1e-5 ), 0.0 ), 2.2 ) * cloudAlpha;   // as LowClouds.hlsl PSComposite
    return float4( clouds.rgb * ( 1.0 - mist.a ) + mist.rgb, 1.0 - ( 1.0 - cloudAlpha ) * ( 1.0 - mist.a ) );
}

#endif // D3D12_TRANSPARENCY_FOG_HLSL
