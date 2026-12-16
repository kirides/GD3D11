#pragma once
#include "../RHI/Rhi.h"
// Water wake ripples for the D3D12/Vulkan backend (Shaders/D3D12/WaterRipples.hlsl). A 256x256 height field of 25 cm
// texels (64 m) follows the camera, origin snapped to whole texels; when it moves, the first step of the frame reads the
// previous state shifted by the texel offset (outside = calm). The field is the 2D wave equation in two ping-pong
// buffers (height, previous height), stepped at a fixed 60 Hz with up to 4 steps per frame; the characters from
// WaterWakes push a smooth depression into it while they move, and ring it once when they fall in. A last pass
// writes the surface slope into an R16G16_FLOAT texture that Water.hlsl samples like the ocean's derivatives.
// Nothing runs while no character disturbed the water for long enough for the field to have died out.
#include <d3d12.h>
#include <wrl/client.h>
#include <DirectXMath.h>
#include <cstdint>

class D3D12GraphicsEngine;
struct GothicRendererSettings;

class D3D12WaterRipples {
public:
    void Attach( D3D12GraphicsEngine& engine ) { m_E = &engine; }

    /** Steps the field for this frame; call once per frame (D3D12GraphicsEngine::ResolveWaterModes). False when there
        is nothing to show: turned off, idle, or resources/pipelines missing. Records on the open frame's command list,
        outside any render pass. */
    bool Update( const GothicRendererSettings& settings );

    bool Ready() const { return m_Ready; }
    /** SRV of the slope texture (R16G16_FLOAT, d height / d world x and z). */
    UINT SlopeSrvSlot() const { return m_SlotSlopeSrv; }
    /** World xz -> map uv: (xz - mapping.xy) * mapping.z; mapping.w is the gain the shading applies to the slope. */
    DirectX::XMFLOAT4 Mapping() const;

    void Release();

    static constexpr int kSize = 256;
    static constexpr float kTexel = 25.0f;   // world units (cm)

private:
    struct Consts {
        int32_t shift[2];
        UINT src, dst;
        UINT sources, sourceCount;
        float wave, damping;
        UINT slope;
        float push, pulse, texel;
    };
    static_assert( sizeof( Consts ) == 12 * sizeof( UINT ), "must match WaterRipples.hlsl's RippleCB (12 root constants)" );
    static constexpr UINT kMaxFrames = 4;
    static constexpr UINT kSourceFloat4s = 2;   // per source

    bool CreateResources();

    D3D12GraphicsEngine* m_E = nullptr;

    Microsoft::WRL::ComPtr<Rhi::Resource> m_State[2], m_Slope, m_Sources[kMaxFrames];
    DirectX::XMFLOAT4* m_SourcesMapped[kMaxFrames] = {};
    UINT m_SlotState[2] = { UINT_MAX, UINT_MAX };
    UINT m_SlotSlopeUav = UINT_MAX, m_SlotSlopeSrv = UINT_MAX;
    UINT m_SlotSources[kMaxFrames] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX };
    bool m_SlotsAllocated = false;
    bool m_HaveResources = false;
    bool m_Failed = false;
    bool m_SlopeInSrvState = false;

    UINT m_Current = 0;              // state buffer holding the latest field
    bool m_NeedClear = true;         // state buffers hold garbage or an old world/field
    int32_t m_Origin[2] = { 0, 0 };  // map origin in texels (world / kTexel), the latest field's
    float m_Accumulator = 0.0f;      // seconds not yet stepped
    int64_t m_LastRunMs = 0;         // wall clock of the last update that stepped: a long gap starts calm
    uint32_t m_Generation = ~0u;     // WaterWakes generation the field belongs to
    bool m_Ready = false;
};
