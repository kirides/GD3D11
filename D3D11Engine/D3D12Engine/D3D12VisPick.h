#pragma once
#include "../RHI/Rhi.h"
#include "../BaseGraphicsEngine.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <vector>

class D3D12GraphicsEngine;

/** Editor picking from the visibility buffer (BaseGraphicsEngine::PickVisibilityBuffer). While the editor asks,
    each frame records what it needs to name a draw (the skeletal and attachment commands, the VOB instance
    blocks, the vegetation boxes), and after the prepass a one-thread compute pass copies the asked pixel, its
    depth and the command that drew it into a readback buffer. When the frame slot comes round again the CPU turns
    that into a VisPickHit. Nothing runs while nobody asks. */
class D3D12VisPick {
public:
    explicit D3D12VisPick( D3D12GraphicsEngine& engine ) : E( engine ) {}

    /** The editor: asks for (x, y) in backbuffer pixels and returns the newest resolved answer. */
    bool Pick( int x, int y, VisPickHit& out );

    /** Main thread, after the frame slot's fence wait and before any command build: resolves what this slot
        picked last time round, then starts recording for this frame if the editor is asking. */
    void BeginFrame();
    /** Whether the command builds should record for this frame: the editor picks, or outlines a selection. */
    bool Recording() const { return m_Recording; }
    /** D3D12VisOutline: keep recording while the editor outlines something, even with no pick asked. */
    void KeepRecording() { m_KeepTime = GetTickCount64(); }

    /** What this frame recorded to name the skeletal and attachment draws (valid while Recording()). */
    struct SkelRec { SkeletalVobInfo* Vob; zCMaterial* Material; bool Alpha; };
    struct AttachRec { MeshInfo* Mesh; zCMaterial* Material; uint32_t OwnerFirst; uint32_t OwnerCount; bool Alpha; };
    const std::vector<SkelRec>& FrameSkeletal() const { return Cur().Skel; }
    const std::vector<AttachRec>& FrameAttach() const { return Cur().Attach; }
    const std::vector<const zCVob*>& FrameAttachOwners() const { return Cur().AttachOwners; }

    /** After the main view's VOB command build. */
    void RecordVobs();
    /** The skeletal build, once per emitted command, in emission order (opaque and alpha mixed); then
        FinishSkeletal reorders them the way the build laid the list out (opaque first). */
    void RecordSkeletal( SkeletalVobInfo* vob, zCMaterial* material, bool alpha );
    void FinishSkeletal();
    /** The attachment build, once per emitted batch command; `owners` are the batch members' vobs in instance order. */
    void RecordAttach( MeshInfo* mesh, zCMaterial* material, bool alpha, const zCVob* const* owners, size_t count );
    void FinishAttach();

    /** After FillCameraVelocity: the visibility buffer and the depth are final and readable. */
    void Dispatch();

private:
    struct VobBlock { uint32_t InstanceBase; uint32_t InstanceCount; MeshVisualInfo* Visual; uint32_t VobFirst; };
    struct Frame {
        bool Pending = false;
        int X = 0, Y = 0;
        uint32_t SceneGeneration = 0;
        std::vector<SkelRec> Skel;
        std::vector<AttachRec> Attach;
        std::vector<const zCVob*> AttachOwners;
        std::vector<VobBlock> Vobs;
        std::vector<const zCVob*> VobInstances;
        std::vector<GVegetationBox*> Grass;
        Microsoft::WRL::ComPtr<Rhi::Resource> Readback;
    };

    const Frame& Cur() const;
    bool EnsurePipeline();
    void Resolve( Frame& f, const uint32_t raw[12] );
    void ResolveWorld( const uint32_t v[3], VisPickHit& hit ) const;
    void ResolveVob( MeshVisualInfo* visual, const zCVob* const* candidates, size_t count,
        uint32_t startIndex, VisPickHit& hit ) const;
    void ResolveSceneVob( uint32_t visual, uint32_t startIndex, VisPickHit& hit ) const;

    D3D12GraphicsEngine& E;
    std::array<Frame, 3> m_Frames;   // D3D12GraphicsEngine::kBackBufferMax
    bool m_Recording = false;
    bool m_PickWanted = false;     // the editor asked for a pick lately: Dispatch runs
    ULONGLONG m_KeepTime = 0;      // GetTickCount64 of the outline's last KeepRecording
    int m_RequestX = -1, m_RequestY = -1;
    ULONGLONG m_RequestTime = 0;   // GetTickCount64 of the editor's last ask
    VisPickHit m_Latest;

    bool m_PipelineFailed = false;
    Microsoft::WRL::ComPtr<Rhi::RootSignature> m_RootSig;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> m_Pso;
    Microsoft::WRL::ComPtr<Rhi::Resource> m_Result;   // 48 B, UNORDERED_ACCESS between picks
};
