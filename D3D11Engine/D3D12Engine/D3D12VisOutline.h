#pragma once
#include "../RHI/Rhi.h"
#include "../BaseGraphicsEngine.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <array>

class D3D12GraphicsEngine;

/** The editor's selection outline (BaseGraphicsEngine::SetEditorHighlight), from the visibility buffer
    (Shaders/D3D12/VisOutline.hlsl). After the prepass a compute pass marks the pixels of the selected and the hovered
    object; over the finished image a full-screen pass draws their outline, their triangle edges and a faint tint.
    Skinned meshes are named through the commands D3D12VisPick records, so it keeps that recording on while it
    outlines one. Nothing runs while the editor outlines nothing. */
class D3D12VisOutline {
public:
    explicit D3D12VisOutline( D3D12GraphicsEngine& engine ) : E( engine ) {}

    /** The editor, every frame. False when there is no visibility buffer to outline from. */
    bool SetHighlight( const EditorHighlight& h );

    /** Main thread, before the command builds: keeps D3D12VisPick recording while something is outlined. */
    void BeginFrame();
    /** After D3D12VisPick::Dispatch: the visibility buffer, the depth and this frame's lists are final. */
    void Dispatch();
    /** Over the finished display image, before the 2D UI. */
    void DrawOverlay();

private:
    // Shaders/D3D12/VisOutline.hlsl's entry layout: 544 bytes per class, selected first.
    static constexpr UINT kMaxList = 32, kMaxPos = 16;
    struct Entry {
        uint32_t Kind = 0, WorldLo = 0, WorldHi = 0, SkelCount = 0, AttachCount = 0, PosCount = 0, Pad[2] = {};
        float Pos[kMaxPos][4] = {};   // instance translations to match: the VOB, or a still MOB's node meshes
        uint32_t Skel[kMaxList] = {};
        uint32_t Attach[kMaxList] = {};
    };
    static_assert( sizeof( Entry ) == 544, "VisOutline.hlsl kOutlineEntryStride" );

    // What SetHighlight took from the editor's objects: no pointer is followed after that call.
    struct Target {
        uint32_t Kind = 0, WorldLo = 0, WorldHi = 0;
        float VobPos[3] = {};
        const SkeletalVobInfo* Skel = nullptr;
        const zCVob* SkelVob = nullptr;
    };
    static Target Take( const EditorHighlight::Item& item );
    bool Active() const;
    void Fill( Entry& e, const Target& t ) const;
    bool EnsurePipelines();
    bool EnsureTarget();

    D3D12GraphicsEngine& E;
    Target m_Targets[2];   // selected, hovered
    ULONGLONG m_HighlightTime = 0;
    bool m_Ready = false;   // this frame's IDs were written

    bool m_Failed = false;
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_CsRootSig, m_PsRootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_CsPso, m_PsPso, m_OldPsPso;
    Microsoft::WRL::ComPtr<ID3DBlob> m_Vs, m_Ps;
    DXGI_FORMAT m_PsFormat = DXGI_FORMAT_UNKNOWN;
    std::array<Microsoft::WRL::ComPtr<Rhi::Resource>, 3> m_Entries;   // UPLOAD, one per frame slot

    Microsoft::WRL::ComPtr<Rhi::Resource> m_Ids;   // R32_UINT; UNORDERED_ACCESS, PIXEL_SHADER_RESOURCE after a dispatch
    UINT m_IdsSrv = UINT_MAX, m_IdsUav = UINT_MAX;
    UINT m_Width = 0, m_Height = 0;
    bool m_IdsInPixel = false;
};
