#ifndef PARTICLE_WEATHER_HLSL
#define PARTICLE_WEATHER_HLSL
// Weather and time of day for alpha-blended particles (smoke, ground mist, dust, steam), shared by D3D11
// (PS_ParticleBlend.hlsl) and D3D12/Vulkan (Shaders/D3D12/Particle.hlsl); the host side fills the same values from
// ParticleWeather::Gather (ParticleWeather.h). Gothic draws these particles as unlit vertex colours: they glowed at full
// brightness at night and kept their clear-day tint in rain. Under open sky they now follow the light: greyer, darker
// and thinner in rain or overcast, warmer while the sun is low, dim and cool at night. Clear day is left exactly as
// before, and so is everything under a roof or in an indoor world (local lights rule there). Additive and
// multiplicative particles (fire, magic, glows) never come here. Idea from the MarcoMarwin fork.

struct ParticleWeatherState
{
    float  rainFx;       // GetRainFXWeight: rain or snow falling now
    float  overcast;     // GSky overcast (AC_Weather.x)
    float  sunHeight;    // AC_LightPos.y
    float3 tint;         // GSky weather tint (AC_Weather.yzw), multiplies a grey
    uint   active;       // outdoor world with a sky; 0 = leave particles alone
};

// Clear day: nothing to do, and the exposure taps can be skipped
bool ParticleWeatherWanted( ParticleWeatherState w )
{
    return w.active != 0u && ( w.rainFx > 0.0 || w.overcast > 0.0 || w.sunHeight < 0.2 );
}

// How much open sky a particle sees: 1 outdoors, 0 under a roof or in a cave. Read once at the particle's centre
// (5-tap PCF, about 1 m wide), so a puff straddling a door frame changes as a whole instead of being cut along the roof
// line. Outside the map: open sky, as the wetness.
float ParticleSkyExposure( Texture2D rainMap, SamplerComparisonState cmp, float4x4 rainViewProj, float3 center )
{
    float4 clip = mul( float4( center, 1.0 ), rainViewProj );
    clip.xyz /= clip.w;
    const float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    if ( any( uv < 0.0 ) || any( uv > 1.0 ) || clip.z < 0.0 || clip.z > 1.0 )
        return 1.0;
    // World -> clip scale per axis (row-vector mul, so the columns of the matrix)
    const float sx = length( float3( rainViewProj._11, rainViewProj._21, rainViewProj._31 ) );
    const float sy = length( float3( rainViewProj._12, rainViewProj._22, rainViewProj._32 ) );
    const float sz = length( float3( rainViewProj._13, rainViewProj._23, rainViewProj._33 ) );
    const float2 r = float2( sx, sy ) * 50.0;            // 0.5 m in uv
    const float z = clip.z - ( 0.0001 + 50.0 * sz );     // 0.5 m bias: a puff just under an eave still counts as covered
    float sum = rainMap.SampleCmpLevelZero( cmp, uv, z );
    sum += rainMap.SampleCmpLevelZero( cmp, uv + float2(  r.x,  r.y ), z );
    sum += rainMap.SampleCmpLevelZero( cmp, uv + float2( -r.x,  r.y ), z );
    sum += rainMap.SampleCmpLevelZero( cmp, uv + float2(  r.x, -r.y ), z );
    sum += rainMap.SampleCmpLevelZero( cmp, uv + float2( -r.x, -r.y ), z );
    return sum * 0.2;
}

// rgb in linear light; alpha thins in rain
float3 ApplyParticleWeather( ParticleWeatherState w, float3 rgb, inout float alpha, float exposure )
{
    const float night = saturate( -w.sunHeight * 4.0 );   // same ramp as the sky's stars
    const float dusk = smoothstep( 0.2, 0.0, w.sunHeight ) * ( 1.0 - night );
    const float rain = saturate( w.rainFx ) * exposure;
    const float weather = max( rain, saturate( w.overcast ) * 0.65 * exposure );

    // Rain / overcast: colour drains toward the grey of the weather sky, and the haze dims the puff
    const float luma = dot( rgb, float3( 0.2126, 0.7152, 0.0722 ) );
    rgb = lerp( rgb, luma * w.tint, weather * 0.7 );
    rgb *= lerp( 1.0, 0.72, weather * ( 1.0 - night ) );
    alpha *= lerp( 1.0, 0.75, rain );   // rain beats smoke and mist down

    // Low sun (less of it under a grey sky), then night: moon and sky light only
    rgb *= lerp( float3( 1.0, 1.0, 1.0 ), float3( 1.0, 0.82, 0.64 ), dusk * 0.6 * exposure * ( 1.0 - weather ) );
    rgb *= lerp( float3( 1.0, 1.0, 1.0 ), float3( 0.28, 0.32, 0.40 ), night * exposure );
    return rgb;
}

#endif
