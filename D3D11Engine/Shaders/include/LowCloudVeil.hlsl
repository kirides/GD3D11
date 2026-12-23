#ifndef LOW_CLOUD_VEIL_HLSL
#define LOW_CLOUD_VEIL_HLSL

// How much of the low cloud layer reaches the screen: rain dissolves it, and the rain and night veil pulls it toward the
// scene behind. Scales premultiplied colour and alpha alike. rain = GetRainFXWeight, sunHeight = AC_LightPos.y.
float LowCloudWeatherScale( float rain, float sunHeight )
{
    rain = saturate( rain );
    float nightBlend = smoothstep( 0.0f, 1.0f, saturate( -sunHeight * 4.0f ) );
    float veil = saturate( rain * lerp( 0.050f, 0.22f, nightBlend ) + ( 1.0f - rain ) * nightBlend * 0.12f );
    return ( 1.0f - smoothstep( 0.18f, 0.88f, rain ) )
         * ( 1.0f - veil * lerp( 0.08f, 0.22f, nightBlend ) )
         * ( 1.0f - veil * lerp( 0.65f, 1.0f, nightBlend ) );
}

#endif
