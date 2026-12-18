#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <unordered_map>
#include <map>
#include <string>
#include <vector>
#include <cstdint>
#include <atomic>
#include <memory>
#include <mutex>
#include "D3D12Device.h"
#include "D3D12RootLayout.h"

class D3D12ShaderBackend;
struct GothicBlendStateInfo;
struct GothicDepthBufferStateInfo;

// Owns the D3D12 backend's pipeline state objects, root signatures, and compiled shader blobs,
// grouped per render pass. All PSO/root-signature creation lives here (out of the engine monolith);
// the engine holds one instance and binds these objects at draw time. GPU RESOURCE creation
// (vertex/instance/constant buffers, shadow textures) stays in the engine — this class is pipeline
// state only. Migrated incrementally: passes still living in the engine will move here over time.
enum class EUIBlend2D : uint8_t;

class D3D12PipelineState {
public:
    // Grouped storage. Public so the engine can bind RootSig/PSO directly in the draw path.
    struct GraphicsPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
    };
    struct ComputePipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            CsBlob;
    };
    // GVegetationBox grass. PSO/VsBlob/PsBlob are the LIT pass; the two below are its Forward+ depth-prepass
    // variants (DrawVegetationDepthPrepass — grass joins the prepass so the AO mask contains the blades). Both
    // are optional: DrawVegetationDepthPrepass simply skips the pass if the one it needs is null, which costs
    // grass its AO contribution and nothing else. Only ONE of them may be used per frame, and which is decided
    // by MotionGBufferActive() exactly as it is for the world/VOB/skeletal prepass draws — the whole prepass
    // has to agree on the bound render targets.
    struct GrassPipeline : GraphicsPipeline {
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassPSO;       // VSDepth + PSShadowClip, mask-0 RTV
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthVsBlob;           // Vegetation.hlsl VSDepth
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPsBlob;           // Vegetation.hlsl PSShadowClip
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassGBufPSO;   // + velocity/normal G-buffer MRT
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthGBufVsBlob;       // Vegetation.hlsl VSDepthGBuf
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthGBufPsBlob;       // Vegetation.hlsl PSDepthClipGBuf
        // [Debug] VertexPulling A/B twins (Vegetation.hlsl VERTEX_PULL=1, no input layout). PullRootParam = the t7 root SRV (mesh VB),
        // PullRootParam + 1 = t8 (instance matrices); both are bound at buffer offset 0.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOPull, DepthPrepassPSOPull, DepthPrepassGBufPSOPull;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull, DepthVsBlobPull, DepthGBufVsBlobPull;
        UINT PullRootParam = UINT_MAX;
    };
    // Rain/snow billboards. ReactivePSO adds the FSR 2/3 reactive mask as RT1 (R8, MAX blend); optional.
    struct RainDrawPipeline : GraphicsPipeline {
        Microsoft::WRL::ComPtr<Rhi::PipelineState> ReactivePSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            ReactivePsBlob;   // Rain.hlsl PSMainReactive
    };
    // The shared opaque "world family": one root signature (b0 ViewProj, t0 diffuse, Forward+ light SRVs,
    // CSM + point-shadow tables, bindless material indices) anchors the lit world-mesh PSO, the lit
    // instanced-VOB PSO, and the depth-prepass PSOs. Skeletal + shadow-caster PSOs still living in the
    // engine also bind this RootSig, so it is the family's shared anchor and lives here.
    // Root parameters of the arena-pulled VOB draws: b9 { stream base, PackedVobInfo }, the per-draw { VertexBase, InstanceBase }
    // constants (a command-signature argument) and the instance-buffer SRV. Cb mirrors the pipeline's PullRootParam.
    struct VobPullRoots {
        UINT Cb = UINT_MAX;
        UINT Draw = UINT_MAX;
        UINT InstSrv = UINT_MAX;
    };
    struct WorldPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        // Lit opaque world mesh
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        // Opaque-material run after the depth prepass: depth EQUAL, PSMainOpaque (no clip, early depth). Optional.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> OpaquePSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            OpaquePsBlob;
        // Lit instanced static VOBs (reuses RootSig)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobPsBlob;
        // Depth prepass: world mesh (color write masked off, reversed-Z)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassPsBlob;
        // Depth prepass: instanced VOB (reuses RootSig)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVobVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVobPsBlob;
        // Node-attachment variant (Fatness/Scaling instead of wind — see Vob.hlsl's VSMainAttach/VSDepthAttach).
        // Reuses RootSig + VobPsBlob/DepthPrepassVobPsBlob (PSMain/PSDepthClip are unchanged); only the VS + input
        // layout (needs NORMAL for the fatness inflate, unlike the leaner wind-only VOB depth-prepass layout) differ.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobAttachPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobAttachVsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobAttachPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVobAttachVsBlob;
        // Bindless-diffuse instanced-VOB variants (ExecuteIndirect, P2.12). Same VS blobs + input layouts as
        // VobPSO/DepthPrepassVobPSO, but the PS reads the diffuse texture from the SRV heap by index (b6
        // MatDiffuseIndex) so the whole instanced-VOB color/depth pass submits as ONE ExecuteIndirect (a
        // descriptor-table diffuse bind can't ride an indirect command). Node attachments keep the t0 PSOs above.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobIndirectPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobIndirectPsBlob;         // PSMainBindless
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobIndirectPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVobIndirectPsBlob; // PSDepthClipBindless
        // NO-PIXEL-SHADER prepass variants. Byte-identical to the three *DepthPrepass* PSOs above except
        // `PS = {}` — no alpha clip, and therefore no pixel shader at all. A bound PS that can `discard`
        // forces late-Z for the whole draw, which costs the depth-only prepass the double-rate Z path the
        // hardware would otherwise give it (this is what D3D11's Forward+ prepass gets for free by calling
        // PSSetShader(nullptr) — see D3D11ForwardPlusRenderer.cpp).
        //
        // Only materials that actually need the cutout (diffuse HasAlphaChannel() or Material->HasAlphaTest())
        // need the clipping PSOs. The Build*DrawCommands functions partition each frame's indirect command
        // buffer so the opaque materials form a prefix and the alpha-tested ones a suffix; the prepass then
        // issues two ExecuteIndirects, this PSO over the prefix and the clipping one over the suffix.
        //
        // Not built for the *GBuf variants: when the motion/normal G-buffer is on there IS a pixel shader by
        // definition (it exports velocity + normals), so the split buys nothing there.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassNoAlphaPSO;           // world mesh
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobNoAlphaPSO;        // instanced VOBs
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobAttachNoAlphaPSO;  // node attachments
        // G-buffer prepass variants (motion vectors + octahedral normals — see D3D12Motion.cpp). Identical depth
        // state to the three PSOs above, but two real render targets (kVelocityFormat, kGBufferNormalFormat)
        // instead of the masked-off scene-color RTV, and the *GBuf shader entry points which additionally read
        // b5 MotionCB and (for the two VOB variants) INSTANCE_PREV_WORLD_MATRIX off the instance stream.
        // The engine falls back to the plain depth-only PSOs above whenever these are null, so a shader edit that
        // breaks them costs the motion/normal buffers, not the frame.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassGBufPSO;         // world mesh
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassGBufVsBlob;      // VSWorldGBuf
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassGBufPsBlob;      // PSClipGBuf
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobGBufPSO;      // instanced VOBs (ExecuteIndirect)
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVobGBufVsBlob;   // VSDepthGBuf
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVobGBufPsBlob;   // PSDepthClipBindlessGBuf
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobAttachGBufPSO; // node attachments
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVobAttachGBufVsBlob; // VSDepthAttachGBuf
        // Opaque-prefix twins of the three above (PSOpaqueGBuf / PSDepthOpaqueBindlessGBuf: no diffuse fetch, no clip,
        // so depth stays early). Optional: the engine draws the opaque prefix through the clipping PSO when null.
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassGBufOpaquePsBlob, DepthPrepassVobGBufOpaquePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassGBufOpaquePSO, DepthPrepassGBufOpaquePSOPull, TessDepthPrepassGBufOpaquePSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobGBufOpaquePSO, DepthPrepassVobGBufOpaquePSOPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobAttachGBufOpaquePSO, DepthPrepassVobAttachGBufOpaquePSOPull;
        // WORLD_CMD_STREAM twins of the pulled world prepass PSOs (include/WorldCmdStream.hlsl): the material comes
        // from the command buffer bound as instance stream 1, so the GPU world draws them through the draw-only
        // signature. Optional: null keeps the b6 root-constant path. Vulkan can only draw the GPU world through these
        // (it cannot replay GPU-written root constants).
        Microsoft::WRL::ComPtr<ID3DBlob>            StreamVsBlob, StreamCasterVsBlob, StreamGBufVsBlob;   // VSWorld, VSWorldCaster, VSWorldGBuf
        Microsoft::WRL::ComPtr<ID3DBlob>            StreamClipPsBlob, StreamShadowClipPsBlob, StreamClipGBufPsBlob, StreamOpaqueGBufPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassPSOStream, DepthPrepassNoAlphaPSOStream, DepthPrepassGBufPSOStream, DepthPrepassGBufOpaquePSOStream;
        // ...of the lit world pass (World.hlsl VSMain / PSMain / PSMainOpaque)...
        Microsoft::WRL::ComPtr<ID3DBlob>            StreamLitVsBlob, StreamLitPsBlob, StreamLitOpaquePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOStream, OpaquePSOStream;
        // ...and of the tessellated ones (VSWorldTess / HSWorldTess carry the command through the control points).
        Microsoft::WRL::ComPtr<ID3DBlob>            StreamTessVsBlob, StreamTessHsBlob, StreamTessDsBlob, StreamTessDepthDsBlob, StreamTessGBufDsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> TessPSOStream, TessOpaquePSOStream, TessDepthPrepassPSOStream, TessDepthPrepassNoAlphaPSOStream,
                                                   TessDepthPrepassGBufPSOStream, TessDepthPrepassGBufOpaquePSOStream;
        // VOB_CMD_STREAM twins of the pulled VOB prepass PSOs (include/VobCmdStream.hlsl): the VobDrawCommand is vertex slot 2.
        Microsoft::WRL::ComPtr<ID3DBlob>            VobStreamDepthVsBlob, VobStreamClipPsBlob, VobStreamShadowClipPsBlob, VobStreamAttachDepthVsBlob, VobStreamAttachGBufVsBlob, VobStreamGBufVsBlob, VobStreamClipGBufPsBlob, VobStreamOpaqueGBufPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobIndirectPSOStream, DepthPrepassVobNoAlphaPSOStream, DepthPrepassVobGBufPSOStream, DepthPrepassVobGBufOpaquePSOStream;
        // ...of the lit VOB / attachment passes (VSMain / VSMainAttach -> PSMainBindless)...
        Microsoft::WRL::ComPtr<ID3DBlob>            VobStreamLitVsBlob, VobStreamAttachLitVsBlob, VobStreamLitPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobIndirectPSOStream, VobAttachPSOStream;
        // ...and of the node-attachment prepass (VSDepthAttach / VSDepthAttachGBuf under VOB_CMD_STREAM).
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassVobAttachPSOStream, DepthPrepassVobAttachNoAlphaPSOStream,
                                                   DepthPrepassVobAttachGBufPSOStream, DepthPrepassVobAttachGBufOpaquePSOStream;
        // Unlit BLENDED instanced VOBs (cobwebs, hanging cloth) — port of D3D11's DrawFrameAlphaMeshes. Same
        // VSMain + input layout as VobIndirectPSO, but PSAlphaBlendBindless (no alpha clip, real alpha out) and
        // blended without depth-write. Two PSOs for the two blend alpha funcs D3D11 peels VOB materials out for
        // (BLEND / ADD). Optional: if the shader fails to compile these stay null and BuildVobDrawCommands
        // leaves the materials in the opaque set rather than dropping them.
        Microsoft::WRL::ComPtr<ID3DBlob>            VobAlphaPsBlob;            // PSAlphaBlendBindless
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobAlphaBlendPSO;          // zMAT_ALPHA_FUNC_BLEND
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobAlphaAddPSO;            // zMAT_ALPHA_FUNC_ADD
        // Lit quad marks (zCQuadMark): RootSig + World.hlsl ShadeWorld, own VS/PS for the input layout and the
        // fade alpha. Blend-keyed like the FX cache because the marks carry Gothic's per-material alpha funcs.
        Microsoft::WRL::ComPtr<ID3DBlob>            QuadMarkVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            QuadMarkPsBlob;   // PSQuadMark
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> QuadMarkPipelines;
        // [Debug] VertexPulling A/B: twins of the world-VB PSOs above, VERTEX_PULL=1 VS blobs and no input layout.
        // PullRootParam = the b9 root constant carrying the world VB's heap index (appended last).
        UINT PullRootParam = UINT_MAX;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull, DepthPrepassVsBlobPull, DepthPrepassGBufVsBlobPull;
        Microsoft::WRL::ComPtr<ID3DBlob>            CasterVsBlobPull;   // DepthPrepass.hlsl VSWorldCaster: the CSM world casters, without the POM loads
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOPull, OpaquePSOPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassPSOPull, DepthPrepassNoAlphaPSOPull, DepthPrepassGBufPSOPull;
        // ...and of the VOB / attachment arena draws (VobVertexPull.hlsl); the per-mesh-VB paths keep the IA PSOs above.
        VobPullRoots VobPull;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobVsBlobPull, VobAttachVsBlobPull, DepthPrepassVobVsBlobPull, DepthPrepassVobAttachVsBlobPull,
                                                    DepthPrepassVobGBufVsBlobPull, DepthPrepassVobAttachGBufVsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobIndirectPSOPull, VobAttachPSOPull, DepthPrepassVobIndirectPSOPull, DepthPrepassVobNoAlphaPSOPull,
                                                    DepthPrepassVobAttachPSOPull, DepthPrepassVobAttachNoAlphaPSOPull, DepthPrepassVobGBufPSOPull,
                                                    DepthPrepassVobAttachGBufPSOPull;
        // World tessellation (pulled VS + HS/DS, PATCH topology), main view only. TessRootParam = b11 WorldTessCB root CBV (appended last).
        UINT TessRootParam = UINT_MAX;
        bool TessFailed = false;
        Microsoft::WRL::ComPtr<ID3DBlob>            TessVsBlob, TessHsBlob, TessDsBlob, TessDepthDsBlob, TessGBufDsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> TessPSO, TessOpaquePSO, TessDepthPrepassPSO, TessDepthPrepassNoAlphaPSO, TessDepthPrepassGBufPSO;
        bool TessReady() const {
            // The G-buffer twin is only needed while the flat G-buffer prepass exists
            return !TessFailed && TessPSO && TessOpaquePSO && TessDepthPrepassPSO && TessDepthPrepassNoAlphaPSO
                && ( TessDepthPrepassGBufPSO || !DepthPrepassGBufPSO );
        }
    };
    // Water (transparent world surfaces): own root sig, the alpha-blended color PSO, plus a depth-only
    // prepass PSO (same root sig + VB/IB, lean position-only layout) that lays the water surface down in
    // the main depth buffer before the blended pass — mirrors D3D11's water Z-prepass, which the depth-
    // reading post passes (height fog, god rays) depend on.
    struct WaterPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassPSO;      // reuses VsBlob — see CreateWater()
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassPsBlob;   // PSDepth (writes nothing)
        // [Debug] VertexPulling A/B twins (see WorldPipeline::PullRootParam).
        UINT PullRootParam = UINT_MAX;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull, OceanVsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOPull, DepthPrepassPSOPull, OceanPSOPull, OceanDepthPrepassPSOPull;
        // Simulated ocean (D3D12Ocean.h): the same draws through VSOcean/HSOcean/DSOcean as 3-point patches. Optional: null when the
        // device has no tessellation, in which case the sea keeps the vertex waves.
        Microsoft::WRL::ComPtr<ID3DBlob>            OceanVsBlob, OceanHsBlob, OceanDsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> OceanPSO, OceanDepthPrepassPSO;
        // Tessellated wave water (WaterTessellation): VSOcean control points through HSWater/DSWater, plus pull twins. Optional like the ocean.
        Microsoft::WRL::ComPtr<ID3DBlob>            TessHsBlob, TessDsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> TessPSO, TessDepthPrepassPSO, TessPSOPull, TessDepthPrepassPSOPull;
        // Visibility twins of every prepass PSO above (PSVisible, no depth write): flag the SSR copy gate when any water
        // pixel survives the opaque depth. Optional: null keeps the CPU-side "water in the frame list" test.
        Microsoft::WRL::ComPtr<ID3DBlob>            VisiblePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VisPSO, VisPSOPull, OceanVisPSO, OceanVisPSOPull, TessVisPSO, TessVisPSOPull;
    };
    // 2D UI / HUD family: one root sig (b0 viewport consts, t0 SRV, b1 FF state) + one VS/PS pair.
    // PSOs are built per (blend,depth) key on demand and cached. Vertex ring buffers stay in the engine.
    struct UIPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;      // compiled once; reused for every blend PSO
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobMaxZ;  // FORCE_MAX_Z variant — sky pass (STAGE_DRAW_SKY)
        // FF_VB_LAYOUT variants: consume Gothic's native 28-byte Gothic_XYZRHW_DIF_T1_Vertex directly off the
        // IA (DrawVertexBufferFF), so the D3D7 FF vertex buffer never has to be read back and converted.
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobFF;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobFFMaxZ;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlobHdr;   // LINEARIZE_OUTPUT variant — sky pass writes into the linear HDR scene target
        std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> Pipelines; // key = Blend | Depth<<32 | Cull<<34 | RtvIsHdr<<36 | MaxZ<<37 | FrontCCW<<38 | FFLayout<<39
    };
    // Native 2D UI (UIRenderer2D): bindless root sig + one VS/PS pair; PSOs keyed by blend class and target.
    struct UI2DPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlobHdr;   // LINEARIZE_OUTPUT, for UI drawn into the HDR scene target
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> Pipelines; // key = EUIBlend2D | RtvIsHdr<<8
    };
    /** The inventory item PSOs' vertex shaders: bound static meshes, the arena's static meshes through the
        draw-only ExecuteIndirect (command stream), skinned meshes. */
    enum class EInventoryItemVs : uint32_t { Static = 0, Skinned = 1, StaticStream = 2 };
    // Inventory item previews (UIRenderer2D item batches): one bindless root sig, static/skinned PSOs, and the
    // indirect signature the static sub-meshes are submitted through.
    struct InventoryItemPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature>    RootSig;
        Microsoft::WRL::ComPtr<Rhi::CommandSignature> CmdSig;   // DrawIndexed only; { instance, texture } via the stream
        Microsoft::WRL::ComPtr<ID3DBlob>               VsStaticBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>               VsStaticStreamBlob;   // reads the commands as vertex slot 1
        Microsoft::WRL::ComPtr<ID3DBlob>               VsSkinnedBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>               PsBlob;
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> Pipelines; // key = EInventoryItemVs
    };
    // Particle (PFX) billboards: one root sig + one VS/PS pair; PSOs built per BlendKey on demand.
    // Instance ring buffers stay in the engine.
    struct ParticlePipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;  // compiled once; reused for every blend PSO
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> Pipelines; // key = BlendKey (| bit 31 = pulled twin)
        // [Debug] VertexPulling A/B: VERTEX_PULL=1 VS (no input layout). PullRootParam = t1 instance-ring root SRV, +1 = b3 { first instance }.
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull;
        UINT PullRootParam = UINT_MAX;
    };
    // Decal sprites: own root sig (b0 ViewProj + t0 SRV + s0 clamp). Two pixel shaders — opaque/alpha-test
    // (fixed LitPSO, depth-write) and transparent (BlendPipelines cache per Gothic blend mode, depth-read-only).
    // The shared unit-quad VB + instance ring buffers stay in the engine.
    struct DecalPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            LitPsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            BlendPsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            LitPsBlobPull, BlendPsBlobPull;   // DECAL_BINDLESS: texture slot from the pulled instance
        Microsoft::WRL::ComPtr<Rhi::PipelineState> LitPSO;   // opaque/alpha-test, depth-write on
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> BlendPipelines; // key = BlendKey (| bit 31 = pulled twin)
        // [Debug] VertexPulling A/B: VERTEX_PULL=1 VS + LitPSOPull. PullRootParam = t6 quad VB root SRV, +1 = t7 instance ring, +2 = b8 { first instance }.
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> LitPSOPull;
        UINT PullRootParam = UINT_MAX;
    };
    // Skinned skeletal meshes (animated NPCs/monsters): own root sig (b0 ViewProj consts, b1 instance CBV,
    // b2 bone-palette CBV, Forward+ light SRVs, CSM + point-shadow tables, bindless material indices). Lit PSO +
    // a depth-prepass PSO (color masked off). The depth-prepass VS also drives the CSM skeletal shadow caster
    // (built in D3D12ShadowMap::Init). The per-frame skeletal CB ring (instance + bones) stays in the engine.
    struct SkeletalPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;                // lit opaque skinned
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassPSO;    // depth-only skinned (color write mask 0)
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassVsBlob;  // also reused by the CSM skeletal shadow caster
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassPsBlob;
        // No-pixel-shader variant of the above — see World.DepthPrepassNoAlphaPSO for why and how it is selected.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassNoAlphaPSO;
        // G-buffer prepass variant (motion vectors + normals) — the posed previous-frame position gives a swung
        // limb true per-vertex velocity. Optional: null falls back to DepthPrepassPSO above.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassGBufPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassGBufVsBlob;  // VSDepthGBuf
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassGBufPsBlob;  // PSDepthClipGBuf
        // Opaque-prefix twin (PSDepthOpaqueGBuf, no clip; see World.DepthPrepassGBufOpaquePSO). Optional.
        Microsoft::WRL::ComPtr<ID3DBlob>            DepthPrepassGBufOpaquePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassGBufOpaquePSO, DepthPrepassGBufOpaquePSOPull;
        // [Debug] VertexPulling A/B twins (Skeletal.hlsl VERTEX_PULL=1, no input layout); PullRootParam = the b11 stream-base constant (appended last).
        UINT PullRootParam = UINT_MAX;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull, DepthPrepassVsBlobPull, DepthPrepassGBufVsBlobPull;   // the CSM casters reuse DepthPrepassVsBlobPull
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOPull, DepthPrepassPSOPull, DepthPrepassNoAlphaPSOPull, DepthPrepassGBufPSOPull;
        // SKEL_CMD_STREAM twins of the pulled prepass PSOs (include/SkelCmdStream.hlsl): the SkeletalDrawCommand is vertex
        // slot 2, so the skeletal ExecuteIndirects are draw-only. The CSM casters build theirs over StreamDepthVsBlob.
        Microsoft::WRL::ComPtr<ID3DBlob>            StreamDepthVsBlob, StreamDepthClipPsBlob, StreamShadowClipPsBlob,
                                                    StreamGBufVsBlob, StreamClipGBufPsBlob, StreamOpaqueGBufPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthPrepassPSOStream, DepthPrepassNoAlphaPSOStream,
                                                    DepthPrepassGBufPSOStream, DepthPrepassGBufOpaquePSOStream;
        // ...and of the lit pass (VSMain -> PSMain).
        Microsoft::WRL::ComPtr<ID3DBlob>            StreamLitVsBlob, StreamLitPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOStream;
    };
    // Point-light shadow cubes: one root sig (6-face view-proj CBV at b0), three VS/PS blobs, and three single-pass
    // 6-face caster PSOs (world, VOB, and compute-skinned skeletals through the world VS). The cube
    // ARRAY textures, per-slot DSV heaps, array SRV, and per-frame face-CB / VOB-instance rings are GPU resources
    // and stay in the engine.
    struct PointShadowPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;          // all casters (b0 face CBV, b1 diffuse slot, s0)
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;            // VSCube (world)
        Microsoft::WRL::ComPtr<ID3DBlob>            VobVsBlob;         // VSCubeVob (step-rate-6 instance stream)
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;            // PSCubeClip (void, alpha-clip) — shared
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterWorldPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterVobPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterSkeletalPSO;
        // No-pixel-shader twins (`PS = {}`) of the three above, for casters whose diffuse has no alpha channel
        // and therefore cannot be cut out by PSCubeClip. Six faces per caster makes this the shadow pass with
        // the most to gain from the hardware's depth-only fast path. Null => the recorder keeps clipping
        // everything. See D3D12ShadowMap::m_CasterWorldNoAlphaPSO for the full rationale.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterWorldNoAlphaPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterVobNoAlphaPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterSkeletalNoAlphaPSO;
        // [Debug] VertexPulling A/B: the world caster pulling the world VB (VSCubeWorldPull); the skinned casters stay on IA.
        UINT PullRootParam = UINT_MAX;
        Microsoft::WRL::ComPtr<ID3DBlob>            WorldVsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterWorldPSOPull, CasterWorldNoAlphaPSOPull;
        // VSCubeSkinnedPull for the posed-stream skinned casters (b9 = stream base, b10.x = posed vertex base).
        Microsoft::WRL::ComPtr<ID3DBlob>            SkinnedVsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterSkeletalPSOPull, CasterSkeletalNoAlphaPSOPull;
        // VSCubeVobPull for the arena runs (attachments, GPU-scene points); the per-mesh-VB VOB draws keep CasterVobPSO.
        VobPullRoots VobPull;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobVsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterVobPSOPull, CasterVobNoAlphaPSOPull;
        // CUBE_CMD_STREAM twins of the pulled world / VOB casters (PointShadow.hlsl): the GPU-built cube commands draw
        // through the draw-only signature with the command buffer as vertex slot 1. Optional: null keeps b1 / b10.
        // The skinned twins serve the CPU-written skinned-body casters (D3D12PointShadows' caster ring).
        Microsoft::WRL::ComPtr<ID3DBlob>            StreamWorldVsBlob, StreamVobVsBlob, StreamSkinnedVsBlob, StreamPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasterWorldPSOStream, CasterWorldNoAlphaPSOStream, CasterVobPSOStream, CasterVobNoAlphaPSOStream,
                                                   CasterSkeletalPSOStream, CasterSkeletalNoAlphaPSOStream;
    };

    // Bink video playback (zBinkPlayer): own root sig (b0 viewport consts, t0-t2 YUV planes SRV table, static
    // linear sampler). Single fixed PSO — no blend/depth variants needed (zBinkPlayer always draws an opaque,
    // non-depth-tested fullscreen-ish quad; see D3D12GraphicsEngine::DrawVertexArray's PS_Video branch).
    struct VideoPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
    };

    // Bloom pyramid (P2.11): prefilter/downsample share one root sig+PSO pair each (t0 SRV table, u0 UAV table,
    // b0 8x32-bit BloomConstantBuffer), upsample has its own root sig (t0+t1 SRV table) + PSO. Composite is a
    // fullscreen-triangle graphics pass (additive blend) that adds the finished mip-0 pyramid onto the HDR scene
    // color. Pyramid textures (resolution-dependent, recreated on resize) stay in the engine.
    struct BloomPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> DownRootSig;   // prefilter + downsample (shared layout)
        Microsoft::WRL::ComPtr<Rhi::RootSignature> UpRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob> PrefilterCsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob> DownsampleCsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob> UpsampleCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PrefilterPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DownsamplePSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> UpsamplePSO;
        Microsoft::WRL::ComPtr<Rhi::RootSignature> CompositeRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob> CompositeVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob> CompositePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CompositePSO;
    };

    // Simple screen-space AO (SSAO/"SAO" — plan item #4). Forward+ has no GBuffer normals, so the main pass
    // reconstructs view-space normals from neighbouring depth samples (Shaders/D3D12/SSAO.hlsl CSMain); a
    // depth-aware separable blur (CSBlur, run horizontal then vertical) denoises the raw estimate. Both passes
    // share one root-sig SHAPE (b0 32-bit consts, one SRV descriptor table, one UAV descriptor table) but differ
    // in table width (main: 1 SRV; blur: 2 SRVs), so each gets its own root signature. Resolution-dependent
    // textures (m_AOMask/m_AOBlurTemp) and their heap slots stay in the engine, like the bloom pyramid.
    // Screen-space GI (Shaders/D3D12/SSGI.hlsl): trace, temporal and blur compute PSOs over one bindless root sig.
    struct SsgiPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            TraceCsBlob, TemporalCsBlob, BlurCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> TracePSO, TemporalPSO, BlurPSO;
    };
    // Probe-volume GI (Shaders/D3D12/DDGI.hlsl): ray trace and the two atlas updates; ray-query devices only.
    struct DdgiPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            TraceCsBlob, IrradianceCsBlob, DistanceCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> TracePSO, IrradiancePSO, DistancePSO;
    };

    struct AOPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> MainRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            MainCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> MainPSO;
        Microsoft::WRL::ComPtr<Rhi::RootSignature> BlurRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            BlurCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> BlurPSO;
    };

    // Intel XeGTAO (Shaders/D3D12/XeGTAO.hlsl + the vendored XeGTAO.h/.hlsli) — what AOMode::AO_ASSAO selects
    // on D3D12. Eight compute pipelines over ONE root signature: prefilter (raw depth -> view depth + 4 MIPs),
    // generate-normals (from the same depth), the GTAO integral at four quality levels, and the edge-aware
    // denoise in a non-final and a final variant. Fully bindless (SM6.6 ResourceDescriptorHeap) like the TAA
    // resolve, so there are no descriptor tables and every pass rebinds nothing but two root-constant blocks.
    // Non-fatal — RenderGTAO() guards on the PSOs and falls back to the simple SSAO path.
    struct GtaoPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        // Nearest-neighbour 2x depth decimation, used only when AoResolution == Half - see D3D12GTAO.cpp.
        Microsoft::WRL::ComPtr<ID3DBlob>            DownsampleCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DownsamplePSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            PrefilterCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PrefilterPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            NormalsCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> NormalsPSO;
        // [0]=Low, [1]=Medium, [2]=High, [3]=Ultra — indexed by GTAOSettings::QualityLevel.
        Microsoft::WRL::ComPtr<ID3DBlob>            MainCsBlob[4];
        Microsoft::WRL::ComPtr<Rhi::PipelineState> MainPSO[4];
        Microsoft::WRL::ComPtr<ID3DBlob>            DenoiseCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DenoisePSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            DenoiseLastCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DenoiseLastPSO;
    };

    // Motion-vector G-buffer support passes (D3D12Motion.cpp). The per-object velocity/normal writes themselves
    // ride the World/Skeletal *GBuf prepass PSOs above; these two are the fill and the debug view:
    //   Fill  — CameraVelocity.hlsl CSMain: camera-only velocity for every pixel the prepass never covered.
    //   Debug — MotionDebug.hlsl: fullscreen overlay of the velocity or normal target (DisplayVelocity setting).
    // The velocity/normal textures and their heap slots live in the engine, like the bloom/AO pyramids.
    // Temporal anti-aliasing resolve (Shaders/D3D12/TAAResolve.hlsl — Intel's TAA, MIT). One compute pipeline;
    // 16 root constants and fully bindless, so there are no descriptor tables to rebind. The history pair and
    // the previous-depth snapshot are GPU resources and live in the engine (D3D12Taa.cpp).
    struct TaaPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            CsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
    };

    // Depth of field (Shaders/D3D12/DoF.hlsl — the port of D3D11PFX_DepthOfField::RenderCS). Three passes
    // over ONE root signature (b0 16 root constants, fully bindless like the TAA resolve): the 1x1 focus
    // resolve and the half-res blur in compute, then the full-res composite as a blended fullscreen draw
    // into the scene-colour target. The blur has two variants, selected at runtime by
    // RendererSettings.DoFGaussBlur exactly as on D3D11 — the 48-tap bokeh spiral (BlurPSO) or the cheap
    // separable Gaussian (GaussPSO horizontal + GaussVPSO vertical, the DOF_GAUSS_BLUR macro). The focus ping-pong pair and the half-res blur
    // target are GPU resources and live in the engine (D3D12DoF.cpp), like the bloom pyramid / TAA history.
    struct DoFPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            FocusCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> FocusPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            BlurCsBlob;       // 48-tap bokeh spiral
        Microsoft::WRL::ComPtr<Rhi::PipelineState> BlurPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            GaussCsBlob;      // DOF_GAUSS_BLUR: horizontal Gaussian
        Microsoft::WRL::ComPtr<Rhi::PipelineState> GaussPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            GaussVCsBlob;     // + DOF_GAUSS_VERTICAL: vertical Gaussian
        Microsoft::WRL::ComPtr<Rhi::PipelineState> GaussVPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositeVsBlob;  // fullscreen triangle
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositePsBlob;  // blends over the scene colour
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CompositePSO;     // graphics, not compute
    };

    struct MotionPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> FillRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            FillCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> FillPSO;
        Microsoft::WRL::ComPtr<Rhi::RootSignature> DebugRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            DebugVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            DebugPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DebugPSO;
    };

    // Sky image-based lighting — the indirect-light source for the Forward+ PBR shaders (Shaders/D3D12/
    // SkyIbl.hlsl). Two root sigs: the radiance pass writes mip 0 from constants only (b0 20 root consts,
    // u0 UAV table); the prefilter and irradiance passes share one shape (b1 4 root consts, t0 mip-0 SRV
    // table, u0 UAV table) since both read the same source cube and write one face slice. The cubes and
    // their heap slots live in the engine (D3D12SkyIbl.cpp), like the bloom/AO pyramids.
    struct SkyIblPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RadianceRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            RadianceCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> RadiancePSO;     // analytic sky -> env cube mip 0
        Microsoft::WRL::ComPtr<Rhi::RootSignature> FilterRootSig;   // shared by both passes below
        Microsoft::WRL::ComPtr<ID3DBlob>            PrefilterCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PrefilterPSO;    // GGX importance sample -> env cube mips 1..N
        Microsoft::WRL::ComPtr<ID3DBlob>            IrradianceCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> IrradiancePSO;   // cosine convolve -> irradiance cube
    };

    // Procedural atmospheric-scattering sky dome (Shaders/D3D12/Sky.hlsl) — the replacement for Gothic's
    // fixed-function sky, drawn as ONE indexed draw over GSky's static unit sphere. Own bindless root sig
    // (b0 ViewProj, b1 Atmosphere CBV, b2 World, b3 cloud/night SRV heap slots, static linear-wrap s0). Two
    // PSOs differing only in pixel shader: the camera is either inside the atmosphere shell (PSMain, the
    // in-game case) or above it (PSMainOuter) — the same split D3D11's DrawSky makes between PS_Atmosphere
    // and PS_AtmosphereOuter. The dome's vertex/index buffers belong to GSky, not here.
    struct SkyPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;        // PSMain      (AC_CameraHeight <= AC_OuterRadius)
        Microsoft::WRL::ComPtr<ID3DBlob>            OuterPsBlob;   // PSMainOuter (above the shell)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> OuterPSO;
        // [Debug] VertexPulling A/B twins (VSMain VERTEX_PULL=1, no input layout). PullRootParam = the t0 dome-VB root SRV (offset 0).
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOPull, OuterPSOPull;
        UINT PullRootParam = UINT_MAX;
    };

    // SMAA anti-aliasing (runtime toggle, RendererSettings.AntiAliasingMode == AA_SMAA). One bindless root
    // sig (b0 root consts { RT_METRICS + 5 SRV heap indices }, static linear+point clamp samplers,
    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) shared by all three fullscreen passes. Edge/Blend PSOs target an
    // R8G8B8A8 intermediate; the final Neighborhood PSO targets DisplayFormat. Area/search
    // LUTs and the resolution-dependent color/edges/blend textures are GPU resources and live in the engine.
    struct SmaaPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            EdgeVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            EdgePsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            BlendVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            BlendPsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            NeighborVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            NeighborPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> EdgePSO;      // pass 1: color -> edges (R8G8B8A8)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> BlendPSO;     // pass 2: edges+LUTs -> blend weights (R8G8B8A8)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> NeighborPSO;  // pass 3: color+blend -> display target (DisplayFormat)
        // Integrated GPUs ([Debug] ReducedSmaaOverride): passes 1+2 with the preset capped at MEDIUM. Pass 3 does not
        // depend on the preset. Both sets exist at once, so switching needs no shader reload.
        Microsoft::WRL::ComPtr<Rhi::PipelineState> ReducedEdgePSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> ReducedBlendPSO;
    };

    // Gothic FX geometry — quad marks (zCQuadMark) and poly strips (weapon/spell trails, lightning). Both are
    // CPU-built ExVertexStruct triangle lists drawn unlit with a per-draw blend mode, so they share one root
    // signature (b0 ViewProj, b1 World, b2 bindless diffuse + alpha-test flag, static aniso-wrap s0,
    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) and one blend-keyed PSO cache — same pattern as the decal/particle/
    // world-transparency caches. See Shaders/D3D12/Fx.hlsl and D3D12Fx.cpp.
    struct FxPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> BlendPipelines;
    };

    // Post-tonemap sharpening (RendererSettings.SharpeningMode; SHARPEN_CAS is the shipped default on both
    // backends). One bindless root sig (b0 root consts { CAS const0/const1, source SRV heap index, strength,
    // resolution }, static linear-clamp sampler, CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) shared by both modes;
    // both are fullscreen-triangle passes writing the display target (DisplayFormat) from the LDR copy.
    struct SharpenPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            SimplePsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            CasPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> SimplePSO;   // SHARPEN_SIMPLE (unsharp mask)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CasPSO;      // SHARPEN_CAS (FidelityFX CAS)
    };

    // Final brightness/contrast correction on the finished image, UI included (D3D11 does this in its last
    // swapchain blit). Bindless root sig: b0 root consts { source SRV heap index, brightness, gamma,
    // encoded headroom }, no sampler (the pass is a 1:1 Load()). Writes the display target (DisplayFormat).
    struct GammaCorrectPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSO;
    };

    // Underwater screen effect (only while GothicAPI::IsUnderWater()) — port of
    // D3D11GraphicsEngine::DrawUnderwaterEffects. Two root sigs because the passes straddle compute and
    // graphics: the separable quarter-res Gaussian is compute (b0 12 root consts, static linear-clamp s0),
    // the full-res distorted composite is a fullscreen-triangle graphics pass writing the display target
    // (b0 4 root consts, static linear-clamp s0 + linear-wrap s1). Both are bindless
    // (CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED). The quarter-res scratch textures live in the engine.
    // See Shaders/D3D12/Underwater.hlsl and D3D12Underwater.cpp.
    struct UnderwaterPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> BlurRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            BlurCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> BlurPSO;         // one PSO, run twice (H then V)
        Microsoft::WRL::ComPtr<Rhi::RootSignature> CompositeRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositeVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CompositePSO;    // blurred + distortion -> display target
    };

    // Height fog + god rays (plan item #5) — the D3D12 port of D3D11's PostFX composition pass. Two
    // quarter-res compute passes build the god-ray texture (Shaders/D3D12/GodRays.hlsl CSMask/CSZoom, sharing
    // one bindless compute root sig: b0 12 root consts + one static linear-clamp sampler), then a single
    // fullscreen premultiplied-alpha graphics pass (Shaders/D3D12/HeightFog.hlsl) blends the fog and adds the
    // rays straight onto m_SceneColor — no scene-color copy, unlike D3D11 (see the shader's file header).
    // The quarter-res textures live in the engine (resolution-dependent), like the bloom/AO pyramids.
    struct FogPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> GodRayRootSig;   // shared by both compute passes
        Microsoft::WRL::ComPtr<ID3DBlob>            MaskCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> MaskPSO;         // scene color + depth -> mask
        Microsoft::WRL::ComPtr<ID3DBlob>            ZoomCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> ZoomPSO;         // mask -> radially blurred rays
        Microsoft::WRL::ComPtr<Rhi::RootSignature> CompositeRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositeVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CompositePSO;    // fog (alpha) + rays (additive) -> scene color
        // Half-resolution fog ([Debug] HalfResFogOverride): PSFogHalf -> RGBA16F half target (no blend), then
        // PSUpsample blends it like CompositePSO. Same root signature as the composite.
        Microsoft::WRL::ComPtr<ID3DBlob>            HalfPsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            UpsamplePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> HalfPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> UpsamplePSO;
        // The viewer's sky visibility once per frame (PSViewerSkyVis -> 1x1 R32F). Same root signature.
        Microsoft::WRL::ComPtr<ID3DBlob>            SkyVisPsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> SkyVisPSO;
    };

    // Low clouds (Shaders/D3D12/LowClouds.hlsl): half-res compute march + fullscreen premultiplied composite.
    struct LowCloudPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> GenerateRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            GenerateCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> GeneratePSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            NoiseCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> NoisePSO;          // fills the 3D noise once (GenerateRootSig)
        Microsoft::WRL::ComPtr<Rhi::RootSignature> CompositeRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositeVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CompositePSO;
    };

    // Fog zone volumes (Shaders/D3D12/FogZones.hlsl): half-res compute march + fullscreen premultiplied composite.
    struct FogZonePipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> GenerateRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            GenerateCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> GeneratePSO;
        Microsoft::WRL::ComPtr<Rhi::RootSignature> CompositeRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositeVsBlob;
        Microsoft::WRL::ComPtr<ID3DBlob>            CompositePsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> CompositePSO;
    };

    // GPU-driven instanced-VOB culling. The CPU-side collection only distance-culls (see
    // RndCullContext::drawFlags.SkipVobFrustumCull); these four compute passes do the rest on the GPU:
    // Shaders/D3D12/HiZ.hlsl builds a min-reduced (conservative, reversed-Z) depth pyramid from the
    // WORLD-MESH depth prepass, then Shaders/D3D12/VobCull.hlsl frustum+occlusion-tests every instance,
    // compacts the survivors, and rewrites DrawIndexedInstanced::InstanceCount in the ExecuteIndirect
    // argument buffer. Resolution-dependent Hi-Z textures + the cull buffers live in the engine.
    struct CullPipeline {
        // Hi-Z build: one bindless root sig (b0 = 4 root consts, no tables), two entry points.
        Microsoft::WRL::ComPtr<Rhi::RootSignature> HiZRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            HiZCopyCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> HiZCopyPSO;      // full-res depth -> mip 0 (half res)
        Microsoft::WRL::ComPtr<ID3DBlob>            HiZReduceCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> HiZReducePSO;    // mip N-1 -> mip N
        // Cull + compact: b0 24 root consts (ViewProj + Hi-Z params), t0/t1 root SRVs, u0/u1 root UAVs.
        Microsoft::WRL::ComPtr<Rhi::RootSignature> VobCullRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobCullCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobCullPSO;
        // Same shader at the no-motion instance stride; see VobInstanceStride().
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobCullNoMotionPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobCullNoMotionCsBlob;
        // Indirect-arg patch: b0 4 root consts, t0 root SRV (per-visual counts), u0 root UAV (arg buffer).
        Microsoft::WRL::ComPtr<Rhi::RootSignature> PatchRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            PatchCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PatchPSO;
        // GPU scene (D3D12GpuScene): CSCull over the persistent table, then CSBuildArgs generates the commands.
        Microsoft::WRL::ComPtr<ID3DBlob>            VobCullSceneCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobCullScenePSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobCullSceneNoMotionCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobCullSceneNoMotionPSO;
        Microsoft::WRL::ComPtr<Rhi::RootSignature> SceneArgsRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            SceneArgsCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> SceneArgsPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            SceneClearCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> SceneClearPSO;
        // Shadow-cascade casters from the same table: CSCull (VOB_SHADOW), then CSBuildCasterArgs.
        Microsoft::WRL::ComPtr<ID3DBlob>            VobCullCasterCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobCullCasterPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            SceneCasterArgsCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> SceneCasterArgsPSO;
        // Point-light bakes from the same table: CSCullSphere (+ its counter clear), then CSBuildCubeArgs.
        Microsoft::WRL::ComPtr<ID3DBlob>            VobCullSphereCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobCullSpherePSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            VobSphereClearCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> VobSphereClearPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            SceneCubeArgsCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> SceneCubeArgsPSO;
        // GPU world mesh (D3D12GpuWorld): b0 31 consts, b1 ext CBV, t0-t6 root SRVs, u0-u4 root UAVs.
        Microsoft::WRL::ComPtr<Rhi::RootSignature> WorldCullRootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            WorldCullCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> WorldCullPSO;
        Microsoft::WRL::ComPtr<ID3DBlob>            WorldClearCsBlob;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> WorldClearPSO;
    };

    // Debug/editor lines (D3D12LineRenderer): one root sig (b0 ViewProj, b1 viewport) + one VS/PS set,
    // two PSOs. WorldPSO is the depth-tested world-space list (reversed-Z, GREATER_EQUAL, no depth write);
    // ScreenPSO is the pre-transformed xyzrhw list with depth off. Both are LINE topology, alpha-blended,
    // and target the swapchain backbuffer (they run after the tonemap resolve). The per-frame vertex ring
    // is a GPU resource and stays in the engine.
    struct LinePipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;        // VSMain   (world space)
        Microsoft::WRL::ComPtr<ID3DBlob>            ScreenVsBlob;  // VSScreen (xyzrhw)
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;        // PSMain   (pass-through vertex color)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> WorldPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> ScreenPSO;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> OverlayPSO;   // world space, depth off (editor gizmos)
    };

    // Alpha-blended world-mesh surfaces (ice, glass, magic barriers) peeled out of the opaque world pass —
    // the port of D3D11's DrawMeshInfoListAlphablended. Own (small) root sig so the shared World.RootSig's
    // root-DWORD budget and its ExecuteIndirect command signatures stay untouched: b0 ViewProj, b5 the
    // per-material FF texture factor, b6 the bindless material indices (only MatDiffuseIndex is read).
    // One VS/PS pair; the blend PSOs are built per Gothic blend mode on demand (like Decal/Particle), and
    // DepthFillPSO is the color-masked depth-only re-draw D3D11 issues after the blended list so the
    // depth-reading post passes (height fog, god rays) see these surfaces.
    struct WorldTransparencyPipeline {
        // Which D3D11 pixel shader this draw stands in for. D3D11 picks these in BindShaderForTexture off
        // the material TYPE, then runs all three through the same DrawMeshInfoListAlphablended body.
        enum class EKind : uint32_t {
            Simple = 0,   // PS_Simple_FF     — blended world surfaces (ice, glass); reads the FF texture factor
            Foam   = 1,   // PS_WaterfallFoam — MT_WaterfallFoam; own day/night tint, ignores the texture factor
            Portal = 2,   // PS_PortalDiffuse — MT_Portal (G1 forest portals); distance fade, needs a VIEW-space VS
            Env    = 3,   // PS_EnvMap        — ZenGin's env-map overlay stage, drawn ON TOP of a Simple draw
        };
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlob;         // VSTransparent — Simple + Foam + the depth fill
        Microsoft::WRL::ComPtr<ID3DBlob>            PortalVsBlob;   // VSTransparentPortal (also outputs view-space pos)
        Microsoft::WRL::ComPtr<ID3DBlob>            EnvVsBlob;      // VSTransparentEnv (outputs world pos + normal)
        Microsoft::WRL::ComPtr<ID3DBlob>            PsBlob;         // PSTransparent
        Microsoft::WRL::ComPtr<ID3DBlob>            FoamPsBlob;     // PSTransparentFoam
        Microsoft::WRL::ComPtr<ID3DBlob>            PortalPsBlob;   // PSTransparentPortal
        Microsoft::WRL::ComPtr<ID3DBlob>            EnvPsBlob;      // PSTransparentEnv
        bool EnvRayQuery = false;   // EnvPsBlob traces reflections inline (RT_TRANSPARENT_REFLECT)
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthFillPSO;
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> BlendPipelines; // key = BlendKey | kind<<29 | depthWrite<<31
        // [Debug] VertexPulling A/B twins, same keys (see WorldPipeline::PullRootParam).
        UINT PullRootParam = UINT_MAX;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull, PortalVsBlobPull, EnvVsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> DepthFillPSOPull;
        std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<Rhi::PipelineState>> BlendPipelinesPull;
    };

    // RTV format every "display space" pass targets — the tonemap resolve, the 2D/FF UI, video, the inventory
    // preview, debug lines, SMAA's final pass and the sharpen pass. Normally the swapchain's own
    // B8G8R8A8_UNORM, i.e. those passes render straight onto the backbuffer. When the engine brings up real
    // HDR scanout it swaps this to R16G16B16A16_FLOAT before any Create*() runs, and those same passes then
    // render into the intermediate m_HdrDisplay buffer (extended-sRGB, values >1 allowed) which HdrEncode
    // converts to ST.2084 at present time. Fixed for the process lifetime — the HDR toggle needs a restart.
    DXGI_FORMAT DisplayFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    // The swapchain's format: kSdrBackBufferFormat, or kHdrBackBufferFormat with HDR scanout (HdrEncode's target).
    DXGI_FORMAT SwapchainFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

    // Stores non-owning device + shader-backend pointers; call once before any Create*().
    bool Init( Rhi::Device* device, D3D12ShaderBackend* shaders );

    // Re-runs every pipeline-state Create*() in the same dependency order D3D12GraphicsEngine::Init()
    // uses (World before Vob/DepthPrepass, which share World.RootSig; etc.) — the shader-hot-reload path.
    // Does NOT touch anything GPU-resource-shaped (buffers/textures live in the engine, per the class
    // comment); only blobs/root-signatures/PSOs. Every on-demand blend-keyed PSO cache (UI.Pipelines,
    // Particle.Pipelines, Decal.BlendPipelines, WorldTransparency.BlendPipelines, Fx.BlendPipelines,
    // World.QuadMarkPipelines) is cleared right after its owning Create*() call so the next GetOrCreate*()
    // rebuilds against the freshly compiled blob instead of quietly keeping a PSO built from the old one.
    //
    // CALLER'S RESPONSIBILITY: the GPU must be fully idle before this runs (every Create*() destroys the
    // previous blob/PSO ComPtr before the replacement is ready) and nothing may be recording into a
    // command list that could reference the pipelines this touches — see
    // D3D12GraphicsEngine::ApplyPendingShaderReload for the fence flush + rollback-on-failure this is
    // designed to be called from. Also, this is NOT reentrant on its own (no internal locking) — the
    // caller must guarantee only one reload runs at a time (ApplyPendingShaderReload does this by only
    // ever running at a single frame-boundary checkpoint).
    //
    // `hdrEncodeActive` mirrors Init()'s `m_HdrOutputActive`: only rebuild HdrEncode when real HDR
    // scanout is actually up (its RTV format is baked in at Init and never changes afterward).
    // On return, every pass whose name lands in `failedFatal` failed to rebuild — these are exactly the
    // passes Init() treats as fatal (would abort the whole engine on first bring-up); the caller should
    // roll the ENTIRE m_Pipelines back to its pre-reload snapshot rather than leave any of them null.
    // Passes in `failedOptional` failed too, but Init() already tolerates them individually (their PSO
    // ends up null/whatever it was and every draw site already guards on that) — no rollback needed for
    // those alone. Returns true only if failedFatal ended up empty.
    // `threads` > 1 runs the passes concurrently (a pass touches only its own struct; the World family, which shares
    // World.RootSig, is one sequential task), so each pass starts the moment its own shaders are compiled instead of
    // after all of them. 1 runs them one after the other on the calling thread.
    bool ReloadAll( bool hdrEncodeActive, bool sceneEnabled, std::vector<std::string>& failedFatal, std::vector<std::string>& failedOptional,
        unsigned threads = 1 );

    // --- Per-pass pipeline creation (pure pipeline state; no GPU buffers/textures) ---
    bool CreateWorld();        // shared world root sig + lit world-mesh PSO (must run before the two below)
    bool CreateDepthPrepass(); // depth-only world + instanced-VOB prepass PSOs (needs World.RootSig)
    bool CreateDepthPrepassGBuf(); // motion-vector + normal variants of the above (called by CreateDepthPrepass)
    bool CreateVob();          // lit instanced-VOB PSO (needs World.RootSig); buffers stay in the engine
    bool CreateUI();          // 2D/UI root sig + shaders; warms the default PSO (vertex buffers stay in engine)
    bool CreateUI2D();        // native 2D UI (UIRenderer2D): bindless root sig + shaders; warms the premultiplied PSO
    Rhi::PipelineState* GetOrCreateUI2DPipeline( EUIBlend2D blend, bool rtvIsHdr );
    bool CreateParticle();    // particle root sig + shaders; warms the alpha PSO (instance buffers stay in engine)
    bool CreateDecal();       // decal root sig + shaders + fixed lit PSO; warms alpha (quad/instance VBs stay in engine)
    bool CreateSkeletal();    // skinned root sig + lit + depth-prepass PSOs (skeletal CB ring stays in the engine)
    bool CreatePointShadow(); // point-shadow root sigs + shaders + 3 caster PSOs (cube textures/DSVs/rings stay in engine)
    bool CreateTonemap();     // fullscreen HDR->display resolve (dynamic exposure + SDR curve or HDR roll-off)
    bool CreateHdrEncode();   // extended-sRGB display buffer -> ST.2084/Rec.2020 swapchain (real-HDR scanout only)
    bool CreateLumAdapt();    // two-pass GPU luminance reduction + temporal adaptation (feeds Tonemap's exposure)
    bool CreateWater();       // alpha-blended water (own root sig: b0 ViewProj, t0, b1 fog, b2 water)
    bool CreateWaterSkyAverage();   // single-group sky average compute (b0 8 consts, bindless)
    bool CreateSsrGate();           // SsrGate.hlsl CSBegin/CSArgs/CSCopy (optional)
    bool CreateSspr();              // Sspr.hlsl CSClear/CSProject/CSResolve/CSDownsample (optional)
    bool CreateWaterRT();     // ray-traced water reflections (RayQuery compute); no-op without Caps::RayQuery
    bool CreateRtShadows();   // ray-traced sun + point-light shadow mask (RayQuery compute); no-op without Caps::RayQuery
    bool CreateRtScene();     // GPU scene -> TLAS instances (RtSceneInstances.hlsl); no-op without Caps::RayQuery
    bool CreateLightCull();   // Forward+ tiled light-cull compute (global compute root sig)
    bool CreatePreview();     // single-VOB inventory-item preview (own root sig: b0 ViewProj, b1 World, t0 diffuse)
    bool CreatePreviewSkeletal();   // same, for a skinned item visual (adds b2 bone palette)
    bool CreateInventoryItem();     // batched inventory item previews (D3D12InventoryItems.cpp); warms the static PSO
    Rhi::PipelineState* GetOrCreateInventoryItemPipeline( EInventoryItemVs vs );
    bool CreateBloom();       // prefilter/downsample/upsample compute + additive composite graphics pipeline
    bool CreateGhost();       // ghost/transparency VOBs (own root sig: b0 ViewProj, b1 World, b2 GhostAlpha, t0 diffuse)
    bool CreateGhostSkeletal(); // skeletal ghost VOBs (invisible NPCs): own root sig (b0 ViewProj, b1 inst CBV,
                                // b2 bone-palette CBV, b7 GhostAlpha, t0 diffuse); reuses Skeletal.hlsl's VSDepth
    bool CreateGrass();       // GVegetationBox instanced grass cards (own root sig: b0 ViewProj, t0/t1 grass+ground
                              // textures, b1 GrassCB, b2 fog, Forward+ lights, b4 shadow CB, t5 CSM shadow map)
    // The two Forward+ depth-prepass PSOs for grass; called by (and non-fatal to) CreateGrass, which passes its
    // own input layout through since both prepass VS variants consume it unchanged.
    bool CreateGrassDepthPrepass( const D3D12_INPUT_ELEMENT_DESC* layout, UINT layoutCount );
    bool CreateVideo();       // Bink YUV video playback (own root sig: b0 viewport consts, t0-t2 YUV planes)
    bool CreateSmaa();        // SMAA 3-pass AA (bindless root sig + edge/blend/neighborhood PSOs); textures stay in engine
    bool CreateSharpen();     // post-tonemap sharpen (bindless root sig + simple/CAS PSOs); LDR copy stays in engine
    bool CreateGammaCorrect(); // final brightness/contrast blit over the finished image (UI included)
    bool CreateUnderwater();  // underwater blur+distort (compute blur root sig + composite root sig); scratch stays in engine
    bool CreateFx();          // MUL quad marks + poly strips (own unlit root sig; warms the default blend PSO)
    // Lit quad marks: World.RootSig + World.hlsl VSQuadMark/PSMain, blend-keyed like the FX cache above.
    Rhi::PipelineState* GetOrCreateQuadMarkPipeline( const GothicBlendStateInfo& blend, bool depthWrite );
    // Blend-keyed PSO cache for the FX pass. depthWrite rides the key's top bit and cullBack the one below
    // it (BlendKey uses bits 0..28). cullBack is false for the flat/ribbon FX geometry (quad marks, poly
    // strips) and true for particle prog-meshes, which are closed 3D meshes D3D11 draws with SetDefaultStates.
    Rhi::PipelineState* GetOrCreateFxPipeline( const GothicBlendStateInfo& blend, bool depthWrite, bool cullBack = false );
    bool CreateAO();          // simple SSAO: main estimate + separable blur compute pipelines; textures stay in engine
    bool CreateGtao();        // Intel XeGTAO compute pipelines (AO_ASSAO on D3D12); textures stay in engine
    bool CreateMotion();      // motion-vector fill compute + debug-overlay pipelines; textures stay in engine
    bool CreateSsgi();        // screen-space GI compute pipelines; textures stay in engine
    bool CreateDdgi();        // probe-volume GI compute pipelines (ray queries); resources stay in engine
    bool CreateTaa();         // Intel TAA resolve compute pipeline; history buffers stay in engine
    bool CreateDoF();         // depth-of-field focus/blur compute + composite graphics; textures stay in engine
    bool CreateSkyIbl();      // sky IBL: analytic radiance + GGX prefilter + irradiance compute pipelines; cubes stay in engine
    bool CreateSky();         // procedural scattering sky dome (own bindless root sig + inner/outer PSOs); dome mesh is GSky's
    bool CreateFog();         // height fog + god rays: 2 god-ray compute PSOs + the fullscreen composition PSO
    bool CreateLowClouds();   // low clouds: the half-res march (compute) + the composite (fullscreen blend)
    bool CreateFogZones();    // fog zone volumes: the half-res march (compute) + the composite (fullscreen blend)
    bool CreateAdvanceRain(); // rain/snow particle advance compute (b0 32-bit consts, t0 static SRV, u0 dynamic UAV)
    bool CreateRainDraw();    // rain/snow billboard draw (b0 ViewProj, b1 particle info, t0/t1 root SRVs, no IA)
    bool CreateCull();        // Hi-Z build + GPU VOB cull/compact + indirect-arg patch compute pipelines
    bool CreateWorldCull();   // GPU world-mesh cluster cull (WorldCull.hlsl); non-fatal
    bool CreateWaterRipples();   // water wake ripple compute passes (Shaders/D3D12/WaterRipples.hlsl; b0 12 consts, bindless)
    bool CreateSnowTracks();     // footprint map + actor probe compute passes (Shaders/D3D12/SnowTracks.hlsl; b0 30 consts, bindless)
    bool CreateOcean();       // FFT ocean compute passes (Shaders/D3D12/Ocean.hlsl; b0 32 consts, everything else bindless)
    bool CreateMorphFold();   // GPU morph-mesh fold compute (b0 8 consts, t0-t2 root SRVs, u0 root UAV)
    bool CreateSkinning();    // compute skinning (b0 4 consts, t0-t3 root SRVs, u0-u1 root UAVs)
    bool CreateLines();       // debug/editor line lists (world-space depth-tested + screen-space xyzrhw)
    bool CreateWorldTransparency(); // alpha-blended world-mesh surfaces (own root sig; warms the alpha + depth-fill PSOs)

    // --- On-demand PSO cache lookups (called from the engine's draw path; create+cache on miss) ---
    // cullMode/frontCCW/rtvIsHdr/forceMaxZ default to the plain 2D/UI case (cull-none, clockwise-front,
    // backbuffer RTV, no Z override); the sky pass (DrawSky, STAGE_DRAW_SKY) passes the real rasterizer
    // cull mode + winding (the D3D7 layer forces FrontCounterClockwise=true for sky FVF draws — Gothic's
    // sky geometry is wound CCW), the HDR scene-color format, and forceMaxZ=true so the sky VS pins z to
    // the reversed-Z far plane instead of passing the FF z through. ffVbLayout picks the FF_VB_LAYOUT VS +
    // the native 28-byte Gothic_XYZRHW_DIF_T1_Vertex input layout (DrawVertexBufferFF's direct-IA path)
    // instead of the ExVertexStruct one.
    Rhi::PipelineState* GetOrCreateUIPipeline( const GothicBlendStateInfo& blend, const GothicDepthBufferStateInfo& depth,
        D3D12_CULL_MODE cullMode = D3D12_CULL_MODE_NONE, bool rtvIsHdr = false, bool forceMaxZ = false, bool frontCCW = false,
        bool ffVbLayout = false );
    Rhi::PipelineState* GetOrCreateParticlePipeline( const GothicBlendStateInfo& blend, bool pulled = false );
    Rhi::PipelineState* GetOrCreateDecalBlendPipeline( const GothicBlendStateInfo& blend, bool pulled = false );
    // Alpha-blended world mesh. depthWrite mirrors D3D11's state machine: the list starts from
    // SetDefaultStates() (depth-write ON, blending off) and every alpha-func change turns depth-write off.
    Rhi::PipelineState* GetOrCreateWorldTransparencyPipeline( const GothicBlendStateInfo& blend, bool depthWrite,
        WorldTransparencyPipeline::EKind kind = WorldTransparencyPipeline::EKind::Simple );

    // --- Storage (one per migrated pass) ---
    WorldPipeline       World;
    UIPipeline          UI;
    UI2DPipeline        UI2D;
    ParticlePipeline    Particle;
    DecalPipeline       Decal;
    SkeletalPipeline    Skeletal;
    PointShadowPipeline PointShadow;
    // Tonemap has a second PSO because GetBackbufferData (savegame thumbnails / screenshots) re-runs the resolve
    // into its own BGRA8 capture texture: with real HDR active Tonemap.PSO targets the FP16 display buffer,
    // which is the wrong RTV format for that capture — and a screenshot wants the SDR image anyway.
    GraphicsPipeline Tonemap;
    Microsoft::WRL::ComPtr<Rhi::PipelineState> TonemapCapturePSO;   // same shaders/root sig, always kSdrBackBufferFormat
    GraphicsPipeline HdrEncode;   // ST.2084 scanout encode; only created when real HDR output is active
    WaterPipeline    Water;
    ComputePipeline  WaterSkyAverage;   // average on-screen sky for the water's sky fill (optional)
    // The opaque-snapshot gate (Shaders/D3D12/SsrGate.hlsl): one root signature (b0 8 consts, bindless), three entries.
    struct SsrGatePipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> BeginPSO, ArgsPSO, CopyPSO;
    } SsrGate;
    // Planar reflections for the reflective ice (Shaders/D3D12/Sspr.hlsl): b0 24 consts, bindless, four entries.
    struct SsprPipeline {
        Microsoft::WRL::ComPtr<Rhi::RootSignature> RootSig;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> ClearPSO, ProjectPSO, ResolvePSO, DownsamplePSO;
    } Sspr;
    ComputePipeline  WaterRT;           // Shaders/D3D12/WaterRT.hlsl (optional, ray-query devices only)
    ComputePipeline  RtShadows;         // Shaders/D3D12/RtShadows.hlsl (optional, ray-query devices only)
    ComputePipeline  RtShadowFilter;    // RtShadows.hlsl:CSFilter, same root signature; blurs the "Smooth" modes
    ComputePipeline  RtSceneClear;      // RtSceneInstances.hlsl, one root signature for the three
    ComputePipeline  RtSceneInstances;
    ComputePipeline  RtSceneTail;
    ComputePipeline  LightCull;
    ComputePipeline  LumReduce;   // dynamic exposure, level 1: scene color -> per-group partial luminance sums
    ComputePipeline  LumReduceBlock4;   // the same, 4x4 pixels per thread (LUM_REDUCE_BLOCK4); LumReduce's root sig
    ComputePipeline  LumAdapt;    // dynamic exposure, level 2: reduce partials + temporal-adapt -> Tonemap's exposure
    GraphicsPipeline Preview;
    GraphicsPipeline PreviewSkeletal;   // skinned inventory-item preview (Preview.hlsl:VSSkeletal)
    InventoryItemPipeline InventoryItem;
    BloomPipeline    Bloom;
    GraphicsPipeline Ghost;
    // [Debug] VertexPulling A/B: PSOPull's VSGhost[pull] reads the raw arena vertex; PullRootParam = its b11 stream-base constant.
    struct GhostSkeletalPipeline : GraphicsPipeline {
        UINT PullRootParam = UINT_MAX;
        Microsoft::WRL::ComPtr<ID3DBlob>            VsBlobPull;
        Microsoft::WRL::ComPtr<Rhi::PipelineState> PSOPull;
    };
    GhostSkeletalPipeline GhostSkeletal;
    GrassPipeline    Grass;
    VideoPipeline    Video;
    SmaaPipeline     Smaa;
    SharpenPipeline  Sharpen;       // post-tonemap sharpening (Shaders/D3D12/Sharpen.hlsl)
    GammaCorrectPipeline GammaCorrect;  // final brightness/contrast (Shaders/D3D12/GammaCorrect.hlsl)
    UnderwaterPipeline Underwater;  // underwater screen effect (Shaders/D3D12/Underwater.hlsl)
    FxPipeline       Fx;            // quad marks + poly strips (Shaders/D3D12/Fx.hlsl)
    AOPipeline       AO;
    SsgiPipeline     Ssgi;
    DdgiPipeline     Ddgi;
    GtaoPipeline     Gtao;
    MotionPipeline   Motion;
    TaaPipeline      Taa;
    DoFPipeline      DoF;            // depth of field (Shaders/D3D12/DoF.hlsl)
    SkyIblPipeline   SkyIbl;        // sky image-based lighting (Shaders/D3D12/SkyIbl.hlsl)
    SkyPipeline      Sky;           // procedural scattering sky dome (Shaders/D3D12/Sky.hlsl)
    FogPipeline      Fog;        // height fog + god rays (Shaders/D3D12/HeightFog.hlsl + GodRays.hlsl)
    LowCloudPipeline LowClouds;  // low clouds (Shaders/D3D12/LowClouds.hlsl)
    FogZonePipeline ZoneFog;     // fog zone volumes (Shaders/D3D12/FogZones.hlsl)
    ComputePipeline  AdvanceRain;   // rain/snow particle advance (Shaders/D3D12/AdvanceRain.hlsl)
    RainDrawPipeline RainDraw;      // rain/snow billboard draw (Shaders/D3D12/Rain.hlsl)
    CullPipeline     Cull;          // Hi-Z build + GPU VOB cull (Shaders/D3D12/HiZ.hlsl + VobCull.hlsl)
    // GPU morph fold (Shaders/D3D12/MorphFold.hlsl). Its availability is what decides how morph submesh
    // vertex buffers are CREATED (DEFAULT+UAV vs DYNAMIC+CA_WRITE — see MorphGpu::IsActive), so unlike the
    // other optional pipelines it must be built before any world is converted, and a failure here has to
    // leave the CPU deform as the path rather than silently drop the morphing.
    ComputePipeline  MorphFold;
    struct WaterRipplePipelines { ComputePipeline Clear, Step, Slope; } WaterRipples;
    struct SnowTrackPipelines { ComputePipeline ClearRect, Rebase, Stamp, Probe; } SnowTracks;
    struct OceanPipelines { ComputePipeline Spectrum, Evolve, Resolve, Mip; ComputePipeline Fft[3]; /* N = 128, 256, 512 */ } Ocean;
    ComputePipeline  Skinning;      // Shaders/D3D12/SkinVertices.hlsl — poses every prepared skinned mesh once a frame
    /** Input layout of the vertices SkinVertices.hlsl writes: {pos, uv} on slot 0, plus {octahedral normal,
        previous pos} on slot 1 when `withNormalStream`. */
    static D3D12_INPUT_LAYOUT_DESC PosedSkinLayout( bool withNormalStream );
    LinePipeline     Lines;         // debug/editor line lists (Shaders/D3D12/Lines.hlsl)
    WorldTransparencyPipeline WorldTransparency;  // alpha-blended world surfaces (Shaders/D3D12/World.hlsl VSTransparent/PSTransparent)
    // [Debug] VertexPulling A/B: set when any pulled twin failed to build; the frame latch then stays on IA.
    // A bool the pass threads of a parallel ReloadAll may all set; copyable like the plain bool it replaced.
    struct SharedFlag {
        std::atomic<bool> Value{ false };
        SharedFlag() = default;
        SharedFlag( const SharedFlag& o ) : Value( o.Value.load() ) {}
        SharedFlag& operator=( const SharedFlag& o ) { Value.store( o.Value.load() ); return *this; }
        SharedFlag& operator=( bool b ) { Value.store( b ); return *this; }
        operator bool() const { return Value.load(); }
    };
    SharedFlag VertexPullFailed;
    // The G-buffer prepass PSOs write the visibility buffer as a third target (RendererSettings.VisibilityBuffer at init).
    bool VisBuffer = false;
    // The normal target's format (RendererSettings.AccurateNormals at init): RG16F, or RG8 SNORM without it.
    DXGI_FORMAT NormalFormat = DXGI_FORMAT_R16G16_FLOAT;
    // Latched per frame by the engine; the world-transparency getters below then hand out the pulled twins.
    bool VertexPullActive = false;
    Rhi::PipelineState* WorldTransparencyDepthFill() const {
        return VertexPullActive && !VertexPullFailed && WorldTransparency.DepthFillPSOPull
            ? WorldTransparency.DepthFillPSOPull.Get() : WorldTransparency.DepthFillPSO.Get();
    }

    /** The WORLD_CMD_STREAM twin of a pulled world PSO `desc`: instance-stream input layout, `vs`, and `ps` in place of
        desc's pixel shader when it has one. Optional: a failure leaves `out` null. */
    // Public: D3D12ShadowMap builds its world caster twins with it.
    void CreateWorldStreamTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* vs, ID3DBlob* ps, Rhi::PipelineState** out, const char* what,
                                bool vob = false );   // vob: VOB_CMD_STREAM's layout (VobDrawCommand, slot 2, one element per draw)
    /** The SKEL_CMD_STREAM twin of a pulled skeletal PSO `desc` (SkeletalDrawCommand as vertex slot 2, one element per
        draw), with `vs`, and `ps` in place of desc's pixel shader when it has one. Optional: a failure leaves `out` null. */
    void CreateSkelStreamTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* vs, ID3DBlob* ps, Rhi::PipelineState** out, const char* what );
private:
    /** Compiles a Skeletal.hlsl entry with VERTEX_PULL + SKEL_CMD_STREAM (+ VISBUFFER when `vis`); false (blob reset) on failure. */
    bool CompileSkelStream( const char* entry, const char* model, bool vis, Microsoft::WRL::ComPtr<ID3DBlob>& out, D3D12_SHADER_VISIBILITY visibility );
    // Returns the retained root layout registered under `name`, cleared and ready to declare into.
    // Keyed by name (rather than appended) so re-running a Create*() — a shader hot-reload, say —
    // reuses its slot instead of accumulating layouts. std::map keeps references stable, which
    // matters because Create*() holds the reference across the whole function.
    D3D12RootLayout& Layout( const char* name );
    // Looks up an already-declared layout WITHOUT clearing it, for the Create*()s that build PSOs
    // against a root signature another pass owns (the World family: CreateVob/CreateDepthPrepass
    // share World.RootSig). Returns nullptr if the owning Create*() hasn't run.
    D3D12RootLayout* GetLayout( const char* name );
    // [Debug] VertexPulling A/B: builds the pulled twin of `desc` (VS swapped, no input layout); a failure sets VertexPullFailed.
    void CreatePullTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* pulledVs, Rhi::PipelineState** out, const char* what );
    /** Optional opaque twin of a G-buffer prepass PSO: `desc` with pixel shader `ps`, plus its pulled twin when
        `pulledVs` is set. A failure only leaves the twins null (the clipping PSO then draws the opaque prefix). */
    /** Compiles a DepthPrepass.hlsl entry with WORLD_CMD_STREAM (+ VISBUFFER when `vis`); false (blob reset) on failure. */
    bool CompileWorldStream( const char* entry, const char* model, bool vis, Microsoft::WRL::ComPtr<ID3DBlob>& out, D3D12_SHADER_VISIBILITY visibility,
                             bool vob = false,   // vob: a Vob.hlsl entry with VOB_CMD_STREAM
                             const char* file = nullptr );   // another world shader than DepthPrepass.hlsl (World.hlsl)
    void CreateOpaqueGBufTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* ps, ID3DBlob* pulledVs,
                               Rhi::PipelineState** ia, Rhi::PipelineState** pulled, const char* what );
    /** Records a pulled Vob.hlsl VS compile (a failure sets VertexPullFailed) and validates the blob against the World root signature. */
    bool VobPullCompiled( bool compiled, const Microsoft::WRL::ComPtr<ID3DBlob>& blob, const char* name );
    /** World tessellation twin of `desc`: VS/HS/DS swapped in, PATCH topology, no input layout. Returns false on failure. */
    bool CreateWorldTessPso( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* ds, Rhi::PipelineState** out, const char* what );
    /** The WORLD_CMD_STREAM twin of CreateWorldTessPso (stream VS/HS, the command stream as the input layout). Optional:
        a failure leaves `out` null. */
    void CreateWorldTessStreamPso( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* ds, Rhi::PipelineState** out, const char* what );
    /** Drops every world tessellation PSO and marks the feature unavailable. */
    void FailWorldTess( const char* what );

    Rhi::Device*       m_Device = nullptr;
    D3D12ShaderBackend* m_Shaders = nullptr;
    // Retained root-signature declarations, one per root sig. Kept past Build() so
    // D3D12RootLayout::ValidateShaders can check each pass's shaders against what it declared.
    std::map<std::string, D3D12RootLayout> m_Layouts;
    // Guards the map's structure (find/insert) for the pass threads of a parallel ReloadAll; the layouts themselves
    // are each used by one pass. Shared between copies of this object, which is harmless.
    std::shared_ptr<std::mutex> m_LayoutsMutex = std::make_shared<std::mutex>();
};
