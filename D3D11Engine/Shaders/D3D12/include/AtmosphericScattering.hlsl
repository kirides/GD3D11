// Atmospheric scattering — D3D12 port of Shaders/AtmosphericScattering.h.
//
// The D3D11 header can't be included verbatim here: it is FXC/SM5 source that pins the Atmosphere cbuffer to
// b1 of the deferred-lighting root layout. This copy keeps the AtmosphereConstantBuffer layout, which is
// filled CPU-side straight from GSky::GetAtmosphereCB() — the same struct D3D11 uploads
// (ConstantBufferStructs.h AtmosphereConstantBuffer), so the field order must stay in lockstep with it.
//
// Two halves, both used:
//   * ApplyAtmosphericScatteringGround — the 1-sample per-fragment ground term (height-fog composition,
//     water, wetness, PBR ambient).
//   * ApplyAtmosphericScatteringSky / ...Outer — the AC_nSamples ray-march a viewer looking UP sees, i.e.
//     the sky dome itself (Shaders/D3D12/Sky.hlsl, D3D12GraphicsEngine::DrawAtmosphereSkyDome). Ported
//     verbatim from the D3D11 header so the two backends' skies match; the Sky/Outer split is which side of
//     AC_OuterRadius the camera is on, exactly as D3D11 picks PS_Atmosphere vs PS_AtmosphereOuter.
//
// GSky::RenderSky() computes the AC_* constants every frame regardless of who draws the sky.
#ifndef D3D12_ATMOSPHERIC_SCATTERING_HLSL
#define D3D12_ATMOSPHERIC_SCATTERING_HLSL

static const float NIGHT_BRIGHTNESS = 2.0f;

#define ATMOSPHERE_FIELDS \
    float AC_Kr4PI; float AC_Km4PI; float AC_g; float AC_KrESun; \
    float AC_KmESun; float AC_InnerRadius; float AC_OuterRadius; float AC_Scale; \
    float3 AC_Wavelength; float AC_RayleighScaleDepth; \
    float AC_RayleighOverScaleDepth; int AC_nSamples; float AC_fSamples; float AC_CameraHeight; \
    float3 AC_CameraPos; float AC_Time; float3 AC_LightPos; float AC_SceneWettness; \
    float3 AC_SpherePosition; float AC_RainFXWeight; \
    float4 AC_Weather;

// ATMOSPHERE_BINDLESS: no b1 cbuffer; the includer passes AtmosphereData (e.g. from a heap CBV) to every function.
struct AtmosphereData { ATMOSPHERE_FIELDS };
#if !ATMOSPHERE_BINDLESS
cbuffer Atmosphere : register( b1 ) { ATMOSPHERE_FIELDS };

AtmosphereData GetAtmosphere()
{
    AtmosphereData a;
    a.AC_Kr4PI = AC_Kr4PI;
    a.AC_Km4PI = AC_Km4PI;
    a.AC_g = AC_g;
    a.AC_KrESun = AC_KrESun;
    a.AC_KmESun = AC_KmESun;
    a.AC_InnerRadius = AC_InnerRadius;
    a.AC_OuterRadius = AC_OuterRadius;
    a.AC_Scale = AC_Scale;
    a.AC_Wavelength = AC_Wavelength;
    a.AC_RayleighScaleDepth = AC_RayleighScaleDepth;
    a.AC_RayleighOverScaleDepth = AC_RayleighOverScaleDepth;
    a.AC_nSamples = AC_nSamples;
    a.AC_fSamples = AC_fSamples;
    a.AC_CameraHeight = AC_CameraHeight;
    a.AC_CameraPos = AC_CameraPos;
    a.AC_Time = AC_Time;
    a.AC_LightPos = AC_LightPos;
    a.AC_SceneWettness = AC_SceneWettness;
    a.AC_SpherePosition = AC_SpherePosition;
    a.AC_RainFXWeight = AC_RainFXWeight;
    a.AC_Weather = AC_Weather;
    return a;
}
#endif

// 1 / wavelength^4 by multiplies: pow() costs a log and an exp per channel
float3 AC_InvWavelength4( AtmosphereData a )
{
    float3 w2 = a.AC_Wavelength * a.AC_Wavelength;
    return 1.0f / ( w2 * w2 );
}

// The scale equation calculated by Vernier's Graphical Analysis
float AC_Escale( AtmosphereData a, float fCos )
{
    float x = 1.0 - fCos;
    return a.AC_RayleighScaleDepth * exp( -0.00287 + x * ( 0.459 + x * ( 3.83 + x * ( -6.80 + x * 5.25 ) ) ) );
}

float3 ApplyAtmosphericScatteringGround( AtmosphereData a, float3 worldPosition, float3 in_color, bool applyNightshade = true )
{
    float3 camPos = a.AC_CameraPos;
    float3 v3Pos = worldPosition - a.AC_SpherePosition;
    float3 v3Ray = v3Pos - camPos;

    float nightWeight = saturate( ( ( -a.AC_LightPos.y ) + 0.2f ) * 10.0f );

    float innerRadius = a.AC_InnerRadius;

    const int iSamples = 1;
    const int fSamples = iSamples;

    // Get the ray from the camera to the vertex, and its length (which is the far point of the ray passing through the atmosphere)
    float fFar = length( v3Ray );
    v3Ray /= fFar;

    // Calculate the ray's starting position, then calculate its scattering offset
    float3 v3Start = camPos;
    // Optical depth at the camera: OverScaleDepth * (inner - height), as in the sky path and the loop below. Dividing by
    // ScaleDepth alone (O'Neil's sample units, where Scale = 1) gives exp(-huge) = 0 at this pipeline's radii, so the
    // camera-to-space optical depth was never subtracted and the ground/fog colour was over-attenuated.
    float fDepth = exp( a.AC_RayleighOverScaleDepth * ( innerRadius - a.AC_CameraHeight ) );
    float fCameraAngle = max( 1.0f, dot( -v3Ray, v3Pos ) / length( v3Pos ) );
    float fLightAngle = dot( a.AC_LightPos, v3Pos ) / length( v3Pos );
    float fCameraScale = AC_Escale( a, fCameraAngle );
    float fLightScale = AC_Escale( a, fLightAngle );
    float fCameraOffset = fDepth * fCameraScale;
    float fTemp = ( fLightScale + fCameraScale );

    // Initialize the scattering loop variables
    float fSampleLength = fFar / fSamples;
    float fScaledLength = fSampleLength * a.AC_Scale;
    float3 v3SampleRay = v3Ray * fSampleLength;
    float3 v3SamplePoint = v3Start + v3SampleRay * 0.5;

    float3 vInvWavelength = AC_InvWavelength4( a );

    // Now loop through the sample rays
    float3 v3FrontColor = float3( 0.0, 0.0, 0.0 );
    float3 v3Attenuate;
    for ( int i = 0; i < iSamples; i++ )
    {
        float fHeight = length( v3SamplePoint );
        float fDepth = exp( a.AC_RayleighOverScaleDepth * ( innerRadius - fHeight ) );
        float fScatter = fDepth * fTemp - fCameraOffset;
        v3Attenuate = exp( -fScatter * ( vInvWavelength * a.AC_Kr4PI + a.AC_Km4PI ) );
        v3FrontColor += v3Attenuate * ( fDepth * fScaledLength );
        v3SamplePoint += v3SampleRay;
    }

    // Shut off blue tint of geometry when raining
    v3FrontColor = lerp( v3FrontColor, 0.0f, a.AC_SceneWettness );

    // Finally, scale the Mie and Rayleigh colors and set up the varying variables for the pixel shader
    float3 c0 = v3FrontColor * ( vInvWavelength * a.AC_KrESun + a.AC_KmESun );
    float3 c1 = v3Attenuate;

    float3 dayColor = c0 + in_color * c1;
    float3 nightColor = float3( 0.20, 0.20, 0.4 ) * NIGHT_BRIGHTNESS;
    nightColor = lerp( nightColor, float3( 0.24, 0.24, 0.24 ) * NIGHT_BRIGHTNESS * 0.6f, a.AC_SceneWettness ); // Grey fog when raining
    float3 outColor;

    if ( applyNightshade )
        outColor = dayColor + in_color * nightColor * nightWeight;
    else
        outColor = dayColor + nightColor * nightWeight;

    return outColor;
}

// Time-of-day haze glow toward a low sun (GSky::UpdateTimeOfDayGrade's SunGlow, 0 = off): a broad forward-
// scattering lobe plus a tighter halo, both in gamma space, added to the fog colour before it is composited.
float3 TimeOfDaySunGlow( float3 glow, float3 sunDir, float3 viewVec )
{
    [branch]
    if ( max( glow.r, max( glow.g, glow.b ) ) <= 0.0 )
        return 0.0;
    float mu = saturate( dot( normalize( viewVec ), sunDir ) );
    float mu2 = mu * mu, mu4 = mu2 * mu2, mu8 = mu4 * mu4;
    return glow * ( 0.55 * mu4 + 0.9 * mu8 * mu8 * mu8 );
}

// Golden glaze: the low sun's glow as light ADDED over the scene (sky coupling), so thin haze in front of dark trees
// reads golden rather than khaki. sunGlow = TimeOfDaySunGlow toward viewVec, fogAlpha = the fog's coverage there.
float3 HazeGlaze( float3 sunGlow, float3 glow, float4 glazeParams, float skyCouple, float3 sunDir, float3 viewVec, float fogAlpha, float skyVis )
{
    // The coverage floor fades in with distance, so near trees and roofs in front of the sun are not painted orange
    const float cover = max( fogAlpha, glazeParams.w * smoothstep( glazeParams.z, glazeParams.z + 9500.0, length( viewVec ) ) );
    // A higher sun (07:00) still lights the haze band along the horizon under it: there the lobe follows the
    // sun's azimuth, fading out upward so it does not stand in the sky as a column.
    float3 light = sunGlow;
    [branch] if ( glazeParams.x > 0.0 )
    {
        const float3 flatSun = float3( sunDir.x, 0.0, sunDir.z );
        const float3 flatView = float3( viewVec.x, 0.0, viewVec.z );
        [branch] if ( dot( flatSun, flatSun ) > 1e-6 && dot( flatView, flatView ) > 1e-6 )
        {
            const float3 azGlow = TimeOfDaySunGlow( glow, normalize( flatSun ), flatView ) * skyVis;
            const float band = 1.0 - smoothstep( 0.0, 0.25, normalize( viewVec ).y );
            light = max( sunGlow, azGlow * ( glazeParams.x * band ) );
        }
    }
    return light * ( skyCouple * glazeParams.y * 0.8 ) * cover;
}

// --- Sky-dome half (Shaders/D3D12/Sky.hlsl) -------------------------------------------------------------
// Ported verbatim from Shaders/AtmosphericScattering.h. Only the helpers the two dome functions need are
// copied; the ground term above uses AC_Escale only.

// Calculates the Mie phase function
float AC_getMiePhase( float fCos, float fCos2, float g, float g2 )
{
    float d = abs( 1.0 + g2 - 2.0 * g * fCos );
    return 1.5 * ( ( 1.0 - g2 ) / ( 2.0 + g2 ) ) * ( 1.0 + fCos2 ) / ( d * sqrt( d ) );   // d^1.5 without pow
}

// Calculates the Rayleigh phase function
float AC_getRayleighPhase( float fCos2 )
{
    return 0.75 + 0.75 * fCos2;
}

// Returns the near intersection point of a line and a sphere
float AC_getNearIntersection( float3 v3Pos, float3 v3Ray, float fDistance2, float fRadius2 )
{
    float B = 2.0 * dot( v3Pos, v3Ray );
    float C = fDistance2 - fRadius2;
    float fDet = max( 0.0, B * B - 4.0 * C );
    return 0.5 * ( -B - sqrt( fDet ) );
}

// Camera INSIDE the atmosphere shell — the normal in-game case (a.AC_CameraHeight < a.AC_OuterRadius).
// vPos = the point on the shell relative to a.AC_SpherePosition; mieG = the Mie asymmetry (a.AC_g for the dome).
float3 AC_ScatterSkyShell( AtmosphereData a, float3 vPos, float mieG )
{
    float3 camPos = a.AC_CameraPos;
    float3 vRay = vPos - camPos;

    float fFar = length( vRay );
    vRay /= fFar;
	
	if ( vRay.y < -0.26f ) return 0.0f; // out of visible range, likely.

    // Calculate the ray's starting position, then calculate its scattering offset
    float3 vStart = camPos;

    float fHeight = length( vStart );
    float fDepth = exp( a.AC_RayleighOverScaleDepth * ( a.AC_InnerRadius - a.AC_CameraHeight ) );
    float fStartAngle = dot( vRay, vStart ) / fHeight;
    float fStartOffset = fDepth * AC_Escale( a, fStartAngle );

    // Initialize the scattering loop variables
    float fSampleLength = fFar / a.AC_fSamples;
    float fScaledLength = fSampleLength * a.AC_Scale;
    float3 vSampleRay = vRay * fSampleLength;
    float3 vSamplePoint = vStart + vSampleRay * 0.5;

    float3 vInvWavelength = AC_InvWavelength4( a );

    // Now loop through the sample rays
    float3 vFrontColor = float3( 0.0, 0.0, 0.0 );
    const float3 vExtinction = vInvWavelength * a.AC_Kr4PI + a.AC_Km4PI;
    for ( int i = 0; i < a.AC_nSamples; i++ )
    {
        float fSampleHeight = length( vSamplePoint );
        float fInvHeight = 1.0f / fSampleHeight;
        float fSampleDepth = exp( a.AC_RayleighOverScaleDepth * ( a.AC_InnerRadius - fSampleHeight ) );
        float fLightAngle = dot( a.AC_LightPos, vSamplePoint ) * fInvHeight;
        float fCameraAngle = dot( vRay, vSamplePoint ) * fInvHeight;
        float fScatter = ( fStartOffset + fSampleDepth * ( AC_Escale( a, fLightAngle ) - AC_Escale( a, fCameraAngle ) ) );

        // Rays below the horizon can give a negative optical depth (gain up to 1e6): keep transmittance <= 1
        float3 vAttenuate = exp( -max( fScatter, 0.0f ) * vExtinction );

        vFrontColor += vAttenuate * ( fSampleDepth * fScaledLength );
        vSamplePoint += vSampleRay;
    }

    // Finally, scale the Mie and Rayleigh colors
    float3 c0 = vFrontColor * ( vInvWavelength * a.AC_KrESun );
    float3 c1 = vFrontColor * a.AC_KmESun;

    float3 vDirection = camPos - vPos;

    float fCos = dot( a.AC_LightPos, vDirection ) / length( vDirection );
    float fCos2 = fCos * fCos;

    return AC_getRayleighPhase( fCos2 ) * c0 + AC_getMiePhase( fCos, fCos2, mieG, mieG * mieG ) * c1 * 2.0f;
}

// 1 above the horizon, 0 below about -15 deg; the dome's lower half only shows through holes in the world.
float AC_SkyHorizonFade( AtmosphereData a, float3 worldPosition )
{
    float3 dir = normalize( worldPosition - a.AC_SpherePosition - a.AC_CameraPos );
    return smoothstep( -0.26f, -0.035f, dir.y );
}

float3 ApplyAtmosphericScatteringSky( AtmosphereData a, float3 worldPosition )
{
    return AC_ScatterSkyShell( a, worldPosition - a.AC_SpherePosition, a.AC_g );
}

// The dome's radiance seen from the camera along `dir` (the far hit of the view ray with the outer shell).
float3 AC_ScatterSkyDirection( AtmosphereData a, float3 dir, float mieG )
{
    float b = dot( a.AC_CameraPos, dir );
    float c = dot( a.AC_CameraPos, a.AC_CameraPos ) - a.AC_OuterRadius * a.AC_OuterRadius;
    float t = -b + sqrt( max( b * b - c, 0.0 ) );
    return AC_ScatterSkyShell( a, a.AC_CameraPos + dir * t, mieG );
}

// Sky-coupled haze (GSky::GetSkyCoupling, D3D12 height fog and transparency fog). The haze keeps its tuned colour
// (world fog, time of day, day kinds) and the dome only modulates it by direction: the dome's radiance just above
// the horizon in the view direction, relative to its mean all around. So the haze glows toward a low sun, sinks
// and shifts hue away from it, and follows the sky the dome draws without taking over its (much bluer, paler)
// colour. Fades out below the horizon, where the night fog takes over.
//   skyHaze:    x = weight (0 = off), y = Mie g, z = 1 / mean horizon luma, w = asuint: SkyHazeLut.hlsl's table
//               (0xFFFFFFFF = none, no coupling)

// The dome's luma per upper-hemisphere direction lives in a SKY_HAZE_LUT_SIZE^2 hemi-octahedral table, baked once
// a frame (SkyHazeLut.hlsl). Only the direction matters, so `d` need not be normalised.
#define SKY_HAZE_LUT_SIZE 64
float2 SkyHazeLutUV( float3 d )
{
    float2 p = d.xz / ( abs( d.x ) + abs( d.y ) + abs( d.z ) );
    return float2( p.x + p.y, p.x - p.y ) * 0.5 + 0.5;
}
float3 SkyHazeLutDir( float2 uv )   // inverse of SkyHazeLutUV, normalised
{
    float2 q = uv * 2.0 - 1.0;
    float2 p = float2( q.x + q.y, q.x - q.y ) * 0.5;
    return normalize( float3( p.x, 1.0 - abs( p.x ) - abs( p.y ), p.y ) );
}
// Same direction rule as the march used: below 2.3 degrees the sky above the horizon stands in
float3 SkyHazeDir( float3 viewVec ) { return float3( viewVec.x, max( viewVec.y, 0.04 * length( viewVec ) ), viewVec.z ); }

float SkyHazeLutLuma( uint lut, float3 dir )
{
    Texture2D<float> t = GD_HEAP( lut );
    float2 st = SkyHazeLutUV( dir ) * SKY_HAZE_LUT_SIZE - 0.5;   // bilinear by hand: no sampler every includer has
    float2 f = frac( st );
    int2 a = clamp( int2( floor( st ) ), 0, SKY_HAZE_LUT_SIZE - 1 );
    int2 b = min( a + 1, SKY_HAZE_LUT_SIZE - 1 );
    float top = lerp( t.Load( int3( a.x, a.y, 0 ) ), t.Load( int3( b.x, a.y, 0 ) ), f.x );
    float bottom = lerp( t.Load( int3( a.x, b.y, 0 ) ), t.Load( int3( b.x, b.y, 0 ) ), f.x );
    return lerp( top, bottom, f.y );
}

float3 SkyCoupledHaze( AtmosphereData a, float3 fogRgb, float3 viewVec, float4 skyHaze, float openSky )
{
    const uint lut = asuint( skyHaze.w );
    [branch]
    if ( skyHaze.x <= 0.0 || lut == 0xFFFFFFFFu )
        return fogRgb;
    float w = skyHaze.x * smoothstep( -0.06, 0.06, a.AC_LightPos.y ) * openSky;
    [branch]
    if ( w <= 0.001 )
        return fogRgb;

    // Brightness only: the dome's hue away from the sun is a grey-green that dulled the graded dusk haze. Toward
    // the sun the haze may glow up to 2x (forward scattering); away from it it only sinks a little.
    float brightness = clamp( SkyHazeLutLuma( lut, SkyHazeDir( viewVec ) ) * skyHaze.z, 0.95, 2.0 );
    // The glow keeps the haze's own (graded, warm at dusk) hue, pushed a little toward its brightest channel
    float3 glowHue = fogRgb / max( max( fogRgb.r, max( fogRgb.g, fogRgb.b ) ), 1e-4 );
    float3 lit = fogRgb * lerp( 1.0, brightness, lerp( 0.6, 1.0, glowHue ) );
    return lerp( fogRgb, saturate( lit ), w );
}

// Camera OUTSIDE the atmosphere shell. Differs from the above by starting the march at the ray's entry point
// into the shell (AC_getNearIntersection) rather than at the camera, and by the 2.0 factor moving from the
// Mie term onto the Rayleigh one — kept exactly as the D3D11 shader has it.
float3 ApplyAtmosphericScatteringOuter( AtmosphereData a, float3 worldPosition )
{
    float3 camPos = a.AC_CameraPos;
    float3 vPos = worldPosition - a.AC_SpherePosition;
    float3 vRay = vPos - camPos;

    float fFar = length( vRay );
    vRay /= fFar;

    // Calculate the closest intersection of the ray with the outer atmosphere
    float fNear = AC_getNearIntersection( camPos, vRay, a.AC_CameraHeight * a.AC_CameraHeight, a.AC_OuterRadius * a.AC_OuterRadius );

    // Calculate the ray's starting position, then calculate its scattering offset
    float3 vStart = camPos + vRay * fNear;
    fFar -= fNear;

    float fStartAngle = dot( vRay, vStart ) / a.AC_OuterRadius;
    float fStartDepth = exp( -1.0 / a.AC_RayleighScaleDepth );
    float fStartOffset = fStartDepth * AC_Escale( a, fStartAngle );

    // Initialize the scattering loop variables
    float fSampleLength = fFar / a.AC_fSamples;
    float fScaledLength = fSampleLength * a.AC_Scale;
    float3 vSampleRay = vRay * fSampleLength;
    float3 vSamplePoint = vStart + vSampleRay * 0.5;

    float3 vInvWavelength = AC_InvWavelength4( a );

    // Now loop through the sample rays
    float3 vFrontColor = float3( 0.0, 0.0, 0.0 );
    const float3 vExtinction = vInvWavelength * a.AC_Kr4PI + a.AC_Km4PI;
    for ( int i = 0; i < a.AC_nSamples; i++ )
    {
        float fSampleHeight = length( vSamplePoint );
        float fInvHeight = 1.0f / fSampleHeight;
        float fSampleDepth = exp( a.AC_RayleighOverScaleDepth * ( a.AC_InnerRadius - fSampleHeight ) );
        float fLightAngle = dot( a.AC_LightPos, vSamplePoint ) * fInvHeight;
        float fCameraAngle = dot( vRay, vSamplePoint ) * fInvHeight;
        float fScatter = ( fStartOffset + fSampleDepth * ( AC_Escale( a, fLightAngle ) - AC_Escale( a, fCameraAngle ) ) );

        // Rays below the horizon can give a negative optical depth (gain up to 1e6): keep transmittance <= 1
        float3 vAttenuate = exp( -max( fScatter, 0.0f ) * vExtinction );

        vFrontColor += vAttenuate * ( fSampleDepth * fScaledLength );
        vSamplePoint += vSampleRay;
    }

    float3 c0 = vFrontColor * ( vInvWavelength * a.AC_KrESun ) * 2.0f;
    float3 c1 = vFrontColor * a.AC_KmESun;

    float3 vDirection = camPos - vPos;

    float fCos = dot( a.AC_LightPos, vDirection ) / length( vDirection );
    float fCos2 = fCos * fCos;

    return AC_getRayleighPhase( fCos2 ) * c0 + AC_getMiePhase( fCos, fCos2, a.AC_g, a.AC_g * a.AC_g ) * c1;
}

#endif
