#pragma once
#include "pch.h"
#include "ConstantBufferStructs.h"
#include "WorldConverter.h"

struct AtmosphereSettings {
    float G;
    float Kr;
    float Km;
    float ESun;
    float InnerRadius;
    float OuterRadius;
    int Samples;
    float RayleightScaleDepth;
    float3 WaveLengths;
    XMFLOAT3 SpherePosition;
    float SphereOffsetY;
    XMFLOAT3 LightDirection;
    float SkyTimeScale;
};

enum ESkyTexture {
    ST_NewWorld,
    ST_OldWorld
};

/** Screen-space placement of the moon sprite (planets[1]), as the fixed-function sky would have drawn it.
    Backend-neutral: the caller resolves Texture to its own SRV/descriptor. Texture == nullptr means the moon
    is not visible this frame and nothing should be composited. See GSky::ResolveMoonSprite. */
struct MoonSpriteInfo {
    zCTexture* Texture = nullptr;
    float CenterPx[2] = { 0.0f, 0.0f };
    float HalfSizePx[2] = { 0.0f, 0.0f };
    float Color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    /** Radians, clockwise from screen-up - the moon's parallactic tilt. 0 at the zenith (tilt undefined). */
    float RotationAngle = 0.0f;
};

/** The moon as a light source. Direction is world space, toward the moon; zero when there is no outdoor sky. */
struct MoonLightInfo {
    XMFLOAT3 Direction = { 0.0f, 0.0f, 0.0f };
    float AboveHorizonFade = 0.0f;              // 0 below the horizon, 1 from ~14 degrees up
    XMFLOAT3 LightColor = { 0.0f, 0.0f, 0.0f }; // gamma-space direct moonlight, 0 unless the moon is the main light
    float GlintVisibility = 0.0f;               // strength of the moon's reflection on water
    float DiscVisibility = 0.0f;                // how visible the moon disc is in the sky, day or night
    XMFLOAT3 NightFill = { 0.0f, 0.0f, 0.0f };  // gamma-space outdoor night light + lightning flash
    XMFLOAT3 Tint = { 0.42f, 0.56f, 1.0f };     // LightColor = Tint * Intensity
    float Intensity = 0.0f;
    bool IsMainLight = false;                   // the moon drives the shadow cascades instead of the sun
};

/** Dynamic-weather internals for the dev ImGui column. See GSky::UpdateWeather. */
struct WeatherDebugInfo {
    bool Active = false;        // model running (setting on, outdoor scattering world)
    float DayCounter = 0.0f;    // Gothic's day number (own wrap count where the offset is unknown)
    int K = 0;                  // round( dayCounter + masterTime ): the calendar day
    float SeedTarget = 0.0f;    // seed target blended across the night
    float TextureBias = 0.0f;   // from the sky layer textures (+ WeatherBias)
    float RainRamp = 0.0f;
    float Raw = 0.0f;           // overcast before smoothing
    float Overcast = 0.0f;      // final, smoothed
};

/** Time-of-day colour grade (D3D12/Vulkan only; neutral on D3D11, indoors and with the setting at 0).
    Warm low sun at dawn and dusk, neutral midday, a cool blue hour after sunset. See GSky::UpdateTimeOfDayGrade. */
struct TimeOfDayGrade {
    XMFLOAT3 SunTint = { 1.0f, 1.0f, 1.0f };   // LINEAR multiplier on the sun's colour, max channel 1
    float SunIntensityScale = 1.0f;             // partly makes up the brightness a warm tint takes away
    XMFLOAT3 FogChroma = { 1.0f, 1.0f, 1.0f };  // gamma-space hue the haze moves toward, channel mean 1
    float FogWeight = 0.0f;                     // 0 = haze keeps the world's FogColorMod hue
    XMFLOAT3 SunGlow = { 0.0f, 0.0f, 0.0f };    // gamma-space haze glow around a low sun (premultiplied)
    float Kelvin = 6500.0f;                     // sun colour temperature before the strength blend (debug)
    float Strength = 0.0f;                      // effective strength after setting, weather and rain (debug)
    float SunHeight = 0.0f;                     // sine of the sun's elevation (debug)
    int DayKind = -1;                           // configured day kind in effect today, -1 = none (debug)
    float CustomWeight = 0.0f;                  // how much a configured tint window replaces the built-in hue
    XMFLOAT3 CustomColor = { 1.0f, 1.0f, 1.0f };// that window's colour, gamma space (debug)
    float CustomStrength = 1.0f;                // that window's strength (",S" after the colour)
    float NightTintWeight = 0.0f;               // how far moonlight, night fog and night clouds move toward CustomColor
    XMFLOAT3 SkyTransmittance = { 1.0f, 1.0f, 1.0f }; // sun light through the scattering sky, relative to a zenith sun (debug)
    float SkyHueWeight = 0.0f;                  // how much of the sun's hue comes from SkyTransmittance (debug)
    float SkyDim = 1.0f;                        // sun intensity factor from the extinction (debug)
    float GlazeLift = 0.0f;                     // sky coupling: how much the glaze follows the sun's azimuth, not its direction
    float GlazeGain = 1.0f;                     // sky coupling: glaze strength (mornings run a little stronger)
    float GlazeFloorStart = 2500.0f;            // sky coupling: distance where the glaze's haze floor starts
    float GlazeFloor = 0.3f;                    // sky coupling: that floor's coverage
    bool Active = false;
};

/** One "HHMM-HHMM=R,G,B" entry of a day kind in TimeOfDay.ini. Hours 0..24, End <= Start wraps past midnight. */
struct TimeOfDayTintWindow {
    float StartHour = 0.0f;
    float EndHour = 0.0f;
    XMFLOAT3 Color = { 1.0f, 1.0f, 1.0f };      // gamma space 0..1; only the hue is used
    float Strength = 1.0f;                      // 0..4, optional 4th value: how hard the hue is pushed
};

/** A day kind: the tint windows one in-game day follows. One kind is drawn per day, weighted. */
struct TimeOfDayDayKind {
    int Id = 0;
    float Weight = 1.0f;
    std::vector<TimeOfDayTintWindow> Windows;
};

class zCTexture;
class zCSkyLayer;
class zCSkyState;
class GMesh;
class D3D11Texture;
class GfxTexture;

class GSky {
public:
    GSky();
    ~GSky();

    /** Creates needed resources by the sky */
    XRESULT InitSky();

    /** Renders the sky */
    XRESULT RenderSky();

    /** Returns the sky-texture for the passed daytime (0..1) */
    void GetTextureOfDaytime( float time, D3D11Texture** t1, D3D11Texture** t2, float* factor );

    /** Returns the loaded sky-Dome */
    GMesh* GetSkyDome();

    /** Sets the current sky texture */
    void SetSkyTexture( ESkyTexture texture );

    void SetCustomCloudAndNightTexture( int idx, bool isNightTexture, bool isOldWorld );
    void SetCustomSkyTexture_ZenGin( bool isNightTexture, zCTexture* texture, bool isOldWorld );
    /** Points a script sky texture slot at `texture`, holding a reference on it and giving back the old one. */
    static void HoldZenTexture( zCTexture*& slot, zCTexture* texture );
    void SetCustomSkyWavelengths(float X, float Y, float Z);
    
    /** Returns the skyplane */
    MeshInfo* GetSkyPlane();

    /** Returns the cloud meshes */
    std::vector<GMesh*>& GetCloudMeshes();

    /** Returns the atmospheric parameters */
    AtmosphereConstantBuffer& GetAtmosphereCB() { return AtmosphereCB; }

    /** returns atmosphere settings */
    AtmosphereSettings& GetAtmoshpereSettings() { return Atmosphere; }

    /** Defaults of the sky values kept in the ini. WaveLengths comes from the sky texture, LightDirection from the sun. */
    void ResetSavedSettings();

    /** Returns the current sky-light color */
    float4 GetSkylightColor();

    /** Returns the cloud texture */
    D3D11Texture* GetCloudTexture();

    /** Returns the night texture */
    D3D11Texture* GetNightTexture();

    /** Backend-neutral form of the two accessors above — same resolution (a ZenGin override texture if a
        script set one and it is cached in, else our own loaded DDS), without the D3D11 downcast. The D3D12
        sky dome binds these and downcasts with D3D12Texture::From itself. */
    GfxTexture* GetCloudTextureGfx();
    GfxTexture* GetNightTextureGfx();

    /** Returns the current sun color */
    float3 GetSunColor();

    /** Where the moon should be composited this frame, in pixels of a `resolution`-sized backbuffer.
        Port of the planets[1] half of zCSkyControler_Outdoor::RenderPlanets - see GSky.cpp. Used by both
        backends' atmospheric-scattering sky, which draws no planets of its own. */
    MoonSpriteInfo ResolveMoonSprite( const INT2& resolution );

    /** Moon direction plus the light and water glint it gives at night. */
    MoonLightInfo GetMoonLight();

    /** Direction toward the shadow-casting light: the sun by day, the moon at night. */
    XMFLOAT3 GetMainLightDirection();

    /** True while the sun is above the horizon or the moon has taken over as the main light. */
    bool IsMainLightUp();

    /** Whether the low cloud passes run this frame (setting, outdoor world, not drowned by rain or fog). */
    bool AreLowCloudsVisible();

    /** Constants for Shaders/include/LowClouds.hlsl, shared by both backends. */
    void FillLowCloudConstants( LowCloudConstantBuffer& cb );

    /** Per-frame dynamic-weather step (called at the start of RenderSky). Overcast stays 0 with scattering
        off, indoors or WeatherEnabled false. */
    void UpdateWeather();

    /** 0 = clear, 1 = fully overcast; smoothed over real time. */
    float GetOvercast() const { return Overcast; }

    /** Subtle cloud tint, (1,1,1) = neutral, at most +-10% per channel. */
    XMFLOAT3 GetWeatherTint() const { return WeatherTint; }

    /** Weight for the RainSunLightStrength lerps: max( min( 1, rain * 2 ), 0.7 * overcast ). */
    float GetSunDimWeight( float rainWeight ) const;

    /** fogColorMod desaturated toward its luminance and darkened (up to 35%) by the overcast. */
    XMFLOAT3 GetWeatherFogColorMod( const XMFLOAT3& fogColorMod ) const;

    /** GetWeatherFogColorMod, then moved toward this frame's time-of-day haze hue (D3D12/Vulkan). */
    XMFLOAT3 GetGradedFogColorMod( const XMFLOAT3& fogColorMod ) const;

    /** Gamma-space sun colour with this frame's time-of-day tint (D3D12/Vulkan; unchanged elsewhere). */
    XMFLOAT3 GradeSunColor( const XMFLOAT3& sunColorSrgb ) const;

    /** A night colour (moonlight, night fog, night clouds) moved toward a configured day kind's window colour,
        brightness kept. Unchanged without an active window. */
    XMFLOAT3 GradeNightColor( const XMFLOAT3& colorSrgb ) const;

    /** Linear colour of sunlight after crossing the scattering atmosphere toward the sun (the same optical depth the
        sky dome's in-scatter uses), divided by that of a sun at the zenith so midday stays SunLightColor.
        extinction multiplies the air mass. */
    XMFLOAT3 ComputeSunTransmittance( float sunHeight, float extinction ) const;

    /** 0..1: how far the sun, haze, sky light and water follow the scattering sky this frame (SkyCoupling).
        0 on D3D11, indoors and with the atmospheric-scattering sky off. Set in UpdateTimeOfDayGrade. */
    float GetSkyCoupling() const { return SkyCouplingWeight; }

    /** CPU port of the dome's AC_ScatterSkyDirection (Shaders/D3D12/include/AtmosphericScattering.hlsl), times
        the 2.0 Sky.hlsl applies: linear sky radiance seen along dir, before clouds and stars. */
    XMFLOAT3 EvaluateSkyRadiance( const XMFLOAT3& dir, float mieG ) const;

    /** Mean colour (and its luminance) of the clear dome just above the horizon, all around (EvaluateSkyRadiance,
        haze Mie g). The sky-coupled haze is modulated by the dome in the view direction relative to this. */
    float GetSkyHorizonLuma() const { return SkyHorizonLuma; }
    XMFLOAT3 GetSkyHorizonColor() const { return SkyHorizonColor; }

    /** Softened Mie asymmetry for haze and sky light: the dome's own g is the sun disc, far too tight for air. */
    static constexpr float kHazeMieG = 0.75f;

    /** Per-frame time-of-day colour grade (called at the end of RenderSky). */
    void UpdateTimeOfDayGrade();
    const TimeOfDayGrade& GetTimeOfDayGrade() const { return ToDGrade; }

    /** Loads the configured day kinds for a world from the first ini in iniPaths that has a [worldName] or
        [DEFAULT] section (format: see GSky.cpp). Clears them when none does. */
    void LoadTimeOfDayTints( const std::string& worldName, const std::vector<std::string>& iniPaths );

    /** Forces a configured day kind by id (scripts, debugging); -1 = drawn per day again. */
    void SetDayKindOverride( int id ) { DayKindOverride = id; }
    int GetDayKindOverride() const { return DayKindOverride; }
    const std::vector<TimeOfDayDayKind>& GetDayKinds() const { return DayKinds; }
    const std::string& GetDayKindSource() const { return DayKindSource; }

    /** Weight (0.3 * overcast) for lerping the fog density toward the rain fog density. */
    float GetWeatherFogDensityWeight() const { return 0.3f * Overcast; }

    WeatherDebugInfo GetWeatherDebug() const { return WeatherDebug; }
    bool IsWeatherActive() const { return WeatherDebug.Active; }

    /** Tunables; the settings layer wires them up. Override < 0 = off, otherwise it replaces the
        seed+bias overcast (rain still raises it). */
    void SetWeatherEnabled( bool enabled ) { WeatherEnabled = enabled; }
    void SetWeatherVariety( float variety ) { WeatherVariety = std::clamp( variety, 0.0f, 1.0f ); }
    void SetWeatherBias( float bias ) { WeatherBias = std::clamp( bias, -1.0f, 1.0f ); }
    void SetWeatherOverride( float overcast ) { WeatherOverride = overcast; }

    bool WeatherEnabled = true;
    float WeatherVariety = 1.0f;
    float WeatherBias = 0.0f;
    float WeatherOverride = -1.0f;

protected:
    /** Loads the sky textures */
    XRESULT LoadSkyResources();

    /** Adds a sky texture. Sky textures must be in order to make the daytime work */
    XRESULT AddSkyTexture( const std::string& file );

    /** Sky mesh */
    std::unique_ptr<GMesh> SkyDome;

    /** Skyplane */
    std::unique_ptr<MeshInfo> SkyPlane;

    /** Sky textures by time:
        1=0	0.25	0.5	  0.75	  1=0
        Day	Evening	Night Morning Day
    */
    std::vector<GfxTexture*> SkyTextures;

    std::unique_ptr<GfxTexture> CloudTexture;
    std::unique_ptr<GfxTexture> NightTexture;

    zCTexture* CloudTexture_Zen = nullptr;
    zCTexture* NightTexture_Zen = nullptr;

    std::unique_ptr<D3D11VertexBuffer> SkyPlaneVertexBuffer;
    ExVertexStruct SkyPlaneVertices[6];

    /** Atmospheric variables */
    AtmosphereConstantBuffer AtmosphereCB;
    AtmosphereSettings Atmosphere;

    /** Dynamic weather state */
    float Overcast = 0.0f;
    XMFLOAT3 WeatherTint = XMFLOAT3( 1, 1, 1 );
    WeatherDebugInfo WeatherDebug;
    TimeOfDayGrade ToDGrade;
    float SkyCouplingWeight = 0.0f;
    float SkyHorizonLuma = 0.0f;
    XMFLOAT3 SkyHorizonColor = { 0.0f, 0.0f, 0.0f };
    std::vector<TimeOfDayDayKind> DayKinds;
    std::string DayKindSource;          // "file [section]" the day kinds came from, empty = none
    float DayKindFadeHours = 0.5f;
    uint32_t DayKindSeed = 0;           // per world, so two worlds don't share a calendar
    int DayKindOverride = -1;
    float DayKindLastMaster = 0.0f;
    int DayKindLocalDays = 0;           // own wrap count for builds without a dayCounter offset

    /** The day kind drawn for a calendar day (or the forced one), nullptr if none. */
    const TimeOfDayDayKind* GetDayKindForDay( int day ) const;

    /** Blend of the configured windows at this hour: colour (gamma) out, weight 0..1 returned. */
    float EvaluateDayKindTint( float hour, int day, XMFLOAT3& color, float& strength, int& kindId ) const;
    bool WeatherSmoothingValid = false;
    int64_t WeatherLastTickNs = 0;
    float WeatherLastMaster = 0.0f;
    int WeatherLocalDays = 0;           // own wrap count for builds without a dayCounter offset
    float WeatherTexBias = 0.0f;        // last valid bias from the sky textures
    XMFLOAT3 WeatherTexTint = XMFLOAT3( 1, 1, 1 );
    const zCTexture* WeatherKeyTex[2] = {};
    int WeatherKeyAlpha = -1;
    int WeatherRetryFrames = 0;
    const zCTexture* WeatherCacheInTried[4] = {};
};
