// D3D12GraphicsEngine — rain/snow particle system (D3D12 rain parity port, step 1: GPU particle
// buffers + the compute advance pass only; no visible draw yet, see the plan's staged increments).
// Mirrors D3D11Effect::DrawRain_CS's data model (RainParticleDynamic/Static, WorldObjects.h) but binds
// both buffers via ROOT SRV/UAV (see D3D12PipelineState::AdvanceRain) instead of D3D11's dual VBV+SRV
// bind — a StructuredBuffer read/write never needs a descriptor-heap slot, only Texture2D-shaped
// resources do.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12SnowTracks.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../WorldObjects.h"
#include "../WorldConverter.h"
#include "../oCGame.h"
#include "../GSky.h"
#include "../zCSkyController_Outdoor.h"
#include "../DDSArrayLoader.h"
#include "../ThreadPool.h"
#include "../Toolbox.h"
#include "../zCMaterial.h"
#include "../zCTexture.h"
#include "../TextureHeaders.h"
#include "../D3D7/MyDirectDrawSurface7.h"
#include "D3D12Texture.h"
#include "D3D12VertexBuffer.h"
#include "D3D12RenderQueue.h"   // D3D12RenderQueue — the VOB rain-caster collection target

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"
#include "../WorldMeshSection.h"
#include "D3D12VobArena.h"
#include "D3D12GpuScene.h"
#include "D3D12GpuWorld.h"

namespace {
    const float2 snowScale( 3.0f, 3.0f );
    const float2 rainScale( 30.0f / 10.0f, 30.0f / 2.0f );
    constexpr float kSnowSpeedFactor = 0.15f;

    bool IsSnowWeather() {
        return oCGame::GetGame()
            && oCGame::GetGame()->_zCSession_world
            && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()
            && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()->GetWeatherType() == zTWEATHER_SNOW;
    }

    // Same generation as D3D11Effect::FillRandomRaindropData (D3D11Effect.cpp:53-96) — duplicated rather
    // than shared, since D3D11Effect is a D3D11-only class and the D3D12 backend must not depend on it.
    void FillRandomRaindropData( std::vector<RainParticleDynamic>& dynamicData, std::vector<RainParticleStatic>& staticData ) {
        const float radius = Engine::GAPI->GetRendererState().RendererSettings.RainRadiusRange;
        const float height = Engine::GAPI->GetRendererState().RendererSettings.RainHeightRange;
        const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();

        for ( size_t i = 0; i < dynamicData.size(); i++ ) {
            float seedX, seedZ;
            bool inside = false;
            while ( !inside ) {
                seedX = Toolbox::frand() - 0.5f;
                seedZ = Toolbox::frand() - 0.5f;
                if ( sqrt( seedX * seedX + seedZ * seedZ ) <= 0.5f ) inside = true;
            }
            seedX *= radius;
            seedZ *= radius;
            const float seedY = Toolbox::frand() * height;

            const float speedX = 40.0f * (Toolbox::frand() / 20.0f);
            const float speedZ = 40.0f * (Toolbox::frand() / 20.0f);
            const float speedY = 40.0f * (Toolbox::frand() / 10.0f);

            RainParticleDynamic& dyn = dynamicData[i];
            dyn.position = float3( seedX + camPos.x, seedY + camPos.y, seedZ + camPos.z );
            dyn.velocity = XMFLOAT3( speedX, speedY, speedZ );

            RainParticleStatic& stat = staticData[i];
            stat.seed = float3( seedX, seedY, seedZ );
            stat.randomBrightness = Toolbox::frand();

            short* s = reinterpret_cast<short*>(&stat.drawMode);
            s[0] = static_cast<short>( floor( Toolbox::frand() * 8 + 1 ) );
            s[1] = static_cast<short>( floor( Toolbox::frand() * 0xFFFF ) );
        }
    }
}

bool D3D12GraphicsEngine::CreateRainBuffers( UINT numParticles ) {
    m_RainBuffersReady = false;
    Rhi::Device* device = m_Rhi.Get();
    if ( !device || numParticles == 0 ) return false;

    // The draw's VS constants go through root CBVs: as root constants, NVIDIA's VS read b1 from b3's data.
    if ( !m_RainDrawCB[0] ) {
        D3D12_RESOURCE_DESC cbDesc = {};
        cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbDesc.Width = 768;
        cbDesc.Height = 1;
        cbDesc.DepthOrArraySize = 1;
        cbDesc.MipLevels = 1;
        cbDesc.Format = DXGI_FORMAT_UNKNOWN;
        cbDesc.SampleDesc.Count = 1;
        cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for ( UINT i = 0; i < kBackBufferCount; ++i ) {
            void* mapped = nullptr;
            D3D12_RANGE noRead = { 0, 0 };
            if ( FAILED( CreateGpuReadRing( cbDesc, m_RainDrawCB[i], GpuRing::Constants ) )
                || FAILED( m_RainDrawCB[i]->Map( 0, &noRead, &mapped ) ) ) {
                Logging::Wrn( "D3D12: failed to create the rain draw constant buffer." );
                for ( UINT j = 0; j <= i; ++j ) { m_RainDrawCB[j].Reset(); m_RainDrawCBMapped[j] = nullptr; }
                return false;
            }
            m_RainDrawCB[i]->SetName( L"RainDrawCB" );
            m_RainDrawCBMapped[i] = static_cast<uint8_t*>( mapped );
        }
    }

    // A settings change rebuilds mid-game: frames in flight may still read the old buffers.
    if ( m_RainBufferStatic ) QueueResourceForRelease( std::move( m_RainBufferStatic ) );
    if ( m_RainBufferDynamic ) QueueResourceForRelease( std::move( m_RainBufferDynamic ) );
    m_RainDynamicInReadState = false;

    // 128-thread groups, like D3D11Effect::DrawRain_CS (D3D11Effect.cpp:323).
    const UINT alignedCount = ((numParticles + 127) / 128) * 128;

    std::vector<RainParticleDynamic> dynamicParticles( alignedCount );
    std::vector<RainParticleStatic> staticParticles( alignedCount );
    FillRandomRaindropData( dynamicParticles, staticParticles );

    // --- Static (immutable) buffer: persistently-mapped UPLOAD heap, written once, read via root SRV.
    // Mirrors CreateLightBuffer's per-frame StructuredBuffer pattern, minus the per-frame rewrite. ---
    {
        D3D12MA::ALLOCATION_DESC uploadHeap = {};
        uploadHeap.HeapType = DefaultUploadHeapType;

        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(staticParticles.size()) * sizeof( RainParticleStatic );
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if ( FAILED( m_Rhi->CreateResource( uploadHeap.HeapType, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, m_RainBufferStatic.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: failed to create the rain static-particle buffer." );
            return false;
        }
        m_RainBufferStatic->SetName( L"RainBufferStatic" );

        void* mapped = nullptr;
        D3D12_RANGE noRead = { 0, 0 };
        if ( FAILED( m_RainBufferStatic->Map( 0, &noRead, &mapped ) ) ) return false;
        memcpy( mapped, staticParticles.data(), bd.Width );
        m_RainBufferStatic->Unmap( 0, nullptr );
    }

    // --- Dynamic (mutable) buffer: DEFAULT-heap UAV, initial data copied in via UploadBufferData (same
    // idiom D3D12VertexBuffer's static path uses — created in COMMON so the copy-queue's CopyBufferRegion
    // can target it via buffer state promotion; flips to UNORDERED_ACCESS once, in AdvanceRain()). ---
    {
        D3D12MA::ALLOCATION_DESC heapDefault = {};
        heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(dynamicParticles.size()) * sizeof( RainParticleDynamic );
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, m_RainBufferDynamic.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: failed to create the rain dynamic-particle buffer." );
            return false;
        }
        m_RainBufferDynamic->SetName( L"RainBufferDynamic" );

        if ( !UploadBufferData( m_RainBufferDynamic.Get(), dynamicParticles.data(), bd.Width ) ) {
            Logging::Wrn( "D3D12: failed to upload initial rain dynamic-particle data." );
            return false;
        }
        m_RainDynamicNeedsInitialBarrier = true;
    }

    m_RainParticleCount = alignedCount;
    m_RainBuffersReady = true;
    return true;
}

void D3D12GraphicsEngine::AdvanceRain() {
    if ( !m_FrameOpen || !m_Pipelines.AdvanceRain.PSO || !m_Pipelines.AdvanceRain.RootSig ) return;

    auto& state = Engine::GAPI->GetRendererState();
    // Matches D3D11's actual gate exactly (D3D11GraphicsEngine.cpp:4274): the whole rain pass is keyed
    // off RainFXWeight alone. RendererSettings.EnableRain is a DIFFERENT, Gothic-engine-side toggle
    // (GothicAPI.cpp:601, native rain spawn/sound suppression) — not the GD3D11 GPU rain draw's switch.
    if ( Engine::GAPI->GetRainFXWeight() <= 0.0f ) return;
    PollRainTextures( IsSnowWeather() );   // the weight ramps up from 0, so the async load hides behind it

    const UINT numParticles = state.RendererSettings.RainNumParticles;
    if ( numParticles == 0 ) return;

    // Dirty-check + (re)build, mirroring D3D11Effect::DrawRain_CS (D3D11Effect.cpp:314-316): rebuild
    // whenever radius/height change, or the 128-aligned particle count changes.
    const float radius = state.RendererSettings.RainRadiusRange;
    const float height = state.RendererSettings.RainHeightRange;
    const UINT alignedCount = ((numParticles + 127) / 128) * 128;
    if ( !m_RainBuffersReady || m_RainLastRadius != radius || m_RainLastHeight != height
        || m_RainParticleCount != alignedCount ) {
        if ( !CreateRainBuffers( numParticles ) ) return;
        m_RainLastRadius = radius;
        m_RainLastHeight = height;
        m_RainLastNumParticles = numParticles;
    }
    if ( !m_RainBuffersReady ) return;

    DX_ZONE( m_CmdList.Get(), "AdvanceRain" );

    // Establish the invariant DrawRainParticles relies on — by the time AdvanceRain returns (buffers
    // ready), m_RainBufferDynamic is always in UNORDERED_ACCESS, whether or not the CS actually dispatched
    // this frame (RainMoveParticles/pause only skip the dispatch below, never this state fixup) —
    // otherwise a paused/stationary first frame would leave the buffer in COMMON/NON_PIXEL_SHADER_RESOURCE
    // with no dispatch ever running to flip it, and the draw's SRV read would be reading stale state.
    if ( m_RainDynamicNeedsInitialBarrier ) {
        m_CmdList->TransitionBarrier( m_RainBufferDynamic.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        m_RainDynamicNeedsInitialBarrier = false;
    } else if ( m_RainDynamicInReadState ) {
        // DrawRainParticles left it in NON_PIXEL_SHADER_RESOURCE last frame — flip back before this CS writes it.
        m_CmdList->TransitionBarrier( m_RainBufferDynamic.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        m_RainDynamicInReadState = false;
    }

    if ( !(state.RendererSettings.RainMoveParticles && !Engine::GAPI->IsGamePaused()) ) return;

    auto velocity = state.RendererSettings.RainGlobalVelocity;
    if ( IsSnowWeather() ) {
        velocity = XMFLOAT3( velocity.x * kSnowSpeedFactor, velocity.y * kSnowSpeedFactor, velocity.z * kSnowSpeedFactor );
    }

    struct AdvanceRainCB {
        float LightX, LightY, LightZ, FPS;
        float CamX, CamY, CamZ, Radius;
        float Height, VelX, VelY, VelZ;
        int   MoveCount; float Pad0, Pad1, Pad2;
    };
    const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
    AdvanceRainCB cb = {
        0.0f, 0.0f, 0.0f, static_cast<float>(state.RendererInfo.FPS),
        camPos.x, camPos.y, camPos.z, radius,
        height, velocity.x, velocity.y, velocity.z,
        static_cast<int>(numParticles), 0.0f, 0.0f, 0.0f
    };

    m_CmdList->SetPipelineState( m_Pipelines.AdvanceRain.PSO.Get() );
    m_CmdList->SetComputeRootSignature( m_Pipelines.AdvanceRain.RootSig.Get() );
    m_CmdList->SetComputeRoot32BitConstants( 0, 16, &cb, 0 );
    m_CmdList->SetComputeRootShaderResourceView( 1, m_RainBufferStatic->GetGPUVirtualAddress() );
    m_CmdList->SetComputeRootUnorderedAccessView( 2, m_RainBufferDynamic->GetGPUVirtualAddress() );
    m_CmdList->Dispatch( (numParticles + 127) / 128, 1, 1 );
}

void D3D12GraphicsEngine::DrawRainParticles() {
    // Rain/snow billboard draw. Slots where D3D11 draws rain: after the frame's regular PFX particles,
    // before ghost VOBs/post-FX — alpha-blended, depth-tested, no depth-write.
    if ( !m_FrameOpen || !m_Pipelines.RainDraw.PSO || !m_Pipelines.RainDraw.RootSig || !m_DepthBuffer ) return;

    auto& state = Engine::GAPI->GetRendererState();
    if ( !m_RainBuffersReady ) return;
    if ( !m_RainShadowResourcesReady ) return;   // VSMain unconditionally samples the rain shadowmap now
    if ( Engine::GAPI->GetRainFXWeight() <= 0.0f ) return;   // matches D3D11's actual gate (D3D11GraphicsEngine.cpp:4274) — RendererSettings.EnableRain is a different, Gothic-engine-side toggle (see AdvanceRain's comment)

    const UINT numParticles = state.RendererSettings.RainNumParticles;
    if ( numParticles == 0 ) return;

    const bool isSnow = IsSnowWeather();
    const UINT texArraySlot = isSnow ? m_SnowTextureArraySrvSlot : m_RainTextureArraySrvSlot;
    if ( texArraySlot == UINT_MAX ) return;

    DX_ZONE( m_CmdList.Get(), "DrawRainParticles" );

    // Flip the dynamic buffer UAV -> NON_PIXEL_SHADER_RESOURCE for the VS's root-SRV read (AdvanceRain
    // guarantees it's in UNORDERED_ACCESS by the time it returns, whether or not it actually dispatched).
    {
        m_CmdList->TransitionBarrier( m_RainBufferDynamic.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
        m_RainDynamicInReadState = true;
    }

    // ViewProj — same plain (non-jittered) derivation DrawParticleEffects uses (particle positions are
    // world-space; TAA jitter isn't threaded through this pass, matching the D3D11 rain draw either).
    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    // Matches DrawParticleEffects's exact construction order (proj, view) — this codebase's row-major-
    // stored/column-major-read HLSL convention (CLAUDE.md) makes that order, not (view, proj), the one
    // that composes correctly with Rain.hlsl's mul(vec, ViewProj).
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    auto velocity = state.RendererSettings.RainGlobalVelocity;
    XMFLOAT3 rainDir( 0.0f, -1.0f, 0.0f );
    XMVECTOR velVec = XMLoadFloat3( &velocity );
    if ( XMVectorGetX( XMVector3LengthSq( velVec ) ) > 0.0001f ) {
        XMStoreFloat3( &rainDir, XMVector3Normalize( velVec ) );
    }

    const float2& scale = isSnow ? snowScale : rainScale;
    const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
    struct RainInfoCB {
        float CamX, CamY, CamZ, RainFxWeight;
        float RainHeight, DirX, DirY, DirZ;
        float ScaleX, ScaleY;
    } infoCb = {
        camPos.x, camPos.y, camPos.z, Engine::GAPI->GetRainFXWeight(),
        state.RendererSettings.RainHeightRange, rainDir.x, rainDir.y, rainDir.z,
        scale.x, scale.y
    };
    struct RainTexCB { UINT TexArrayIndex; UINT IsSnow; } texCb = { texArraySlot, isSnow ? 1u : 0u };

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP );

    struct RainShadowCB { XMFLOAT4X4 ViewProj; UINT SrvIndex; } shadowCb = { m_RainShadowViewProj, m_RainShadowSrvSlot };
    static_assert( sizeof( viewProj ) <= kRainInfoCbOffset && sizeof( infoCb ) <= kRainShadowCbOffset - kRainInfoCbOffset
        && sizeof( shadowCb ) <= 768 - kRainShadowCbOffset, "rain draw CB block overflow" );
    uint8_t* cb = m_RainDrawCBMapped[m_FrameIndex];
    memcpy( cb, &viewProj, sizeof( viewProj ) );
    memcpy( cb + kRainInfoCbOffset, &infoCb, sizeof( infoCb ) );
    memcpy( cb + kRainShadowCbOffset, &shadowCb, sizeof( shadowCb ) );
    const D3D12_GPU_VIRTUAL_ADDRESS cbGpu = m_RainDrawCB[m_FrameIndex]->GetGPUVirtualAddress();

    const bool reactive = BindFsrReactiveTarget();
    m_CmdList->SetPipelineState( reactive ? m_Pipelines.RainDraw.ReactivePSO.Get() : m_Pipelines.RainDraw.PSO.Get() );
    m_CmdList->SetGraphicsRootSignature( m_Pipelines.RainDraw.RootSig.Get() );
    m_CmdList->SetGraphicsRootConstantBufferView( 0, cbGpu );
    m_CmdList->SetGraphicsRootConstantBufferView( 1, cbGpu + kRainInfoCbOffset );
    m_CmdList->SetGraphicsRootShaderResourceView( 2, m_RainBufferDynamic->GetGPUVirtualAddress() );
    m_CmdList->SetGraphicsRootShaderResourceView( 3, m_RainBufferStatic->GetGPUVirtualAddress() );
    m_CmdList->SetGraphicsRoot32BitConstants( 4, 2, &texCb, 0 );
    m_CmdList->SetGraphicsRootConstantBufferView( 5, cbGpu + kRainShadowCbOffset );
    m_CmdList->SetGraphicsRootConstantBufferView( 6, cbGpu + kRainInfoCbOffset );   // b4: the PS's view of RainInfoCB

    // No IA vertex/index buffers — the VS pulls everything from the two root SRVs above by SV_VertexID/
    // SV_InstanceID (see Shaders/D3D12/Rain.hlsl).
    m_CmdList->DrawInstanced( 4, numParticles, 0, 0 );
    if ( reactive ) BindSceneColorTarget();   // later single-target PSOs must not see the mask bound
}

bool D3D12GraphicsEngine::LoadRainTextureArray( const char* prefix, int count, ComPtr<Rhi::Resource>& outTex,
    UINT& outSrvSlot ) {
    ParsedTextureArray parsed;
    if ( FAILED( ParseTextureArrayDDS( prefix, count, zVdfsReadFile, parsed ) ) ) {
        Logging::Wrn( "D3D12: failed to parse rain/snow texture array at prefix {}", prefix );
        return false;
    }

    Rhi::Device* device = m_Rhi.Get();
    if ( !device ) return false;

    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = parsed.width;
    td.Height = parsed.height;
    td.DepthOrArraySize = static_cast<UINT16>(count);
    td.MipLevels = static_cast<UINT16>(parsed.mipCount);
    td.Format = parsed.format;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    D3D12MA::ALLOCATION_DESC heapDefault = {};
    heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

    // COMMON, not UNORDERED_ACCESS/PIXEL_SHADER_RESOURCE — same idiom D3D12Texture uses: the upload
    // below is a copy-queue CopyTextureRegion (buffers/textures implicitly promote COMMON->COPY_DEST for
    // that), and reading it afterward as an SRV also implicitly promotes from COMMON, so no explicit
    // barrier is needed either side of the upload for a plain (non-simultaneous-access) texture.
    if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, outTex.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: failed to create rain/snow texture array resource (prefix {}).", prefix );
        return false;
    }
    outTex->SetName( L"RainSnowTextureArray" );

    std::vector<D3D12_SUBRESOURCE_DATA> subs;
    subs.reserve( static_cast<size_t>(count) * parsed.mipCount );
    for ( const auto& slice : parsed.slices ) {
        for ( const auto& mip : slice.mips ) {
            subs.push_back( { mip.data, static_cast<LONG_PTR>(mip.rowPitch), static_cast<LONG_PTR>(mip.sizeBytes) } );
        }
    }
    if ( !UploadTextureSubresources( outTex.Get(), subs.data(), static_cast<UINT>(subs.size()) ) ) {
        Logging::Wrn( "D3D12: failed to upload rain/snow texture array data (prefix {}).", prefix );
        return false;
    }

    outSrvSlot = AllocateSrvSlot();
    if ( outSrvSlot == UINT_MAX ) {
        Logging::Wrn( "D3D12: SRV heap exhausted allocating a slot for the rain/snow texture array." );
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = parsed.format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels = parsed.mipCount;
    srv.Texture2DArray.ArraySize = count;
    device->CreateShaderResourceView( outTex.Get(), &srv, GetSrvCpuHandle( outSrvSlot ) );
    return true;
}

// Worker-side result; the render thread adopts the array once State leaves Running.
struct D3D12RainTextureJob {
    enum : int { Running, Done, Failed, Cancelled };
    std::atomic<int> State{ Running };
    ComPtr<Rhi::Resource> Tex;
    UINT Slot = UINT_MAX;
};

void D3D12GraphicsEngine::PollRainTextures( bool snow ) {
    ComPtr<Rhi::Resource>& tex = snow ? m_SnowTextureArray : m_RainTextureArray;
    UINT& slot = snow ? m_SnowTextureArraySrvSlot : m_RainTextureArraySrvSlot;
    std::shared_ptr<D3D12RainTextureJob>& pending = snow ? m_SnowTextureJob : m_RainTextureJob;
    if ( slot != UINT_MAX ) return;

    if ( !pending ) {
        if ( !Engine::WorkerThreadPool ) return;
        auto job = std::make_shared<D3D12RainTextureJob>();
        pending = job;
        // Device creation and the batched upload are free-threaded (D3D12Texture::Init runs on workers too).
        Engine::WorkerThreadPool->enqueue( [this, job, snow]( const std::stop_token& token ) {
            if ( token.stop_requested() ) { job->State.store( D3D12RainTextureJob::Cancelled, std::memory_order_release ); return; }
            ZoneScopedN( "LoadRainSnowTextures" );
            Logging::Inf( "D3D12: loading {} textures (async)", snow ? "snow-flake" : "rain-drop" );
            const bool ok = snow
                ? LoadRainTextureArray( R"(\System\GD3D11\Textures\Snowflakes\Snow_)", 256, job->Tex, job->Slot )
                : LoadRainTextureArray( R"(\System\GD3D11\Textures\Raindrops\cv0_vPositive_)", 370, job->Tex, job->Slot );
            job->State.store( ok ? D3D12RainTextureJob::Done : D3D12RainTextureJob::Failed, std::memory_order_release );
        } );
        return;
    }

    switch ( pending->State.load( std::memory_order_acquire ) ) {
    case D3D12RainTextureJob::Done:
        tex = std::move( pending->Tex );
        slot = pending->Slot;
        pending.reset();
        break;
    case D3D12RainTextureJob::Cancelled:
        pending.reset();   // pool flushed (world change) before it ran: retry next frame
        break;
    default:
        break;   // Running, or Failed (logged; kept so it is not retried every frame)
    }
}

void D3D12GraphicsEngine::UploadWetnessConstants() {
    // Fills the scene-wetness tail of the shared shadow CB (see kWetnessCbOffset). MUST be called every
    // frame, unconditionally, and AFTER PrepareRainShadowmap — the lit World/Vob/Skeletal PS read these
    // constants out of the same CB they already bind for the cascades, so a frame that skipped the write
    // would sample last frame's rain camera against this frame's geometry.
    static_assert( kWetnessCbOffset + sizeof( WetnessCBData ) == kAoReprojCbOffset,
        "wetness CB block must end exactly where the AO-reprojection block starts" );
    if ( !m_ShadowCBMapped[m_FrameIndex] ) return;

    WetnessCBData cb = {};
    cb.RainViewProj = m_RainShadowViewProj;
    // GetSceneWetness() is the SUSTAINED wetness (it decays over several seconds after the rain stops, see
    // GothicAPI::GetSceneWetness), while GetRainFXWeight() is "is it raining right now" — the ripple
    // animation and the sheen strength ride the latter, the darkening/roughness the former. Same split as
    // D3D11's AC_SceneWettness / AC_RainFXWeight.
    cb.SceneWetness  = Engine::GAPI->GetSceneWetness();
    cb.RainFxWeight  = Engine::GAPI->GetRainFXWeight();
    cb.RainTime      = Engine::GAPI->GetTimeSeconds();   // same clock D3D11 feeds AC_Time (GSky.cpp)
    cb.RainShadowMapSize = static_cast<float>( kRainShadowMapSize );
    cb.WetLightReflections = std::max( 0.0f, Engine::GAPI->GetRendererState().RendererSettings.RainWetLightReflections );
    // The flat ambient a covered spot of an outdoor world takes: what an indoor world uses (unhalved ShadowStrength,
    // white sun). ComputeSunLightingPBR caps it at the open-sky flat ambient (min), so at night a roof or a canal
    // still reads no brighter than the moonlit street. It must NOT be the night level itself: the occlusion map
    // cannot tell a room from an eave or an overhanging upper floor, and with the night level every wall under a
    // town eave went near black at noon (it also loses the sky IBL there).
    cb.IndoorAmbientStrength = Engine::GAPI->GetRendererState().RendererSettings.ShadowStrength;

    // 0xFFFFFFFF on either index disables the effect in the shader. The rain map needs both its resources
    // AND a computed camera; the distortion texture is an optional asset (distortion2.dds).
    const bool haveRainMap = m_RainShadowResourcesReady && m_RainShadowViewProjValid
        && m_RainShadowSrvSlot != UINT_MAX;
    cb.RainShadowIndex = haveRainMap ? m_RainShadowSrvSlot : 0xFFFFFFFFu;
    cb.DistortionIndex = ( m_DistortionTexture && m_DistortionTexture->HasSRV() )
        ? m_DistortionTexture->GetSrvSlot() : 0xFFFFFFFFu;

    memcpy( m_ShadowCBMapped[m_FrameIndex] + kWetnessCbOffset, &cb, sizeof( cb ) );

    // Wet-sky block: same values as D3D11ShadowMap::DrawWorldLights' SQ_WetSky / SQ_MoonDir, in world space.
    static_assert( kSkyIblCbOffset + sizeof( SkyIblCBData ) == kWetSkyCbOffset, "wet-sky CB block must follow the sky-IBL block" );
    static_assert( kWetSkyCbOffset + sizeof( WetSkyCBData ) <= 512, "shadow CB overflow" );
    const auto& set = Engine::GAPI->GetRendererState().RendererSettings;
    WetSkyCBData sky = {};
    GSky* gsky = Engine::GAPI->GetSky();
    const XMFLOAT3 weatherFog = gsky ? gsky->GetGradedFogColorMod( set.FogColorMod ) : XMFLOAT3( set.FogColorMod );
    XMVECTOR tint = XMLoadFloat3( &weatherFog );
    if ( Engine::GAPI->GetFogOverride() > 0.0f )
        tint = Engine::GAPI->GetFogColor();
    tint = XMVectorLerp( tint, XMLoadFloat3( &set.RainFogColor ), std::min( 1.0f, cb.RainFxWeight * 2.0f ) );
    XMStoreFloat3( &sky.SkyTint, tint );
    if ( gsky ) {
        sky.SunHeight = gsky->GetAtmosphereCB().AC_LightPos.y;
        const MoonLightInfo moon = gsky->GetMoonLight();
        sky.MoonDir = moon.Direction;
        sky.MoonFade = moon.AboveHorizonFade;
        sky.NightFill = moon.NightFill;
        sky.MoonMainLight = moon.IsMainLight ? 1.0f : 0.0f;
        sky.BacklitStrength = set.BacklitVegetation ? 0.5f : 0.0f;
    }
    memcpy( m_ShadowCBMapped[m_FrameIndex] + kWetSkyCbOffset, &sky, sizeof( sky ) );

    // Ground snow: the settled cover, scaled by the user's strength. The shaders also need the rain map for it
    // (roofs and caves stay clear) and skip snow without one, like wetness.
    SnowCBData snow = {};
    if ( set.GroundSnow )
        snow.Cover = std::clamp( Engine::GAPI->GetSnowCover() * set.GroundSnowStrength, 0.0f, 1.0f );
    // Footprints: the map as the last D3D12SnowTracks::Record left it (index ~0 while there is none)
    const D3D12SnowTracks::ShadeConstants prints = m_SnowTracks ? m_SnowTracks->Shading() : D3D12SnowTracks::ShadeConstants{};
    snow.PrintIndex = snow.Cover > 0.0f ? prints.index : 0xFFFFFFFFu;
    snow.PrintFill = prints.fill;
    snow.PrintDepth = D3D12SnowTracks::PrintDepth( snow.Cover, set.GroundSnowDepth );
    snow.PrintOrigin[0] = prints.originTexel[0];
    snow.PrintOrigin[1] = prints.originTexel[1];
    memcpy( m_ShadowCBMapped[m_FrameIndex] + kSnowCbOffset, &snow, sizeof( snow ) );
}

bool D3D12GraphicsEngine::CreateRainShadowResources() {
    if ( m_RainShadowResourcesReady ) return true;
    Rhi::Device* device = m_Rhi.Get();
    if ( !device ) return false;

    if ( !m_RainShadowDsvHeap ) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hd.NumDescriptors = 1;
        if ( FAILED( m_Rhi->CreateDescriptorHeap( &hd, m_RainShadowDsvHeap.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: failed to create the rain shadowmap DSV heap." );
            return false;
        }
        m_RainShadowDsv = m_RainShadowDsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    if ( m_RainShadowSrvSlot == UINT_MAX ) {
        m_RainShadowSrvSlot = AllocateSrvSlot();
        if ( m_RainShadowSrvSlot == UINT_MAX ) {
            Logging::Wrn( "D3D12: SRV heap exhausted allocating the rain shadowmap slot." );
            return false;
        }
    }

    D3D12MA::ALLOCATION_DESC allocDesc = {};
    allocDesc.HeapType = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = kRainShadowMapSize;
    dd.Height = kRainShadowMapSize;
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = DXGI_FORMAT_R32_TYPELESS;   // D32 DSV + R32_FLOAT SRV, same split as the CSM sun shadow map
    dd.SampleDesc.Count = 1;
    dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE clear = {};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 1.0f;   // normal-Z: 1.0 == far (not reversed-Z, matches the CSM sun map)

    if ( FAILED( m_Rhi->CreateResource( allocDesc.HeapType, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, m_RainShadowMap.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the rain shadow map resource." );
        return false;
    }
    m_RainShadowMap->SetName( L"RainShadowMap" );
    m_RainShadowInReadState = false;   // freshly created in DEPTH_WRITE

    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView( m_RainShadowMap.Get(), &dsv, m_RainShadowDsv );
    m_CmdList.InvalidateRenderTargets();   // descriptor rewritten in place — see D3D12StateCache.h

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView( m_RainShadowMap.Get(), &srv, GetSrvCpuHandle( m_RainShadowSrvSlot ) );

    m_RainShadowResourcesReady = true;
    return true;
}


bool D3D12GraphicsEngine::CreateRainVobArgRings( UINT commandStride ) {
    // Per-frame-in-flight instanced-VOB ExecuteIndirect arg ring for the rain shadowmap (engine sig
    // m_VobIndirectCmdSig), the exact analogue of D3D12ShadowMap::CreateVobArgRings. UPLOAD / permanently
    // GENERIC_READ (which includes INDIRECT_ARGUMENT), rewritten by PrepareRainShadowmap each frame.
    D3D12MA::ALLOCATION_DESC upload = {};
    upload.HeapType = DefaultUploadHeapType;

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>( kMaxRainVobDrawCommands ) * commandStride;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( FAILED( CreateGpuReadRing( bd, m_RainVobDrawArgs[i], GpuRing::DrawArgs ) ) )
            return false;
        m_RainVobDrawArgs[i]->SetName( L"RainVobDrawArgsRing" );
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        if ( FAILED( m_RainVobDrawArgs[i]->Map( 0, &noRead, &mapped ) ) ) return false;
        m_RainVobDrawArgsPtr[i] = static_cast<uint8_t*>( mapped );
    }
    return true;
}

namespace {
    // Rain-shadow world-mesh caster records. PrepareRainShadowmap resolves them on the main thread (BSP walk +
    // zCMaterial reads + bindless SRV slots); RecordRainShadowmap issues them, possibly on a pool thread, so a
    // record may reference nothing but plain indices and the two shared world buffers below.
    struct RainShadowDraw {
        UINT indexCount = 0;
        UINT startIndex = 0;
        UINT NormalIdx = 0xFFFFFFFFu, OrmIdx = 0, DiffuseIdx = 0;   // b6 MaterialCB (PSShadowClip reads Diffuse)
        bool alphaTested = true;   // false => drawn by the no-pixel-shader caster PSO (see m_CasterWorldNoAlphaPSO)
        bool twoSided = false;     // MT_SunBlocker shell: GetWorldCasterTwoSidedPSO (no PS, no face culling)
    };
    std::vector<RainShadowDraw> g_RainShadowDraws;
    D3D12VertexBuffer* g_RainShadowVb = nullptr;
    D3D12VertexBuffer* g_RainShadowIb = nullptr;
}


void D3D12GraphicsEngine::CollectRainShadowVobs() {
    // Cull the instanced VOBs against the RAIN camera's frustum and turn the surviving per-visual instance
    // buckets into one ExecuteIndirect command set — the same three steps a CSM cascade takes
    // (CullCascade's CollectVisibleVobs -> FinishPrepare's UploadVobs + BuildVobDrawCommands), collapsed
    // into one main-thread call because PrepareRainShadowmap is already the pass's Gothic-access half.
    //
    // Why VOBs matter here and not just for looks: without them the rain map only knows about the world
    // mesh, so a tree, a wagon, a market stall or any prefab roof let both the raindrops and the wetness
    // straight through — you got rained on under a dense canopy and the ground under a cart stayed as wet
    // as the open street. The caster PSO alpha-clips on the bindless diffuse (PSShadowClipBindless), which
    // is what makes an alpha-tested canopy shelter the gaps between its leaves correctly instead of
    // casting a solid quad.
    m_RainVobDrawCount = 0;
    const UINT frame = m_FrameIndex;
    if ( !m_ShadowMap.GetVobIndirectCasterPSO() || !m_VobIndirectCmdSig || !m_RainVobDrawArgsPtr[frame] )
        return;

    const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
    if ( !rs.DrawVOBs ) return;

    ZoneScopedN( "Cull rain shadow vobs" );

    // The map's own lateral reach IS the draw distance — a caster outside it can't occlude anything the
    // wetness lookup will ever sample. Deliberately NOT tied to WorldShadowRangeScale like the cascades:
    // that setting trades sun-shadow quality for range, while the rain map's range is fixed by its camera.
    const float range = kRainShadowWorldSpan * 0.5f;

    // GPU scene: the static casters are culled into the rain view on the GPU (its box is the map's own
    // projection), welded indices like cascade 0; only moved vobs and the scene's CPU list are walked below.
    if ( m_GpuSceneActive ) {
        GpuSceneCasterView view = { m_RainShadowViewProj, 0.0f, range, range, 0.0f, false, true };   // no MOBs, as below
        m_RainSceneCasters = CullGpuSceneCasters( &view, D3D12GpuScene::kCasterViewRain, 1 );
    }

    // Function-static, not thread_local: unlike CullCascade this only ever runs on the main thread, and the
    // point is simply to keep the scratch lists' capacity across frames.
    static std::vector<SkeletalVobInfo*> nopMobs;
    static std::vector<TransparencyVobInfo> nopTransparency;
    static std::vector<VobLightInfo*> nopLights;
    nopMobs.clear(); nopTransparency.clear(); nopLights.clear();

    m_RainShadowVobs.Reset();

    D3D12RenderQueue queue( &m_RainShadowVobs, &nopMobs, &nopTransparency, &nopLights );
    RndCullContext ctx;
    ctx.queue = &queue;
    ctx.frustum = m_RainShadowFrustum;
    ctx.cameraPosition = Engine::GAPI->GetCameraPosition();
    ctx.stage = RenderStage::STAGE_DRAW_SHADOWS;
    ctx.drawDistances.OutdoorVobs = range;
    ctx.drawDistances.OutdoorVobsSmall = range;
    ctx.drawDistances.IndoorVobs = range;
    ctx.drawDistances.VisualFX = 0.0f;
    ctx.drawDistancesSq.OutdoorVobs = range * range;
    ctx.drawDistancesSq.OutdoorVobsSmall = range * range;
    ctx.drawDistancesSq.IndoorVobs = range * range;
    ctx.drawDistancesSq.VisualFX = 0.0f;

    ctx.drawFlags.DrawVOBs = rs.DrawVOBs;
    ctx.drawFlags.DrawMobs = rs.DrawMobs;
    ctx.drawFlags.EnableDynamicLighting = rs.EnableDynamicLighting;
    ctx.drawFlags.EnableOcclusionCulling = false;   // not the player's frustum, so the view-based occlusion data doesn't apply
    ctx.drawFlags.CullVobs = rs.DebugSettings.Culling.CullVobs;
    ctx.drawFlags.CollectIndoorVobs = false;
    ctx.drawFlags.CollectMobs = false;
    // MUST stay false: it is the one branch of CollectLeafVobs that mutates (lazily allocating a
    // VobLightInfo), and this walk runs concurrently with the cascade culls on the worker pool.
    ctx.drawFlags.CollectLights = false;
    ctx.drawFlags.SkipStaticVobs = m_RainSceneCasters;
    ctx.extraVobs = m_RainSceneCasters ? &m_GpuScene->CpuVobs() : nullptr;

    Engine::GAPI->CollectVisibleVobs( ctx );

    static std::vector<FrameVobUpload> rainUploads;
    rainUploads.clear();
    if ( !UploadVobs( m_RainShadowVobs.buckets, rainUploads, kRainInstanceRingSlot ) ) return;

    // culled=false, resolveMaps=false: CPU-culled like the cascades (never GPU-compacted), and the void
    // alpha-clip PS reads nothing but the diffuse, so normal/ORM resolution is pure waste here.
    // shadowCascade=0: depth-only, so the position-welded shadow indices apply, but not the LOD level —
    // the wetness map is one coarse projection over the whole scene rather than a distance band, so there
    // is no near/far split here that would justify dropping caster detail.
    m_RainVobDrawCount = BuildVobDrawCommands( rainUploads, m_RainVobDrawArgsPtr[frame], false,
        kMaxRainVobDrawCommands, false, true, 0, &m_RainVobOpaqueDrawCount );
    // Vertex pulling: StartInstanceLocation names the command for the VOB_CMD_STREAM casters, as in the cascades.
    if ( m_VertexPullWorld ) {
        VobDrawCommand* cmds = reinterpret_cast<VobDrawCommand*>( m_RainVobDrawArgsPtr[frame] );
        for ( UINT i = 0; i < m_RainVobDrawCount; ++i ) cmds[i].Draw.StartInstanceLocation = i;
    }
}


void D3D12GraphicsEngine::PrepareRainShadowmap() {
    // World-mesh + instanced-VOB rain shadowmap. The world mesh reuses D3D12ShadowMap's world caster PSO +
    // m_Pipelines.World.RootSig with PER-DRAW (non-indirect) binds — the shared root sig's b6 MaterialCB
    // (params[10] in CreateWorld) is a plain root-constants parameter, so ExecuteIndirect is purely an
    // optimization the main CSM/color passes use, not a requirement; a single low-frequency pass like this
    // one is fine issuing one SetGraphicsRoot32BitConstants + DrawIndexedInstanced per mesh, same as the
    // pre-P2.11 per-draw pattern. The VOBs DO go through ExecuteIndirect, because the collector already
    // produces exactly the per-visual instance buckets BuildVobDrawCommands consumes — reusing that is both
    // less code and one draw call instead of thousands.
    //
    // This half computes the rain-light camera and resolves the visible casters on the MAIN THREAD;
    // RecordRainShadowmap issues the draws (see PrepareShadowPasses / BeginShadowRecording).
    m_RainShadowPassReady = false;
    g_RainShadowDraws.clear();
    g_RainShadowVb = nullptr;
    g_RainShadowIb = nullptr;
    m_RainVobDrawCount = 0;
    m_RainSceneCasters = false;
    m_RainWorldGpu = false;

    Rhi::PipelineState* casterPso = m_ShadowMap.GetWorldCasterPSO();
    if ( !m_FrameOpen || !casterPso || !m_Pipelines.World.RootSig || !m_BlackTexture || GetDefaultOrmSrvSlot() == UINT_MAX )
        return;

    auto& state = Engine::GAPI->GetRendererState();
    // Rain redraws every frame (D3D11's gate — see AdvanceRain's comment on RendererSettings.EnableRain). While dry
    // the map is still the sky-visibility source for the IBL and for drying surfaces, so refresh it on a budget.
    const XMFLOAT3 camNow = Engine::GAPI->GetCameraPosition();
    if ( Engine::GAPI->GetRainFXWeight() <= 0.0f ) {
        // Outdoors it also tells the flat ambient which spots are under cover (ComputeSunLightingPBR), IBL or not.
        const bool wanted = !Engine::GAPI->IsIndoorWorld() || Engine::GAPI->GetSceneWetness() > 0.0f;
        if ( !wanted ) return;
        const float dx = camNow.x - m_OcclusionMapCenter.x, dy = camNow.y - m_OcclusionMapCenter.y, dz = camNow.z - m_OcclusionMapCenter.z;
        const bool stale = !m_RainShadowViewProjValid || ++m_OcclusionMapAge >= kOcclusionMapRefreshFrames
            || dx * dx + dy * dy + dz * dz > kOcclusionMapRefreshDistance * kOcclusionMapRefreshDistance;
        if ( !stale ) return;
    }
    if ( !CreateRainShadowResources() ) return;
    m_OcclusionMapCenter = camNow;
    m_OcclusionMapAge = 0;

    ZoneScopedN( "Prepare rain shadowmap" );

    // From here the map WILL be cleared and handed to the readers, even if nothing casts — so the pass is
    // "ready" regardless of whether the caster list below ends up empty.
    m_RainShadowPassReady = true;

    // --- Camera: orthographic, looking along the (inverted) rain-velocity direction — mirrors
    // D3D11Effect::DrawRainShadowmap. The span is NOT the CSM's
    // GetRecommendedWorldShadowRangeScaleForSize (16384 units = ~±82 m from the camera): that put the map
    // border well inside view distance, and every pixel past it fell back to the out-of-map default —
    // a hard ring of un-wetted, cleanly-lit ground across any downhill or long-valley view. See
    // kRainShadowWorldSpan for the resolution trade.
    const float span = kRainShadowWorldSpan;

    XMVECTOR rainVel = XMLoadFloat3( &state.RendererSettings.RainGlobalVelocity );
    if ( XMVectorGetX( XMVector3LengthSq( rainVel ) ) < 0.0001f ) rainVel = XMVectorSet( 0.0f, -1.0f, 0.0f, 0.0f );

    XMVECTOR camPos = Engine::GAPI->GetCameraPositionXM();

    XMVECTOR forward = XMVector3Normalize( rainVel ); // Light forward direction

    // 2. Compute Right and Up vectors
    XMVECTOR up = XMVectorSet( 0.0f, 1.0f, 0.0f, 0.0f );
    if ( fabsf( XMVectorGetX( XMVector3Dot( forward, up ) ) ) > 0.95f )
        up = XMVectorSet( 1.0f, 0.0f, 0.0f, 0.0f );

    XMVECTOR right = XMVector3Normalize( XMVector3Cross( up, forward ) );
    up = XMVector3Cross( forward, right );

    // Pull the eye back along -forward by kRainShadowUpRange (same idea as the CSM cascades' pullBack,
    // D3D12Scene.cpp:1088-1089) so the depth range brackets that much ABOVE camPos (catching roofs
    // overhead) through kRainShadowDepth - kRainShadowUpRange BELOW it (catching terrain) — placing the
    // eye AT camPos with NearZ=1 clipped everything above the player (roofs) out of the depth map
    // entirely, leaving those texels at the cleared far-depth ("no occluder"), so rain fell through roofs.
    // The slab is deliberately asymmetric (6000 up / 14000 down, D3D11's numbers): standing on a hill or a
    // cliff edge puts the whole valley floor far BELOW the camera, and the old symmetric ±4000 pushed it
    // past the far plane — out of the map, so it never got wet.
    XMVECTOR eyePos = XMVectorSubtract( camPos, XMVectorScale( forward, kRainShadowUpRange ) );
    // Snap the eye to whole texels across the map plane so edges stay put while the camera moves.
    const float texel = span / static_cast<float>( kRainShadowMapSize );
    const float eyeR = XMVectorGetX( XMVector3Dot( eyePos, right ) );
    const float eyeU = XMVectorGetX( XMVector3Dot( eyePos, up ) );
    eyePos = XMVectorAdd( eyePos, XMVectorAdd(
        XMVectorScale( right, std::round( eyeR / texel ) * texel - eyeR ),
        XMVectorScale( up, std::round( eyeU / texel ) * texel - eyeU ) ) );

    // 3. Construct the Light's World Matrix (Inverse View) directly!
    XMMATRIX lightWorldMatrix;
    lightWorldMatrix.r[0] = right;
    lightWorldMatrix.r[1] = up;
    lightWorldMatrix.r[2] = forward;
    lightWorldMatrix.r[3] = eyePos;
    lightWorldMatrix.r[0] = XMVectorSetW( lightWorldMatrix.r[0], 0.0f );
    lightWorldMatrix.r[1] = XMVectorSetW( lightWorldMatrix.r[1], 0.0f );
    lightWorldMatrix.r[2] = XMVectorSetW( lightWorldMatrix.r[2], 0.0f );
    lightWorldMatrix.r[3] = XMVectorSetW( lightWorldMatrix.r[3], 1.0f );

    XMMATRIX view = XMMatrixInverse( nullptr, lightWorldMatrix );
    XMMATRIX proj = XMMatrixOrthographicLH( span, span, 1.0f, kRainShadowDepth );

    m_RainShadowFrustum.BuildOrthographic( view, span, span, 1.0f, kRainShadowDepth, 0, 0, 0 );

    // Degenerate camera: the map still gets cleared + handed over (an all-far depth map reads as "no
    // occluder"), it just has no casters in it.
    if ( !m_RainShadowFrustum.IsValid() ) return;

    // Matches D3D12ShadowMap::ComputeCascadeMatrices' CascadeViewProj construction EXACTLY — both feed the
    // SAME shader (DepthPrepassVsBlob / m_Pipelines.World.RootSig's b0, "default column-major packing", plain
    // mul(pos, ViewProj)) and Rain.hlsl's mul(wsPos, RainShadowViewProj) sampling, which need the identical
    // convention: transpose(view*proj), NOT the (proj,view)-without-transpose this used before. That mismatch
    // (missing transpose + swapped multiply order) produced a degenerate/garbage clip transform — visible as a
    // thin wedge radiating from a point instead of a proper top-down depth map of the terrain.
    XMStoreFloat4x4( &m_RainShadowViewProj, XMMatrixTranspose( XMMatrixMultiply( view, proj ) ) );
    m_RainShadowViewProjValid = true;   // the wetness lookup may now project into this map

    // --- Instanced VOB casters: trees, wagons, market stalls, roofs... -----------------------------------
    // Everything the CSM cascades do for their own VOB casters (CullCascade + FinishPrepare's Phase C),
    // minus the threading — this whole function is already the "main thread, Gothic access allowed" half of
    // the pass, so the collect / upload / build sequence runs straight through here.
    CollectRainShadowVobs();

    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    D3D12VertexBuffer* vb = wm ? D3D12VertexBuffer::From( wm->GetMeshVertexBuffer() ) : nullptr;
    D3D12VertexBuffer* ib = wm ? D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() ) : nullptr;
    const bool haveWorld = vb && ib && vb->GetResource() && ib->GetResource()
        && (ib->GetSizeInBytes() / sizeof( uint32_t )) > 0;
    if ( !haveWorld ) return;

    g_RainShadowVb = vb;
    g_RainShadowIb = ib;

    // SUN_BLOCKER shells roof over interiors that often have no ceiling of their own. Like the sun cascades, the
    // map draws them from both sides (the front-culling casters skipped every face pointing up), so neither rain
    // nor the sky visibility read from this map (SampleSkyVisibility) gets in under them. Every section, CPU and
    // GPU world alike: neither caster set holds them (MT_SunBlocker is not MT_None).
    if ( m_ShadowMap.GetWorldCasterTwoSidedPSO() ) {
        for ( auto& [x, row] : Engine::GAPI->GetWorldSections() ) {
            for ( auto& [y, section] : row ) {
                for ( auto const& [meshKey, mesh] : section.WorldMeshes ) {
                    if ( !mesh || mesh->Indices.empty() || !meshKey.Info ) continue;
                    if ( meshKey.Info->MaterialType != MaterialInfo::MT_SunBlocker ) continue;
                    if ( !Engine::GAPI->IsWorldMeshVisibleInFrustum( mesh, m_RainShadowFrustum ) ) continue;
                    RainShadowDraw d;
                    d.indexCount = static_cast<UINT>( mesh->Indices.size() );
                    d.startIndex = mesh->BaseIndexLocation;
                    d.OrmIdx = GetDefaultOrmSrvSlot();
                    d.DiffuseIdx = m_BlackTexture->GetSrvSlot();
                    d.alphaTested = false;
                    d.twoSided = true;
                    g_RainShadowDraws.push_back( d );
                }
            }
        }
    }

    // GPU world: its casters are culled into the rain view on the GPU instead.
    if ( m_GpuWorldActive ) {
        const D3D12GpuWorld::View view = { m_RainShadowViewProj, true, false };
        m_RainWorldGpu = m_GpuWorld->Cull( m_CmdList, &view, D3D12GpuWorld::kViewRain, 1 );
        if ( m_RainWorldGpu ) return;
    }

    static std::vector<WorldMeshSectionInfo*> rainShadowSections;
    rainShadowSections.clear();
    Engine::GAPI->CollectVisibleSections( rainShadowSections, &m_RainShadowFrustum, false );

    for ( WorldMeshSectionInfo* section : rainShadowSections ) {
        if ( !section ) continue;
        for ( auto const& [meshKey, mesh] : section->WorldMeshes ) {
            if ( !mesh || mesh->Indices.empty() ) continue;
            if ( meshKey.Info && meshKey.Info->MaterialType != MaterialInfo::MT_None ) continue;

            // Skip translucent/blended geometry, matching the CSM caster loop.
            if ( (meshKey.Material->GetAlphaFunc() > zMAT_ALPHA_FUNC_NONE &&
                meshKey.Material->GetAlphaFunc() != zMAT_ALPHA_FUNC_TEST)
                || (meshKey.Material->GetAlphaFunc() == 0 && zColor( meshKey.Material->GetColor() ).bgra.alpha < 255) ) {
                continue;
            }

            uint32_t diffuseIdx = m_BlackTexture->GetSrvSlot();
            zCTexture* tex = meshKey.Material->GetAniTexture();
            if ( tex ) {
                if ( ResidentTexture r; ResolveResidentTexture( tex, false, r ) ) {
                    if ( D3D12Texture* d = D3D12Texture::From( r.Diffuse ); d->HasSRV() ) diffuseIdx = d->GetSrvSlot();
                }
            }

            RainShadowDraw d;
            d.indexCount = static_cast<UINT>( mesh->Indices.size() );
            d.startIndex = mesh->BaseIndexLocation;
            d.NormalIdx = 0xFFFFFFFFu;
            d.OrmIdx = GetDefaultOrmSrvSlot();
            d.DiffuseIdx = diffuseIdx;
            // Resolved here (main thread) so RecordRainShadowmap can pick the PSO without touching Gothic.
            d.alphaTested = ( tex && TextureHeaders::HasAlpha( tex ) ) || meshKey.Material->HasAlphaTest();
            g_RainShadowDraws.push_back( d );
        }
    }
}


void D3D12GraphicsEngine::RecordRainShadowmap( D3D12CmdList& cmdList ) {
    // The pure-D3D12 half: no Gothic access, so it is safe on a pool thread.
    if ( !cmdList || !m_RainShadowPassReady ) return;

    // A freshly-Reset pool list carries no descriptor heap; on m_CmdList this is a redundant no-op.
    if ( m_SrvHeap ) {
        Rhi::DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
        cmdList->SetDescriptorHeaps( 1, heaps );
    }

    DX_ZONE( cmdList.Get(), "RainShadowmap" );
    TracyD3D12ZoneCGX( cmdList.Get(), "RainShadowmap" );

    // Return the map to DEPTH_WRITE if last frame's readers left it in ALL_SHADER_RESOURCE.
    if ( m_RainShadowInReadState ) {
        cmdList->TransitionBarrier( m_RainShadowMap.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE );
        m_RainShadowInReadState = false;
    }

    cmdList->OMSetRenderTargets( 0, nullptr, FALSE, &m_RainShadowDsv );
    cmdList->ClearDepthStencilView( m_RainShadowDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr );

    const bool gpuWorld = m_RainWorldGpu && m_GpuWorld->Drawable( D3D12GpuWorld::kViewRain );
    if ( ( gpuWorld || !g_RainShadowDraws.empty() ) && g_RainShadowVb && g_RainShadowIb ) {
        const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(kRainShadowMapSize), static_cast<float>(kRainShadowMapSize), 0.0f, 1.0f };
        const D3D12_RECT     sc = { 0, 0, static_cast<LONG>(kRainShadowMapSize), static_cast<LONG>(kRainShadowMapSize) };
        cmdList->RSSetViewports( 1, &vp );
        cmdList->RSSetScissorRects( 1, &sc );
        cmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

        // Per-draw PSO choice (this is a CPU draw loop, not an ExecuteIndirect): the casters whose diffuse has
        // no alpha channel can't be clipped, so they run with no pixel shader bound. See m_CasterWorldNoAlphaPSO.
        Rhi::PipelineState* const clipPso = m_ShadowMap.GetWorldCasterPSO();
        Rhi::PipelineState* const noAlphaPso = m_ShadowMap.GetWorldCasterNoAlphaPSO()
            ? m_ShadowMap.GetWorldCasterNoAlphaPSO() : clipPso;
        Rhi::PipelineState* boundPso = nullptr;

        cmdList->SetGraphicsRootSignature( m_Pipelines.World.RootSig.Get() );
        BindWorldPull( cmdList, m_Pipelines.World.PullRootParam );
        cmdList->SetGraphicsRoot32BitConstants( 0, 16, &m_RainShadowViewProj, 0 );

        const D3D12_VERTEX_BUFFER_VIEW vbv = { g_RainShadowVb->GetGpuVirtualAddress(), g_RainShadowVb->GetSizeInBytes(), sizeof( ExVertexStructGPU ) };
        const D3D12_INDEX_BUFFER_VIEW  ibv = { g_RainShadowIb->GetGpuVirtualAddress(), g_RainShadowIb->GetSizeInBytes(), DXGI_FORMAT_R32_UINT };
        cmdList->IASetVertexBuffers( 0, 1, &vbv );
        cmdList->IASetIndexBuffer( &ibv );

        Rhi::PipelineState* const streamClip = m_ShadowMap.GetWorldCasterStreamPSO( false );
        Rhi::PipelineState* const streamOpaque = m_ShadowMap.GetWorldCasterStreamPSO( true );
        if ( gpuWorld && streamClip && streamOpaque && WorldCmdStreamAllowed( false ) ) {
            // WORLD_CMD_STREAM, as in the cascades: no per-draw constants.
            cmdList->SetPipelineState( streamOpaque );
            m_GpuWorld->BindCommandStream( cmdList, D3D12GpuWorld::kViewRain );
            m_GpuWorld->DrawStream( cmdList, D3D12GpuWorld::kViewRain, false );
            cmdList->SetPipelineState( streamClip );
            m_GpuWorld->DrawStream( cmdList, D3D12GpuWorld::kViewRain, true );
        } else if ( gpuWorld ) {
            cmdList->SetPipelineState( noAlphaPso );
            if ( noAlphaPso != clipPso ) m_GpuWorld->DrawDepthOnly( cmdList, D3D12GpuWorld::kViewRain );
            else m_GpuWorld->Draw( cmdList, D3D12GpuWorld::kViewRain, false );
            cmdList->SetPipelineState( clipPso );
            m_GpuWorld->Draw( cmdList, D3D12GpuWorld::kViewRain, true );
        }
        for ( const RainShadowDraw& d : g_RainShadowDraws ) {
            Rhi::PipelineState* wantPso = d.twoSided ? m_ShadowMap.GetWorldCasterTwoSidedPSO()
                : d.alphaTested ? clipPso : noAlphaPso;
            if ( wantPso != boundPso ) {
                cmdList->SetPipelineState( wantPso );
                boundPso = wantPso;
            }
            cmdList->SetGraphicsRoot32BitConstants( 10, 3, &d.NormalIdx, 0 );
            cmdList->DrawIndexedInstanced( d.indexCount, 1, d.startIndex, 0, 0 );
        }
    }

    // --- Instanced VOB casters: one ExecuteIndirect over the set CollectRainShadowVobs built ------------
    // Same viewport/scissor/topology the world block set (both are unconditional there... except when the
    // world had no casters), so re-establish them here rather than depending on that branch having run.
    if ( m_RainVobDrawCount > 0 && m_ShadowMap.GetVobIndirectCasterPSO() && m_VobIndirectCmdSig
        && m_RainVobDrawArgs[m_FrameIndex] && m_VobArena->Ready() ) {
        DX_ZONE( cmdList.Get(), "Vobs" );
        TracyD3D12ZoneCGX( cmdList.Get(), "Vobs" );

        const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(kRainShadowMapSize), static_cast<float>(kRainShadowMapSize), 0.0f, 1.0f };
        const D3D12_RECT     sc = { 0, 0, static_cast<LONG>(kRainShadowMapSize), static_cast<LONG>(kRainShadowMapSize) };
        cmdList->RSSetViewports( 1, &vp );
        cmdList->RSSetScissorRects( 1, &sc );
        cmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

        // BuildVobDrawCommands partitioned this command set opaque-first (m_RainVobOpaqueDrawCount), so the
        // leading run draws with no pixel shader — same split the CSM cascades do.
        // VOB_CMD_STREAM: per-draw data from the command list itself (vertex slot 2), draw-only signature.
        const bool stream = m_ShadowMap.VobStreamCasters();
        Rhi::PipelineState* const clipPso = stream ? m_ShadowMap.GetVobCasterStreamPSO( false ) : m_ShadowMap.GetVobIndirectCasterPSO();
        Rhi::PipelineState* const vobNoAlphaPso = stream ? m_ShadowMap.GetVobCasterStreamPSO( true ) : m_ShadowMap.GetVobIndirectCasterNoAlphaPSO();
        Rhi::CommandSignature* const sig = stream ? m_VobDrawOnlyCmdSig.Get() : m_VobIndirectCmdSig.Get();
        const UINT64 off = stream ? offsetof( VobDrawCommand, Draw ) : 0ull;
        cmdList->SetPipelineState( vobNoAlphaPso ? vobNoAlphaPso : clipPso );
        cmdList->SetGraphicsRootSignature( m_Pipelines.World.RootSig.Get() );
        cmdList->SetGraphicsRoot32BitConstants( 0, 16, &m_RainShadowViewProj, 0 );
        cmdList->SetGraphicsRoot32BitConstants( 11, 12, &m_WindBuffer, 0 );   // b4 frame-global wind baseline
        // One IA bind for the pass: the VOB mega-buffers + the shadow instance ring this pass' UploadVobs
        // slot wrote into (CPU-culled, never compacted — StartInstanceLocation is absolute, or with the stream the command's index).
        BindVobArenaIA( cmdList, m_ShadowVobInstanceBuffer[m_FrameIndex].Get(),
            m_ShadowInstanceSliceCapacity * kShadowInstanceRingSlots, 0, &m_Pipelines.World.VobPull );
        if ( stream ) BindVobCmdStream( cmdList, m_RainVobDrawArgs[m_FrameIndex].Get(), 0 );
        if ( !vobNoAlphaPso ) {
            cmdList->ExecuteIndirect( sig, m_RainVobDrawCount, m_RainVobDrawArgs[m_FrameIndex].Get(), off, nullptr, 0 );
        } else {
            if ( m_RainVobOpaqueDrawCount > 0 ) {
                cmdList->ExecuteIndirect( sig, m_RainVobOpaqueDrawCount, m_RainVobDrawArgs[m_FrameIndex].Get(), off, nullptr, 0 );
            }
            if ( m_RainVobDrawCount > m_RainVobOpaqueDrawCount ) {
                cmdList->SetPipelineState( clipPso );
                cmdList->ExecuteIndirect( sig, m_RainVobDrawCount - m_RainVobOpaqueDrawCount, m_RainVobDrawArgs[m_FrameIndex].Get(),
                    off + static_cast<UINT64>( m_RainVobOpaqueDrawCount ) * sizeof( VobDrawCommand ), nullptr, 0 );
            }
        }
    }

    // --- GPU scene static casters: the rain view's lists, GPU-counted ---
    if ( m_RainSceneCasters && m_ShadowMap.GetVobIndirectCasterPSO() && m_VobIndirectCmdSig && m_VobArena->Ready() ) {
        DX_ZONE( cmdList.Get(), "Scene Vobs" );
        TracyD3D12ZoneCGX( cmdList.Get(), "Scene Vobs" );
        const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(kRainShadowMapSize), static_cast<float>(kRainShadowMapSize), 0.0f, 1.0f };
        const D3D12_RECT     sc = { 0, 0, static_cast<LONG>(kRainShadowMapSize), static_cast<LONG>(kRainShadowMapSize) };
        cmdList->RSSetViewports( 1, &vp );
        cmdList->RSSetScissorRects( 1, &sc );
        cmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        const bool stream = m_ShadowMap.VobStreamCasters();
        Rhi::PipelineState* const clipPso = stream ? m_ShadowMap.GetVobCasterStreamPSO( false ) : m_ShadowMap.GetVobIndirectCasterPSO();
        Rhi::PipelineState* const vobNoAlphaPso = stream ? m_ShadowMap.GetVobCasterStreamPSO( true ) : m_ShadowMap.GetVobIndirectCasterNoAlphaPSO();
        cmdList->SetPipelineState( vobNoAlphaPso ? vobNoAlphaPso : clipPso );
        cmdList->SetGraphicsRootSignature( m_Pipelines.World.RootSig.Get() );
        cmdList->SetGraphicsRoot32BitConstants( 0, 16, &m_RainShadowViewProj, 0 );
        cmdList->SetGraphicsRoot32BitConstants( 11, 12, &m_WindBuffer, 0 );
        const D3D12GpuScene& scene = *m_GpuScene;
        if ( BindVobArenaIA( cmdList, scene.CasterInstances(), scene.CasterInstanceBytes(), D3D12GpuScene::kCasterInstanceStride, &m_Pipelines.World.VobPull ) ) {
            DrawGpuSceneCasters( cmdList, D3D12GpuScene::kCasterViewRain, false, stream );
            if ( vobNoAlphaPso ) cmdList->SetPipelineState( clipPso );
            DrawGpuSceneCasters( cmdList, D3D12GpuScene::kCasterViewRain, true, stream );
        }
    }

    // Unbind before the transition: a DSV that is still the command list's "current" render target when its
    // resource leaves DEPTH_WRITE fails GPU validation on the next draw ("resource state ... invalid for use as
    // depth-read/depth-write"). The caller re-establishes the scene-color RT for the lit passes.
    cmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
    cmdList->TransitionBarrier( m_RainShadowMap.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE );
    m_RainShadowInReadState = true;
}
