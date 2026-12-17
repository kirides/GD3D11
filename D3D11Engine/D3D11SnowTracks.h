#pragma once
// Footprint map and actor-weather probes for D3D11: CS_SnowTracks.hlsl over the shared include/SnowTracksCore.hlsl,
// planned by the shared SnowTrackMap.h (also D3D12SnowTracks), the prints and characters by SnowTracks.h. This file
// only owns the resources and dispatches. Run once per frame before the G-buffer pass (D3D11GraphicsEngine::
// BindSnowResources), after the rain map; the lit passes read the map the same frame. Probes: copied to a staging
// buffer per frame, read without stalling a few frames later and handed to SnowTracks::ReportExposure.
#include <cstdint>
#include <vector>
#include "SnowTrackMap.h"

class D3D11GraphicsEngine;
struct GothicRendererSettings;

class D3D11SnowTracks {
public:
    /** The footprint map for the lit passes; srv null = none. */
    struct ShadeConstants {
        ID3D11ShaderResourceView* srv = nullptr;
        float fill = 0.0f;
        int32_t originTexel[2] = { 0, 0 };
    };

    /** Prints and probes for this frame. rainSrv/rainViewProj: this frame's rain map (null = keep the old answers). */
    void Run( D3D11GraphicsEngine& engine, const GothicRendererSettings& settings, ID3D11ShaderResourceView* rainSrv,
              const DirectX::XMFLOAT4X4& rainViewProj );
    ShadeConstants Shading() const;
    void Release();

private:
    static constexpr uint32_t kReadbackFrames = 3;

    void RunPrints( D3D11GraphicsEngine& engine, const GothicRendererSettings& settings );
    void RunProbes( D3D11GraphicsEngine& engine, ID3D11ShaderResourceView* rainSrv, const DirectX::XMFLOAT4X4& rainViewProj );
    bool CreateItems( ID3D11Device* device );
    bool CreateMap( ID3D11Device* device );
    bool CreateProbes( ID3D11Device* device );
    void ReleaseMap();
    void ReleaseProbes();
    bool UploadItems( ID3D11DeviceContext* ctx );

    SnowTrackMap m_Plan;
    std::vector<float> m_Items;   // SnowTrackMap::kItemFloat4s float4s, uploaded when a pass needs them
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_ItemBuffer;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_ItemSrv;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_Map;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_MapUav;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_MapSrv;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_Exposure;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_ExposureUav;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_Readback[kReadbackFrames];
    std::vector<uint64_t> m_ProbeKeys[kReadbackFrames];
    uint32_t m_ReadbackNext = 0;
    bool m_MapFailed = false, m_ProbesFailed = false;
};
