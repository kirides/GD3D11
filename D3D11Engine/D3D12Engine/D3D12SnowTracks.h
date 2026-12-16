#pragma once
#include "../RHI/Rhi.h"
// Footprint map and actor-weather probes for the D3D12/Vulkan backend (Shaders/D3D12/SnowTracks.hlsl); the host side is
// SnowTracks.h.
//
// Footprint map: R32_UINT, 2048 x 2048 texels of 2.5 cm (51.2 m, 16 MiB) around the camera, addressed toroidally (world
// texel & 2047), so the window follows the camera without copying: when its origin moves, only the rows and columns
// that came in are cleared. 2.5 cm resolves a boot print (about 11 x 4 texels) with its heel and the window covers the
// 25 m range characters stamp in. Each texel packs two halves: low = the fill clock at the stamp + print depth - 1
// (the print is visible while the current clock is below that + 1; shallow parts fill first), high = the floor height
// of the stamp, so a print only shows on surfaces at that height (not on a roof or a bridge above the path). The fill
// clock is stored relative to a base that moves in steps of 2 (one pass over the map subtracts 2 from every texel), so
// the halves keep their precision however long it snows.
//
// Recorded once per frame after the opaque lit passes, so every pass of the next frame (depth prepass, tessellation,
// lit, visibility-buffer resolves) reads the same map; the shading constants describe the map as of the last dispatch.
//
// Actor probes: a few rain-map samples over each simulated character's head -> exposure 0..1, copied to a readback
// buffer per frame in flight and handed to SnowTracks::ReportExposure when the slot comes round again (2-3 frames).
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <vector>

class D3D12GraphicsEngine;
struct GothicRendererSettings;

class D3D12SnowTracks {
public:
    void Attach( D3D12GraphicsEngine& engine ) { m_E = &engine; }

    /** Once per frame after the opaque lit passes: reads back the old probes of this frame slot, clears what came into
        the window, stamps this frame's prints and probes the rain map for this frame's characters. Records on the open
        frame's command list, outside any render pass; leaves the map shader-readable. */
    void Record( const GothicRendererSettings& settings );

    /** Shading constants of the map as the last Record left it. Index ~0 = no prints. */
    struct ShadeConstants {
        uint32_t index = 0xFFFFFFFFu;   // SRV of the map
        float fill = 0.0f;              // fill clock relative to the stored base
        int32_t originTexel[2] = { 0, 0 };   // the window's minimum world texel
    };
    ShadeConstants Shading() const;
    /** World units a full-depth print sinks into snow of this cover (0..1): about as deep as the snow
        (GroundSnowDepth, which characters also sink by), at least the old 2 + 6 x cover. */
    static float PrintDepth( float cover, float snowDepth ) { return cover > 0.0f ? 2.0f + std::max( snowDepth, 6.0f ) * cover : 0.0f; }

    void Release();

    static constexpr int kSize = 2048;
    static constexpr float kTexel = 2.5f;   // world units (cm)

private:
    struct Consts {
        int32_t rect0[2], rectSize[2];
        int32_t origin[2];
        uint32_t map, items, count;
        float fill, rebase;
        uint32_t rain, out, first;   // first: the items' first float4 (probes follow the stamps)
        float rainViewProj[16];
    };
    static_assert( sizeof( Consts ) == 30 * sizeof( uint32_t ), "must match SnowTracks.hlsl's SnowTracksCB (30 root constants)" );
    static constexpr uint32_t kMaxFrames = 4;

    bool CreateUploads();
    bool CreateMap();
    bool CreateProbeResources();
    void ReleaseMap();
    void ReleaseProbes();
    void ConsumeProbes( uint32_t frame );
    void RecordPrints( const GothicRendererSettings& settings, uint32_t frame );
    void RecordProbes( uint32_t frame );

    D3D12GraphicsEngine* m_E = nullptr;

    // Footprint map
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Map;
    uint32_t m_SlotMapUav = UINT32_MAX, m_SlotMapSrv = UINT32_MAX;
    bool m_HaveMap = false, m_MapFailed = false, m_MapInSrvState = false, m_MapCleared = false;
    int32_t m_Origin[2] = { 0, 0 };   // window minimum corner, world texels
    double m_FillBase = 0.0;          // SnowTracks::FillClock() value the stored halves are relative to
    float m_ShadeFill = 0.0f;
    uint32_t m_Generation = ~0u;

    uint32_t m_IdleFrames = 0;        // frames without snow while the map exists: released after a while

    // Per-frame uploads: stamps (2 float4 each), then probes (1 float4 each)
    bool m_HaveUploads = false;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Upload[kMaxFrames];
    float* m_UploadMapped[kMaxFrames] = {};
    uint32_t m_SlotUpload[kMaxFrames] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };

    // Probes
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Exposure, m_Readback[kMaxFrames];
    const float* m_ReadbackMapped[kMaxFrames] = {};
    std::vector<uint64_t> m_ProbeKeys[kMaxFrames];
    uint32_t m_SlotExposure = UINT32_MAX;
    bool m_HaveProbes = false, m_ProbesFailed = false, m_ExposureInCopySource = false;

    bool m_SlotsAllocated = false;
};
