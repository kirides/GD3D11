// D3D12GraphicsEngine — scene renderer: world/vob/skeletal/water/particles/decals/ghost/veg/sky/shadows/lightcull.
#include "../pch.h"
#include "../TextureStreamer.h"
#include "../InventoryRenderer.h"
#include "../TextureLoadPriority.h"
#include "../TextureHeaders.h"
#include "D3D12GraphicsEngine.h"
#include "UploadPeaks.h"
#include "D3D12LineRenderer.h"
#include "D3D12VertexBuffer.h"
#include "D3D12Texture.h"
#include "D3D12SnowTracks.h"
#include "../SnowTracks.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../WorldObjects.h"
#include "../zCMorphMesh.h"
#include "../zCTexture.h"
#include "../D3D7/MyDirectDrawSurface7.h"
#include "../zCView.h"
#include "../zCModel.h"
#include "../zCMaterial.h"
#include "../MaterialFx.h"
#include "../zCVob.h"
#include "../zCVobLight.h"
#include "../zCDecal.h"
#include "../zCWorld.h"
#include "../WorldConverter.h"
#include "../VertexTypes.h"
#include "../ImGuiShim.h"
#include "../zFont.h"
#include "../zCCamera.h"
#include "../oCGame.h"
#include "../oCNPC.h"
#include "../oCMobInter.h"
#include "../zCParser.h"
#include "../oCVisFX.h"
#include "../DXGIHelpers.h"
#include "../WindAnimation.h"
#include "../GVegetationBox.h"
#include "../GMeshSimple.h"
#include "../Toolbox.h"

#include "D3D12RenderQueue.h"
#include "D3D12RenderGraph.h"
#include "D3D12RayTracing.h"
#include "D3D12GeometryStreams.h"
#include "D3D12VertexPullSelfTest.h"
#include "D3D12VisPick.h"
#include "D3D12VisOutline.h"
#include "D3D12VisGBuffer.h"
#include "D3D12VisResolve.h"
#include "D3D12SnowShell.h"
#include "InstancingUtils.h"
#include "../ThreadPool.h"   // Engine::RenderingThreadPool — MT shadow-cascade cull/record fan-out

#include <array>
#include <future>
#include <algorithm>

// imgui_impl_dx12 calls CreateDXGIFactory1 directly (for tearing detection). dxgi.dll is present on
// every Windows 7+ and the D3D11 fallback swapchain already needs it at runtime, so a load-time link
// here is safe — it does NOT reintroduce the D3D12 soft-dependency that lets old systems fall back.
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"
#include "../WorldMeshSection.h"
#include "../GSky.h"
#include "D3D12VobArena.h"
#include "D3D12GpuScene.h"
#include "D3D12GpuWorld.h"
#include "D3D12GpuTimers.h"
#include "../RHI/GpuDebug.h"
#include "D3D12MeshArena.h"
#include "../TransparencyQueue.h"
#include "../StaticLightFarField.h"
#include "../CompiledLightmaps.h"
#include "../WorldTessOverrides.h"
#include "../SkeletalNodeAttachments.h"
#include <DirectXPackedVector.h>


// ---- The two per-frame record sets the shadow modules share with this TU (declared in D3D12EngineCommon.h) ----
// UploadFrameVobInstances memcpys each visible visual's instances into the VOB ring ONCE (before the light cull)
// and records the resulting stream view + count here. The depth prepass (DrawVobDepthPrepass), the color pass
// (DrawVobsInstanced) and the point-shadow static-VOB gather all draw from these — no second upload.
std::vector<FrameVobUpload> g_FrameVobUploads;
std::vector<VobInfo*> g_FrameVobs;
// Per-vob snapshot of the diffuse SRV heap slot for each entry of visual->SkeletalMeshes. Taken by
// PrepareFrameSkeletals right after that vob's UpdateMeshLibTexAniState(), the only moment the shared
// per-MODEL texture slots describe this instance. Appended on the main thread only; see the declaration.
std::array<SkelMatSlot, kMaxSkelMatSlots> g_SkelMatSlots;
static uint32_t g_SkelMatSlotCount = 0;
static bool g_SkelMatSlotsOverflowLogged = false;

namespace {

    // D3D12SerializeRootSignature is exported from the already-loaded d3d12.dll (we don't link d3d12.lib).
    typedef HRESULT( WINAPI* PFN_SERIALIZE_ROOT_SIG )( const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob** );
    PFN_SERIALIZE_ROOT_SIG LoadSerializeRootSignature() {
        HMODULE d3d12 = LoadLibraryA( "d3d12.dll" );
        if ( !d3d12 ) return nullptr;
        return reinterpret_cast<PFN_SERIALIZE_ROOT_SIG>( GetProcAddress( d3d12, "D3D12SerializeRootSignature" ) );
    }

    constexpr const char* Shadermodel_PS = "ps_6_6";
    constexpr const char* Shadermodel_VS = "vs_6_6";
    constexpr const char* Shadermodel_CS = "cs_6_6";



    // Per-frame visible-vob/light/mob collection, hoisted out of DrawVobsInstanced so ALL geometry passes
    // light against the same set. CollectVisibleVobs fills each visual's Instances list, so it must run
    // EXACTLY ONCE per frame. g_FrameVobs sits at file scope above this namespace — StoreVobPreviousTransforms
    // walks it at frame end to snapshot each drawn vob's transform for next frame's motion vectors.
    std::vector<VobLightInfo*>    g_FrameLights;
    std::vector<SkeletalVobInfo*> g_FrameMobs;


    // g_FrameVobUploads (the per-frame VOB instance-ring snapshot) sits at file scope above this namespace —
    // the point-shadow static-VOB gather reads it too, so it is declared in D3D12EngineCommon.h.

    // Per-frame skeletal shared-upload records (P2.9b-4b). PrepareFrameSkeletals runs the once-per-frame
    // animation update and uploads each vob's bone/instance CBs (base meshes) and its node attachments'
    // VOB-instance data (into the VOB ring) BEFORE the cull, recording GPU addresses here. Then
    // DrawSkeletalDepthPrepass (pre-cull, depth-only) and DrawSkeletalColor (post-cull, lit) both draw from
    // these — so the animation update is never run twice and nothing is uploaded twice. Rebuilt each frame.
    // FrameSkelDraw / FrameAttachDraw themselves live in D3D12EngineCommon.h — the CSM cascades and the
    // point-light cubes consume the very same records (see D3D12ShadowMap::SkelDraws / AttachDraws and
    // D3D12PointShadows::SkelScratch / AttachScratch, which PrepareFrameSkeletals routes into).
    std::vector<FrameSkelDraw>   g_FrameSkelDraws;
    std::vector<FrameAttachDraw> g_FrameAttachDraws;
    // Attachment meshes deformed this frame (actively morphing .MMS), whose attachment-arena copy
    // RefreshDynamicVobArena overwrites from their own vertex buffer.
    std::vector<MeshInfo*> g_FrameMorphAttachMeshes;

    // Per-vob-per-frame upload cache: the pose/instance CB data and node-attachment ring uploads are
    // view-independent (same pose regardless of who's culling), so PrepareFrameSkeletals uploads them ONCE per
    // vob per frame here and every cull pass (main view + each shadow cascade) just appends the cached GPU
    // addresses / attachment records into its own destination list. Cleared each frame alongside g_FrameSkelDraws.
    struct SkelUploadCache {
        uint32_t instRow = 0;   // SkeletalInstanceGPU row in the skeletal ring
        uint32_t skinFirst = kNoSkinnedOutput;   // -> g_SkinSubmeshes
        uint32_t skinCount = 0;
        bool hasBaseMesh = false;
        uint32_t matFirst = 0;   // -> g_SkelMatSlots, see FrameSkelDraw::matFirst
        uint32_t matCount = 0;
        uint32_t attachFirst = 0;   // -> g_SkelAttachPool, contiguous per vob
        uint32_t attachCount = 0;
    };
    gtl::flat_hash_map<SkeletalVobInfo*, SkelUploadCache> g_SkelUploadCache;
    // Every cached vob's attachment records, one frame-wide pool so a frame allocates nothing once warm.
    std::vector<FrameAttachDraw> g_SkelAttachPool;

    // Forward+ light buffer: the visible-light list is rebuilt from offset 0 each frame, so the ring is just
    // kBackBufferCount snapshots. MUST match MAX_ACTIVE_LIGHTS in ForwardPlusTypes.hlsl. 1024 rather than
    // D3D11's 400, which ambient-heavy scenes were clipping against.
    constexpr UINT kMaxFrameLights = 1024;

    // MUST match NUM_Z_SLICES / MASK_WORDS in Shaders/D3D12/include/ForwardPlusTypes.hlsl.
    constexpr UINT kNumZSlices = 16;
    constexpr UINT kMaskWordsPerCluster = kMaxFrameLights / 32;
    // Mask words the grid buffer starts with (256 lights); it grows when a frame brings more lights.
    constexpr UINT kLightGridStartWords = 8;
    // Gothic's projection has no real far plane, so the cluster Z grid needs a practical far distance to
    // log-distribute its slices over. A FLOOR only: GetClusterFarZ() raises it to VisualFXDrawRadius, the
    // range lights are collected out to. A fixed value here hard-clips lights past it — the cull's cluster
    // AABBs and the shaders' ComputeZSlice both clamp to [NearZ,FarZ], so such a light intersects no cluster
    // and silently stops lighting anything. FarZ costs no memory; it only spaces the slices.
    constexpr float kClusterMinFarZ = 4096.0f;
    float GetClusterFarZ() {
        return std::max( kClusterMinFarZ, Engine::GAPI->GetRendererState().RendererSettings.VisualFXDrawRadius );
    }
    // The lit passes and the ray-traced shadow pass (compute) both read the grid
    constexpr D3D12_RESOURCE_STATES kLightGridReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;


    constexpr UINT kSkeletalMaxBones = 96;                         // NUM_MAX_BONES — matches every skeletal HLSL

    // Per-instance skeletal record in the skeletal ring, read as float4 rows by include/SkeletalInstance.hlsl
    // (t3; a draw finds it through its SkelInstanceRow root constant). A subset of D3D11's
    // VS_ExConstantBuffer_PerInstanceSkeletal plus the motion-vector history; bone rows are absolute ring rows.
    struct SkeletalInstanceGPU {
        DirectX::XMFLOAT4X4 World;         // rows 0-3
        DirectX::XMFLOAT4X4 PrevWorld;     // rows 4-7
        DirectX::XMFLOAT4   ModelColor;    // row 8
        float               Fatness;       // row 9
        uint32_t            BoneRow;       // first row of the current pose
        uint32_t            PrevBoneRow;   // first row of the previous pose
        uint32_t            ActorWeather;  // snow | wetness << 16 as halves (SnowTracks::ActorWeather); ~0 = not simulated
    };
    static_assert( sizeof( SkeletalInstanceGPU ) == 160 && offsetof( SkeletalInstanceGPU, ModelColor ) == 128,
        "SkeletalInstanceGPU must match the row layout in include/SkeletalInstance.hlsl" );
    constexpr UINT kSkeletalRowBytes = 16;   // one float4 of SkelData

    // The SCENE_DRY twin of a lit pipeline while there is no weather to shade, where it was built
    Rhi::PipelineState* DryTwin( bool dry, const Microsoft::WRL::ComPtr<Rhi::PipelineState>& twin, const Microsoft::WRL::ComPtr<Rhi::PipelineState>& full ) {
        return dry && twin ? twin.Get() : full.Get();
    }

    // Per-decal instance data (per-instance vertex stream, slot 1). World = world*offset*scale; unlike D3D11
    // the D3D12 decal VS applies the standard ViewProj, so the CPU only needs the model matrix. Color.a is
    // the material's ghost alpha, Color.r the shade-lit flag (0 for the unlit ADD/MUL/MUL2 modes — see
    // Decal.hlsl's PSMainBlend), .gb unused.
    struct DecalInstanceInfo {
        DirectX::XMFLOAT4X4 World;
        DirectX::XMFLOAT4   Color;
    };
    static_assert( sizeof( DecalInstanceInfo ) == 80, "DecalInstanceInfo layout must match the decal input layout" );

    // Shared unit-quad vertex (per-vertex stream, slot 0). Matches D3D11's decal QuadVertexBuffer verts.
    struct DecalQuadVertex { float px, py, pz; float u, v; };
    static_assert( sizeof( DecalQuadVertex ) == 20, "DecalQuadVertex must be tightly packed (stride 20)" );

    // D3D12 requires root CBV addresses to be 256-byte aligned.
    UINT AlignCB( UINT offset ) { return ( offset + 255u ) & ~255u; }

    // The color to clear/fill the sky and per-pixel distance-fog with, mirroring D3D11's background-clear
    // formula. FogColorMod is a fixed user tint and is only the right base while AtmosphericScattering is on;
    // with it off the FF sky path must use GraphicsState.FF_FogColor, which GSky.cpp refreshes each frame
    // from Gothic's sky controller and which is therefore the only one that tracks time of day.
    DirectX::XMVECTOR GetSceneFogColorXM() {
        const auto& rs = Engine::GAPI->GetRendererState();

        // Indoor levels have no sky and no fog - ZenGin runs them with a zCSkyControler_Indoor and never sets
        // up the outdoor fog/farclip. Both consumers want black: the sky fill has no sky to fade into, and
        // the lit shaders' distance fog would otherwise wash the far end of a mine shaft in daylight.
        if ( Engine::GAPI->IsIndoorWorld() ) {
            return DirectX::XMVectorZero();
        }

        XMFLOAT3 fogColorBase = rs.RendererSettings.AtmosphericScattering
            ? Engine::GAPI->GetSky()->GetGradedFogColorMod( rs.RendererSettings.FogColorMod )
            : XMFLOAT3( rs.GraphicsState.FF_FogColor );

        if ( !rs.RendererSettings.DrawFog ) {
            return XMLoadFloat3( &rs.GraphicsState.FF_FogColor );
        }

        zCSkyController_Outdoor* sc = Engine::GAPI->GetSceneSkyController();

        XMVECTOR FogColorMod = XMLoadFloat3( &fogColorBase );

        // Only give the overridden color out if the flag is set
        if ( !sc || !sc->GetOverrideFlag() )

            return FogColorMod;

        const XMFLOAT3 overrideColor = sc->GetOverrideColor();
        XMVECTOR color = XMLoadFloat3( &overrideColor );

        // Clamp to length of 0.5f. Gothic does it at an intensity of 120 / 255.
        float len;
        XMStoreFloat( &len, XMVector3Length( color ) );
        if ( len > 0.5f ) {
            color = XMVector3Normalize( color ) * 0.5f;
            len = 0.5f;
        }

        // Mix these, so the fog won't get black at transitions
        color = XMVectorLerpV( FogColorMod, color, XMVectorSet( len * 2.0f, len * 2.0f, len * 2.0f, 0 ) );

        return color;
    }

    // Mirror of D3D12GraphicsEngine::m_HeightFogActive (MakeFogConstants is a free function and can't reach
    // the member), refreshed once per frame. When the post-pass height fog runs the cheap linear fog below
    // must NOT also be applied, or the scene is fogged twice.
    bool g_HeightFogActive = false;

    // FogNear/FogFar come from GraphicsState.FF_FogNear/FF_FogFar, the values D3D11's ComputeFog() uses —
    // NOT GetFarZ(), an unrelated atmospheric-perspective far plane that is typically far smaller and made
    // the fog ramp in much too aggressively.
    FogConstants MakeFogConstants() {
        FogConstants fog = {};
        DirectX::XMFLOAT3 fc;
        DirectX::XMStoreFloat3( &fc, GetSceneFogColorXM() );
        fog.FogColor[0] = fc.x; fog.FogColor[1] = fc.y; fog.FogColor[2] = fc.z;

        // Indoor worlds have no fog: Gothic never enables it there, FF_FogNear/Far only hold its start-up 4-16 m,
        // which would paint everything beyond 16 m black.
        if ( g_HeightFogActive || Engine::GAPI->IsIndoorWorld() ) {
            // Push the ramp past any reachable view distance instead of adding a shader permutation: the PS
            // lerp weight is then 0 everywhere. Never near == far — that would divide by zero.
            fog.FogNear = 1.0e9f;
            fog.FogFar = 2.0e9f;
            DirectX::XMFLOAT3 camPos;
            DirectX::XMStoreFloat3( &camPos, Engine::GAPI->GetCameraPositionXM() );
            fog.CamPos[0] = camPos.x; fog.CamPos[1] = camPos.y; fog.CamPos[2] = camPos.z;
            return fog;
        }

        const auto& gs = Engine::GAPI->GetRendererState().GraphicsState;
        float fogFar = gs.FF_FogFar;
        if ( !( fogFar > 1.0f ) ) fogFar = 40000.0f;   // fallback if the controller reports 0 / invalid
        fogFar *= Engine::GAPI->GetRendererState().RendererSettings.FogRange;
        fog.FogFar = fogFar;
        fog.FogNear = gs.FF_FogNear > 0.0f ? gs.FF_FogNear : 0.3f * fogFar;

        DirectX::XMFLOAT3 cp;
        DirectX::XMStoreFloat3( &cp, Engine::GAPI->GetCameraPositionXM() );
        fog.CamPos[0] = cp.x; fog.CamPos[1] = cp.y; fog.CamPos[2] = cp.z;
        return fog;
    }


    // Mirrors D3D11GraphicsEngine's DrawSkeletalMeshVobs playerFocusVob filtering.
    const zCVob* ComputeSkeletalFocusVob() {
        const bool interactiveFocusEnabled = oCGame::GetHighlightInteractFocus();
        const bool meleeFocusEnabled = oCGame::GetHighlightMeleeFocus() >= 2 && oCGame::GetNpcFocusIsHighlightActive();
        zCVob* playerFocusVob = oCGame::GetPlayer() ? oCGame::GetPlayer()->GetFocusVob() : nullptr;
        if ( !playerFocusVob ) return nullptr;

        if ( auto npc = playerFocusVob->As<oCNPC>() ) {
#ifdef BUILD_GOTHIC_1_CLASSIC
            static int idxZsTalk = -2;
            if ( idxZsTalk == -2 ) { idxZsTalk = zCParser::GetParser()->GetIndex( "ZS_TALK" ); }
            if ( npc->GetStates()->IsInState( idxZsTalk ) ) {
                return nullptr;
            }
#endif
            if ( !meleeFocusEnabled ) {
                return nullptr;
            }
        } else if ( !interactiveFocusEnabled ) {
            return nullptr;
        } else {
            if ( oCMobInter* mobInter = playerFocusVob->As<oCMobInter>() ) {
                if ( mobInter->IsInteractingWith( oCGame::GetPlayer() ) || !mobInter->HasName() ) {
                    return nullptr;
                }
            } else if ( oCMob* mob = playerFocusVob->As<oCMob>() ) {
                if ( !mob->HasName() ) {
                    return nullptr;
                }
            }
        }
        return playerFocusVob;
    }

    gtl::flat_hash_map<BaseVisualInfo*, int16_t> g_vobInfoVisualToBucket;
    std::vector<BaseVisualInfo*> g_vobInfoVisualIndexToVisualInfo;
    RenderView g_GeometryPassVobs;
}

size_t D3D12GraphicsEngine::VobVisualBucketCount() const { return g_vobInfoVisualIndexToVisualInfo.size(); }
MeshVisualInfo* D3D12GraphicsEngine::VobVisualForBucket( size_t bucket ) const {
    return bucket < g_vobInfoVisualIndexToVisualInfo.size() ? static_cast<MeshVisualInfo*>( g_vobInfoVisualIndexToVisualInfo[bucket] ) : nullptr;
}
std::span<const FrameSkelDraw> D3D12GraphicsEngine::FrameSkelDraws() const { return g_FrameSkelDraws; }
std::span<const FrameAttachDraw> D3D12GraphicsEngine::FrameAttachDraws() const { return g_FrameAttachDraws; }


// Externally-linked shim over the file-local MakeFogConstants above, for the split-out passes that need the
// same b1 FogCB (D3D12Transparency.cpp's blended-VOB pass). Declared in D3D12EngineCommon.h. A shim rather
// than a move because MakeFogConstants leans on this TU's GetSceneFogColorXM/g_HeightFogActive.
FogConstants MakeSceneFogConstants() { return MakeFogConstants(); }


void D3D12GraphicsEngine::OnAddVob(VobInfo* vi) {
    auto [it, inserted] = g_vobInfoVisualToBucket.try_emplace(vi->VisualInfo);
    if (inserted) {
        // newly seen visual, add it to our vob instancing helpers
        it->second = static_cast<int16_t>(g_vobInfoVisualIndexToVisualInfo.size());
        g_vobInfoVisualIndexToVisualInfo.push_back(it->first);
        g_GeometryPassVobs.buckets.push_back({});

        for (auto& v : m_ShadowMap.PassVobs) {
            v.buckets.push_back({});
        }
        m_RainShadowVobs.buckets.push_back({});
    }
    vi->VisualIndex = it->second;

    // Register this visual's sub-meshes with the VOB mega-buffers. Fires per vob during world load, so the
    // whole world's static geometry is queued before the first frame; vobs added later land in the arena's
    // headroom. Queueing is cheap and idempotent, the upload happens at the next frame's flush.
    m_VobArena->QueueVisual( static_cast<MeshVisualInfo*>( vi->VisualInfo ) );

    // A cached static cube is only re-rendered when its light is fresh / moved / resized, never when the
    // geometry around it changes, so a new VOB in range has to say so.
    // Parked, not applied here: Gothic has often not placed the vob yet and its parent link may still be the
    // NPC letting go of it, which are the two things the decision reads. The "not riding an NPC" test that
    // resolves it replaces the old StaticVob gate, which kept a dropped item out of every nearby cube (oItem
    // clears StaticVob unconditionally) while only meaning to exclude an NPC's throwaway item.
    if ( vi->Vob && vi->VisualInfo )
        m_PointShadows.QueueVobChangedInvalidation( vi->Vob );
}


XRESULT D3D12GraphicsEngine::OnVobRemovedFromWorld( zCVob* vob ) {
    // Symmetric to OnAddVob: a VOB leaving the world must stop casting into any cached static cube. Matched
    // by POINTER against what each slot baked -- nothing about the dying vob can be read here, which is also
    // why no StaticVob gate is left: a slot that never baked it simply doesn't match.
    m_PointShadows.InvalidateStaticForVobRemoved( vob );
    // If it is a light, its slots go too (D3D11 does the same through ReleasePointLightSlotFor): a slot owner
    // is a VobLightInfo that is deleted right after this, and the next light allocated at this address must
    // not inherit its cube.
    m_PointShadows.ReleaseFor( vob );
    // GPU-baked cubes keep no pointers, so a table vob invalidates by its load-time bounds instead.
    XMFLOAT4 baked;
    if ( m_GpuScene->OnVobLeft( vob, &baked ) )
        m_PointShadows.InvalidateStaticForVobAdded( XMFLOAT3( baked.x, baked.y, baked.z ), baked.w );
    // The editor's selection can name this vob; D3D11 tells it the same way.
    if ( Engine::ImGuiHandle ) Engine::ImGuiHandle->OnVobRemovedFromWorld( vob );
    return XR_SUCCESS;
}


void D3D12GraphicsEngine::OnVobMoved( zCVob* vob ) {
    // It left its leaf (GothicAPI::OnVobMoved), so DynamicallyAddedVobs draws it from now on, and a cube that
    // GPU-baked it where it stood has to let go.
    XMFLOAT4 baked;
    if ( m_GpuScene->OnVobLeft( vob, &baked ) )
        m_PointShadows.InvalidateStaticForVobAdded( XMFLOAT3( baked.x, baked.y, baked.z ), baked.w );
    // A vob baked at its old position leaves a shadow behind, and one that moved into a light's reach is
    // missing from its cube. Queued because a falling item moves several times before coming to rest.
    m_PointShadows.QueueVobChangedInvalidation( vob );
}


void D3D12GraphicsEngine::OnVobBecameDynamic( zCVob* vob ) {
    // A skeletal vob left its leaf (its transform changed), so anything that baked it has to let go -- same
    // pointer match as the removal case, and equally cheap when nothing baked it.
    m_PointShadows.InvalidateStaticForVobRemoved( vob );
    // The CPU path draws it from now on; a cube that GPU-baked its snapshot lets go by bounds.
    XMFLOAT4 baked;
    if ( m_GpuScene->OnVobLeft( vob, &baked ) )
        m_PointShadows.InvalidateStaticForVobAdded( XMFLOAT3( baked.x, baked.y, baked.z ), baked.w );
}


void D3D12GraphicsEngine::OnVobsReset() {
    m_GpuScene->Reset();
    m_VobArena->Reset();   // every MeshInfo it indexes dies with the vobs; not every load mode reaches OnLoadWorld
    // Every VobLightInfo is deleted with the vobs; no slot may keep naming one.
    m_PointShadows.ReleaseAllSlots();
    m_VisPick->Invalidate();
}


void D3D12GraphicsEngine::OnWorldMeshesChanged() {
    // The GPU world holds &MeshKey into the section maps; it rebuilds from them next frame.
    m_GpuWorld->Reset();
    m_ShadowMap.InvalidateSunBlockers();
}


void D3D12GraphicsEngine::OnWorldMeshReset() {
    // Not every load mode reaches OnLoadWorld, and the GPU world points into the sections being deleted.
    m_GpuWorld->Reset();
    m_ShadowMap.InvalidateSunBlockers();
    m_WorldTessTableVersion = UINT32_MAX;   // re-evaluated next frame; an empty table releases the resource
    m_MaterialMapsTexVersion = UINT32_MAX;
}


void D3D12GraphicsEngine::OnLoadWorld()
{
    m_GpuScene->Reset();
    m_PointShadows.ReleaseAllSlots();   // old-world bakes must not carry over to lights at reused addresses
    m_VisPick->Invalidate();
    m_GpuWorld->Reset();
    m_ShadowMap.InvalidateSunBlockers();
    m_WorldTessTableVersion = UINT32_MAX;
    m_MaterialMapsTexVersion = UINT32_MAX;
    m_MenuBackdropValid = false;   // shows the old world
    g_vobInfoVisualToBucket.clear();
    g_vobInfoVisualIndexToVisualInfo.clear();
    g_GeometryPassVobs.Reset();
    for (auto& v : m_ShadowMap.PassVobs) {
        v.Reset();
    }
    m_RainShadowVobs.Reset();
    m_RainShadowViewProjValid = false;   // the occlusion map shows the old world until redrawn
    if ( m_RayTracing ) m_RayTracing->OnLoadWorld();
    ResetDdgiHistory();
    // Every MeshInfo the arena indexes is about to be freed, so the ranges have to go before the new world's
    // OnAddVob calls refill them. The buffers themselves are kept — see D3D12VobArena::Reset.
    m_VobArena->Reset();
    // AO needs no reset here — it runs entirely off THIS frame's depth prepass, so the first frame of the new
    // world already produces a correct mask.
    // TAA does: the accumulated history and its depth snapshot belong to the world being left.
    // Blending them into the new one would smear the old level across the first frames of the new one, and the
    // depth-confidence test would reject essentially every pixel while doing it.
    m_TaaHistoryValid = false;
    m_TaaPrevDepthValid = false;
    // Same for FSR 2/3, whose history lives inside the FFX context: the next dispatch's reset flag drops it.
    m_FsrReset = true;
    // Motion vectors: the previous camera belongs to the old world too, so the first frame here must report
    // zero motion rather than reproject through a camera that no longer means anything.
    m_MotionHistoryValid = false;
}


// Inventory item preview (GInventory::DrawVobSingle): called directly from Gothic's own zCWorld::Render
// hook during the UI phase (thisptr != the main world — an inventory pseudo-world), so it draws straight
// onto the swapchain backbuffer + its depth buffer instead of going through the Forward+ scene passes.
// Mirrors D3D11GraphicsEngine::DrawVobSingle: back-face-culled, alpha-clipped, unlit/unfogged, via the
// dedicated Preview pipeline (own minimal root sig — no Forward+ light/shadow bindings needed).
void D3D12GraphicsEngine::DrawVobSingle( VobInfo* vob, zCCamera& camera ) {
    if ( !vob || !vob->VisualInfo || !vob->Vob || !m_FrameOpen
        || !m_Pipelines.Preview.PSO || !m_Pipelines.Preview.RootSig || !m_DepthBuffer || !m_DsvHeap )
        return;

    // Still being filled in on a worker thread (GothicAPI::OnAddVob's async Extract3DSMeshFromVisual2Async)
    // - skip until Meshes is safe to iterate. The item pops in a frame or two later instead.
    if ( !vob->VisualInfo->GetIsReady() ) return;

    Engine::GAPI->SetViewTransformXM( XMLoadFloat4x4( &camera.GetTransformDX( zCCamera::ETransformType::TT_VIEW ) ) );

    GothicRendererState& rs = Engine::GAPI->GetRendererState();
    const XMFLOAT4X4& viewM = rs.TransformState.TransformView;
    // By VALUE, with the TAA jitter stripped — see the same treatment in DrawLines. Inventory previews are
    // drawn from Gothic's own UI phase, long after RenderTAA has resolved and tonemapped the frame, so the
    // sub-pixel offset AdvanceJitter left in TransformProj._13/_23 would just shimmer here unopposed.
    XMFLOAT4X4 projM = Engine::GAPI->GetProjectionMatrix();
    projM._13 = 0.0f;
    projM._23 = 0.0f;
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    // Important: needs the swapchain-sized depth buffer bound, otherwise the inventory VOB renders without
    // depth testing and looks very bad (mirrors the D3D11 comment on why it rebinds the DSV for this draw).
    // Unlike D3D11 (which has a dedicated, always-cleared m_SwapchainDepthStencilBuffer for this), D3D12 reuses
    // the main scene depth buffer, which by now still holds THIS frame's 3D-world depth values at whatever
    // screen pixels this inventory slot's viewport happens to cover — comparing against those stale values
    // would randomly reject preview pixels and let the resolved 3D scene bleed through. Clear the depth back
    // to reversed-Z far (0.0), scoped to just this viewport's rect, before drawing.
    // Not necessarily the scene DSV — below 100% render scale it is smaller than the display target this
    // draws into, so GetPreviewDsv hands back a native-sized one. {0} = none usable; skip rather than draw
    // depth-less (see above).
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = GetPreviewDsv();
    if ( !dsv.ptr ) return;

    D3D12_VIEWPORT vp = m_CurrentViewport;
    D3D12_RECT     sc = m_CurrentScissor;
    const D3D12_RECT clearRect = {
        static_cast<LONG>( vp.TopLeftX ), static_cast<LONG>( vp.TopLeftY ),
        static_cast<LONG>( vp.TopLeftX + vp.Width ), static_cast<LONG>( vp.TopLeftY + vp.Height ) };
    m_CmdList->ClearDepthStencilView( dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 1, &clearRect );

    m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, &dsv );

    m_CmdList->SetPipelineState( m_Pipelines.Preview.PSO.Get() );
    m_CmdList->SetGraphicsRootSignature( m_Pipelines.Preview.RootSig.Get() );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );   // b0 ViewProj

    XMFLOAT4X4 world = *vob->Vob->GetWorldMatrixPtr();
    m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &world, 0 );      // b1 World

    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    const D3D12_GPU_DESCRIPTOR_HANDLE whiteSrv = GetSrvGpuHandle( m_BlackTexture->GetSrvSlot() );

    const float slotPixels = std::max( vp.Width, vp.Height );
    for ( auto const& [material, meshes] : vob->VisualInfo->Meshes ) {
        GfxTexture* texture = InventoryRenderer::ItemTexture( material, meshes, slotPixels );
        if ( !texture ) continue;

        D3D12_GPU_DESCRIPTOR_HANDLE srv = whiteSrv;
        if ( D3D12Texture* d12 = D3D12Texture::From( texture ); d12->HasSRV() ) srv = d12->GetSrvGpuHandle();
        m_CmdList->SetGraphicsRootDescriptorTable( 2, srv );   // t0 diffuse
        SetPreviewTexAni( material );

        for ( auto const& mesh : meshes ) {
            D3D12_DRAW_INDEXED_ARGUMENTS draw;
            if ( !BindStaticMesh( mesh.get(), draw ) ) continue;
            m_CmdList->DrawIndexedInstanced( draw.IndexCountPerInstance, 1, draw.StartIndexLocation, draw.BaseVertexLocation, 0 );
            rs.RendererInfo.FrameDrawnTriangles += draw.IndexCountPerInstance / 3;
        }
    }

    // Rebind the backbuffer alone (no depth) — matches D3D11 disabling depth again after this draw so the
    // following 2D UI draws aren't depth-tested.
    m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
}

// Same, for an inventory item whose visual is a skeletal model: skinned base meshes through the
// PreviewSkeletal pipeline, node attachments through the plain Preview one (world = modelWorld *
// bone[node], exactly as the scene path builds them). Mirrors D3D11GraphicsEngine's overload.
void D3D12GraphicsEngine::DrawVobSingle( SkeletalVobInfo* vob, zCCamera& camera ) {
    if ( !vob || !vob->VisualInfo || !vob->Vob || !m_FrameOpen
        || !m_Pipelines.Preview.PSO || !m_Pipelines.Preview.RootSig || !m_DepthBuffer || !m_DsvHeap )
        return;

    // Still being filled in on a worker thread (GothicAPI::LoadzCModelData) - skip until the meshes are
    // safe to iterate. The item pops in a frame or two later instead.
    SkeletalMeshVisualInfo* visualInfo = static_cast<SkeletalMeshVisualInfo*>( vob->VisualInfo );
    if ( !visualInfo->GetIsReady() ) return;

    zCModel* model = static_cast<zCModel*>( vob->Vob->GetVisual() );
    if ( !model ) return;

    Engine::GAPI->SetViewTransformXM( XMLoadFloat4x4( &camera.GetTransformDX( zCCamera::ETransformType::TT_VIEW ) ) );

    GothicRendererState& rs = Engine::GAPI->GetRendererState();
    const XMFLOAT4X4& viewM = rs.TransformState.TransformView;
    // By VALUE, with the TAA jitter stripped - see DrawVobSingle(VobInfo*) above.
    XMFLOAT4X4 projM = Engine::GAPI->GetProjectionMatrix();
    projM._13 = 0.0f;
    projM._23 = 0.0f;
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = GetPreviewDsv();
    if ( !dsv.ptr ) return;

    D3D12_VIEWPORT vp = m_CurrentViewport;
    D3D12_RECT     sc = m_CurrentScissor;
    // The scene's own depth is still in there at these pixels - clear this slot's rect back to reversed-Z
    // far (0.0) first, same as the static preview.
    const D3D12_RECT clearRect = {
        static_cast<LONG>( vp.TopLeftX ), static_cast<LONG>( vp.TopLeftY ),
        static_cast<LONG>( vp.TopLeftX + vp.Width ), static_cast<LONG>( vp.TopLeftY + vp.Height ) };
    m_CmdList->ClearDepthStencilView( dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 1, &clearRect );

    m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, &dsv );
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    // Into our own buffer, not GetBoneTransforms(): we are inside one of ZenGin's own render callbacks
    // here, and that overload writes its result into zCModelNodeInst::TrafoObjToCam, which ZenGin keeps
    // as the *world*-space node cache.
    static std::vector<XMFLOAT4X4> boneTransforms; // Main thread only, keeps its capacity
    boneTransforms.clear();
    model->GetBoneTransformsTo( boneTransforms );
    if ( boneTransforms.size() > kSkeletalMaxBones )
        boneTransforms.resize( kSkeletalMaxBones );

    const XMFLOAT4X4 world = *vob->Vob->GetWorldMatrixPtr();
    const XMMATRIX worldXm = XMLoadFloat4x4( &world );

    const D3D12_GPU_DESCRIPTOR_HANDLE fallbackSrv = GetSrvGpuHandle( m_BlackTexture->GetSrvSlot() );
    const float slotPixels = std::max( vp.Width, vp.Height );
    auto bindDiffuse = [&]( zCMaterial* material, GfxTexture* texture, UINT rootParam ) -> bool {
        if ( !texture ) return false;

        D3D12_GPU_DESCRIPTOR_HANDLE srv = fallbackSrv;
        if ( D3D12Texture* d12 = D3D12Texture::From( texture ); d12->HasSRV() ) srv = d12->GetSrvGpuHandle();
        m_CmdList->SetGraphicsRootDescriptorTable( rootParam, srv );
        SetPreviewTexAni( material );
        return true;
    };

    // Skinned base meshes - the part a static flatten of the model would drop entirely.
    if ( m_Pipelines.PreviewSkeletal.PSO && m_Pipelines.PreviewSkeletal.RootSig
        && !visualInfo->SkeletalMeshes.empty() && !boneTransforms.empty() ) {
        // Bone palette out of the per-frame skeletal ring (advance-only cursor, so the address stays
        // valid until Present - the same promise PreviewSkeletal.RootSig's b2 is declared with).
        const UINT frame = m_FrameIndex;
        const UINT boneSize = static_cast<UINT>( boneTransforms.size() * sizeof( XMFLOAT4X4 ) );
        // Reserve the full palette the shader declares, not just the poses we write: a root CBV is not
        // bounds-checked, so a stray bone index must still land inside the ring resource.
        const UINT boneReserve = kSkeletalMaxBones * static_cast<UINT>( sizeof( XMFLOAT4X4 ) );
        const UINT boneOff = AlignCB( m_SkeletalCBBufferOffset );
        if ( m_SkeletalCBBuffer[frame] && m_SkeletalCBBufferPtr[frame]
            && boneOff + boneReserve <= m_SkeletalCBBufferCapacity ) {
            memcpy( m_SkeletalCBBufferPtr[frame] + boneOff, boneTransforms.data(), boneSize );
            memset( m_SkeletalCBBufferPtr[frame] + boneOff + boneSize, 0, boneReserve - boneSize );
            m_SkeletalCBBufferOffset = boneOff + boneReserve;

            m_CmdList->SetPipelineState( m_Pipelines.PreviewSkeletal.PSO.Get() );
            m_CmdList->SetGraphicsRootSignature( m_Pipelines.PreviewSkeletal.RootSig.Get() );
            m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );   // b0 ViewProj
            m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &world, 0 );      // b1 World
            m_CmdList->SetGraphicsRootConstantBufferView( 2,
                m_SkeletalCBBuffer[frame]->GetGPUVirtualAddress() + boneOff ); // b2 bone palette

            for ( auto const& [material, meshes] : visualInfo->SkeletalMeshes ) {
                if ( !bindDiffuse( material, InventoryRenderer::ItemTexture( material, meshes, boneTransforms, slotPixels ), 3 ) ) continue;

                for ( auto const& mesh : meshes ) {
                    D3D12_DRAW_INDEXED_ARGUMENTS draw;
                    if ( !BindSkinnedMesh( mesh.get(), draw ) ) continue;
                    m_CmdList->DrawIndexedInstanced( draw.IndexCountPerInstance, 1, draw.StartIndexLocation, draw.BaseVertexLocation, 0 );
                    rs.RendererInfo.FrameDrawnTriangles += draw.IndexCountPerInstance / 3;
                }
            }
        } else if ( !m_SkeletalCBOverflowLogged ) {
            Logging::Wrn( "D3D12: skeletal CB ring overflow ({} bytes/frame). Skinned inventory preview dropped this frame.",
                      m_SkeletalCBBufferCapacity );
            m_SkeletalCBOverflowLogged = true;
        }
    }

    // Node attachments (a weapon in a hand, the lid of a chest, ...) - plain ExVertexStruct meshes, so the
    // non-skinned Preview pipeline draws them, one root-constant world matrix per node.
    zCArray<zCModelNodeInst*>* nodeList = model->GetNodeList();
    const int numNodes = nodeList ? std::min<int>( nodeList->NumInArray, static_cast<int>( boneTransforms.size() ) ) : 0;
    if ( numNodes > 0 ) {
        m_CmdList->SetPipelineState( m_Pipelines.Preview.PSO.Get() );
        m_CmdList->SetGraphicsRootSignature( m_Pipelines.Preview.RootSig.Get() );
        m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );   // b0 ViewProj

        auto& attachments = *vob->NodeAttachments;
        for ( int n = 0; n < numNodes; ++n ) {
            zCModelNodeInst* node = nodeList->Array[n];
            if ( !node || !node->NodeVisual ) continue;

            // Extract on first sight, and re-extract when the node's visual changed. The visual-changed
            // comparison is gated on Ready because the worker writes MeshVisualInfo::Visual as it finishes.
            auto it = attachments.find( n );
            if ( it == attachments.end() ) {
                WorldConverter::ExtractNodeVisualAsync( n, node, attachments );
                it = attachments.find( n );
            } else if ( !it->second.empty() && it->second[0]
                && it->second[0]->GetIsReady()
                && it->second[0]->Visual != node->NodeVisual ) {
                WorldConverter::ExtractNodeVisualAsync( n, node, attachments );
                it = attachments.find( n );
            }
            if ( it == attachments.end() ) continue;

            XMFLOAT4X4 attWorld;
            XMStoreFloat4x4( &attWorld, worldXm * XMLoadFloat4x4( &boneTransforms[n] ) );

            for ( MeshVisualInfo* mvi : it->second ) {
                // Still being extracted on a worker thread - skip it for this frame rather than race it.
                if ( !mvi || !mvi->GetIsReady() || !mvi->Visual ) continue;

                m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &attWorld, 0 );   // b1 World

                for ( auto const& [material, meshes] : mvi->Meshes ) {
                    if ( !bindDiffuse( material, InventoryRenderer::ItemTexture( material, meshes, slotPixels ), 2 ) ) continue;

                    for ( auto const& mesh : meshes ) {
                        D3D12_DRAW_INDEXED_ARGUMENTS draw;
                        if ( !BindStaticMesh( mesh.get(), draw ) ) continue;
                        m_CmdList->DrawIndexedInstanced( draw.IndexCountPerInstance, 1, draw.StartIndexLocation, draw.BaseVertexLocation, 0 );
                        rs.RendererInfo.FrameDrawnTriangles += draw.IndexCountPerInstance / 3;
                    }
                }
            }
        }
    }

    // Rebind the backbuffer alone (no depth) so the following 2D UI draws aren't depth-tested.
    m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
}





namespace {
	// Futures for the in-flight point-cube / rain-map recorders, live only between BeginShadowRecording and FinishShadowPasses.
	// Kept file-static (not a member) so D3D12GraphicsEngine.h doesn't have to pull in <future>; cleared rather
	// than reconstructed each frame so the vector keeps its capacity.
	std::vector<std::future<void>> g_ShadowRecordJobs;

	bool ShadowRecordJobsDone() {
		for ( const auto& j : g_ShadowRecordJobs )
			if ( j.valid() && j.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready ) return false;
		return true;
	}
}


D3D12CmdList* D3D12GraphicsEngine::BeginShadowList( UINT slot ) {
	// Resets one deferred-shadow (slot x frame-in-flight) allocator/list pair for recording, and returns the
	// open list (nullptr on failure — the caller then leaves that slot unrecorded and FinishShadowPasses
	// re-issues the pass inline). Safe without a GPU wait: this pair was last used kBackBufferCount frames ago
	// and Present() already fenced on that frame.
	Rhi::CommandAllocator*  alloc = m_ShadowCmdAllocators[slot][m_FrameIndex].Get();
	D3D12CmdList&           cl    = m_ShadowCmdLists[slot][m_FrameIndex];
	if ( !alloc || !cl ) return nullptr;
	if ( FAILED( alloc->Reset() ) ) return nullptr;
	// Through the wrapper, so this slot's state shadow is dropped with the list state it describes.
	if ( FAILED( cl.Reset( alloc, nullptr ) ) ) return nullptr;
	return &cl;
}


void D3D12GraphicsEngine::PrepareShadowPasses() {
	// MAIN THREAD ONLY: every Gothic read/mutation the point-cube and rain-shadow passes need — the range/sphere
	// culls, zCTexture::CacheIn, zCModel animation + texani state, the shared upload rings — resolved into
	// records that reference nothing but D3D12 handles, so D3D12PointShadows::Record and RecordRainShadowmap can
	// run on the pool. Runs AFTER D3D12ShadowMap::Prepare launched the cascade culls, so all of this overlaps them.
	//
	// The CSM cascades are deliberately not here: their prepare is split around the concurrent cull
	// (D3D12ShadowMap::Prepare launches it, FinishPrepare joins it and does the dependent build).
	if ( !m_FrameOpen ) return;
	ZoneScopedN( "Prepare shadow passes" );

	m_PointShadows.Prepare();
	PrepareRainShadowmap();
}


void D3D12GraphicsEngine::BeginShadowRecording() {
	// Step 2. Nothing between here and the lit geometry passes reads what the three shadow passes write, so
	// their recording is fanned out and this returns immediately; the caller records the depth prepass, the
	// GPU VOB cull, the light cull and SSAO into m_CmdList while the pool records shadows into its own lists.
	//
	// Queue ordering: the finished lists must land AHEAD of the lit geometry passes (the first readers of the
	// cascade map / point cubes). FinishShadowPasses executes them behind everything m_CmdList holds so far,
	// giving the GPU [part A][part B1][cascades][point cubes][rain map][part B2] even though the CPU recorded B1 first.
	m_ShadowRecordingPending = false;
	m_ShadowThreadedRecord = false;
	// ONLY the point/rain slots. The cascade slots belong to the per-cascade jobs launched way back in
	// D3D12ShadowMap::Prepare (which clears them itself before launching) — a fast cascade may already have
	// recorded and flagged itself by now, and clearing it here would silently drop that cascade's list.
	m_ShadowListRecorded[kPointShadowListIndex] = false;
	m_ShadowListRecorded[kRainShadowListIndex] = false;
	if ( !m_FrameOpen ) return;
	if ( !m_ShadowMap.IsPassReady() && !m_PointShadows.IsPassReady() && !m_RainShadowPassReady ) return;

	// Gated on the same ThreadedShadowCulling toggle the cascade cull uses (one ImGui checkbox / ini key for
	// both backends) plus the per-slot command lists actually existing.
	const bool threadedRecord = m_ShadowCmdListsReady
		&& Engine::GAPI->GetRendererState().RendererSettings.ThreadedShadowCulling
		&& Engine::RenderingThreadPool != nullptr;

	m_ShadowThreadedRecord = threadedRecord;
	// Part A only goes out early if the GPU is otherwise idle; B1 or the shadow submit carries it at the latest.
	FlushSceneIfGpuCaughtUp();
	BindSceneColorTarget();
	// Unthreaded, FinishShadowPasses records them inline: they draw the posed and arena-refreshed meshes B1 produces.
	if ( !threadedRecord ) return;

	// NOTE: only the point-cube and rain passes are fanned out here. The CSM cascades cannot be recorded yet —
	// their per-cascade caster sets are still being culled on the worker pool, and the Phase-C build that turns
	// those cull results into instance uploads + indirect args has to run on the main thread first. They are
	// recorded in FinishShadowPasses, right after that join.
	g_ShadowRecordJobs.clear();
	if ( m_PointShadows.IsPassReady() ) {
		g_ShadowRecordJobs.push_back( Engine::RenderingThreadPool->enqueue(
			[]( const std::stop_token& token, D3D12GraphicsEngine* self ) {
				if ( token.stop_requested() ) return;
				ZoneScopedN( "Record point shadows" );
				D3D12CmdList* cl = self->BeginShadowList( kPointShadowListIndex );
				if ( !cl ) return;
				self->m_PointShadows.Record( *cl );
				self->m_ShadowListRecorded[kPointShadowListIndex] = SUCCEEDED( cl->Close() );
			}, this ).future );
	}
	if ( m_RainShadowPassReady ) {
		g_ShadowRecordJobs.push_back( Engine::RenderingThreadPool->enqueue(
			[]( const std::stop_token& token, D3D12GraphicsEngine* self ) {
				if ( token.stop_requested() ) return;
				ZoneScopedN( "Record rain shadowmap" );
				D3D12CmdList* cl = self->BeginShadowList( kRainShadowListIndex );
				if ( !cl ) return;
				self->RecordRainShadowmap( *cl );
				self->m_ShadowListRecorded[kRainShadowListIndex] = SUCCEEDED( cl->Close() );
			}, this ).future );
	}
	m_ShadowRecordingPending = !g_ShadowRecordJobs.empty();
}


void D3D12GraphicsEngine::FinishShadowPasses() {
	// Step 3, run immediately before the lit geometry pass — which samples the cascade array and the point-light
	// cubes, so this is the last possible moment. Three things happen here, in order:
	//   1. Join the per-cascade cull -> build -> record chains (D3D12ShadowMap::WaitCascadeJobs) and the
	//      point/rain recorders launched in BeginShadowRecording. They have been running since Prepare, so
	//      this join should find them finished.
	//   2. Emit inline anything that could not record into its own list.
	//   3. Execute every finished list. The caller already submitted part B1 (prepass, culls, SSAO, sky IBL)
	//      and reopened m_CmdList, so GPU order ends up [part A][part B1][shadows][part B2].
	// Anything that failed to record is re-issued inline rather than dropped: skipping a pass would desync its
	// cross-frame resource-state tracking (D3D12PointShadows' per-slot cube states, m_RainShadowInReadState).
	m_SubmitMainWithShadows = false;
	if ( !m_FrameOpen ) return;

	// --- 1. join the per-cascade cull -> build -> record chains ---
	// Launched in D3D12ShadowMap::Prepare, so they should already be finished. This cannot move any later
	// regardless: the lit geometry pass below samples the cascade array.
	{
		const D3D12CpuTimerScope wait( "wait cascade jobs" );
		m_ShadowMap.WaitCascadeJobs();
	}

	// --- 2a. cascades that could NOT record inside their job (threading off, sun down, or the per-slot command
	// lists don't exist) still need their draws — and, when the sun is down, their clear — emitted somewhere.
	// Do it inline on the main list, exactly as the serial path always did.
	if ( m_ShadowMap.IsPassReady() ) {
		if ( m_ShadowMap.RecordedInJob() ) {
			m_ShadowRecordingPending = true;   // there is now at least one own-list batch to execute below
		} else {
			for ( UINT c = 0; c < kShadowCascades; ++c )
				m_ShadowMap.RecordCascade( c, m_CmdList, m_ShadowMap.IsSunUp() );
		}
	}
	m_PointShadows.RecordPlaceholderClear( m_CmdList );
	// Point cubes and rain map without threaded recording: same place in GPU order as their own lists would take.
	if ( !m_ShadowThreadedRecord ) {
		if ( m_PointShadows.IsPassReady() ) m_PointShadows.Record( m_CmdList );
		if ( m_RainShadowPassReady ) RecordRainShadowmap( m_CmdList );
	}

	// --- 2b/3. join the point/rain recorders and execute everything that landed in its own list ---
	if ( m_ShadowRecordingPending ) {
		{
			ZoneScopedN( "Join shadow recording" );
			const D3D12CpuTimerScope wait( "wait shadow recording" );
			for ( auto& j : g_ShadowRecordJobs ) if ( j.valid() ) j.get();
		}
		g_ShadowRecordJobs.clear();
		m_ShadowRecordingPending = false;

		Rhi::CommandList* lists[kShadowRecordSlots] = {};
		UINT numLists = 0;
		for ( UINT s = 0; s < kShadowRecordSlots; ++s )
			if ( m_ShadowListRecorded[s] ) lists[numLists++] = m_ShadowCmdLists[s][m_FrameIndex].Get();
		if ( numLists > 0 ) {
			// Submit mid-frame only onto an idle GPU; otherwise [main][shadows] ride in the frame's final submit,
			// so no part of this frame ever overlaps the previous one on the queue.
			if ( MidFrameFlushesWanted() && GpuCaughtUp() ) SubmitRecordedCommandsAndReopen( lists, numLists );
			else DeferRecordedCommandsAndReopen( lists, numLists );
			BindSceneColorTarget();   // the reopen dropped it; inline re-issues below record into this list
		}

		bool anyFailed = false;
		// Only when the jobs were SUPPOSED to record into their own lists — otherwise 2a already emitted every
		// cascade inline and re-issuing here would draw each of them twice.
		if ( m_ShadowMap.IsPassReady() && m_ShadowMap.RecordedInJob() ) {
			for ( UINT c = 0; c < kShadowCascades; ++c ) {
				// A lazily-frozen cascade launched no job, so its unrecorded slot is not a failure.
				if ( !m_ShadowMap.ShouldUpdateCascade( c ) ) continue;
				if ( !m_ShadowListRecorded[c] ) { m_ShadowMap.RecordCascade( c, m_CmdList, m_ShadowMap.IsSunUp() ); anyFailed = true; }
			}
		}
		if ( m_PointShadows.IsPassReady() && !m_ShadowListRecorded[kPointShadowListIndex] ) {
			m_PointShadows.Record( m_CmdList );
			anyFailed = true;
		}
		if ( m_RainShadowPassReady && !m_ShadowListRecorded[kRainShadowListIndex] ) {
			RecordRainShadowmap( m_CmdList );
			anyFailed = true;
		}
		if ( anyFailed && !m_ShadowRecordFailureLogged ) {
			m_ShadowRecordFailureLogged = true;   // log once, not once per frame
			Logging::Wrn( "D3D12: a shadow pass failed to record into its own command list — re-issued inline on the main command list (slower, but correct)." );
		}
	}

	// Hand the cascade array to PIXEL_SHADER_RESOURCE for the lit-pass PCF sampling; reverted at the top of next
	// frame's D3D12ShadowMap::Prepare. (The point-shadow cube and the rain map do their own transition inside
	// their own pass, which is self-contained in one list.)
	m_ShadowMap.TransitionToReadState( m_CmdList );

	// Every shadow list for this frame is now recorded and submitted (or was re-issued inline above), so the
	// point-shadow static cubes this frame (re)rendered have actually reached the GPU — only now may their slots
	// be marked cached. Deliberately after the early-out above: a frame that never got here must NOT validate a
	// static render it never issued, or that light loses its static shadow permanently (see CommitStaticCache).
	m_PointShadows.CommitStaticCache();

	// Restore the HDR scene-color RT (+ shared depth) for the lit passes that follow — the world pass renders
	// into the HDR target, not the swapchain (Phase 3); the tonemap resolve composites it at the end of the frame.
	BindSceneColorTarget();
}


UINT D3D12GraphicsEngine::ResolveShadowDiffuseSlot( zCTexture* tex ) const {
	// "Already cached in, never CacheIn from here" contract (see [[skeletal-texani-shared-slots]]) — a shadow
	// caster must not pull textures in — returning the SRV heap index the bindless b6 MaterialCB wants. Used by
	// every shadow-recorded skeletal mesh and node attachment; a pool thread can read the result safely because
	// the resolve itself always happens on the main thread in PrepareFrameSkeletals.
	if ( ResidentTexture resident; ResolveResidentTexture( tex, false, resident ) ) {
		if ( D3D12Texture* d12 = D3D12Texture::From( resident.Diffuse ); d12->HasSRV() ) return d12->GetSrvSlot();
	}
	return m_BlackTexture->GetSrvSlot();
}


UINT D3D12GraphicsEngine::ResolveDiffuseSlotCacheIn( zCTexture* tex ) {
	// The main-view variant: caches the texture in (the shadow paths deliberately don't) and returns its SRV
	// heap slot, falling back to the 1x1 black texture — the same fallback the old per-material descriptor-table
	// binds used, so an uncached material still draws exactly as before.
	if ( ResidentTexture resident; ResolveResidentTexture( tex, true, resident ) ) {
		if ( D3D12Texture* d12 = D3D12Texture::From( resident.Diffuse ); d12->HasSRV() ) return d12->GetSrvSlot();
	}
	return m_BlackTexture->GetSrvSlot();
}


bool D3D12GraphicsEngine::ResolveResidentTexture( zCTexture* tex, bool request, ResidentTexture& out ) {
	out = {};
	if ( !tex ) return false;
	TextureStreamer::Resident streamed;
	const TextureStreamer::Result result = request ? TextureStreamer::Request( tex, streamed ) : TextureStreamer::Peek( tex, streamed );
	if ( result != TextureStreamer::Result::NotStreamed ) {
		if ( result != TextureStreamer::Result::Ready ) return false;
		out = { streamed.Diffuse, streamed.Normal, streamed.Fx, streamed.Height, streamed.FxMaterial };
		return true;
	}

	const bool cached = request ? tex->CacheIn( 0.6f ) == zRES_CACHED_IN : tex->GetCacheState() == zRES_CACHED_IN;
	MyDirectDrawSurface7* surface = cached ? tex->GetSurface() : nullptr;
	if ( !surface || !surface->GetEngineTexture() ) return false;
	out = { surface->GetEngineTexture(), surface->GetNormalmap(), surface->GetFxMap(), surface->GetHeightmap(),
		static_cast<int>( surface->GetAvailableMaterials() ) };
	return true;
}


UINT D3D12GraphicsEngine::PackMaterialFx( UINT diffuseSlot, zCMaterial* mat ) const {
	return diffuseSlot == m_BlackTexture->GetSrvSlot() ? diffuseSlot : MaterialFx::PackDiffuseIndex( diffuseSlot, mat );
}


void D3D12GraphicsEngine::SetPreviewTexAni( zCMaterial* mat ) {
	float2 offset;
	if ( !MaterialFx::GetOffset( mat, offset ) ) offset = float2( 0.0f, 0.0f );
	m_CmdList->SetGraphicsRoot32BitConstants( 1, 2, &offset, 16 );
}


bool D3D12GraphicsEngine::CreateLightCullBuffers( INT2 size ) {
	// Per-resolution CLUSTERED Forward+ grid storage (P2.14; tiled P2.9b-2 predecessor). Recreated on resize
	// alongside the depth buffer. RW_LightGrid: one MAX_ACTIVE_LIGHTS-bit membership mask plus its WordOccupancy
	// summary word (LightGridStride() words) per (16x16 screen tile x Z slice) cluster. There is no
	// separate index-list buffer: the mask itself IS the light list (bit i = light i). DEFAULT-heap UAV buffer
	// created in UNORDERED_ACCESS; each frame DispatchLightCulling writes it (UAV) then transitions it to
	// PIXEL_SHADER_RESOURCE for the lit geometry passes to read, then back.
	if ( size.x <= 0 || size.y <= 0 ) return false;
	Rhi::Device* device = m_Rhi.Get();

	constexpr UINT kTileSize = 16;
	m_NumTilesX = (static_cast<UINT>(size.x) + kTileSize - 1) / kTileSize;
	m_NumTilesY = (static_cast<UINT>(size.y) + kTileSize - 1) / kTileSize;
	const UINT numTiles = m_NumTilesX * m_NumTilesY;
	if ( numTiles == 0 ) return false;
	if ( m_LightGridCapacity == 0 ) m_LightGridCapacity = kLightGridStartWords + 1;
	// MUST match NUM_Z_SLICES in Shaders/D3D12/include/ForwardPlusTypes.hlsl — both sides derive the same
	// cluster index (tileIndex * kNumZSlices + slice) from it, so a mismatch silently misindexes every cluster.
	const UINT numClusters = numTiles * kNumZSlices;

	D3D12MA::ALLOCATION_DESC heapDefault = {};
	heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	auto makeUavBuffer = [&]( UINT64 bytes, const wchar_t* name, ComPtr<Rhi::Resource>& out ) -> bool {
		D3D12_RESOURCE_DESC bd = {};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = bytes;
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, out.ReleaseAndGetAddressOf() ) ) ) {
			Logging::Wrn( "D3D12: failed to create a light-cull UAV buffer." );
			return false;
		}
		out->SetName( name );
		return true;
		};

	if ( !makeUavBuffer( static_cast<UINT64>(numClusters) * m_LightGridCapacity * sizeof( uint32_t ), L"LightGrid", m_LightGridBuffer ) )
		return false;
	m_LightGridInPixelState = false;   // freshly created in UNORDERED_ACCESS (see DispatchLightCulling round-trip)
	return true;
}



static UINT WantedLightGridStride( UINT lights ) {
	return 1 + std::clamp( ( lights + 31u ) / 32u, 1u, kMaskWordsPerCluster );
}


UINT D3D12GraphicsEngine::LightGridStride() const {
	// Capped to the buffer: root SRVs have no bounds check, so a failed grow drops the farthest lights instead.
	return std::min( WantedLightGridStride( m_FrameLightCount ), m_LightGridCapacity );
}


bool D3D12GraphicsEngine::EnsureLightGrid() {
	const UINT stride = WantedLightGridStride( m_FrameLightCount );
	if ( m_LightGridBuffer && stride <= m_LightGridCapacity ) return true;
	const UINT oldCapacity = m_LightGridCapacity;
	const bool oldReadState = m_LightGridInPixelState;
	ComPtr<Rhi::Resource> old = m_LightGridBuffer;   // frames in flight still read it
	m_LightGridCapacity = 1 + std::min( std::bit_ceil( stride - 1 ), kMaskWordsPerCluster );
	if ( !CreateLightCullBuffers( m_Resolution ) ) {
		m_LightGridBuffer = old;
		m_LightGridCapacity = oldCapacity;
		m_LightGridInPixelState = oldReadState;
		return m_LightGridBuffer != nullptr;
	}
	QueueAfterFrameRetired( [old] {} );
	return true;
}


bool D3D12GraphicsEngine::CreateVobInstanceBuffers() {
	// The shadow ring is statically partitioned: each CSM cascade (and the rain shadowmap) writes its own slice with a
	// local cursor, which is what makes a cascade's instance upload safe on its own worker thread.
	return CreateUploadRing( UploadRing::VobInstances ) && CreateUploadRing( UploadRing::ShadowInstances );
}


// ---- Static point-light clustering ------------------------------------------------------------------------
// Gothic lights a room with 10-30 co-located static "atmospheric" lights. There are not enough shadow cubes to
// give each one its own, and giving none a cube lets the whole set bleed through walls — but since they share a
// room, ONE cube between them occludes them all about equally. So static lights are bucketed by a coarse
// world-space grid and share their bucket's cube; each still shades from its own position/colour/range, only
// the cube lookup (GPULight::ShadowOrigin/ShadowRange) is redirected.
//
// A cluster is derived from its CELL and only ever grows. That is load-bearing: the point-shadow static cache
// re-renders a slot whenever its origin or range changes, so deriving either from the currently VISIBLE members
// would invalidate the cube every time the camera turned.
namespace {
	// One visible point light on its way into the GPU light buffer. Built and distance-sorted by
	// BuildFrameLightBuffer; the SHADOW half of each entry (key/shadowOrigin/shadowRange) is copied off the
	// slot selector's own dome-swept candidate for the same light, so both agree on which cube it samples.
	struct FrameLightCand {
		zCVobLight* vob;
		XMFLOAT3    pos;
		float       range;
		float       distSq;
		bool        isStatic;         // Gothic's true IsStatic() — governs specular scale / DisableStaticPointlights
		bool        baked;            // static and not a PFX light: already in the baked lighting, so SSGI skips it
		bool        isIndoor;
		uint32_t    rtMask;           // GPULight::RtShadowMask before the carrier exclusion
		XMFLOAT3    shadowOrigin;   // the CUBE's centre — the light's own, or its cluster's
		float       shadowRange;    // the CUBE's far-plane basis — likewise
		uint64_t    key;            // slot-ownership identity: the vob pointer, or a tagged cluster cell
		bool        farField;       // in the static-light bake: fades out where the far field fades in
	};

	constexpr float    kStaticClusterCell = 400.0f;   // Gothic world units; ~one room
	constexpr float    kClusterRangeQuantum = 128.0f; // cluster range snaps up to this, so it settles quickly
	// Tag bit marking a cluster key apart from a light's own identity (its zCVobLight*). The game is 32-bit, so a
	// real pointer widened to uint64 can never reach bit 63 — no collision is possible.
	constexpr uint64_t kClusterKeyTag = 0x8000000000000000ull;

	struct StaticCluster {
		XMFLOAT3 centre = {};      // cell centre — fixed for the lifetime of the cell
		float    range = 0.0f;     // grow-only: covers every member ever seen, quantized up
		UINT     seenCount = 0;    // grow-only: most static lights ever seen at once in this cell
	};
	gtl::flat_hash_map<uint64_t, StaticCluster> g_StaticClusters;

	XMINT3 ClusterCellOf( const XMFLOAT3& p ) {
		return XMINT3( static_cast<int>( std::floor( p.x / kStaticClusterCell ) ),
			static_cast<int>( std::floor( p.y / kStaticClusterCell ) ),
			static_cast<int>( std::floor( p.z / kStaticClusterCell ) ) );
	}
	uint64_t ClusterKeyOf( const XMINT3& c ) {
		uint64_t h = 1469598103934665603ull;   // FNV-1a over the three cell coords
		h = (h ^ static_cast<uint32_t>( c.x )) * 1099511628211ull;
		h = (h ^ static_cast<uint32_t>( c.y )) * 1099511628211ull;
		h = (h ^ static_cast<uint32_t>( c.z )) * 1099511628211ull;
		return h | kClusterKeyTag;
	}
	XMFLOAT3 ClusterCentreOf( const XMINT3& c ) {
		return XMFLOAT3( (c.x + 0.5f) * kStaticClusterCell,
			(c.y + 0.5f) * kStaticClusterCell,
			(c.z + 0.5f) * kStaticClusterCell );
	}

	// Eligible when the cube would hold the world mesh alone anyway: a level light Gothic marks static whose
	// category is not opted into VOB/NPC casters. One cube occludes a room's fill lights about equally.
	bool IsClusterEligible( const PointLightSlotSelector::Candidate& c ) {
		return c.light && c.light->IsStaticVobLight && c.restrictToWorld;
	}

	void AssignStaticLightClusters( std::vector<PointLightSlotSelector::Candidate>& cands ) {
		// Cell coordinates are world-space, so the cache must not survive a world change (a different world would
		// inherit another world's cluster extents). The BSP tree pointer is the cheapest available world identity.
		static const void* s_clusterWorld = nullptr;
		const void* world = Engine::GAPI->GetLoadedWorldInfo() ? Engine::GAPI->GetLoadedWorldInfo()->BspTree : nullptr;
		if ( world != s_clusterWorld ) { g_StaticClusters.clear(); s_clusterWorld = world; }

		// Pass 1 - fold this frame's candidates into the per-cell state (all grow-only). The DOME sweep, not
		// the visible set, so a cell's extents no longer depend on where the camera looks.
		static gtl::flat_hash_map<uint64_t, UINT> s_cellCount;   // frame path: capacity reused, no realloc
		s_cellCount.clear();
		for ( const PointLightSlotSelector::Candidate& c : cands ) {
			if ( !IsClusterEligible( c ) ) continue;
			const XMINT3 cell = ClusterCellOf( c.shadowOrigin );
			const uint64_t key = ClusterKeyOf( cell );
			++s_cellCount[key];
			StaticCluster& cl = g_StaticClusters[key];
			if ( cl.range == 0.0f ) cl.centre = ClusterCentreOf( cell );
			// How far the shared cube has to reach to still occlude THIS member: its distance off the cell centre
			// plus its own radius. A member whose range vastly exceeds the cell would inflate the shared cube, but
			// that is the safe direction — an undersized cube reads as "fully shadowed" past its far plane.
			const float dx = c.shadowOrigin.x - cl.centre.x, dy = c.shadowOrigin.y - cl.centre.y,
				dz = c.shadowOrigin.z - cl.centre.z;
			const float reach = std::sqrt( dx * dx + dy * dy + dz * dz ) + c.shadowRange;
			if ( reach > cl.range ) cl.range = std::ceil( reach / kClusterRangeQuantum ) * kClusterRangeQuantum;
		}
		for ( const auto& [key, n] : s_cellCount ) {
			StaticCluster& cl = g_StaticClusters[key];
			if ( n > cl.seenCount ) cl.seenCount = n;
		}

		// Pass 2 — redirect the members of any cell that has EVER held two or more static lights. A cell that has
		// only ever held ONE keeps that light's own, better-centred cube: clustering a lone light would move its
		// cube up to a half-diagonal away and inflate its range for no benefit. seenCount is monotonic, so a cell
		// never flips back and forth as members come and go.
		for ( PointLightSlotSelector::Candidate& c : cands ) {
			if ( !IsClusterEligible( c ) ) continue;
			const auto it = g_StaticClusters.find( ClusterKeyOf( ClusterCellOf( c.shadowOrigin ) ) );
			if ( it == g_StaticClusters.end() || it->second.seenCount < 2 ) continue;
			c.key = it->first;
			c.shadowOrigin = it->second.centre;
			c.shadowRange = it->second.range;
		}
	}
}


bool D3D12GraphicsEngine::CreateLightBuffer() {
	// Per-frame point-light StructuredBuffers (one per in-flight frame). The whole visible-light list is
	// rewritten from offset 0 each frame, so these are plain persistently-mapped UPLOAD snapshots, bound
	// as a root SRV. Sized kMaxFrameLights * sizeof(GPULight).
	Rhi::Device* device = m_Rhi.Get();
	D3D12MA::ALLOCATION_DESC uploadHeap = {};
	uploadHeap.HeapType = DefaultUploadHeapType;

	D3D12_RESOURCE_DESC bufDesc = {};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = static_cast<UINT64>(kMaxFrameLights) * sizeof( GPULight );
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	for ( UINT i = 0; i < kBackBufferCount; ++i ) {
		if ( FAILED( CreateGpuReadRing( bufDesc, m_LightBuffer[i] ) ) )
			return false;
		m_LightBuffer[i]->SetName( i == 0 ? L"PointLightBuffer0" : L"PointLightBuffer1" );
		D3D12_RANGE noRead = { 0, 0 };
		if ( FAILED( m_LightBuffer[i]->Map( 0, &noRead, reinterpret_cast<void**>( &m_LightBufferPtr[i] ) ) ) )
			return false;
	}
	m_LightBufferCapacity = kMaxFrameLights;
	return true;
}


void D3D12GraphicsEngine::UploadWorldTessConstants() {
	uint8_t* mapped = m_ShadowCBMapped[m_FrameIndex];
	if ( !mapped ) return;
	WorldTessCBData cb = {};   // tess fields zeroed while inactive: the HS then sees range 0 and factor 0
	const GothicRendererSettings& s = Engine::GAPI->GetRendererState().RendererSettings;
	cb.HeightDepth = std::max( s.HeightMapDepth, 0.0f );
	cb.HeightShadowSteps = static_cast<float>( std::clamp( s.HeightMapShadowSteps, 0, 32 ) );
	cb.HeightShading = s.HeightMapShading ? 1.0f : 0.0f;
	cb.HeightRange = std::max( s.HeightMapRange, 0.0f );
	cb.PomSteps = static_cast<float>( std::clamp( s.HeightMapPomSteps, 8, 64 ) );
	cb.PomFlags = static_cast<float>( ( ( s.HeightMapPom && s.HeightMapShading ) ? 1 : 0 ) | ( s.HeightMapSilhouettes ? 2 : 0 ) );
	cb.TessActive = m_WorldTessActive ? 1.0f : 0.0f;
	if ( m_WorldTessActive ) {
		constexpr float kTargetPixelsPerSegment = 10.0f;   // screen size one tessellated edge segment aims for
		const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
		const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
		cb.CamPos[0] = camPos.x; cb.CamPos[1] = camPos.y; cb.CamPos[2] = camPos.z;
		cb.MaxFactor = static_cast<float>( std::clamp( s.WorldTessellationMaxFactor, 1, 16 ) );
		cb.UnitsPerPx = 2.0f / ( std::max( projM._22, 1e-4f ) * static_cast<float>( std::max( m_Resolution.y, 1 ) ) ) * kTargetPixelsPerSegment;
		cb.Range = std::max( s.WorldTessellationRange, 1.0f );
		cb.Strength = std::clamp( s.WorldTessellationStrength, 0.0f, 1.0f );
		cb.FadeStart = 0.75f * cb.Range;
		cb.DispScale = cb.HeightDepth;
		cb.Debug = static_cast<float>( s.WorldTessDebug );
		// Footprints sink into the tessellated ground: same map and values the lit passes read (UploadWetnessConstants)
		const float cover = SnowTracks::ShadedCover();
		const D3D12SnowTracks::ShadeConstants prints = m_SnowTracks ? m_SnowTracks->Shading() : D3D12SnowTracks::ShadeConstants{};
		if ( cover > 0.0f && prints.index != 0xFFFFFFFFu ) {
			cb.PrintIndex = prints.index;
			cb.PrintFill = prints.fill;
			cb.PrintDepth = D3D12SnowTracks::PrintDepth( cover, s.GroundSnowDepth );
			cb.PrintCover = cover;
			cb.PrintOrigin[0] = prints.originTexel[0];
			cb.PrintOrigin[1] = prints.originTexel[1];
		}
	}
	if ( cb.PrintDepth <= 0.0f ) cb.PrintIndex = 0xFFFFFFFFu;
	memcpy( mapped + kWorldTessCbOffset, &cb, sizeof( cb ) );
}

void D3D12GraphicsEngine::UpdateWorldTessTable() {
	WorldTessOverrides& ov = GetWorldTessOverrides();
	// Also rebuilt (by UpdateMaterialMaps) when a canonical mesh's height slot changed: m_WorldTessTableVersion reset to UINT32_MAX
	if ( ov.GetVersion() == m_WorldTessTableVersion ) return;
	m_WorldTessTableVersion = ov.GetVersion();

	const uint32_t meshCount = ov.GetMeshCount();
	const std::vector<XMFLOAT4>& gpuTable = ov.GetGpuTable();
	m_WorldTessScratch.assign( gpuTable.begin(), gpuTable.end() );
	// Height slot of a mesh's texture: 0xFFFE = none / not loaded
	auto meshHeightSlot = [&]( uint32_t mesh ) -> uint32_t {
		if ( mesh >= m_WorldTessMeshTex.size() || m_WorldTessMeshTex[mesh] >= m_WorldTessUniqueHeight.size() ) return 0xFFFEu;
		const uint32_t slot = m_WorldTessUniqueHeight[m_WorldTessMeshTex[mesh]];
		return slot < 0xFFFEu ? slot : 0xFFFEu;
	};
	for ( size_t e = 0; e < m_WorldTessScratch.size(); e++ ) {
		// .w = low 16: 0xFFFF for meshes (own material's slot), else the canonical mesh's height slot / 0xFFFE; high 16: half UV density
		uint32_t low = 0xFFFFu, densityMesh = static_cast<uint32_t>( e );
		if ( e >= meshCount ) {
			densityMesh = ov.GetBoundaryCanonicalMesh( static_cast<uint32_t>( e ) - meshCount );
			low = densityMesh < meshCount ? meshHeightSlot( densityMesh ) : 0xFFFEu;
		}
		const uint32_t density = densityMesh < meshCount ? DirectX::PackedVector::XMConvertFloatToHalf( ov.GetMeshUvDensity( densityMesh ) ) : 0u;
		const uint32_t bits = low | ( density << 16 );
		memcpy( &m_WorldTessScratch[e].w, &bits, sizeof( bits ) );
	}
	const std::vector<XMFLOAT4>& table = m_WorldTessScratch;
	// Frames still in flight read the old one: keep it alive until they retire
	if ( m_WorldTessTable ) QueueResourceForRelease( std::move( m_WorldTessTable ) );
	if ( table.empty() ) return;

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = static_cast<UINT64>( table.size() ) * sizeof( XMFLOAT4 );
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<Rhi::Resource> buffer;
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, buffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Err( "D3D12: world tessellation override table ({} entries) could not be created; tessellation off.", table.size() );
		return;
	}
	buffer->SetName( L"WorldTessParams" );
	if ( !UploadBufferData( buffer.Get(), table.data(), desc.Width ) ) {
		Logging::Err( "D3D12: world tessellation override table upload failed; tessellation off." );
		return;
	}
	FlushTextureUploads();
	m_WorldTessTable = std::move( buffer );
}

void D3D12GraphicsEngine::UpdateMaterialMaps() {
	const GothicRendererSettings& s = Engine::GAPI->GetRendererState().RendererSettings;
	WorldTessOverrides& ov = GetWorldTessOverrides();
	// An edited MaterialInfo (roughness override) re-resolves the GPU world materials and the GPU VOB templates.
	if ( const uint32_t mi = g_MaterialInfoEpoch.load( std::memory_order_relaxed ); mi != m_MaterialInfoEpochSeen ) {
		m_MaterialInfoEpochSeen = mi;
		m_HeightPartitionEpoch++;
		if ( m_GpuScene ) m_GpuScene->InvalidateMaterials();
	}
	if ( ov.GetVersion() != m_MaterialMapsTexVersion ) {
		m_MaterialMapsTexVersion = ov.GetVersion();
		m_WorldTessUniqueTex.clear();
		const uint32_t meshCount = ov.GetMeshCount();
		m_WorldTessMeshTex.assign( meshCount, UINT32_MAX );
		for ( uint32_t m = 0; m < meshCount; m++ ) {
			zCMaterial* mat = ov.GetMeshMaterial( m );   // unique by material: its texture is read live each frame
			if ( !mat ) continue;
			const auto it = std::find( m_WorldTessUniqueTex.begin(), m_WorldTessUniqueTex.end(), mat );
			m_WorldTessMeshTex[m] = static_cast<uint32_t>( it - m_WorldTessUniqueTex.begin() );
			if ( it == m_WorldTessUniqueTex.end() ) m_WorldTessUniqueTex.push_back( mat );
		}
		m_WorldTessUniqueHeight.assign( m_WorldTessUniqueTex.size(), kMaterialMapsNone );
		m_WorldTessTableVersion = UINT32_MAX;   // canonical slots must be re-resolved into the table
	}

	const bool pomState = s.HeightMapPom && s.HeightMapShading;
	if ( pomState != m_HeightPomState ) { m_HeightPomState = pomState; m_HeightPartitionEpoch++; }

	// Heights stream in asynchronously; resolve outside the lock, GetSrvSlot may not be lock-free everywhere
	if ( s.HeightMapShading || s.WorldTessellation ) {
		m_MaterialMapsPending.clear();
		for ( size_t u = 0; u < m_WorldTessUniqueTex.size(); u++ ) {
			zCTexture* tex = m_WorldTessUniqueTex[u]->GetAniTexture();
			// A cached-out texture's surface pointer dangles (don't force a cache-in either): it has no height slot then
			ResidentTexture maps;
			ResolveResidentTexture( tex, false, maps );
			D3D12Texture* d3d12Diffuse = maps.Diffuse ? D3D12Texture::From( maps.Diffuse ) : nullptr;
			const bool resident = d3d12Diffuse && d3d12Diffuse->HasSRV();
			uint32_t height = kMaterialMapsNone;
			if ( GfxTexture* h = resident ? maps.Height : nullptr ) {
				D3D12Texture* d3d12Height = D3D12Texture::From( h );
				if ( d3d12Height->HasSRV() ) height = d3d12Height->GetSrvSlot();
			}
			if ( m_WorldTessUniqueHeight[u] != height ) {
				m_WorldTessUniqueHeight[u] = height;
				m_WorldTessTableVersion = UINT32_MAX;   // boundary entries carry the canonical mesh's slot
				m_HeightPartitionEpoch++;
			}
			if ( resident ) m_MaterialMapsPending.emplace_back( d3d12Diffuse->GetSrvSlot(), height );
		}
		std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
		for ( const auto& [diffuseSlot, height] : m_MaterialMapsPending ) {
			if ( diffuseSlot >= kMaterialMapsSlot || m_MaterialMaps.size() < ( diffuseSlot + 1 ) * 2u ) continue;
			uint32_t& entry = m_MaterialMaps[diffuseSlot * 2u];
			if ( entry != height ) { entry = height; m_MaterialMapsDirty = true; }
		}
	}
	UploadMaterialMaps();
}

void D3D12GraphicsEngine::UploadMaterialMaps() {
	{
		std::lock_guard<std::mutex> lock( m_SrvHeapMutex );
		if ( !m_MaterialMapsDirty || m_MaterialMaps.empty() ) return;
		m_MaterialMapsScratch = m_MaterialMaps;   // FreeSrvSlot writes the mirror off-thread
		m_MaterialMapsDirty = false;
	}
	const UINT64 bytes = m_MaterialMapsScratch.size() * sizeof( uint32_t );
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = bytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<Rhi::Resource> buffer;
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, buffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Err( "D3D12: material-maps table could not be created; height maps off." );
		return;
	}
	buffer->SetName( L"MaterialMaps" );
	if ( !UploadBufferData( buffer.Get(), m_MaterialMapsScratch.data(), bytes ) ) {
		Logging::Err( "D3D12: material-maps table upload failed; height maps off." );
		return;
	}
	FlushTextureUploads();
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = static_cast<UINT>( m_MaterialMapsScratch.size() / 2 );
	srv.Buffer.StructureByteStride = 2 * sizeof( uint32_t );
	m_Rhi->CreateShaderResourceView( buffer.Get(), &srv, GetSrvCpuHandle( kMaterialMapsSlot ) );
	// Frames still in flight read the old one: keep it alive until they retire
	if ( m_MaterialMapsBuffer ) QueueResourceForRelease( std::move( m_MaterialMapsBuffer ) );
	m_MaterialMapsBuffer = std::move( buffer );
}

void D3D12GraphicsEngine::UpdateWorldWaveSources() {
	const uint32_t version = MaterialFx::GetWorldWaveSourcesVersion();
	if ( version == m_WorldWaveSourceVersion ) return;
	m_WorldWaveSourceVersion = version;

	const std::vector<uint32_t>& data = MaterialFx::GetWorldWaveSources();
	// One element = the placeholder, which MaterialFx.hlsl never reads: a lone real element gets a zero pad
	const UINT count = std::max<UINT>( static_cast<UINT>( data.size() ), data.empty() ? 1u : 2u );
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = static_cast<UINT64>( count ) * sizeof( uint32_t );
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<Rhi::Resource> buffer;
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, buffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Err( "D3D12: wave-source buffer ({} elements) could not be created; material borders won't follow waves.", count );
		return;
	}
	buffer->SetName( L"WorldWaveSources" );
	if ( !data.empty() ) {
		std::vector<uint32_t> padded( data );
		padded.resize( count, 0u );
		if ( !UploadBufferData( buffer.Get(), padded.data(), desc.Width ) ) {
			Logging::Err( "D3D12: wave-source upload failed; material borders won't follow waves." );
			return;
		}
		FlushTextureUploads();
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = count;
	srv.Buffer.StructureByteStride = sizeof( uint32_t );
	m_Rhi->CreateShaderResourceView( buffer.Get(), &srv, GetSrvCpuHandle( kWorldWaveSourceSlot ) );
	// Frames still in flight read the old one: keep it alive until they retire
	if ( m_WorldWaveSourceBuffer ) QueueResourceForRelease( std::move( m_WorldWaveSourceBuffer ) );
	m_WorldWaveSourceBuffer = std::move( buffer );
}

void D3D12GraphicsEngine::UpdateCompiledLightmaps() {
	if ( CompiledLightmaps::GetGeneration() == m_LightmapGeneration ) return;
	m_LightmapGeneration = CompiledLightmaps::GetGeneration();
	// Frames in flight may still sample the old one
	if ( m_LightmapArray ) QueueResourceForRelease( std::move( m_LightmapArray ) );
	m_LightmapArray.Reset();
	const std::vector<uint16_t> texels = CompiledLightmaps::TakeTexels();
	if ( texels.empty() ) return;

	constexpr UINT size = CompiledLightmaps::kLayerSize;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = size;
	desc.Height = size;
	desc.DepthOrArraySize = static_cast<UINT16>( CompiledLightmaps::GetNumLayers() );
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_B5G6R5_UNORM;
	desc.SampleDesc.Count = 1;
	Microsoft::WRL::ComPtr<Rhi::Resource> array;
	std::vector<D3D12_SUBRESOURCE_DATA> layers( desc.DepthOrArraySize );
	for ( size_t i = 0; i < layers.size(); ++i ) layers[i] = { texels.data() + i * size * size, size * 2, size * size * 2 };
	if ( m_LightmapSrvSlot == UINT_MAX ) m_LightmapSrvSlot = AllocateSrvSlot();
	if ( m_LightmapSrvSlot == UINT_MAX
		|| FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, array.ReleaseAndGetAddressOf() ) )
		|| !UploadTextureSubresources( array.Get(), layers.data(), static_cast<UINT>( layers.size() ) ) ) {
		Logging::Err( "D3D12: compiled lightmaps ({} layers) could not be created.", layers.size() );
		return;
	}
	array->SetName( L"CompiledLightmaps" );
	FlushTextureUploads();
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = desc.Format;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2DArray.MipLevels = 1;
	srv.Texture2DArray.ArraySize = desc.DepthOrArraySize;
	m_Rhi->CreateShaderResourceView( array.Get(), &srv, GetSrvCpuHandle( m_LightmapSrvSlot ) );
	m_LightmapArray = std::move( array );
}

void D3D12GraphicsEngine::UpdateFarField() {
	UpdateCompiledLightmaps();
	const StaticLightFarField& farField = GetStaticLightFarField();
	const GothicRendererSettings& s = Engine::GAPI->GetRendererState().RendererSettings;
	const bool active = farField.IsActive();
	if ( uint8_t* mapped = m_ShadowCBMapped[m_FrameIndex] ) {
		FarFieldCBData cb = {};
		StaticLightFarField::Crossfade( active, cb.Near, cb.InvFade );
		cb.Enabled = !active ? 0u : !farField.UsesEngineLight() ? 1u : m_LightmapArray ? 2u | m_LightmapSrvSlot << 2 : 2u;
		cb.SsrGate = SsrGateReady() ? m_SsrGateUavSlot + 1u : 0u;
		memcpy( mapped + kFarFieldCbOffset, &cb, sizeof( cb ) );
	}
	if ( farField.GetVersion() == m_FarFieldVersion ) return;
	m_FarFieldVersion = farField.GetVersion();

	// The instances carry the VOB half in their color bytes
	if ( m_GpuScene ) m_GpuScene->RewriteVobInstances();

	const std::vector<uint32_t>& data = farField.GetVertexIrradiance();
	const UINT count = active && data.size() > 1 ? static_cast<UINT>( data.size() ) : 1u;
	if ( count == 1 && !m_FarFieldUploaded ) return;   // still the placeholder

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = static_cast<UINT64>( count ) * sizeof( uint32_t );
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<Rhi::Resource> buffer;
	// COMMON: a buffer promotes to COPY_DEST on the copy queue and to a shader resource on the direct queue
	if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, buffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Err( "D3D12: far-field vertex buffer ({} vertices) could not be created; far field off.", count );
		return;
	}
	buffer->SetName( L"FarFieldVertexIrradiance" );
	if ( count > 1 ) {
		if ( !UploadBufferData( buffer.Get(), data.data(), desc.Width ) ) {
			Logging::Err( "D3D12: far-field vertex upload failed; far field off." );
			return;
		}
		FlushTextureUploads();
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = count;
	srv.Buffer.StructureByteStride = sizeof( uint32_t );
	m_Rhi->CreateShaderResourceView( buffer.Get(), &srv, GetSrvCpuHandle( kFarFieldVertexSlot ) );
	// Frames still in flight read the old one: keep it alive until they retire
	if ( m_FarFieldVertexBuffer ) QueueResourceForRelease( std::move( m_FarFieldVertexBuffer ) );
	m_FarFieldVertexBuffer = std::move( buffer );
	m_FarFieldUploaded = count > 1;
}


void D3D12GraphicsEngine::BuildFrameLightBuffer() {
	// Rebuild this frame's point-light buffer from the visible-light set collected in OnStartWorldRendering.
	// Mirrors D3D11 D3D11TiledDeferredShading::CullLights' CPU fill: skip disabled lights, unpack the color
	// DWORD (0xAARRGGBB), apply the fixed 1.2 lightFactor, store world-space position + range. View-space
	// position / shadow index are left defaulted (world-space shading in the MVP; tiling fills them later).
	m_FrameLightCount = 0;
	const UINT frame = m_FrameIndex;
	m_LightCbUsed[frame] = 0;   // the ring restarts with the frame's first light build
	UpdateFarField();
	const bool farFieldActive = GetStaticLightFarField().IsActive();
	if ( !m_LightBuffer[frame] || !m_LightBufferPtr[frame] ) return;

	// Built in CPU memory: selection and the range clamp below read it back, which the mapped ring must never see.
	static std::vector<GPULight> s_lightStage;
	if ( s_lightStage.size() < m_LightBufferCapacity ) s_lightStage.resize( m_LightBufferCapacity );
	GPULight* dst = s_lightStage.data();
	UINT count = 0;
	constexpr float lightFactor = 1.2f;   // matches D3D11 CullLights RGB scale

	// Parallel to dst[]: the slot-ownership identity per GPULight index, so the shadow selection below can map a
	// chosen light back to its identity for STABLE per-light cube ownership. For a CLUSTERED static light this
	// key is its cluster's, not its own — that is what makes several lights share one cube.
	static std::vector<uint64_t> s_lightKeys;
	s_lightKeys.clear();

	// View-space transform for PositionView (consumed by the tiled light-culling CS). Mirrors D3D11
	// CullLights EXACTLY: transpose(GetViewMatrixXM()) then a row-vector transform of the world position,
	// so the view space this fills matches what the cull shader's frustum is built in.
	const XMMATRIX view = XMMatrixTranspose( Engine::GAPI->GetViewMatrixXM() );

	// Static-light policy. A point light with no shadow cube shades UNSHADOWED and lights through walls, and
	// cubes are the scarce resource. Four mechanisms, in the order they apply:
	//   1. DisableStaticPointlights — drop static lights outright; under HDR they stack into an over-bright
	//      interior.
	//   2. CLUSTERING (above) — one cube per grid cell instead of one per light.
	//   3. The STATIC TIER — every light gets a cube there, baked once and cached; the scarce overlay tier
	//      holds only the movers, so a room full of fill lights cannot starve a torch of its NPC shadow.
	//   4. RANGE CLAMPING (below) — a static light that still gets no cube keeps its slot but has its shading
	//      range cut, so it lights its alcove instead of reaching through a wall. An absent light is a visible
	//      hole; a range-limited one is not.
	//
	// Sorting by distance also fixes the overflow case: the buffer keeps the NEAREST lights rather than
	// whatever BSP order CollectVisibleVobs emitted first.
	const GothicRendererSettings& lightSettings = Engine::GAPI->GetRendererState().RendererSettings;
	const bool dropStaticLights = lightSettings.DisableStaticPointlights;
	const bool pointShadowsOn = lightSettings.EnablePointlightShadows != GothicRendererSettings::PLS_DISABLED;
	// "Is the camera indoors" for the indoor/outdoor gate below. The player vob carries Gothic's own indoor flag
	// (the same sector state D3D11 keys its indoor/outdoor vob filtering off).
	const zCVob* playerVob = Engine::GAPI->GetPlayerVob();
	const bool cameraIndoors = playerVob && playerVob->IsIndoorVob();

	// A distance sweep of every registered light against the domes, NOT the visible set - turning away from a
	// light must not cost it its cube. Clustering then redirects co-located static members onto one cube.
	m_PointShadows.BuildCandidates();
	std::vector<PointLightSlotSelector::Candidate>& shadowCands = m_PointShadows.GetCandidates();
	// Ray-traced point shadows trace to each light itself; clusters only exist to share cubes
	const bool rtPoints = m_RtPointShadowsActive;
	if ( !rtPoints ) AssignStaticLightClusters( shadowCands );
	// Static mode and world-restricted lights keep characters out, like their cubes do
	const uint32_t rtStaticMask = D3D12RayTracing::kMaskWorld | D3D12RayTracing::kMaskVob;
	const bool rtStaticOnly = lightSettings.EnablePointlightShadows == GothicRendererSettings::PLS_STATIC_ONLY;
	// vob -> its candidate, so the fill loop can copy the shadow half off the answer the selector will use.
	// A visible light with no candidate is outside the dome and simply gets no cube.
	static gtl::flat_hash_map<const zCVob*, const PointLightSlotSelector::Candidate*> s_candByVob;
	s_candByVob.clear();
	for ( const PointLightSlotSelector::Candidate& c : shadowCands )
		if ( c.light && c.light->Vob ) s_candByVob.emplace( c.light->Vob, &c );

	static std::vector<FrameLightCand> s_cands;   // static: capacity is reused, no per-frame allocation
	s_cands.clear();

	const XMVECTOR camPos = Engine::GAPI->GetCameraPositionXM();
	for ( VobLightInfo* li : g_FrameLights ) {
		if ( !li || !li->Vob ) continue;
		zCVobLight* vob = li->Vob;
		if ( !vob->IsEnabled() ) continue;
		const bool isStatic = vob->IsStatic();
		if ( isStatic && dropStaticLights ) continue;

		const XMFLOAT3 pw = vob->GetPositionWorld();
		const float range = vob->GetLightRange();
		const float distSq = XMVectorGetX( XMVector3LengthSq( XMVectorSubtract( XMLoadFloat3( &pw ), camPos ) ) );

		// The CUBE's origin and range are not the light's - DoAnimation re-animates the range every frame, and
		// a clustered light samples a cube centred on its cluster.
		const auto candIt = s_candByVob.find( vob );
		const PointLightSlotSelector::Candidate* sc = candIt == s_candByVob.end() ? nullptr : candIt->second;
		const uint32_t rtMask = !rtPoints ? 0u
			: ( rtStaticOnly || ( sc && sc->restrictToWorld ) ) ? rtStaticMask : D3D12RayTracing::kMaskAll;
		s_cands.push_back( { vob, pw, range, distSq, isStatic, isStatic && !li->IsPFXVobLight, li->IsIndoorVob, rtMask,
			sc ? sc->shadowOrigin : pw, sc ? sc->shadowRange : range,
			( pointShadowsOn && sc ) ? sc->key : 0ull, farFieldActive && li->FarFieldBaked } );
	}
	// Total order, not just "by distance": the overflow cull keeps the first m_LightBufferCapacity candidates in
	// BUFFER order, so the buffer order has to be a pure function of the visible light SET. std::sort is
	// unstable, so equal distances (co-located atmospheric lights are common) would otherwise permute between
	// frames and make the cap flicker. The vob pointer breaks ties and is fixed for a light's lifetime.
	// Position before the vob pointer keeps stacked lights adjacent: ray-traced shadows give such a run one slot.
	std::sort( s_cands.begin(), s_cands.end(),
		[]( const FrameLightCand& a, const FrameLightCand& b ) {
			if ( a.distSq != b.distSq ) return a.distSq < b.distSq;
			if ( a.pos.x != b.pos.x ) return a.pos.x < b.pos.x;
			if ( a.pos.y != b.pos.y ) return a.pos.y < b.pos.y;
			if ( a.pos.z != b.pos.z ) return a.pos.z < b.pos.z;
			if ( a.rtMask != b.rtMask ) return a.rtMask < b.rtMask;
			return a.vob < b.vob;
		} );

	for ( const FrameLightCand& cand : s_cands ) {
		zCVobLight* vob = cand.vob;
		if ( count >= m_LightBufferCapacity ) {
			if ( !m_LightOverflowLogged ) {
				Logging::Wrn( "D3D12: point-light buffer overflow ({} lights/frame). Excess (farthest) lights dropped this frame.",
					m_LightBufferCapacity );
				m_LightOverflowLogged = true;
			}
			break;
		}
		// Advance ZENGIN's own light animation before reading the colour, exactly where D3D11 does it
		// (D3D11TiledDeferredShading.cpp:433). zCVobLight::lightColor is only meaningful AFTER this call for any
		// preset with colorAniFPS > 0: DoAnimation() samples colorAniList at colorAniActFrame and SetColor()s the
		// result, so the stored lightColor of an animated light is nothing but the level/preset author's leftover
		// base value — which is why every spell light (oCVisualFX builds its light via SetByPreset, and the spell
		// presets are all colour-animated) rendered at one fixed wrong colour instead of its animated one.
		// Must stay exactly once per frame per light: DoAnimation advances colorAniActFrame by the frame time.
		vob->DoAnimation();

		// sRGB-decoded hue at the raw colour's luminance (GothicLightColorToLinear): c/255 used as linear was too white
		const XMFLOAT3 lc = GothicLightColorToLinear( vob->GetLightColor(), lightFactor );   // 0xAARRGGBB
		const XMFLOAT3& pw = cand.pos;

		GPULight& L = dst[count];
		XMStoreFloat3( &L.PositionView, XMVector3TransformCoord( XMLoadFloat3( &pw ), view ) );
		L.Range = cand.range;
		L.Color = XMFLOAT4( lc.x, lc.y, lc.z,
			lightSettings.PointLightSpecularScale( cand.isStatic ) );
		L.PositionWorld = pw;
		L.ShadowCubeIndex = 0;   // 0 = unshadowed; SelectShadowedLights fills in the real HI-LO pair below
		L.ShadowOrigin = cand.shadowOrigin;
		L.ShadowRange = cand.shadowRange;
		L.WetCoatScale = lightSettings.PointLightWetReflectionScale( cand.isStatic );
		L.RtShadowMask = static_cast<int>( cand.rtMask );
		L.RtFallbackRange = 1.0f;   // the clamp below shrinks it for static and indoor lights
		L.FarFieldFade = cand.farField ? 1 : 0;
		L.BakedLight = cand.baked ? 1 : 0;
		L._ffPad1 = L._ffPad2 = 0;
		// A carried light (torch in hand) must not be shadowed by its carrier; carriers get their own instance mask
		if ( cand.rtMask && vob->GetVobParent() ) {
			static std::vector<const zCVob*> s_exclude;
			if ( D3D12PointShadows::BuildExcludeList( vob, s_exclude ) ) {
				L.RtShadowMask &= ~static_cast<int>( D3D12RayTracing::kMaskCarrier );
				std::vector<const zCVob*>& carriers = m_RayTracing->CarrierVobs();
				for ( const zCVob* v : s_exclude )
					if ( std::find( carriers.begin(), carriers.end(), v ) == carriers.end() ) carriers.push_back( v );
			}
		}
		// Stacked lights share one ray-traced shadow slot, keyed by the run's first light
		const GPULight* prev = count > 0 ? &dst[count - 1] : nullptr;
		L.RtGroup = ( prev && L.RtShadowMask != 0 && prev->RtShadowMask == L.RtShadowMask && prev->PositionWorld.x == pw.x
			&& prev->PositionWorld.y == pw.y && prev->PositionWorld.z == pw.z ) ? prev->RtGroup : static_cast<int>( count );
		// key 0 = "never give this light a cube" — what point-shadows-off means for every light.
		s_lightKeys.push_back( cand.key );
		++count;
	}
	m_FrameLightCount = count;
	// Lights the per-frame buffer could not hold at all (the farthest, s_cands being distance-sorted). Not
	// the same failure as being starved of a cube, but it looks identical in game.
	Engine::GAPI->GetRendererState().RendererInfo.PointLightsDropped =
		static_cast<unsigned int>( s_cands.size() - count );

	// Point-light shadow selection: hand the filled buffer to the point-shadow module, which picks this
	// frame's shadowed lights (stable per-light cube slots, static-cache + round-robin scheduling) and writes
	// each winner's ShadowCubeIndex back into the GPU light struct. See D3D12PointShadows.h.
	m_PointShadows.SelectShadowedLights( dst, count, s_lightKeys, rtPoints );

	// ---- Range clamp for lights that ended up WITHOUT a cube ----------------------------------------------
	// Runs after selection because only now is "did this light get a cube" known. Shrinking Range shrinks the
	// light's whole sphere, so the tiled cull stops assigning it to distant tiles too — the bleed and its
	// culling cost go away together. Outdoor dynamic lights are never clamped: they are few, get the full-res
	// tier, and open air has no walls to bleed through. INDOOR lights DO get clamped even when isStatic() is
	// false: zCVobLight's "static" bit is Gothic's own IsStatic() (color-animated fine, never repositioned),
	// so a candle or brazier with a colour animation reads as non-static and would otherwise bleed through
	// walls completely unshadowed for as long as it never wins a cube - same failure mode as an atmospheric
	// fill light, just reached through a different flag.
	// s_cands is parallel to dst[] for i < count (the fill loop walks it in order and only ever breaks).
	constexpr float kUnshadowedStaticScale = 0.35f;        // still lights its own alcove; can't reach the next room
	constexpr float kIndoorSeenFromOutsideScale = 0.15f;   // the worst bleed case — clamp it much harder

	// The clamp is applied through a per-light eased scale rather than switched on and off: gaining or losing
	// a cube changes a light's radius by 3-7x, and snapping that reads as the light switching off. A light
	// seen for the first time starts at its target, so world load does not fade every light in.
	constexpr float kClampEaseSeconds = 0.3f;
	struct ClampState { float scale; UINT32 lastFrame; };
	static gtl::flat_hash_map<uint64_t, ClampState> s_clampScale;
	static UINT32 s_clampFrame = 0;
	++s_clampFrame;
	const float dt = std::clamp( Engine::GAPI->GetFrameTimeSec(), 0.0f, 0.1f );
	const float ease = 1.0f - std::exp( -dt / kClampEaseSeconds );   // framerate-independent exponential approach

	// UnshadowedPointlightsBleed: no clamp at all, so a light shines at full range before its cube bakes
	const UINT clampCount = lightSettings.UnshadowedPointlightsBleed ? 0u : count;
	for ( UINT i = 0; i < clampCount; ++i ) {
		if ( !s_cands[i].isStatic && !s_cands[i].isIndoor ) continue;
		// An INDOOR light with no cube, seen from outdoors, looks worst: it washes over the outside of the
		// building it is sealed inside, and nothing can occlude it. Cut it to almost nothing.
		const bool leakingOutdoors = s_cands[i].isIndoor && !cameraIndoors;
		// A ray-traced light is shadowed wherever it has a slot; the shader applies this where it has none
		dst[i].RtFallbackRange = leakingOutdoors ? kIndoorSeenFromOutsideScale : kUnshadowedStaticScale;
		const float target = ( dst[i].ShadowCubeIndex != 0 || dst[i].RtShadowMask != 0 ) ? 1.0f
			: ( leakingOutdoors ? kIndoorSeenFromOutsideScale : kUnshadowedStaticScale );
		// key 0 is "this light can never be shadowed": no identity to ease under, and nothing to ease to.
		const uint64_t key = s_lightKeys[i];
		if ( !key ) {
			dst[i].Range *= target;
			dst[i].ShadowRange = dst[i].Range;
			continue;
		}
		const auto [it, fresh] = s_clampScale.try_emplace( key, ClampState{ target, s_clampFrame } );
		if ( !fresh && it->second.lastFrame != s_clampFrame ) {   // once per frame, however many share the key
			it->second.scale += ( target - it->second.scale ) * ease;
			it->second.lastFrame = s_clampFrame;
		}
		if ( it->second.scale >= 0.999f ) continue;    // fully unclamped
		dst[i].Range *= it->second.scale;
		// ShadowRange follows Range only while the light is UNSHADOWED: it is the cube's far-plane basis, so
		// shrinking it under a light that has a cube compares against a projection it was never rendered with.
		if ( dst[i].ShadowCubeIndex < 0 ) dst[i].ShadowRange = dst[i].Range;
	}
	// Without this the map keeps every light the session has ever seen. Swept rarely; walks the whole map.
	if ( ( s_clampFrame % 1024 ) == 0 )
		gtl::erase_if( s_clampScale, [&]( const auto& e ) { return s_clampFrame - e.second.lastFrame > 600; } );

	// Glowing spell effects (last frame's particles): after the shadow selection and the clamp, which both walk
	// s_cands in step with dst. Ray-traced shadows where available; never a cube.
	const UINT effectCount = lightSettings.GiLook.EffectLights ? static_cast<UINT>( m_EffectLights.size() ) : 0u;
	for ( UINT ei = 0; ei < effectCount && count < m_LightBufferCapacity; ++ei ) {
		const EffectLightInfo& e = m_EffectLights[ei];
		GPULight& L = dst[count];
		L = {};
		XMStoreFloat3( &L.PositionView, XMVector3TransformCoord( XMLoadFloat3( &e.Position ), view ) );
		L.Range = e.Radius;
		L.Color = XMFLOAT4( e.Color.x, e.Color.y, e.Color.z, lightSettings.PointLightSpecularScale( false ) );
		L.PositionWorld = e.Position;
		L.ShadowOrigin = e.Position;
		L.ShadowRange = e.Radius;
		L.WetCoatScale = lightSettings.PointLightWetReflectionScale( false );
		L.RtShadowMask = rtPoints ? static_cast<int>( rtStaticMask ) : 0;
		L.RtFallbackRange = 1.0f;
		L.RtGroup = static_cast<int>( count );
		++count;
	}
	m_FrameLightCount = count;

	if ( count ) memcpy( m_LightBufferPtr[frame], dst, static_cast<size_t>( count ) * sizeof( GPULight ) );
}


void D3D12GraphicsEngine::BindFrameLights( UINT srvParam, UINT countParam, UINT gridParam ) {
	// EVERY draw whose PSO reads the light loop MUST call this after setting its root signature — root args are
	// cleared by SetGraphicsRootSignature, and an undefined loop bound runs billions of iterations into a GPU
	// timeout. Param indices differ per root sig: World (3,4,5), Skeletal (4,5,6), Grass (5,6,7).
	m_CmdList->SetGraphicsRootShaderResourceView( srvParam, m_LightBuffer[m_FrameIndex]->GetGPUVirtualAddress() );
	// LightCB is a root CBV into the per-frame LightCB ring (identical contents share one slot).
	LightCBData cb = {};
	cb.LightCount = m_FrameLightCount;
	cb.NumTilesX = m_NumTilesX;
	// LimitLightIntensity mirrors D3D11's ForwardPlusLighting.hlsl MAX-blend mode (brightest single light
	// instead of the sum of every overlapping one).
	cb.LimitLightIntensity = Engine::GAPI->GetRendererState().RendererSettings.LimitLightIntesity ? 1u : 0u;
	// PointShadowDynIndex: bindless heap slot of the overlay cube array; only read by lights whose
	// ShadowCubeIndex has a non-zero HI half, so the 0 fallback is never dereferenced.
	const UINT dynCubeSrv = m_PointShadows.GetDynSrvSlot();
	cb.PointShadowDynIndex = dynCubeSrv == UINT_MAX ? 0u : dynCubeSrv;
	cb.RtShadowMaskIndex = m_RtShadowMaskSlot == UINT_MAX ? 0u : m_RtShadowMaskSlot + 1u;
	// ProjA/ProjB/NearZ/FarZ feed PBRLighting.hlsl's ComputeZSlice; must match DispatchLightCulling's CullCB exactly.
	const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
	cb.ProjA = projM._33;
	cb.ProjB = projM._34;
	cb.NearZ = Engine::GAPI->GetNearPlane();
	cb.FarZ = GetClusterFarZ();
	cb.LightGridStride = LightGridStride();
	m_CmdList->SetGraphicsRootConstantBufferView( countParam, AllocLightCb( cb ) );
	m_CmdList->SetGraphicsRootShaderResourceView( gridParam, m_LightGridBuffer->GetGPUVirtualAddress() );
}


bool D3D12GraphicsEngine::CreateLightConstantBuffer() {
	D3D12_RESOURCE_DESC bd = {};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = static_cast<UINT64>( kLightCbSlots ) * kLightCbStride;
	bd.Height = 1;
	bd.DepthOrArraySize = 1;
	bd.MipLevels = 1;
	bd.Format = DXGI_FORMAT_UNKNOWN;
	bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	for ( UINT i = 0; i < kBackBufferCount; ++i ) {
		if ( FAILED( CreateGpuReadRing( bd, m_LightCB[i], GpuRing::Constants ) ) )
			return false;
		m_LightCB[i]->SetName( L"LightCBRing" );
		D3D12_RANGE noRead = { 0, 0 };
		void* mapped = nullptr;
		if ( FAILED( m_LightCB[i]->Map( 0, &noRead, &mapped ) ) ) return false;
		m_LightCBMapped[i] = static_cast<uint8_t*>( mapped );
		memset( mapped, 0, static_cast<size_t>( bd.Width ) );
	}
	return true;
}


D3D12_GPU_VIRTUAL_ADDRESS D3D12GraphicsEngine::AllocLightCb( const LightCBData& cb ) {
	const UINT frame = m_FrameIndex;
	const D3D12_GPU_VIRTUAL_ADDRESS base = m_LightCB[frame]->GetGPUVirtualAddress();
	uint8_t* mapped = m_LightCBMapped[frame];
	UINT& used = m_LightCbUsed[frame];
	// Near-constant within a frame: reuse the last slot when unchanged, compared against a CPU copy.
	if ( used > 0 && memcmp( &m_LightCbLast[frame], &cb, sizeof( cb ) ) == 0 )
		return base + static_cast<D3D12_GPU_VIRTUAL_ADDRESS>( used - 1 ) * kLightCbStride;
	m_LightCbLast[frame] = cb;
	if ( used >= kLightCbSlots ) {
		static bool s_logged = false;
		if ( !s_logged ) { s_logged = true; Logging::Wrn( "D3D12: LightCB ring full ({} distinct values in a frame); reusing the last slot.", kLightCbSlots ); }
		used = kLightCbSlots - 1;
	}
	memcpy( mapped + used * kLightCbStride, &cb, sizeof( cb ) );
	return base + static_cast<D3D12_GPU_VIRTUAL_ADDRESS>( used++ ) * kLightCbStride;
}



bool D3D12GraphicsEngine::RtSunWanted() const {
	const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
	if ( !rs.EnableShadows || rs.RayTracedSunShadows == GothicRendererSettings::RT_SHADOWS_OFF ) return false;
	// Sun down: the moon (or nothing) is the directional light
	return rs.RayTracedMoonShadows || Engine::GAPI->GetSky()->GetAtmosphereCB().AC_LightPos.y > 0.0f;
}


float D3D12GraphicsEngine::RtSceneVobRadius() const {
	const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
	float radius = 0.0f;
	if ( RtSunWanted() )
		radius = std::max( radius, rs.RayTracedSunShadowDistance + 4000.0f );   // occluders up the sun ray
	if ( m_RtPointShadowsActive ) radius = std::max( radius, 15000.0f );
	if ( rs.WaterRayTracing != GothicRendererSettings::WATER_RT_OFF && !FrameWaterSurfacesEmpty() )
		radius = std::max( radius, D3D12RayTracing::WaterVobRadius( rs.WaterRayTracing ) );
	if ( MetalRtWanted() ) radius = std::max( radius, 8000.0f );   // MetalReflection.hlsl METAL_RT_DISTANCE
	return std::max( radius, DdgiSceneRadius() );
}


float D3D12GraphicsEngine::RtSunOnlyRadius() const {
	const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
	// Asked again: the cascades are placed before this frame's trace decides
	if ( !m_RtSunTraced || !RtSunWanted() ) return 0.0f;
	float radius = rs.RayTracedSunShadowDistance - D3D12RayTracing::SunFadeBand( rs.RayTracedSunShadowDistance );
	// Grass past Vegetation.hlsl's mask cut-off (7000) shades from the CSM
	if ( !Engine::GAPI->GetVegetationBoxes().empty() && rs.OutdoorSmallVobDrawRadius > 7000.0f )
		radius = std::min( radius, 7000.0f );
	return std::max( radius, 0.0f );
}


void D3D12GraphicsEngine::UploadRtSunConstants() {
	uint8_t* mapped = m_ShadowCBMapped[m_FrameIndex];
	if ( !mapped ) return;
	RtSunCBData cb = {};
	if ( m_RtSunTraced || m_MetalRtTraced ) {
		const UINT base = m_RayTracing->PixelScene();
		if ( base != UINT_MAX ) {
			cb.SceneIndex = base + 1;
			// Distance 0 keeps the blended surfaces on the CSM while only metal reflections trace
			cb.Distance = m_RtSunTraced ? Engine::GAPI->GetRendererState().RendererSettings.RayTracedSunShadowDistance : 0.0f;
			cb.FadeBand = D3D12RayTracing::SunFadeBand( cb.Distance );
		}
	}
	memcpy( mapped + kRtSunCbOffset, &cb, sizeof( cb ) );
}


bool D3D12GraphicsEngine::MetalRtWanted() const {
	const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
	return m_RayTracing && rs.EnvMapping && rs.MetalReflections == GothicRendererSettings::METAL_REFLECTIONS_RAY_TRACED
		&& m_RayTracing->CanTrace() && MaterialFx::HasEnvObjects();
}


void D3D12GraphicsEngine::PrepareMetalReflections() {
	m_MetalRtTraced = false;
	uint8_t* mapped = m_ShadowCBMapped[m_FrameIndex];
	if ( !mapped || !m_FrameOpen ) return;
	const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
	const bool active = rs.EnvMapping && rs.MetalReflections >= GothicRendererSettings::METAL_REFLECTIONS_SCREEN_SPACE;
	const float strength = active ? rs.EnvMappingStrength : 0.0f;
	uint32_t lights = 0;
	if ( MetalRtWanted() && m_RayTracing->EnsureScene( RtSceneVobRadius(), m_RtPointShadowsActive ) ) {
		m_MetalRtTraced = true;
		const UINT slot = m_RtLightSrv[m_FrameIndex];
		if ( slot < ( 1u << 20 ) && m_RtLightCount > 0 ) lights = slot | ( m_RtLightCount << 20 );
	}
	UploadRtSunConstants();
	memcpy( mapped + kSnowCbOffset + offsetof( SnowCBData, MetalStrength ), &strength, sizeof( strength ) );
	memcpy( mapped + kSnowCbOffset + offsetof( SnowCBData, MetalRtLights ), &lights, sizeof( lights ) );
	XMFLOAT4X4 invView;
	Engine::GAPI->GetInverseViewMatrixXM( &invView );
	const XMFLOAT4 axes[2] = { { invView.m[0][0], invView.m[1][0], invView.m[2][0], m_ShadowMap.GetFarCascadeFade() }, { invView.m[0][1], invView.m[1][1], invView.m[2][1], 0.0f } };
	memcpy( mapped + kViewAxesCbOffset, axes, sizeof( axes ) );
}


void D3D12GraphicsEngine::TraceRtShadows() {
	m_RtShadowMaskSlot = m_RtShadowMaskFrameSlot = UINT_MAX;
	m_RtSunTraced = false;
	Engine::GAPI->GetRendererState().RendererInfo.RtPointShadowStatsValid = false;
	if ( !m_RayTracing || !m_FrameOpen || !m_Pipelines.RtShadows.PSO || !m_DepthBuffer || m_DepthSrvSlot == UINT_MAX
		|| !m_LightBuffer[m_FrameIndex] || !m_LightGridBuffer ) return;
	const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
	const bool sun = RtSunWanted();
	if ( !sun && !m_RtPointShadowsActive ) return;
	if ( !m_RayTracing->EnsureScene( RtSceneVobRadius(), m_RtPointShadowsActive ) ) return;

	Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );
	D3D12RayTracing::ShadowInputs in = {};
	in.DepthSlot = m_DepthSrvSlot;
	in.View = Engine::GAPI->GetRendererState().TransformState.TransformView;
	in.Projection = Engine::GAPI->GetProjectionMatrix();
	in.CameraPosition = Engine::GAPI->GetCameraPosition();
	in.SunRays = sun ? GothicRendererSettings::RayTracedShadowRays( rs.RayTracedSunShadows ) : 0;
	in.SunDistance = rs.RayTracedSunShadowDistance;
	in.PointRays = m_RtPointShadowsActive ? GothicRendererSettings::RayTracedShadowRays( rs.RayTracedPointShadows ) : 0;
	in.SunFiltered = rs.RayTracedSunShadows == GothicRendererSettings::RT_SHADOWS_SMOOTH;
	in.PointFiltered = rs.RayTracedPointShadows == GothicRendererSettings::RT_SHADOWS_SMOOTH;
	in.ContactShadows = rs.RayTracedContactShadows;
	// A temporal resolve averages the jitter away; without one the pattern holds still
	in.NoiseFrame = rs.GetIsTAAEnabled() ? static_cast<UINT>( Engine::GAPI->GetFrameNumber() & 0xFFFF ) : 0u;
	in.NearZ = Engine::GAPI->GetNearPlane();
	in.FarZ = GetClusterFarZ();
	in.NumTilesX = m_NumTilesX;
	in.LightGridStride = LightGridStride();
	in.Lights = m_LightBuffer[m_FrameIndex]->GetGPUVirtualAddress();
	in.LightGrid = m_LightGridBuffer->GetGPUVirtualAddress();

	TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
	UINT maskSlot = UINT_MAX;
	if ( m_RayTracing->TraceShadows( in, maskSlot ) ) {
		m_RtShadowMaskSlot = m_RtShadowMaskFrameSlot = maskSlot;
		m_RtSunTraced = sun;
	}

	auto& info = Engine::GAPI->GetRendererState().RendererInfo;
	const D3D12RayTracing::ShadowStats& stats = m_RayTracing->LastShadowStats();
	info.RtPointShadowStatsValid = m_RtPointShadowsActive && stats.Valid;
	info.RtPointShadowSlotCap = D3D12RayTracing::kMaxPointShadowSlots;
	info.RtPointShadowMostSlots = stats.MostSlots;
	info.RtPointShadowOverflowPixels = stats.OverflowPixels;
	info.RtPointShadowPixels = stats.ShadowedPixels;
}


bool D3D12GraphicsEngine::CreateParticleInstanceBuffers() {
	return CreateUploadRing( UploadRing::Particles );
}



/** Fills FrameParticles (instances bucketed by texture) + FrameParticleInfo (blend mode per texture) and notes which of
    them read the transparency backdrop, so it runs before that is captured. Records no draws. */
void D3D12GraphicsEngine::CollectParticleEffects() {
	auto& particles = Engine::GAPI->GetFrameParticles();
	auto& info = Engine::GAPI->GetFrameParticleInfo();

	// Clear the per-frame buckets BEFORE collecting. On D3D11 this happens in DrawWorldMeshNaive
	// (GothicAPI.cpp:1334) — but the D3D12 world pass never routes through it, so we must clear here or
	// the buckets accumulate every frame (particles smear, then the instance ring overflows and nothing
	// draws). DrawParticlesSimple appends into these, mirroring D3D11's clear-then-fill contract.
	particles.clear();
	info.clear();
	m_ParticleAddCount = 0;   // ADD mesh emitters (DrawFrameParticleMeshes) and ADD buckets below
	m_ParticleAddNames.clear();
	m_ParticleAddRect = {};
	m_ParticleMeshesPending = false;
	if ( !m_FrameOpen || !m_Pipelines.Particle.RootSig || !m_DepthBuffer ) return;

	Engine::GAPI->GetFrameEffectLights().clear();
	Engine::GAPI->DrawParticlesSimple();
	m_EffectLights = Engine::GAPI->GetFrameEffectLights();
	// Backdrop readers: ADD emitters with a particle that reaches FinishTransparentColor's gamma-space
	// add inside the view. GetVisibleParticleEffectsList passes an emitter on its vob box, which can lag behind or overshoot
	// where its particles are (torches and fires drawn far off screen still counted); this tests the particles themselves.
	CountParticleAddReaders( particles, info );
}

XRESULT D3D12GraphicsEngine::DrawParticleEffects() {
	if ( !m_FrameOpen || !m_Pipelines.Particle.RootSig || !m_DepthBuffer )
		return XR_SUCCESS;

	if ( m_ParticleMeshesPending ) DrawParticleMeshes( Engine::GAPI->GetParticleEffectProgMeshes() );
	m_ParticleMeshesPending = false;

	auto& particles = Engine::GAPI->GetFrameParticles();
	auto& info = Engine::GAPI->GetFrameParticleInfo();
	if ( particles.empty() ) return XR_SUCCESS;

	// ViewProj — identical derivation to DrawWorldMesh (particle positions are world-space).
	XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
	Engine::GAPI->SetViewTransformXM( view );
	Engine::GAPI->ResetWorldTransform();
	const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
	const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
	XMFLOAT4X4 viewProj;
	XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

	XMFLOAT3 camPos;
	XMStoreFloat3( &camPos, Engine::GAPI->GetCameraPositionXM() );
	const float camConsts[4] = { camPos.x, camPos.y, camPos.z, GetStaticLightFarField().UsesEngineLight() ? 1.0f : 0.0f };

	m_CmdList->SetGraphicsRootSignature( m_Pipelines.Particle.RootSig.Get() );
	m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
	m_CmdList->SetGraphicsRoot32BitConstants( 1, 4, camConsts, 0 );

	// Vertex-pulled: the whole frame ring is the t1 root SRV; each batch passes its first element in b3.
	const UINT pullParam = m_Pipelines.Particle.PullRootParam;
	m_CmdList->SetGraphicsRootShaderResourceView( pullParam, m_ParticleInstanceBuffer[m_FrameIndex]->GetGPUVirtualAddress() );

	D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
	D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
	m_CmdList->RSSetViewports( 1, &vp );
	m_CmdList->RSSetScissorRects( 1, &sc );
	m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP );

	const D3D12_GPU_DESCRIPTOR_HANDLE whiteSrv = GetSrvGpuHandle( m_BlackTexture->GetSrvSlot() );
	const UINT frame = m_FrameIndex;
	uint32_t lastFogMode = UINT32_MAX;
	Rhi::PipelineState* lastPso = nullptr;
	unsigned int drawnTris = 0;

	for ( auto& [tex, instances] : particles ) {
		if ( instances.empty() ) continue;

		// Blend mode for this texture bucket (falls back to alpha blend if somehow unlisted).
		auto infoIt = info.find( tex );
		Rhi::PipelineState* pso = infoIt != info.end()
			? m_Pipelines.GetOrCreateParticlePipeline( infoIt->second.BlendState )
			: nullptr;
		if ( !pso ) {
			GothicBlendStateInfo alpha; alpha.SetAlphaBlending();
			pso = m_Pipelines.GetOrCreateParticlePipeline( alpha );
		}
		if ( !pso ) continue;
		if ( pso != lastPso ) { m_CmdList->SetPipelineState( pso ); lastPso = pso; }

		// b2: self-fog + gamma-space add by the bucket's alpha func (include/TransparencyFog.hlsl).
		const uint32_t fogMode = infoIt != info.end()
			? TransparencyFogModeForAlphaFunc( infoIt->second.BlendMode ) : kTransparencyFogBlend;
		if ( fogMode != lastFogMode ) {
			const uint32_t psConsts[2] = { m_TransparencyFrameIndex, fogMode };
			m_CmdList->SetGraphicsRoot32BitConstants( 3, 2, psConsts, 0 );
			lastFogMode = fogMode;
		}

		const UINT numInstances = static_cast<UINT>(instances.size());
		const UINT instBytes = numInstances * static_cast<UINT>(sizeof( ParticleInstanceInfo ));
		if ( m_ParticleInstanceBufferOffset + instBytes > m_ParticleInstanceBufferCapacity ) {
			if ( !m_ParticleInstanceOverflowLogged ) {
				Logging::Wrn( "D3D12: particle instance ring overflow ({} bytes/frame). Some particles dropped this frame.",
					m_ParticleInstanceBufferCapacity );
				m_ParticleInstanceOverflowLogged = true;
			}
			break;
		}

		const UINT instOffset = m_ParticleInstanceBufferOffset;
		memcpy( m_ParticleInstanceBufferPtr[frame] + instOffset, instances.data(), instBytes );
		m_ParticleInstanceBufferOffset += instBytes;
		const UINT firstInstance = instOffset / static_cast<UINT>( sizeof( ParticleInstanceInfo ) );   // the ring advances in whole instances
		m_CmdList->SetGraphicsRoot32BitConstants( pullParam + 1, 1, &firstInstance, 0 );

		D3D12_GPU_DESCRIPTOR_HANDLE srv = whiteSrv;
		if ( tex && tex->CacheIn( 0.6f ) == zRES_CACHED_IN ) {
			if ( MyDirectDrawSurface7* surface = tex->GetSurface() ) {
				if ( GfxTexture* gfx = surface->GetEngineTexture() ) {
					D3D12Texture* d12 = D3D12Texture::From( gfx );
					if ( d12->HasSRV() ) srv = d12->GetSrvGpuHandle();
				}
			}
		}
		m_CmdList->SetGraphicsRootDescriptorTable( 2, srv );

		// 4-vertex triangle-strip quad, one draw per particle instance.
		m_CmdList->DrawInstanced( 4, numInstances, 0, 0 );
		drawnTris += 2 * numInstances;
	}

	Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += drawnTris;
	return XR_SUCCESS;
}




bool D3D12GraphicsEngine::CreateDecalInstanceBuffers() {
	return CreateUploadRing( UploadRing::Decals );
}


bool D3D12GraphicsEngine::CreateDecalQuadVB() {
	Rhi::Device* device = m_Rhi.Get();

	// Shared unit quad (two triangles, corners +/-0.5, UV 0..1) — same 6 verts as D3D11's decal quad, so
	// the per-decal scale matrix's Y-flip (-DecalSize.y*2) lands the sprite the same way. GPU resource, so
	// it stays in the engine; the decal PSOs (in m_Pipelines.Decal) bind kDecalInputLayout to consume it.
	const DecalQuadVertex quad[6] = {
		{ -0.5f, -0.5f, 0.0f, 0.0f, 0.0f },
		{  0.5f, -0.5f, 0.0f, 1.0f, 0.0f },
		{ -0.5f,  0.5f, 0.0f, 0.0f, 1.0f },
		{  0.5f, -0.5f, 0.0f, 1.0f, 0.0f },
		{  0.5f,  0.5f, 0.0f, 1.0f, 1.0f },
		{ -0.5f,  0.5f, 0.0f, 0.0f, 1.0f },
	};
	D3D12MA::ALLOCATION_DESC uploadAlloc = {};
	uploadAlloc.HeapType = DefaultUploadHeapType;

	D3D12_RESOURCE_DESC bufDesc = {};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = sizeof( quad );
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if ( FAILED( m_Rhi->CreateResource( uploadAlloc.HeapType, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, m_DecalQuadVB.ReleaseAndGetAddressOf() ) ) )
		return false;
	m_DecalQuadVB->SetName( L"DecalQuadVB" );
	void* mapped = nullptr;
	D3D12_RANGE noRead = { 0, 0 };
	if ( FAILED( m_DecalQuadVB->Map( 0, &noRead, &mapped ) ) ) return false;
	memcpy( mapped, quad, sizeof( quad ) );
	m_DecalQuadVB->Unmap( 0, nullptr );
	return true;
}



void D3D12GraphicsEngine::DrawDecalList( const std::vector<zCVob*>& decals, bool lighting ) {
	if ( !m_FrameOpen || !m_Pipelines.Decal.RootSig || !m_Pipelines.Decal.LitPSO || !m_DepthBuffer ) return;
	if ( decals.empty() ) return;

	GothicRendererState& rs = Engine::GAPI->GetRendererState();
	XMFLOAT3 camPos;
	XMStoreFloat3( &camPos, Engine::GAPI->GetCameraPositionXM() );

	// Build the per-decal instance data on the CPU (filter + camera alignment) — a direct port of D3D11's
	// DrawDecalList, minus the baked-in view matrix (the VS applies the standard ViewProj). The received
	// list is already sorted back-to-front; we keep that order (painter's algorithm) and DON'T batch.
	struct DecalMeta { zCTexture* texture; int alphaFunc; };   // both taken from the ANIMATED texture, see below
	static std::vector<DecalInstanceInfo> gpu;
	static std::vector<DecalMeta> meta;
	gpu.clear(); meta.clear();
	gpu.reserve( decals.size() ); meta.reserve( decals.size() );

	for ( zCVob* vob : decals ) {
		zCDecal* d = static_cast<zCDecal*>(vob->GetVisual());
		if ( !d ) continue;
		zCMaterial* material = d->GetDecalSettings()->DecalMaterial;
		if ( !material ) continue;
		zCTexture* texture = material->GetTextureSingle();
		if ( !texture ) continue;

		int alphaFunc = material->GetAlphaFunc();
		if ( alphaFunc == zMAT_ALPHA_FUNC_MAT_DEFAULT ) {
			alphaFunc = zMAT_ALPHA_FUNC_BLEND;
			if ( !TextureHeaders::HasAlpha( texture ) ) alphaFunc = zMAT_ALPHA_FUNC_NONE;
		}

		if ( lighting ) {
			// Opaque pass: only decals with no alpha or alpha test (blood, arrows).
			if ( !(alphaFunc == zMAT_ALPHA_FUNC_NONE || alphaFunc == zMAT_ALPHA_FUNC_TEST) ) continue;
		} else {
			// Transparent pass: only the supported blend modes; skip fully-transparent decals.
			switch ( alphaFunc ) {
			case zMAT_ALPHA_FUNC_BLEND:
			case zMAT_ALPHA_FUNC_BLEND_TEST:
			case zMAT_ALPHA_FUNC_ADD:
			case zMAT_ALPHA_FUNC_MUL:
			case zMAT_ALPHA_FUNC_MUL2:
				break;
			default:
				continue;
			}
			if ( (material->GetColor() >> 24) == 0 ) continue;
		}

		// Camera-alignment / world matrix — verbatim from D3D11 DrawDecalList (view is NOT applied here).
		int alignment = vob->GetAlignment();
		XMMATRIX world = vob->GetWorldMatrixXM();
		XMMATRIX offset =
			XMMatrixTranslation( d->GetDecalSettings()->DecalOffset.x, -d->GetDecalSettings()->DecalOffset.y, 0 );
		XMMATRIX scale =
			XMMatrixTranspose( XMMatrixScaling( d->GetDecalSettings()->DecalSize.x * 2,
				-d->GetDecalSettings()->DecalSize.y * 2, 1 ) );

		if ( alignment == zVISUAL_CAM_ALIGN_YAW ) {
			XMFLOAT3 decalPos = vob->GetPositionWorld();
			XMVECTOR at = XMVectorSet( decalPos.x - camPos.x, 0.0f, decalPos.z - camPos.z, 0.0f );
			XMFLOAT4 atLengthSq = {};
			XMStoreFloat4( &atLengthSq, XMVector3LengthSq( at ) );

			if ( atLengthSq.x > 1e-6f ) {
				XMMATRIX worldObj = XMMatrixTranspose( world );
				XMVECTOR translation = worldObj.r[3];

				at = XMVector3Normalize( at );
				XMVECTOR up = XMVectorSet( 0.0f, 1.0f, 0.0f, 0.0f );
				XMVECTOR right = XMVector3Normalize( XMVector3Cross( up, at ) );
				up = XMVector3Normalize( XMVector3Cross( at, right ) );

				XMFLOAT3 right3 = {}, up3 = {}, at3 = {}, translation3 = {};
				XMStoreFloat3( &right3, right );
				XMStoreFloat3( &up3, up );
				XMStoreFloat3( &at3, at );
				XMStoreFloat3( &translation3, translation );

				worldObj.r[0] = XMVectorSet( right3.x, right3.y, right3.z, 0.0f );
				worldObj.r[1] = XMVectorSet( up3.x, up3.y, up3.z, 0.0f );
				worldObj.r[2] = XMVectorSet( at3.x, at3.y, at3.z, 0.0f );
				worldObj.r[3] = XMVectorSet( translation3.x, translation3.y, translation3.z, 1.0f );

				world = XMMatrixTranspose( worldObj );
			}
		} else if ( alignment == zVISUAL_CAM_ALIGN_FULL ) {
			XMFLOAT3 decalPos = vob->GetPositionWorld();
			XMVECTOR at = XMVectorSet( decalPos.x - camPos.x, decalPos.y - camPos.y, decalPos.z - camPos.z, 0.0f );
			XMFLOAT4 atLengthSq = {};
			XMStoreFloat4( &atLengthSq, XMVector3LengthSq( at ) );

			if ( atLengthSq.x > 1e-6f ) {
				at = XMVector3Normalize( at );
				XMVECTOR upRef = XMVectorSet( 0.0f, 1.0f, 0.0f, 0.0f );
				XMFLOAT4 upDot = {};
				XMStoreFloat4( &upDot, XMVector3Dot( at, upRef ) );
				if ( fabsf( upDot.x ) > 0.999f ) upRef = XMVectorSet( 0.0f, 0.0f, 1.0f, 0.0f );

				XMVECTOR right = XMVector3Normalize( XMVector3Cross( upRef, at ) );
				XMVECTOR up = XMVector3Normalize( XMVector3Cross( at, right ) );

				XMFLOAT3 right3 = {}, up3 = {}, at3 = {};
				XMStoreFloat3( &right3, right );
				XMStoreFloat3( &up3, up );
				XMStoreFloat3( &at3, at );

				XMMATRIX worldObj;
				worldObj.r[0] = XMVectorSet( right3.x, right3.y, right3.z, 0.0f );
				worldObj.r[1] = XMVectorSet( up3.x, up3.y, up3.z, 0.0f );
				worldObj.r[2] = XMVectorSet( at3.x, at3.y, at3.z, 0.0f );
				worldObj.r[3] = XMVectorSet( decalPos.x, decalPos.y, decalPos.z, 1.0f );
				world = XMMatrixTranspose( worldObj );
			} else {
				world = XMMatrixTranspose( XMMatrixTranslation( decalPos.x, decalPos.y, decalPos.z ) );
			}
		}

		// Texture + blend mode come from the ANIMATED texture, not the single one used for the pass filter
		// above — same as D3D11, which re-derives both from GetAniTexture() in its draw loop. Gothic's
		// animated decals (candle flames, torches) hand out a different frame every tick, and the frames do
		// not all agree with the base texture on HasAlphaChannel(), so deriving the blend mode from
		// GetTextureSingle() picks the wrong one for exactly the decals that look worst when it's wrong.
		zCTexture* aniTex = material->GetAniTexture();
		if ( !aniTex ) continue;

		int drawAlphaFunc = material->GetAlphaFunc();
		if ( drawAlphaFunc == zMAT_ALPHA_FUNC_MAT_DEFAULT ) {
			drawAlphaFunc = zMAT_ALPHA_FUNC_BLEND;
			if ( !TextureHeaders::HasAlpha( aniTex ) ) drawAlphaFunc = zMAT_ALPHA_FUNC_NONE;
		}

		// Only the alpha-blend modes are shaded; ADD is emissive and MUL/MUL2 multiply against the already
		// lit scene, so lighting those blackens them. See the PSMainBlend comment in Decal.hlsl.
		const bool shadeLit = lighting
			|| drawAlphaFunc == zMAT_ALPHA_FUNC_BLEND
			|| drawAlphaFunc == zMAT_ALPHA_FUNC_BLEND_TEST;

		DecalInstanceInfo inst;
		XMStoreFloat4x4( &inst.World, world * offset * scale );
		const float ghostAlpha = lighting ? 1.0f : ((material->GetColor() >> 24) * (1.0f / 255.0f));
		// ZenGin draws blended decals at full texture brightness; 2 = that, blended as over stored colors
		const bool plainBlend = !lighting && ( shadeLit || drawAlphaFunc == zMAT_ALPHA_FUNC_ADD ) && GetStaticLightFarField().UsesEngineLight();
		const float shadeMode = plainBlend ? 2.0f : shadeLit ? 1.0f : 0.0f;
		inst.Color = XMFLOAT4( shadeMode, 1.0f, 0.0f, ghostAlpha );
		// Blended decals draw after the fog pass and fog themselves (Decal.hlsl fogBits), multiply ones draw before it
		if ( !lighting ) {
			const bool selfFog = m_TransparencyFrameIndex != UINT_MAX && !static_cast<zCDecal*>( vob->GetVisual() )->IsMultiply();
			const uint32_t fogBits = ( selfFog ? m_TransparencyFrameIndex + 1 : 0u ) | ( TransparencyFogModeForAlphaFunc( drawAlphaFunc ) << 28 );
			memcpy( &inst.Color.z, &fogBits, sizeof( fogBits ) );
		}
		gpu.push_back( inst );
		meta.push_back( { aniTex, drawAlphaFunc } );
	}

	if ( gpu.empty() ) return;

	// Resolve each decal's texture once per run of the same texture: not-yet-cached surfaces are SKIPPED, never
	// drawn with a fallback (the 1x1 OPAQUE BLACK texture would rasterize as a solid black quad, since alpha 1
	// passes both the lit pass's clip and the blend pass's alpha; D3D11's draw loop `continue`s likewise).
	// The texture's heap slot rides in the instance (Color.y, Decal.hlsl texSlot), so decals with different
	// textures share a draw and only a PSO change splits it.
	static std::vector<UINT> texSlot;   // UINT_MAX: not drawable this frame
	texSlot.assign( gpu.size(), UINT_MAX );
	{
		zCTexture* prev = nullptr;
		UINT prevSlot = UINT_MAX;
		for ( size_t i = 0; i < gpu.size(); ++i ) {
			zCTexture* tex = meta[i].texture;
			if ( tex != prev ) {
				prev = tex;
				prevSlot = UINT_MAX;
				if ( tex->CacheIn( 0.6f ) == zRES_CACHED_IN ) {
					MyDirectDrawSurface7* surface = tex->GetSurface();
					GfxTexture* gfx = surface ? surface->GetEngineTexture() : nullptr;
					D3D12Texture* d12 = gfx ? D3D12Texture::From( gfx ) : nullptr;
					if ( d12 && d12->HasSRV() ) prevSlot = d12->GetSrvSlot();
				}
			}
			texSlot[i] = prevSlot;
			if ( prevSlot != UINT_MAX ) memcpy( &gpu[i].Color.y, &prevSlot, sizeof( UINT ) );
		}
	}

	// Snapshot the instances into this frame's ring (each draw addresses its first decal through b8, so we keep the
	// exact submission order without splitting the memcpy).
	const UINT frame = m_FrameIndex;
	const UINT instBytes = static_cast<UINT>(gpu.size() * sizeof( DecalInstanceInfo ));
	if ( m_DecalInstanceBufferOffset + instBytes > m_DecalInstanceBufferCapacity ) {
		if ( !m_DecalInstanceOverflowLogged ) {
			Logging::Wrn( "D3D12: decal instance ring overflow ({} bytes/frame). Some decals dropped this frame.",
				m_DecalInstanceBufferCapacity );
			m_DecalInstanceOverflowLogged = true;
		}
		return;
	}
	const UINT instOffset = m_DecalInstanceBufferOffset;
	memcpy( m_DecalInstanceBufferPtr[frame] + instOffset, gpu.data(), instBytes );
	m_DecalInstanceBufferOffset += instBytes;

	// ViewProj — identical derivation to the opaque passes (decal instance matrices are model-space).
	XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
	Engine::GAPI->SetViewTransformXM( view );
	Engine::GAPI->ResetWorldTransform();
	const XMFLOAT4X4& viewM = rs.TransformState.TransformView;
	const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
	XMFLOAT4X4 viewProj;
	XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

	m_CmdList->SetGraphicsRootSignature( m_Pipelines.Decal.RootSig.Get() );
	m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );

	// Forward+ lighting state — decals are lit (Decal.hlsl's ShadeDecal), so this is the same set the world
	// and VOB passes bind, at the same root-parameter indices (the Decal layout mirrors World's order).
	const FogConstants decalFog = MakeFogConstants();
	m_CmdList->SetGraphicsRoot32BitConstants( 2, 8, &decalFog, 0 );                                  // b1 fog
	BindFrameLights();                                                                               // 3..5
	m_CmdList->SetGraphicsRootConstantBufferView( 7, m_ShadowCBGpu[frame] );                         // b3 shadow CB
	m_CmdList->SetGraphicsRootDescriptorTable( 8, GetSrvGpuHandle( m_ShadowMap.GetSrvSlot() ) );     // t4 CSM
	m_CmdList->SetGraphicsRootDescriptorTable( 9, GetSrvGpuHandle( m_PointShadows.GetStaticSrvSlot() ) );  // t5 cubes
	m_CmdList->SetGraphicsRoot32BitConstants( 6, 1, &m_ActiveAOMaskSrvSlot, 0 );                     // b7 AOCB

	D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
	D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
	m_CmdList->RSSetViewports( 1, &vp );
	m_CmdList->RSSetScissorRects( 1, &sc );
	m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

	// Vertex-pulled: quad VB + the whole frame ring are the t6/t7 root SRVs; b8 carries each draw's first element.
	const UINT pullParam = m_Pipelines.Decal.PullRootParam;
	const UINT firstInstance = instOffset / static_cast<UINT>( sizeof( DecalInstanceInfo ) );   // the ring advances in whole instances
	m_CmdList->SetGraphicsRootShaderResourceView( pullParam, m_DecalQuadVB->GetGPUVirtualAddress() );
	m_CmdList->SetGraphicsRootShaderResourceView( pullParam + 1, m_DecalInstanceBuffer[frame]->GetGPUVirtualAddress() );

	Rhi::PipelineState* lastPso = nullptr;
	if ( lighting ) {
		lastPso = m_Pipelines.Decal.LitPSO.Get();
		m_CmdList->SetPipelineState( lastPso );
	}

	zCTexture* lastTex = nullptr;
	unsigned int drawnTris = 0;

	// Consecutive decals with the same blend PSO go out as ONE
	// instanced draw: instances rasterize in order, so back-to-front blending is unchanged, and each draw costs
	// real CPU time (about 3x on Vulkan, cpu1).
	UINT runFirst = 0, runCount = 0;
	auto flushRun = [&]() {
		if ( runCount == 0 ) return;
		const UINT instance = firstInstance + runFirst;
		m_CmdList->SetGraphicsRoot32BitConstants( pullParam + 2, 1, &instance, 0 );
		m_CmdList->DrawInstanced( 6, runCount, 0, 0 );
		drawnTris += 2 * runCount;
		runCount = 0;
	};

	for ( size_t i = 0; i < gpu.size(); ++i ) {
		if ( texSlot[i] == UINT_MAX ) continue;   // texture not resident yet (see above)
		Rhi::PipelineState* pso = lastPso;
		if ( !lighting ) {
			GothicBlendStateInfo blend;
			switch ( meta[i].alphaFunc ) {
			case zMAT_ALPHA_FUNC_BLEND:
			case zMAT_ALPHA_FUNC_BLEND_TEST: blend.SetAlphaBlending();    break;
			case zMAT_ALPHA_FUNC_ADD:        blend.SetAdditiveBlending(); break;
			case zMAT_ALPHA_FUNC_MUL:        blend.SetModulateBlending(); break;
			case zMAT_ALPHA_FUNC_MUL2:       blend.SetModulate2Blending(); break;
			// The ani texture re-derived a mode this pass doesn't draw (NONE/TEST belong to the lit pass).
			// D3D11 skips those too rather than falling back to alpha blending.
			default: continue;
			}
			if ( meta[i].alphaFunc == zMAT_ALPHA_FUNC_MUL || meta[i].alphaFunc == zMAT_ALPHA_FUNC_MUL2 ) {
				blend.SrcBlendAlpha = GothicBlendStateInfo::BF_ZERO;   // scene alpha still holds the GI bounce weight here
				blend.DestBlendAlpha = GothicBlendStateInfo::BF_ONE;
			}
			pso = m_Pipelines.GetOrCreateDecalBlendPipeline( blend );
			if ( !pso ) continue;
		}

		zCTexture* tex = meta[i].texture;
		const bool sameState = pso == lastPso;
		if ( sameState && runCount > 0 && runFirst + runCount == i ) {
			++runCount;   // extends the open run
			continue;
		}
		flushRun();
		if ( pso != lastPso ) { m_CmdList->SetPipelineState( pso ); lastPso = pso; }
		// The table is never sampled (the PS reads the heap slot), but stays bound to a valid texture once.
		if ( !lastTex ) {
			m_CmdList->SetGraphicsRootDescriptorTable( 1, GetSrvGpuHandle( texSlot[i] ) );
			lastTex = tex;
		}
		runFirst = static_cast<UINT>( i );
		runCount = 1;
	}
	flushRun();

	rs.RendererInfo.FrameDrawnTriangles += drawnTris;
}


void D3D12GraphicsEngine::DrawGhostRun( std::span<const TransparentItem> items ) {
	// Filled by CollectVisibleVobs' GetVisualAlpha() branch; the queue holds indices into it.
	auto& transparencyVobs = Engine::GAPI->GetTransparencyVobs();
	if ( items.empty() ) return;

	if ( !m_FrameOpen || ( !m_Pipelines.Ghost.PSO && !m_Pipelines.GhostSkeletal.PSO ) ) {
		return;
	}

	const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

	// Reversed-Z ViewProj — identical derivation to DrawVobsInstanced/DrawWorldMesh.
	GothicRendererState& rs = Engine::GAPI->GetRendererState();
	XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
	Engine::GAPI->SetViewTransformXM( view );
	Engine::GAPI->ResetWorldTransform();
	const XMFLOAT4X4& viewM = rs.TransformState.TransformView;
	const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
	XMFLOAT4X4 viewProj;
	XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

	D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
	D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
	m_CmdList->RSSetViewports( 1, &vp );
	m_CmdList->RSSetScissorRects( 1, &sc );
	m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

	const D3D12_GPU_DESCRIPTOR_HANDLE whiteSrv = GetSrvGpuHandle( m_BlackTexture->GetSrvSlot() );
	unsigned int drawnTris = 0;
	const UINT frame = m_FrameIndex;
	const auto now = Engine::GAPI->GetFrameNumber();
	static std::vector<XMFLOAT4X4> ghostBoneCache;

	// Order comes from the transparency queue, which sorts ghosts against every other blended drawable.
	for ( const TransparentItem& item : items ) {
		const uint32_t ghostIndex = queue.GetGhostIndex( item );
		if ( ghostIndex >= transparencyVobs.size() ) continue;
		const TransparencyVobInfo& info = transparencyVobs[ghostIndex];

		// Skeletal ghosts (invisible/fading NPCs) — mirrors D3D11's DrawTransparencyVobs skeletalVob branch, minus
		// its same-mesh Z-prepass (same simplification the non-skeletal ghost path already made). Bone transforms
		// are computed here directly rather than via PrepareFrameSkeletals/g_SkelUploadCache: that pass explicitly
		// excludes ghost vobs (they never enter the normal skinned-color draw), so there is no cached pose to reuse.
		if ( info.skeletalVob ) {
			SkeletalVobInfo* skel = info.skeletalVob;
			if ( !skel->Vob || !skel->VisualInfo ) continue;
			// NOTE: the GhostSkeletal pipeline / skeletal CB-ring guards deliberately live further down, around
			// the base-mesh block only — a missing skinned pipeline must not also cost the ghost its node
			// attachments, which draw through the separate m_Pipelines.Ghost.

			zCModel* model = static_cast<zCModel*>( skel->Vob->GetVisual() );
			if ( !model ) continue;
			SkeletalMeshVisualInfo* visual = static_cast<SkeletalMeshVisualInfo*>( skel->VisualInfo );
			// An empty SkeletalMeshes list is NOT a reason to skip: attachment-only ghosts (and every NPC's
			// head, which is a .MMS node attachment rather than part of the soft-skin body) still have geometry
			// to draw below. Mirrors D3D11's DrawSkeletalMeshVobs, which guards only its BASE pass on
			// !SkeletalMeshes.empty() and always runs the attachment pass.

			if ( skel->LastAniUpdateFrame != now ) {
				skel->LastAniUpdateFrame = now;
				model->UpdateAttachedVobs();
			}
			model->UpdateMeshLibTexAniState();

			ghostBoneCache.clear();
			model->GetBoneTransforms( &ghostBoneCache );
			UINT numBones = static_cast<UINT>( ghostBoneCache.size() );
			if ( numBones == 0 ) continue;
			if ( numBones > kSkeletalMaxBones ) numBones = kSkeletalMaxBones;

			const XMMATRIX xmWorld = skel->Vob->GetWorldMatrixXM() * XMMatrixScalingFromVector( model->GetModelScaleXM() );

			// --- Base skinned mesh (the body). Skipped for attachment-only ghosts; the node attachments below
			// run either way. Needs the GhostSkeletal pipeline + the skeletal CB ring, neither of which the
			// attachment pass uses, so both guards live here rather than at the top of the branch.
			if ( !visual->SkeletalMeshes.empty() && m_Pipelines.GhostSkeletal.PSO && m_Pipelines.GhostSkeletal.RootSig
				&& m_SkeletalCBBuffer[frame] && m_SkeletalCBBufferPtr[frame] ) {
			const UINT instSize = static_cast<UINT>( sizeof( SkeletalInstanceGPU ) );
			const UINT boneSize = numBones * static_cast<UINT>( sizeof( XMFLOAT4X4 ) );
			const UINT instOff = AlignCB( m_SkeletalCBBufferOffset );
			const UINT boneOff = AlignCB( instOff + instSize );
			if ( boneOff + boneSize > m_SkeletalCBBufferCapacity ) {
				if ( !m_SkeletalCBOverflowLogged ) {
					Logging::Wrn( "D3D12: skeletal CB ring overflow ({} bytes/frame). Some skeletal meshes (including ghosts) dropped this frame.",
						m_SkeletalCBBufferCapacity );
					m_SkeletalCBOverflowLogged = true;
				}
				continue;
			}
			SkeletalInstanceGPU inst = {};
			XMStoreFloat4x4( &inst.World, xmWorld );
			inst.PrevWorld = inst.World;                  // VSDepth reads neither the history nor ModelColor
			inst.ModelColor = XMFLOAT4( 1, 1, 1, 1 );
			inst.Fatness = model->GetModelFatness();
			inst.BoneRow = boneOff / kSkeletalRowBytes;
			inst.PrevBoneRow = inst.BoneRow;
			inst.ActorWeather = SnowTracks::kNoActorWeather;   // PSGhost is unlit
			const UINT instRow = instOff / kSkeletalRowBytes;

			uint8_t* ringBase = m_SkeletalCBBufferPtr[frame];
			memcpy( ringBase + instOff, &inst, instSize );
			memcpy( ringBase + boneOff, ghostBoneCache.data(), boneSize );
			m_SkeletalCBBufferOffset = boneOff + boneSize;

			m_CmdList->SetPipelineState( m_Pipelines.GhostSkeletal.PSO.Get() );
			m_CmdList->SetGraphicsRootSignature( m_Pipelines.GhostSkeletal.RootSig.Get() );
			m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
			m_CmdList->SetGraphicsRootShaderResourceView( 1, m_SkeletalCBBuffer[frame]->GetGPUVirtualAddress() );   // t3
			m_CmdList->SetGraphicsRoot32BitConstants( 2, 1, &instRow, 0 );                                       // b10.x
			m_CmdList->SetGraphicsRoot32BitConstants( 3, 1, &info.alpha, 0 );
			BindSkelPull( m_CmdList, m_Pipelines.GhostSkeletal.PullRootParam );

			for ( auto const& [mat, meshList] : visual->SkeletalMeshes ) {
				zCTexture* tex = mat ? mat->GetAniTexture() : nullptr;
				// b6 { normal, ORM, diffuse } — same bindless material block as the lit skeletal passes; PSGhost
				// reads only the diffuse index, but sharing the block keeps every skeletal entry point on one
				// SampleSkelDiffuse and off descriptor tables entirely.
				BindMaterialMaps( tex, 4, PackMaterialFx( ResolveDiffuseSlotCacheIn( tex ), mat ),
					mat ? Engine::GAPI->GetMaterialInfoFrom( mat ) : nullptr );
				for ( auto const& mesh : meshList ) {
					D3D12_DRAW_INDEXED_ARGUMENTS draw;
					if ( !BindSkinnedMesh( mesh.get(), draw, true ) ) continue;
					const UINT vertexBase = static_cast<UINT>( draw.BaseVertexLocation );
					m_CmdList->SetGraphicsRoot32BitConstants( 2, 1, &vertexBase, 1 );   // b10.y
					m_CmdList->DrawIndexedInstanced( draw.IndexCountPerInstance, 1, draw.StartIndexLocation, draw.BaseVertexLocation, 0 );
					drawnTris += draw.IndexCountPerInstance / 3;
				}
			}
			}   // end base skinned mesh

			// --- Node attachments (heads, weapons, held items, lamps). An NPC's head is a .MMS node
			// attachment, not part of the soft-skin body, so without this a ghost NPC renders headless.
			//
			// Drawn through the NON-skeletal m_Pipelines.Ghost: attachments are rigid ExVertexStruct meshes
			// matching its input layout, and it takes World as a b1 root constant, so no new PSO and no
			// instance-ring traffic. Ghosts are a handful of objects, so a root constant per attachment beats
			// the ring allocation the batching lit path needs. Fatness/Scaling are deliberately not applied —
			// Preview.hlsl's VSMain has no such input, and D3D11's ghost path behaves the same.
			if ( m_Pipelines.Ghost.PSO && m_Pipelines.Ghost.RootSig ) {
				zCArray<zCModelNodeInst*>* nodeList = model->GetNodeList();
				const int nodeCount = nodeList
					? std::min<int>( static_cast<int>( ghostBoneCache.size() ), nodeList->NumInArray ) : 0;
				bool ghostPipelineBound = false;

				for ( int n = 0; n < nodeCount; ++n ) {
					zCModelNodeInst* node = nodeList->Array[n];
					if ( !node || !node->NodeVisual ) continue;   // nothing attached to this node

					// Ghosts never pass through PrepareFrameSkeletals' attachment block (they are rerouted out
					// of it), so this is the ONLY place that kicks their extraction — without it a permanently
					// ghosted NPC would never get its attachments built at all. Same async contract as the lit
					// path: the attachment simply isn't drawn until the worker lands, gated by Ready below.
					auto it = skel->NodeAttachments->find( n );
					if ( it == skel->NodeAttachments->end() ) {
						WorldConverter::ExtractNodeVisualAsync( n, node, *skel->NodeAttachments );
						it = skel->NodeAttachments->find( n );
					} else if ( !it->second.empty() && it->second[0]
						&& it->second[0]->GetIsReady()
						&& it->second[0]->Visual != node->NodeVisual ) {
						WorldConverter::ExtractNodeVisualAsync( n, node, *skel->NodeAttachments );  // visual changed
						it = skel->NodeAttachments->find( n );
					}
					if ( it == skel->NodeAttachments->end() ) continue;

					XMFLOAT4X4 attWorld;
					XMStoreFloat4x4( &attWorld, xmWorld * XMLoadFloat4x4( &ghostBoneCache[n] ) );

					for ( MeshVisualInfo* mvi : it->second ) {
						if ( !mvi ) continue;
						// Still being extracted on a worker — Meshes is being written right now, don't race it.
						if ( !mvi->GetIsReady() || !mvi->Visual ) continue;

						// Texture animation + facial/bow morphing, same calls the lit attachment path makes.
						// A ghost NPC's head is exactly this case, so skipping it would freeze its face.
						node->TexAniState.UpdateTexList();
						if ( strcmp( mvi->Visual->GetFileExtension( 0 ), ".MMS" ) == 0 )
							WorldConverter::UpdateMorphMeshVisual( mvi->Visual, mvi );

						if ( !ghostPipelineBound ) {
							m_CmdList->SetPipelineState( m_Pipelines.Ghost.PSO.Get() );
							m_CmdList->SetGraphicsRootSignature( m_Pipelines.Ghost.RootSig.Get() );
							m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
							m_CmdList->SetGraphicsRoot32BitConstants( 2, 1, &info.alpha, 0 );
							ghostPipelineBound = true;
						}
						m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &attWorld, 0 );

						for ( auto const& [attMat, attMeshes] : mvi->Meshes ) {
							D3D12_GPU_DESCRIPTOR_HANDLE srv = whiteSrv;
							ResidentTexture resident;
							if ( ResolveResidentTexture( attMat ? attMat->GetAniTexture() : nullptr, true, resident ) ) {
								if ( D3D12Texture* d12 = D3D12Texture::From( resident.Diffuse ); d12->HasSRV() ) srv = d12->GetSrvGpuHandle();
							}
							m_CmdList->SetGraphicsRootDescriptorTable( 3, srv );
							SetPreviewTexAni( attMat );

							for ( auto const& attMesh : attMeshes ) {
								D3D12_DRAW_INDEXED_ARGUMENTS draw;
								if ( !BindStaticMesh( attMesh.get(), draw ) ) continue;
								m_CmdList->DrawIndexedInstanced( draw.IndexCountPerInstance, 1, draw.StartIndexLocation, draw.BaseVertexLocation, 0 );
								drawnTris += draw.IndexCountPerInstance / 3;
							}
						}
					}
				}
			}
			continue;
		}

		if ( !info.normalVob || !info.normalVob->VisualInfo || !m_Pipelines.Ghost.PSO || !m_Pipelines.Ghost.RootSig ) continue;

		// Still being filled in on a worker thread (GothicAPI::OnAddVob's async
		// Extract3DSMeshFromVisual2Async) - skip until Meshes is safe to iterate.
		if ( !static_cast<MeshVisualInfo*>( info.normalVob->VisualInfo )->GetIsReady() ) continue;

		VobInfo* vi = info.normalVob;
		m_CmdList->SetPipelineState( m_Pipelines.Ghost.PSO.Get() );
		m_CmdList->SetGraphicsRootSignature( m_Pipelines.Ghost.RootSig.Get() );
		m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
		XMFLOAT4X4 world = vi->WorldMatrix;
		m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &world, 0 );
		m_CmdList->SetGraphicsRoot32BitConstants( 2, 1, &info.alpha, 0 );

		MeshVisualInfo* visual = static_cast<MeshVisualInfo*>( vi->VisualInfo );
		for ( auto const& materialMesh : visual->Meshes ) {
			D3D12_GPU_DESCRIPTOR_HANDLE srv = whiteSrv;
			if ( materialMesh.first ) {
				ResidentTexture resident;
				if ( ResolveResidentTexture( materialMesh.first->GetAniTexture(), true, resident ) ) {
					if ( D3D12Texture* d12 = D3D12Texture::From( resident.Diffuse ); d12->HasSRV() ) srv = d12->GetSrvGpuHandle();
				}
			}
			m_CmdList->SetGraphicsRootDescriptorTable( 3, srv );
			SetPreviewTexAni( materialMesh.first );

			for ( auto const& meshInfo : materialMesh.second ) {
				D3D12_DRAW_INDEXED_ARGUMENTS draw;
				if ( !BindStaticMesh( meshInfo.get(), draw ) ) continue;
				m_CmdList->DrawIndexedInstanced( draw.IndexCountPerInstance, 1, draw.StartIndexLocation, draw.BaseVertexLocation, 0 );
				drawnTris += draw.IndexCountPerInstance / 3;
			}
		}
	}

	rs.RendererInfo.FrameDrawnTriangles += drawnTris;
}


D3D12GraphicsEngine::GrassCBData D3D12GraphicsEngine::MakeGrassConstants() const {
	// Mirrors GVegetationBox::PopulateConstantBuffer, minus G_NormalVS (see Vegetation.hlsl) — 8 32-bit values
	// to match GrassCB's HLSL layout exactly (root constants map by DWORD offset).
	// Every grass pass in a frame MUST push the value this returns: Vegetation.hlsl's GrassWorldPos derives the
	// swayed blade position from G_Time/G_WindStrength/the hero push, so a pass that read a different G_Time
	// would rasterize the blade somewhere else than the depth prepass put it.
	static_assert( sizeof( GrassCBData ) == 32, "GrassCBData must be 8 DWORDs to match Vegetation.hlsl's GrassCB" );
	const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	GrassCBData gcb = {};
	gcb.Time = Engine::GAPI->GetStableTimeSec();
	gcb.PrevTime = Engine::GAPI->GetPreviousStableTimeSec();
	gcb.WindStrength = settings.WindQuality > 0 ? settings.GlobalWindStrength : 0.0f;
	if ( settings.HeroAffectsObjects ) {
		gcb.PlayerPosWS = Engine::GAPI->GetPlayerVob() ? Engine::GAPI->GetPlayerVob()->GetPositionWorld() : XMFLOAT3( 0, 0, 0 );
		gcb.HeroAffectStrength = 1.0f;
	} else {
		gcb.PlayerPosWS = XMFLOAT3( 0, 0, 0 );
		gcb.HeroAffectStrength = 0.0f;
	}
	return gcb;
}


void D3D12GraphicsEngine::DrawVegetationDepthPrepass( bool beyondRange ) {
	D3D12PipelineState& pipes = ScenePipes();
	// Grass into the Forward+ depth prepass — see the header comment on kVegetationPrepassRange for why, and for
	// why the range is capped independently of the lit pass's OutdoorSmallVobDrawRadius.
	//
	// Deliberately a near-clone of DrawVegetation's loop rather than a shared helper: they differ in the PSO,
	// the cull radius, the root arguments bound and the G-buffer MotionCB, which is most of that loop. What
	// they must share is the vertex-position math, and that lives in the shader (GrassWorldPos) plus
	// MakeGrassConstants.
	if ( !m_FrameOpen || !pipes.Grass.RootSig || !m_DepthBuffer ) return;

	// The prepass is all-or-nothing about its render targets (see MotionGBufferActive): whichever variant the
	// world/VOB/skeletal draws chose, this must choose too, or the PSO's RT formats won't match what is bound.
	const D3D12_GPU_VIRTUAL_ADDRESS motionCb = GetMotionCbAddress();
	const bool gbuf = !beyondRange && motionCb && PrepassWritesGBuffer();
	Rhi::PipelineState* pso = gbuf ? pipes.Grass.DepthPrepassGBufPSO.Get()
	                                : pipes.Grass.DepthPrepassPSO.Get();
	if ( !pso ) return;

	const auto& vegetationBoxes = Engine::GAPI->GetVegetationBoxes();
	if ( vegetationBoxes.empty() ) return;

	DX_ZONE( m_CmdList.Get(), "Depth Prepass (vegetation)" );
	TracyD3D12ZoneCGX( m_CmdList.Get(), "Depth Prepass (vegetation)" );

	// ViewProj — identical derivation to DrawVegetation, so the depth laid down here is what the lit pass
	// re-tests GREATER_EQUAL against.
	XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
	Engine::GAPI->SetViewTransformXM( view );
	Engine::GAPI->ResetWorldTransform();
	const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
	const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
	XMFLOAT4X4 viewProj;
	XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

	Frustum playerFrustum = Frustum::AlwaysContainingFrustum();
	if ( auto cam = Engine::GAPI->GetWorldCamera() ) {
		const auto& camView = cam->trafoView;
		const auto& camProj = cam->trafoProjection;
		playerFrustum.BuildPerspective( XMMatrixTranspose( XMLoadFloat4x4( &camView ) ), XMLoadFloat4x4( &camProj ) );
	}

	const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
	const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	// min(), not the hard limit alone: a player who lowered the vegetation draw radius below it must not get
	// prepass depth for grass the lit pass then never draws — that would punch grass-shaped AO holes into the
	// terrain behind it.
	const float cullRadius = beyondRange ? settings.OutdoorSmallVobDrawRadius : std::min( settings.OutdoorSmallVobDrawRadius, kVegetationPrepassRange );
	const float cullRadiusSq = cullRadius * cullRadius;
	if ( beyondRange && cullRadius <= kVegetationPrepassRange ) return;
	const GrassCBData gcb = MakeGrassConstants();
	// The PS only alpha-clips against t0, so t1/the fog CB/the lights/the shadow CB/the AO CB all stay unbound —
	// D3D12 requires only the root parameters a bound shader statically references to be set.
	const D3D12_GPU_DESCRIPTOR_HANDLE fallbackSrv = GetSrvGpuHandle( m_BlackTexture->GetSrvSlot() );
	const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
	const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };

	bool bound = false;
	UINT boxIndex = 0;
	for ( auto it = vegetationBoxes.begin(); it != vegetationBoxes.end(); ++it, ++boxIndex ) {
		GVegetationBox* box = *it;
		if ( !box || box->GetSpotCount() == 0 ) continue;

		XMFLOAT3 bbMin, bbMax;
		box->GetBoundingBox( &bbMin, &bbMax );
		const float distSq = Toolbox::ComputePointAABBDistanceSq( camPos, bbMin, bbMax );
		if ( distSq > cullRadiusSq || ( beyondRange && distSq <= kVegetationPrepassRange * kVegetationPrepassRange ) ) continue;
		if ( !playerFrustum.Intersects( zTBBox3D{ bbMin, bbMax } ) ) continue;

		GMeshSimple* mesh = box->GetVegetationMesh();
		GfxVertexBuffer* instBuf = box->GetInstancingBuffer();
		if ( !mesh || !instBuf ) continue;
		D3D12VertexBuffer* mvb = D3D12VertexBuffer::From( mesh->GetVertexBuffer() );
		D3D12VertexBuffer* mib = D3D12VertexBuffer::From( mesh->GetIndexBuffer() );
		D3D12VertexBuffer* mib_inst = D3D12VertexBuffer::From( instBuf );
		if ( !mvb || !mib || !mib_inst || !mvb->GetResource() || !mib->GetResource() || !mib_inst->GetResource() ) continue;

		if ( !bound ) {
			bound = true;
			m_CmdList->SetPipelineState( pso );
			m_CmdList->SetGraphicsRootSignature( pipes.Grass.RootSig.Get() );
			m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );   // b0 ViewProj
			m_CmdList->SetGraphicsRoot32BitConstants( 3, 8, &gcb, 0 );         // b1 GrassCB (the sway)
			if ( gbuf ) m_CmdList->SetGraphicsRootConstantBufferView( 8, motionCb );   // b6 MotionCB
			m_CmdList->RSSetViewports( 1, &vp );
			m_CmdList->RSSetScissorRects( 1, &sc );
			m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
		}

		// The alpha cutout must match the lit pass exactly or the two disagree about which texels exist — so
		// the blade texture is bound here too. No ground texture: the prepass shades nothing.
		D3D12_GPU_DESCRIPTOR_HANDLE grassSrv = fallbackSrv;
		if ( GfxTexture* grassTex = box->GetVegetationTexture() ) {
			D3D12Texture* d12 = D3D12Texture::From( grassTex );
			if ( d12 && d12->HasSRV() ) grassSrv = d12->GetSrvGpuHandle();
		}
		m_CmdList->SetGraphicsRootDescriptorTable( 1, grassSrv );
		if ( gbuf ) {
			// GrassCB's last DWORD: the visibility-buffer key, the box's index in GetVegetationBoxes() this frame.
			const UINT key = VisDrawKey( EVisKind::Grass, boxIndex );
			m_CmdList->SetGraphicsRoot32BitConstants( 3, 1, &key, 7 );
		}

		const UINT numIndices = mesh->GetNumIndices();
		const UINT numInstances = static_cast<UINT>( box->GetSpotCount() );
		const D3D12_VERTEX_BUFFER_VIEW vbv = { mvb->GetGpuVirtualAddress(), mvb->GetSizeInBytes(), sizeof( SimpleObjectVertexStruct ) };
		const D3D12_VERTEX_BUFFER_VIEW instVbv = { mib_inst->GetGpuVirtualAddress(), mib_inst->GetSizeInBytes(), sizeof( XMFLOAT4X4 ) };
		BindGrassBuffers( m_CmdList, pipes.Grass.PullRootParam, vbv, instVbv );
		const D3D12_INDEX_BUFFER_VIEW ibv = { mib->GetGpuVirtualAddress(), mib->GetSizeInBytes(), DXGI_FORMAT_R16_UINT };
		m_CmdList->IASetIndexBuffer( &ibv );
		m_CmdList->DrawIndexedInstanced( numIndices, numInstances, 0, 0, 0 );
	}
	// Deliberately NOT counted into RendererInfo.FrameDrawnTriangles — the lit pass counts the same geometry,
	// and reporting it twice would make the on-screen triangle count meaningless.
}


void D3D12GraphicsEngine::DrawVegetation() {
	D3D12PipelineState& pipes = ScenePipes();
	// GVegetationBox instanced grass cards (P2.12). Bypasses GVegetationBox's own D3D11-only
	// PrepareRenderGeometryPipeline()/RenderVegetation() (a SetActiveVertexShader/SetupVS_Ex* state-machine
	// path with no D3D12 equivalent) — this backend reads the box's data (spot count, instancing buffer,
	// mesh, textures, bounding box) through the plain getters added alongside this feature and draws it
	// directly with its own PSO. Mirrors D3D11's DrawVegetationGeometryPass: distance + frustum cull per box,
	// (re)bind pipeline state once per frame the first time a box is actually in view, draw each visible box.
	if ( !m_FrameOpen || !pipes.Grass.PSO || !pipes.Grass.RootSig || !m_DepthBuffer ) return;
	const auto& vegetationBoxes = Engine::GAPI->GetVegetationBoxes();
	if ( vegetationBoxes.empty() ) return;

	DX_ZONE( m_CmdList.Get(), "Draw vegetation" );
	TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw vegetation" );

	XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
	Engine::GAPI->SetViewTransformXM( view );
	Engine::GAPI->ResetWorldTransform();
	const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
	const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
	XMFLOAT4X4 viewProj;
	XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

	// Same frustum construction as BuildWorldDrawCommands — the player's real camera, not the cascade/light
	// frustums used elsewhere in this file.
	Frustum playerFrustum = Frustum::AlwaysContainingFrustum();
	if ( auto cam = Engine::GAPI->GetWorldCamera() ) {
		const auto& camView = cam->trafoView;
		const auto& camProj = cam->trafoProjection;
		playerFrustum.BuildPerspective( XMMatrixTranspose( XMLoadFloat4x4( &camView ) ), XMLoadFloat4x4( &camProj ) );
	}

	const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
	auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	const float drawRadius = settings.OutdoorSmallVobDrawRadius;
	const float drawRadiusSq = drawRadius * drawRadius;
	const FogConstants fog = MakeFogConstants();

	const GrassCBData gcb = MakeGrassConstants();

	const D3D12_GPU_DESCRIPTOR_HANDLE whiteSrv = GetSrvGpuHandle( m_BlackTexture->GetSrvSlot() );
	const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
	const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };

	bool bound = false;
	unsigned int drawnTris = 0;
	GothicRendererState& rs = Engine::GAPI->GetRendererState();

	for ( GVegetationBox* box : vegetationBoxes ) {
		if ( !box || box->GetSpotCount() == 0 ) continue;

		XMFLOAT3 bbMin, bbMax;
		box->GetBoundingBox( &bbMin, &bbMax );

		if ( Toolbox::ComputePointAABBDistanceSq( camPos, bbMin, bbMax ) > drawRadiusSq ) continue;
		if ( !playerFrustum.Intersects( zTBBox3D{ bbMin, bbMax } ) ) continue;

		GMeshSimple* mesh = box->GetVegetationMesh();
		GfxVertexBuffer* instBuf = box->GetInstancingBuffer();
		if ( !mesh || !instBuf ) continue;
		D3D12VertexBuffer* mvb = D3D12VertexBuffer::From( mesh->GetVertexBuffer() );
		D3D12VertexBuffer* mib = D3D12VertexBuffer::From( mesh->GetIndexBuffer() );
		D3D12VertexBuffer* mib_inst = D3D12VertexBuffer::From( instBuf );
		if ( !mvb || !mib || !mib_inst || !mvb->GetResource() || !mib->GetResource() || !mib_inst->GetResource() ) continue;

		if ( !bound ) {
			bound = true;
			m_CmdList->SetPipelineState( pipes.Grass.PSO.Get() );
			m_CmdList->SetGraphicsRootSignature( pipes.Grass.RootSig.Get() );
			m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
			m_CmdList->SetGraphicsRoot32BitConstants( 3, 8, &gcb, 0 );
			m_CmdList->SetGraphicsRoot32BitConstants( 4, 8, &fog, 0 );
			BindFrameLights( 5, 6, 7 );
			m_CmdList->SetGraphicsRootConstantBufferView( 9, m_ShadowCBGpu[m_FrameIndex] );
			m_CmdList->SetGraphicsRootDescriptorTable( 10, GetSrvGpuHandle( m_ShadowMap.GetSrvSlot() ) );
			m_CmdList->SetGraphicsRootDescriptorTable( 11, GetSrvGpuHandle( m_PointShadows.GetStaticSrvSlot() ) );
			m_CmdList->SetGraphicsRoot32BitConstants( 12, 1, &m_ActiveAOMaskSrvSlot, 0 );   // b5 AOCB (simple SSAO mask)
			m_CmdList->RSSetViewports( 1, &vp );
			m_CmdList->RSSetScissorRects( 1, &sc );
			m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
		}

		D3D12_GPU_DESCRIPTOR_HANDLE grassSrv = whiteSrv;
		if ( GfxTexture* grassTex = box->GetVegetationTexture() ) {
			D3D12Texture* d12 = D3D12Texture::From( grassTex );
			if ( d12 && d12->HasSRV() ) grassSrv = d12->GetSrvGpuHandle();
		}
		m_CmdList->SetGraphicsRootDescriptorTable( 1, grassSrv );

		D3D12_GPU_DESCRIPTOR_HANDLE groundSrv = whiteSrv;
		if ( zCTexture* groundTex = box->GetMeshTexture() ) {
			if ( ResidentTexture resident; ResolveResidentTexture( groundTex, true, resident ) ) {
				if ( D3D12Texture* d12 = D3D12Texture::From( resident.Diffuse ); d12 && d12->HasSRV() ) groundSrv = d12->GetSrvGpuHandle();
			} else {
				continue;   // ground texture not cached in yet — matches D3D11's RenderVegetation early-out
			}
		}
		m_CmdList->SetGraphicsRootDescriptorTable( 2, groundSrv );

		const UINT numIndices = mesh->GetNumIndices();
		const UINT numInstances = static_cast<UINT>( box->GetSpotCount() );
		const D3D12_VERTEX_BUFFER_VIEW vbv = { mvb->GetGpuVirtualAddress(), mvb->GetSizeInBytes(), sizeof( SimpleObjectVertexStruct ) };
		const D3D12_VERTEX_BUFFER_VIEW instVbv = { mib_inst->GetGpuVirtualAddress(), mib_inst->GetSizeInBytes(), sizeof( XMFLOAT4X4 ) };
		BindGrassBuffers( m_CmdList, pipes.Grass.PullRootParam, vbv, instVbv );
		const D3D12_INDEX_BUFFER_VIEW ibv = { mib->GetGpuVirtualAddress(), mib->GetSizeInBytes(), DXGI_FORMAT_R16_UINT };
		m_CmdList->IASetIndexBuffer( &ibv );
		m_CmdList->DrawIndexedInstanced( numIndices, numInstances, 0, 0, 0 );
		drawnTris += ( numIndices / 3 ) * numInstances;
	}

	rs.RendererInfo.FrameDrawnTriangles += drawnTris;
}


bool D3D12GraphicsEngine::CreateSkeletalConstantBuffers() {
	return CreateUploadRing( UploadRing::Skeletal );
}


namespace {
	// Used to notify the zEngine that we changed the viewport (same helper D3D11GraphicsEngine keeps).
	void UpdateZEngineViewport() {
		if ( zCCamera* camera = Engine::GAPI->GetWorldCamera() ) {
			camera->UpdateViewport();
		}
	}
}

/** The passes from the finished linear HDR scene to the display target: upscale, tonemap, AA, sharpen, underwater tint.
	newImage = false shows a scene that already went through them once more (ShowWorldImage). */
void D3D12GraphicsEngine::RecordDisplayResolve( D3D12RenderGraph& graph, bool newImage ) {
	// FSR 1 in AMD's order (D3D12, SDR): tonemap + SMAA at render res, EASU/RCAS on the LDR image, then the display
	// chain (RecordFsr1Late). Otherwise, as before:
	//   FSR 1/2/3 upscale on the linear HDR scene, after bloom/luminance and before the tonemap resolve, which then
	//   samples its display-res output 1:1 (see D3D12Fsr.cpp). No-op, and the resolve upscales bilinearly, otherwise.
	m_Fsr1LateFrame = UseFsr1Late();
	if ( m_Fsr1LateFrame ) {
		RecordFsr1Late( graph );
	} else {
		// A repeated resolve samples the upscaled image again: the temporal upscalers must not see a frame twice.
		if ( newImage ) {
			graph.AddPass( RG_PASS_NAME( "FSR Upscale" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
				pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { RenderFsrUpscale(); };
				} );
		}

		// Phase 3 HDR: the 3D scene is complete — tonemap the HDR target into the swapchain and rebind the backbuffer
		// so Gothic's subsequent 2D UI/HUD draws (and the ImGui overlay in Present) composite on top in LDR.
		graph.AddPass( RG_PASS_NAME( "Resolve Scene To BackBuffer" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
			pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { ResolveSceneToBackBuffer(); };
			} );

		// SMAA anti-aliasing (opt-in, RendererSettings.AntiAliasingMode == AA_SMAA): runs on the tonemapped LDR
		// swapchain image, before Gothic's 2D UI/HUD composites on top so the HUD stays crisp. No-ops if disabled
		// or resources unavailable. Mirrors D3D11's SMAA placement (post-tonemap, pre-sharpen/UI).
		RenderSMAA( graph );
	}

	// Post-tonemap sharpening (SHARPEN_CAS by default — this one is ON for a stock config, unlike SMAA).
	// D3D11's "Sharpen" pass sits in the same place: after AA, on the LDR backbuffer, before the 2D UI.
	graph.AddPass( RG_PASS_NAME( "Sharpen" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { RenderSharpen(); };
		} );

	// Underwater screen effect (blue-tinted blur + animated UV distortion), only while the camera is below a
	// water surface. D3D11 adds its "Draw UnderwaterFX" pass in exactly this slot: after the AA/sharpen passes,
	// on the finished image, and before Gothic's own 2D UI/HUD phase — the HUD must stay sharp and untinted.
	DrawUnderwaterEffects( graph );

	// Closes the post-tonemap display chain: copies the frame back if a counted pass did not run, so the 2D
	// UI/HUD, ImGui and the gamma pass find it where they expect. The 2D UI phase relies on the rebind.
	graph.AddPass( RG_PASS_NAME( "Display Chain Finish" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
			FinishDisplayChain( cmdList );
			if ( m_MenuBackdropCapture && m_MenuBackdrop ) {
				Rhi::Resource* src = RealDisplayTarget();
				cmdList.TransitionBarriers( {
					{ src, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE },
					{ m_MenuBackdrop.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST },
					} );
				cmdList.CopyResource( m_MenuBackdrop.Get(), src );
				cmdList.TransitionBarriers( {
					{ src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET },
					{ m_MenuBackdrop.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE },
					} );
				m_MenuBackdropValid = true;
			}
			const D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();
			cmdList.OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
			};
		} );
}


/** Puts the last world image back on the display target without drawing any geometry. */
void D3D12GraphicsEngine::ShowWorldImage() {
	DX_ZONE( m_CmdList.Get(), "Show world image" );
	D3D12RenderGraph graph( &m_AliasArena );
	RecordDisplayResolve( graph, false );
	graph.Compile();
	graph.Execute( m_CmdList );
}

void D3D12GraphicsEngine::ShowPreviousWorldImage() {
	// m_PresentPending: this frame drew its own world, which is on the display target already.
	if ( !m_FrameOpen || m_PresentPending || !m_LastWorldImageKept || !m_SceneEnabled ) return;
	FlushUI2D();
	ShowWorldImage();
}


XRESULT D3D12GraphicsEngine::OnStartWorldRendering() {

	// m_PresentPending prevents inventory-world from rendering the whole game scenery for every inventory tile.
	// The engine sadly works like that.
	// the first OnStartWorldRendering after a Present() will be the correct one to draw the world.
	if ( m_PresentPending ) return XR_SUCCESS;
	if ( !m_SceneEnabled ) return XR_SUCCESS;   // Vulkan whose scene failed to initialize: menus and UI only
	const D3D12CpuTimerScope cpuWorld( "world render" );

    // CPU zone only: a GPU zone would end on a different list once FinishShadowPasses defers this one.
    ZoneScopedN( "OnStartWorldRendering" );
    
    Engine::GAPI->GetRendererState().RendererInfo.RenderStage = RenderStage::STAGE_DRAW_WORLD;
    Engine::GAPI->SetFarPlane( Engine::GAPI->GetRendererState().RendererSettings.SectionDrawRadius * WORLD_SECTION_SIZE);

    // Render-res viewport for the 3D phase, on both sides: SubmitUIDraw rasterizes into m_CurrentViewport and
    // normalizes the FF sky's pre-transformed XYZRHW verts by its size, so Gothic must transform them at the
    // same resolution or the sky is wrong below a 100% render scale. Stage first - the UpdateViewport hook
    // only hands the camera GetResolution() during a 3D stage.
    SetViewport( ViewportInfo( 0, 0, m_Resolution.x, m_Resolution.y ) );
    UpdateZEngineViewport();

	// Decide ONCE, before anything draws, whether this frame's post-pass height fog runs (RenderFogAndGodRays,
	// near the bottom of this function). Every lit geometry pass reads the result via MakeFogConstants to
	// suppress its own cheap linear distance fog — that fog is D3D12's stand-in for this pass, and running
	// both would fog the scene twice (D3D11's world/VOB/skeletal shaders apply no distance fog at all).
	m_HeightFogActive = EvaluateHeightFogActive();
	g_HeightFogActive = m_HeightFogActive;

	// Decide ONCE, before anything collects, whether this frame's static VOBs are culled on the GPU: every
	// stage downstream has to agree, and re-evaluating mid-frame would mix culled and unculled state.
	// See D3D12Cull.cpp.
	m_GpuVobCullActive = EvaluateGpuVobCulling();

	// Snapshotted ONCE: the instance partition and the command build must agree on it, or a bucket ends up with
	// no command to draw it. Not gated on GPU culling — the near/far bucketing comes from CSCull when it is on
	// and from UploadFrameVobInstances' own distance partition when it is off.
	m_VobLodDistance = Engine::GAPI->GetRendererState().RendererSettings.VobLodDrawRadius > 0.0f
		? Engine::GAPI->GetRendererState().RendererSettings.VobLodDrawRadius : 0.0f;

	// GPU scene (D3D12GpuScene.h): static VOBs come from a persistent table that the GPU culls, which also puts
	// the rest (moved and CPU-path vobs) on the GPU cull. After the LOD snapshot, which the templates bake in.
	{
		const GothicRendererSettings& srs = Engine::GAPI->GetRendererState().RendererSettings;
		const auto& cull = m_Pipelines.Cull;
		const bool sceneWanted = srs.GpuScene && srs.DrawVOBs && m_FrameOpen && m_VobCullReady && m_VobDrawOnlyCmdSig
			&& cull.VobCullPSO && cull.VobCullNoMotionPSO && cull.VobCullRootSig && cull.PatchPSO && cull.PatchRootSig
			&& cull.VobCullScenePSO && cull.VobCullSceneNoMotionPSO && cull.SceneArgsRootSig && cull.SceneArgsPSO
			&& cull.SceneClearPSO;
		m_GpuSceneActive = sceneWanted && m_GpuScene->BeginFrame( m_CmdList, ComputeSkeletalFocusVob(), srs.DrawMobs );
		if ( m_GpuSceneActive ) m_GpuVobCullActive = true;
		// A MOB whose pose left or rejoined the table: cubes holding its old pose re-bake.
		if ( m_GpuSceneActive ) {
			for ( const XMFLOAT4& s : m_GpuScene->MobInvalidations() )
				m_PointShadows.InvalidateStaticForVobAdded( XMFLOAT3( s.x, s.y, s.z ), s.w );
		}
		m_GpuSceneFocusSlot = 0xFFFFFFFFu;
		if ( m_GpuSceneActive && oCGame::GetHighlightInteractFocus() && oCGame::GetPlayer() )
			m_GpuSceneFocusSlot = m_GpuScene->SlotOf( oCGame::GetPlayer()->GetFocusVob() );
		// GPU world (D3D12GpuWorld.h): the world mesh is culled per view on the GPU.
		m_GpuWorldActive = srs.GpuWorld && m_FrameOpen && m_WorldCmdSig && cull.WorldCullPSO && cull.WorldClearPSO
			&& m_GpuWorld->BeginFrame( m_CmdList );
	}

	// zCBspNodeRender hook — Gothic's BSP traversal is replaced; we draw the world ourselves.
	// Order mirrors D3D11's DrawWorldMeshNaive: sky background, world mesh, skeletal (NPCs/monsters),
	// then instanced static VOBs. The sky is a fog-colored fill so the horizon dissolves into the
	// per-pixel distance fog of the geometry.

	// Collect the frame's visible vobs/lights/mobs ONCE (CollectVisibleVobs has side effects — it fills each
	// visual's Instances list — so it must run exactly once), then rebuild the per-frame point-light buffer so
	// every geometry pass (world, VOBs, skeletal) lights against the same visible-light set. Mirrors D3D11
	// filling m_FrameLights during collection.
	// skipVobFrustumCull (last arg): with GPU culling on, static VOBs are collected DISTANCE-ONLY — no per-VOB
	// frustum test and no BSP-node frustum rejection, so everything in range (including behind the camera) reaches
	// the GPU cull below. Lights and skeletal MOBs keep their frustum tests either way (the light buffer is capped,
	// and the per-draw skeletal path has no GPU cull yet).
	// Ray-traced point shadows are decided before the light buffer is built; the scene is built after the prepass
	m_RtShadowMaskSlot = m_RtShadowMaskFrameSlot = UINT_MAX;
	m_RtPointShadowsActive = false;
	if ( m_RayTracing ) {
		m_RayTracing->BeginFrame();
		const GothicRendererSettings& rts = Engine::GAPI->GetRendererState().RendererSettings;
		m_RtPointShadowsActive = rts.RayTracedPointShadows != GothicRendererSettings::RT_SHADOWS_OFF
			&& rts.EnablePointlightShadows != GothicRendererSettings::PLS_DISABLED
			&& m_Pipelines.RtShadows.PSO && m_RayTracing->CanTrace();
	}
	m_VisOutline->BeginFrame();   // asks the pick to record while a skinned mesh is outlined
	m_VisPick->BeginFrame();   // resolves this slot's last pick before the builds record the next one
	g_FrameVobs.clear(); g_FrameLights.clear(); g_FrameMobs.clear();
	Engine::GAPI->CollectVisibleVobs( g_FrameVobs, g_FrameLights, g_FrameMobs,
		EGothicCullFlags::CullAll, EBspTreeCollectFlags::COLLECT_ALL_MUTATE, m_GpuVobCullActive,
		m_GpuSceneActive, m_GpuSceneActive ? &m_GpuScene->CpuVobs() : nullptr );
	BuildFrameLightBuffer();
	// Snapshot ALL opaque instanced geometry ONCE, before the depth prepass + cull, so every geometry pass draws
	// from one shared upload: VOB instances (g_FrameVobUploads), then skeletal base/attachment CBs + instances
	// (g_FrameSkelDraws/g_FrameAttachDraws — PrepareFrameSkeletals also runs the once/frame animation update, so
	// it MUST run exactly once). Both skeletal lists (animated + static mobs) are prepared here up front.
	UploadFrameVobInstances();
	// After the arena flush at the top of UploadFrameVobInstances: templates need resident sub-meshes.
	if ( m_GpuSceneActive ) m_GpuScene->PrepareDraws( m_CmdList );
	g_FrameSkelDraws.clear(); g_FrameAttachDraws.clear(); g_FrameMorphAttachMeshes.clear();
	BeginSkinningFrame();        // posed-vertex reservations start from zero; grows the streams if last frame ran out
	g_SkelUploadCache.clear();   // per-vob CB/attachment upload cache — rebuilt fresh each frame
	g_SkelAttachPool.clear();
	g_SkelMatSlotCount = 0;      // ...and its parallel per-material diffuse-slot snapshots
	// collectGhosts=true ONLY here: this is the list D3D11's GothicAPI::DrawWorldMeshNaive walks, and the
	// reroute of ghost NPCs into TransparencyVobs is that function's job. Static MOBs (g_FrameMobs) keep the
	// plain drop — D3D11 does not reroute them either.
	const zCVob* skeletalFocusVob = ComputeSkeletalFocusVob();
	Frustum skeletalFrustum = Frustum::AlwaysContainingFrustum();
	if ( auto cam = Engine::GAPI->GetWorldCamera(); cam && !( m_RayTracing && m_RayTracing->InUse() ) ) {
		const auto& camView = cam->trafoView;
		const auto& camProj = cam->trafoProjection;
		skeletalFrustum.BuildPerspective( XMMatrixTranspose( XMLoadFloat4x4( &camView ) ), XMLoadFloat4x4( &camProj ) );
	}
	PrepareFrameSkeletals( Engine::GAPI->GetAnimatedSkeletalMeshVobs(), &skeletalFrustum, -1, nullptr, 0.0f, 1, true, skeletalFocusVob );
	PrepareFrameSkeletals( g_FrameMobs, nullptr, -1, nullptr, 0.0f, 1, false, skeletalFocusVob, m_GpuSceneActive );
	// Upload what those two just met for the first time (and what last frame's shadow passes met), so new
	// NPCs draw this frame. Before the cascade jobs launch, which read the arenas lock-free.
	m_SkelArena->Flush( this );
	m_AttachArena->Flush( this );
	// Last arena flush/growth of the frame is behind us (VOB arena, BeginSkinningFrame, the two above) and no cascade
	// job has launched yet: rewrite this frame slot's stream table here. Passes recorded after this point may read it.
	UpdateMaterialMaps();     // before any pass reads the table (lit world, prepass tess VS); resolves the heights UpdateWorldTessTable bakes
	UpdateWorldWaveSources(); // before any world pass waves a wave-border material
	UpdateWorldTessTable();   // before the stream table so its SRV sees the new resource this frame
	m_GeometryStreams->Update();
	{
		MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
		D3D12VertexBuffer* wvb = wm && wm->GetMeshVertexBuffer() ? D3D12VertexBuffer::From( wm->GetMeshVertexBuffer() ) : nullptr;
		m_WorldVbSlot = m_GeometryStreams->Slot( D3D12GeometryStreams::Stream::WorldVB );
		m_VertexPullWorld = m_WorldVbSlot != UINT_MAX && wvb && wvb->GetResource();
		m_WorldTessActive = m_VertexPullWorld && Engine::GAPI->GetRendererState().RendererSettings.WorldTessellation
			&& m_Pipelines.World.TessReady() && m_Pipelines.World.TessRootParam != UINT_MAX
			&& wm && wm->GetMeshTessBuffer() != nullptr && m_WorldTessTable;
	}
	m_VertexPullSelfTest->Run();   // before BindSceneColorTarget, which rebinds the RT it disturbs

	// Refresh the wind CB's player position ONCE here (before shadows/prepass/color all run this frame) — windDir/
	// globalTime were already advanced once in OnBeginFrame; minHeight/maxHeight are refreshed per-visual right
	// before each pass's VOB draws (DrawVobDepthPrepass / the CSM cascades / DrawVobsInstanced).
	if ( zCVob* player = Engine::GAPI->GetPlayerVob() ) {
		m_WindBuffer.playerPos = player->GetPositionWorld();
	}

	// Phase 3 HDR: redirect the whole 3D scene into the R16F scene-color target (OnBeginFrame bound the
	// swapchain for 2D-only/menu frames; here we switch to HDR so lighting can exceed 1.0). Depth is shared.
	BindSceneColorTarget();

	// CSM cascades (P2.9c): compute this frame's cascade matrices + sampling CB and LAUNCH the per-cascade
	// caster culls on the worker pool. This returns immediately — the BSP walks run concurrently with everything
	// below, all the way down to FinishShadowPasses, which joins them right before the lit geometry pass. Same
	// split D3D11ShadowMap uses (PrepareRender enqueues, DrawWorldShadow's WaitShadowCullingComplete joins).
	// Snow as geometry: decided before the cascade recorders start, as they draw it (D3D12SnowShell.h)
	if ( m_SnowShell ) m_SnowShell->Prepare();
	m_ShadowMap.Prepare();

	// TAA sub-pixel jitter, into TransformProj._13/_23 so every geometry pass below inherits it via
	// GothicAPI::GetProjectionMatrix. MUST precede UploadMotionConstants, which deliberately strips the jitter
	// back out for its UnjitteredViewProj. No-op unless AntiAliasingMode == AA_TAA. See D3D12Taa.cpp.
	AdvanceJitter();
	// Motion vectors: capture this frame's (unjittered) camera into the MotionCB the G-buffer depth prepass
	// binds, and derive its inverse for the end-of-frame camera-velocity fill. Must precede the prepass; the
	// matching StoreVobPreviousTransforms at the bottom of this function rolls it into history. See D3D12Motion.cpp.
	UploadMotionConstants();
	UploadWorldTessConstants();   // camera + projection are final; before the prepass reads b11

	// Sky: fog fill + Gothic's atmosphere solve now, geometry later (after the depth prepass) so opaque depth
	// rejects the sky fragments behind geometry. See PrepareSky/DrawSky.
	PrepareSky();
	// The other two shadow passes resolve their Gothic-side state here, on the main thread, WITHOUT recording any
	// draws: the point-light shadow cubes (P2.10 — each selected light's 6 faces into the shared cube array) and
	// the rain shadowmap (world-mesh + instanced-VOB depth along the rain-velocity direction, so DrawRainParticles'
	// VS can zero out raindrops under roofs and tree canopies, and the lit passes can stop wetting the ground
	// under them). Both overlap the cascade culls launched above; BeginShadowRecording then
	// fans their command recording out to the pool so it also overlaps the depth prepass / GPU cull / light cull
	// / SSAO the main thread records next.
	PrepareShadowPasses();
	// ...and fan their RECORDING out immediately, rather than waiting for BeginShadowRecording further down.
	// Everything these two passes need was just resolved by PrepareShadowPasses into pure-D3D12 records, so there
	// is nothing left to wait for — and the queue order does not depend on when the CPU records into a private
	// list (the cascades established this), only on the ExecuteCommandLists order in FinishShadowPasses. Moving
	// the launch here buys the arg-build block below as extra overlap, which is what the point-cube recording
	// (the heaviest of the three shadow passes) needs to finish before the join.
	BeginShadowRecording();
	// Scene wetness ("wet ground"): publish this frame's rain camera + wetness/time constants into the tail
	// of the shared shadow CB so the lit World/Vob/Skeletal pixel shaders can darken, ripple and gloss up
	// the surfaces the rain actually reaches. Unconditional (it also has to publish the "not wet" state) and
	// necessarily AFTER PrepareRainShadowmap, which is what computes m_RainShadowViewProj.
	UploadWetnessConstants();
	// Rain/snow particle advance: ping-pongs the GPU particle buffer in place. Independent of the geometry
	// passes below (only touches its own buffer); DrawRainParticles (later, alongside the PFX particles)
	// reads the result.
	AdvanceRain();
	// Forward+ opaque depth prepass — lays down ALL opaque depth before the lit passes so the tiled light cull
	// bounds each tile to real geometry: world mesh, then instanced VOBs, then skeletal (NPCs/monsters) + node
	// attachments. Visually a no-op (the color passes re-pass on GREATER_EQUAL and rewrite the same depth).
	// Build the world-mesh ExecuteIndirect command set ONCE (P2.11) — the shared visible-section collection +
	// per-material bindless-index resolution + water peel-out. Both the depth prepass and the color pass draw
	// from it, so the BSP walk happens once (was per-pass) and neither pass issues per-material CPU draw calls.
	BuildWorldDrawCommands();
	if ( m_GpuWorldActive ) CullGpuWorldMain();
	// Build the instanced-VOB ExecuteIndirect command set ONCE (P2.12) from the shared g_FrameVobUploads snapshot,
	// resolving each material's full PBR bindless indices (diffuse+normal+ORM) — the depth prepass ignores the extra
	// two, so both the prepass and the color pass ExecuteIndirect over this same buffer (the per-material CacheIn +
	// vertex/index binds happen once/frame instead of per-pass, and neither pass issues per-mesh CPU draw calls).
	if ( Engine::GAPI->GetRendererState().RendererSettings.DrawVOBs && m_VobDrawArgsPtr[m_FrameIndex] ) {
		m_VobDrawCount = BuildVobDrawCommands( g_FrameVobUploads, m_VobDrawArgsPtr[m_FrameIndex], true,
			kMaxVobDrawCommands, m_GpuVobCullActive, true, kVobIndicesMainView, &m_VobOpaqueDrawCount );
		// Vertex pulling: the pulled VS walks InstanceBase, so StartInstanceLocation names the command itself for the
		// VOB_CMD_STREAM pipelines (include/VobCmdStream.hlsl). CSPatchArgs leaves it alone then (KeepStart).
		if ( m_VertexPullWorld ) {
			VobDrawCommand* cmds = reinterpret_cast<VobDrawCommand*>( m_VobDrawArgsPtr[m_FrameIndex] );
			for ( UINT i = 0; i < m_VobDrawCount; ++i ) cmds[i].Draw.StartInstanceLocation = i;
		}
	} else {
		m_VobDrawCount = 0;
		m_VobOpaqueDrawCount = 0;
	}
	if ( m_VisPick->Recording() ) m_VisPick->RecordVobs();   // the VOB instance blocks the commands address
	// VOB submission shape for the ImGui stats panel.
	m_VobStats.Commands = m_VobDrawCount;
	m_VobStats.OpaqueCommands = m_VobOpaqueDrawCount;
	m_VobStats.CullVisuals = m_VobCullVisualCount;
	m_VobStats.GpuCullActive = m_GpuVobCullActive;
	m_VobStats.SceneActive = m_GpuSceneActive;
	m_VobStats.SceneCasters = m_ShadowMap.SceneCasters();
	m_VobStats.SceneInstances = m_GpuSceneActive ? m_GpuScene->SlotCount() : 0u;
	m_VobStats.SceneVisuals = m_GpuSceneActive ? m_GpuScene->VisualCount() : 0u;
	m_VobStats.SceneReadyVisuals = m_GpuSceneActive ? m_GpuScene->ReadyVisualCount() : 0u;
	m_VobStats.SceneTemplates = m_GpuSceneActive ? m_GpuScene->TemplateCount() : 0u;
	m_VobStats.SceneCpuVobs = m_GpuSceneActive ? static_cast<UINT>( m_GpuScene->CpuVobs().size() ) : 0u;
	{
		UINT inst = 0;
		for ( const FrameVobUpload& u : g_FrameVobUploads ) inst += u.numInstances;
		m_VobStats.Instances = inst;
	}
	// Build the skeletal + node-attachment command sets ONCE, resolving each material's full bindless index
	// set; the depth prepass ignores the extra two, so both skeletal passes submit over the same buffers.
	// This is the frame's last Gothic-touching skeletal work and runs WHILE the shadow recorders are going,
	// which is safe only because no recorder touches Gothic — they replay handles snapshotted on this thread.
	// Moving a Gothic read INTO a recorder would break that.
	BuildSkeletalDrawCommands();
	// Pose every skinned sub-mesh this frame's PrepareFrameSkeletals calls reserved, once, for all passes. After the
	// last of them (the point-light prepare above) and before the depth prepass, the first pass that draws them.
	DispatchSkinning();
	// Morph attachments (NPC heads, bow/crossbow draw meshes): fold this frame's blend shapes on the GPU into
	// each submesh's vertex buffer. Must precede the depth prepass, the first pass in SUBMISSION order that
	// draws one. No-op when the fold is inactive; UpdateMorphMeshVisual then deformed them on the CPU.
	// See D3D12MorphFold.cpp / MorphGpu.h.
	DispatchMorphFold();
	// ...and mirror the deformed vertices of any animated static vob into its VOB-arena range. Between the fold
	// (which produced them) and the depth prepass (the first pass here that draws out of the arena).
	RefreshDynamicVobArena();
	// Snow as geometry: built ahead of the prepass and the sun cascades that draw it, after UploadWetnessConstants
	if ( m_SnowShell ) m_SnowShell->Build();
    {
        DX_ZONE( m_CmdList.Get(), "Depth Prepass" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "Depth Prepass" );
        const D3D12GpuTimerScope prepassTimer( m_GpuTimers.get(), m_CmdList, "prepass" );
		// Swap the (write-masked-off) scene-color RTV the prepass used to bind for the two motion/normal
		// G-buffer targets, and clear velocity to its sentinel. The three prepass passes below then run their
		// *GBuf PSO variants and write real motion vectors + octahedral normals alongside the depth they were
		// already laying down. No-op when the feature is unavailable, in which case they keep their old
		// depth-only PSOs and the scene-color binding is left exactly as it was. See D3D12Motion.cpp.
		BeginMotionGBuffer();
        {
	        const D3D12GpuTimerScope worldTimer( m_GpuTimers.get(), m_CmdList, "world prepass" );
            DrawDepthPrepass();
			// Two-phase world: the clusters not drawn early, tested against the Hi-Z of what was.
			if ( m_GpuWorldTwoPhase ) {
				BuildHiZ();
				CullGpuWorldLate();
				DrawDepthPrepass( true );
			}
			if ( m_SnowShell && m_SnowShell->Active() ) {
				// DrawDepthPrepass's camera, so the lit pass can test the shell EQUAL
				const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
				XMFLOAT4X4 viewProj;
				XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &Engine::GAPI->GetProjectionMatrix() ), XMLoadFloat4x4( &viewM ) ) );
				m_SnowShell->DrawDepth( viewProj, GetMotionCbAddress() && MotionGBufferActive() );
			}
        }
		// GPU VOB culling (D3D12Cull.cpp) sits between the WORLD-MESH depth prepass and the VOB one, which is the
		// only spot where the depth buffer holds world geometry and nothing else: BuildHiZ min-reduces it into the
		// occlusion pyramid, then CullVobsGPU frustum+occlusion-tests every uploaded instance, compacts the
		// survivors and rewrites the instance counts in the arg buffer DrawVobDepthPrepass/DrawVobsInstanced
		// submit. No-ops (and both passes fall back to the CPU-written arg ring) when m_GpuVobCullActive is false.
		if ( m_GpuVobCullActive ) {
			const D3D12GpuTimerScope cullTimer( m_GpuTimers.get(), m_CmdList, "hiz+vob cull" );
			// The two-phase world left a Hi-Z of its early depth, which can only hide less than a fresh one.
			if ( !m_GpuWorldTwoPhase || !m_HiZInSrvState ) BuildHiZ();
			CullVobsGPU();
		}
	    {
		    const D3D12GpuTimerScope vobTimer( m_GpuTimers.get(), m_CmdList, "vob prepass" );
		    DrawVobDepthPrepass();
	    }
	    DrawSkeletalDepthPrepass();
		// Vegetation last in the prepass — after the GPU VOB cull, which must see world-mesh-only depth, and
		// after every other prepass writer, so the grass cards' alpha-tested fill is rejected early wherever
		// solid geometry already sits in front. Range-limited (kVegetationPrepassRange); its reason for being
		// here is RenderSSAO, which builds the AO mask out of exactly this depth.
		DrawVegetationDepthPrepass();
		// Back to the scene-color RT for the lit passes. The velocity and normal targets stay in RENDER_TARGET until
		// FillCameraVelocity flips them at the end of the frame; the visibility buffer becomes shader-read now.
		EndMotionGBuffer();
    }
	// With the visibility buffer the prepass wrote IDs instead of normals; rebuild them before AO and SSGI read them.
	m_VisGBuffer->Dispatch();
	// Get the prepass running while the CPU records the light cull, SSAO and sky IBL.
	FlushSceneIfGpuCaughtUp();
	// Forward+ tiled light cull: consume this frame's light buffer + the prepass depth to record which point
	// lights touch each 16x16 screen tile (bounded to real geometry on both the near and far side).
	DispatchLightCulling();
	// Screen-space AO: Intel XeGTAO when AoMode == AO_ASSAO, the simple depth-reconstructed SSAO otherwise.
	// Both run off the depth prepass laid down just above and write the AO mask the lit passes below sample
	// bindlessly via m_ActiveAOMaskSrvSlot. XeGTAO additionally takes its normals from the prepass' normal G-buffer.
	// No-op (mask stays white) when AoMode == AO_NONE or resources are unavailable.
	RenderSSAO();
	// Screen-space GI from the same prepass depth/normals and last frame's opaque scene; the lit passes add it.
	RenderSSGI();
	// Sky image-based lighting: rebuilds the indirect-light cubes (specular chain + irradiance) when Gothic's
	// sky state has moved, and publishes their bindless indices into the shadow CB the lit passes bind. Must
	// run after D3D12ShadowMap::Prepare (it reads its sun direction) and before the lit passes below. No-op on an unchanged
	// sky; the shaders fall back to the old flat ambient whenever the indices are the 0xFFFFFFFF sentinel.
	RenderSkyIBL();
	// Ray-traced sun / point-light shadow mask, from the prepass depth; builds the frame's ray-traced scene.
	TraceRtShadows();
	// Lights for ray hits, read by DDGI below and the RT water reflections later in the frame.
	GatherRtLights();
	// Ray-traced probe-volume GI; reuses (or builds) the frame's ray-traced scene.
	RenderDDGI();
	PrepareMetalReflections();   // after GatherRtLights, before the lit passes
	// SSAO and the RT trace leave the depth readable; the sky and lit passes below write it.
	TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_DEPTH_WRITE );

	// Part B1 (prepass -> G-buffer -> HiZ/VOB cull -> light cull -> SSAO -> sky IBL) must reach the queue ahead of
	// the shadow lists: [A][B1][shadows][B2]. Nothing in B1 reads what a shadow pass writes. If the shadow lists are
	// already recorded, or the GPU still has earlier work, B1 shares their ExecuteCommandLists (one drain, not two);
	// otherwise it goes out now so the GPU runs it during the join.
	if ( m_FrameOpen ) {
		const bool ownLists = m_ShadowRecordingPending || ( m_ShadowMap.IsPassReady() && m_ShadowMap.RecordedInJob() );
		m_SubmitMainWithShadows = ownLists && ( !MidFrameFlushesWanted()
			|| ( m_ShadowMap.CascadeJobsDone() && ShadowRecordJobsDone() ) || !GpuCaughtUp() );
		if ( !m_SubmitMainWithShadows ) FlushSceneIfGpuCaughtUp();
	}

	// Join the shadow recorders and slot their lists in between — the lit passes below are the first thing this
	// frame that samples the cascade map / point-shadow cubes. Also re-establishes the scene-color RT + depth.
	// No GPU timer zone around this: its begin would sit at the end of part B1 and its end at the start of B2,
	// which is only submitted after the CPU records the rest of the frame, so it measured GPU idle time (seconds
	// per frame under GBV). The shadow lists time themselves ("Sun Shadow Cascade", "Point Shadows", ...).
	FinishShadowPasses();
	// Snow as geometry: next frame's build reads this frame's rain map (D3D12SnowShell.h)
	if ( m_SnowShell ) m_SnowShell->AfterRainMap();
	// With MSAA the sky and the lit passes draw into the multisampled targets, over their own prepass (D3D12Msaa.cpp)
	const bool msaa = BeginMsaaPhase();
	// Sky geometry, now that the depth prepass has something for it to be rejected against. After
	// FinishShadowPasses because the fixed-function path inherits whatever OM state that re-established.
	DrawSky();
    m_ShadowMap.FinishReadState( m_CmdList );   // the lit passes are the cascade map's first readers
    {
        DX_ZONE( m_CmdList.Get(), "Lit Geometry Pass" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "Lit Geometry Pass" );
        const D3D12GpuTimerScope litTimer( m_GpuTimers.get(), m_CmdList, "lit" );
	    {
		    const D3D12GpuTimerScope worldTimer( m_GpuTimers.get(), m_CmdList, "lit world" );
		    DrawWorldMesh();
	    }
	    if ( m_SnowShell && m_SnowShell->Active() ) {
		    // DrawWorldMesh's camera: proj * view, world geometry is already in world space
		    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
		    XMFLOAT4X4 viewProj;
		    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &Engine::GAPI->GetProjectionMatrix() ), XMLoadFloat4x4( &viewM ) ) );
		    // With the visibility buffer the prepass wrote the sheet's IDs: the resolve shades it, else the forward draw
		    if ( !( m_SnowShell->WroteVis() && SceneVisResolve() && SceneVisResolve()->ResolveSnow( viewProj, m_SnowShell->GridSrv() ) ) )
			    m_SnowShell->Draw( viewProj );
	    }
	    {
		    DX_ZONE( m_CmdList.Get(), "Draw skeletal (color)" );
		    TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw skeletal (color)" );
		    DrawSkeletalColor();   // base meshes + node attachments, lit through the tile grid (both lists)
	    }
	    {
		    const D3D12GpuTimerScope vobTimer( m_GpuTimers.get(), m_CmdList, "vob lit" );
		    DrawVobsInstanced();
	    }
	    DrawVegetation();
    }
	if ( msaa ) EndMsaaPhase();

	// Opaque/alpha-test decals only; the blended ones are transparency-queue content.
	{
		// Collected once per frame: CollectTransparencyQueue below takes the blended ones from the same list.
		std::vector<zCVob*>& frameDecals = FrameDecals();
		frameDecals.clear();
		Engine::GAPI->GetVisibleDecalList( frameDecals );
		m_FrameDecalsReady = true;

		DX_ZONE( m_CmdList.Get(), "Draw decals (opaque)" );
		TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw decals (opaque)" );
		DrawDecalList( frameDecals, true );

		// Before water, fog and mist, so those cover a multiply decal exactly like the surface it lies on
		if ( Engine::GAPI->GetRendererState().RendererSettings.DrawParticleEffects ) {
			static std::vector<zCVob*> multiplyDecals;   // static to get around reallocations; emptied below
			for ( zCVob* vob : frameDecals ) {
				if ( static_cast<zCDecal*>( vob->GetVisual() )->IsMultiply() ) multiplyDecals.push_back( vob );
			}
			DrawDecalList( multiplyDecals, false );
			multiplyDecals.clear();
		}
	}
	// Footprints and actor probes (D3D12SnowTracks.h): after every opaque pass that reads the footprint map, so the
	// whole next frame (prepass, tessellation, lit, resolves) sees the same map; after the rain map of this frame.
	if ( m_SnowTracks ) m_SnowTracks->Record( Engine::GAPI->GetRendererState().RendererSettings );
	// Only the opaque passes above shade the surface the shadow mask was traced for
	m_RtShadowMaskSlot = UINT_MAX;
	// Opaque scene done: hand it to the GPU while the CPU records water, fog and transparency.
	FlushSceneIfGpuCaughtUp();

	// Opaque scene is now final (world/skeletal/VOBs/vegetation/opaque decals) — snapshot it for NEXT frame's
	// SSR march before water/transparents draw over it. See D3D12Ssr.cpp.
	DrawWaterVisibility();   // visible water asks the snapshot's GPU gate for it
	CaptureSsrOpaqueHistory();

	// Low clouds are marched before water, which reflects them, and blended in after the fog.
	GenerateLowClouds();
	GenerateFogZones();

	// Water stays out of the queue: it samples the scene behind it, so it cannot be re-ordered freely.
	DrawWaterSurfaces();

	// Height fog + god rays BEFORE anything that blends (D3D11's order): fogging afterwards used the depth
	// behind a transparent surface. Its own graph because it runs mid-scene; arena ranges are name-keyed.
	{
		D3D12RenderGraph fogGraph( &m_AliasArena );
		RenderFogAndGodRays( fogGraph );
		AddLowCloudCompositePass( fogGraph );
		AddFogZoneCompositePass( fogGraph );
		fogGraph.Compile();
		fogGraph.Execute( m_CmdList );
	}
	// Everything else that blends, in ONE back-to-front pass: world transparency surfaces, blended instanced
	// VOBs, ghosts, blended decals, quad marks and poly strips. CPU only; before the capture, which it decides.
	// Must run every frame - it drains the per-kind lists.
	CollectTransparencyQueue();
	CollectParticleEffects();   // after the queue: poly strips it adds join the next frame's

	// Without fog the opaque snapshot above is the backdrop, unless nothing needed it this frame. Only additive
	// draws read it; frames without one skip the full-screen copy (GpuDebug::TransparencyBackdropSkip).
	// Reflective blended surfaces (frozen lakes) march the backdrop and its depth, so both are copied when one draws
	m_FrameTransparentReflections = TransparentReflectionsActive();
	const bool backdropSkip = GpuDebug::TransparencyBackdropSkip();
	const BackdropReaders backdropReaders = CountBackdropReaders();
	const bool backdrop = ( ( m_TransparencyFogActive || !m_OpaqueSceneCapturedThisFrame )
		&& ( !backdropSkip || backdropReaders.Any() ) ) || m_FrameTransparentReflections;
	LogBackdropDecision( backdropReaders, backdropSkip, backdrop );
	// Particles only read behind their own quads
	const D3D12_RECT* backdropArea = backdropSkip && backdropReaders.OnlyParticles() ? &m_ParticleAddRect : nullptr;
	const UINT backdropSlot = backdrop ? CaptureTransparencyBackdrop( m_FrameTransparentReflections, backdropArea ) : UINT_MAX;
	PickSsprPlane();
	PrepareTransparencyFrame( backdropSlot, backdrop );
	RenderSspr( backdropSlot );
	// Fog leaves the depth readable; Gothic's transparency state machine can write it again.
	TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	BindSceneColorTarget();   // the fog composite and the backdrop copy leave no DSV bound
	FlushSceneIfGpuCaughtUp();

	// The queue collected above draws after the fog pass; these fog themselves.
	DrawAlphaRims();
	
    // Billboarded PFX, depth-tested but not depth-writing. Not queue content yet, same as D3D11.
	{
		DX_ZONE( m_CmdList.Get(), "Draw particles" );
		TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw particles" );
		DrawParticleEffects();
	}
    
	UploadRtSunConstants();
	DrawTransparencyQueue();
	// After the transparents: their sun rays read the scene's buffers
	if ( m_RayTracing ) m_RayTracing->EndFrame();

	// Rain/snow (D3D12 rain parity, step 2): unlit placeholder billboards, always "wet" — see
	// DrawRainParticles. Same late-transparency slot D3D11 draws rain in.
	{
		DX_ZONE( m_CmdList.Get(), "Draw rain" );
		TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw rain" );
		DrawRainParticles();
	}
	FlushSceneIfGpuCaughtUp();

	// Clear the per-visual instance lists so next frame's CollectVisibleVobs starts fresh (mirrors D3D11).
	// Done here (not in DrawVobsInstanced) so it runs even when DrawVOBs is off and that pass early-outs.
	for ( auto const& [visualPtr, visual] : Engine::GAPI->GetStaticMeshVisuals() ) {
		if ( visual ) {
            visual->StartNewFrame();
		}
	}

	// Motion-vector history: snapshot every drawn vob's world matrix and every animated skeletal's bone pose so
	// NEXT frame's G-buffer prepass has a previous transform to reproject through, and roll this frame's camera
	// into m_PrevViewProjUnjittered. Mirrors D3D11GraphicsEngine::StoreVobPreviousTransforms, which D3D11 calls
	// from its renderer's frame end. MUST come after every pass that consumed the PREVIOUS values (the prepass,
	// far above) and after the collection lists are final. See D3D12Motion.cpp.
	StoreVobPreviousTransforms();

	// Camera-only motion vectors for every pixel the depth prepass never covered — sky, water, decals, the
	// blended VOBs and the particle passes. Deliberately here: this is the first point at which the depth
	// buffer is COMPLETE, and the fill reconstructs world positions from it. Only touches pixels still holding
	// the clear sentinel, so the true per-object velocities the prepass wrote are left alone. See D3D12Motion.cpp.
	FillCameraVelocity();
	m_VisPick->Dispatch();   // editor picking: the visibility buffer and the depth are final here
	m_VisOutline->Dispatch();   // the editor's selection outline: which pixels are the selected and hovered objects

	// --- Post-FX tail, issued through D3D12RenderGraph. --------------------------------------------------
	// First live-frame use of the render-graph infrastructure (D3D12RenderGraph.h / D3D12AliasedTextureArena.h)
	// — previously landed but never called. DELIBERATELY control-flow only for this increment: every pass
	// below declares no Read/Write, so Compile()'s dead-pass elimination never triggers (a pass with no
	// declared writes always executes) and every one of these still runs unconditionally, in the same
	// order, exactly like the flat call sequence this replaces. Each function keeps managing its own
	// resources and barriers internally, completely unchanged — see the per-function doc comments in
	// D3D12Fog.cpp/D3D12Taa.cpp/D3D12DoF.cpp/D3D12PostFX.cpp/D3D12Fsr.cpp/D3D12Underwater.cpp for what
	// each one reads/writes. The payoff here is purely structural: named, GPU-marker-tagged (PIX/RenderDoc)
	// and Tracy-zoned passes instead of a flat call list, ahead of a follow-up that teaches individual
	// passes to expose their resources as graph handles — that is what would let Compile() actually
	// alias/reorder them, the same way a Forward+ shadow-mask/AO-mask scratch texture eventually will.
	D3D12RenderGraph postFxGraph( &m_AliasArena );

	// Height fog + god rays ran mid-scene (after water), see above.

	// Debug/editor lines, INSIDE the scene rather than over the finished LDR image (D3D11's slot): drawing
	// them at native size afterwards would need a native-res copy of the scene depth for the world-space list
	// to test against. They end up as soft as the rest of the scene when downscaling — fine for a diagnostic
	// overlay. Both calls also CLEAR their cache, which is what keeps the line lists from growing. The pass's
	// own DXMarker/Tracy zone (added by D3D12RenderGraph::Execute) replaces what used to be a manual DX_ZONE/
	// TracyD3D12ZoneCGX pair here.
	postFxGraph.AddPass( RG_PASS_NAME( "Debug Lines" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) {
			m_LineRenderer->Flush();
			m_LineRenderer->FlushScreenSpace();
			};
		} );

	// Bloom (P2.11, opt-in via EnableBloom): must run before the tonemap resolve below, while the scene is still
	// linear HDR — additively blending a mip pyramid of the scene's own bright pixels back onto itself.
	// Temporal AA, on the finished LINEAR HDR scene: after the fog/god-ray composition (those are part of the
	// scene and belong inside the temporal accumulation) and BEFORE bloom + luminance adaptation (blooming or
	// auto-exposing an aliased frame makes the flicker TAA exists to remove worse). The resolve writes the
	// scene colour back in place, so nothing below needs to know it ran. No-op unless AA_TAA.
	postFxGraph.AddPass( RG_PASS_NAME( "TAA" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { RenderTAA(); };
		} );

	// Depth of field, on the resolved LINEAR HDR scene: D3D11 runs it as the first pass of its "Post-processing
	// B" block, i.e. after the upscale/TAA stage and before bloom. Blurring before bloom is what makes an
	// out-of-focus highlight bloom as the disc it has become rather than as the point it was; being after TAA
	// keeps a moving focus point from smearing through the temporal history. No-op unless EnableDoF.
	RenderDepthOfField( postFxGraph );

	postFxGraph.AddPass( RG_PASS_NAME( "Bloom" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { RenderBloom(); };
		} );
	postFxGraph.AddPass( RG_PASS_NAME( "Luminance Adapt" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { RenderLuminanceAdapt(); };
		} );

	RecordDisplayResolve( postFxGraph, true );

	// Developer view of the motion-vector / normal G-buffer, over the finished image (before Gothic's 2D UI and
	// the ImGui overlay composite, so both stay readable on top of it). No-op unless one of the shared
	// DebugSettings.TAA.Display* flags is on. This is currently the ONLY consumer of either target — TAA, FSR3
	// and XeGTAO are still to come — and therefore the only way to verify this whole feature on the GPU.
	// The editor's selection outline, on the finished image under the 2D UI and ImGui.
	postFxGraph.AddPass( RG_PASS_NAME( "Editor Outline" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { m_VisOutline->DrawOverlay(); };
		} );

	postFxGraph.AddPass( RG_PASS_NAME( "Motion Debug Overlay" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& ) { RenderMotionDebugOverlay(); };
		} );

	postFxGraph.Compile();
	postFxGraph.Execute( m_CmdList );
	// Gothic's UI phase (item previews) and the next frame's clear expect a writable depth buffer.
	TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_DEPTH_WRITE );

	// The 3D frame is final; Gothic's UI and game code run before Present, so let the GPU start on it now.
	if ( m_FrameOpen && MidFrameFlushesWanted() && GpuCaughtUp() ) {
		SubmitRecordedCommandsAndReopen();
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv = GetDisplayRtv();
		m_CmdList->OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
		m_ColorTargetIsHDR = false;
	}

	// (Debug/editor lines used to be flushed here; see the call site above RenderTAA.)

	// Do any remaining dx12 stuff BEFORE setting PresentPending

	m_PresentPending = true;
	m_WorldImageReady = m_FrameOpen;   // the scene targets hold this image until ExpireWorldImage drops it
	++m_WorldDraws;
    Engine::GAPI->GetRendererState().RendererInfo.RenderStage = RenderStage::STAGE_DRAW_UNKNOWN;

    // ...and back to native size for the 2D/UI phase, which draws onto the already-upscaled display target.
    SetViewport( ViewportInfo( 0, 0, m_BackbufferResolution.x, m_BackbufferResolution.y ) );
    UpdateZEngineViewport();

	// After this point, we hand over to Gothics UI rendering (inventory item previews render via
	// DrawVobSingle, called straight from Gothic's own zCWorld::Render hook during this phase).

	return XR_SUCCESS;
}


XRESULT D3D12GraphicsEngine::PrepareSky() {
	// The half of the sky that is NOT geometry: the fog-color fill and Gothic's atmosphere solve. Stays at the
	// original DrawSky slot because later passes read what RenderSky() computes (RenderSkyIBL's sun direction,
	// the wetness/fog constants). Only the sky's draws moved; see DrawSky.
	m_SkyGeometryPending = false;
	if ( !m_FrameOpen ) return XR_SUCCESS;
	DX_ZONE( m_CmdList.Get(), "Prepare sky" );
	TracyD3D12ZoneCGX( m_CmdList.Get(), "Prepare sky" );

	// Base fallback fill: Gothic's current sky/fog color (see GetSceneFogColorXM — tracks time of day when
	// AtmosphericScattering is off, matching D3D11's own background-clear formula). Runs first so a gap in
	// the real sky draw below still leaves the horizon dissolving into the geometry's per-pixel distance fog
	// instead of showing the frame's black clear.
	XMFLOAT3 fc;
	XMStoreFloat3( &fc, GetSceneFogColorXM() );

	// The HDR scene target is LINEAR (the lit passes sRGB-decode their albedo + linearize FogColor), so the sky
	// fill must be linear too — otherwise the tonemap (ACES + sRGB-encode) would double-process the sky/fog and it
	// wouldn't match the geometry's distance-fog fade. sRGB->linear each channel on the CPU before clearing.
	auto srgbToLinear = []( float c ) { return c <= 0.04045f ? c / 12.92f : std::pow( (c + 0.055f) / 1.055f, 2.4f ); };
	const float clear[4] = { srgbToLinear( fc.x ), srgbToLinear( fc.y ), srgbToLinear( fc.z ), 1.0f };
	m_CmdList->ClearRenderTargetView( m_SceneColorRtv, clear, 0, nullptr );
	std::copy( std::begin( clear ), std::end( clear ), m_SceneFill );

	Engine::GAPI->GetSky()->RenderSky(); // does not render, but calculates atmosphere data (AC_LightPos etc.)

	// Indoor levels have no sky at all (ZenGin uses a zCSkyControler_Indoor there, which draws nothing).
	// The clear above already turned black via GetSceneFogColorXM; drawing the atmosphere dome or handing
	// off to the outdoor controller's RenderSkyPre would paint daylight over it. RenderSky() still ran, so
	// the atmosphere constants other passes read stay current.
	m_SkyGeometryPending = !Engine::GAPI->IsIndoorWorld();
	return XR_SUCCESS;
}

XRESULT D3D12GraphicsEngine::DrawSky() {
	// The sky's GEOMETRY, submitted AFTER the opaque depth prepass. The sky is pinned to the reversed-Z far
	// plane and tests GREATER_EQUAL with depth writes off, so with opaque depth already down every sky fragment
	// behind geometry is rejected before shading (drawn first it cost 5.4M PS invocations at 2.6x overdraw).
	// Nothing between the two positions reads scene color, so PrepareSky's fill still lands first.
	if ( !m_FrameOpen || !m_SkyGeometryPending ) return XR_SUCCESS;
	DX_ZONE( m_CmdList.Get(), "Draw sky" );
	TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw sky" );

	GothicRendererState& rs = Engine::GAPI->GetRendererState();

	// Procedural atmospheric-scattering sky dome (D3D12Sky.cpp) — one indexed draw instead of the ~5-15
	// fixed-function draws RenderSkyPre() issues below, each paying a full state resolve on its way back
	// through MyDirect3DDevice7. Returns false having submitted nothing if the PSO or the dome mesh isn't
	// there, so we fall through to the fixed-function sky rather than show an empty one.
	//
	// Do NOT replace the fallback with a plain `return`: the fill above has no time-of-day term, so the sky
	// would shine light-blue at night whenever the dome cannot draw.
	if ( rs.RendererSettings.AtmosphericScattering && DrawAtmosphereSkyDome() ) {
		// The magic barrier (dome + lightning) is drawn by a derived sky controller's RenderSkyPre override -
		// vanilla oCWorld installs an oCSkyControler_Barrier in every world of both games. Called through the
		// vtable so a mod's own controller gets its override; hardcoding G1's 0x632140 would also read
		// `barrier` one dword past the end of a plain zCSkyControler_Outdoor.
		if ( zCSkyController_Outdoor* skyCtrl = Engine::GAPI->GetLoadedWorldInfo()->MainWorld->GetSkyControllerOutdoor();
			skyCtrl && skyCtrl->HasDerivedRenderSkyPre() && skyCtrl->WantsBarrierRender() ) {
			// Required: STAGE_DRAW_SKY picks the FORCE_MAX_Z vertex shaders for Gothic's XYZRHW sky draws and
			// ignores its D3DRENDERSTATE_ZENABLE writes. Without it the sky keeps its screen-space Z, which
			// under reversed-Z lands in front of the whole scene.
			const RenderStage oldBarrierStage = rs.RendererInfo.RenderStage;
			rs.RendererInfo.RenderStage = STAGE_DRAW_SKY;
			rs.DepthState.DepthBufferEnabled = true;
			rs.DepthState.DepthWriteEnabled = false;
			rs.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_GREATER_EQUAL;
			rs.DepthState.SetDirty();
			rs.RasterizerState.SetDefault();
			rs.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_BACK;
			rs.RasterizerState.SetDirty();

			// The override renders the stock sky before the barrier; drop that half so it doesn't paint
			// over the dome we just rendered. The barrier's own draws still go through.
			{
				zCSkyController_Outdoor::ScopedBarrierRender barrierScope;
				skyCtrl->RenderSkyPre();
			}
			rs.RendererInfo.RenderStage = oldBarrierStage;

			// The engine breaks the far plane on its way through; restore it as D3D11's DrawSky does.
			Engine::GAPI->SetFarPlane( rs.RendererSettings.SectionDrawRadius * WORLD_SECTION_SIZE );
		}
		return XR_SUCCESS;
	}

	// Fixed-function sky path: hand off to Gothic's own zCSkyController_Outdoor::RenderSkyPre(), same as
	// D3D11GraphicsEngine::DrawSky. Its D3DFVF_XYZRHW_DIF_T1 draws come back through MyDirect3DDevice7 ->
	// DrawPrimitive/DrawPrimitiveVB -> DrawVertexArray/DrawVertexBufferFF (backend-neutral already), which
	// reads RenderStage == STAGE_DRAW_SKY to pick the HDR RTV format, real backface culling, and the
	// FORCE_MAX_Z vertex-shader variant that pins the sky to the reversed-Z far plane.
	const RenderStage oldStage = rs.RendererInfo.RenderStage;
	rs.RendererInfo.RenderStage = STAGE_DRAW_SKY;

	rs.DepthState.DepthBufferEnabled = true;
	rs.DepthState.DepthWriteEnabled = false;   // sky never occludes; only shows where nothing else drew
	rs.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_GREATER_EQUAL;
	rs.DepthState.SetDirty();

	rs.RasterizerState.SetDefault();
	rs.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_BACK;
	rs.RasterizerState.SetDirty();

	Engine::GAPI->GetLoadedWorldInfo()->MainWorld->GetSkyControllerOutdoor()->RenderSkyPre();

    // Fix FarPlane after engine breaks it.
    Engine::GAPI->SetFarPlane(
            Engine::GAPI->GetRendererState().RendererSettings.SectionDrawRadius *
            WORLD_SECTION_SIZE );

	rs.RendererInfo.RenderStage = oldStage;
	return XR_SUCCESS;
}


/** Draw-only: every world pass takes its per-draw data from the WORLD_CMD stream (the DECIDED note in
    Shaders/D3D12/include/WorldCmdStream.hlsl), so the signature needs no root signature. */
bool D3D12GraphicsEngine::CreateWorldIndirectSignature() {
    D3D12_INDIRECT_ARGUMENT_DESC drawOnly = {};
    drawOnly.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.ByteStride = sizeof( WorldDrawCommand );   // 40 B, read from offsetof( WorldDrawCommand, Draw )
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &drawOnly;
    if ( FAILED( m_Rhi->CreateCommandSignature( &desc, nullptr, m_WorldCmdSig.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: failed to create the world command signature." );
        return false;
    }
    return true;
}


bool D3D12GraphicsEngine::CreateWorldIndirect() {
	// Command signature + per-frame UPLOAD arg ring for the GPU-driven world mesh (P2.11). One command sets the
	// b6 material bindless indices (3 root constants @ param 10 of m_Pipelines.World.RootSig) then issues a DrawIndexed. Both
	// the depth prepass and the color pass ExecuteIndirect over the SAME per-frame buffer (identical opaque draw
	// set — water peeled at build time). The arg buffer is UPLOAD (permanently GENERIC_READ, which INCLUDES
	// INDIRECT_ARGUMENT), rebuilt each frame by BuildWorldDrawCommands — no DEFAULT-heap copy needed.
	Rhi::Device* device = m_Rhi.Get();
	if ( !device || !m_Pipelines.World.RootSig ) return false;

	if ( !CreateWorldIndirectSignature() ) return false;

	D3D12MA::ALLOCATION_DESC upload = {};
	upload.HeapType = DefaultUploadHeapType;

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>( kMaxWorldDrawCommands ) * sizeof( WorldDrawCommand );
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( FAILED( CreateGpuReadRing( bd, m_WorldDrawArgs[i], GpuRing::DrawArgs ) ) )
            return false;
        m_WorldDrawArgs[i]->SetName( L"WorldDrawArgsRing" );
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        if ( FAILED( m_WorldDrawArgs[i]->Map( 0, &noRead, &mapped ) ) ) return false;
        m_WorldDrawArgsPtr[i] = static_cast<uint8_t*>( mapped );
        m_WorldDrawArgsGpu[i] = m_WorldDrawArgs[i]->GetGPUVirtualAddress();
    }
    
    
    // Same command signature + same buffer layout serves the CSM cascades, one arg ring per (cascade x frame).
    return m_ShadowMap.CreateWorldArgRings( bd );
}


namespace {
    // Matches D3D11GraphicsEngine::DEFAULT_NOISE_NORMALMAP_STRENGTH — the weak perturb strength used when the
    // rain-distortion texture stands in for a missing normalmap (see BuildWorldDrawCommands' wet-ground fallback).
    constexpr float kWetDistortionNormalStrength = 0.10f;

    // The bindless ORM SRV index (MatOrmIndex, b6) has room to spare — the SRV heap is sized for tens of
    // thousands of descriptors (doctrine: ~64k), far under the 30 bits reserved here. The top 2 bits piggyback
    // the FxMap's channel layout (MyDirectDrawSurface7::AvailableMaterials) so the PS knows which channels of
    // the single bound texture are meaningful, instead of always assuming a full _ORM.DDS (R=AO,G=Rough,B=Metal).
    // Mirrored by SampleOrm() in Shaders/D3D12/include/PBRLighting.hlsl — keep the two in sync.
    constexpr uint32_t kOrmFormatShift = 30;
    constexpr uint32_t kOrmIndexMask   = 0x0FFFFFFFu;   // 268 million slots — nowhere near the real heap size

    // Bits 28-29: backlit vegetation class for PBRLighting.hlsl (1 = leaf foliage, 2 = thin two-sided plant).
    constexpr uint32_t kOrmBacklitShift = 28;
    constexpr uint32_t kBacklitFoliage  = 1u << kOrmBacklitShift;
    constexpr uint32_t kBacklitThin     = 2u << kOrmBacklitShift;

    /** Grass groups, bushes and crops whose cards are lit alike from both sides (MarcoMarwin's list). */
    bool IsThinTwoSidedPlant( const std::string& visualName ) {
        static constexpr std::string_view kPrefixes[] = {
            "NW_NATURE_GRASSGROUP", "OW_NATURE_BUSH_02", "OW_NATURE_BUSH_03", "NW_NATURE_PLANT_03",
            "NW_KORN", "OW_GRASS_WINTER", "NW_NATURE_WATERGRASS_56P",
        };
        const size_t slash = visualName.find_last_of( "\\/" );
        const std::string_view stem = slash == std::string::npos
            ? std::string_view( visualName ) : std::string_view( visualName ).substr( slash + 1 );
        for ( std::string_view prefix : kPrefixes ) {
            if ( stem.size() >= prefix.size() && _strnicmp( stem.data(), prefix.data(), prefix.size() ) == 0 )
                return true;
        }
        return false;
    }

    // Packs an SRV heap slot with the FxMap's channel layout for the D3D12 PS to unpack (see kOrmFormatShift).
    // EAdditionalMaterial::None/Specular (no _FX loaded, or the legacy D3D11-only _FX.dds) fall through to format
    // 0 (ORM) — correct because the default ORM textures are themselves laid out as full AO/Rough/Metal.
    uint32_t EncodeOrmSlot( uint32_t srvSlot, EAdditionalMaterial availableMat ) {
        uint32_t fmt = 0;   // ORM: r=AO g=Roughness b=Metallic (also the default-texture / no-_FX case)
        switch ( availableMat ) {
            case EAdditionalMaterial::AoRoughness: fmt = 1; break;   // _OR.DDS:    r=AO g=Roughness, metal defaults to 0
            case EAdditionalMaterial::Roughness:   fmt = 2; break;   // _R.DDS:     r=Roughness only, AO defaults to 1, metal to 0
            default: break;
        }
        return ( fmt << kOrmFormatShift ) | ( srvSlot & kOrmIndexMask );
    }
}

MaterialFx::TextureSlots D3D12GraphicsEngine::ResolveMaterialFxTexture( zCTexture* tex ) const {
    MaterialFx::TextureSlots slots;
    ResidentTexture r;
    if ( !ResolveResidentTexture( tex, true, r ) ) return slots;
    D3D12Texture* d = D3D12Texture::From( r.Diffuse );
    if ( !d || !d->HasSRV() || d->GetSrvSlot() > MaterialFx::kDiffuseSlotMask ) return slots;
    slots.Diffuse = d->GetSrvSlot();
    if ( r.Normal ) { D3D12Texture* n = D3D12Texture::From( r.Normal ); if ( n->HasSRV() ) slots.Normal = n->GetSrvSlot(); }
    slots.Orm = GetDefaultOrmSrvSlot();
    if ( r.Fx ) { D3D12Texture* f = D3D12Texture::From( r.Fx ); if ( f->HasSRV() ) slots.Orm = EncodeOrmSlot( f->GetSrvSlot(), static_cast<EAdditionalMaterial>( r.FxMaterial ) ); }
    return slots;
}

UINT D3D12GraphicsEngine::DefaultOrmSlotFor( const MaterialInfo* info ) const {
    if ( info && info->buffer.Roughness >= 0.0f ) {
        const auto& t = m_DefaultOrmTextures[DefaultRoughness::StepFor( info->buffer.Roughness )];
        if ( t && t->HasSRV() ) return t->GetSrvSlot();
    }
    return GetDefaultOrmSrvSlot();
}

D3D12GraphicsEngine::VobMaterial D3D12GraphicsEngine::ResolveVobMaterial( const MeshKey& key, const std::string& visualName,
    bool cacheIn, bool resolveMaps ) const {
    VobMaterial m{ m_BlackTexture->GetSrvSlot(), 0xFFFFFFFFu, DefaultOrmSlotFor( key.Info ), true, false, false };
    zCTexture* tex = key.Material->GetAniTexture();
    // cacheIn=false: a pure read, safe on a worker thread (CacheIn mutates Gothic's resource manager).
    if ( ResidentTexture r; ResolveResidentTexture( tex, cacheIn, r ) ) {
        if ( D3D12Texture* d = D3D12Texture::From( r.Diffuse ); d->HasSRV() ) m.Diffuse = d->GetSrvSlot();
        if ( resolveMaps ) {
            if ( r.Normal ) { D3D12Texture* d = D3D12Texture::From( r.Normal ); if ( d->HasSRV() ) m.Normal = d->GetSrvSlot(); }
            if ( r.Fx )     { D3D12Texture* d = D3D12Texture::From( r.Fx ); if ( d->HasSRV() ) m.Orm = EncodeOrmSlot( d->GetSrvSlot(), static_cast<EAdditionalMaterial>( r.FxMaterial ) ); }
        }
    }
    // Resident means an SRV to sample, not just "cached in": the black fallback is no texture at all.
    m.TextureReady = !tex || m.Diffuse != m_BlackTexture->GetSrvSlot();
    const int alphaFunc = key.Material ? key.Material->GetAlphaFunc() : zMAT_ALPHA_FUNC_NONE;
    m.Blended = alphaFunc == zMAT_ALPHA_FUNC_BLEND || alphaFunc == zMAT_ALPHA_FUNC_ADD;
    m.AlphaTested = ( tex && TextureHeaders::HasAlpha( tex ) ) || ( key.Material && key.Material->HasAlphaTest() );
    if ( m.AlphaTested )
        m.Orm |= IsThinTwoSidedPlant( visualName ) ? kBacklitThin : kBacklitFoliage;
    m.Diffuse = PackMaterialFx( m.Diffuse, key.Material );
    return m;
}

namespace {
    /** The main view of the GPU world: Gothic's own camera frustum, which the CPU path tests meshes against
        (BuildWorldDrawCommands' playerFrustum). */
    D3D12GpuWorld::View GpuWorldMainView( D3D12GpuWorld::Phase phase, bool cones ) {
        D3D12GpuWorld::View view{};
        view.Active = true;
        view.MainPhase = phase;
        view.Cones = cones;
        view.ConeEye = Engine::GAPI->GetCameraPosition();
        if ( auto cam = Engine::GAPI->GetWorldCamera() ) {
            const XMMATRIX viewProj = XMMatrixMultiply( XMMatrixTranspose( XMLoadFloat4x4( &cam->trafoView ) ),
                XMLoadFloat4x4( &cam->trafoProjection ) );
            XMStoreFloat4x4( &view.CullViewProj, XMMatrixTranspose( viewProj ) );
        } else {
            view.NoFrustum = true;
        }
        return view;
    }
}

void D3D12GraphicsEngine::CullGpuWorldMain() {
    const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
    m_GpuWorldTwoPhase = rs.GpuWorldOcclusion && m_HiZReady && m_DepthSrvSlot != UINT_MAX
        && m_Pipelines.Cull.HiZCopyPSO && m_Pipelines.Cull.HiZReducePSO && m_Pipelines.Cull.HiZRootSig;
    // Displaced surfaces can turn front faces around, so no cones while tessellating.
    m_GpuWorldCones = rs.GpuWorldConeCulling && !m_WorldTessActive;
    const D3D12GpuWorld::View view = GpuWorldMainView(
        m_GpuWorldTwoPhase ? D3D12GpuWorld::Phase::Early : D3D12GpuWorld::Phase::Single, m_GpuWorldCones );
    // On failure nothing draws the world this frame: its CPU command set was never built.
    m_GpuWorldActive = m_GpuWorld->Cull( m_CmdList, &view, D3D12GpuWorld::kViewMain, 1 );
    m_GpuWorldTwoPhase = m_GpuWorldTwoPhase && m_GpuWorldActive;
}

void D3D12GraphicsEngine::CullGpuWorldLate() {
    D3D12GpuWorld::View view = GpuWorldMainView( D3D12GpuWorld::Phase::Late, m_GpuWorldCones );
    // The same matrices the prepass drew with, so the Hi-Z and the boxes agree.
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMStoreFloat4x4( &view.HiZViewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );
    const bool hiz = m_HiZInSrvState && m_HiZSrvSlot != UINT_MAX;
    view.HiZIndex = hiz ? m_HiZSrvSlot : 0u;
    view.HiZWidth = m_HiZWidth;
    view.HiZHeight = m_HiZHeight;
    view.HiZMipCount = hiz ? m_HiZMipCount : 0u;   // without a pyramid the late phase draws everything not drawn early
    if ( !m_GpuWorld->Cull( m_CmdList, &view, D3D12GpuWorld::kViewMainLate, 1 ) ) {
        Logging::Wrn( "D3D12: the GPU world's late cull failed; two-phase culling stays off." );
        m_GpuWorldTwoPhase = false;
    }
}

D3D12GraphicsEngine::WorldMaterial D3D12GraphicsEngine::ResolveWorldMaterial(const MeshKey& key, bool cacheIn ) const {
    // normal 0xFFFFFFFF = none (the PS skips the perturb), ORM = the 1x1 default when the material has no _FX.
    WorldMaterial m{ 0xFFFFFFFFu, DefaultOrmSlotFor( key.Info ), m_BlackTexture->GetSrvSlot(),
        key.Info ? key.Info->buffer.NormalmapStrength : 1.0f, false, true };
    zCTexture* tex = key.Material->GetAniTexture();
    // Requesting also loads the normal/ORM side textures; cacheIn=false only reads the state.
    const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
    const bool pom = rs.HeightMapPom && rs.HeightMapShading;
    bool heightPom = false;
    if ( ResidentTexture r; ResolveResidentTexture( tex, cacheIn, r ) ) {
        heightPom = pom && r.Height != nullptr;
        { D3D12Texture* d = D3D12Texture::From( r.Diffuse ); if ( d->HasSRV() ) m.Diffuse = d->GetSrvSlot(); }
        if ( r.Normal ) { D3D12Texture* d = D3D12Texture::From( r.Normal ); if ( d->HasSRV() ) m.Normal = d->GetSrvSlot(); }
        if ( r.Fx )     { D3D12Texture* d = D3D12Texture::From( r.Fx ); if ( d->HasSRV() ) m.Orm = EncodeOrmSlot( d->GetSrvSlot(), static_cast<EAdditionalMaterial>( r.FxMaterial ) ); }
    }
    // Resident means an SRV to sample, not just "cached in": the black fallback is no texture at all.
    m.TextureReady = !tex || m.Diffuse != m_BlackTexture->GetSrvSlot();
    // Same predicate D3D11 uses to pick between PS_DiffuseAlphaTestShadows and no pixel shader at all in its
    // Z-prepass / shadow batch loop (D3D11GraphicsEngine.cpp, `batch.NeedAlpha`).
    m.AlphaTested = ( tex && TextureHeaders::HasAlpha( tex ) ) || key.Material->HasAlphaTest();
    if ( m.AlphaTested ) m.Orm |= kBacklitFoliage;
    // Waving materials take the per-material depth run too, never a merged command: their VS reads b6
    m.AlphaTested |= MaterialFx::HasVertexMotion( key.Material );
    // POM discards/offsets UVs in the prepass PS, so height materials need the per-material PS run
    m.AlphaTested |= heightPom;
    m.Diffuse = PackMaterialFx( m.Diffuse, key.Material );
    return m;
}

void D3D12GraphicsEngine::WetNormalFallback( uint32_t& slot, float& strength ) const {
    // Mirrors D3D11GraphicsEngine::BindTextureNRFX: a material with no normalmap still gets a wet look while it
    // rains, perturbed by the distortion noise at a much weaker strength than a real normalmap.
    slot = UINT32_MAX;
    strength = kWetDistortionNormalStrength;
    if ( m_DistortionTexture && m_DistortionTexture->HasSRV() && Engine::GAPI->GetSceneWetness() > 1e-6f )
        slot = m_DistortionTexture->GetSrvSlot();
}

UINT D3D12GraphicsEngine::CoalesceWorldDepthCommands(
    std::vector<WorldDrawCommand>& opaque, WorldDrawCommand* out, UINT outCapacity ) {
    // Draw-call merge for the depth-only world submits. Every command indexes the SAME wrapped world VB/IB,
    // so two commands with adjacent index ranges become one DrawIndexed. Only EXACTLY adjacent ranges merge:
    // bridging a gap would re-lay depth for geometry the color pass peeled out (water, portals, blended) or
    // frustum-culled, punching holes in the scene.
    if ( opaque.empty() || !out || outCapacity == 0 ) return 0;

    std::sort( opaque.begin(), opaque.end(),
        []( const WorldDrawCommand& a, const WorldDrawCommand& b ) {
            return a.Draw.StartIndexLocation < b.Draw.StartIndexLocation;
        } );

    // The surviving command keeps the first constituent's b6 material constants. Nothing on a depth-only PSO
    // reads them, but they stay a valid bindless slot rather than a stale ring value.
    UINT n = 0;
    WorldDrawCommand run = opaque[0];
    for ( size_t i = 1; i < opaque.size(); ++i ) {
        const WorldDrawCommand& c = opaque[i];
        if ( c.Draw.StartIndexLocation == run.Draw.StartIndexLocation + run.Draw.IndexCountPerInstance ) {
            run.Draw.IndexCountPerInstance += c.Draw.IndexCountPerInstance;
            continue;
        }
        if ( n >= outCapacity ) return 0;   // no tail room — caller falls back to the per-material prefix
        out[n++] = run;
        run = c;
    }
    if ( n >= outCapacity ) return 0;
    out[n++] = run;
    return n;
}


void D3D12GraphicsEngine::BuildWorldDrawCommands() {
    // Build this frame's world-mesh ExecuteIndirect command set ONCE (P2.11): frustum-collect the visible sections,
    // then per non-water material append { bindless material indices, DrawIndexedArguments (its index range into
    // the shared world VB/IB) }. Water is peeled here into g_FrameWaterSurfaces (drawn later, alpha-blended). Both
    // world passes then consume the result, so the BSP walk + per-material CacheIn happen once/frame (was 2-3x).
    m_WorldDrawCount = 0;
    m_WorldOpaqueDrawCount = 0;
    m_WorldDrawnIndices = 0;
    ClearFrameWaterSurfaces();
    g_FrameWorldTransparency.clear();
    g_FrameWorldTransparencyPortal.clear();
    g_FrameWorldTransparencyFoam.clear();
    if ( !m_FrameOpen || !m_WorldCmdSig || !m_WorldDrawArgsPtr[m_FrameIndex] ) return;

    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    if ( !wm || !wm->GetMeshVertexBuffer() || !wm->GetMeshIndexBuffer() ) return;

    // Camera setup identical to the passes so CollectVisibleSections culls against the same frustum.
    Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );
    Engine::GAPI->ResetWorldTransform();

    static std::vector<WorldMeshSectionInfo*> sections;
    sections.clear();
    if ( !m_GpuWorldActive ) Engine::GAPI->CollectVisibleSections( sections, nullptr, true );

    WorldDrawCommand* cmds= reinterpret_cast<WorldDrawCommand*>( m_WorldDrawArgsPtr[m_FrameIndex] );
    UINT count = 0;

    // Alpha-test partition (see m_WorldOpaqueDrawCount): opaque materials go straight into the arg ring, the
    // alpha-tested minority is staged here and appended after the loop. Staged in normal RAM because the ring
    // is UPLOAD (write-combined) and compacting it in place would mean reading it back. static: main thread
    // only, capacity retained across frames.
    static std::vector<WorldDrawCommand> alphaCmds;
    alphaCmds.clear();

    // Mirror of every opaque command in normal RAM, so CoalesceWorldDepthCommands can sort and scan it without
    // reading back the write-combined ring. static for the same reason alphaCmds is.
    static std::vector<WorldDrawCommand> opaqueCmds;
    opaqueCmds.clear();

    // Camera position for the alpha-blended peel's painter-order sort key (see the branch below).
    const XMVECTOR transparencyCamPos = Engine::GAPI->GetCameraPositionXM();
    uint32_t wetSlot;
    float wetStrength;
    WetNormalFallback( wetSlot, wetStrength );
    
    Frustum playerFrustum = Frustum::AlwaysContainingFrustum();
    if ( auto cam = Engine::GAPI->GetWorldCamera() ) {
        const auto& view = cam->trafoView; // Column-Major, needs Transpose for DxMath
        const auto& proj = cam->trafoProjection; // Row-Major, does not need transpose.
        playerFrustum.BuildPerspective(
            XMMatrixTranspose( XMLoadFloat4x4( &view ) ),
            XMLoadFloat4x4( &proj )
        );
    }

    // Water, portals, foam and blended surfaces go to their own passes; true when the mesh was one of them.
    auto peel = [&]( WorldMeshSectionInfo* section, const MeshKey& meshKey, WorldMeshInfo* mesh ) -> bool {
        // Sort key for every transparency bucket below: closest point on the mesh's own bbox, not
        // its center (see ComputeWorldMeshDistanceSqFromCamera in D3D11GraphicsEngine.cpp).
        auto transparencyDistanceSq = [&]() -> float {
            const zTBBox3D* bounds = mesh->HasBoundingBox ? &mesh->BoundingBox : &section->BoundingBox;
            const XMVECTOR boundsMin = XMLoadFloat3( &bounds->Min );
            const XMVECTOR boundsMax = XMLoadFloat3( &bounds->Max );
            const XMVECTOR closestPoint = XMVectorClamp( transparencyCamPos, boundsMin, boundsMax );
            float distanceSq = 0.0f;
            XMStoreFloat( &distanceSq, XMVector3LengthSq( closestPoint - transparencyCamPos ) );
            return distanceSq;
        };

        // Water is transparent — bucket it by texture for the later alpha-blended pass, skip the opaque
        // command set. Forest portals and waterfall foam get their own sorted lists for the same reason,
        // each drawn with its own pixel shader (D3D11: FrameTransparencyMeshesPortal / ...Waterfall).
        if ( meshKey.Info ) {
            if ( meshKey.Info->IsWater() ) {
                g_FrameWaterSurfaces[meshKey.Info->MaterialType == MaterialInfo::MT_Ocean][meshKey.Material->GetAniTexture()].push_back( mesh );
                return true;
            } else if ( meshKey.Info->MaterialType == MaterialInfo::MT_Portal ) {
                g_FrameWorldTransparencyPortal.push_back( { meshKey.Material, mesh, transparencyDistanceSq() } );
                return true;
            } else if ( meshKey.Info->MaterialType == MaterialInfo::MT_WaterfallFoam ) {
                g_FrameWorldTransparencyFoam.push_back( { meshKey.Material, mesh, transparencyDistanceSq() } );
                return true;
            }
        }

        // Alpha-blended materials (ice, glass, magic barriers) are peeled out of the opaque set the same
        // way water is — they need the material's own blend mode, back-to-front order and no depth write,
        // which one ExecuteIndirect over the opaque PSO cannot express. Mirrors D3D11's DrawWorldMesh
        // "Check for alphablending" branch feeding FrameTransparencyMeshes; drawn by
        // DrawWorldTransparencyMeshes (D3D12Transparency.cpp). Peeled from the DEPTH PREPASS too (both
        // passes share this command set) — same as D3D11, whose prepass `isSkipped` filter drops them.
        if ( IsWorldMeshAlphaBlended( meshKey.Material ) ) {
            g_FrameWorldTransparency.push_back( { meshKey.Material, mesh, transparencyDistanceSq() } );
            return true;
        }
        return false;
    };

    if ( m_GpuWorldActive ) {
        // The GPU lists the rest (CullGpuWorldMain). Same section range as CollectVisibleSections' main view.
        const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
        const bool gridRadius = !rs.DrawSectionIntersections
            && !( rs.DebugSettings.FeatureSet.UseWorldSectionBVH && rs.DebugSettings.Culling.CullBspSections );
        const float radius = rs.SectionDrawRadius * WORLD_SECTION_SIZE;
        const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
        const INT2 camSection = WorldConverter::GetSectionOfPos( camPos );
        for ( const D3D12GpuWorld::Special& sp : m_GpuWorld->Specials() ) {
            const zTBBox3D& box = sp.Section->BoundingBox;
            if ( gridRadius ) {
                if ( abs( sp.GridX - camSection.x ) >= rs.SectionDrawRadius || abs( sp.GridY - camSection.y ) >= rs.SectionDrawRadius ) continue;
            } else if ( Toolbox::ComputePointAABBDistanceSq( camPos, box.Min, box.Max ) >= radius * radius ) {
                continue;
            }
            if ( sp.Mesh->HasBoundingBox ? !Engine::GAPI->IsWorldMeshVisibleInFrustum( sp.Mesh, playerFrustum )
                                         : !playerFrustum.Intersects( box ) ) continue;
            peel( sp.Section, *sp.Key, sp.Mesh );
        }
        return;
    }

    for ( WorldMeshSectionInfo* section : sections ) {
        if ( !section ) continue;
        for ( auto const& [meshKey, mesh] : section->WorldMeshes ) {
            if ( !mesh || mesh->Indices.empty() ) continue;

            if ( !Engine::GAPI->IsWorldMeshVisibleInFrustum( mesh, playerFrustum ) ) {
                continue;
            }
            if ( peel( section, meshKey, mesh ) ) continue;
            if ( count + alphaCmds.size() >= kMaxWorldDrawCommands ) {
                if ( !m_WorldDrawArgsOverflowLogged ) {
                    Logging::Wrn( "D3D12: world draw-command ring overflow ({} draws/frame); some world materials dropped this frame.",
                        kMaxWorldDrawCommands );
                    m_WorldDrawArgsOverflowLogged = true;
                }
                break;
            }

            // Diffuse (CacheIn triggers the load and its normal/ORM side-loads), normal and ORM.
            const WorldMaterial mat = ResolveWorldMaterial( meshKey, true );
            const bool alphaTested = mat.AlphaTested;

            WorldDrawCommand c{};
            c.MatNormalIndex     = mat.Normal;
            c.MatOrmIndex        = mat.Orm;
            c.MatDiffuseIndex    = mat.Diffuse;
            c.MatNormalStrength  = mat.NormalStrength;
            if ( c.MatNormalIndex == 0xFFFFFFFFu && wetSlot != UINT32_MAX ) {
                c.MatNormalIndex = wetSlot;
                c.MatNormalStrength = wetStrength;
            }
            c.Draw.IndexCountPerInstance = static_cast<UINT>( mesh->Indices.size() );
            c.Draw.InstanceCount = 1;
            c.Draw.StartIndexLocation = mesh->BaseIndexLocation;
            c.Draw.BaseVertexLocation = 0;
            c.Draw.StartInstanceLocation = 0;
            if ( alphaTested ) { alphaCmds.push_back( c ); }
            else               { c.DrawKey = VisDrawKey( EVisKind::World, count ); cmds[count++] = c; opaqueCmds.push_back( c ); }
            m_WorldDrawnIndices += static_cast<unsigned int>( mesh->Indices.size() );
        }
    }
    // Append the alpha-tested run behind the opaque one, so the prepass can draw [0, opaque) with no pixel
    // shader and [opaque, total) with the clipping one.
    m_WorldOpaqueDrawCount = count;
    if ( !alphaCmds.empty() ) {
        for ( size_t i = 0; i < alphaCmds.size(); ++i ) alphaCmds[i].DrawKey = VisDrawKey( EVisKind::World, count + static_cast<UINT>( i ) );
        std::memcpy( cmds + count, alphaCmds.data(), alphaCmds.size() * sizeof( WorldDrawCommand ) );
        count += static_cast<UINT>( alphaCmds.size() );
    }
    m_WorldDrawCount = count;

    // Coalesced opaque run for the depth prepass, appended PAST the color pass' set so that set is unchanged
    // (see m_WorldDepthMergedFirst). Degrades to 0 — and the prepass to the per-material prefix — if the
    // ring's tail can't hold it.
    m_WorldDepthMergedFirst = count;
    m_WorldDepthMergedCount = ( count < kMaxWorldDrawCommands )
        ? CoalesceWorldDepthCommands( opaqueCmds, cmds + count, kMaxWorldDrawCommands - count )
        : 0;
    // A merged run's SV_PrimitiveID counts from the run's start, so its key names the run itself: the
    // visibility-buffer reader takes cmds[key].StartIndexLocation + 3 * prim, which is the same world-IB triangle
    // either way, and that triangle finds its mesh.
    for ( UINT i = 0; i < m_WorldDepthMergedCount; ++i )
        cmds[count + i].DrawKey = VisDrawKey( EVisKind::World, count + i );
    SetWorldCommandIndices( cmds, count + m_WorldDepthMergedCount );   // WORLD_CMD stream: StartInstanceLocation = index

    // Not sorted here: the transparency queue orders them against every other blended drawable.
}


/** Draw-only (VOB_CMD_STREAM): the draw arguments from offsetof( VobDrawCommand, Draw ), the rest from the stream. */
bool D3D12GraphicsEngine::CreateVobIndirectSignature() {
    D3D12_INDIRECT_ARGUMENT_DESC drawOnly = {};
    drawOnly.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.ByteStride = sizeof( VobDrawCommand );   // 64 B
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &drawOnly;
    if ( FAILED( m_Rhi->CreateCommandSignature( &desc, nullptr, m_VobDrawOnlyCmdSig.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: failed to create the VOB command signature." );
        return false;
    }
    return true;
}


bool D3D12GraphicsEngine::CreateVobIndirect() {
    // Command signature + per-frame UPLOAD arg rings for the GPU-driven instanced VOBs (P2.12).
    //
    // The signature carries NO buffer views: every static VOB sub-mesh lives in the shared mega-buffers
    // (D3D12VobArena) and every instance in the one instance buffer the pass binds, so a command is just
    // material consts + wind consts + DrawIndexed. That is the point of the arena — VBV/IBV arguments are what
    // make a command an IA state change, and 560 of those per pass dominated the VOB cost. Node attachments
    // use it too, over the attachment arena. Arg order MUST match VobDrawCommand's member layout. The rings stay
    // UPLOAD/GENERIC_READ (which includes INDIRECT_ARGUMENT) and are rebuilt each frame.
    Rhi::Device* device = m_Rhi.Get();
    if ( !device || !m_Pipelines.World.RootSig ) return false;

    // The trailing 8 bytes (VisualIndex + LodBucket) sit PAST the arguments the GPU reads; ByteStride only has
    // to cover them, so they are ours (VobCull.hlsl's CSPatchArgs reads both out of the buffer it patches).
    static_assert( sizeof( VobDrawCommand ) == 64, "VobDrawCommand must match the command signature arg layout (64 B stride)" );
    static_assert( offsetof( VobDrawCommand, MatNormalIndex ) == 0, "b6 consts lead the VOB command" );
    static_assert( offsetof( VobDrawCommand, DrawKey ) == 16, "b6[4] is the draw key (VobCull.hlsl AppendSceneCommand)" );
    static_assert( offsetof( VobDrawCommand, WindMinHeight ) == 20, "b4[4..5] follows b6" );
    static_assert( offsetof( VobDrawCommand, VertexBase ) == 28 && offsetof( VobDrawCommand, InstanceBase ) == 32, "b10 follows b4 (VobCull.hlsl AppendSceneCommand)" );
    static_assert( offsetof( VobDrawCommand, Draw ) == 36, "VobDrawCommand draw args must be last of the indirect arguments" );
    static_assert( offsetof( VobDrawCommand, VisualIndex ) == 56 && offsetof( VobDrawCommand, LodBucket ) == 60, "VisualIndex must follow the indirect arguments" );
    static_assert( sizeof( VobDrawCommand ) == 64, "VobCull.hlsl VOB_DRAW_COMMAND_STRIDE" );

    if ( !CreateVobIndirectSignature() ) return false;

    D3D12MA::ALLOCATION_DESC upload = {};
    upload.HeapType = DefaultUploadHeapType;

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    auto makeRing = [&]( UINT maxCommands, Microsoft::WRL::ComPtr<Rhi::Resource>& res, uint8_t*& ptr, const wchar_t* name ) -> bool {
        bd.Width = static_cast<UINT64>( maxCommands ) * sizeof( VobDrawCommand );
        if ( FAILED( CreateGpuReadRing( bd, res, GpuRing::DrawArgs ) ) )
            return false;
        res->SetName( name );
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        if ( FAILED( res->Map( 0, &noRead, &mapped ) ) ) return false;
        ptr = static_cast<uint8_t*>( mapped );
        return true;
        };

    for ( UINT i = 0; i < kBackBufferCount; ++i )
        if ( !makeRing( kMaxVobDrawCommands, m_VobDrawArgs[i], m_VobDrawArgsPtr[i], L"VobDrawArgsRing" ) )
            return false;
    // The CSM cascades and the rain shadowmap submit through the same signature; their (smaller-capped) rings
    // are owned by the shadow module / the rain pass respectively.
    if ( !m_ShadowMap.CreateVobArgRings( sizeof( VobDrawCommand ) ) ) return false;
    return CreateRainVobArgRings( sizeof( VobDrawCommand ) );
}


void D3D12GraphicsEngine::RefreshDynamicVobArena() {
    // Animated static VOBs (.MMS) and actively morphing node attachments are the geometry whose vertices are
    // rewritten every frame, by ZENGIN's CPU deform into the MeshInfo's DYNAMIC upload buffer
    // (UpdateMorphMeshVisual) or by the GPU morph fold into its DEFAULT UAV (DispatchMorphFold). The arena
    // copy uploaded at registration is only the conversion pose, so mirror the live buffer into it here.
    if ( !m_FrameOpen ) return;
    // The source resource, not its D3D12VertexBuffer: the mesh may die before the copy is recorded, and only the
    // resource's release is fence-deferred.
    struct Copy {
        Rhi::Resource* Src;
        bool SrcUav;
        Rhi::Resource* Dst;
        UINT64 DstOffset;
        UINT64 Bytes;
    };
    static std::vector<D3D12ResourceTransition> barriers;
    static std::vector<Copy> copies;
    barriers.clear();
    copies.clear();

    auto collect = [&]( MeshInfo* mi, Rhi::Resource* dst, UINT baseVertex, UINT vertexCount, UINT stride ) {
        if ( !mi->GetMeshVertexBuffer() ) return;
        D3D12VertexBuffer* src = D3D12VertexBuffer::From( mi->GetMeshVertexBuffer() );
        if ( !src->GetResource() ) return;
        // The fold's DEFAULT UAV output needs a transition to COPY_SOURCE. The CPU-deform buffer is UPLOAD,
        // permanently in GENERIC_READ, which already includes COPY_SOURCE.
        if ( src->IsUavCapable() ) {
            const D3D12_RESOURCE_STATES from = ( src->GetUavState() == D3D12VertexBuffer::EUavState::Vertex )
                ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON;
            barriers.push_back( { src->GetResource(), from, D3D12_RESOURCE_STATE_COPY_SOURCE } );
            src->SetUavState( D3D12VertexBuffer::EUavState::Vertex );   // where the barriers below leave it
        }
        // Same wedge order the arena copy was uploaded in (a morph sub-mesh deliberately skips
        // OptimizeVertices), so this is a straight range overwrite. min() guards a shorter buffer.
        const UINT64 bytes = std::min<UINT64>( src->GetSizeInBytes(), static_cast<UINT64>( vertexCount ) * stride );
        copies.push_back( { src->GetResource(), src->IsUavCapable(), dst, static_cast<UINT64>( baseVertex ) * stride, bytes } );
    };

    bool vobArena = false;
    if ( m_VobArena->Ready() ) {
        m_VobArena->ForEachDynamic( [&]( MeshInfo* mi, const D3D12VobArena::Range& range ) {
            const size_t before = copies.size();
            collect( mi, m_VobArena->GetVertexBuffer(), range.BaseVertex, static_cast<UINT>( mi->Vertices.size() ),
                D3D12VobArena::VertexStride() );
            vobArena |= copies.size() != before;
        } );
    }
    bool attachArena = false;
    if ( m_AttachArena->Ready() ) {
        // One barrier per source buffer, so no mesh may appear twice.
        std::sort( g_FrameMorphAttachMeshes.begin(), g_FrameMorphAttachMeshes.end() );
        g_FrameMorphAttachMeshes.erase( std::unique( g_FrameMorphAttachMeshes.begin(), g_FrameMorphAttachMeshes.end() ),
            g_FrameMorphAttachMeshes.end() );
        for ( MeshInfo* mi : g_FrameMorphAttachMeshes ) {
            const D3D12MeshArena::Range* range = m_AttachArena->Find( mi->ArenaSlot );
            if ( !range ) continue;
            const size_t before = copies.size();
            collect( mi, m_AttachArena->GetVertexBuffer(), range->BaseVertex, range->VertexCount, m_AttachArena->VertexStride() );
            attachArena |= copies.size() != before;
        }
    }
    if ( copies.empty() ) return;

    DX_ZONE( m_CmdList.Get(), "Morph arena refresh" );
    m_CmdList->TransitionBarriers( barriers.data(), static_cast<UINT>( barriers.size() ) );
    for ( const Copy& c : copies )
        m_CmdList->CopyBufferRegion( c.Dst, c.DstOffset, c.Src, 0, c.Bytes );

    // Hand the fold buffers back to the state DispatchMorphFold expects next frame, and the arenas back to the
    // IA — they promoted into COPY_DEST implicitly and need an explicit barrier out before the prepass reads them.
    barriers.clear();
    for ( const Copy& c : copies ) {
        if ( !c.SrcUav ) continue;
        barriers.push_back( { c.Src, D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER } );
    }
    // Shader-resource too: the ray tracing builds from them and its compute and pixel rays read them.
    constexpr D3D12_RESOURCE_STATES kArenaRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    if ( vobArena ) {
        barriers.push_back( { m_VobArena->GetVertexBuffer(), D3D12_RESOURCE_STATE_COPY_DEST, kArenaRead } );
    }
    if ( attachArena ) {
        barriers.push_back( { m_AttachArena->GetVertexBuffer(), D3D12_RESOURCE_STATE_COPY_DEST, kArenaRead } );
    }
    m_CmdList->TransitionBarriers( barriers.data(), static_cast<UINT>( barriers.size() ) );
}


bool D3D12GraphicsEngine::BindVobArena( D3D12CmdList& cmdList, Rhi::Resource* instances, UINT instanceBytes,
    UINT instanceStride, const D3D12PipelineState::VobPullRoots& pull ) {
    if ( !m_VertexPullWorld || pull.InstSrv == UINT_MAX || !m_VobArena->Ready() || !instances || instanceBytes == 0 ) return false;

    // Bound once: a VOB command addresses its sub-mesh through BaseVertexLocation/StartIndexLocation and its
    // instances through StartInstanceLocation, so nothing per draw is left to bind.
    const D3D12_INDEX_BUFFER_VIEW ibv = {
        m_VobArena->GetIndexBuffer()->GetGPUVirtualAddress(), m_VobArena->GetIndexBytes(), DXGI_FORMAT_R16_UINT };
    BindVobPull( cmdList, pull, instances, instanceStride ? instanceStride : VobInstanceStride(), false );
    cmdList->IASetIndexBuffer( &ibv );
    return true;
}


bool D3D12GraphicsEngine::BindAttachArena( D3D12CmdList& cmdList, const D3D12PipelineState::VobPullRoots& pull ) {
    if ( !m_VertexPullWorld || pull.InstSrv == UINT_MAX || !m_AttachArena->Ready() || !m_VobInstanceBuffer[m_FrameIndex] ) return false;
    // StartInstanceLocation is an element index into the whole ring (see BuildSkeletalDrawCommands).
    const D3D12_INDEX_BUFFER_VIEW ibv = m_AttachArena->IndexBufferView();
    BindVobPull( cmdList, pull, m_VobInstanceBuffer[m_FrameIndex].Get(), VobInstanceStride(), true );
    cmdList->IASetIndexBuffer( &ibv );
    return true;
}


bool D3D12GraphicsEngine::BindSkinnedMesh( const SkeletalMeshInfo* mesh, D3D12_DRAW_INDEXED_ARGUMENTS& draw, bool pulled ) {
    if ( !mesh || mesh->Indices.empty() ) return false;
    m_SkelArena->Request( mesh->ArenaSlot, mesh->Vertices.data(), static_cast<UINT>( mesh->Vertices.size() ),
        mesh->Indices.data(), static_cast<UINT>( mesh->Indices.size() ) );
    const D3D12MeshArena::Range* range = m_SkelArena->Find( mesh->ArenaSlot );
    if ( !range || !m_SkelArena->Ready() ) return false;
    const D3D12_VERTEX_BUFFER_VIEW vbv = m_SkelArena->VertexBufferView();
    const D3D12_INDEX_BUFFER_VIEW ibv = m_SkelArena->IndexBufferView();
    if ( !pulled ) m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
    m_CmdList->IASetIndexBuffer( &ibv );
    draw = { range->IndexCount, 1, range->StartIndex, static_cast<INT>( range->BaseVertex ), 0 };
    return true;
}


bool D3D12GraphicsEngine::BindStaticMesh( const MeshInfo* mesh, D3D12_DRAW_INDEXED_ARGUMENTS& draw ) {
    if ( !mesh || mesh->Indices.empty() ) return false;
    D3D12_VERTEX_BUFFER_VIEW arenaVertices;
    D3D12_INDEX_BUFFER_VIEW ibv;
    const D3D12VobArena::Range* vob = m_VobArena->Ready() ? m_VobArena->Find( mesh ) : nullptr;
    if ( vob && vob->IndexCount > 0 ) {
        arenaVertices = m_VobArena->VertexBufferView();
        ibv = m_VobArena->IndexBufferView();
        draw = { vob->IndexCount, 1, vob->IndexStart, static_cast<INT>( vob->BaseVertex ), 0 };
    } else {
        // Not a world VOB's mesh (node attachments, particle meshes, previews): the attachment arena takes it.
        m_AttachArena->Request( mesh->ArenaSlot, mesh->Vertices.data(), static_cast<UINT>( mesh->Vertices.size() ),
            mesh->Indices.data(), static_cast<UINT>( mesh->Indices.size() ) );
        const D3D12MeshArena::Range* range = m_AttachArena->Find( mesh->ArenaSlot );
        if ( !range || !m_AttachArena->Ready() ) return false;
        arenaVertices = m_AttachArena->VertexBufferView();
        ibv = m_AttachArena->IndexBufferView();
        draw = { range->IndexCount, 1, range->StartIndex, static_cast<INT>( range->BaseVertex ), 0 };
    }
    // A morph mesh keeps its own vertex buffer, deformed for this very draw; its indices are mesh-relative,
    // so they address it with base vertex 0.
    D3D12VertexBuffer* own = mesh->GetMeshVertexBuffer() ? D3D12VertexBuffer::From( mesh->GetMeshVertexBuffer() ) : nullptr;
    const bool ownVertices = own && own->GetResource();
    const D3D12_VERTEX_BUFFER_VIEW vbv = ownVertices
        ? D3D12_VERTEX_BUFFER_VIEW{ own->GetGpuVirtualAddress(), own->GetSizeInBytes(), sizeof( ExVertexStruct ) }
        : arenaVertices;
    if ( ownVertices ) draw.BaseVertexLocation = 0;
    m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
    m_CmdList->IASetIndexBuffer( &ibv );
    return true;
}


/** First cascade allowed to take the baked progressive-mesh LOD index buffer. The debug setting wins,
    -1 (its default) keeps the compile-time gate the LOD buffers were validated against. A value at or
    above NumShadowCascades simply means no cascade ever qualifies, i.e. shadow LOD off. */
int D3D12GraphicsEngine::GetFirstLodShadowCascade() {
    const int setting = Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.ShadowCascades.FirstLodCascade;
    return setting < 0 ? kFirstLodShadowCascade : setting;
}

UINT D3D12GraphicsEngine::BuildVobDrawCommands( const std::vector<FrameVobUpload>& uploads, uint8_t* argPtr, bool resolveMaps,
    UINT maxCommands, bool culled, bool cacheIn, int shadowCascade, UINT* outOpaqueCount ) {
    // Fill an arg buffer with one command per (visual x material x sub-mesh): resolve the material's bindless
    // indices (diffuse always; normal/ORM only when resolveMaps — the depth/shadow passes just alpha-clip on
    // diffuse), pack the mesh + instance VB views + IB view, the per-visual wind min/max, and DrawIndexedInstanced.
    // Same CacheIn/From resolution the per-draw path did — but done ONCE per built buffer instead of per pass.
    if ( !argPtr ) {
        if ( outOpaqueCount ) *outOpaqueCount = 0;
        return 0;
    }
    VobDrawCommand* cmds = reinterpret_cast<VobDrawCommand*>( argPtr );
    UINT count = 0;
    // Alpha-test partition staging — see the identical block in BuildWorldDrawCommands for why the tail is
    // staged in normal RAM instead of compacted inside the write-combined UPLOAD ring. thread_local, not
    // static: the shadow cascades call this concurrently on the worker pool (cacheIn=false).
    thread_local std::vector<VobDrawCommand> alphaCmds;
    alphaCmds.clear();
    // Appends the staged alpha-tested run behind the opaque one and reports the partition point. Both exits
    // below (ring overflow and normal completion) go through this, or an overflowing frame would silently
    // drop every alpha-tested draw instead of just the ones past the cap.
    auto finish = [&]() -> UINT {
        if ( outOpaqueCount ) *outOpaqueCount = count;
        if ( !alphaCmds.empty() ) {
            for ( size_t i = 0; i < alphaCmds.size(); ++i ) alphaCmds[i].DrawKey = VisDrawKey( EVisKind::Vob, count + static_cast<UINT>( i ) );
            std::memcpy( cmds + count, alphaCmds.data(), alphaCmds.size() * sizeof( VobDrawCommand ) );
            count += static_cast<UINT>( alphaCmds.size() );
        }
        return count;
        };
    // Resolved once per built buffer: the cascades run this on worker threads, so keep it a single read.
    const int firstLodCascade = GetFirstLodShadowCascade();
    // Attribute the triangle stat to the main-view build only (resolveMaps): the shadow cascades build the same
    // geometry and would double-count. Reset here; the color pass adds it to FrameDrawnTriangles once.
    // NOTE: with GPU culling (culled=true) this is a pre-cull UPPER BOUND — the real instance counts only exist
    // on the GPU after CSPatchArgs, and reading them back would cost a stall for a statistic.
    if ( resolveMaps ) m_VobDrawnTriangles = 0;

    // Blended VOB materials are peeled out of the opaque set below and replayed by DrawVobAlphaMeshes; only the
    // main-view build (resolveMaps) collects them, so clear the list in lockstep with that build.
    const bool peelBlended = resolveMaps && m_Pipelines.World.VobAlphaBlendPSO != nullptr;
    if ( resolveMaps ) g_FrameVobAlpha.clear();

    // Stats: the split-mode histogram is accumulated in the visual loop below (main-view build only).
    if ( resolveMaps ) {
        m_VobStats.SplitNone = 0;
        m_VobStats.SplitLod = 0;
    }

    // Records are still CPU-writable (CullVobsGPU has not run) and this is the only place that knows which
    // sub-meshes actually emitted a far command. Main-view build only.
    VobCullVisual* cullRecords = ( culled && resolveMaps && m_VobCullVisualsPtr[m_FrameIndex] )
        ? reinterpret_cast<VobCullVisual*>( m_VobCullVisualsPtr[m_FrameIndex] ) : nullptr;

    // CPU-side geometry LOD: the uploads already carry a near/far partition of each visual's instance block
    // (UploadFrameVobInstances), so the far command's instance count and start get baked straight into the
    // argument buffer — no cull records, no CSPatchArgs. `culled` picks which path produced the buckets.
    const bool cpuLodSplit = ( shadowCascade == kVobIndicesMainView ) && !culled && m_VobLodDistance > 0.0f;

    // Per-visual command staging. The split is a per-VISUAL decision (CSCull buckets a visual's whole instance
    // range one way) but `alphaTested` is only known per sub-mesh (TextureHeaders::HasAlpha: the flag once
    // resident, the compiled file's header before that). So stage each visual's near commands and flush once
    // every sub-mesh is resolved.
    // thread_local for the same reason alphaCmds is: the cascades build concurrently on the pool.
    struct StagedSubMesh {
        VobDrawCommand Cmd;
        UINT LodStart;                    // arena index offsets; valid only when LodEligible
        UINT LodIndexCount;
        bool AlphaTested;
        bool LodEligible;
    };
    thread_local std::vector<StagedSubMesh> staged;

    for ( const FrameVobUpload& up : uploads ) {
        MeshVisualInfo* visual = up.visual;
        if ( !visual ) continue;
        // Still being filled in on a worker thread (GothicAPI::OnAddVob's async
        // Extract3DSMeshFromVisual2Async) - skip until MeshesByTexture is safe to iterate.
        if ( !visual->GetIsReady() ) continue;
        const float minH = visual->BBox.Min.y;
        const float maxH = visual->BBox.Max.y;
        staged.clear();

        // Lazily resolved below; only blended materials pay for it. See VobAlphaMesh::DistanceSq.
        float alphaDistanceSq = -1.0f;

        for ( auto const& [meshKey, meshList] : visual->MeshesByTexture ) {
            // cacheIn=false (cascade casters) keeps this safe on a worker thread; see ResolveVobMaterial.
            const VobMaterial mat = ResolveVobMaterial( meshKey, visual->VisualName, cacheIn, resolveMaps );
            const uint32_t diffuseIdx = mat.Diffuse;
            const uint32_t normalIdx  = mat.Normal;
            const uint32_t ormIdx     = mat.Orm;

            // Blended VOB materials must never land in the opaque command set: its PSO alpha-CLIPS at 0.5,
            // writes depth and forces alpha 1 — which renders a spider web as a solid slab. D3D11 peels exactly
            // these two alpha funcs out of DrawVOBsInstanced into m_AlphaMeshes and draws them blended and
            // unlit afterwards (DrawFrameAlphaMeshes); g_FrameVobAlpha + DrawVobAlphaMeshes are that pass.
            // Main view only: the shadow cascades and the rain map keep alpha-clipping them, as D3D11 does.
            const int alphaFunc = meshKey.Material ? meshKey.Material->GetAlphaFunc() : zMAT_ALPHA_FUNC_NONE;
            const bool blended = peelBlended && mat.Blended;

            // The caster PS alpha-clips against this material's diffuse, and the SHADOW index buffer is
            // position-welded — which merges wedges that share a position but not a UV. Feeding a leaf card
            // the wrong UV would clip away the wrong texels, so alpha-relevant materials keep full indices
            // in every pass. Same condition D3D11's shadow VOB loop gates on.
            //
            // The LOD buffer is no longer welded (see OptimizeLodIndices) so its UVs are correct, but
            // alpha-tested materials stay excluded from it too: an edge collapse deletes triangles, and on a
            // cutout that means chunks of the silhouette disappearing rather than getting coarser.
            const bool alphaTested = mat.AlphaTested;   // the backlit class rides in mat.Orm

            for ( MeshInfo* mi : meshList ) {
                if ( !mi || mi->Indices.empty() ) continue;

                if ( blended ) {
                    if ( alphaDistanceSq < 0.0f ) {
                        const XMVECTOR camPos = Engine::GAPI->GetCameraPositionXM();
                        alphaDistanceSq = FLT_MAX;
                        for ( const VobInstanceInfo& inst : visual->Instances ) {
                            const XMFLOAT3 position( inst.world._14, inst.world._24, inst.world._34 );
                            float d;
                            XMStoreFloat( &d, XMVector3LengthSq( XMLoadFloat3( &position ) - camPos ) );
                            alphaDistanceSq = std::min( alphaDistanceSq, d );
                        }
                        if ( alphaDistanceSq == FLT_MAX ) alphaDistanceSq = 0.0f;
                    }

                    const D3D12VobArena::Range* range = m_VobArena->Ready() ? m_VobArena->Find( mi ) : nullptr;
                    if ( !range || range->IndexCount == 0 ) continue;
                    // Draws from the UNcompacted instance stream: the GPU cull only patches instance counts
                    // inside the indirect arg buffer, and this pass is a plain CPU draw loop that never sees
                    // that patch. A handful of cobweb draws is not worth a second GPU-culled command set.
                    VobAlphaMesh a;
                    a.MeshVBV = m_VobArena->VertexBufferView();
                    a.InstVBV = up.instView;
                    a.IBV = m_VobArena->IndexBufferView();
                    a.StartIndex = range->IndexStart;
                    a.BaseVertex = static_cast<INT>( range->BaseVertex );
                    a.MatIndices[0] = normalIdx;
                    a.MatIndices[1] = ormIdx;
                    a.MatIndices[2] = diffuseIdx;
                    a.MatAlpha = zColor( meshKey.Material->GetColor() ).bgra.alpha * (1.0f / 255.0f);
                    a.WindMinHeight = minH;
                    a.WindMaxHeight = maxH;
                    a.IndexCount = range->IndexCount;
                    a.NumInstances = up.numInstances;
                    a.Additive = ( alphaFunc == zMAT_ALPHA_FUNC_ADD );
                    a.DistanceSq = alphaDistanceSq;
                    g_FrameVobAlpha.push_back( a );
                    continue;
                }

                // Where this sub-mesh lives in the VOB mega-buffers. Missing (not yet flushed, or a failed
                // upload) simply means it isn't drawn this frame. The shadow and LOD index levels are
                // alternative index lists over the SAME vertices, so one BaseVertexLocation serves all three.
                const D3D12VobArena::Range* range = m_VobArena->Find( mi );
                if ( !range || range->IndexCount == 0 ) continue;

                // Whether this sub-mesh can offer a reduced far level to the main view. The visual's split
                // mode is decided at flush time below, which is also what keeps both modes from applying.
                const bool lodEligible = ( shadowCascade == kVobIndicesMainView ) && ( culled || cpuLodSplit )
                    && m_VobLodDistance > 0.0f && !alphaTested && range->LodCount > 0;

                // Pick this command's index range. A missing level falls through to the next-best one, so a
                // mesh with no LOD data still gets the welded shadow indices, and one with neither still draws.
                UINT cmdIndexStart = range->IndexStart;
                UINT cmdIndexCount = range->IndexCount;
                if ( shadowCascade != kVobIndicesMainView && !alphaTested ) {
                    if ( shadowCascade >= firstLodCascade && range->LodCount > 0 ) {
                        cmdIndexStart = range->LodStart;
                        cmdIndexCount = range->LodCount;
                    } else if ( range->ShadowCount > 0 ) {
                        cmdIndexStart = range->ShadowStart;
                        cmdIndexCount = range->ShadowCount;
                    }
                }

                VobDrawCommand c{};
                // GPU-culled: draw from the compacted buffer CSCull writes, and let CSPatchArgs replace
                // InstanceCount and StartInstanceLocation with the surviving run for this visual.
                c.VisualIndex = culled ? up.cullVisualIndex : 0xFFFFFFFFu;
                c.LodBucket = kLodBucketNear;
                c.MatNormalIndex  = normalIdx;
                c.MatOrmIndex     = ormIdx;
                c.MatDiffuseIndex = diffuseIdx;
                c.WindMinHeight   = minH;
                c.WindMaxHeight   = maxH;
                c.Draw.IndexCountPerInstance = cmdIndexCount;
                c.Draw.InstanceCount         = up.numInstances;
                c.Draw.StartIndexLocation    = cmdIndexStart;
                c.Draw.BaseVertexLocation    = static_cast<INT>( range->BaseVertex );
                c.VertexBase                 = range->BaseVertex;
                // Absolute, not range-relative: there is no per-command instance VBV any more, so the command
                // names its visual's block inside the one buffer the pass binds. CSPatchArgs overwrites this
                // for culled commands; the value here is what an unpatched one draws.
                c.Draw.StartInstanceLocation = up.instanceBase;
                c.InstanceBase               = up.instanceBase;
                // Staged, not emitted: the visual's split mode isn't known until every sub-mesh is resolved.
                StagedSubMesh s{};
                s.Cmd = c;
                s.AlphaTested = alphaTested;
                s.LodEligible = lodEligible;
                if ( lodEligible ) {
                    s.LodStart = range->LodStart;
                    s.LodIndexCount = range->LodCount;
                }
                staged.push_back( s );
            }
        }

        // ---- Flush this visual (needs the WHOLE visual resolved) -------------------------------------

        // Split only if EVERY drawn sub-mesh has a far counterpart; a visual that drew nothing is not
        // splittable at all.
        bool visualAllHaveLod = true;
        size_t cmdsNeeded = 0;
        for ( const StagedSubMesh& s : staged ) {
            if ( !s.LodEligible ) visualAllHaveLod = false;
            cmdsNeeded += s.LodEligible ? 2u : 1u;
        }

        // Checked per VISUAL, not per sub-mesh: a split pair cut in half would drop every far instance of the
        // visual, since CSCull still buckets them away from the near run.
        if ( !staged.empty()
            && count + alphaCmds.size() + cmdsNeeded > maxCommands ) {
            if ( !m_VobDrawArgsOverflowLogged ) {
                Logging::Wrn( "D3D12: VOB draw-command ring overflow ({} draws/frame); some VOBs dropped this frame.",
                    maxCommands );
                m_VobDrawArgsOverflowLogged = true;
            }
            return finish();
        }

        // CPU LOD split. If a sub-mesh has no far counterpart the whole visual falls back to one command per
        // sub-mesh over the WHOLE instance block, which still draws correctly because the near and far runs
        // the upload produced are adjacent and contiguous.
        const bool cpuSplit = cpuLodSplit && visualAllHaveLod && !staged.empty()
            && up.nearInstances < up.numInstances;
        const UINT cpuNearCount = cpuSplit ? up.nearInstances : up.numInstances;
        const UINT cpuFarCount  = cpuSplit ? ( up.numInstances - up.nearInstances ) : 0;

        for ( const StagedSubMesh& s : staged ) {
            // Partition by alpha cutout (see m_WorldOpaqueDrawCount): opaque first, alpha-tested appended
            // by finish().
            VobDrawCommand n = s.Cmd;
            if ( cpuLodSplit ) n.Draw.InstanceCount = cpuNearCount;
            if ( s.AlphaTested ) alphaCmds.push_back( n );
            else                 { n.DrawKey = VisDrawKey( EVisKind::Vob, count ); cmds[count++] = n; }
            if ( resolveMaps )
                m_VobDrawnTriangles += ( s.Cmd.Draw.IndexCountPerInstance / 3 ) * up.numInstances;

            // Far bucket.
            if ( s.LodEligible && ( !cpuLodSplit || cpuSplit ) ) {
                // Same sub-mesh, reduced indices, over the far run — packed backward from the end of this
                // visual's range by CSCull on the GPU path, forward-adjacent to the near run on the CPU one.
                // LOD-eligible implies !AlphaTested, so this always belongs in the opaque partition.
                VobDrawCommand f = s.Cmd;
                f.LodBucket = kLodBucketFar;
                f.Draw.StartIndexLocation = s.LodStart;
                f.Draw.IndexCountPerInstance = s.LodIndexCount;
                if ( cpuSplit ) {
                    // Final: nothing patches this command, so both halves of the run are named outright.
                    f.Draw.InstanceCount = cpuFarCount;
                    f.Draw.StartInstanceLocation = up.instanceBase + cpuNearCount;
                    f.InstanceBase = f.Draw.StartInstanceLocation;
                } else {
                    // GPU path: CSPatchArgs fills in the count and StartInstanceLocation. 0 so an unpatched command
                    // draws nothing rather than every instance a second time. The pulled VS must not depend on the
                    // patch (root arguments are CPU-written), so it walks the far run backward from the block end.
                    f.Draw.InstanceCount = 0;
                    f.InstanceBase = kVobFarRunBit | ( up.instanceBase + up.numInstances - 1u );
                }
                f.DrawKey = VisDrawKey( EVisKind::Vob, count );
                cmds[count++] = f;   // not counted in m_VobDrawnTriangles: the near command already
            }                        // counted every instance, keeping that stat a pre-cull upper bound
        }

        // Publish for CSCull. Visuals with no record (cull-record overflow) render uncompacted anyway.
        if ( cullRecords && up.cullVisualIndex != 0xFFFFFFFFu && up.cullVisualIndex < kMaxCullVisuals ) {
            const UINT mode = ( !staged.empty() && visualAllHaveLod ) ? kSplitModeLod : kSplitModeNone;
            cullRecords[up.cullVisualIndex].SplitMode = mode;
            if ( resolveMaps ) {
                if ( mode == kSplitModeLod ) m_VobStats.SplitLod++;
                else                         m_VobStats.SplitNone++;
            }
        } else if ( resolveMaps && cpuLodSplit ) {
            // Same histogram for the CPU path, which has no cull records to hang it off.
            if ( cpuSplit ) m_VobStats.SplitLod++;
            else            m_VobStats.SplitNone++;
        }
    }
    return finish();
}


/** Draw-only (SKEL_CMD_STREAM): the draw arguments from offsetof( SkeletalDrawCommand, Draw ), the rest from the stream;
    plus the skinned-instancing batches (bare D3D12_DRAW_INDEXED_ARGUMENTS, EmitSkeletalBatches). */
bool D3D12GraphicsEngine::CreateSkeletalIndirectSignature() {
    D3D12_INDIRECT_ARGUMENT_DESC drawOnly = {};
    drawOnly.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.ByteStride = sizeof( SkeletalDrawCommand );   // 44 B
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &drawOnly;
    if ( FAILED( m_Rhi->CreateCommandSignature( &desc, nullptr, m_SkeletalDrawOnlyCmdSig.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: failed to create the skeletal command signature." );
        return false;
    }
    D3D12_COMMAND_SIGNATURE_DESC batch = desc;
    batch.ByteStride = sizeof( D3D12_DRAW_INDEXED_ARGUMENTS );
    if ( FAILED( m_Rhi->CreateCommandSignature( &batch, nullptr, m_SkeletalBatchCmdSig.ReleaseAndGetAddressOf() ) ) )
        m_SkeletalBatchCmdSig.Reset();
    return true;
}


bool D3D12GraphicsEngine::CreateSkeletalIndirect() {
    // T9: command signature + per-frame UPLOAD arg rings for the GPU-driven skeletal base meshes, plus the arg
    // rings for the node attachments, which submit through m_VobDrawOnlyCmdSig (so this runs after CreateVobIndirect).
    Rhi::Device* device = m_Rhi.Get();
    if ( !device || !m_Pipelines.Skeletal.RootSig || !m_Pipelines.World.RootSig ) return false;

    // Root constants and a draw, nothing else: the mesh comes from the arena (Base/StartIndex), the instance
    // and bones from the skeletal ring row. The draw-only twin (m_SkeletalDrawOnlyCmdSig) is the usual path.
    static_assert( sizeof( SkeletalDrawCommand ) == 44, "SkeletalDrawCommand must match the command signature arg layout (44 B stride)" );
    // D3D12 requires the arguments in increasing root-parameter order: b10 (param 2) before b6 (param 11).
    static_assert( offsetof( SkeletalDrawCommand, InstanceRow ) == 0, "SkeletalDrawCommand b10 must lead" );
    static_assert( offsetof( SkeletalDrawCommand, VertexBase ) == 4, "SkeletalDrawCommand b10.y must follow b10.x" );
    static_assert( offsetof( SkeletalDrawCommand, DrawKey ) == 8, "SkeletalDrawCommand b10.z (draw key) must follow b10.y" );
    static_assert( offsetof( SkeletalDrawCommand, MatNormalIndex ) == 12, "SkeletalDrawCommand b6 consts must follow b10" );
    static_assert( offsetof( SkeletalDrawCommand, Draw ) == 24, "SkeletalDrawCommand draw args must be last" );

    if ( !CreateSkeletalIndirectSignature() ) return false;

    D3D12MA::ALLOCATION_DESC upload = {};
    upload.HeapType = DefaultUploadHeapType;

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    auto makeRing = [&]( UINT64 bytes, Microsoft::WRL::ComPtr<Rhi::Resource>& res, uint8_t*& ptr, const wchar_t* name ) -> bool {
        bd.Width = bytes;
        if ( FAILED( CreateGpuReadRing( bd, res, GpuRing::DrawArgs ) ) )
            return false;
        res->SetName( name );
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        if ( FAILED( res->Map( 0, &noRead, &mapped ) ) ) return false;
        ptr = static_cast<uint8_t*>( mapped );
        return true;
        };

    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( !makeRing( static_cast<UINT64>( kMaxSkeletalDrawCommands ) * sizeof( SkeletalDrawCommand ),
            m_SkeletalDrawArgs[i], m_SkeletalDrawArgsPtr[i], L"SkeletalDrawArgsRing" ) )
            return false;
        if ( !makeRing( static_cast<UINT64>( kMaxAttachDrawCommands ) * sizeof( VobDrawCommand ),
            m_AttachDrawArgs[i], m_AttachDrawArgsPtr[i], L"AttachDrawArgsRing" ) )
            return false;
        // Optional: without it the skinned bodies keep one draw per command.
        if ( m_SkeletalBatchCmdSig && !makeRing( static_cast<UINT64>( kMaxSkeletalDrawCommands ) * sizeof( D3D12_DRAW_INDEXED_ARGUMENTS ),
            m_SkeletalBatchArgs[i], m_SkeletalBatchArgsPtr[i], L"SkeletalBatchArgsRing" ) ) {
            Logging::Wrn( "D3D12: skeletal batch ring failed; skinned bodies are drawn one per sub-mesh." );
            m_SkeletalBatchCmdSig.Reset();
        }
    }
    return m_ShadowMap.CreateSkeletalArgRings();
}


UINT D3D12GraphicsEngine::EmitSkeletalBatches( const SkelBatchSource* src, UINT count, SkeletalDrawCommand* outCmds, UINT base,
    D3D12_DRAW_INDEXED_ARGUMENTS* outArgs, bool setDrawKey, bool vertexPull, std::vector<uint32_t>& order,
    std::vector<uint32_t>& cursor, const SkelBatchSource** emitted ) {
    // Counting sort by IndexClass, the way D3D12PointShadows::BakeVobs groups by VisualIndex: count, turn the counts
    // into run starts (in first-seen order), scatter, then reset only the classes this call touched. Class 0 (no
    // index class) goes behind the runs as singletons. Two passes over `count` and no allocation once warm.
    if ( count == 0 ) return 0;
    static thread_local std::vector<uint32_t> touched;
    touched.clear();
    for ( UINT i = 0; i < count; ++i ) {
        const uint32_t c = src[i].IndexClass;
        if ( c == 0 ) continue;
        if ( c >= cursor.size() ) cursor.resize( std::max<size_t>( c + 1, cursor.size() * 2 ), 0u );
        if ( cursor[c]++ == 0 ) touched.push_back( c );
    }
    UINT run = 0;
    for ( const uint32_t c : touched ) {
        const uint32_t n = cursor[c];
        cursor[c] = run;
        run += n;
    }
    UINT single = run;
    order.resize( count );
    for ( UINT i = 0; i < count; ++i ) {
        const uint32_t c = src[i].IndexClass;
        order[c ? cursor[c]++ : single++] = i;
    }
    for ( const uint32_t c : touched ) cursor[c] = 0u;

    // Write the commands in order (sequential into the write-combined ring) and close a draw whenever the class
    // changes. A draw's instances read commands [StartInstanceLocation, +InstanceCount) from slot 2; BaseVertexLocation
    // stays 0 because each instance's VertexBase comes from its own command.
    UINT draws = 0;
    UINT runStart = 0;
    for ( UINT p = 0; p < count; ++p ) {
        const SkelBatchSource& s = src[order[p]];
        SkeletalDrawCommand c = s.Cmd;
        if ( setDrawKey ) c.DrawKey = VisDrawKey( EVisKind::Skeletal, base + p );
        if ( vertexPull ) c.Draw.StartInstanceLocation = base + p;
        outCmds[base + p] = c;
        if ( emitted ) emitted[p] = &s;
        const bool last = p + 1 == count || s.IndexClass == 0 || src[order[p + 1]].IndexClass != s.IndexClass;
        if ( !last ) continue;
        if ( outArgs ) {
            const SkelBatchSource& head = src[order[runStart]];
            D3D12_DRAW_INDEXED_ARGUMENTS a;
            a.IndexCountPerInstance = head.Cmd.Draw.IndexCountPerInstance;
            a.InstanceCount = p + 1 - runStart;
            a.StartIndexLocation = head.Cmd.Draw.StartIndexLocation;
            a.BaseVertexLocation = 0;
            a.StartInstanceLocation = base + runStart;
            outArgs[draws] = a;
        }
        ++draws;
        runStart = p + 1;
    }
    return draws;
}


void D3D12GraphicsEngine::BuildSkeletalDrawCommands() {
    // Folds the per-mesh CPU draw path of BOTH skeletal passes into one build. Per base-mesh record: run the
    // instance's texani update ONCE (it mutates the model's SHARED texture slots, so it must happen while we
    // read that instance's materials), resolve the bindless normal/ORM/diffuse indices, and emit one command
    // per sub-mesh. Node attachments do the same into VobDrawCommands over the attachment arena.
    //
    // Main thread, before BeginShadowRecording: every Gothic-touching call here must finish before the
    // cascade recorders start reading Gothic state on pool threads.
    m_SkeletalDrawCount = 0;
    m_AttachDrawCount = 0;
    m_SkeletalOpaqueDrawCount = 0;
    m_AttachOpaqueDrawCount = 0;
    m_SkeletalDrawnTriangles = 0;
    if ( !m_FrameOpen ) return;
    const UINT frame = m_FrameIndex;
    const auto buildStart = std::chrono::steady_clock::now();

    // Alpha-test partition staging for both command sets below — see BuildWorldDrawCommands for the rationale.
    // Main thread only (this runs before BeginShadowRecording fans anything out), so plain statics.
    static std::vector<SkelBatchSource> alphaSkelCmds;
    static std::vector<VobDrawCommand> alphaAttachCmds;

    auto logOverflow = [this]( const char* what, UINT cap ) {
        if ( !m_SkeletalDrawArgsOverflowLogged ) {
            Logging::Wrn( "D3D12: skeletal {} draw-command ring overflow ({} draws/frame); some skeletal geometry dropped this frame.",
                what, cap );
            m_SkeletalDrawArgsOverflowLogged = true;
        }
        };

    // --- Base skinned meshes ---------------------------------------------------------------------------
    // Staged in plain memory, then written to the UPLOAD ring grouped by IndexClass (EmitSkeletalBatches) so the
    // stream path can draw each group as one instanced draw. Opaque partition first, as before.
    static std::vector<SkelBatchSource> opaqueSkel;
    static std::vector<uint32_t> batchOrder, batchCursor;
    static std::vector<const SkelBatchSource*> pickOrder;
    m_SkeletalBatchCount = m_SkeletalOpaqueBatchCount = 0;
    if ( !g_FrameSkelDraws.empty() && m_SkeletalDrawArgsPtr[frame] && m_SkelArena->Ready() && m_SkinnedPosUv ) {
        SkeletalDrawCommand* cmds = reinterpret_cast<SkeletalDrawCommand*>( m_SkeletalDrawArgsPtr[frame] );
        opaqueSkel.clear();
        alphaSkelCmds.clear();
        for ( const FrameSkelDraw& d : g_FrameSkelDraws ) {
            if ( !d.visual || !d.vobInfo || !d.vobInfo->Vob ) continue;
            zCModel* model = static_cast<zCModel*>( d.vobInfo->Vob->GetVisual() );
            if ( !model ) continue;
            // before reading the materials we NEED to TexAni, the models share the same textures, causing
            // incorrect textures if not done correctly.
            model->UpdateMeshLibTexAniState();
            // Streamed textures of this NPC load in the order of its distance.
            const TextureLoadPriority::Scope origin( TextureLoadPriority::KeyForSphere( d.vobInfo->Vob->GetPositionWorld(), 0.0f ), true );

            UINT mats[3] = {};
            bool alphaTested = false;
            uint32_t resolvedMat = UINT32_MAX;
            for ( uint32_t k = 0; k < d.skinCount; ++k ) {
                const SkinnedSubmesh& sub = g_SkinSubmeshes[d.skinFirst + k];
                if ( sub.Posed == kNoSkinnedOutput ) continue;
                const D3D12MeshArena::Range* range = m_SkelArena->Find( sub.ArenaSlot );
                if ( !range ) continue;   // requested this frame, not uploaded yet (and not posed)
                if ( opaqueSkel.size() + alphaSkelCmds.size() >= kMaxSkeletalDrawCommands ) { logOverflow( "base-mesh", kMaxSkeletalDrawCommands ); break; }

                if ( sub.MatIndex != resolvedMat ) {
                    resolvedMat = sub.MatIndex;
                    zCMaterial* mat = sub.Material;
                    zCTexture* tex = mat ? mat->GetAniTexture() : nullptr;
                    // b6 { normal, ORM, DIFFUSE } — fully bindless, no descriptor table on this root sig. The
                    // depth-prepass PS reads only the diffuse index (alpha clip) and ignores the other two, so one
                    // resolved material set serves both passes.
                    ResolveMaterialMapSlots( tex, mats, mat ? Engine::GAPI->GetMaterialInfoFrom( mat ) : nullptr );
                    mats[2] = PackMaterialFx( ResolveDiffuseSlotCacheIn( tex ), mat );
                    // Alpha-test partition — same predicate as the world/VOB builds (see m_WorldOpaqueDrawCount).
                    alphaTested = ( tex && TextureHeaders::HasAlpha( tex ) ) || ( mat && mat->HasAlphaTest() );
                }

                SkelBatchSource src{};
                SkeletalDrawCommand& c = src.Cmd;
                c.MatNormalIndex  = mats[0];
                c.MatOrmIndex     = mats[1];
                c.MatDiffuseIndex = mats[2];
                c.InstanceRow     = d.instRow;
                c.VertexBase      = sub.Posed;
                c.Draw.IndexCountPerInstance = range->IndexCount;
                c.Draw.InstanceCount         = 1;
                c.Draw.StartIndexLocation    = range->StartIndex;
                c.Draw.BaseVertexLocation    = static_cast<INT>( sub.Posed );   // arena indices, posed vertices
                c.Draw.StartInstanceLocation = 0;
                src.IndexClass = sub.IndexClass;
                src.Vob = d.vobInfo;
                src.Sub = &sub;
                ( alphaTested ? alphaSkelCmds : opaqueSkel ).push_back( src );
                m_SkeletalDrawnTriangles += range->IndexCount / 3;
            }
            if ( opaqueSkel.size() + alphaSkelCmds.size() >= kMaxSkeletalDrawCommands ) break;
        }
        // Opaque run, then the alpha-tested one behind it (see m_WorldOpaqueDrawCount), each grouped by IndexClass.
        // Every command keeps StartInstanceLocation = its own index, so the per-draw fallback (-GPUNOSKELINST, or
        // the root-constant signature) draws them exactly as before.
        D3D12_DRAW_INDEXED_ARGUMENTS* batchArgs = reinterpret_cast<D3D12_DRAW_INDEXED_ARGUMENTS*>( m_SkeletalBatchArgsPtr[frame] );
        const bool pick = m_VisPick->Recording();
        const UINT opaqueCount = static_cast<UINT>( opaqueSkel.size() );
        const UINT alphaCount = static_cast<UINT>( alphaSkelCmds.size() );
        if ( pick ) pickOrder.resize( opaqueCount + alphaCount );
        m_SkeletalOpaqueBatchCount = EmitSkeletalBatches( opaqueSkel.data(), opaqueCount, cmds, 0, batchArgs, true,
            m_VertexPullWorld, batchOrder, batchCursor, pick ? pickOrder.data() : nullptr );
        m_SkeletalBatchCount = m_SkeletalOpaqueBatchCount + EmitSkeletalBatches( alphaSkelCmds.data(), alphaCount, cmds, opaqueCount,
            batchArgs ? batchArgs + m_SkeletalOpaqueBatchCount : nullptr, true, m_VertexPullWorld, batchOrder, batchCursor,
            pick ? pickOrder.data() + opaqueCount : nullptr );
        if ( pick ) {
            for ( UINT i = 0; i < opaqueCount + alphaCount; ++i )
                m_VisPick->RecordSkeletal( pickOrder[i]->Vob, pickOrder[i]->Sub->Material, i >= opaqueCount );
            m_VisPick->FinishSkeletal();
        }
        m_SkeletalOpaqueDrawCount = opaqueCount;
        m_SkeletalDrawCount = opaqueCount + alphaCount;
    }

    // --- Node attachments (weapons/heads/held items) ----------------------------------------------------
    // VobDrawCommands over the attachment arena (BindAttachArenaIA), instances addressed in the VOB ring by
    // StartInstanceLocation. An attachment is otherwise a one-instance VOB draw, down to the packed
    // ExVertexStruct + VobInstanceInfo stream. WindMinHeight/MaxHeight go out as 0:
    // VSMainAttach/VSDepthAttach never read b4 (the instance stream's wind fields carry Fatness/Scaling here).
    if ( !g_FrameAttachDraws.empty() && m_AttachDrawArgsPtr[frame] && m_AttachArena->Ready() ) {
        VobDrawCommand* cmds = reinterpret_cast<VobDrawCommand*>( m_AttachDrawArgsPtr[frame] );
        UINT count = 0;
        alphaAttachCmds.clear();

        // --- Instanced batching (main view only) -------------------------------------------------------
        // A crowd's worth of identical swords otherwise arrives as one one-instance command each, ~200
        // vertices per draw. The batch head supplies the arena range for every member, so the key must mean
        // "same vertices": the MeshInfo POINTER, which works as a key because SharedVisualRegistry
        // dedupes conversions. Not meshId — that identifies the source zCSubMesh and aliases distinct
        // geometry (see MeshInfo::meshId). Grouped through a hash map, not a sort: nothing downstream depends
        // on attachment draw order (all opaque, depth-tested).
        struct AttachBatchKey {
            const MeshInfo* mesh; UINT mats[3]; bool alphaTested;
            bool operator==( const AttachBatchKey& o ) const {
                return mesh == o.mesh && alphaTested == o.alphaTested
                    && mats[0] == o.mats[0] && mats[1] == o.mats[1] && mats[2] == o.mats[2];
            }
        };
        struct AttachBatchKeyHash {
            size_t operator()( const AttachBatchKey& k ) const {
                size_t h = reinterpret_cast<size_t>( k.mesh );
                h = h * 1000003u ^ k.mats[0];
                h = h * 1000003u ^ k.mats[1];
                h = h * 1000003u ^ k.mats[2];
                return h * 2u + (k.alphaTested ? 1u : 0u);
            }
        };
        struct AttachBatch {
            const FrameAttachDraw* head;   // the batch's first member
            const D3D12MeshArena::Range* range;   // its arena range, shared by every member
            UINT mats[3];
            bool alphaTested;
            std::vector<const FrameAttachDraw*> members;
        };
        // static: retained capacity, no per-frame allocation (same idiom as alphaAttachCmds).
        static std::unordered_map<AttachBatchKey, size_t, AttachBatchKeyHash> batchIndex;
        static std::vector<AttachBatch> batches;
        batchIndex.clear();
        for ( AttachBatch& b : batches ) b.members.clear();   // keep the inner vectors' capacity
        size_t usedBatches = 0;
        size_t unbatchable = 0;   // actively morphing .MMS only — forced singletons, see the plots below

        for ( const FrameAttachDraw& a : g_FrameAttachDraws ) {
            const D3D12MeshArena::Range* range = m_AttachArena->Find( a.arenaSlot );
            if ( !range ) continue;   // requested this frame, not uploaded yet

            const TextureLoadPriority::Scope origin( a.owner ? TextureLoadPriority::KeyForSphere( a.owner->GetPositionWorld(), 0.0f )
                : TextureLoadPriority::kNeutralKey, a.owner != nullptr );
            UINT mats[3];
            ResolveMaterialMapSlots( a.tex, mats, a.mat ? Engine::GAPI->GetMaterialInfoFrom( a.mat ) : nullptr );
            mats[2] = PackMaterialFx( ResolveDiffuseSlotCacheIn( a.tex ), a.mat );
            // Alpha-test partition, resolved at prepare: the prepass cutout is `clip(diffuse.a - 0.5)` and can
            // only discard where the diffuse actually has an alpha channel.
            const bool alphaTested = a.alphaTested;

            // !batchable = an actively morphing .MMS (see FrameAttachDraw::batchable). Its own singleton
            // command, never entered into the index, so nothing can join it either.
            const bool batchable = a.batchable;
            const AttachBatchKey key{ a.mesh, { mats[0], mats[1], mats[2] }, alphaTested };
            size_t bi;
            auto it = batchable ? batchIndex.find( key ) : batchIndex.end();
            if ( it != batchIndex.end() ) {
                bi = it->second;
            } else {
                bi = usedBatches++;
                if ( bi >= batches.size() ) batches.emplace_back();
                AttachBatch& nb = batches[bi];
                nb.head = &a;
                nb.range = range;
                nb.mats[0] = mats[0]; nb.mats[1] = mats[1]; nb.mats[2] = mats[2];
                nb.alphaTested = alphaTested;
                if ( batchable ) batchIndex.emplace( key, bi );
            }
            batches[bi].members.push_back( &a );
            if ( !batchable ) ++unbatchable;
            m_SkeletalDrawnTriangles += range->IndexCount / 3;
        }

        // "in" vs "batches" is the collapse ratio; "unbatch" is how much of the gap is structural rather than
        // key-splitting (a morphing .MMS can never batch — see FrameAttachDraw::batchable).
        TracyPlot( "Attach records in", static_cast<int64_t>( g_FrameAttachDraws.size() ) );
        TracyPlot( "Attach batches out", static_cast<int64_t>( usedBatches ) );
        TracyPlot( "Attach unbatchable", static_cast<int64_t>( unbatchable ) );

        // Emit one command per batch, re-uploading each batch's instances CONTIGUOUSLY so one
        // StartInstanceLocation run spans them. A second copy of the instance data (the collection-time write the cascade/point-shadow
        // consumers read through instView stays put), a few KB per frame out of the VOB instance ring.
        for ( size_t bi = 0; bi < usedBatches; ++bi ) {
            const AttachBatch& b = batches[bi];
            if ( b.members.empty() || !b.head ) continue;
            if ( count + alphaAttachCmds.size() >= kMaxAttachDrawCommands ) { logOverflow( "attachment", kMaxAttachDrawCommands ); break; }

            const UINT instBytes = VobInstanceStride();
            const UINT need = instBytes * static_cast<UINT>( b.members.size() );
            m_VobInstanceBufferOffset += ( instBytes - m_VobInstanceBufferOffset % instBytes ) % instBytes;
            if ( m_VobInstanceBufferOffset + need > m_VobInstanceBufferCapacity ) {
                if ( !m_VobInstanceOverflowLogged ) {
                    Logging::Wrn( "D3D12: VOB instance ring overflow (attachment batches dropped this frame)." );
                    m_VobInstanceOverflowLogged = true;
                }
                break;
            }
            const UINT instOffset = m_VobInstanceBufferOffset;
            uint8_t* dst = m_VobInstanceBufferPtr[frame] + instOffset;
            for ( const FrameAttachDraw* m : b.members ) {
                memcpy( dst, &m->inst, instBytes );
                dst += instBytes;
            }
            m_VobInstanceBufferOffset += need;

            VobDrawCommand c{};
            c.MatNormalIndex  = b.mats[0];
            c.MatOrmIndex     = b.mats[1];
            c.MatDiffuseIndex = b.mats[2];
            c.WindMinHeight   = 0.0f;
            c.WindMaxHeight   = 0.0f;
            c.Draw.IndexCountPerInstance = b.range->IndexCount;
            c.Draw.InstanceCount         = static_cast<UINT>( b.members.size() );
            c.Draw.StartIndexLocation    = b.range->StartIndex;
            c.Draw.BaseVertexLocation    = static_cast<INT>( b.range->BaseVertex );
            c.VertexBase                 = b.range->BaseVertex;
            c.Draw.StartInstanceLocation = instOffset / instBytes;
            c.InstanceBase               = instOffset / instBytes;
            c.VisualIndex = 0xFFFFFFFFu;   // never GPU-culled: "leave the CPU's instance count alone"
            c.LodBucket   = kLodBucketNear;   // attachments never split; VisualIndex already skips them
            if ( b.alphaTested ) alphaAttachCmds.push_back( c );
            else                 { c.DrawKey = VisDrawKey( EVisKind::Attach, count ); cmds[count++] = c; }
            if ( m_VisPick->Recording() ) {
                static std::vector<const zCVob*> owners;
                owners.clear();
                for ( const FrameAttachDraw* m : b.members ) owners.push_back( m->owner );
                m_VisPick->RecordAttach( b.head->mesh, b.head->mat, b.alphaTested, owners.data(), owners.size() );
            }
        }
        if ( m_VisPick->Recording() ) m_VisPick->FinishAttach();
        m_AttachOpaqueDrawCount = count;
        if ( !alphaAttachCmds.empty() ) {
            for ( size_t i = 0; i < alphaAttachCmds.size(); ++i ) alphaAttachCmds[i].DrawKey = VisDrawKey( EVisKind::Attach, count + static_cast<UINT>( i ) );
            std::memcpy( cmds + count, alphaAttachCmds.data(), alphaAttachCmds.size() * sizeof( VobDrawCommand ) );
            count += static_cast<UINT>( alphaAttachCmds.size() );
        }
        m_AttachDrawCount = count;
        // Vertex pulling: StartInstanceLocation names the command for the VOB_CMD_STREAM attachment PSOs (the pulled
        // VS walks InstanceBase, which the vis-buffer resolve and pick read too).
        if ( m_VertexPullWorld )
            for ( UINT i = 0; i < count; ++i ) cmds[i].Draw.StartInstanceLocation = i;
    }

    TracyPlot( "Skel commands", static_cast<int64_t>( m_SkeletalDrawCount ) );
    TracyPlot( "Skel draws", static_cast<int64_t>( SkelInstancingOn() ? m_SkeletalBatchCount : m_SkeletalDrawCount ) );
    if ( GpuDebug::SkelInstancingLog() ) LogSkeletalInstancing( buildStart );
}


void D3D12GraphicsEngine::LogSkeletalInstancing( std::chrono::steady_clock::time_point buildStart ) {
    // -GPUSKELINSTLOG: averages over 5 s. Cascade 0's counts are the previous frame's (its build runs on a pool
    // thread later in this frame); the attachment counts are the main view's records vs. its batches.
    struct Sum { double frames = 0, cmds = 0, draws = 0, casCmds = 0, casDraws = 0, attIn = 0, attOut = 0, us = 0; };
    static Sum sum;
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const bool on = SkelInstancingOn();
    static bool lastOn = on;
    if ( on != lastOn ) { sum = {}; last = now; lastOn = on; }   // automation `skelinst` flipped it: start a new window
    sum.frames += 1;
    sum.cmds += m_SkeletalDrawCount;
    sum.draws += on ? m_SkeletalBatchCount : m_SkeletalDrawCount;
    sum.casCmds += m_ShadowMap.m_SkelDrawCount[0];
    sum.casDraws += on && m_ShadowMap.m_SkelBatchArgs[0][m_FrameIndex] ? m_ShadowMap.m_SkelBatchCount[0] : m_ShadowMap.m_SkelDrawCount[0];
    sum.attIn += static_cast<double>( g_FrameAttachDraws.size() );
    sum.attOut += m_AttachDrawCount;
    sum.us += std::chrono::duration<double, std::micro>( now - buildStart ).count();
    if ( now - last < std::chrono::seconds( 5 ) ) return;
    const double f = sum.frames;
    Logging::Inf( "SkelInst: instancing {}; main {:.1f} commands -> {:.1f} draws; cascade0 {:.1f} -> {:.1f}; "
        "attachments {:.1f} records -> {:.1f} draws; BuildSkeletalDrawCommands {:.1f} us/frame ({} frames)",
        on ? "on" : "off", sum.cmds / f, sum.draws / f, sum.casCmds / f, sum.casDraws / f, sum.attIn / f, sum.attOut / f,
        sum.us / f, static_cast<int>( f ) );
    sum = {};
    last = now;
}


void D3D12GraphicsEngine::BindWorldPull( D3D12CmdList& cmdList, UINT rootParam ) const {
    const UINT info[2] = { m_WorldVbSlot, 0u };
    if ( m_VertexPullWorld && rootParam != UINT_MAX ) cmdList->SetGraphicsRoot32BitConstants( rootParam, 2, info, 0 );
}

void D3D12GraphicsEngine::BindSkelPull( D3D12CmdList& cmdList, UINT rootParam ) const {
    if ( m_VertexPullWorld && rootParam != UINT_MAX ) cmdList->SetGraphicsRoot32BitConstants( rootParam, 1, &m_WorldVbSlot, 0 );
}

void D3D12GraphicsEngine::BindGrassBuffers( D3D12CmdList& cmdList, UINT rootParam, const D3D12_VERTEX_BUFFER_VIEW& mesh,
    const D3D12_VERTEX_BUFFER_VIEW& instances ) {
    cmdList->SetGraphicsRootShaderResourceView( rootParam, mesh.BufferLocation );
    cmdList->SetGraphicsRootShaderResourceView( rootParam + 1, instances.BufferLocation );
}

void D3D12GraphicsEngine::BindVobPull( D3D12CmdList& cmdList, const D3D12PipelineState::VobPullRoots& pull, Rhi::Resource* instances,
    UINT instanceStride, bool attachArena ) const {
    // The stream table is one block in enum order, so the arena VB is a small offset from the world VB slot.
    const UINT streamOffset = m_GeometryStreams->Slot( attachArena ? D3D12GeometryStreams::Stream::AttachVB : D3D12GeometryStreams::Stream::VobVB ) - m_WorldVbSlot;
    const UINT info[2] = { m_WorldVbSlot, instanceStride | ( streamOffset << 16 ) };
    cmdList->SetGraphicsRoot32BitConstants( pull.Cb, 2, info, 0 );
    cmdList->SetGraphicsRootShaderResourceView( pull.InstSrv, instances->GetGPUVirtualAddress() );
}

// Restores TRIANGLELIST on every exit of a world pass that drew patches (later passes assume it).
struct WorldTessScope {
    D3D12CmdList& cmd;
    const bool active;
    WorldTessScope( D3D12CmdList& c, bool a ) : cmd( c ), active( a ) {}
    ~WorldTessScope() { if ( active ) cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST ); }
};

void D3D12GraphicsEngine::DrawDepthPrepass( bool lateWorld ) {
    D3D12PipelineState& pipes = ScenePipes();
    // Forward+ opaque WORLD-MESH depth prepass, before the lit color passes. Writes depth only (color write
    // mask 0). Water is skipped: it is transparent and never writes depth, same as in the opaque pass.
    if ( lateWorld && !m_GpuWorldActive ) return;
    if ( !lateWorld ) m_WorldPrepassDrawn = false;
    if ( !m_FrameOpen || !pipes.World.DepthPrepassPSO || !pipes.World.RootSig || !m_DepthBuffer )
        return;

    // Motion vectors + normals: when the G-buffer variant is available (and BeginMotionGBuffer has bound the two
    // targets) use it — same depth output, plus RT0 velocity / RT1 octahedral normal. Otherwise fall back to the
    // depth-only PSO, which still has the scene-color RTV bound with an all-zero write mask.
    const D3D12_GPU_VIRTUAL_ADDRESS motionCb = GetMotionCbAddress();
    const bool gbuf = motionCb && PrepassWritesGBuffer();

    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    if ( !wm || !wm->GetMeshVertexBuffer() || !wm->GetMeshIndexBuffer() )
        return;

    D3D12VertexBuffer* vb = D3D12VertexBuffer::From( wm->GetMeshVertexBuffer() );
    D3D12VertexBuffer* ib = D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() );
    if ( !vb->GetResource() || !ib->GetResource() ) return;
    if ( ib->GetSizeInBytes() / sizeof( uint32_t ) == 0 ) return;

    DX_ZONE( m_CmdList.Get(), "Depth Prepass (world)" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Depth Prepass (world)" );

    // ViewProj — identical derivation to DrawWorldMesh so the prepass depth matches the opaque pass exactly.
    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    // Split the submit when the no-alpha PSO exists and the G-buffer is off (with it on there is a pixel
    // shader either way). BuildWorldDrawCommands ordered the command set opaque-prefix / alpha-tested-suffix
    // for this. See World.DepthPrepassNoAlphaPSO.
    const bool splitAlpha = !gbuf && pipes.World.DepthPrepassNoAlphaPSO != nullptr;

    const D3D12PipelineState::WorldPipeline& wp = pipes.World;
    // Tessellated (patch) twins while m_WorldTessActive; the clipping PSO is also the alpha-suffix PSO below.
    // With the G-buffer on, the opaque prefix gets the clip-free twin (no diffuse fetch, early depth) when it exists.
    Rhi::PipelineState* clipPso = gbuf ? WorldTessPick( wp.DepthPrepassGBufPSO.Get(), wp.TessDepthPrepassGBufPSO.Get() )
                                       : WorldTessPick( wp.DepthPrepassPSO.Get(), wp.TessDepthPrepassPSO.Get() );
    Rhi::PipelineState* opaquePso = gbuf
        ? OpaqueGBufPick( wp.DepthPrepassGBufPSO.Get(), wp.TessDepthPrepassGBufPSO.Get(),
                          wp.DepthPrepassGBufOpaquePSO.Get(), wp.TessDepthPrepassGBufOpaquePSO.Get() )
        : ( splitAlpha ? WorldTessPick( wp.DepthPrepassNoAlphaPSO.Get(), wp.TessDepthPrepassNoAlphaPSO.Get() )
                       : clipPso );
    const bool splitPso = opaquePso != clipPso;
    m_CmdList->SetPipelineState( opaquePso );
    m_CmdList->SetGraphicsRootSignature( pipes.World.RootSig.Get() );
    BindWorldPull( m_CmdList, pipes.World.PullRootParam );
    const WorldTessScope tessScope( m_CmdList, m_WorldTessActive );
    if ( wp.TessRootParam != UINT_MAX )   // b11: the tess HS/DS and PSClip's POM read it
        m_CmdList->SetGraphicsRootConstantBufferView( wp.TessRootParam, m_ShadowCBGpu[m_FrameIndex] + kWorldTessCbOffset );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );   // b0 ViewProj (fog/lights not referenced)
    if ( gbuf ) m_CmdList->SetGraphicsRootConstantBufferView( 13, motionCb );   // b5 MotionCB (VSWorldGBuf)

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );

    D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGpuVirtualAddress(), vb->GetSizeInBytes(), sizeof( ExVertexStructGPU ) };
    D3D12_INDEX_BUFFER_VIEW  ibv = { ib->GetGpuVirtualAddress(), ib->GetSizeInBytes(), DXGI_FORMAT_R32_UINT };
    m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
    m_CmdList->IASetIndexBuffer( &ibv );
    m_CmdList->IASetPrimitiveTopology( m_WorldTessActive ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    // GPU-driven submit: ExecuteIndirect over the command list the GPU world culled, or the one BuildWorldDrawCommands
    // filled (same opaque draw set as the color pass; water already peeled), through the WORLD_CMD_STREAM twins of the
    // two PSOs picked above: same split, the material from the command stream.
    const bool tess = m_WorldTessActive;
    Rhi::PipelineState* const streamClip = gbuf ? ( tess ? wp.TessDepthPrepassGBufPSOStream.Get() : wp.DepthPrepassGBufPSOStream.Get() )
                                                : ( tess ? wp.TessDepthPrepassPSOStream.Get() : wp.DepthPrepassPSOStream.Get() );
    Rhi::PipelineState* const streamOpaque = !splitPso ? streamClip
        : gbuf ? ( tess ? wp.TessDepthPrepassGBufOpaquePSOStream.Get() : wp.DepthPrepassGBufOpaquePSOStream.Get() )
               : ( tess ? wp.TessDepthPrepassNoAlphaPSOStream.Get() : wp.DepthPrepassNoAlphaPSOStream.Get() );
    if ( !streamClip || !streamOpaque || !WorldCmdStreamAllowed() ) return;
    m_CmdList->SetPipelineState( streamOpaque );
    if ( m_GpuWorldActive ) {
        const UINT worldView = lateWorld ? D3D12GpuWorld::kViewMainLate : D3D12GpuWorld::kViewMain;
        if ( !m_GpuWorld->Drawable( worldView ) ) return;
        m_GpuWorld->BindCommandStream( m_CmdList, worldView );
        m_GpuWorld->DrawStream( m_CmdList, worldView, false );
        if ( streamOpaque != streamClip ) m_CmdList->SetPipelineState( streamClip );
        m_GpuWorld->DrawStream( m_CmdList, worldView, true );
        m_WorldPrepassDrawn = true;
        return;
    }
    if ( m_WorldDrawCount == 0 ) return;
    m_WorldPrepassDrawn = true;
    Rhi::Resource* const args = m_WorldDrawArgs[m_FrameIndex].Get();
    clipPso = streamClip;
    BindWorldCmdStream( m_CmdList, args );
    auto draw = [&]( UINT first, UINT count ) { DrawWorldCmds( m_CmdList, args, first, count ); };
    if ( gbuf && splitPso ) {   // G-buffer: opaque prefix clip-free (keeps the draw key), alpha-tested suffix clipping
        draw( 0, m_WorldOpaqueDrawCount );
        if ( m_WorldDrawCount > m_WorldOpaqueDrawCount ) {
            m_CmdList->SetPipelineState( clipPso );
            draw( m_WorldOpaqueDrawCount, m_WorldDrawCount - m_WorldOpaqueDrawCount );
        }
        return;
    }
    if ( !splitAlpha ) {
        draw( 0, m_WorldDrawCount );
        return;
    }
    // Opaque prefix, no pixel shader bound — the run that gets double-rate Z. Prefer the coalesced mirror of
    // it (m_WorldDepthMergedFirst): identical index coverage, far fewer commands; a merged command keeps its first
    // constituent's material, which nothing reads with no PS bound.
    // Not while tessellating: the tess VS/HS read each command's material (height slot, factors)
    if ( m_WorldDepthMergedCount > 0 && !m_WorldTessActive ) draw( m_WorldDepthMergedFirst, m_WorldDepthMergedCount );
    else draw( 0, m_WorldOpaqueDrawCount );
    // Alpha-tested suffix through the clipping PSO, starting at the partition point.
    if ( m_WorldDrawCount > m_WorldOpaqueDrawCount ) {
        m_CmdList->SetPipelineState( clipPso );
        draw( m_WorldOpaqueDrawCount, m_WorldDrawCount - m_WorldOpaqueDrawCount );
    }
}


void D3D12GraphicsEngine::DispatchLightCulling() {
    // CLUSTERED Forward+ light cull (P2.14; tiled P2.9b-2 predecessor). One thread group per 16x16 screen tile
    // writes that tile's whole column of kNumZSlices light-membership masks into m_LightGridBuffer — see
    // Shaders/D3D12/LightCull.hlsl. Cluster Z bounds are analytic (log-distributed over CullCB's NearZ/FarZ),
    // so this pass never touches the depth buffer: no prepass ordering dependency, no depth-SRV round-trip.
    if ( !m_FrameOpen || !m_Pipelines.LightCull.PSO || !m_Pipelines.LightCull.RootSig || !m_LightGridBuffer )
        return;
    if ( !m_LightBuffer[m_FrameIndex] || m_NumTilesX == 0 || m_NumTilesY == 0 )
        return;

    if ( !EnsureLightGrid() ) return;

    DX_ZONE( m_CmdList.Get(), "Light Culling (compute)" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Light Culling (compute)" );

    // The lit geometry passes left the grid buffer in PIXEL_SHADER_RESOURCE last frame; transition it back to
    // UNORDERED_ACCESS so the cull CS can write it as a root UAV. Skipped on the first dispatch after
    // (re)creation, when it's already in UAV (see CreateLightCullBuffers / m_LightGridInPixelState).
    if ( m_LightGridInPixelState ) {
        m_CmdList->TransitionBarrier( m_LightGridBuffer.Get(), kLightGridReadState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        m_LightGridInPixelState = false;
    }

    // ProjScale = the projection's x/y view->clip scale (diagonal terms; layout-invariant so no transpose
    // worry) — used to derive each cluster's view-space XY bounds at its analytic near/far Z. NearZ/FarZ log-
    // distribute the Z slices (see LightCull.hlsl); MUST match what BindFrameLights uploads into LightCB's
    // NearZ/FarZ for the lit pixel shaders, or a pixel picks a different cluster than the one culled for it.
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();

    struct LightCullConstants {
        float    ProjScaleX, ProjScaleY;
        uint32_t ScreenX, ScreenY;
        uint32_t TotalLights;
        uint32_t NumTilesX;
        float    NearZ, FarZ;
        uint32_t LightGridStride;
    } cb{};
    cb.ProjScaleX = projM._11;
    cb.ProjScaleY = projM._22;
    cb.ScreenX = static_cast<uint32_t>( m_Resolution.x );
    cb.ScreenY = static_cast<uint32_t>( m_Resolution.y );
    cb.TotalLights = std::min( m_FrameLightCount, ( LightGridStride() - 1 ) * 32u );
    cb.NumTilesX = m_NumTilesX;
    cb.NearZ = Engine::GAPI->GetNearPlane();
    cb.FarZ = GetClusterFarZ();
    cb.LightGridStride = LightGridStride();

    m_CmdList->SetPipelineState( m_Pipelines.LightCull.PSO.Get() );
    m_CmdList->SetComputeRootSignature( m_Pipelines.LightCull.RootSig.Get() );
    m_CmdList->SetComputeRoot32BitConstants( 0, 9, &cb, 0 );
    m_CmdList->SetComputeRootShaderResourceView( 1, m_LightBuffer[m_FrameIndex]->GetGPUVirtualAddress() );
    m_CmdList->SetComputeRootUnorderedAccessView( 2, m_LightGridBuffer->GetGPUVirtualAddress() );
    // One group per SCREEN TILE — the shader bins the whole column of clusters itself, since they share their
    // XY bounds. Do NOT re-add the Z dimension without changing LightCull.hlsl.
    m_CmdList->Dispatch( m_NumTilesX, m_NumTilesY, 1 );

    m_CmdList->TransitionBarrier( m_LightGridBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kLightGridReadState );
    m_LightGridInPixelState = true;
}


void D3D12GraphicsEngine::BindMaterialMaps( zCTexture* tex, UINT matRootParam, const MaterialInfo* info ) {
    // Set the per-material bindless indices (b6 root consts) the PBR PS reads via ResourceDescriptorHeap[...]:
    // this material's normal + ORM map SRV heap slots (loaded onto the surface by LoadAdditionalResources).
    // No normal map -> 0xFFFFFFFF (PS skips the perturb); no _FX/ORM map -> the 1x1 default ORM slot.
    UINT idx[2];
    ResolveMaterialMapSlots( tex, idx, info );
    m_CmdList->SetGraphicsRoot32BitConstants( matRootParam, 2, idx, 0 );
}


void D3D12GraphicsEngine::BindMaterialMaps( zCTexture* tex, UINT matRootParam, UINT diffuseSlot, const MaterialInfo* info ) {
    // Fully-bindless variant: the same normal/ORM indices plus the DIFFUSE heap slot as the third b6 constant.
    // Used by every pass on Skeletal.RootSig (which has no SRV table at all) — one 3-DWORD root-constant push
    // per material instead of a descriptor-table bind. The b6 layout matches World.RootSig's, so the world/VOB
    // bindless PS variants read the identical struct.
    UINT idx[3];
    ResolveMaterialMapSlots( tex, idx, info );
    idx[2] = diffuseSlot;
    m_CmdList->SetGraphicsRoot32BitConstants( matRootParam, 3, idx, 0 );
}


void D3D12GraphicsEngine::ResolveMaterialMapSlots( zCTexture* tex, UINT* outNormalOrm, const MaterialInfo* info ) const {
    outNormalOrm[0] = 0xFFFFFFFFu;
    outNormalOrm[1] = DefaultOrmSlotFor( info );
    if ( tex ) {
        if ( MyDirectDrawSurface7* s = tex->GetSurface() ) {
            if ( GfxTexture* n = s->GetNormalmap() ) {
                D3D12Texture* d = D3D12Texture::From( n );
                if ( d->HasSRV() ) outNormalOrm[0] = d->GetSrvSlot();
            }
            if ( GfxTexture* o = s->GetFxMap() ) {
                D3D12Texture* d = D3D12Texture::From( o );
                if ( d->HasSRV() ) outNormalOrm[1] = EncodeOrmSlot( d->GetSrvSlot(), s->GetAvailableMaterials() );
            }
        }
    }
}


void D3D12GraphicsEngine::BindWorldFrameRootState( const XMFLOAT4X4& viewProj ) {
    D3D12PipelineState& pipes = ScenePipes();
    // Every frame-constant root argument of World.RootSig, in one place: the lit world mesh, the lit
    // instanced VOBs and the lit quad marks (D3D12Fx.cpp) all need the identical set, and any pass that
    // binds a different root signature in between (water, decals, FX) has to re-establish all of it.
    // The caller sets its own PSO, per-material b6 constants and geometry.
    const FogConstants fog = MakeFogConstants();

    m_CmdList->SetGraphicsRootSignature( pipes.World.RootSig.Get() );
    BindWorldPull( m_CmdList, pipes.World.PullRootParam );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
    m_CmdList->SetGraphicsRoot32BitConstants( 2, 8, &fog, 0 );   // b1 fog
    BindFrameLights();   // param 3 = light SRV (t1), param 4 = light count (b2) — MUST set both or the
                         // shader's light loop reads a garbage count and runs away (GPU TDR hang).
    // CSM sampling: param 7 = shadow CB (b3), param 8 = shadow-map array SRV (t4). The map was left in
    // PIXEL_SHADER_RESOURCE by the CSM pass; the PS samples it to darken sun-occluded surfaces.
    m_CmdList->SetGraphicsRootConstantBufferView( 7, m_ShadowCBGpu[m_FrameIndex] );
    m_CmdList->SetGraphicsRootDescriptorTable( 8, GetSrvGpuHandle( m_ShadowMap.GetSrvSlot() ) );
    m_CmdList->SetGraphicsRootDescriptorTable( 9, GetSrvGpuHandle( m_PointShadows.GetStaticSrvSlot() ) );   // t5 point-shadow cubes
    m_CmdList->SetGraphicsRoot32BitConstants( 12, 1, &m_ActiveAOMaskSrvSlot, 0 );   // b7 AOCB (simple SSAO mask)
    if ( pipes.World.TessRootParam != UINT_MAX )   // b11: tessellation stages and the height-map shading in ShadeWorld
        m_CmdList->SetGraphicsRootConstantBufferView( pipes.World.TessRootParam, m_ShadowCBGpu[m_FrameIndex] + kWorldTessCbOffset );
}


XRESULT D3D12GraphicsEngine::DrawWorldMesh( bool /*noTextures*/ ) {
    D3D12PipelineState& pipes = ScenePipes();
    if ( !m_FrameOpen || !pipes.World.PSO || !pipes.World.RootSig || !m_DepthBuffer )
        return XR_SUCCESS;

    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    if ( !wm || !wm->GetMeshVertexBuffer() || !wm->GetMeshIndexBuffer() )
        return XR_SUCCESS;

    D3D12VertexBuffer* vb = D3D12VertexBuffer::From( wm->GetMeshVertexBuffer() );
    D3D12VertexBuffer* ib = D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() );
    if ( !vb->GetResource() || !ib->GetResource() ) return XR_SUCCESS;

    // The wrapped world index buffer is a single merged 32-bit buffer (bound R32_UINT, like D3D11).
    const UINT numIndices = ib->GetSizeInBytes() / sizeof( uint32_t );
    if ( numIndices == 0 ) return XR_SUCCESS;

    DX_ZONE( m_CmdList.Get(), "Draw World Mesh" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw World Mesh" );

    // Camera matrices — replicate the D3D11 DrawWorldMesh setup exactly so ViewProj is byte-identical:
    // world verts are already world-space (identity world), transform is proj*view (reversed-Z).
    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    // With [Display] VisBufferResolve the opaque run is shaded from the visibility buffer instead (D3D12VisResolve.cpp).
    const bool resolved = SceneVisResolve() && SceneVisResolve()->ResolveWorld( viewProj );

    // Opaque run depth-EQUAL against the prepass (no clip, early depth); alpha-tested run keeps PSO's clip.
    // Tessellated (patch) twins while m_WorldTessActive, matching the prepass of this frame.
    const D3D12PipelineState::WorldPipeline& wp = pipes.World;
    Rhi::PipelineState* clipPso = WorldTessPick( wp.PSO.Get(), wp.TessPSO.Get() );
    Rhi::PipelineState* opaquePso = m_WorldPrepassDrawn && wp.OpaquePSO
        ? WorldTessPick( wp.OpaquePSO.Get(), wp.TessOpaquePSO.Get() )
        : clipPso;
    m_WorldPrepassDrawn = false;
    m_CmdList->SetPipelineState( opaquePso );
    BindWorldFrameRootState( viewProj );
    const WorldTessScope tessScope( m_CmdList, m_WorldTessActive );

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );

    D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGpuVirtualAddress(), vb->GetSizeInBytes(), sizeof( ExVertexStructGPU ) };
    D3D12_INDEX_BUFFER_VIEW  ibv = { ib->GetGpuVirtualAddress(), ib->GetSizeInBytes(), DXGI_FORMAT_R32_UINT };
    m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
    m_CmdList->IASetIndexBuffer( &ibv );
    m_CmdList->IASetPrimitiveTopology( m_WorldTessActive ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    // GPU-driven submit: ExecuteIndirect over the GPU world's culled lists or the list BuildWorldDrawCommands filled
    // before the depth prepass (water already peeled into g_FrameWaterSurfaces), through the WORLD_CMD_STREAM twins of
    // opaquePso / clipPso: the draw-only signature, the material from the command stream (vertex slot 1).
    // Frame-constant root args (b0 ViewProj, b1 fog, lights, CSM, point-shadow cubes) are already set above.
    const bool tess = m_WorldTessActive;
    Rhi::PipelineState* const streamClip = tess ? wp.TessPSOStream.Get() : DryTwin( m_SceneDry, wp.DryPSOStream, wp.PSOStream );
    Rhi::PipelineState* const streamOpaque = opaquePso == clipPso ? streamClip : tess ? wp.TessOpaquePSOStream.Get()
        : DryTwin( m_SceneDry, wp.DryOpaquePSOStream, wp.OpaquePSOStream );
    if ( !streamClip || !streamOpaque || !WorldCmdStreamAllowed() ) return XR_SUCCESS;
    if ( m_GpuWorldActive ) {
        if ( m_GpuWorld->Drawable( D3D12GpuWorld::kViewMain ) ) {
            // Both phases, in the PSOs the prepass drew them with. Each view has its own command buffer, so the stream
            // is rebound per view.
            const bool late = m_GpuWorldTwoPhase && m_GpuWorld->Drawable( D3D12GpuWorld::kViewMainLate );
            const UINT views[2] = { D3D12GpuWorld::kViewMain, D3D12GpuWorld::kViewMainLate };
            const UINT viewCount = late ? 2u : 1u;
            if ( !resolved ) {
                m_CmdList->SetPipelineState( streamOpaque );
                for ( UINT v = 0; v < viewCount; ++v ) {
                    m_GpuWorld->BindCommandStream( m_CmdList, views[v] );
                    m_GpuWorld->DrawStream( m_CmdList, views[v], false );
                }
            }
            m_CmdList->SetPipelineState( streamClip );
            for ( UINT v = 0; v < viewCount; ++v ) {
                m_GpuWorld->BindCommandStream( m_CmdList, views[v] );
                m_GpuWorld->DrawStream( m_CmdList, views[v], true );
            }
        }
        if ( m_GpuTimers ) m_GpuWorld->RecordStats( m_CmdList );
        return XR_SUCCESS;
    }
    if ( m_WorldDrawCount == 0 ) return XR_SUCCESS;
    Rhi::Resource* const args = m_WorldDrawArgs[m_FrameIndex].Get();
    BindWorldCmdStream( m_CmdList, args );
    if ( m_WorldOpaqueDrawCount > 0 && !resolved ) {
        m_CmdList->SetPipelineState( streamOpaque );
        DrawWorldCmds( m_CmdList, args, 0, m_WorldOpaqueDrawCount );
    }
    if ( m_WorldDrawCount > m_WorldOpaqueDrawCount ) {
        m_CmdList->SetPipelineState( streamClip );
        DrawWorldCmds( m_CmdList, args, m_WorldOpaqueDrawCount, m_WorldDrawCount - m_WorldOpaqueDrawCount );
    }

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += m_WorldDrawnIndices / 3;
    return XR_SUCCESS;
}


bool D3D12GraphicsEngine::UploadVobs(
    const std::vector<RenderBucket>& vobs,
    std::vector<FrameVobUpload>& uploads,
    UINT ringSlot) {
    if ( !m_FrameOpen || !m_ShadowVobInstanceBuffer[m_FrameIndex] || !m_ShadowVobInstanceBufferPtr[m_FrameIndex] )
        return false;
    if ( ringSlot >= kShadowInstanceRingSlots ) return false;

    GothicRendererState& rs = Engine::GAPI->GetRendererState();
    if ( !rs.RendererSettings.DrawVOBs )
        return false;

    const UINT frame = m_FrameIndex;

    // This slot's private slice. sliceCursor is a LOCAL, not a member: that is the whole point of the
    // partitioning — a cascade's upload runs on its own worker thread and must not touch a shared cursor.
    //
    // Rounded up to a whole instance: with the VOB arena a command addresses its instances by ELEMENT index
    // (StartInstanceLocation), so every block must start at an exact multiple of the stride — and the slice
    // size is a round byte count, not a round instance count.
    const UINT kInstStride = VobInstanceStride();
    const UINT sliceBase = ( ( ringSlot * m_ShadowInstanceSliceCapacity + kInstStride - 1 ) / kInstStride ) * kInstStride;
    const UINT sliceCapacity = m_ShadowInstanceSliceCapacity - ( sliceBase - ringSlot * m_ShadowInstanceSliceCapacity );
    UINT sliceCursor = 0;

    bool hasInstances = false;
    for ( size_t i = 0; i < vobs.size(); ++i) {
        auto& bucket = vobs[i];
        auto& instances = bucket.instances;
        if (instances.empty()) {
            continue;
        }

        const UINT numInstances = instances.size();
        const UINT instBytes = numInstances * kInstStride;

        if ( sliceCursor + instBytes > sliceCapacity ) {
            if ( !m_ShadowInstanceOverflowLogged[ringSlot] ) {
                Logging::Wrn( "D3D12: shadow VOB instance ring slot {} overflow ({} bytes/slot/frame). Some shadow casters dropped.",
                    ringSlot, m_ShadowInstanceSliceCapacity );
                m_ShadowInstanceOverflowLogged[ringSlot] = true;
            }
            break;
        }
        hasInstances = true;

        const UINT instOffset = sliceBase + sliceCursor;
        // Stride-aware: without the motion G-buffer the ring holds 64-byte records, not sizeof(VobInstanceInfo)
        CopyVobInstances( m_ShadowVobInstanceBufferPtr[frame] + instOffset, instances.data(), numInstances, kInstStride );
        sliceCursor += instBytes;
        UploadPeaks::Note( UploadPeaks::Ring::ShadowInstances, sliceCursor, sliceCapacity );
        for ( UINT prev = m_ShadowInstanceSliceUsed.load( std::memory_order_relaxed );
              sliceCursor > prev && !m_ShadowInstanceSliceUsed.compare_exchange_weak( prev, sliceCursor, std::memory_order_relaxed ); ) {}

        FrameVobUpload up;
        up.visual = reinterpret_cast<MeshVisualInfo*>(g_vobInfoVisualIndexToVisualInfo[i]);
        up.instView = { m_ShadowVobInstanceBuffer[frame]->GetGPUVirtualAddress() + instOffset, instBytes, kInstStride };
        // Shadow cascades are CPU-culled and never GPU-compacted (BuildVobDrawCommands culled=false), so these
        // two only exist to keep the struct fully initialised.
        up.culledInstView = up.instView;
        up.numInstances = numInstances;
        up.instanceBase = instOffset / kInstStride;   // exact: sliceBase and every block are stride multiples
        up.nearInstances = numInstances;              // shadow casters are never LOD-split by distance-to-camera
        up.cullVisualIndex = 0xFFFFFFFFu;
        uploads.push_back( up );
    }
    
    return hasInstances;
}


void D3D12GraphicsEngine::UploadFrameVobInstances() {
    // P2.9b-4a: snapshot every visible VOB visual's instances into the per-frame instance ring ONCE, before the
    // depth prepass and the light cull. DrawVobDepthPrepass and DrawVobsInstanced both draw from g_FrameVobUploads,
    // so the ring is filled a single time (the color pass adds no upload → its ring usage is unchanged). Gated on
    // DrawVOBs so that with VOBs disabled neither their depth nor their color is laid down (the cull must never
    // tighten a tile to geometry that isn't actually drawn). The per-frame ring offset was reset in OnBeginFrame.
    g_FrameVobUploads.clear();
    // Cleared here too, not just in BuildVobDrawCommands: its buffer views point into the instance ring this
    // function is about to overwrite, and with DrawVOBs off the build never runs at all.
    g_FrameVobAlpha.clear();
    if ( !m_FrameOpen || !m_VobInstanceBuffer[m_FrameIndex] || !m_VobInstanceBufferPtr[m_FrameIndex] )
        return;

    GothicRendererState& rs = Engine::GAPI->GetRendererState();
    if ( !rs.RendererSettings.DrawVOBs )
        return;

    // Animated static VOBs: a static-VOB visual built from an .MMS carries its zCMorphMesh in MorphMeshVisual
    // (see GothicAPI::OnAddVob) and its MeshInfo vertex buffers are U_DYNAMIC|CA_WRITE for exactly this
    // (WorldConverter::Extract3DSMeshFromVisual2) — so re-uploading the morphed vertices per frame lands in
    // D3D12VertexBuffer's per-frame-in-flight ring copy and can't race an in-flight GPU read. Mirrors D3D11's
    // UpdateMorphMeshVisuals(activeVisuals) call in DrawVOBsInstanced, gated on the same AnimateStaticVobs
    // setting and run at the same point in the frame (while snapshotting the visible visuals, before any draw).
    // Only visible visuals are touched, since the loop below already skips visuals with no instances.
    const bool animateStaticVobs = rs.RendererSettings.AnimateStaticVobs;

    // Upload whatever OnAddVob queued into the VOB mega-buffers (D3D12VobArena). The one point per frame that
    // touches the arena's GPU resources, and it must stay here — main thread, open frame, before
    // BuildVobDrawCommands reads any range and before m_ShadowMap.Prepare() fans the cascade builds out to the
    // pool. That is what makes D3D12VobArena::Find() lock-free. A failed flush just leaves ranges missing.
    m_VobArena->Flush( this );

    const UINT frame = m_FrameIndex;

    // GPU culling (D3D12Cull.cpp): emit one VobCullVisual per visual alongside the instance memcpy — the local
    // bbox its instances share plus where they landed in the ring. CSCull reads input and output as
    // StructuredBuffer<VobInstanceInfo>, so the record carries an ELEMENT index; the loop below keeps the ring
    // offset a whole multiple of the stride, since the ring is shared with the node-attachment uploads.
    //
    // Also the LAST point at which GPU culling can be switched off: BuildVobDrawCommands stamps commands that
    // reference the compacted buffer, and from then on the cull MUST run.
    if ( m_GpuVobCullActive && ( !m_VobCullVisualsPtr[m_FrameIndex] || !m_VobCulledInstances ) )
        m_GpuVobCullActive = false;

    // CPU-side geometry-LOD split, for when the GPU cull (which would otherwise do the near/far bucketing in
    // CSCull) is off: partition each visual's instance block by distance as we copy it into the ring. Same
    // decision and math CSCull makes (see IsInstanceVisible, including why it uses the bbox CENTRE).
    const bool cpuLodSplit = !m_GpuVobCullActive && m_VobLodDistance > 0.0f;
    const float lodDistSq = m_VobLodDistance * m_VobLodDistance;
    XMFLOAT3 camPos;
    XMStoreFloat3( &camPos, Engine::GAPI->GetCameraPositionXM() );

    m_VobCullVisualCount = 0;
    m_VobCullVisualOverflowed = false;
    VobCullVisual* cullRecords = m_GpuVobCullActive
        ? reinterpret_cast<VobCullVisual*>( m_VobCullVisualsPtr[frame] ) : nullptr;

    for ( auto const& [visualPtr, visual] : Engine::GAPI->GetStaticMeshVisuals() ) {
        if ( !visual ) continue;

        // The second condition keeps a spinning windmill's SHADOW attached to it: cascades cull against their
        // own frustum, so a caster the player can't see still casts, and a morph visual left at its last
        // on-screen deformation drifts off the mesh. Gated on a live ani channel, so idle .MMS costs one read.
        if ( animateStaticVobs && visual->MorphMeshVisual
            && ( !visual->Instances.empty()
                || reinterpret_cast<zCMorphMesh*>( visual->MorphMeshVisual )->GetNumAniChannels() > 0 ) )
            WorldConverter::UpdateMorphMeshVisual( visual->MorphMeshVisual, visual );

        if ( visual->Instances.empty() ) continue;

        const UINT numInstances = static_cast<UINT>( visual->Instances.size() );
        const UINT kInstStride = VobInstanceStride();
        const UINT instBytes = numInstances * kInstStride;

        // Keep every block's start a whole number of instances into the ring — see the note above.
        m_VobInstanceBufferOffset += ( kInstStride - m_VobInstanceBufferOffset % kInstStride ) % kInstStride;

        if ( m_VobInstanceBufferOffset + instBytes > m_VobInstanceBufferCapacity ) {
            if ( !m_VobInstanceOverflowLogged ) {
                Logging::Wrn( "D3D12: VOB instance ring overflow ({} bytes/frame). Some VOBs dropped this frame.",
                    m_VobInstanceBufferCapacity );
                m_VobInstanceOverflowLogged = true;
            }
            break;
        }

        const UINT instOffset = m_VobInstanceBufferOffset;
        UINT nearInstances = numInstances;
        if ( !cpuLodSplit ) {
            if ( kInstStride == sizeof( VobInstanceInfo ) ) {
                memcpy( m_VobInstanceBufferPtr[frame] + instOffset, visual->Instances.data(), instBytes );
            } else {
                // Narrower stride: copy each instance's prefix, dropping the prevWorld tail.
                uint8_t* base = m_VobInstanceBufferPtr[frame] + instOffset;
                for ( UINT i = 0; i < numInstances; ++i )
                    memcpy( base + i * kInstStride, &visual->Instances[i], kInstStride );
            }
        } else {
            // One pass: near packs forward from the start of the block, far backward from its end. Nothing is
            // dropped here (the CPU frustum cull already ran), so the two runs are adjacent and the far one
            // begins at exactly nearInstances — which is what lets a single StartInstanceLocation address it.
            // Packing far backward reverses its order; nothing downstream cares.
            uint8_t* dst = m_VobInstanceBufferPtr[frame] + instOffset;
            const float cx = ( visual->BBox.Min.x + visual->BBox.Max.x ) * 0.5f;
            const float cy = ( visual->BBox.Min.y + visual->BBox.Max.y ) * 0.5f;
            const float cz = ( visual->BBox.Min.z + visual->BBox.Max.z ) * 0.5f;
            UINT nearCursor = 0;
            UINT farCursor = numInstances;
            for ( const VobInstanceInfo& inst : visual->Instances ) {
                // Component-wise so this reads as the same expression VobCull.hlsl evaluates.

                const Affine3x4& w = inst.world;
                const float wx = cx * w.m[0][0] + cy * w.m[0][1] + cz * w.m[0][2] + w.m[0][3] - camPos.x;
                const float wy = cx * w.m[1][0] + cy * w.m[1][1] + cz * w.m[1][2] + w.m[1][3] - camPos.y;
                const float wz = cx * w.m[2][0] + cy * w.m[2][1] + cz * w.m[2][2] + w.m[2][3] - camPos.z;
                const UINT slot = ( wx * wx + wy * wy + wz * wz > lodDistSq ) ? --farCursor : nearCursor++;
                memcpy( dst + slot * kInstStride, &inst, kInstStride );
            }
            nearInstances = nearCursor;
        }
        m_VobInstanceBufferOffset += instBytes;

        FrameVobUpload up;
        up.visual = visual;
        up.instView = { m_VobInstanceBuffer[frame]->GetGPUVirtualAddress() + instOffset, instBytes, kInstStride };
        up.culledInstView = up.instView;
        up.numInstances = numInstances;
        up.instanceBase = instOffset / kInstStride;   // exact — the ring offset was just stride-aligned above
        up.nearInstances = nearInstances;
        up.cullVisualIndex = 0xFFFFFFFFu;

        if ( cullRecords ) {
            if ( m_VobCullVisualCount < kMaxCullVisuals ) {
                VobCullVisual& rec = cullRecords[m_VobCullVisualCount];
                rec.BBoxMin = visual->BBox.Min;
                rec.BBoxMax = visual->BBox.Max;
                rec.InstanceBase = instOffset / kInstStride;
                rec.InstanceCount = numInstances;
                rec.SceneFlags = 0;
                // No split until BuildVobDrawCommands confirms the far bucket has commands to draw it;
                // anything else would strand instances behind a bucket nothing draws.
                rec.SplitMode = kSplitModeNone;
                up.cullVisualIndex = m_VobCullVisualCount++;
                up.culledInstView.BufferLocation = m_VobCulledInstances->GetGPUVirtualAddress() + instOffset;
            } else {
                // The remaining visuals keep the CPU's instance count and absolute instanceBase, so they
                // render unculled instead of vanishing — which is why CullVobsGPU seeds the compacted buffer
                // from the raw ring when this happens.
                m_VobCullVisualOverflowed = true;
                if ( !m_VobCullVisualOverflowLogged ) {
                    Logging::Wrn( "D3D12: VOB cull-record overflow ({} visuals/frame); the rest render without GPU culling this frame.",
                        kMaxCullVisuals );
                    m_VobCullVisualOverflowLogged = true;
                }
            }
        }

        g_FrameVobUploads.push_back( up );
    }
}


void D3D12GraphicsEngine::DrawVobDepthPrepass() {
    D3D12PipelineState& pipes = ScenePipes();
    // P2.9b-4a: lay down instanced-VOB depth (alpha-clipped) into the Forward+ opaque prepass so the tiled light
    // cull sees VOB surfaces and bounds each tile's near plane to them — fixing the static 16x16 cutoff where a
    // light on an object in front of distant world geometry got dropped (the tile AABB used to sit at the far
    // world, missing the near VOB). Depth-only via m_Pipelines.World.DepthPrepassVobPSO; consumes the shared g_FrameVobUploads.
    // Same per-material diffuse bind as the color pass for the alpha cutout. Node attachments (weapons/heads) are
    // NOT here — they upload during the skeletal color pass, after the cull; they'll join once skeletal does.
    m_VobPrepassVis = false;
    if ( !m_FrameOpen || !pipes.World.DepthPrepassVobIndirectPSO || !pipes.World.RootSig
        || !m_VobDrawOnlyCmdSig || !m_DepthBuffer )
        return;
    Rhi::Resource* drawArgs = GetVobDrawArgsBuffer();
    const bool cpuDraws = m_VobDrawCount > 0 && drawArgs;
    const bool sceneDraws = m_GpuSceneActive && m_GpuScene->ArgsDrawable;
    if ( !cpuDraws && !sceneDraws ) return;

    DX_ZONE( m_CmdList.Get(), "Depth Prepass (vobs)" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Depth Prepass (vobs)" );

    // ViewProj — identical derivation to DrawVobsInstanced so the prepass depth matches the color pass exactly.
    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    // Motion vectors + normals — see DrawDepthPrepass. The G-buffer VS additionally reads
    // INSTANCE_PREV_WORLD_MATRIX (offset 64 of VobInstanceInfo), which the plain VSDepth layout doesn't declare;
    // the instance data is byte-identical either way, so no upload changes.
    const D3D12_GPU_VIRTUAL_ADDRESS motionCb = GetMotionCbAddress();
    const bool gbuf = motionCb && PrepassWritesGBuffer();
    m_VobPrepassVis = gbuf && VisBufferActive();

    // See DrawDepthPrepass: opaque prefix with no pixel shader (G-buffer: the clip-free twin), alpha-tested suffix
    // with the clipping one.
    const D3D12PipelineState::WorldPipeline& wp = pipes.World;
    Rhi::PipelineState* clipPso = gbuf ? wp.DepthPrepassVobGBufPSO.Get()
                                       : wp.DepthPrepassVobIndirectPSO.Get();
    Rhi::PipelineState* opaquePso = gbuf
        ? OpaqueGBufPick( wp.DepthPrepassVobGBufPSO.Get(), nullptr,
                          wp.DepthPrepassVobGBufOpaquePSO.Get(), nullptr )
        : ( wp.DepthPrepassVobNoAlphaPSO ? wp.DepthPrepassVobNoAlphaPSO.Get() : clipPso );
    const bool splitAlpha = opaquePso != clipPso;

    // VOB_CMD_STREAM (vertex pulling): the same split through the stream twins, no per-draw constants; the command
    // list is vertex slot 2 and StartInstanceLocation names each command (include/VobCmdStream.hlsl).
    Rhi::PipelineState* const streamClip = gbuf ? wp.DepthPrepassVobGBufPSOStream.Get() : wp.DepthPrepassVobIndirectPSOStream.Get();
    Rhi::PipelineState* const streamOpaque = !splitAlpha ? streamClip
        : gbuf ? wp.DepthPrepassVobGBufOpaquePSOStream.Get() : wp.DepthPrepassVobNoAlphaPSOStream.Get();
    if ( !m_VertexPullWorld || !streamClip || !streamOpaque ) return;
    clipPso = streamClip;
    opaquePso = streamOpaque;

    m_CmdList->SetPipelineState( opaquePso );
    m_CmdList->SetGraphicsRootSignature( pipes.World.RootSig.Get() );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );   // b0 ViewProj (fog/lights not referenced)
    if ( gbuf ) m_CmdList->SetGraphicsRootConstantBufferView( 13, motionCb );   // b5 MotionCB (VSDepthGBuf)
    // Frame-global wind (b4): dir/time/playerPos set once here; each command overwrites only minHeight/maxHeight
    // (b4[4..5]) per visual. VSDepth reads b4 unconditionally, so this baseline MUST be bound before ExecuteIndirect.
    m_CmdList->SetGraphicsRoot32BitConstants( 11, 12, &m_WindBuffer, 0 );

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    if ( !BindVobArena( m_CmdList, GetVobInstanceBufferForDraws(), GetVobInstanceBytesForDraws(), 0, pipes.World.VobPull ) )
        return;

    // One GPU-driven submit over the shared command set BuildVobDrawCommands filled (same set the color pass draws),
    // then the GPU scene's. drawArgs (GetVobDrawArgsBuffer): the GPU-culled DEFAULT copy (instance counts patched by
    // CullVobsGPU) when culling is active, else the CPU-written UPLOAD ring. The stream reads the list being drawn.
    Rhi::CommandSignature* const sig = m_VobDrawOnlyCmdSig.Get();
    constexpr UINT64 off = offsetof( VobDrawCommand, Draw );
    auto bindCpu = [&] { BindVobCmdStream( drawArgs ); };
    auto bindScene = [&] { if ( sceneDraws ) BindVobCmdStream( m_GpuScene->Args() ); };
    if ( !splitAlpha ) {
        // Motion-G-buffer prepass: everything draws, including the far alpha-tested run — omitting it leaves
        // distant cutout pixels with no motion vector and no normal (TAA ghosting, wrong XeGTAO normals).
        if ( cpuDraws ) { bindCpu(); m_CmdList->ExecuteIndirect( sig, m_VobDrawCount, drawArgs, off, nullptr, 0 ); }
        bindScene();
        DrawGpuSceneVobs( false );
        DrawGpuSceneVobs( true );
        return;
    }
    // drawArgs may be the GPU-culled DEFAULT copy, but CSPatchArgs only rewrites InstanceCount in place, so
    // the opaque/alpha-tested partition the CPU build laid out survives the cull. See D3D12Cull.cpp.
    if ( cpuDraws && m_VobOpaqueDrawCount > 0 ) {
        bindCpu();
        m_CmdList->ExecuteIndirect( sig, m_VobOpaqueDrawCount, drawArgs, off, nullptr, 0 );
    }
    bindScene();
    DrawGpuSceneVobs( false );
    // The alpha-tested run, whole — no distance trim. Leaving alpha-tested surfaces out of the prepass lets
    // grass and other later geometry draw on top of them.
    const UINT alphaCount = cpuDraws ? m_VobDrawCount - m_VobOpaqueDrawCount : 0u;
    m_CmdList->SetPipelineState( clipPso );
    if ( alphaCount > 0 ) {
        bindCpu();
        m_CmdList->ExecuteIndirect( sig, alphaCount, drawArgs,
            off + static_cast<UINT64>( m_VobOpaqueDrawCount ) * sizeof( VobDrawCommand ), nullptr, 0 );
    }
    bindScene();
    DrawGpuSceneVobs( true );
}


XRESULT D3D12GraphicsEngine::DrawVobsInstanced() {
    D3D12PipelineState& pipes = ScenePipes();
    if ( !m_FrameOpen || !pipes.World.VobIndirectPSO || !pipes.World.RootSig
        || !m_VobDrawOnlyCmdSig || !m_DepthBuffer )
        return XR_SUCCESS;

    GothicRendererState& rs = Engine::GAPI->GetRendererState();
    if ( !rs.RendererSettings.DrawVOBs )
        return XR_SUCCESS;
    Rhi::Resource* drawArgs = GetVobDrawArgsBuffer();
    const bool cpuDraws = m_VobDrawCount > 0 && drawArgs;
    if ( !cpuDraws && !( m_GpuSceneActive && m_GpuScene->ArgsDrawable ) )
        return XR_SUCCESS;

    // Visible VOBs/lights/mobs were already collected once in OnStartWorldRendering (g_FrameVobs/Lights/Mobs);
    // BuildVobDrawCommands (called in OnStartWorldRendering, shared with the depth prepass) already resolved every
    // material's bindless indices + packed the mesh/instance/index views into m_VobDrawArgs — this pass just binds
    // the frame-constant root args and issues ONE ExecuteIndirect.

    // Reversed-Z ViewProj (recomputed; identical derivation to DrawWorldMesh).
    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = rs.TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    // With [Display] VisBufferResolve every instanced VOB is shaded from the visibility buffer instead (D3D12VisResolve.cpp).
    if ( SceneVisResolve() && SceneVisResolve()->ResolveVobs( viewProj, false ) ) {
        rs.RendererInfo.FrameDrawnTriangles += m_VobDrawnTriangles;
        return XR_SUCCESS;
    }

    const FogConstants fog = MakeFogConstants();

    // VOB_CMD_STREAM: the material comes from the command list itself (vertex slot 2), draw-only signature.
    if ( !m_VertexPullWorld || !pipes.World.VobIndirectPSOStream ) return XR_SUCCESS;
    m_CmdList->SetPipelineState( DryTwin( m_SceneDry, pipes.World.VobDryPSOStream, pipes.World.VobIndirectPSOStream ) );
    m_CmdList->SetGraphicsRootSignature( pipes.World.RootSig.Get() );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
    m_CmdList->SetGraphicsRoot32BitConstants( 2, 8, &fog, 0 );   // b1 fog
    BindFrameLights();   // param 3 = light SRV (t1), param 4 = light count (b2) — see DrawWorldMesh.
    m_CmdList->SetGraphicsRootConstantBufferView( 7, m_ShadowCBGpu[m_FrameIndex] );          // b3 shadow CB
    m_CmdList->SetGraphicsRootDescriptorTable( 8, GetSrvGpuHandle( m_ShadowMap.GetSrvSlot() ) );      // t4 shadow map
    m_CmdList->SetGraphicsRootDescriptorTable( 9, GetSrvGpuHandle( m_PointShadows.GetStaticSrvSlot() ) ); // t5 point-shadow cubes
    // Frame-global wind (b4): dir/time/playerPos bound once; each indirect command overwrites only min/maxHeight
    // (b4[4..5]) per visual. Must be bound before ExecuteIndirect (VSMain reads b4 for the sway).
    m_CmdList->SetGraphicsRoot32BitConstants( 11, 12, &m_WindBuffer, 0 );
    m_CmdList->SetGraphicsRoot32BitConstants( 12, 1, &m_ActiveAOMaskSrvSlot, 0 );   // b7 AOCB (simple SSAO mask)

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    if ( !BindVobArena( m_CmdList, GetVobInstanceBufferForDraws(), GetVobInstanceBytesForDraws(), 0, pipes.World.VobPull ) )
        return XR_SUCCESS;

    static_assert( sizeof( VS_ExConstantBuffer_Wind ) == 48, "WindCB (b4) layout must match Vob.hlsl's WindCB" );

    {
        DX_ZONE( m_CmdList.Get(), "Draw Vobs" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw Vobs" );
        // One GPU-driven submit over the command set BuildVobDrawCommands filled, then the GPU scene's: draw-only
        // commands, each one's material { normal, orm, diffuse } and wind heights from the command stream.
        if ( cpuDraws ) {
            BindVobCmdStream( drawArgs );
            m_CmdList->ExecuteIndirect( m_VobDrawOnlyCmdSig.Get(), m_VobDrawCount, drawArgs, offsetof( VobDrawCommand, Draw ), nullptr, 0 );
        }
        if ( m_GpuSceneActive && m_GpuScene->ArgsDrawable ) {
            BindVobCmdStream( m_GpuScene->Args() );
            DrawGpuSceneVobs( false );
            DrawGpuSceneVobs( true );
        }
    }

    // Static skeletal MOBs (g_FrameMobs) are now prepared up front (PrepareFrameSkeletals) and drawn by
    // DrawSkeletalColor alongside the animated NPCs — no longer a nested call here (see OnStartWorldRendering).

    // NOTE: the per-visual Instances lists are cleared once at the end of OnStartWorldRendering (not here),
    // so they still get reset even when DrawVOBs is off and this pass early-outs above.

    rs.RendererInfo.FrameDrawnTriangles += m_VobDrawnTriangles;
    return XR_SUCCESS;
}


void D3D12GraphicsEngine::DrawAlphaRims() {
    // The same alpha-tested commands as the lit passes, blended over the finished, fogged scene (include/AlphaRim.hlsl).
    const GothicRendererState& rs = Engine::GAPI->GetRendererState();
    const D3D12PipelineState::WorldPipeline& wp = m_Pipelines.World;
    if ( !rs.RendererSettings.SoftAlphaEdges || m_MsaaPipelines || !m_FrameOpen || !wp.RootSig || !m_DepthBuffer ) return;
    if ( m_FogZoneSubView ) return;   // its composite dimmed the scene per depth, which the rims cannot follow

    DX_ZONE( m_CmdList.Get(), "Alpha rims" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Alpha rims" );
    const D3D12GpuTimerScope timer( m_GpuTimers.get(), m_CmdList, "alpha rims" );

    // Same derivation as DrawWorldMesh / DrawVobsInstanced
    Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = rs.TransformState.TransformView;
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &Engine::GAPI->GetProjectionMatrix() ), XMLoadFloat4x4( &viewM ) ) );

    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
    const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    BindWorldFrameRootState( viewProj );
    m_CmdList->SetGraphicsRoot32BitConstant( 6, m_TransparencyFrameIndex != UINT_MAX ? m_TransparencyFrameIndex + 1 : 0u, 0 );   // b8: self-fog

    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    Rhi::PipelineState* const worldPso = m_WorldTessActive ? wp.TessRimPSOStream.Get() : DryTwin( m_SceneDry, wp.DryRimPSOStream, wp.RimPSOStream );
    if ( worldPso && WorldCmdStreamAllowed() && wm && wm->GetMeshVertexBuffer() && wm->GetMeshIndexBuffer() ) {
        D3D12VertexBuffer* vb = D3D12VertexBuffer::From( wm->GetMeshVertexBuffer() );
        D3D12VertexBuffer* ib = D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() );
        if ( vb->GetResource() && ib->GetResource() ) {
            const WorldTessScope tessScope( m_CmdList, m_WorldTessActive );
            const D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGpuVirtualAddress(), vb->GetSizeInBytes(), sizeof( ExVertexStructGPU ) };
            const D3D12_INDEX_BUFFER_VIEW  ibv = { ib->GetGpuVirtualAddress(), ib->GetSizeInBytes(), DXGI_FORMAT_R32_UINT };
            m_CmdList->SetPipelineState( worldPso );
            m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
            m_CmdList->IASetIndexBuffer( &ibv );
            m_CmdList->IASetPrimitiveTopology( m_WorldTessActive ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            if ( m_GpuWorldActive ) {
                for ( const UINT view : { D3D12GpuWorld::kViewMain, D3D12GpuWorld::kViewMainLate } ) {
                    if ( !m_GpuWorld->Drawable( view ) || ( view == D3D12GpuWorld::kViewMainLate && !m_GpuWorldTwoPhase ) ) continue;
                    m_GpuWorld->BindCommandStream( m_CmdList, view );
                    m_GpuWorld->DrawStream( m_CmdList, view, true );
                }
            } else if ( m_WorldDrawCount > m_WorldOpaqueDrawCount ) {
                Rhi::Resource* const args = m_WorldDrawArgs[m_FrameIndex].Get();
                BindWorldCmdStream( m_CmdList, args );
                DrawWorldCmds( m_CmdList, args, m_WorldOpaqueDrawCount, m_WorldDrawCount - m_WorldOpaqueDrawCount );
            }
        }
    }

    Rhi::Resource* const drawArgs = GetVobDrawArgsBuffer();
    if ( !rs.RendererSettings.DrawVOBs || !m_VertexPullWorld || !wp.VobRimPSOStream || !m_VobDrawOnlyCmdSig ) return;
    m_CmdList->SetPipelineState( DryTwin( m_SceneDry, wp.VobDryRimPSOStream, wp.VobRimPSOStream ) );
    m_CmdList->SetGraphicsRoot32BitConstants( 11, 12, &m_WindBuffer, 0 );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    if ( !BindVobArena( m_CmdList, GetVobInstanceBufferForDraws(), GetVobInstanceBytesForDraws(), 0, wp.VobPull ) ) return;
    if ( drawArgs && m_VobDrawCount > m_VobOpaqueDrawCount ) {
        BindVobCmdStream( drawArgs );
        m_CmdList->ExecuteIndirect( m_VobDrawOnlyCmdSig.Get(), m_VobDrawCount - m_VobOpaqueDrawCount, drawArgs,
            offsetof( VobDrawCommand, Draw ) + static_cast<UINT64>( m_VobOpaqueDrawCount ) * sizeof( VobDrawCommand ), nullptr, 0 );
    }
    if ( m_GpuSceneActive && m_GpuScene->ArgsDrawable ) {
        BindVobCmdStream( m_GpuScene->Args() );
        DrawGpuSceneVobs( true );
    }
}


float4 D3D12GraphicsEngine::SkeletalGroundLight( zCVob* vob ) {
    // D3D11's DrawSkeletalMeshVobs modelColor; sampled per vob, not per vertex.
    if ( GetStaticLightFarField().UsesEngineLight() ) {
        const XMFLOAT4 c = StaticLightFarField::MoverLight( vob );
        return float4( c.x, c.y, c.z, 1.0f + c.w );
    }
    if ( vob->IsIndoorVob() ) return DEFAULT_LIGHTMAP_POLY_COLOR_F;
    if ( zCPolygon* groundPoly = vob->GetGroundPoly() ) {
        float3 pos = vob->GetPositionWorld();
        const float3 lightStat = groundPoly->GetLightStatAtPos( pos );
        return float4( lightStat.z / 255.0f, lightStat.y / 255.0f, lightStat.x / 255.0f, 1.0f );
    }
    return float4( 1.0f, 1.0f, 1.0f, 1.0f );
}


void D3D12GraphicsEngine::PrepareFrameSkeletals( std::vector<SkeletalVobInfo*>& vobs, const Frustum* cullFrustum, int shadowCascade,
    const DirectX::XMFLOAT3* sphereCenter, float sphereRange, UINT cascadeCount, bool collectGhosts, const zCVob* playerFocusVob,
    bool skipSceneMobs ) {
    // Run each candidate skeletal vob's once-per-frame animation update, upload its instance + bone CBs and
    // its attachments' VOB-instance data ONCE (cached in g_SkelUploadCache — the pose is view-independent),
    // and record the resulting GPU addresses into the caller's list: the main view's g_FrameSkelDraws/
    // g_FrameAttachDraws, a cascade's SkelDraws[c]/AttachDraws[c] (shadowCascade >= 0), or the point-shadow
    // scratch lists (-2). No draws here. Like D3D11's Shadows::DrawSkeletalMeshes, each shadow caller culls
    // the FULL registered vob list against its OWN frustum/sphere rather than the player's.
    if ( !m_FrameOpen || !m_SkeletalCBBuffer[m_FrameIndex] || !m_SkeletalCBBufferPtr[m_FrameIndex] )
        return;
    GothicRendererState& rs = Engine::GAPI->GetRendererState();
    if ( !rs.RendererSettings.DrawSkeletalMeshes )
        return;
    if ( vobs.empty() ) return;

    // Multi-cascade mode (cascadeCount > 1, shadowCascade >= 0): cullFrustum is an ARRAY of cascadeCount frusta
    // and each prepared vob is appended to EVERY cascade list whose frustum it intersects. One walk of the
    // registered skeletal-vob list serves all cascades — the per-vob GPU upload was already shared via
    // g_SkelUploadCache, but the walk, the distance cull and the Gothic animation/texani/morph work were not.
    const UINT numCascades = (shadowCascade >= 0) ? std::max<UINT>( 1u, cascadeCount ) : 1u;
    std::vector<FrameSkelDraw>&   outSkel   = (shadowCascade >= 0) ? m_ShadowMap.SkelDraws[shadowCascade]
                                             : (shadowCascade == -2) ? m_PointShadows.SkelScratch : g_FrameSkelDraws;
    std::vector<FrameAttachDraw>& outAttach = (shadowCascade >= 0) ? m_ShadowMap.AttachDraws[shadowCascade]
                                             : (shadowCascade == -2) ? m_PointShadows.AttachScratch : g_FrameAttachDraws;

    // Distance cull: by default around the player camera (SkeletalMeshDrawRadius) — the main-view/CSM case,
    // where cullFrustum does the real work and this is just a coarse pre-filter. When sphereCenter is given
    // (point-shadow case), cull around the LIGHT instead — its range IS the relevant radius, the camera isn't.
    const bool useSphereCull = sphereCenter != nullptr;
    const XMVECTOR cullOrigin = useSphereCull ? XMLoadFloat3( sphereCenter ) : Engine::GAPI->GetCameraPositionXM();
    const float cullRadius = useSphereCull ? sphereRange : rs.RendererSettings.SkeletalMeshDrawRadius;
    const XMVECTOR cullRadiusSq = XMVectorReplicate( cullRadius * cullRadius );
    // The morph-mesh gate below needs the distance to the PLAYER CAMERA specifically, which is NOT cullOrigin
    // (that's the light's position in the point-shadow case). Mirrors GothicAPI::DrawWorldMeshNaive, which
    // measures against the camera and only routes vobs closer than kMorphMeshMaxDistance through the morph path.
    const XMVECTOR camPosXm = Engine::GAPI->GetCameraPositionXM();
    const UINT frame = m_FrameIndex;
    const auto now = Engine::GAPI->GetFrameNumber();
    static std::vector<XMFLOAT4X4> boneCache;

    for ( SkeletalVobInfo* vi : vobs ) {
        if ( !vi || !vi->Vob || !vi->VisualInfo ) continue;
        if ( skipSceneMobs && vi->InGpuScene ) continue;   // drawn from the GPU scene's table
        if ( !vi->Vob->GetShowVisual() ) continue;

        // Ghost vobs (invisible-potion NPCs, fading spawns, spirits) never join the regular skinned draw:
        //   - shadow callers (collectGhosts == false): dropped outright — ghosts cast no shadows, as D3D11.
        //   - the main view: rerouted into GothicAPI::TransparencyVobs below, so DrawGhostVobs draws them
        //     unlit+blended later. Done after the cull/extract work, since the ghost pass needs a culled vob
        //     with its geometry actually built.
        // The two conditions differ deliberately, matching D3D11: its shadow skip tests transparency < 0.7,
        // its main-view reroute tests GetVisualAlpha() alone, so a ghost at >= 0.7 both draws and casts.
        const bool isGhost = vi->Vob->GetVisualAlpha();
        if ( isGhost && !collectGhosts && vi->Vob->GetVobTransparency() < 0.7f ) continue;

        if ( XMVector3Greater( XMVector3LengthSq( cullOrigin - vi->Vob->GetPositionWorldXM() ), cullRadiusSq ) )
            continue;   // out of skeletal-draw range (player radius, or the light's sphere for point shadows)

        // Cull against the caller's frustum: the player's view for the main pass (none for the MOBs, which
        // CollectVisibleVobs culled already) or the cascade frusta for shadows. In multi-cascade mode the
        // per-cascade results are remembered so the append at the bottom doesn't have to re-test.
        uint32_t cascadeMask = 0;   // bit c set => visible in cullFrustum[c]; only meaningful when numCascades > 1
        if ( cullFrustum ) {
            if ( numCascades > 1 ) {
                const zTBBox3D& bbox = vi->Vob->GetBBox();
                for ( UINT fi = 0; fi < numCascades; ++fi )
                    if ( cullFrustum[fi].Intersects( bbox ) ) cascadeMask |= (1u << fi);
                if ( cascadeMask == 0 ) continue;   // outside every cascade — no upload, no records
            } else if ( !cullFrustum->Intersects( vi->Vob->GetBBox() ) ) {
                continue;
            }
        }

        SkeletalMeshVisualInfo* visual = static_cast<SkeletalMeshVisualInfo*>( vi->VisualInfo );
        zCModel* model = static_cast<zCModel*>( vi->Vob->GetVisual() );
        if ( !model ) continue;

        if ( !visual->GetIsReady() ) continue;   // still being built on a worker thread (GothicAPI::LoadzCModelData)

        // Some skeletal vobs arrive with their base mesh not yet extracted (SkeletalMeshes empty but the model
        // does carry soft-skin geometry) — build it lazily. Interactive MOBs whose ONLY renderable content is a
        // node attachment (a lamp post's lamp, some doors) legitimately stay empty and fall through to the
        // attachment loop below — they must NOT be skipped (this was the "MOBs don't render" bug).
        if ( visual->SkeletalMeshes.empty() && model->GetMeshSoftSkinList()->NumInArray > 0 )
            WorldConverter::ExtractSkeletalMeshFromVob( model, visual );

        // Main-view ghost reroute (see the isGhost note above), the D3D12 equivalent of the branch
        // GothicAPI::DrawWorldMeshNaive takes on D3D11 — that path never runs on this backend, so nothing
        // else pushes a SKELETAL entry into TransparencyVobs. Static ghost VOBs already arrive via
        // CVVH_AddNotDrawnVobToList.
        //
        // After the cull and the lazy ExtractSkeletalMeshFromVob above, so the ghost pass receives a vob whose
        // geometry is built — DrawGhostVobs skips entries with an empty SkeletalMeshes list.
        if ( isGhost ) {
            if ( collectGhosts ) {
                // Gothic lerps its animations only when this is set and below ~2000. The regular path below
                // hardcodes 500; ghosts get the real camera distance, which is what D3D11 passes (:1389).
                float camDist;
                XMStoreFloat( &camDist, XMVector3Length( vi->Vob->GetPositionWorldXM() - camPosXm ) );
                model->SetDistanceToCamera( camDist );
                model->UpdateAttachedVobs();
                vi->LastAniUpdateFrame = now;   // DrawGhostVobs re-runs UpdateAttachedVobs only if this is stale

                Engine::GAPI->GetTransparencyVobs().emplace_back(
                    camDist, vi->Vob->GetVobTransparency(), vi, nullptr );
            }
            continue;   // never joins the regular skinned draw, whether or not it was collected
        }

        // NOTE: UpdateMeshLibTexAniState is intentionally NOT called here. It mutates the model's SHARED texture
        // slots, so it's only meaningful immediately before drawing a specific instance's meshes (all instances
        // of a model share the slots). The MAIN-VIEW draw paths (DrawSkeletalDepthPrepass / DrawSkeletalColor)
        // call it per-record right before reading the materials — which is why FrameSkelDraw carries vobInfo.
        // The shadow-cascade recorder can't: it may run on a pool thread, where mutating Gothic's shared texani
        // state is unsafe. It reads the g_SkelMatSlots snapshot the cache-miss branch below takes instead.

        // Upload cache: skip straight to the cached GPU addresses / attachment records if this vob was already
        // prepared by an earlier cull pass this frame (e.g. the main view already prepared an NPC that a shadow
        // cascade also wants — its pose doesn't change between passes).
        auto cacheIt = g_SkelUploadCache.find( vi );
        if ( cacheIt == g_SkelUploadCache.end() ) {
            // Camera distance for the MMS morph-mesh gate on this vob's attachments (see the loop below). Measured
            // once per vob here, inside the cache-miss branch, so whichever pass prepares the vob first this frame
            // decides — the value is view-independent (always the player camera), like the pose data itself.
            float camDist;
            XMStoreFloat( &camDist, XMVector3Length( vi->Vob->GetPositionWorldXM() - camPosXm ) );
            const bool inMorphMeshRange = camDist < kMorphMeshMaxDistance;

            model->SetDistanceToCamera( 500 );
            if ( vi->LastAniUpdateFrame != now ) {
                vi->LastAniUpdateFrame = now;
                model->UpdateAttachedVobs();   // once/frame — this is why the pass can't just re-run in a prepass
            }
            
            model->UpdateMeshLibTexAniState();

            // Snapshot THIS instance's per-material alpha-clip diffuse SRV slots while the model's shared texani
            // slots still describe it (see [[skeletal-texani-shared-slots]]) — the shadow-cascade recorder can't
            // re-run UpdateMeshLibTexAniState from a pool thread, so it indexes this instead. Same order as
            // visual->SkeletalMeshes iterates, which is stable for the rest of the frame (the map isn't mutated
            // after ExtractSkeletalMeshFromVob above). On overflow the vob keeps matCount 0 and casts with the
            // conservative fallback (black diffuse, clipping PSO).
            SkelUploadCache entry;
            if ( const size_t numMats = visual->SkeletalMeshes.size(); g_SkelMatSlotCount + numMats <= kMaxSkelMatSlots ) {
                entry.matFirst = g_SkelMatSlotCount;
                for ( auto const& [mat, meshList] : visual->SkeletalMeshes ) {
                    zCTexture* matTex = mat ? mat->GetAniTexture() : nullptr;
                    g_SkelMatSlots[g_SkelMatSlotCount++] = { PackMaterialFx( ResolveShadowDiffuseSlot( matTex ), mat ),
                        ( matTex && TextureHeaders::HasAlpha( matTex ) ) || ( mat && mat->HasAlphaTest() ), matTex };
                }
                entry.matCount = static_cast<uint32_t>( numMats );
            } else if ( !g_SkelMatSlotsOverflowLogged ) {
                Logging::Wrn( "D3D12: skeletal material snapshot pool full ({} slots/frame); some NPC shadows lose their alpha cutout.",
                    kMaxSkelMatSlots );
                g_SkelMatSlotsOverflowLogged = true;
            }

            // Bone palette (object-space matrices) for the model's current animation pose. Needed for BOTH the
            // base skinned mesh AND the node-attachment world matrices, so compute it (and xmWorld) before either.
            boneCache.clear();
            model->GetBoneTransforms( &boneCache );
            UINT numBones = static_cast<UINT>( boneCache.size() );
            if ( numBones == 0 ) continue;
            if ( numBones > kSkeletalMaxBones ) numBones = kSkeletalMaxBones;

            // Sunk into deep ground snow (SnowTracks::ActorSink): the body and its attachments together, in every pass
            const XMMATRIX xmWorld = SnowTracks::SkeletalWorld( vi, model );

            // Once per vob per frame (one polygon lookup); it is what darkens skeletal meshes indoors (vertLighting).
            const float4 groundLight = SkeletalGroundLight( vi->Vob );
            const uint32_t attachFarField = vi->FarFieldColor || !GetStaticLightFarField().UsesEngineLight() ? vi->FarFieldColor
                : StaticLightFarField::MoverFarField( vi->Vob );
            const float envLight = GetStaticLightFarField().UsesEngineLight() ? groundLight.x : Engine::GAPI->GetVobEnvLight( vi->Vob );   // ModelColor.r: the env overlay's light

            // First-person hands: when the player model is set to hands-only (Gothic's own first-person
            // view mode), the base skinned mesh (the whole body) must NOT draw, and node attachments are
            // filtered to HAND-named nodes only (weapons/gloves) — further filtered below. Mirrors D3D11
            // DrawSkeletalMeshVob's GetDrawHandVisualsOnly gates exactly, including the G2 2.6 fix build's
            // exception: an engine patch at 0x57A694 that, when active, forces the base mesh to draw anyway
            // and additionally allows ARM-named nodes through the attachment filter.
            const bool rawHandsOnly = model->GetDrawHandVisualsOnly() != 0;
#ifdef BUILD_GOTHIC_2_6_fix
            const bool skipBaseMesh = rawHandsOnly && *reinterpret_cast<BYTE*>( 0x57A694 ) != 0x90;
#else
            const bool skipBaseMesh = rawHandsOnly;
#endif

            // Base skinned mesh — skipped entirely for attachment-only MOBs (empty SkeletalMeshes), or for
            // hands-only first-person models. Mirrors D3D11 DrawSkeletalMeshVobs, which guards its base pass
            // on !SkeletalMeshes.empty() && !GetDrawHandVisualsOnly() but always runs attachments.
            if ( !visual->SkeletalMeshes.empty() && !skipBaseMesh ) {
                // Instance record + both poses from the per-frame skeletal ring, uploaded ONCE here; every
                // consumer (prepass/color/shadow cascades/point cubes) addresses them through instRow. 256-byte
                // offsets keep the ring usable for the root-CBV bone binds of the inventory/preview pipelines.
                // A vob with no history yet (just spawned / first frame of a world) reuses the CURRENT pose as
                // its previous one, so its velocity computes as pure camera motion rather than as garbage.
                const std::vector<XMFLOAT4X4>& prevBones =
                    ( vi->HasValidPrevTransforms && vi->PrevBoneTransforms.size() >= numBones )
                        ? vi->PrevBoneTransforms : boneCache;
                const UINT instSize = static_cast<UINT>( sizeof( SkeletalInstanceGPU ) );
                const UINT boneSize = numBones * static_cast<UINT>( sizeof( XMFLOAT4X4 ) );
                const UINT instOff = AlignCB( m_SkeletalCBBufferOffset );
                const UINT boneOff = AlignCB( instOff + instSize );
                // Rest pose (the snow on characters sticks to the body, not to the animated pose: SkinVertices.hlsl
                // decides it from the rest-pose normal and height). Each node's model-space rest matrix is the
                // chain of the proto nodes' default transforms, in GetBoneTransforms' order of multiplication.
                const bool restPose = vi->VobHandle && Engine::GAPI->GetRendererState().RendererSettings.GroundSnow;
                const UINT restSize = restPose ? boneSize : 0u;
                if ( boneOff + boneSize * 2 + restSize > m_SkeletalCBBufferCapacity ) {
                    if ( !m_SkeletalCBOverflowLogged ) {
                        Logging::Wrn( "D3D12: skeletal CB ring overflow ({} bytes/frame). Some skeletal meshes dropped this frame.",
                                  m_SkeletalCBBufferCapacity );
                        m_SkeletalCBOverflowLogged = true;
                    }
                    break;
                }

                SkeletalInstanceGPU inst = {};
                XMStoreFloat4x4( &inst.World, xmWorld );
                // StoreVobPreviousTransforms (end of the previous frame) is what fills PrevWorldMatrix; before
                // its first run HasValidPrevTransforms is false and the current world doubles as the previous.
                XMStoreFloat4x4( &inst.PrevWorld, vi->HasValidPrevTransforms
                    ? XMLoadFloat4x4( &vi->PrevWorldMatrix ) : xmWorld );
                // ModelColor.w doubles as the focus-highlight sentinel — Skeletal.hlsl's PSMain reads it as i.col.a.
                const float focusSentinel = ( playerFocusVob && playerFocusVob == vi->Vob ) ? 2.0f + groundLight.w - std::floor( groundLight.w ) : groundLight.w;
                inst.ModelColor = XMFLOAT4( envLight, groundLight.y, groundLight.z, focusSentinel );
                inst.Fatness = model->GetModelFatness();
                inst.BoneRow = boneOff / kSkeletalRowBytes;
                inst.PrevBoneRow = ( boneOff + boneSize ) / kSkeletalRowBytes;
                inst.ActorWeather = SnowTracks::ActorWeather( vi->VobHandle );

                uint8_t* ringBase = m_SkeletalCBBufferPtr[frame];
                memcpy( ringBase + instOff, &inst, instSize );
                memcpy( ringBase + boneOff, boneCache.data(), boneSize );
                memcpy( ringBase + boneOff + boneSize, prevBones.data(), boneSize );
                if ( restPose ) {
                    static std::vector<XMFLOAT4X4> restCache;
                    restCache.resize( numBones );
                    float minY, maxY;
                    SnowTracks::RestPose( model, numBones, restCache.data(), minY, maxY );   // shared with D3D11
                    memcpy( ringBase + boneOff + boneSize * 2, restCache.data(), boneSize );
                    // World's fourth row is (0,0,0,1) and never read: it carries the rest palette's first row and the
                    // rest pose's node height range (include/SkeletalInstance.hlsl RestBoneRow; 0 = none)
                    const uint32_t restRow = ( boneOff + boneSize * 2 ) / kSkeletalRowBytes;
                    memcpy( &inst.World._41, &restRow, sizeof( restRow ) );
                    inst.World._42 = minY;
                    inst.World._43 = std::max( maxY, minY + 1.0f );
                    memcpy( ringBase + instOff, &inst, instSize );
                }
                m_SkeletalCBBufferOffset = boneOff + boneSize * 2 + restSize;

                // Into the skinned-mesh arena on first sight; drawn from there once the next flush landed it.
                // Before ReserveSkinned, which records each mesh's slot.
                for ( auto const& [mat, meshList] : visual->SkeletalMeshes ) {
                    for ( auto const& mesh : meshList ) {
                        if ( !mesh ) continue;
                        m_SkelArena->Request( mesh->ArenaSlot, mesh->Vertices.data(), static_cast<UINT>( mesh->Vertices.size() ),
                            mesh->Indices.data(), static_cast<UINT>( mesh->Indices.size() ) );
                    }
                }

                entry.instRow = instOff / kSkeletalRowBytes;
                entry.skinFirst = ReserveSkinned( visual, entry.instRow, entry.skinCount );
                entry.hasBaseMesh = true;
            }

            // Node attachments (weapons/heads/lamps/held items): world = modelWorld * boneMatrix[node]. Upload
            // each as a VOB instance into the VOB ring NOW (pre-cull) so it can be depth-prepassed, color-drawn
            // AND shadow-cast from one snapshot. Lazily convert the node visual on first sight (or if changed).
            SkeletalNodeAttachments& nodeAttachments = *vi->NodeAttachments;
            entry.attachFirst = static_cast<uint32_t>( g_SkelAttachPool.size() );
            zCArray<zCModelNodeInst*>* nodeList = model->GetNodeList();
            const int nodeCount = nodeList ? std::min<int>( static_cast<int>( boneCache.size() ), nodeList->NumInArray ) : 0;
            for ( int n = 0; n < nodeCount; ++n ) {
                zCModelNodeInst* node = nodeList->Array[n];
                if ( !node || !node->NodeVisual ) continue;   // no attachment on this node (e.g. sheathed weapon)

                // Hands-only first-person filter: only HAND-named nodes draw (the ARM exception is the
                // same 0x57A694 engine patch as the base-mesh gate above). Mirrors D3D11
                // DrawSkeletalMeshVob's per-attachment GetDrawHandVisualsOnly check.
                if ( rawHandsOnly ) {
                    std::string_view nodeName = node->ProtoNode ? node->ProtoNode->NodeName.ToView() : std::string_view();
#ifdef BUILD_GOTHIC_2_6_fix
                    if ( !nodeName.contains( "HAND" ) && (*reinterpret_cast<BYTE*>( 0x57A694 ) != 0x90 || !nodeName.contains( "ARM" )) ) {
#else
                    if ( !nodeName.contains( "HAND" ) ) {
#endif
                        continue;
                    }
                }

                // Extraction runs on a worker thread: unpacking the wedge lists and — dominating it —
                // creating this attachment's vertex/index/shadow-index buffers costs ~0.1ms per
                // D3D12MA::CreateResource, and an NPC walking into view brings several of them at once
                // (weapon + head morph mesh + held items). Doing that inline hitched the frame the NPC
                // spawned on, which is exactly what a player walking into town or a dense forest hits.
                // The attachment simply isn't drawn until the job lands (a frame or two later); the
                // Ready gate below is what enforces that. Note the visual-changed comparison is itself
                // gated on Ready, because the worker writes MeshVisualInfo::Visual as it finishes.
                auto it = nodeAttachments.find( n );
                if ( it == nodeAttachments.end() ) {
                    WorldConverter::ExtractNodeVisualAsync( n, node, nodeAttachments );
                    it = nodeAttachments.find( n );
                } else if ( !it->second.empty() && it->second[0]
                    && it->second[0]->GetIsReady()
                    && it->second[0]->Visual != node->NodeVisual ) {
                    WorldConverter::ExtractNodeVisualAsync( n, node, nodeAttachments );  // visual changed
                    it = nodeAttachments.find( n );
                }
                if ( it == nodeAttachments.end() ) continue;

                XMFLOAT4X4 attWorld;
                XMStoreFloat4x4( &attWorld, xmWorld * XMLoadFloat4x4( &boneCache[n] ) );
                // Motion vectors: the attachment's PREVIOUS world matrix is the previous model world times the
                // previous pose's matrix for this same node — an attachment inherits all of its motion from the
                // bone it hangs off, so this is what gives a swung weapon real velocity. Falls back to the
                // current matrix before StoreVobPreviousTransforms has ever run for this vob, or if the previous
                // pose has fewer nodes than the current one (a model swap mid-frame), so the worst case is
                // "no motion" rather than a bogus one. Leaving it zero — VobInstanceInfo is value-initialized
                // below — would reproject every attachment vertex to the world origin and paint the screen.
                XMFLOAT4X4 attPrevWorld = attWorld;
                if ( vi->HasValidPrevTransforms && static_cast<size_t>( n ) < vi->PrevBoneTransforms.size() ) {
                    XMStoreFloat4x4( &attPrevWorld,
                        XMLoadFloat4x4( &vi->PrevWorldMatrix ) * XMLoadFloat4x4( &vi->PrevBoneTransforms[n] ) );
                }
                for ( MeshVisualInfo* mvi : it->second ) {
                    if ( !mvi ) continue;
                    // Still being extracted on a worker thread — Meshes/MeshesByTexture are being written
                    // to right now, so skip this attachment entirely for this frame rather than race them.
                    if ( !mvi->GetIsReady() || !mvi->Visual ) continue;
                    const bool isMMS = strcmp( mvi->Visual->GetFileExtension( 0 ), ".MMS" ) == 0;
                    // MMS attachments only MORPH within kMorphMeshMaxDistance; beyond it they render as their
                    // undeformed rest mesh and carry no Fatness/Scaling, mirroring D3D11's `isMMS &&
                    // distance < 1000` morph branch. A real CPU/bandwidth saving on crowds, not just a
                    // visual nicety, whenever the deform still runs on the CPU.
                    const bool morphActive = isMMS && inMorphMeshRange;
                    // Fatness/Scaling inflate-along-normal (mirrors D3D11's VS_ExConstantBuffer_PerInstanceNode,
                    // VS_ExNode.hlsl: localPos = (pos + Fatness*normal) * Scaling). Only actively-morphing MMS
                    // attachments get a non-trivial value in D3D11 — a plain weapon/lamp/head attachment (and a
                    // beyond-range MMS one) is Fatness=0/Scaling=1, a no-op. Reuses the VobInstanceInfo wind
                    // fields (@132/@136) since node attachments never sway in the wind — see Vob.hlsl's
                    // VSMainAttach/VSDepthAttach, which reinterpret them as {Fatness, Scaling}.
                    const float attFatness = morphActive ? std::max<float>( 0.f, model->GetModelFatness() * 0.35f ) : 0.f;
                    const float attScaling = morphActive ? ( model->GetModelFatness() * 0.02f + 1.f ) : 1.f;
                    node->TexAniState.UpdateTexList();
                    if ( isMMS && !morphActive ) {
                        // Out of morph range: D3D11 still advances the morph mesh's TEXTURE animation for every
                        // MMS attachment regardless of distance (DrawSkeletalMeshVobs' `if (updateState)` block
                        // runs before its distance-gated morph branch), it just doesn't deform the geometry.
                        // UpdateMorphMeshVisual does this same UpdateTexList call itself, hence the else-branch.
                        reinterpret_cast<zCMorphMesh*>( mvi->Visual )->GetTexAniState()->UpdateTexList();
                    } else if ( morphActive ) {
                        // Facial morph meshes (heads) and bow/crossbow draw-animation meshes: deformation is done
                        // entirely by the original engine (zCMorphMesh::AdvanceAnis/CalcVertexPositions, opaque
                        // calls into Gothic's own compiled code) and re-uploaded into this MeshInfo's dynamic
                        // vertex buffer by UpdateMorphMeshVisual — backend-neutral (only touches GfxVertexBuffer::
                        // UpdateBuffer), so this is a straight reuse of the D3D11 path, not a reimplementation. Its
                        // own LastAniUpdateFrame guard already limits this to once per animation frame.
                        WorldConverter::UpdateMorphMeshVisual( mvi->Visual, mvi );
                    }
                    // A non-morphing .MMS draws the shared rest mesh rather than its own copy, which still
                    // holds the deformation from when it was last inside kMorphMeshMaxDistance. One MeshInfo
                    // per head type, so they batch. Falls back while the rest mesh is still being built.
                    MeshVisualInfo* drawVis = mvi;
                    if ( isMMS && !morphActive && mvi->RestVisual
                        && mvi->RestVisual->GetIsReady() ) {
                        drawVis = mvi->RestVisual;
                    }
                    const bool attBatchable = !isMMS || drawVis != mvi;

                    for ( auto const& [attMat, attMeshes] : drawVis->Meshes ) {
                        zCTexture* attTex = attMat ? attMat->GetAniTexture() : nullptr;
                        for ( auto const& attMesh : attMeshes ) {
                            if ( !attMesh || attMesh->Indices.empty() ) continue;

                            m_AttachArena->Request( attMesh->ArenaSlot, attMesh->Vertices.data(),
                                static_cast<UINT>( attMesh->Vertices.size() ), attMesh->Indices.data(),
                                static_cast<UINT>( attMesh->Indices.size() ) );
                            // Its arena copy is the conversion pose; RefreshDynamicVobArena mirrors this frame's deform.
                            if ( morphActive ) g_FrameMorphAttachMeshes.push_back( attMesh.get() );

                            const UINT instBytes = VobInstanceStride();
                            m_VobInstanceBufferOffset += ( instBytes - m_VobInstanceBufferOffset % instBytes ) % instBytes;
                            if ( m_VobInstanceBufferOffset + instBytes > m_VobInstanceBufferCapacity ) {
                                if ( !m_VobInstanceOverflowLogged ) {
                                    Logging::Wrn( "D3D12: VOB instance ring overflow (skeletal attachments dropped this frame)." );
                                    m_VobInstanceOverflowLogged = true;
                                }
                                break;
                            }
                            VobInstanceInfo vii = {};
                            PackAffine3x4( vii.world, attWorld );
                            PackAffine3x4( vii.prevWorld, attPrevWorld );
                            vii.color = StaticLightFarField::ComposeInstanceColor( groundLight.ToDWORD(), attachFarField,
                                attachFarField && GetStaticLightFarField().IsActive() );
                            // Focus-highlight bit for node-attached MOBs (tree-saw trunks, beds) — mirrors Vob.hlsl's VSMainAttach.
                            vii.GP_Slot |= ( playerFocusVob && playerFocusVob == vi->Vob ) ? ( 1u << 31 ) : 0u;
                            vii.windStrenth = attFatness;             // reinterpreted as Fatness — see VSMainAttach
                            vii.canBeAffectedByPlayer = attScaling;   // reinterpreted as Scaling — see VSMainAttach
                            const UINT instOffset = m_VobInstanceBufferOffset;
                            memcpy( m_VobInstanceBufferPtr[frame] + instOffset, &vii, instBytes );
                            m_VobInstanceBufferOffset += instBytes;
                            // Diffuse SRV heap slot resolved HERE (main thread) so the MT shadow-cascade recorder
                            // never has to read Gothic texture state; the main-view prepass/color paths still use
                            // attTex directly because they CacheIn, which a shadow-only alpha cutout deliberately
                            // must not do.
                            g_SkelAttachPool.push_back( { attMesh.get(), attTex, instOffset / instBytes, vi->Vob,
                                PackMaterialFx( ResolveShadowDiffuseSlot( attTex ), attMat ),
                                attTex && TextureHeaders::HasAlpha( attTex ), vii, attBatchable, attMat, attMesh->ArenaSlot.Get() } );
                        }
                    }
                }
            }

            entry.attachCount = static_cast<uint32_t>( g_SkelAttachPool.size() ) - entry.attachFirst;
            cacheIt = g_SkelUploadCache.emplace( vi, entry ).first;
        }

        const SkelUploadCache& cached = cacheIt->second;
        const std::span<const FrameAttachDraw> cachedAttach( g_SkelAttachPool.data() + cached.attachFirst, cached.attachCount );
        if ( numCascades > 1 ) {
            // Multi-cascade: fan the (already-uploaded) records out to every cascade this vob is visible in.
            for ( UINT fi = 0; fi < numCascades; ++fi ) {
                if ( (cascadeMask & (1u << fi)) == 0 ) continue;
                if ( cached.hasBaseMesh )
                    m_ShadowMap.SkelDraws[fi].push_back( { vi, visual, cached.instRow, cached.matFirst, cached.matCount, cached.skinFirst, cached.skinCount } );
                m_ShadowMap.AttachDraws[fi].insert( m_ShadowMap.AttachDraws[fi].end(), cachedAttach.begin(), cachedAttach.end() );
            }
        } else {
            if ( cached.hasBaseMesh )
                outSkel.push_back( { vi, visual, cached.instRow, cached.matFirst, cached.matCount, cached.skinFirst, cached.skinCount } );
            outAttach.insert( outAttach.end(), cachedAttach.begin(), cachedAttach.end() );
        }
    }
}


void D3D12GraphicsEngine::DrawSkeletalDepthPrepass() {
    D3D12PipelineState& pipes = ScenePipes();
    // P2.9b-4b (pre-cull): lay down skeletal base-mesh + node-attachment depth into the Forward+ opaque prepass
    // so the tiled light cull bounds tiles to NPCs/monsters (fixing the static near-skeletal cutoff). Depth-only;
    // consumes the shared records. Base meshes via m_Pipelines.Skeletal.DepthPrepassPSO (skinned), attachments via
    // m_Pipelines.World.DepthPrepassVobPSO (packed vertex + instance) — both read only b0 + t0/s0, so no BindFrameLights.
    m_SkelPrepassVis = m_AttachPrepassVis = false;
    if ( !m_FrameOpen || !m_DepthBuffer ) return;
    if ( m_SkeletalDrawCount == 0 && m_AttachDrawCount == 0 ) return;

    // Shared by both blocks below (base meshes bind it at b9 off Skeletal.RootSig, attachments at b5 off
    // World.RootSig — same struct, different signature occupancy). See D3D12Motion.cpp.
    const D3D12_GPU_VIRTUAL_ADDRESS motionCb = GetMotionCbAddress();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };

    // Base skinned meshes (depth only) — one ExecuteIndirect over the command set BuildSkeletalDrawCommands
    // filled (the same set the color pass draws; PSDepthClip only reads b6's diffuse index for the alpha
    // cutout and ignores the normal/ORM constants each command also carries).
    if ( m_SkeletalDrawCount > 0 && m_SkeletalDrawOnlyCmdSig && m_SkeletalDrawArgs[m_FrameIndex]
        && pipes.Skeletal.DepthPrepassPSO && pipes.Skeletal.RootSig && m_SkelArena->Ready() ) {
        DX_ZONE( m_CmdList.Get(), "Depth Prepass (skeletal)" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "Depth Prepass (skeletal)" );
        // Motion vectors + normals — see DrawDepthPrepass. The posed previous-frame position (SkinVertices.hlsl)
        // gives NPCs true per-vertex velocity on limbs.
        const bool skelGbuf = motionCb && PrepassWritesGBuffer();
        m_SkelPrepassVis = skelGbuf && VisBufferActive();
        // See DrawDepthPrepass: opaque prefix with no pixel shader (G-buffer: the clip-free twin), alpha-tested
        // suffix with the clipping one.
        const D3D12PipelineState::SkeletalPipeline& sp = pipes.Skeletal;
        Rhi::PipelineState* const clipPso = skelGbuf ? sp.DepthPrepassGBufPSO.Get()
                                                     : sp.DepthPrepassPSO.Get();
        Rhi::PipelineState* const opaquePso = skelGbuf
            ? OpaqueGBufPick( sp.DepthPrepassGBufPSO.Get(), nullptr,
                              sp.DepthPrepassGBufOpaquePSO.Get(), nullptr )
            : ( sp.DepthPrepassNoAlphaPSO ? sp.DepthPrepassNoAlphaPSO.Get() : clipPso );
        const bool splitAlpha = opaquePso != clipPso;
        // SKEL_CMD_STREAM twins: draw-only commands, the per-draw data from the command stream (slot 2).
        Rhi::PipelineState* const streamClip = skelGbuf ? sp.DepthPrepassGBufPSOStream.Get() : sp.DepthPrepassPSOStream.Get();
        Rhi::PipelineState* const streamOpaque = !splitAlpha ? streamClip
            : ( skelGbuf ? sp.DepthPrepassGBufOpaquePSOStream.Get() : sp.DepthPrepassNoAlphaPSOStream.Get() );
        const bool stream = m_VertexPullWorld && streamClip && streamOpaque;
        // Skinned instancing: one draw per IndexClass run (EmitSkeletalBatches) instead of one per command.
        const bool batched = stream && SkelInstancingOn();
        Rhi::CommandSignature* const sig = batched ? m_SkeletalBatchCmdSig.Get() : m_SkeletalDrawOnlyCmdSig.Get();
        Rhi::Resource* const argRes = batched ? m_SkeletalBatchArgs[m_FrameIndex].Get() : m_SkeletalDrawArgs[m_FrameIndex].Get();
        const UINT64 off = batched ? 0 : offsetof( SkeletalDrawCommand, Draw );
        const UINT64 stride = batched ? sizeof( D3D12_DRAW_INDEXED_ARGUMENTS ) : sizeof( SkeletalDrawCommand );
        const UINT total = batched ? m_SkeletalBatchCount : m_SkeletalDrawCount;
        const UINT opaque = batched ? m_SkeletalOpaqueBatchCount : m_SkeletalOpaqueDrawCount;
        if ( stream ) {
        m_CmdList->SetPipelineState( streamOpaque );
        m_CmdList->SetGraphicsRootSignature( pipes.Skeletal.RootSig.Get() );
        m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
        if ( skelGbuf ) m_CmdList->SetGraphicsRootConstantBufferView( 7, motionCb );   // b9 MotionCB
        m_CmdList->RSSetViewports( 1, &vp );
        m_CmdList->RSSetScissorRects( 1, &sc );
        m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        BindSkinnedGeometry( m_CmdList, 1, pipes.Skeletal.PullRootParam );
        BindSkelCmdStream( m_CmdList, m_SkeletalDrawArgs[m_FrameIndex].Get() );
        // Draw-only commands into the arena; instance row, vertex base and material come from the command stream.
        if ( !splitAlpha ) {
            m_CmdList->ExecuteIndirect( sig, total, argRes, off, nullptr, 0 );
        } else {
            if ( opaque > 0 ) {
                m_CmdList->ExecuteIndirect( sig, opaque, argRes, off, nullptr, 0 );
            }
            if ( total > opaque ) {
                m_CmdList->SetPipelineState( streamClip );
                m_CmdList->ExecuteIndirect( sig, total - opaque, argRes, off + static_cast<UINT64>( opaque ) * stride, nullptr, 0 );
            }
        }
        }
    }

    // Node attachments (depth only) through the VOB attachment depth PSO (Fatness/Scaling variant — see
    // Vob.hlsl's VSDepthAttach; must match DrawSkeletalColor's attachment PSO choice or the prepass depth
    // won't reflect the same inflate/scale as the color pass, the same class of bug the wind fix addressed).
    if ( m_AttachDrawCount > 0 && m_VobDrawOnlyCmdSig && m_AttachDrawArgs[m_FrameIndex]
        && pipes.World.DepthPrepassVobAttachPSO && pipes.World.RootSig && m_AttachArena->Ready() ) {
        DX_ZONE( m_CmdList.Get(), "Depth Prepass (attachments)" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "Depth Prepass (attachments)" );
        const bool attachGbuf = motionCb && PrepassWritesGBuffer();
        m_AttachPrepassVis = attachGbuf && VisBufferActive();
        // See DrawDepthPrepass: opaque prefix with no pixel shader (G-buffer: the clip-free twin), alpha-tested
        // suffix with the clipping one.
        const D3D12PipelineState::WorldPipeline& wp = pipes.World;
        Rhi::PipelineState* const clipPso = attachGbuf ? wp.DepthPrepassVobAttachGBufPSO.Get()
                                                       : wp.DepthPrepassVobAttachPSO.Get();
        Rhi::PipelineState* const opaquePso = attachGbuf
            ? OpaqueGBufPick( wp.DepthPrepassVobAttachGBufPSO.Get(), nullptr,
                              wp.DepthPrepassVobAttachGBufOpaquePSO.Get(), nullptr )
            : ( wp.DepthPrepassVobAttachNoAlphaPSO ? wp.DepthPrepassVobAttachNoAlphaPSO.Get() : clipPso );
        const bool attachSplit = opaquePso != clipPso;
        // VOB_CMD_STREAM: per-draw data from the attachment list itself (vertex slot 2), draw-only signature.
        Rhi::PipelineState* const streamClip = attachGbuf ? wp.DepthPrepassVobAttachGBufPSOStream.Get() : wp.DepthPrepassVobAttachPSOStream.Get();
        Rhi::PipelineState* const streamOpaque = !attachSplit ? streamClip
            : attachGbuf ? wp.DepthPrepassVobAttachGBufOpaquePSOStream.Get() : wp.DepthPrepassVobAttachNoAlphaPSOStream.Get();
        const bool stream = m_VertexPullWorld && streamClip && streamOpaque;
        Rhi::PipelineState* const attachClip = streamClip;
        Rhi::CommandSignature* const sig = m_VobDrawOnlyCmdSig.Get();
        constexpr UINT64 off = offsetof( VobDrawCommand, Draw );
        if ( stream ) {
        m_CmdList->SetPipelineState( streamOpaque );
        m_CmdList->SetGraphicsRootSignature( pipes.World.RootSig.Get() );
        m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
        if ( attachGbuf ) m_CmdList->SetGraphicsRootConstantBufferView( 13, motionCb );   // b5 MotionCB
        // VSDepthAttach never reads b4, but bind the frame-global wind baseline anyway so the parameter is never left
        // undefined for a later pass on this root sig.
        m_CmdList->SetGraphicsRoot32BitConstants( 11, 12, &m_WindBuffer, 0 );
        m_CmdList->RSSetViewports( 1, &vp );
        m_CmdList->RSSetScissorRects( 1, &sc );
        m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        BindAttachArena( m_CmdList, pipes.World.VobPull );
        BindVobCmdStream( m_AttachDrawArgs[m_FrameIndex].Get() );
        if ( !attachSplit ) {
            m_CmdList->ExecuteIndirect( sig, m_AttachDrawCount, m_AttachDrawArgs[m_FrameIndex].Get(), off, nullptr, 0 );
        } else {
            if ( m_AttachOpaqueDrawCount > 0 ) {
                m_CmdList->ExecuteIndirect( sig, m_AttachOpaqueDrawCount, m_AttachDrawArgs[m_FrameIndex].Get(), off, nullptr, 0 );
            }
            if ( m_AttachDrawCount > m_AttachOpaqueDrawCount ) {
                m_CmdList->SetPipelineState( attachClip );
                m_CmdList->ExecuteIndirect( sig, m_AttachDrawCount - m_AttachOpaqueDrawCount, m_AttachDrawArgs[m_FrameIndex].Get(),
                    off + static_cast<UINT64>( m_AttachOpaqueDrawCount ) * sizeof( VobDrawCommand ), nullptr, 0 );
            }
        }
        }
    }
}


void D3D12GraphicsEngine::DrawSkeletalColor() {
    D3D12PipelineState& pipes = ScenePipes();
    // P2.9b-4b (post-cull): draw the skeletal base meshes + node attachments collected by PrepareFrameSkeletals,
    // lit through the tile grid. Base via m_Pipelines.Skeletal.PSO, attachments via m_Pipelines.World.VobPSO — same PSOs/binds as before the
    // 4b split, just consuming the shared records (no re-upload, no re-run of the once/frame animation update).
    if ( !m_FrameOpen || !pipes.Skeletal.PSO || !pipes.Skeletal.RootSig || !m_DepthBuffer ) return;
    if ( m_SkeletalDrawCount == 0 && m_AttachDrawCount == 0 ) return;

    GothicRendererState& rs = Engine::GAPI->GetRendererState();

    // Reversed-Z ViewProj (identical derivation to DrawWorldMesh / DrawVobsInstanced).
    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = rs.TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    const FogConstants fog = MakeFogConstants();
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };

    // With [Display] VisBufferResolve both lists are shaded from the visibility buffer instead (D3D12VisResolve.cpp).
    const bool skelResolved = SceneVisResolve() && m_SkeletalDrawCount > 0 && SceneVisResolve()->ResolveSkeletal( viewProj );
    const bool attachResolved = SceneVisResolve() && m_AttachDrawCount > 0 && SceneVisResolve()->ResolveVobs( viewProj, true );

    // Base skinned meshes (lit) — one ExecuteIndirect over the shared command set (see the prepass).
    if ( !skelResolved && m_SkeletalDrawCount > 0 && m_SkeletalDrawOnlyCmdSig && m_SkeletalDrawArgs[m_FrameIndex] && m_SkelArena->Ready()
        && m_VertexPullWorld && pipes.Skeletal.PSOStream ) {
        DX_ZONE( m_CmdList.Get(), "Draw skeletal" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw skeletal" );
        // SKEL_CMD_STREAM: the per-draw data from the command list (vertex slot 2), draw-only signature, and the
        // skinned-instancing batches when the prepass draws them.
        const bool batched = SkelInstancingOn();
        m_CmdList->SetPipelineState( DryTwin( m_ActorsDry, pipes.Skeletal.DryPSOStream, pipes.Skeletal.PSOStream ) );
        m_CmdList->SetGraphicsRootSignature( pipes.Skeletal.RootSig.Get() );
        m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
        m_CmdList->SetGraphicsRoot32BitConstants( 3, 8, &fog, 0 );   // b3 fog
        BindFrameLights( 4, 5, 6 );   // light SRV(t1)+count(b4)+cluster-mask(t2) — MUST set all (see BindFrameLights)
        m_CmdList->SetGraphicsRootConstantBufferView( 8, m_ShadowCBGpu[m_FrameIndex] );        // b5 shadow CB
        m_CmdList->SetGraphicsRootDescriptorTable( 9, GetSrvGpuHandle( m_ShadowMap.GetSrvSlot() ) );    // t4 shadow map
        m_CmdList->SetGraphicsRootDescriptorTable( 10, GetSrvGpuHandle( m_PointShadows.GetStaticSrvSlot() ) ); // t5 point-shadow cubes
        m_CmdList->SetGraphicsRoot32BitConstants( 12, 1, &m_ActiveAOMaskSrvSlot, 0 );   // b8 AOCB (simple SSAO mask)
        m_CmdList->RSSetViewports( 1, &vp );
        m_CmdList->RSSetScissorRects( 1, &sc );
        m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        BindSkinnedGeometry( m_CmdList, 1, pipes.Skeletal.PullRootParam );
        BindSkelCmdStream( m_CmdList, m_SkeletalDrawArgs[m_FrameIndex].Get() );
        if ( batched ) {
            m_CmdList->ExecuteIndirect( m_SkeletalBatchCmdSig.Get(), m_SkeletalBatchCount, m_SkeletalBatchArgs[m_FrameIndex].Get(), 0, nullptr, 0 );
        } else {
            m_CmdList->ExecuteIndirect( m_SkeletalDrawOnlyCmdSig.Get(), m_SkeletalDrawCount,
                m_SkeletalDrawArgs[m_FrameIndex].Get(), offsetof( SkeletalDrawCommand, Draw ), nullptr, 0 );
        }
    }

    // Node attachments (lit) through the VOB attachment PSO (Fatness/Scaling variant — see Vob.hlsl's
    // VSMainAttach; non-morph attachments get Fatness=0/Scaling=1, a no-op, so this is a drop-in replacement
    // for the plain VobPSO). BindFrameLights() is REQUIRED — the VOB PS reads the light count/grid, so an
    // unbound count would run the loop on garbage → GPU TDR hang.
    if ( !attachResolved && m_AttachDrawCount > 0 && m_VobDrawOnlyCmdSig && m_AttachDrawArgs[m_FrameIndex]
        && m_VertexPullWorld && pipes.World.VobAttachPSOStream && pipes.World.RootSig && m_AttachArena->Ready() ) {
        DX_ZONE( m_CmdList.Get(), "Draw attachments" );
        TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw attachments" );
        m_CmdList->SetPipelineState( DryTwin( m_SceneDry, pipes.World.VobAttachDryPSOStream, pipes.World.VobAttachPSOStream ) );
        m_CmdList->SetGraphicsRootSignature( pipes.World.RootSig.Get() );
        m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
        m_CmdList->SetGraphicsRoot32BitConstants( 2, 8, &fog, 0 );   // b1 fog (VOB root sig)
        BindFrameLights();
        m_CmdList->SetGraphicsRootConstantBufferView( 7, m_ShadowCBGpu[m_FrameIndex] );        // b3 shadow CB
        m_CmdList->SetGraphicsRootDescriptorTable( 8, GetSrvGpuHandle( m_ShadowMap.GetSrvSlot() ) );    // t4 shadow map
        m_CmdList->SetGraphicsRootDescriptorTable( 9, GetSrvGpuHandle( m_PointShadows.GetStaticSrvSlot() ) ); // t5 point-shadow cubes
        m_CmdList->SetGraphicsRoot32BitConstants( 12, 1, &m_ActiveAOMaskSrvSlot, 0 );   // b7 AOCB (simple SSAO mask)
        m_CmdList->SetGraphicsRoot32BitConstants( 11, 12, &m_WindBuffer, 0 );   // frame-global wind baseline, see the prepass
        m_CmdList->RSSetViewports( 1, &vp );
        m_CmdList->RSSetScissorRects( 1, &sc );
        m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        // Draw-only commands into the arena; each one's { normal, ORM, diffuse } material from the command stream.
        BindAttachArena( m_CmdList, pipes.World.VobPull );
        BindVobCmdStream( m_AttachDrawArgs[m_FrameIndex].Get() );
        m_CmdList->ExecuteIndirect( m_VobDrawOnlyCmdSig.Get(), m_AttachDrawCount,
            m_AttachDrawArgs[m_FrameIndex].Get(), offsetof( VobDrawCommand, Draw ), nullptr, 0 );
    }

    // Counted once at build time (BuildSkeletalDrawCommands) rather than per draw — the commands are submitted
    // wholesale now, so there is no per-mesh CPU site left to accumulate from.
    rs.RendererInfo.FrameDrawnTriangles += m_SkeletalDrawnTriangles;
}
