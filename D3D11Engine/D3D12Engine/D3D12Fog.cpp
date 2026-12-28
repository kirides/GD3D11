// D3D12GraphicsEngine — height fog + god rays (parity plan item #5). The D3D11 spec is its PostFX
// composition pass: D3D11PfxRenderer::RenderPostFXComposition (constant setup + the fullscreen blit) and
// D3D11PFX_GodRays::RenderToTextureCS (the two quarter-res compute passes that build the ray texture),
// wired together in D3D11GraphicsEngine::OnStartWorldRendering under `compositionActive`.
//
// Structural difference (documented at length in Shaders/D3D12/HeightFog.hlsl): D3D11 copies the whole
// backbuffer to a temp texture so the composition PS can read it and `lerp` in the shader. Both terms are
// pure blend ops, so this port emits premultiplied output and blends it directly onto m_SceneColor — no
// full-resolution HDR copy, no extra pool texture.
//
// Everything here is skipped for indoor worlds and whenever the corresponding renderer setting is off,
// exactly like D3D11 (`DrawFog && isOutdoor`, `EnableGodRays && isOutdoor`).
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12RenderGraph.h"
#include "D3D12RayTracing.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../GSky.h"
#include "../ParticleWeather.h"
#include "../ConstantBufferStructs.h"
#include "../Toolbox.h"
#include "../zCBspTree.h"
#include "../RHI/GpuDebug.h"
#include <memory>

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

namespace {
    // Per-draw root constants of the composition pass (b2 in HeightFog.hlsl).
    struct FogCompositeConsts {
        UINT DepthIndex;
        UINT GodRaysIndex;
        UINT Flags;
        UINT HalfIndex;        // PSUpsample: the half-resolution fog's SRV
        UINT HalfDepthIndex;   // PSUpsample: the half-resolution log2 view distance
        UINT SkyVisIndex;      // kFogFlagSkyVisTex: this frame's viewer sky visibility (1x1 R32F)
        UINT MsaaDepthIndex;   // the MSAA twins: multisampled depth and colour of the opaque scene
        UINT MsaaColorIndex;
    };
    constexpr UINT kFogFlagHeightFog = 1u;
    constexpr UINT kFogFlagGodRays = 2u;
    constexpr UINT kFogFlagEdgeFull = 4u;
    constexpr UINT kFogFlagSkyVisTex = 8u;

    // TransparencyFrameData in Shaders/D3D12/include/TransparencyFog.hlsl, field for field.
    struct TransparencyFrameCB {
        uint32_t OpaqueSceneIndex;
        uint32_t HeightfogIndex;
        uint32_t AtmosphereIndex;
        uint32_t FogActive;
        XMFLOAT4X4 RainViewProj;
        uint32_t RainMapIndex;
        float RainFx;
        float Overcast;
        float SunHeight;
        XMFLOAT3 WeatherTint;
        uint32_t WeatherActive;
        XMFLOAT4X4 ReflViewProj;
        uint32_t ReflDepthIndex;
        uint32_t ReflSteps;
        uint32_t ReflSkyIndex;
        float ReflSsprPlaneY;
        XMFLOAT3 ReflCameraPos;
        float ReflProjA;
        uint32_t ReflViewport;
        uint32_t ReflSsprIndex;
        float ReflProjB;
        uint32_t ReflRtScene;
        XMFLOAT3 ReflSunDir;
        float ReflAmbient;
        XMFLOAT3 ReflSunRadiance;
        uint32_t ReflIrradianceIndex;
        uint32_t MistLayerIndex;
        uint32_t MistDepthIndex;
        uint32_t CloudLayerIndex;
        uint32_t CloudDepthIndex;
        uint32_t GodRayIndex;
        uint32_t Pad[3];
    };
    static_assert( sizeof( TransparencyFrameCB ) == 288, "TransparencyFrameCB must match the HLSL TransparencyFrameData" );

    // The depth buffer is still bound as the DSV from the geometry passes — dropped (color target only)
    // before transitioning it to a shader-resource state. Combined NON_PIXEL|PIXEL because the god-ray mask
    // reads it from a COMPUTE shader and the composition from a PIXEL shader, in the same frame. File-scope
    // (not a RenderFogAndGodRays local) so every pass callback below can reference it without a capture.
    // The backdrop copies rest readable by pixel shaders (transparents) and compute (planar reflections).
    constexpr D3D12_RESOURCE_STATES kBackdropReadState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    constexpr D3D12_RESOURCE_STATES kDepthRead =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    // b0 root constants of GodRays.hlsl's CSMask (padded out to the shared 12-DWORD root signature).
    struct GodRayMaskConsts {
        UINT SceneColorIndex;
        UINT DepthIndex;
        UINT OutputIndex;
        UINT Pad;
    };

    // b0 root constants of GodRays.hlsl's CSZoom — 12 DWORDs, the full width of the shared root signature.
    struct GodRayZoomConsts {
        float Decay;
        float Weight;
        float Center[2];
        float Density;
        float ColorMod[3];
        UINT  MaskIndex;
        UINT  OutputIndex;
        UINT  Pad[2];
    };
    static_assert( sizeof( GodRayZoomConsts ) == 12 * sizeof( UINT ), "CSZoom root constants must be 12 DWORDs" );

    // SkyHazeLut.hlsl's b0 (on the god-ray root sig) and its table size (SKY_HAZE_LUT_SIZE)
    struct SkyHazeLutConsts {
        UINT  OutputIndex;
        UINT  AtmosphereIndex;
        float MieG;
        UINT  Pad;
    };
    constexpr UINT kSkyHazeLutSize = 64;
}


bool D3D12GraphicsEngine::CreateFogConstantBuffers() {
    // One persistently-mapped UPLOAD buffer per frame-in-flight, 512 B: [0,256) the height-fog CB (b0),
    // [256,512) the atmosphere CB (b1). Both root CBV addresses must be 256-byte aligned, hence the split
    // rather than one packed struct. Same pattern as the shared shadow CB (CreateShadowConstantBuffer).
    D3D12MA::ALLOCATION_DESC uploadAlloc = {};
    uploadAlloc.HeapType = DefaultUploadHeapType;

    D3D12_RESOURCE_DESC cbDesc = {};
    cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbDesc.Width = kTransparencyFrameCbOffset + kTransparencyFrameCbSize;
    cbDesc.Height = 1;
    cbDesc.DepthOrArraySize = 1;
    cbDesc.MipLevels = 1;
    cbDesc.Format = DXGI_FORMAT_UNKNOWN;
    cbDesc.SampleDesc.Count = 1;
    cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    static_assert( sizeof( HeightfogConstantBuffer ) <= kFogAtmosphereCbOffset,
        "HeightfogConstantBuffer must fit in the first 256-byte block of the fog CB" );
    static_assert( sizeof( AtmosphereConstantBuffer ) <= 512 - kFogAtmosphereCbOffset,
        "AtmosphereConstantBuffer must fit in the second 256-byte block of the fog CB" );

    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( FAILED( CreateGpuReadRing( cbDesc, m_FogCB[i], GpuRing::Constants ) ) ) {
            Logging::Wrn( "D3D12: failed to create the height-fog constant buffer." );
            return false;
        }
        m_FogCB[i]->SetName( L"HeightFogCB" );
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        if ( FAILED( m_FogCB[i]->Map( 0, &noRead, &mapped ) ) ) return false;
        m_FogCBMapped[i] = static_cast<uint8_t*>( mapped );
        m_FogCBGpu[i] = m_FogCB[i]->GetGPUVirtualAddress();
    }

    // Permanent CBVs over the three blocks, so transparent shaders reach them bindlessly. Non-fatal.
    Rhi::Device* device = m_Rhi.Get();
    bool cbvsReady = true;
    for ( UINT i = 0; i < kBackBufferCount && cbvsReady; ++i ) {
        UINT* const slots[3] = { &m_FogHeightfogCbvSlot[i], &m_FogAtmosphereCbvSlot[i], &m_TransparencyFrameCbvSlot[i] };
        for ( UINT b = 0; b < 3; ++b ) {
            *slots[b] = AllocateSrvSlot();
            if ( *slots[b] == UINT_MAX ) { cbvsReady = false; break; }
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = { m_FogCBGpu[i] + b * 256u, b == 2 ? kTransparencyFrameCbSize : 256u };
            device->CreateConstantBufferView( &cbv, GetSrvCpuHandle( *slots[b] ) );
        }
    }
    m_TransparencyFrameCbvReady = cbvsReady;
    if ( !cbvsReady ) {
        Logging::Wrn( "D3D12: no SRV-heap slots for the transparency fog CBVs - transparent passes skip self-fog." );
    }
    CreateSkyHazeLut();
    return true;
}

/** The sky-coupled haze table (SkyHazeLut.hlsl), 8 KiB. Non-fatal: without it the haze is not sky-coupled. */
void D3D12GraphicsEngine::CreateSkyHazeLut() {
    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = kSkyHazeLutSize;
    dd.Height = kSkyHazeLutSize;
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = DXGI_FORMAT_R16_FLOAT;
    dd.SampleDesc.Count = 1;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            m_SkyHazeLut.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the sky haze table - the haze is not sky-coupled." );
        return;
    }
    m_SkyHazeLut->SetName( L"SkyHazeLut" );
    if ( m_SkyHazeLutSrvSlot == UINT_MAX ) m_SkyHazeLutSrvSlot = AllocateSrvSlot();
    if ( m_SkyHazeLutUavSlot == UINT_MAX ) m_SkyHazeLutUavSlot = AllocateSrvSlot();
    if ( m_SkyHazeLutSrvSlot == UINT_MAX || m_SkyHazeLutUavSlot == UINT_MAX ) { m_SkyHazeLut.Reset(); return; }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R16_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    m_Rhi->CreateShaderResourceView( m_SkyHazeLut.Get(), &srv, GetSrvCpuHandle( m_SkyHazeLutSrvSlot ) );
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R16_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    m_Rhi->CreateUnorderedAccessView( m_SkyHazeLut.Get(), nullptr, &uav, GetSrvCpuHandle( m_SkyHazeLutUavSlot ) );
    m_SkyHazeLutReadable = false;
}

bool D3D12GraphicsEngine::CreateTransparencyBackdrop( INT2 size ) {
    m_TransparencyBackdrop.Reset();
    if ( size.x < 4 || size.y < 4 || !m_Rhi ) return false;

    D3D12MA::ALLOCATION_DESC heapDefault = {};
    heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = static_cast<UINT64>( size.x );
    dd.Height = static_cast<UINT>( size.y );
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = kSceneColorFormat;
    dd.SampleDesc.Count = 1;
    if ( m_Api == Rhi::Backend::Vulkan ) dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;   // CopySceneCompute
    if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &dd, kBackdropReadState, nullptr, m_TransparencyBackdrop.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the transparency backdrop ({}x{}) - additive transparency uses the unfogged scene as its reference.",
            size.x, size.y );
        return false;
    }
    m_TransparencyBackdrop->SetName( L"TransparencyBackdrop" );

    if ( m_TransparencyBackdropSrvSlot == UINT_MAX ) m_TransparencyBackdropSrvSlot = AllocateSrvSlot();
    if ( m_TransparencyBackdropSrvSlot == UINT_MAX ) { m_TransparencyBackdrop.Reset(); return false; }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = kSceneColorFormat;
    m_Rhi->CreateShaderResourceView( m_TransparencyBackdrop.Get(), &srv,
        GetSrvCpuHandle( m_TransparencyBackdropSrvSlot ) );
    CreateBackdropUav( m_TransparencyBackdrop.Get(), kSceneColorFormat, m_TransparencyBackdropUavSlot );
    return true;
}

void D3D12GraphicsEngine::CreateBackdropUav( Rhi::Resource* resource, DXGI_FORMAT format, UINT& slot ) {
    if ( m_Api != Rhi::Backend::Vulkan ) return;
    if ( slot == UINT_MAX ) slot = AllocateSrvSlot();
    if ( slot == UINT_MAX ) return;   // CopyResource then
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = format;
    m_Rhi->CreateUnorderedAccessView( resource, nullptr, &uav, GetSrvCpuHandle( slot ) );
}

bool D3D12GraphicsEngine::CreateTransparencyBackdropDepth( INT2 size ) {
    m_TransparencyBackdropDepth.Reset();
    if ( size.x < 4 || size.y < 4 || !m_Rhi ) return false;
    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = static_cast<UINT64>( size.x );
    dd.Height = static_cast<UINT>( size.y );
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = DXGI_FORMAT_R32_FLOAT;   // CopyResource target of the typeless depth, like the water depth copy
    dd.SampleDesc.Count = 1;
    if ( m_Api == Rhi::Backend::Vulkan ) dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, kBackdropReadState, nullptr,
        m_TransparencyBackdropDepth.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the transparency backdrop depth ({}x{}) - ice keeps its sky-cube sheen.", size.x, size.y );
        return false;
    }
    m_TransparencyBackdropDepth->SetName( L"TransparencyBackdropDepth" );
    if ( m_TransparencyBackdropDepthSrvSlot == UINT_MAX ) m_TransparencyBackdropDepthSrvSlot = AllocateSrvSlot();
    if ( m_TransparencyBackdropDepthSrvSlot == UINT_MAX ) { m_TransparencyBackdropDepth.Reset(); return false; }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    m_Rhi->CreateShaderResourceView( m_TransparencyBackdropDepth.Get(), &srv, GetSrvCpuHandle( m_TransparencyBackdropDepthSrvSlot ) );
    CreateBackdropUav( m_TransparencyBackdropDepth.Get(), DXGI_FORMAT_R32_FLOAT, m_TransparencyBackdropDepthUavSlot );
    return true;
}

/** Scene color and depth into two resting textures in one dispatch, Vulkan only: a depth to color CopyResource goes through a
    buffer there, which took longer than the rest of the copy. False = use CopyResource. */
bool D3D12GraphicsEngine::CopySceneCompute( Rhi::Resource* color, UINT colorUavSlot, Rhi::Resource* depth, UINT depthUavSlot, D3D12_RESOURCE_STATES readState ) {
    if ( m_Api != Rhi::Backend::Vulkan || !m_Pipelines.SsrGate.CopyPSO || !m_DepthBuffer || !color || !depth || colorUavSlot == UINT_MAX
        || depthUavSlot == UINT_MAX || m_SceneColorSrvSlot == UINT_MAX || m_DepthSrvSlot == UINT_MAX ) return false;
    Rhi::ResourceTransition t[4];
    UINT n = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, t[n] ) ) ++n;
    if ( SceneDepthTransition( D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, t[n] ) ) ++n;
    t[n++] = { color, readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    t[n++] = { depth, readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    m_CmdList->TransitionBarriers( t, n );

    const UINT w = static_cast<UINT>( m_Resolution.x ), h = static_cast<UINT>( m_Resolution.y );
    const UINT c[8] = { 0u, 0u, m_SceneColorSrvSlot, m_DepthSrvSlot, colorUavSlot, depthUavSlot, w, h };
    m_CmdList->SetPipelineState( m_Pipelines.SsrGate.CopyPSO.Get() );
    m_CmdList->SetComputeRootSignature( m_Pipelines.SsrGate.RootSig.Get() );
    m_CmdList->SetComputeRoot32BitConstants( 0, 8, c, 0 );
    m_CmdList->Dispatch( ( w + 7 ) / 8, ( h + 7 ) / 8, 1 );

    n = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_RENDER_TARGET, t[n] ) ) ++n;
    t[n++] = { color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readState };
    t[n++] = { depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readState };
    m_CmdList->TransitionBarriers( t, n );
    return true;
}

/** Copies the fogged scene (opaque + water + fog) for the transparent passes' gamma-space add, and with withDepth
    its depth for the reflective ones. Called right after the fog composite, which leaves the scene color a bound
    RENDER_TARGET and the depth readable. */
UINT D3D12GraphicsEngine::CaptureTransparencyBackdrop( bool withDepth, const D3D12_RECT* area ) {
    m_TransparencyBackdropDepthValid = false;
    if ( !m_FrameOpen || !m_CmdList || !m_SceneColor ) return UINT_MAX;
    if ( !m_TransparencyBackdrop ) {
        if ( m_TransparencyBackdropAttempted ) return UINT_MAX;
        m_TransparencyBackdropAttempted = true;
        if ( !CreateTransparencyBackdrop( m_Resolution ) ) return UINT_MAX;
    }

    DX_ZONE( m_CmdList.Get(), "Transparency backdrop" );
    m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
    if ( withDepth && m_DepthBuffer && !m_TransparencyBackdropDepth && !m_TransparencyBackdropDepthAttempted ) {
        m_TransparencyBackdropDepthAttempted = true;
        CreateTransparencyBackdropDepth( m_Resolution );
    }
    if ( withDepth && CopySceneCompute( m_TransparencyBackdrop.Get(), m_TransparencyBackdropUavSlot, m_TransparencyBackdropDepth.Get(),
        m_TransparencyBackdropDepthUavSlot, kBackdropReadState ) ) {
        m_TransparencyBackdropDepthValid = true;
        return m_TransparencyBackdropSrvSlot;
    }
    Rhi::ResourceTransition pre[2];
    UINT n = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_COPY_SOURCE, pre[n] ) ) ++n;
    pre[n++] = { m_TransparencyBackdrop.Get(), kBackdropReadState, D3D12_RESOURCE_STATE_COPY_DEST };
    m_CmdList->TransitionBarriers( pre, n );
    if ( area && !withDepth ) {
        Rhi::TextureCopyLocation dst = {}, src = {};
        dst.pResource = m_TransparencyBackdrop.Get();
        src.pResource = m_SceneColor.Get();
        dst.Type = src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box = { static_cast<UINT>( area->left ), static_cast<UINT>( area->top ), 0,
            static_cast<UINT>( area->right ), static_cast<UINT>( area->bottom ), 1 };
        m_CmdList->CopyTextureRegion( &dst, box.left, box.top, 0, &src, &box );
    } else {
        m_CmdList->CopyResource( m_TransparencyBackdrop.Get(), m_SceneColor.Get() );
    }
    Rhi::ResourceTransition post[2];
    n = 0;
    if ( SceneColorTransition( D3D12_RESOURCE_STATE_RENDER_TARGET, post[n] ) ) ++n;
    post[n++] = { m_TransparencyBackdrop.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kBackdropReadState };
    m_CmdList->TransitionBarriers( post, n );

    if ( withDepth && m_DepthBuffer ) {
        if ( m_TransparencyBackdropDepth ) {
            Rhi::ResourceTransition dpre[2];
            n = 0;
            if ( SceneDepthTransition( D3D12_RESOURCE_STATE_COPY_SOURCE, dpre[n] ) ) ++n;
            dpre[n++] = { m_TransparencyBackdropDepth.Get(), kBackdropReadState, D3D12_RESOURCE_STATE_COPY_DEST };
            m_CmdList->TransitionBarriers( dpre, n );
            m_CmdList->CopyResource( m_TransparencyBackdropDepth.Get(), m_DepthBuffer.Get() );
            m_CmdList->TransitionBarrier( m_TransparencyBackdropDepth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kBackdropReadState );
            m_TransparencyBackdropDepthValid = true;
        }
    }
    return m_TransparencyBackdropSrvSlot;
}

/** Fills this frame's TransparencyFrameData and publishes its CBV for the transparent passes. Runs after
    RenderFogAndGodRays, which wrote the fog blocks it points at. */
void D3D12GraphicsEngine::PrepareTransparencyFrame( UINT backdropSlot, bool backdropWanted ) {
    m_TransparencyFrameIndex = UINT_MAX;
    if ( !m_TransparencyFrameCbvReady || !m_FogCBMapped[m_FrameIndex] ) return;

    static_assert( sizeof( TransparencyFrameCB ) <= kTransparencyFrameCbSize, "transparency frame block overflow" );
    TransparencyFrameCB data = {};
    // The gamma-space add measures against what is actually behind: the fogged copy when fog ran.
    data.OpaqueSceneIndex = backdropSlot != UINT_MAX ? backdropSlot : GetOpaqueSceneSrvIndex( backdropWanted );
    data.HeightfogIndex = m_FogHeightfogCbvSlot[m_FrameIndex];
    data.AtmosphereIndex = m_FogAtmosphereCbvSlot[m_FrameIndex];
    data.FogActive = m_TransparencyFogActive ? 1u : 0u;

    const bool mist = m_FogZoneLayerSrvSlot != UINT_MAX && m_FogZoneDepthSrvSlot != UINT_MAX;
    data.MistLayerIndex = mist ? m_FogZoneLayerSrvSlot : UINT_MAX;
    data.MistDepthIndex = mist ? m_FogZoneDepthSrvSlot : UINT_MAX;

    const bool clouds = m_LowCloudLayerSrvSlot != UINT_MAX && m_LowCloudDepthSrvSlot != UINT_MAX;
    data.CloudLayerIndex = clouds ? m_LowCloudLayerSrvSlot : UINT_MAX;
    data.CloudDepthIndex = clouds ? m_LowCloudDepthSrvSlot : UINT_MAX;
    data.GodRayIndex = m_GodRaySrvSlot;

    // Particle weather (include/ParticleWeather.hlsl, host side shared with D3D11 in ParticleWeather.h). The rain
    // map is the one the lit passes' wetness reads (same validity test as UploadWetnessConstants); it doubles as the
    // sky-occlusion map while dry.
    data.RainViewProj = m_RainShadowViewProj;
    const bool haveRainMap = m_RainShadowResourcesReady && m_RainShadowViewProjValid && m_RainShadowSrvSlot != UINT_MAX;
    data.RainMapIndex = haveRainMap ? m_RainShadowSrvSlot : 0xFFFFFFFFu;
    const ParticleWeather::State weather = ParticleWeather::Gather();
    data.RainFx = weather.RainFx;
    data.Overcast = weather.Overcast;
    data.SunHeight = weather.SunHeight;
    data.WeatherTint = weather.Tint;
    data.WeatherActive = weather.Active ? 1u : 0u;

    // Reflective blended surfaces: march the backdrop's depth, with the water reflections' quality
    data.ReflDepthIndex = UINT_MAX;
    data.ReflSkyIndex = UINT_MAX;
    data.ReflSsprIndex = UINT_MAX;
    WriteTransparencyCamera( data.ReflViewProj, data.ReflViewport );   // always: the water's planar pass reads them too
    if ( m_TransparencyBackdropDepthValid && backdropSlot != UINT_MAX && m_TransparencyBackdropDepthSrvSlot != UINT_MAX ) {
        const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
        Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );   // as BindWorldTransparencyFrameState
        const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
        UINT steps = 0, refine = 0;
        SsrStepsForQuality( settings.WaterSSRQuality, steps, refine );
        data.ReflDepthIndex = m_TransparencyBackdropDepthSrvSlot;
        data.ReflSteps = std::min( steps, 0xFFFFu ) | ( std::min( refine, 0xFFFFu ) << 16 );
        data.ReflSkyIndex = ( m_SkyIblResourcesReady && m_SkyIblValid && m_SkyEnvInReadState && m_SkyEnvSrvSlot != UINT_MAX )
            ? m_SkyEnvSrvSlot : UINT_MAX;
        data.ReflCameraPos = Engine::GAPI->GetCameraPosition();
        // HLSL reads the verbatim matrix column-major: its _33/_43 are the CPU matrix's _33/_34 (as D3D12Water.cpp)
        data.ReflProjA = projM._33;
        data.ReflProjB = projM._34;
        data.ReflSsprIndex = SsprSrvSlot();   // RenderSspr records right after this
        data.ReflSsprPlaneY = m_SsprPlaneY;

        // Ray-traced reflections (D3D12 with ray queries) under the water ray-tracing setting; hits the camera sees
        // still take the lit backdrop, the rest a sun + sky light
        data.ReflIrradianceIndex = UINT_MAX;
        if ( m_RayTracing && m_Pipelines.WorldTransparency.EnvRayQuery && settings.WaterRayTracing != GothicRendererSettings::WATER_RT_OFF
            && m_RayTracing->EnsureScene( RtSceneVobRadius(), m_RtPointShadowsActive ) ) {
            const UINT base = m_RayTracing->PixelScene();
            if ( base != UINT_MAX ) {
                data.ReflRtScene = base + 1;
                data.ReflSunDir = m_ShadowMap.GetSunDirWS();
                const D3D12ShadowMap::SunLight& sun = m_ShadowMap.GetSunLight();
                auto lin = []( float c ) { c = std::clamp( c, 0.0f, 1.0f ); return c <= 0.04045f ? c / 12.92f : std::pow( ( c + 0.055f ) / 1.055f, 2.4f ); };
                data.ReflSunRadiance = XMFLOAT3( lin( sun.Color.x ) * sun.Intensity, lin( sun.Color.y ) * sun.Intensity, lin( sun.Color.z ) * sun.Intensity );
                // The lit passes' ambient: the sky irradiance at its IBL scale, or the flat term (UploadSkyIblConstants)
                data.ReflIrradianceIndex = m_FrameSkyIrradianceIndex;
                data.ReflAmbient = m_FrameSkyIrradianceIndex != UINT_MAX ? m_FrameSkyIblIntensity
                    : sun.Ambient * ( lin( sun.Color.x ) + lin( sun.Color.y ) + lin( sun.Color.z ) ) / 3.0f;
            }
        }
    }
    memcpy( m_FogCBMapped[m_FrameIndex] + kTransparencyFrameCbOffset, &data, sizeof( data ) );
    m_TransparencyFrameIndex = m_TransparencyFrameCbvSlot[m_FrameIndex];
}

/** The camera's world->clip and the viewport, as the transparency block carries them. With no output arguments it
    writes them straight into this frame's block (the water's planar pass, before PrepareTransparencyFrame) and
    returns its CBV; PrepareTransparencyFrame later rewrites the same values. */
UINT D3D12GraphicsEngine::WriteTransparencyCamera( XMFLOAT4X4& viewProj, uint32_t& viewport ) {
    Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );
    viewport = static_cast<uint32_t>( m_Resolution.x ) | ( static_cast<uint32_t>( m_Resolution.y ) << 16 );
    return m_TransparencyFrameCbvSlot[m_FrameIndex];
}

UINT D3D12GraphicsEngine::WriteTransparencyCameraToFrame() {
    if ( !m_FogCBMapped[m_FrameIndex] || m_TransparencyFrameCbvSlot[m_FrameIndex] == UINT_MAX ) return UINT_MAX;
    XMFLOAT4X4 viewProj;
    uint32_t viewport = 0;
    const UINT slot = WriteTransparencyCamera( viewProj, viewport );
    uint8_t* base = m_FogCBMapped[m_FrameIndex] + kTransparencyFrameCbOffset;
    memcpy( base + offsetof( TransparencyFrameCB, ReflViewProj ), &viewProj, sizeof( viewProj ) );
    memcpy( base + offsetof( TransparencyFrameCB, ReflViewport ), &viewport, sizeof( viewport ) );
    return slot;
}


// God-ray mask + zoom textures used to be built here as members (see CreateFogResources's former home) — both
// are purely single-frame scratch (written then read once then dead, no cross-frame data dependency), so they
// are now D3D12RenderGraph-managed transient textures acquired fresh every call inside RenderFogAndGodRays
// instead. Same conversion DoF's scratch textures got — see D3D12DoF.cpp.


bool D3D12GraphicsEngine::EvaluateHeightFogActive() const {
    // Mirrors D3D11's `compositionHeightFog = DrawFog && isOutdoor`, plus a D3D12-side resource check so a
    // failed CreateFog()/CreateFogConstantBuffers() can't switch the shaders' linear fog off with nothing
    // to replace it. Called once per frame at the top of OnStartWorldRendering — before the geometry passes,
    // which consult m_HeightFogActive to suppress their own cheap distance fog.
    if ( !Engine::GAPI->GetRendererState().RendererSettings.DrawFog ) return false;
    if ( !m_Pipelines.Fog.CompositePSO || !m_Pipelines.Fog.CompositeRootSig ) return false;
    if ( !m_FogCBMapped[m_FrameIndex] || !m_SceneColor || !m_DepthBuffer || m_DepthSrvSlot == UINT_MAX ) return false;

    auto* worldInfo = Engine::GAPI->GetLoadedWorldInfo();
    if ( !worldInfo || !worldInfo->BspTree ) return false;
    return worldInfo->BspTree->GetBspTreeMode() == zBSP_MODE_OUTDOOR;
}


/** Registers Fog/God-Ray's passes onto the SHARED per-frame graph — see D3D12DoF.cpp's file header for why
    (RenderDepthOfField's doc comment there covers the general pattern this function, RenderSMAA and
    DrawUnderwaterEffects all follow). Called directly from the postFxGraph construction in D3D12Scene.cpp's
    OnStartWorldRendering. */
void D3D12GraphicsEngine::RenderFogAndGodRays( D3D12RenderGraph& graph ) {
    // Called from OnStartWorldRendering right after water, before particles and every transparent pass —
    // D3D11's slot since its 2026-09 fog reorder. Everything drawn later fogs itself (TransparencyFog.hlsl).
    // Both halves need the depth buffer (sky detection for the rays, position reconstruction for the fog) and
    // both go through the composition draw, so its PSO/root sig/CB are hard requirements for the whole pass.
    m_TransparencyFogActive = false;
    m_GodRaySrvSlot = UINT_MAX;
    if ( !m_FrameOpen || !m_CmdList || !m_SceneColor || !m_DepthBuffer || m_DepthSrvSlot == UINT_MAX ) return;
    if ( !m_Pipelines.Fog.CompositePSO || !m_Pipelines.Fog.CompositeRootSig || !m_FogCBMapped[m_FrameIndex] ) return;

    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    const bool heightFog = m_HeightFogActive;   // evaluated once at the top of the frame

    // God rays: `EnableGodRays && isOutdoor` (D3D11), plus this backend's resource/PSO guards. The outdoor
    // test is already folded into EvaluateHeightFogActive; redo the BSP check here so god rays can still run
    // in the (settings-wise possible) DrawFog=off case. No resource-readiness check any more: the mask/zoom
    // textures are graph-managed transients acquired on demand below, not built ahead of time.
    bool godRays = settings.EnableGodRays
        && m_Pipelines.Fog.MaskPSO && m_Pipelines.Fog.ZoomPSO && m_Pipelines.Fog.GodRayRootSig
        && m_SceneColorSrvSlot != UINT_MAX;
    if ( godRays ) {
        auto* worldInfo = Engine::GAPI->GetLoadedWorldInfo();
        godRays = worldInfo && worldInfo->BspTree && worldInfo->BspTree->GetBspTreeMode() == zBSP_MODE_OUTDOOR;
    }

    auto zoomConsts = std::make_shared<GodRayZoomConsts>();
    if ( godRays ) {
        // --- Sun screen position + weight falloff: a verbatim port of D3D11PFX_GodRays::RenderToTextureCS ---
        GSky* sky = Engine::GAPI->GetSky();
        if ( !sky || sky->GetAtmoshpereSettings().LightDirection.y <= 0 ) {
            godRays = false;   // no god rays at night
        } else {
            XMVECTOR xmSunPosition = XMLoadFloat3( &sky->GetAtmosphereCB().AC_LightPos );
            const float outerRadius = sky->GetAtmosphereCB().AC_OuterRadius;
            xmSunPosition *= outerRadius;
            xmSunPosition += Engine::GAPI->GetCameraPositionXM();

            XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
            XMMATRIX proj = XMLoadFloat4x4( &Engine::GAPI->GetProjectionMatrix() );
            XMMATRIX viewProj = XMMatrixTranspose( XMMatrixMultiply( proj, view ) );
            view = XMMatrixTranspose( view );

            XMFLOAT3 sunViewPosition; XMStoreFloat3( &sunViewPosition, XMVector3TransformCoord( xmSunPosition, view ) );
            XMFLOAT3 sunPosition; XMStoreFloat3( &sunPosition, XMVector3TransformCoord( xmSunPosition, viewProj ) );

            if ( sunViewPosition.z < 0.0f ) {
                godRays = false;   // sun behind the camera
            } else {
                zoomConsts->Decay = settings.GodRayDecay;
                zoomConsts->Weight = settings.GodRayWeight;
                zoomConsts->Density = settings.GodRayDensity;
                zoomConsts->Center[0] = sunPosition.x / 2.0f + 0.5f;
                zoomConsts->Center[1] = sunPosition.y / -2.0f + 0.5f;
                // Shafts carry the sun's time-of-day colour (warm at dawn and dusk)
                const XMFLOAT3 rayColor = Engine::GAPI->GetSky()
                    ? Engine::GAPI->GetSky()->GradeSunColor( XMFLOAT3( settings.GodRayColorMod.x, settings.GodRayColorMod.y, settings.GodRayColorMod.z ) )
                    : XMFLOAT3( settings.GodRayColorMod.x, settings.GodRayColorMod.y, settings.GodRayColorMod.z );
                zoomConsts->ColorMod[0] = rayColor.x;
                zoomConsts->ColorMod[1] = rayColor.y;
                zoomConsts->ColorMod[2] = rayColor.z;

                // Fade the rays out as the sun leaves the screen, so they don't pop at the viewport edge.
                if ( std::abs( zoomConsts->Center[0] - 0.5f ) > 0.5f )
                    zoomConsts->Weight *= std::max( 0.0f, 1.0f - ( std::abs( zoomConsts->Center[0] - 0.5f ) - 0.5f ) / 0.5f );
                if ( std::abs( zoomConsts->Center[1] - 0.5f ) > 0.5f )
                    zoomConsts->Weight *= std::max( 0.0f, 1.0f - ( std::abs( zoomConsts->Center[1] - 0.5f ) - 0.5f ) / 0.5f );

                // MaskIndex/OutputIndex are resolved once the graph actually places the two textures below
                // (their SRV/UAV slots don't exist yet at this point).
            }
        }
    }

    if ( !heightFog && !godRays ) return;

    graph.AddPass( RG_PASS_NAME( "Fog Setup" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        builder.Write( ImportSceneColor( graph ), D3D12_RESOURCE_STATE_RENDER_TARGET );
        builder.Read( ImportSceneDepth( graph ), kDepthRead );
        pass.m_executeCallback = [this]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
            DX_ZONE( cmdList.Get(), "Height fog + god rays" );
            cmdList.OMSetRenderTargets( 1, &m_SceneColorRtv, FALSE, nullptr );
            };
        } );

    // ---------------------------------------------------------------------------------------------------
    // God rays: quarter-res mask -> quarter-res radial blur (both compute, both bindless). Both textures are
    // written then read once then dead, with no cross-frame data dependency — same conversion DoF's scratch
    // textures got (see D3D12DoF.cpp).
    // ---------------------------------------------------------------------------------------------------
    // Resolved by the Zoom pass below; read by the composition pass further down — shared_ptr because both
    // passes' callbacks run later, deferred inside graph.Execute(), long after this function has returned
    // (see D3D12DoF.cpp's file header for why a plain stack local can't be captured by reference here).
    auto godRayZoomSrvSlot = std::make_shared<UINT>( UINT_MAX );
    if ( godRays ) {
        const INT2 godRaySize = { std::max( 1, m_Resolution.x / 4 ), std::max( 1, m_Resolution.y / 4 ) };
        const UINT gx = ( static_cast<UINT>( godRaySize.x ) + 7 ) / 8;
        const UINT gy = ( static_cast<UINT>( godRaySize.y ) + 7 ) / 8;

        // Plain locals (not shared_ptr): a handle is only ever written once, synchronously, inside a pass's
        // own setup lambda — never during the deferred Execute() — so by-value capture in any later lambda
        // already sees the final value. See D3D12DoF.cpp's file header for the full explanation.
        RGResourceHandle maskHandle = RG_INVALID_HANDLE;
        RGResourceHandle zoomHandle = RG_INVALID_HANDLE;

        // --- Mask (scene color + depth -> mask) --- CreateTexture()'s state param gets mask into
        // UNORDERED_ACCESS automatically before this callback runs; the Zoom pass's Read() below
        // transitions it to shader-read afterward — neither needs a manual check/transition here.
        graph.AddPass( RG_PASS_NAME( "God Ray Mask" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
            maskHandle = builder.CreateTexture( { static_cast<uint32_t>( godRaySize.x ), static_cast<uint32_t>( godRaySize.y ),
                static_cast<int>( kPostFxDownsampledFormat ), L"GodRayMask", 1u }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );

            // Scene color must be readable by the mask CS; compute can't run with it bound as an RTV.
            builder.Read( ImportSceneColor( graph ), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );

            pass.m_executeCallback = [this, gx, gy, maskHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
                D3D12RenderTarget* mask = g.GetPhysicalTexture( maskHandle );
                if ( !mask ) return;

                cmdList.OMSetRenderTargets( 0, nullptr, FALSE, nullptr );

                GodRayMaskConsts maskConsts = { m_SceneColorSrvSlot, m_DepthSrvSlot, mask->GetUavSlot(), 0 };
                cmdList.SetComputeRootSignature( m_Pipelines.Fog.GodRayRootSig.Get() );
                cmdList.SetPipelineState( m_Pipelines.Fog.MaskPSO.Get() );
                cmdList.SetComputeRoot32BitConstants( 0, 4, &maskConsts, 0 );
                cmdList.Dispatch( gx, gy, 1 );
                };
            } );

        // --- Radial blur (mask -> zoom) ---
        graph.AddPass( RG_PASS_NAME( "God Ray Zoom" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
            builder.Read( maskHandle, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
            zoomHandle = builder.CreateTexture( { static_cast<uint32_t>( godRaySize.x ), static_cast<uint32_t>( godRaySize.y ),
                static_cast<int>( kPostFxDownsampledFormat ), L"GodRayZoom", 1u }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
            // The composition pass further down reads this pass's result via godRayZoomSrvSlot, a plain
            // shared value — not a graph Read(), so mark the side effect explicitly (see
            // D3D12RenderPass::m_hasExternalSideEffect). Since nothing ever Read()s zoomHandle, its final
            // transition to PIXEL_SHADER_RESOURCE below stays manual too — there's no Read() to hang it off.
            builder.MarkExternalEffect();

            pass.m_executeCallback = [this, gx, gy, zoomConsts, godRayZoomSrvSlot, maskHandle, zoomHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
                D3D12RenderTarget* mask = g.GetPhysicalTexture( maskHandle );
                D3D12RenderTarget* zoom = g.GetPhysicalTexture( zoomHandle );
                if ( !mask || !zoom ) return;

                zoomConsts->MaskIndex = mask->GetSrvSlot();
                zoomConsts->OutputIndex = zoom->GetUavSlot();
                cmdList.SetComputeRootSignature( m_Pipelines.Fog.GodRayRootSig.Get() );
                cmdList.SetPipelineState( m_Pipelines.Fog.ZoomPSO.Get() );
                cmdList.SetComputeRoot32BitConstants( 0, 12, zoomConsts.get(), 0 );
                cmdList.Dispatch( gx, gy, 1 );

                // Result -> pixel-shader readable for the composition below.
                cmdList.TransitionBarrier( zoom->GetResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
                zoom->State = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                *godRayZoomSrvSlot = zoom->GetSrvSlot();
                m_GodRaySrvSlot = zoom->GetSrvSlot();   // the alpha rims, drawn later this frame, add the rays too
                };
            } );
    }

    // ---------------------------------------------------------------------------------------------------
    // Composition: premultiplied fog + additive rays, blended straight onto the HDR scene color. The CB fill
    // below is pure CPU work (a memcpy into a persistently-mapped upload buffer) with no m_CmdList calls, so
    // — unlike everything else in this function — it is safe to run immediately here rather than deferred
    // inside a pass callback: nothing needs it to happen in any particular order relative to recorded GPU
    // commands, only before the GPU actually reads it, which is always true no matter when the CPU writes it.
    // ---------------------------------------------------------------------------------------------------
    if ( heightFog ) {
        // Constant setup below is a line-for-line port of D3D11PfxRenderer::RenderPostFXComposition's
        // `if (settings.DrawFog)` block — same weight ramp, same weather/fog-override lerps, same clamps.
        HeightfogConstantBuffer cb = {};
        const UINT noLut = 0xFFFFFFFFu;
        memcpy( &cb.HF_SkyHaze.w, &noLut, sizeof( noLut ) );   // asuint in the shaders: no haze table
        bool bakeSkyHaze = false;
        {
            auto& proj = Engine::GAPI->GetProjectionMatrix();
            cb.HF_ProjParams = float4( 1.0f / proj._11, 1.0f / proj._22, proj._34, proj._33 );
            cb.HF_JitterOffset = float2( proj._13 * 0.5f, -proj._23 * 0.5f );
        }
        XMStoreFloat4x4( &cb.InvView, XMMatrixInverse( nullptr, Engine::GAPI->GetViewMatrixXM() ) );
        cb.CameraPosition = Engine::GAPI->GetCameraPosition();
        cb.HF_GlobalDensity = settings.FogGlobalDensity;
        cb.HF_HeightFalloff = settings.FogHeightFalloff;

        float height = settings.FogHeight;
        GSky* weatherSky = Engine::GAPI->GetSky();
        const XMFLOAT3 weatherFog = weatherSky ? weatherSky->GetGradedFogColorMod( settings.FogColorMod ) : XMFLOAT3( settings.FogColorMod );
        XMVECTOR color = XMLoadFloat3( &weatherFog );

        const float fnear = 15000.0f;
        const float ffar = 60000.0f;
        const float secScale = std::min<float>( settings.SectionDrawRadius, settings.FogRange );

        cb.HF_WeightZNear = std::max( 0.0f, WORLD_SECTION_SIZE * ( ( secScale - 0.5f ) * 0.7f ) - ( ffar - fnear ) );
        cb.HF_WeightZFar = WORLD_SECTION_SIZE * ( ( secScale - 0.5f ) * 0.8f );

        // No fixed far limit: the old 83200 / 27800 caps were these formulas at 7 sections. The fog now
        // follows min(SectionDrawRadius, FogRange) however far the player draws the world.

#if !defined(BUILD_GOTHIC_1_08k) && !defined(BUILD_1_12F)
        const float fogDensityFactor = 2;
        const float fogDensityFactorRain = ( 1.0f - Engine::GAPI->GetFogOverride() );
#else
        const float fogDensityFactor = pow( 15000.0f / Engine::GAPI->GetFarZ(), 4.0f );
        const float fogDensityFactorRain = 1.0f;
#endif

        if ( Engine::GAPI->GetFogOverride() > 0.0f ) {
            height = Toolbox::lerp( height, Engine::GAPI->GetCameraPosition().y + 10000, Engine::GAPI->GetFogOverride() );
            color = Engine::GAPI->GetFogColor();
#if !defined(BUILD_GOTHIC_1_08k) && !defined(BUILD_1_12F)
            cb.HF_HeightFalloff = Toolbox::lerp( cb.HF_HeightFalloff, 0.000001f, Engine::GAPI->GetFogOverride() );
#endif
            cb.HF_GlobalDensity = Toolbox::lerp( cb.HF_GlobalDensity, cb.HF_GlobalDensity * fogDensityFactor, Engine::GAPI->GetFogOverride() );
#if !defined(BUILD_GOTHIC_1_08k) && !defined(BUILD_1_12F)
            cb.HF_WeightZNear = Toolbox::lerp( cb.HF_WeightZNear, WORLD_SECTION_SIZE * 0.09f, Engine::GAPI->GetFogOverride() );
            cb.HF_WeightZFar = Toolbox::lerp( cb.HF_WeightZFar, WORLD_SECTION_SIZE * 0.8f, Engine::GAPI->GetFogOverride() );
#endif
        }

        cb.HF_FogHeight = height;
        cb.HF_ProjAB = float2( Engine::GAPI->GetProjectionMatrix()._33, Engine::GAPI->GetProjectionMatrix()._34 );

        const float rain = Engine::GAPI->GetRainFXWeight();
        XMFLOAT3 fogColorMod;
        XMStoreFloat3( &fogColorMod, XMVectorLerpV( color, XMLoadFloat3( &settings.RainFogColor ),
            XMVectorReplicate( std::min( 1.0f, rain * 2.0f ) ) ) );
        cb.HF_FogColorMod = fogColorMod;
        // Low-sun glow in the haze around the sun; a fog zone brings its own colour, so it fades out there
        if ( weatherSky ) {
            const XMFLOAT3 glow = weatherSky->GetTimeOfDayGrade().SunGlow;
            const float keep = 1.0f - std::clamp( Engine::GAPI->GetFogOverride(), 0.0f, 1.0f );
            cb.HF_SunGlow = float4( glow.x * keep, glow.y * keep, glow.z * keep, 0.0f );
            // Night haze under open sky; a configured day kind's night window tints it (covered haze keeps its own)
            const XMFLOAT3 night = weatherSky->GradeNightColor( XMFLOAT3( 0.12f, 0.18f, 0.27f ) );
            cb.HF_NightFog = float4( night.x, night.y, night.z, 1.0f );
            // Sky-coupled haze: the dome modulates it by view direction. A fog zone and rain bring their own colour.
            const float couple = weatherSky->GetSkyCoupling();
            const XMFLOAT3 mean = weatherSky->GetSkyHorizonColor();
            if ( couple > 0.0f && std::min( { mean.x, mean.y, mean.z } ) > 1e-5f ) {
                const float atmoG = weatherSky->GetAtmosphereCB().AC_g;
                cb.HF_SkyHaze = float4( couple * keep * ( 1.0f - std::min( 1.0f, Engine::GAPI->GetRainFXWeight() * 2.0f ) ),
                    std::copysign( std::min( std::fabs( atmoG ), GSky::kHazeMieG ), atmoG ), 1.0f / weatherSky->GetSkyHorizonLuma(), 0.0f );
                // The shaders read the dome's luma from the table baked below; no table = no coupling
                bakeSkyHaze = cb.HF_SkyHaze.x > 0.0f && m_SkyHazeLut && m_Pipelines.Fog.SkyHazeLutPSO
                    && m_FogAtmosphereCbvSlot[m_FrameIndex] != 0 && m_TransparencyFrameCbvReady;
                const UINT lut = bakeSkyHaze ? m_SkyHazeLutSrvSlot : noLut;
                memcpy( &cb.HF_SkyHaze.w, &lut, sizeof( lut ) );
                const auto& tod = weatherSky->GetTimeOfDayGrade();
                cb.HF_Glaze = float4( tod.GlazeLift, tod.GlazeGain, tod.GlazeFloorStart, tod.GlazeFloor );
            }
        }
        cb.HF_GlobalDensity = Toolbox::lerp( cb.HF_GlobalDensity, settings.RainFogDensity,
            std::max( rain, weatherSky ? weatherSky->GetWeatherFogDensityWeight() : 0.0f ) * fogDensityFactorRain );

        memcpy( m_FogCBMapped[m_FrameIndex], &cb, sizeof( cb ) );

        // The atmosphere block is whatever GSky computed this frame (DrawSky calls GSky::RenderSky, which
        // refreshes AC_LightPos/AC_CameraPos/... even though D3D12 renders Gothic's fixed-function sky).
        GSky* sky = Engine::GAPI->GetSky();
        if ( sky ) {
            const auto& atmo = sky->GetAtmosphereCB();
            memcpy( m_FogCBMapped[m_FrameIndex] + kFogAtmosphereCbOffset, &atmo, sizeof( atmo ) );
        } else {
            memset( m_FogCBMapped[m_FrameIndex] + kFogAtmosphereCbOffset, 0, sizeof( AtmosphereConstantBuffer ) );
        }
        m_TransparencyFogActive = true;

        // Sky-coupled haze table: the fog passes below and every later transparent pass read it (HF_SkyHaze.w)
        if ( bakeSkyHaze && sky ) {
            const SkyHazeLutConsts lc = { m_SkyHazeLutUavSlot, m_FogAtmosphereCbvSlot[m_FrameIndex], cb.HF_SkyHaze.y, 0u };
            graph.AddPass( RG_PASS_NAME( "Sky Haze Table" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
                builder.MarkExternalEffect();   // read bindlessly through the fog CB, never via a graph Read()
                pass.m_executeCallback = [this, lc]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
                    if ( m_SkyHazeLutReadable )
                        cmdList.TransitionBarrier( m_SkyHazeLut.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
                    cmdList.SetComputeRootSignature( m_Pipelines.Fog.GodRayRootSig.Get() );
                    cmdList.SetPipelineState( m_Pipelines.Fog.SkyHazeLutPSO.Get() );
                    cmdList.SetComputeRoot32BitConstants( 0, 4, &lc, 0 );
                    cmdList.Dispatch( kSkyHazeLutSize / 8, kSkyHazeLutSize / 8, 1 );
                    cmdList.TransitionBarrier( m_SkyHazeLut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE );
                    m_SkyHazeLutReadable = true;
                    };
                } );
        }
    }

    // Half-resolution fog (integrated GPUs, [Debug] HalfResFogOverride / automation `halffog`): the height fog is
    // evaluated once per 2x2 block into an RGBA16F target plus an R16F depth, then a depth-aware upsample blends it
    // onto the scene and adds the god rays at full resolution (HeightFog.hlsl PSFogHalf / PSUpsample).
    const bool halfRes = heightFog && settings.DebugSettings.FeatureSet.HalfResFog
        && m_Pipelines.Fog.HalfPSO && m_Pipelines.Fog.UpsamplePSO && m_Resolution.x >= 4 && m_Resolution.y >= 4;
    // The viewer's sky visibility (9 rain-map lookups) is the same for every pixel: one 1x1 draw per frame, read by
    // the fog passes as a constant (HeightFog.hlsl PSViewerSkyVis). -GPUNOFOGSKYVIS / `igpufixes skyvis=off` = per pixel.
    RGResourceHandle skyVisHandle = RG_INVALID_HANDLE;
    if ( heightFog && m_Pipelines.Fog.SkyVisPSO && GpuDebug::FogSkyVisOnce() ) {
        graph.AddPass( RG_PASS_NAME( "Fog Sky Visibility" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
            skyVisHandle = builder.CreateTexture( { 1u, 1u, static_cast<int>( DXGI_FORMAT_R32_FLOAT ), L"FogSkyVis", 0u },
                D3D12_RESOURCE_STATE_RENDER_TARGET );
            pass.m_executeCallback = [this, skyVisHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
                D3D12RenderTarget* target = g.GetPhysicalTexture( skyVisHandle );
                if ( !target ) return;
                const D3D12_VIEWPORT vp = { 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
                const D3D12_RECT     sc = { 0, 0, 1, 1 };
                cmdList.RSSetViewports( 1, &vp );
                cmdList.RSSetScissorRects( 1, &sc );
                const D3D12_CPU_DESCRIPTOR_HANDLE rtv = target->GetRTV();
                cmdList.OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
                cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
                cmdList.IASetVertexBuffers( 0, 0, nullptr );
                FogCompositeConsts consts = {};
                consts.DepthIndex = m_DepthSrvSlot;
                consts.Flags = kFogFlagHeightFog;
                cmdList.SetPipelineState( m_Pipelines.Fog.SkyVisPSO.Get() );
                cmdList.SetGraphicsRootSignature( m_Pipelines.Fog.CompositeRootSig.Get() );
                cmdList.SetGraphicsRootConstantBufferView( 0, m_FogCBGpu[m_FrameIndex] );
                cmdList.SetGraphicsRootConstantBufferView( 1, m_FogCBGpu[m_FrameIndex] + kFogAtmosphereCbOffset );
                cmdList.SetGraphicsRoot32BitConstants( 2, 8, &consts, 0 );
                cmdList.SetGraphicsRootConstantBufferView( 3, m_ShadowCBGpu[m_FrameIndex] );
                cmdList.DrawInstanced( 3, 1, 0, 0 );
                };
            } );
    }

    RGResourceHandle halfHandle = RG_INVALID_HANDLE;
    RGResourceHandle halfDepthHandle = RG_INVALID_HANDLE;
    if ( halfRes ) {
        const INT2 halfSize = { ( m_Resolution.x + 1 ) / 2, ( m_Resolution.y + 1 ) / 2 };
        graph.AddPass( RG_PASS_NAME( "Fog Half" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
            halfHandle = builder.CreateTexture( { static_cast<uint32_t>( halfSize.x ), static_cast<uint32_t>( halfSize.y ),
                static_cast<int>( DXGI_FORMAT_R16G16B16A16_FLOAT ), L"FogHalf", 0u }, D3D12_RESOURCE_STATE_RENDER_TARGET );
            halfDepthHandle = builder.CreateTexture( { static_cast<uint32_t>( halfSize.x ), static_cast<uint32_t>( halfSize.y ),
                static_cast<int>( DXGI_FORMAT_R16_FLOAT ), L"FogHalfDepth", 0u }, D3D12_RESOURCE_STATE_RENDER_TARGET );
            builder.Read( ImportSceneDepth( graph ), kDepthRead );
            if ( skyVisHandle != RG_INVALID_HANDLE ) builder.Read( skyVisHandle, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
            pass.m_executeCallback = [this, halfHandle, halfDepthHandle, halfSize, skyVisHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
                D3D12RenderTarget* half = g.GetPhysicalTexture( halfHandle );
                D3D12RenderTarget* halfDepth = g.GetPhysicalTexture( halfDepthHandle );
                if ( !half || !halfDepth ) return;
                const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( halfSize.x ), static_cast<float>( halfSize.y ), 0.0f, 1.0f };
                const D3D12_RECT     sc = { 0, 0, halfSize.x, halfSize.y };
                cmdList.RSSetViewports( 1, &vp );
                cmdList.RSSetScissorRects( 1, &sc );
                const D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = { half->GetRTV(), halfDepth->GetRTV() };
                cmdList.OMSetRenderTargets( 2, rtvs, FALSE, nullptr );
                cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
                cmdList.IASetVertexBuffers( 0, 0, nullptr );

                FogCompositeConsts consts = {};
                consts.DepthIndex = m_DepthSrvSlot;
                consts.Flags = kFogFlagHeightFog;
                if ( D3D12RenderTarget* skyVis = skyVisHandle != RG_INVALID_HANDLE ? g.GetPhysicalTexture( skyVisHandle ) : nullptr ) {
                    consts.Flags |= kFogFlagSkyVisTex;
                    consts.SkyVisIndex = skyVis->GetSrvSlot();
                }
                cmdList.SetPipelineState( m_Pipelines.Fog.HalfPSO.Get() );
                cmdList.SetGraphicsRootSignature( m_Pipelines.Fog.CompositeRootSig.Get() );
                cmdList.SetGraphicsRootConstantBufferView( 0, m_FogCBGpu[m_FrameIndex] );
                cmdList.SetGraphicsRootConstantBufferView( 1, m_FogCBGpu[m_FrameIndex] + kFogAtmosphereCbOffset );
                cmdList.SetGraphicsRoot32BitConstants( 2, 8, &consts, 0 );
                cmdList.SetGraphicsRootConstantBufferView( 3, m_ShadowCBGpu[m_FrameIndex] );
                cmdList.DrawInstanced( 3, 1, 0, 0 );
                };
            } );
    }

    graph.AddPass( RG_PASS_NAME( "Fog Composition" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        builder.Write( ImportSceneColor( graph ), D3D12_RESOURCE_STATE_RENDER_TARGET );
        if ( halfHandle != RG_INVALID_HANDLE ) {
            builder.Read( halfHandle, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
            builder.Read( halfDepthHandle, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        }
        if ( skyVisHandle != RG_INVALID_HANDLE ) builder.Read( skyVisHandle, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        pass.m_executeCallback = [this, heightFog, godRays, godRayZoomSrvSlot, halfHandle, halfDepthHandle, skyVisHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
            D3D12RenderTarget* half = halfHandle != RG_INVALID_HANDLE ? g.GetPhysicalTexture( halfHandle ) : nullptr;
            D3D12RenderTarget* halfDepth = halfDepthHandle != RG_INVALID_HANDLE ? g.GetPhysicalTexture( halfDepthHandle ) : nullptr;
            if ( !halfDepth ) half = nullptr;
            const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
            const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
            cmdList.RSSetViewports( 1, &vp );
            cmdList.RSSetScissorRects( 1, &sc );
            cmdList.OMSetRenderTargets( 1, &m_SceneColorRtv, FALSE, nullptr );   // no DSV: depth is being read as an SRV
            cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            cmdList.IASetVertexBuffers( 0, 0, nullptr );

            FogCompositeConsts consts = {};
            consts.DepthIndex = m_DepthSrvSlot;
            consts.GodRaysIndex = godRays ? *godRayZoomSrvSlot : 0u;
            consts.Flags = ( heightFog ? kFogFlagHeightFog : 0u ) | ( godRays ? kFogFlagGodRays : 0u );
            consts.HalfIndex = half ? half->GetSrvSlot() : 0u;
            consts.HalfDepthIndex = half ? halfDepth->GetSrvSlot() : 0u;
            if ( GpuDebug::FogEdgeFull() ) consts.Flags |= kFogFlagEdgeFull;
            if ( D3D12RenderTarget* skyVis = skyVisHandle != RG_INVALID_HANDLE ? g.GetPhysicalTexture( skyVisHandle ) : nullptr ) {
                consts.Flags |= kFogFlagSkyVisTex;
                consts.SkyVisIndex = skyVis->GetSrvSlot();
            }

            // With MSAA the twins fog every sample of an edge pixel (D3D12Msaa.cpp)
            const bool msaa = m_MsaaSceneReady && ( half ? m_MsaaPipelines->Fog.UpsamplePSO : m_MsaaPipelines->Fog.CompositePSO );
            const D3D12PipelineState::FogPipeline& fogPipes = msaa ? m_MsaaPipelines->Fog : m_Pipelines.Fog;
            consts.MsaaDepthIndex = m_MsaaDepthSrvSlot;
            consts.MsaaColorIndex = m_MsaaColorSrvSlot;
            cmdList.SetPipelineState( half ? fogPipes.UpsamplePSO.Get() : fogPipes.CompositePSO.Get() );
            cmdList.SetGraphicsRootSignature( fogPipes.CompositeRootSig.Get() );
            cmdList.SetGraphicsRootConstantBufferView( 0, m_FogCBGpu[m_FrameIndex] );                            // b0 height fog
            cmdList.SetGraphicsRootConstantBufferView( 1, m_FogCBGpu[m_FrameIndex] + kFogAtmosphereCbOffset );   // b1 atmosphere
            cmdList.SetGraphicsRoot32BitConstants( 2, 8, &consts, 0 );
            cmdList.SetGraphicsRootConstantBufferView( 3, m_ShadowCBGpu[m_FrameIndex] );                         // b3 DDGI block
            cmdList.DrawInstanced( 3, 1, 0, 0 );

            // The depth stays readable for the low-cloud composite; the scene color stays bound as the RTV.
            m_ColorTargetIsHDR = true;
            };
        } );
}
