#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

class D3D12GraphicsEngine;
namespace Rhi { class CmdList; }
using D3D12CmdList = Rhi::CmdList;

/** Snow as geometry ([Display] SnowGeometry, D3D12/Vulkan): a snow height field around the camera, drawn as a clipmap
    grid. Each frame the GPU world's up-facing triangles near the camera are drawn from straight above into a height map
    (the topmost surface), compute turns that into a smoothed snow depth field (Shaders/D3D12/SnowShell.hlsl), and
    World.hlsl's VSSnowField displaces the grid by it, prints pressed in per vertex. The grid goes into the depth
    prepass, the sun cascades and the lit pass. Built ahead of the prepass from last frame's rain map. */
class D3D12SnowShell {
public:
    explicit D3D12SnowShell( D3D12GraphicsEngine& engine );
    ~D3D12SnowShell();

    /** Frame start: swaps in a finished pipeline set and builds a missing one on a thread. The snow stays flat meanwhile. */
    void UpdatePipelines();
    bool IsBuildingPipelines() const { return m_Build != nullptr; }
    /** Shutdown: stops a running build and waits for its thread. */
    void CancelBuild();
    /** Main thread, before the shadow recorders start: decides whether this frame has snow geometry. */
    void Prepare();
    /** Main thread, ahead of the depth prepass (after UploadWetnessConstants): height map and field. */
    void Build();
    /** In the depth prepass, after the world: lays the grid's depth (and normals with the motion G-buffer). */
    void DrawDepth( const DirectX::XMFLOAT4X4& viewProj, bool gbuf );
    /** A sun cascade's recorder (any thread): the grid as a caster, World.RootSig bound. */
    void DrawCaster( D3D12CmdList& cmd, const DirectX::XMFLOAT4X4& viewProj ) const;
    /** After the lit world: shades the grid where the prepass left it. */
    void Draw( const DirectX::XMFLOAT4X4& viewProj );
    /** After FinishShadowPasses: this frame's rain map is what next frame's build reads. */
    void AfterRainMap();
    /** This frame has snow geometry: characters stand in it instead of sinking into the ground. */
    bool Active() const { return m_Active; }
    /** This frame's prepass wrote the sheet's IDs into the visibility buffer (kVisKindSnow): the resolve can shade it. */
    bool WroteVis() const { return m_Active && m_VisWritten; }
    /** Raw SRV of this frame's grid vertex records (include/SnowField.hlsl SNOW_GRID_STRIDE). */
    UINT GridSrv() const { return m_GridSrv; }

private:
    struct PipelineSet;   // everything the snow geometry draws and dispatches with, built as a whole
    struct PipelineBuild {
        std::unique_ptr<PipelineSet> Set;   // the thread's until Done
        std::atomic<bool> Done{ false }, Cancel{ false };
        bool Ok = false;
        std::thread Thread;
    };

    static bool SettingsWant();
    bool Wanted() const;
    bool Usable( const PipelineSet& set ) const;
    bool EnsureBuffers();
    bool EnsureTextures();
    void LogOverflow();
    void BindGridState( D3D12CmdList& cmd, const DirectX::XMFLOAT4X4* viewProj ) const;

    D3D12GraphicsEngine& E;
    std::unique_ptr<PipelineSet> m_Pipes;    // the live set; replaced at frame start only
    std::unique_ptr<PipelineSet> m_Failed;   // what could not be built, so it is not retried every frame
    std::unique_ptr<PipelineBuild> m_Build;

    static constexpr UINT kFrames = 3;   // D3D12GraphicsEngine::kBackBufferMax
    static constexpr UINT kArgsBytes = 80;   // D3D12_DRAW_ARGUMENTS, counter, vertices wanted, field stats
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Vertices, m_Args, m_Readback;
    const uint32_t* m_ReadbackPtr = nullptr;
    bool m_ReadbackPending[kFrames] = {};
    UINT m_VertexSlot = UINT_MAX;
    bool m_BuffersFailed = false;
    bool m_InUav = true;   // m_Vertices / m_Args in UNORDERED_ACCESS, else read states
    // The grid's vertex records (include/SnowField.hlsl), built once a frame for every pass that draws the sheet
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Grid;
    UINT m_GridSrv = UINT_MAX, m_GridUav = UINT_MAX;
    bool m_GridInUav = true;
    bool m_VisWritten = false;   // this frame's prepass wrote the sheet's IDs into the visibility buffer

    // Height map (D32, topmost surface) + its baked light (R8), the field's raw/blurred (depth, valid) and the final
    // (surface, depth, light), and the smoothed press map (prints) around the camera.
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Height, m_Light, m_Raw, m_Temp, m_Snow, m_PressTemp, m_Press, m_Coarse;
    Microsoft::WRL::ComPtr<Rhi::DescriptorHeap> m_DsvHeap, m_RtvHeap;
    UINT m_HeightSrv = UINT_MAX, m_LightSrv = UINT_MAX, m_RawSrv = UINT_MAX, m_TempSrv = UINT_MAX, m_SnowSrv = UINT_MAX;
    UINT m_RawUav = UINT_MAX, m_TempUav = UINT_MAX, m_SnowUav = UINT_MAX;
    UINT m_PressTempSrv = UINT_MAX, m_PressTempUav = UINT_MAX, m_PressSrv = UINT_MAX, m_PressUav = UINT_MAX;
    UINT m_CoarseSrv = UINT_MAX, m_CoarseUav = UINT_MAX;
    bool m_TexturesFailed = false;
    bool m_HeightReadable = false;   // m_Height / m_Light in shader-read states, else DEPTH_WRITE / RENDER_TARGET
    bool m_FieldReadable = false;    // m_Raw / m_Temp / m_Snow / m_Press* in shader-read states, else UNORDERED_ACCESS
    bool m_Active = false;
    uint32_t m_OverflowLogs = 0;

    // Set by Prepare for the frame's passes (the cascade recorders read them on pool threads)
    float m_Depth = 0.0f;
    float m_Fog[8] = {};   // b1 FogCB: only CamPosWS is read
    float m_Origin[2] = {};   // the field's minimum x, z
    float m_HeightTop = 0.0f;   // the height map's top (depth 0)
    // What the selection and the height map were last built from: they are redone only when this changes
    bool m_SelectValid = false;
    float m_SelectOrigin[2] = {};
    float m_SelectTop = 0.0f;
    const void* m_SelectMeshes = nullptr;
    const void* m_SelectIndices = nullptr;
    const void* m_SelectVertices = nullptr;
    uint32_t m_SelectMeshCount = 0;
    // The rain map as the last AfterRainMap saw it
    Rhi::Resource* m_RainMap = nullptr;
    DirectX::XMFLOAT4X4 m_RainViewProj = {};
    UINT m_RainSlot = UINT_MAX;
    bool m_RainValid = false;
};
