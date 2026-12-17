#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

struct GothicRendererSettings;

/** The footprint map's window and passes, planned once for every renderer: D3D12/Vulkan (D3D12Engine/D3D12SnowTracks)
    and D3D11 (D3D11SnowTracks) only create the resources and run what this plans with the shared compute code
    (Shaders/include/SnowTracksCore.hlsl). The host side of the prints and the characters is SnowTracks.h.

    Footprint map: R32_UINT, 2048 x 2048 texels of 2.5 cm (51.2 m, 16 MiB) around the camera, addressed toroidally
    (world texel & 2047), so the window follows the camera without copying: when its origin moves, only the rows and
    columns that came in are cleared. 2.5 cm resolves a boot print (about 11 x 4 texels) with its heel and the window
    covers the 25 m range characters stamp in. Each texel packs two halves: low = the fill clock at the stamp + print
    depth - 1 (the print is visible while the current clock is below that + 1; shallow parts fill first), high = the
    floor height of the stamp, so a print only shows on surfaces at that height (not on a roof or a bridge above the
    path). The fill clock is stored relative to a base that moves in steps of 2 (one pass over the map subtracts 2 from
    every texel), so the halves keep their precision however long it snows (include/SnowPrints.hlsl).

    Actor probes: a few rain-map samples over each simulated character's head -> exposure 0..1, read back a few frames
    later and handed to SnowTracks::ReportExposure. Main thread only. */
class SnowTrackMap {
public:
    static constexpr int kSize = 2048;          // == include/SnowPrints.hlsl SNOW_PRINT_N
    static constexpr float kTexel = 2.5f;       // world units (cm), == SNOW_PRINT_TEXEL
    static constexpr uint32_t kThreads = 8;          // [numthreads(8,8,1)] of clear, rebase and stamp
    static constexpr uint32_t kProbeThreads = 64;    // [numthreads(64,1,1)] of probe
    static constexpr uint32_t kStampTexels = 64;     // the stamp pass's window per print: 1.6 m, a 95 cm deep-snow sole and its rim at any heading
    static constexpr uint32_t kStampFloat4s = 3;     // per stamp: position, heading/size, shape/depth
    static const uint32_t kItemFloat4s;              // stamps, then probes (1 float4 each): the item buffer's size
    static const uint32_t kProbeFirst;               // the first probe's float4 in it

    /** World units a full-depth print sinks into snow of this cover (0..1): about as deep as the snow
        (GroundSnowDepth, which characters also sink by), at least the old 2 + 6 x cover. */
    static float PrintDepth( float cover, float snowDepth ) { return cover > 0.0f ? 2.0f + std::max( snowDepth, 6.0f ) * cover : 0.0f; }

    enum class Action {
        None,       // no map wanted and none held
        Release,    // give the map back (settings off, or a long time without snow)
        Create,     // first frame with snow on the ground: create it, then Plan
        Update,     // Plan this frame's passes
    };
    /** What the map does this frame. haveMap: it exists; failed: its creation failed before (not retried until the
        settings go off and on again). */
    Action Decide( const GothicRendererSettings& settings, bool haveMap, bool failed );

    struct Rect { int32_t x0, z0, w, h; };
    struct Plan {
        Rect clears[2] = {};          // run first, in order (a full clear is one rect of kSize x kSize)
        uint32_t clearCount = 0;
        float rebase = 0.0f;          // then the rebase pass over the whole map (0 = none)
        int32_t origin[2] = {};       // the window this frame
        float fill = 0.0f;            // then the stamps, with this fill clock
        uint32_t stampCount = 0;
    };
    /** Plans this frame's passes and moves the window; writes the stamps (kStampFloat4s float4s each) to `items`
        (kItemFloat4s float4s; null = no stamps). False: the map does not change this frame (nothing to run). */
    bool PlanFrame( Plan& out, float* items );

    /** The map was (re)created: its contents are garbage until the next full clear. */
    void OnMapCreated() { m_Cleared = false; m_IdleFrames = 0; }
    void OnMapReleased() { m_Cleared = false; m_IdleFrames = 0; }

    /** The map as the last PlanFrame left it, for the shading constants. */
    bool Cleared() const { return m_Cleared; }
    float ShadeFill() const { return m_ShadeFill; }
    int32_t OriginX() const { return m_Origin[0]; }
    int32_t OriginZ() const { return m_Origin[1]; }

    /** This frame's probes into `items` from kProbeFirst; `keys` gets the character of each. Returns the count. */
    static uint32_t PackProbes( float* items, std::vector<uint64_t>& keys );
    /** The readback of an earlier frame: hands each value to SnowTracks::ReportExposure and clears `keys`. */
    static void ReportProbes( std::vector<uint64_t>& keys, const float* values );

private:
    int32_t m_Origin[2] = { 0, 0 };   // window minimum corner, world texels
    double m_FillBase = 0.0;          // SnowTracks::FillClock() value the stored halves are relative to
    float m_ShadeFill = 0.0f;
    uint32_t m_Generation = ~0u;
    uint32_t m_IdleFrames = 0;        // frames without snow while the map exists: released after a while
    bool m_Cleared = false;
};
