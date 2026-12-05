#pragma once

// FFT ocean spectrum (Tessendorf; JONSWAP + Hasselmann spreading after Horvath 2015) and cascade layout.
// CPU side of OceanFFT.hlsl: keep both in step. SI units (metres, seconds); Gothic's world unit is the centimetre.

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace OceanFFT {

inline constexpr double Gravity = 9.81;        // m / s^2
inline constexpr float UnitsPerMetre = 100.0f; // Gothic world units are centimetres
inline constexpr float RepeatTime = 256.0f;    // s: the dispersion is quantised so the animation loops
inline constexpr int MaxCascades = 4;

// The coast swell (include/WaterSurf.hlsl, ShoreField::SwellAt) runs on an accumulated phase, not on time / period: its period
// follows the swell height, and with time / period every change of the height would jump the waves by time * d(1 / period),
// hundreds of cycles into a session. The phase wraps after this many cycles; the shaders hash the wave index modulo it and
// the wave sets turn a whole number of times per wrap, so the wrap is seamless. Keep SWELL_PHASE_WRAP in WaterSurf.hlsl in step.
inline constexpr int SwellPhaseWrap = 4096;
inline constexpr float SwellSetRate = 6.2831853f * 769.0f / SwellPhaseWrap;   // rad per cycle, ~1.18
/** Seconds between two coast swell crests for a swell height (world units). The CPU twin of WaterSurfAt's period. */
inline float SwellPeriod( float swellHeight ) { return 7.0f * std::max( 900.0f, swellHeight * 12.0f ) / 900.0f; }

struct SeaState {
    float windSpeed = 8.0f;      // U10, m / s
    float fetch = 60000.0f;      // m
    float windAngle = 0.0f;      // rad, direction the wind blows towards (world xz: x = cos, z = sin)
    float spreadXi = 0.2f;       // Horvath's swell parameter of the wind sea
    float swellHeight = 1.0f;    // significant wave height of the swell, m
    float swellPeriod = 12.0f;   // s
    float swellAngle = 0.4f;     // rad
    float swellSpread = 60.0f;   // Hasselmann exponent (large = narrow)
    float choppiness = 0.9f;     // horizontal displacement scale (lambda)
    float scale = 1.0f;          // amplitude multiplier
};

// 0 calm, 1 moderate, 2 rough, 3 storm (in-between values interpolate); windAngle and scale are the caller's
SeaState SeaStateForLevel( float level );

// Everything the spectrum shader needs for a sea state
struct SpectrumParams {
    float windAlpha = 0.0f, windOmegaP = 0.0f, windGamma = 3.3f, windSpeed = 0.0f;
    float windAngle = 0.0f, spreadXi = 0.0f;
    float swellAlpha = 0.0f, swellOmegaP = 0.0f, swellAngle = 0.0f, swellSpread = 0.0f;
    float shortWaveCut = 0.01f;  // m: exp(-(k l)^2) damps the smallest ripples
};
SpectrumParams MakeSpectrumParams( const SeaState& s );

// Directional spectrum S(k) [m^4] at wave vector (kx, kz) [rad / m]
double SpectrumK( double kx, double kz, const SpectrumParams& p );

struct Cascade {
    float length = 0.0f;     // tile size, m
    float kLow = 0.0f;       // |k| band [kLow, kHigh) in rad / m
    float kHigh = 0.0f;
    float heightVar = 0.0f;  // m^2
    float slopeVar = 0.0f;
};
struct Cascades {
    int size = 256;  // N x N per cascade
    int count = 4;
    std::array<Cascade, MaxCascades> c{};
};

// quality 0 low (3 x 128), 1 medium (4 x 256), 2 high (4 x 512); non-commensurate tiles, disjoint k bands
Cascades CascadesFor( int quality );
// fills heightVar / slopeVar of each cascade for a sea state (coarse 64^2 sampling of the band)
void CascadeStats( Cascades& cs, const SpectrumParams& p );

/** CPU mirror of the simulated sea for gameplay (swimming, floating plants), and the one clock + sea state the GPU simulation
    of every backend follows. Only the long cascades are summed (a few hundred modes): the short ripples do not move a body.
    Refresh() once per frame from the main thread; it is cheap when nothing changed. */
class Surface {
public:
    /** simulation: 0 off, 1..3 low..high; maxQuality caps the tier (D3D11 1). windAngle in degrees. */
    void Refresh( int simulation, float seaState, float windAngleDeg, float waveScale, float choppiness, int maxQuality );

    bool Active() const { return m_Active; }
    int Quality() const { return m_Quality; }
    uint32_t Generation() const { return m_Generation; }   // bumps when the spectrum (h0) has to be rebuilt
    const SeaState& Sea() const { return m_Sea; }
    const SpectrumParams& Params() const { return m_Params; }
    const Cascades& GetCascades() const { return m_Cascades; }
    double Seconds() const { return m_Seconds; }            // game time (zCTimer): stops while paused, follows the time scale
    float WrappedSeconds() const { return m_Wrapped; }      // modulo RepeatTime, what the shaders use

    /** Rotation of the whole sea (radians), so the wind direction can drift without rebuilding the spectrum. */
    void SetWindDrift( float radians ) { m_Drift = radians; }
    float WindDrift() const { return m_Drift; }
    /** Sea state the weather asks for (rain 2, thunderstorm 3); Refresh uses the rougher of it and the setting. */
    void SetWeatherSeaState( float level ) { m_WeatherSea = level; }
    float WeatherSeaState() const { return m_WeatherSea; }
    /** Crest-to-trough height (world units) of the swell the coast simulation runs in near land, from this sea's wave height.
        Eases towards the new sea's height when the spectrum is rebuilt, so the coast swell doesn't step with the weather. */
    float SwellHeight() const { return m_SwellHeight; }
    /** The coast swell's clock in cycles, [0, SwellPhaseWrap): advances by game time / SwellPeriod( SwellHeight() ), so a
        changing swell height changes its speed, never its position. Runs whether or not the sea is simulated. */
    float SwellPhase() const { return static_cast<float>( m_SwellPhase ); }

    /** Displacement (world units) of the surface point whose rest position is (x, z); the weights (WaveWeightsForShore) calm
        the long and the short waves towards the shore. */
    void Displacement( float x, float z, float longWeight, float detailWeight, float out[3] ) const;
    /** Height offset (world units) of the surface above the world position (x, z), allowing for the choppy horizontal shift. */
    float HeightAt( float x, float z, float longWeight, float detailWeight ) const;

private:
    struct Mode { float kx, kz, k, omega, h0r, h0i, gr, gi, hr, hi; bool detail; };
    void BuildModes();
    void EvolveModes();
    float MeasureSignificantHeight() const;
    void AdvanceSwell( float gameDt );

    bool m_Active = false;
    int m_Quality = -1;
    uint32_t m_Generation = 0;
    SeaState m_Sea{};
    SpectrumParams m_Params{};
    Cascades m_Cascades{};
    std::vector<Mode> m_Modes;
    double m_Seconds = 0.0;
    float m_Drift = 0.0f;
    float m_WeatherSea = 0.0f;
    float m_SwellHeight = 22.0f;        // eased towards m_SwellTarget
    float m_SwellTarget = 22.0f;        // from the spectrum (MeasureSignificantHeight), 22 while the sea isn't simulated
    double m_SwellPhase = 0.0;          // cycles, wrapped to SwellPhaseWrap
    float m_Wrapped = 0.0f;
    float m_LastGameMs = 0.0f;   // zCTimer total time (ms) at the last Refresh
    bool m_HaveLast = false;
    bool m_HaveSwell = false;
};

Surface& GetSurface();

inline constexpr float LongTileMetres = 30.0f;   // tiles from this size up are the long cascades (OCEAN_LONG_TILE)

/** Wave damping towards land (world units): the long waves hand over to the coast swell, the short ones calm only at the
    waterline. The CPU twin of OceanShoreWeights in include/OceanSurface.hlsl; keep both in step. */
inline void WaveWeightsForShore( float depth, float distanceToShore, float& longWeight, float& detailWeight ) {
    auto smooth = []( float edge0, float edge1, float x ) {
        const float t = std::clamp( ( x - edge0 ) / ( edge1 - edge0 ), 0.0f, 1.0f );
        return t * t * ( 3.0f - 2.0f * t );
    };
    detailWeight = smooth( 0.0f, 200.0f, depth ) * smooth( 100.0f, 1500.0f, distanceToShore );
    longWeight = detailWeight * smooth( 1500.0f, 5000.0f, distanceToShore );
}

}  // namespace OceanFFT
