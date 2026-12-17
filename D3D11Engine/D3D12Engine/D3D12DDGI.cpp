// D3D12GraphicsEngine — ray-traced probe-volume global illumination, DDGI (Shaders/D3D12/DDGI.hlsl).
//
// A box of probes on a world-aligned grid follows the camera. Every frame each probe traces a rotated
// spherical-Fibonacci ray set against the frame's ray-traced scene (D3D12RayTracing::PixelScene); hits are lit
// by the sun, the nearest point lights and last frame's probes. The rays are folded into an irradiance and a
// distance atlas with hysteresis; the lit passes sample them through the shadow CB's DDGI block
// (include/DDGISample.hlsl, called from ComputeSunLightingPBR).
//
// Atlases ping-pong so the update reads last frame's values as SRVs: [m_DdgiCurrent] is the newest. Both rest in
// PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE; the ray buffer rests in UNORDERED_ACCESS.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12RayTracing.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../WorldObjects.h"
#include "../zCVobLight.h"
#include "../RHI/GpuDebug.h"
#include <random>

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

namespace {
    constexpr D3D12_RESOURCE_STATES kDdgiAtlasState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr DXGI_FORMAT kDdgiAtlasFormat[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT };
    constexpr UINT kDdgiTile[] = { 8, 16 };   // DDGISample.hlsl's kDdgiIrrTile / kDdgiDistTile
    constexpr float kDdgiMaxRayDistance = 6000.0f;
    constexpr UINT kDdgiMaxLights = 64;       // lights a hit may be lit by (DDGI.hlsl shadows the first kDdgiMaxShadowedLights in reach)
    constexpr UINT kDdgiMaxRays = 128;        // DDGI.hlsl's kDdgiMaxRays

    struct DdgiQuality { int Counts[3]; UINT Rays; float Hysteresis; };
    DdgiQuality DdgiQualityFor( int quality ) {
        switch ( quality ) {
        case 0: return { { 24, 8, 24 }, 32, 0.98f };
        case 2: return { { 40, 12, 40 }, 96, 0.96f };
        default: return { { 32, 10, 32 }, 64, 0.97f };
        }
    }

    struct DdgiRootConstants {
        UINT RayBufferIndex, IrradianceUav, DistanceUav, SceneBase;
        UINT IrradiancePrev, DistancePrev, LightCount, RaysPerProbe;
        int PrevOrigin[3]; UINT Flags;
        float RotX[3]; float MaxRayDistance;
        float RotY[3]; float Hysteresis;
        float RotZ[3];
    };
    static_assert( sizeof( DdgiRootConstants ) == 23 * 4, "DdgiRootConstants must match DdgiCB in DDGI.hlsl" );

    float DdgiSpacingOf( const DDGISettings& s ) { return std::max( 1.0f, s.Spacing ) * 100.0f; }
}

bool D3D12GraphicsEngine::EnsureDdgiResources( int quality ) {
    if ( quality == m_DdgiQuality && m_DdgiRayBuffer ) return true;
    Rhi::Device* device = m_Rhi.Get();
    if ( !device ) return false;

    for ( auto& parity : m_DdgiAtlas )
        for ( auto& atlas : parity )
            if ( atlas ) QueueResourceForRelease( std::move( atlas ) );
    if ( m_DdgiRayBuffer ) QueueResourceForRelease( std::move( m_DdgiRayBuffer ) );
    m_DdgiQuality = -1;
    m_DdgiHistoryValid = false;

    const DdgiQuality q = DdgiQualityFor( quality );
    const UINT columns = static_cast<UINT>( q.Counts[0] * q.Counts[1] );
    const UINT rows = static_cast<UINT>( q.Counts[2] );
    const UINT probes = columns * rows;

    for ( UINT kind = 0; kind < DDGI_ATLAS_COUNT; ++kind ) {
        const UINT w = columns * kDdgiTile[kind], h = rows * kDdgiTile[kind];
        for ( UINT parity = 0; parity < 2; ++parity ) {
            D3D12_RESOURCE_DESC dd = {};
            dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            dd.Width = w;
            dd.Height = h;
            dd.DepthOrArraySize = 1;
            dd.MipLevels = 1;
            dd.Format = kDdgiAtlasFormat[kind];
            dd.SampleDesc.Count = 1;
            dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<Rhi::Resource>& tex = m_DdgiAtlas[parity][kind];
            if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, kDdgiAtlasState, nullptr,
                    tex.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
                Logging::Wrn( "D3D12: failed to create a DDGI atlas ({}x{}).", w, h );
                return false;
            }
            tex->SetName( kind == DDGI_IRRADIANCE ? L"DdgiIrradiance" : L"DdgiDistance" );

            UINT& srvSlot = m_DdgiSrvSlots[parity][kind];
            UINT& uavSlot = m_DdgiUavSlots[parity][kind];
            if ( srvSlot == UINT_MAX ) srvSlot = AllocateSrvSlot();
            if ( uavSlot == UINT_MAX ) uavSlot = AllocateSrvSlot();
            if ( srvSlot == UINT_MAX || uavSlot == UINT_MAX ) return false;

            D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.Format = kDdgiAtlasFormat[kind];
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView( tex.Get(), &srv, GetSrvCpuHandle( srvSlot ) );

            D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
            uav.Format = kDdgiAtlasFormat[kind];
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView( tex.Get(), nullptr, &uav, GetSrvCpuHandle( uavSlot ) );
        }
        UINT* size = kind == DDGI_IRRADIANCE ? m_DdgiIrrAtlasSize : m_DdgiDistAtlasSize;
        size[0] = w;
        size[1] = h;
    }

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>( probes ) * q.Rays * 8u;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            m_DdgiRayBuffer.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: failed to create the DDGI ray buffer." );
        return false;
    }
    m_DdgiRayBuffer->SetName( L"DdgiRays" );
    if ( m_DdgiRayUavSlot == UINT_MAX ) m_DdgiRayUavSlot = AllocateSrvSlot();
    if ( m_DdgiRayUavSlot == UINT_MAX ) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC rayUav = {};
    rayUav.Format = DXGI_FORMAT_UNKNOWN;
    rayUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    rayUav.Buffer.NumElements = probes * q.Rays;
    rayUav.Buffer.StructureByteStride = 8;
    device->CreateUnorderedAccessView( m_DdgiRayBuffer.Get(), nullptr, &rayUav, GetSrvCpuHandle( m_DdgiRayUavSlot ) );

    for ( int i = 0; i < 3; ++i ) m_DdgiCounts[i] = q.Counts[i];
    m_DdgiRays = q.Rays;
    m_DdgiQuality = quality;
    Logging::Inf( "D3D12: DDGI volume {}x{}x{} probes, {} rays each.", q.Counts[0], q.Counts[1], q.Counts[2], q.Rays );
    return true;
}

bool D3D12GraphicsEngine::IsDdgiEnabled() const {
    return Engine::GAPI->GetRendererState().RendererSettings.DdgiSettings.Enabled
        && m_RayTracing && m_RayTracing->CanTrace()
        && m_Pipelines.Ddgi.TracePSO && m_Pipelines.Ddgi.IrradiancePSO && m_Pipelines.Ddgi.DistancePSO
        && m_LightBuffer[m_FrameIndex] && m_ShadowCBGpu[m_FrameIndex] != 0 && m_ShadowCBMapped[m_FrameIndex];
}

float D3D12GraphicsEngine::DdgiSceneRadius() const {
    if ( !IsDdgiEnabled() ) return 0.0f;
    const DDGISettings& s = Engine::GAPI->GetRendererState().RendererSettings.DdgiSettings;
    const DdgiQuality q = DdgiQualityFor( s.Quality );
    // Corner of the box plus a full ray
    const float halfExtent = 0.5f * static_cast<float>( std::max( q.Counts[0], q.Counts[2] ) ) * DdgiSpacingOf( s );
    return halfExtent * 1.415f + kDdgiMaxRayDistance;
}

void D3D12GraphicsEngine::UploadDdgiConstants() {
    if ( !m_ShadowCBMapped[m_FrameIndex] ) return;
    DdgiCBData cb = {};
    if ( m_DdgiPublished ) {
        const DDGISettings& s = Engine::GAPI->GetRendererState().RendererSettings.DdgiSettings;
        for ( int i = 0; i < 3; ++i ) {
            cb.Origin[i] = m_DdgiOrigin[i];
            cb.Counts[i] = m_DdgiCounts[i];
        }
        cb.IrradianceIndex = m_DdgiSrvSlots[m_DdgiCurrent][DDGI_IRRADIANCE] + 1;
        cb.DistanceIndex = m_DdgiSrvSlots[m_DdgiCurrent][DDGI_DISTANCE] + 1;
        cb.Spacing = DdgiSpacingOf( s );
        cb.Intensity = s.Intensity;
        const GILookSettings& look = Engine::GAPI->GetRendererState().RendererSettings.GiLook;
        cb.MaxDarkening = look.Contrast;
        cb.Saturation = look.Saturation;
        cb.IrrInvSize[0] = 1.0f / static_cast<float>( m_DdgiIrrAtlasSize[0] );
        cb.IrrInvSize[1] = 1.0f / static_cast<float>( m_DdgiIrrAtlasSize[1] );
        cb.DistInvSize[0] = 1.0f / static_cast<float>( m_DdgiDistAtlasSize[0] );
        cb.DistInvSize[1] = 1.0f / static_cast<float>( m_DdgiDistAtlasSize[1] );
    }
    memcpy( m_ShadowCBMapped[m_FrameIndex] + kDdgiCbOffset, &cb, sizeof( cb ) );
}

UINT D3D12GraphicsEngine::GatherDdgiLights( const XMFLOAT3& center, float halfDiagonal ) {
    const UINT frame = m_FrameIndex;
    if ( !m_DdgiLightBuffer[frame] ) {
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>( kDdgiMaxLights ) * sizeof( GPULight );
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE noRead = { 0, 0 };
        if ( FAILED( CreateGpuReadRing( bd, m_DdgiLightBuffer[frame] ) )
            || FAILED( m_DdgiLightBuffer[frame]->Map( 0, &noRead, reinterpret_cast<void**>( &m_DdgiLightPtr[frame] ) ) ) ) {
            m_DdgiLightBuffer[frame].Reset();
            m_DdgiLightPtr[frame] = nullptr;
            return 0;
        }
        m_DdgiLightBuffer[frame]->SetName( L"DdgiLights" );
    }

    struct Pick { uintptr_t id; XMFLOAT3 pos; XMFLOAT3 color; float range; float distSq; bool moving; };
    static std::vector<Pick> s_picks;
    s_picks.clear();
    const bool dropStatic = Engine::GAPI->GetRendererState().RendererSettings.DisableStaticPointlights;
    // Static level lights are already in Gothic's baked lighting: the probes take only dynamic ones (torches,
    // spells, PFX), as SSGI does. -GISTATICLIGHTS keeps them, the old look, for A/B.
    static const bool s_keepStatic = GpuDebug::CommandLineHas( "-GISTATICLIGHTS" );
    const XMVECTOR c = XMLoadFloat3( &center );
    for ( const auto& [vob, info] : Engine::GAPI->GetVobLightMap() ) {
        if ( !info || !info->Vob || !info->Vob->IsEnabled() ) continue;
        const bool isStatic = info->Vob->IsStatic();
        if ( isStatic && dropStatic ) continue;
        if ( isStatic && !info->IsPFXVobLight && !s_keepStatic ) continue;
        const float range = info->Vob->GetLightRange();
        if ( range <= 0.0f ) continue;
        const XMFLOAT3 pos = info->Vob->GetPositionWorld();
        const float distSq = XMVectorGetX( XMVector3LengthSq( XMVectorSubtract( XMLoadFloat3( &pos ), c ) ) );
        const float reach = halfDiagonal + range;
        if ( distSq > reach * reach ) continue;
        // Colour as last animated: visible lights ran DoAnimation this frame, the rest keep their last frame
        constexpr float lightFactor = 1.2f;   // as BuildFrameLightBuffer, and the same linear conversion
        const XMFLOAT3 color = GothicLightColorToLinear( info->Vob->GetLightColor(), lightFactor );
        s_picks.push_back( { reinterpret_cast<uintptr_t>( info->Vob ), pos, color, range, distSq, !isStatic || info->IsPFXVobLight } );
    }
    if ( Engine::GAPI->GetRendererState().RendererSettings.GiLook.EffectLights ) {
        for ( const EffectLightInfo& e : m_EffectLights ) {
            const float distSq = XMVectorGetX( XMVector3LengthSq( XMVectorSubtract( XMLoadFloat3( &e.Position ), c ) ) );
            const float reach = halfDiagonal + e.Radius;
            if ( distSq > reach * reach ) continue;
            s_picks.push_back( { reinterpret_cast<uintptr_t>( &e ), e.Position, e.Color, e.Radius, distSq, true } );
        }
    }
    // Total order so the cap cannot flicker between equally distant lights
    std::sort( s_picks.begin(), s_picks.end(), []( const Pick& a, const Pick& b ) {
        if ( a.moving != b.moving ) return a.moving;
        if ( a.distSq != b.distSq ) return a.distSq < b.distSq;
        return a.id < b.id;
    } );

    const UINT count = std::min( static_cast<UINT>( s_picks.size() ), kDdgiMaxLights );
    std::array<GPULight, kDdgiMaxLights> stage = {};
    for ( UINT i = 0; i < count; ++i ) {
        GPULight& L = stage[i];
        L.Range = s_picks[i].range;
        // .w flags a moving light: DDGI.hlsl lets the probes around it follow it quickly
        L.Color = XMFLOAT4( s_picks[i].color.x, s_picks[i].color.y, s_picks[i].color.z, s_picks[i].moving ? 1.0f : 0.0f );
        L.PositionWorld = s_picks[i].pos;
        L.ShadowOrigin = s_picks[i].pos;
        L.ShadowRange = s_picks[i].range;
    }
    if ( count ) memcpy( m_DdgiLightPtr[frame], stage.data(), count * sizeof( GPULight ) );
    return count;
}

void D3D12GraphicsEngine::RenderDDGI() {
    // Runs every world frame so the CB block is always current; off publishes zero indices.
    m_DdgiPublished = false;
    const DDGISettings& settings = Engine::GAPI->GetRendererState().RendererSettings.DdgiSettings;

    if ( m_FrameOpen && m_CmdList && IsDdgiEnabled() && EnsureDdgiResources( settings.Quality )
        && m_RayTracing->EnsureScene( RtSceneVobRadius(), m_RtPointShadowsActive ) ) {
        const UINT sceneBase = m_RayTracing->PixelScene();
        if ( sceneBase != UINT_MAX ) {
            DX_ZONE( m_CmdList.Get(), "DDGI" );
            TracyD3D12ZoneCGX( m_CmdList.Get(), "DDGI" );

            const DdgiQuality q = DdgiQualityFor( settings.Quality );
            const float spacing = DdgiSpacingOf( settings );
            if ( spacing != m_DdgiHistorySpacing ) m_DdgiHistoryValid = false;
            const bool history = m_DdgiHistoryValid;

            const XMFLOAT3 cam = Engine::GAPI->GetCameraPosition();
            const float camArr[3] = { cam.x, cam.y, cam.z };
            int origin[3];
            for ( int i = 0; i < 3; ++i )
                origin[i] = static_cast<int>( std::floor( camArr[i] / spacing ) ) - m_DdgiCounts[i] / 2;

            const UINT read = m_DdgiCurrent, write = m_DdgiCurrent ^ 1u;
            const UINT probes = static_cast<UINT>( m_DdgiCounts[0] * m_DdgiCounts[1] * m_DdgiCounts[2] );

            DdgiRootConstants rc = {};
            rc.RayBufferIndex = m_DdgiRayUavSlot;
            rc.IrradianceUav = m_DdgiUavSlots[write][DDGI_IRRADIANCE];
            rc.DistanceUav = m_DdgiUavSlots[write][DDGI_DISTANCE];
            rc.SceneBase = sceneBase;
            rc.IrradiancePrev = m_DdgiSrvSlots[read][DDGI_IRRADIANCE];
            rc.DistancePrev = m_DdgiSrvSlots[read][DDGI_DISTANCE];
            const float halfExtent = 0.5f * spacing * static_cast<float>( std::max( { m_DdgiCounts[0], m_DdgiCounts[1], m_DdgiCounts[2] } ) );
            rc.LightCount = GatherDdgiLights( cam, halfExtent * 1.733f + kDdgiMaxRayDistance * 0.25f );
            rc.RaysPerProbe = std::min( m_DdgiRays, kDdgiMaxRays );
            for ( int i = 0; i < 3; ++i ) rc.PrevOrigin[i] = history ? m_DdgiOrigin[i] : origin[i];
            rc.Flags = history ? 2u : 1u;
            rc.MaxRayDistance = kDdgiMaxRayDistance;
            rc.Hysteresis = q.Hysteresis;

            // A fresh random rotation of the ray set each frame (Shoemake's uniform quaternion)
            static std::minstd_rand s_rng( 0x5EED );
            std::uniform_real_distribution<float> u01( 0.0f, 1.0f );
            const float u1 = u01( s_rng ), u2 = u01( s_rng ) * XM_2PI, u3 = u01( s_rng ) * XM_2PI;
            const XMVECTOR quat = XMVectorSet( std::sqrt( 1.0f - u1 ) * std::sin( u2 ), std::sqrt( 1.0f - u1 ) * std::cos( u2 ),
                std::sqrt( u1 ) * std::sin( u3 ), std::sqrt( u1 ) * std::cos( u3 ) );
            XMFLOAT3X3 rot;
            XMStoreFloat3x3( &rot, XMMatrixRotationQuaternion( XMQuaternionNormalize( quat ) ) );
            const float rows[3][3] = { { rot._11, rot._12, rot._13 }, { rot._21, rot._22, rot._23 }, { rot._31, rot._32, rot._33 } };
            for ( int i = 0; i < 3; ++i ) {
                rc.RotX[i] = rows[0][i];
                rc.RotY[i] = rows[1][i];
                rc.RotZ[i] = rows[2][i];
            }

            // The trace reads the new box from the CB block, so publish it before recording
            for ( int i = 0; i < 3; ++i ) m_DdgiOrigin[i] = origin[i];
            m_DdgiCurrent = write;
            m_DdgiPublished = true;
            UploadDdgiConstants();

            m_CmdList->SetComputeRootSignature( m_Pipelines.Ddgi.RootSig.Get() );
            m_CmdList->SetComputeRootConstantBufferView( 0, m_ShadowCBGpu[m_FrameIndex] );
            m_CmdList->SetComputeRoot32BitConstants( 1, sizeof( rc ) / 4, &rc, 0 );
            // A bound root SRV must be valid even with no lights; the frame's light buffer stands in
            m_CmdList->SetComputeRootShaderResourceView( 2, rc.LightCount
                ? m_DdgiLightBuffer[m_FrameIndex]->GetGPUVirtualAddress() : m_LightBuffer[m_FrameIndex]->GetGPUVirtualAddress() );

            m_CmdList->SetPipelineState( m_Pipelines.Ddgi.TracePSO.Get() );
            m_CmdList->Dispatch( ( rc.RaysPerProbe + 31 ) / 32, probes, 1 );

            m_CmdList->UAVBarrier( m_DdgiRayBuffer.Get() );
            m_CmdList->TransitionBarriers( {
                { m_DdgiAtlas[write][DDGI_IRRADIANCE].Get(), kDdgiAtlasState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
                { m_DdgiAtlas[write][DDGI_DISTANCE].Get(), kDdgiAtlasState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            } );
            m_CmdList->SetPipelineState( m_Pipelines.Ddgi.IrradiancePSO.Get() );
            m_CmdList->Dispatch( probes, 1, 1 );
            m_CmdList->SetPipelineState( m_Pipelines.Ddgi.DistancePSO.Get() );
            m_CmdList->Dispatch( probes, 1, 1 );
            m_CmdList->TransitionBarriers( {
                { m_DdgiAtlas[write][DDGI_IRRADIANCE].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kDdgiAtlasState },
                { m_DdgiAtlas[write][DDGI_DISTANCE].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kDdgiAtlasState },
            } );
            // The next frame's trace overwrites the rays the updates just read
            m_CmdList->UAVBarrier( m_DdgiRayBuffer.Get() );

            m_DdgiHistoryValid = true;
            m_DdgiHistorySpacing = spacing;
            return;
        }
    }
    UploadDdgiConstants();
}
