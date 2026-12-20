#pragma once
// Snow as geometry on D3D11 ([Display] SnowGeometry; feature level 11): the D3D12/Vulkan snow field
// (D3D12SnowShell.h) on bound slots. The world mesh near the camera is drawn from straight above into a height map
// (VS/PS_SnowHeight.hlsl, only when the field moves), the shared field passes of include/SnowField.hlsl turn it into
// a smoothed snow depth field every frame (CS_SnowField.hlsl), and VS_SnowGrid.hlsl displaces a clipmap grid by it:
// into the deferred G-buffer (PS_SnowGrid.hlsl) and the sun cascades as a caster. Built in
// D3D11GraphicsEngine::BindSnowResources, after this frame's rain map; the cascades come later in the frame.
#include <cstdint>
#include <DirectXMath.h>
#include <wrl/client.h>

class D3D11GraphicsEngine;
struct GothicRendererSettings;
struct SnowConstantBuffer;
struct ID3D11Device;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
struct ID3D11UnorderedAccessView;
struct ID3D11DepthStencilView;
struct ID3D11RenderTargetView;
struct ID3D11Query;

class D3D11SnowShell {
public:
    /** Once per frame, before the G-buffer pass: decides whether this frame has snow geometry and builds the field.
        sn: this frame's SnowCB; rainSrv this frame's rain map, printSrv the footprint map (null = none). */
    void Build( D3D11GraphicsEngine& engine, const GothicRendererSettings& settings, const SnowConstantBuffer& sn,
                ID3D11ShaderResourceView* rainSrv, ID3D11ShaderResourceView* printSrv );
    /** In the deferred G-buffer pass, after the world, with SnowCB bound (BindSnowResources). */
    void DrawGBuffer( D3D11GraphicsEngine& engine );
    /** In a sun cascade, after the world mesh: the grid as a caster, depth only. */
    void DrawCaster( D3D11GraphicsEngine& engine );
    /** This frame has snow geometry: characters stand in it instead of sinking into the ground. */
    bool Active() const { return m_Active; }
    void Release();

private:
    // Optional GPU timings (-SNOWFIELDLOG, as D3D12SnowShell): one timestamp pair per pass, read a few frames late
    enum Timer : uint32_t { kTimerBuild, kTimerHeight, kTimerDraw, kTimerCaster, kTimerCount };
    static constexpr uint32_t kTimerFrames = 4;
    static constexpr uint32_t kTimerSlots = 8;   // pairs per frame (build, height, draw, up to 4 cascades + 1)

    bool CreateTextures( ID3D11Device* device );
    void DrawHeightMap( D3D11GraphicsEngine& engine );
    void BindGrid( D3D11GraphicsEngine& engine, bool caster );
    void UnbindGrid( D3D11GraphicsEngine& engine );
    void TimerBegin( D3D11GraphicsEngine& engine, Timer timer );
    void TimerEnd( D3D11GraphicsEngine& engine );
    void TimerFrame( D3D11GraphicsEngine& engine );

    // Height map (D32, topmost surface) + its baked light (R8), the field's raw/across-blurred (depth, ground) and the
    // final (surface, depth, light), and the smoothed press map (prints) around the camera
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_Height, m_Light, m_Raw, m_Temp, m_Snow, m_PressTemp, m_Press, m_Coarse;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> m_HeightDsv;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_LightRtv;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_HeightSrv, m_LightSrv, m_RawSrv, m_TempSrv, m_SnowSrv, m_PressTempSrv, m_PressSrv, m_CoarseSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_RawUav, m_TempUav, m_SnowUav, m_PressTempUav, m_PressUav, m_CoarseUav;
    // The grid's vertex records (include/SnowField.hlsl), built once a frame for the G-buffer pass and the cascades
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_Grid;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_GridSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_GridUav;
    bool m_TexturesFailed = false;
    bool m_Active = false;

    // The field as last built: its minimum x, z, the height map's top, and what the height map was drawn from
    float m_Origin[2] = {};
    float m_HeightTop = 0.0f;
    DirectX::XMFLOAT3 m_Cam = {};
    bool m_HeightValid = false;
    const void* m_HeightWorld = nullptr;
    size_t m_HeightSectionCount = 0;
    uint32_t m_HeightMeshes = 0;
    uint32_t m_HeightWaiting = 0;   // alpha-tested meshes left out until their texture is ready (redrawn for them)
    uint32_t m_HeightRetry = 0;     // frames until that redraw

    struct TimerFrameSlots {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint[kTimerSlots], begin[kTimerSlots], end[kTimerSlots];
        Timer timer[kTimerSlots] = {};
        uint32_t used = 0;
        bool pending = false;
    };
    TimerFrameSlots m_Timers[kTimerFrames];
    uint32_t m_TimerFrame = 0;
    size_t m_TimerFrameNumber = static_cast<size_t>( -1 );
    bool m_TimerOpen = false;
    double m_TimerSum[kTimerCount] = {};
    uint32_t m_TimerSamples = 0;
    uint32_t m_HeightDraws = 0;
};
