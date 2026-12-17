#pragma once
#include "../RHI/Rhi.h"
// Footprint map and actor-weather probes for the D3D12/Vulkan backend (Shaders/D3D12/SnowTracks.hlsl over the shared
// include/SnowTracksCore.hlsl); the window, its passes and the probe packing are planned by the shared SnowTrackMap.h
// (also D3D11SnowTracks), the prints and characters by SnowTracks.h. This file only owns the resources and records.
//
// Recorded once per frame after the opaque lit passes, so every pass of the next frame (depth prepass, tessellation,
// lit, visibility-buffer resolves) reads the same map; the shading constants describe the map as of the last dispatch.
// Probes: copied to a readback buffer per frame in flight, reported when the slot comes round again (2-3 frames).
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <vector>
#include "../SnowTrackMap.h"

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
    static float PrintDepth( float cover, float snowDepth ) { return SnowTrackMap::PrintDepth( cover, snowDepth ); }

    void Release();

    static constexpr int kSize = SnowTrackMap::kSize;
    static constexpr float kTexel = SnowTrackMap::kTexel;   // world units (cm)

private:
    struct Consts {
        int32_t rect0[2], rectSize[2];
        int32_t origin[2];
        uint32_t map, items, count;
        float fill, rebase;
        uint32_t rain, out, first;   // first: the items' first float4 (probes follow the stamps)
        uint32_t pad[2];             // HLSL starts the matrix on a new 16-byte register (byte 64)
        float rainViewProj[16];
    };
    static_assert( sizeof( Consts ) == 32 * sizeof( uint32_t ), "must match SnowTracks.hlsl's SnowTracksCB (32 root constants)" );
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
    bool m_HaveMap = false, m_MapFailed = false, m_MapInSrvState = false;
    SnowTrackMap m_Plan;              // the window and its passes (shared with D3D11)

    // Per-frame uploads: stamps (3 float4 each), then probes (1 float4 each), SnowTrackMap::kItemFloat4s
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
