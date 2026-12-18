// D3D12GraphicsEngine — fog zone volumes (Shaders/D3D12/FogZones.hlsl, zones from FogZones.h).
//
// Gothic's zCZoneZFog zones only shorten the far plane and tint the fog once the camera is inside. Here each nearby
// zone is also drawn as drifting mist from outside: a half-resolution march like the low clouds', blended onto the
// scene after the low cloud composite.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12PipelineState.h"
#include "D3D12RenderGraph.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../GSky.h"
#include "../FogZones.h"
#include "../ConstantBufferStructs.h"

#include "D3D12EngineCommon.h"

bool D3D12GraphicsEngine::CreateFogZoneConstantBuffers() {
    static_assert( sizeof( FogZoneConstantBuffer ) <= kFogZoneAtmosphereCbOffset, "FogZoneCB must fit the first block" );
    static_assert( sizeof( AtmosphereConstantBuffer ) <= 512, "atmosphere must fit the second block" );

    D3D12_RESOURCE_DESC cbDesc = {};
    cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbDesc.Width = kFogZoneAtmosphereCbOffset + 512;
    cbDesc.Height = 1;
    cbDesc.DepthOrArraySize = 1;
    cbDesc.MipLevels = 1;
    cbDesc.Format = DXGI_FORMAT_UNKNOWN;
    cbDesc.SampleDesc.Count = 1;
    cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for ( UINT i = 0; i < kBackBufferCount; ++i ) {
        if ( FAILED( CreateGpuReadRing( cbDesc, m_FogZoneCB[i], GpuRing::Constants ) ) ) {
            Logging::Wrn( "D3D12: failed to create the fog zone constant buffer." );
            return false;
        }
        m_FogZoneCB[i]->SetName( L"FogZoneCB" );
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        if ( FAILED( m_FogZoneCB[i]->Map( 0, &noRead, &mapped ) ) ) return false;
        m_FogZoneCBMapped[i] = static_cast<uint8_t*>( mapped );
        m_FogZoneCBGpu[i] = m_FogZoneCB[i]->GetGPUVirtualAddress();
    }
    return true;
}

namespace {
    // GothicAPI::GetFogColor's mix for a zone colour: Gothic's override tint, clamped to length 0.5, over the fog colour
    XMFLOAT3 ZoneFogColor( const FogZones::Zone& z, const XMFLOAT3& sceneFog ) {
        if ( !z.OverrideColor ) return sceneFog;
        XMVECTOR c = XMLoadFloat3( &z.Color );
        float len = XMVectorGetX( XMVector3Length( c ) );
        if ( len > 0.5f ) { c = XMVector3Normalize( c ) * 0.5f; len = 0.5f; }
        XMFLOAT3 out;
        XMStoreFloat3( &out, XMVectorLerp( XMLoadFloat3( &sceneFog ), c, len * 2.0f ) );
        return out;
    }

    // The _SUB zones nearest the camera as ellipsoid slots (amount 0 = unused); returns the light left at the camera
    float FillSubZones( const XMFLOAT3& camPos, XMFLOAT4 ( &centerAmount )[kFogZoneMaxSub], XMFLOAT4 ( &invRadiusInner )[kFogZoneMaxSub] ) {
        for ( uint32_t i = 0; i < kFogZoneMaxSub; ++i ) {
            centerAmount[i] = XMFLOAT4( 0.0f, 0.0f, 0.0f, 0.0f );
            invRadiusInner[i] = XMFLOAT4( 0.0f, 0.0f, 0.0f, 1.0f );
        }
        if ( !Engine::GAPI->GetRendererState().RendererSettings.EnableFogZoneVolumes ) return 1.0f;
        uint32_t picked[kFogZoneMaxSub];
        const uint32_t count = FogZones::SelectNear( camPos, std::numeric_limits<float>::max(), picked, kFogZoneMaxSub, true );
        float cameraLight = 1.0f;
        for ( uint32_t i = 0; i < count; ++i ) {
            const FogZones::Zone& z = FogZones::All()[picked[i]];
            const XMFLOAT3 c( ( z.Min.x + z.Max.x ) * 0.5f, ( z.Min.y + z.Max.y ) * 0.5f, ( z.Min.z + z.Max.z ) * 0.5f );
            const XMFLOAT3 h( ( z.Max.x - z.Min.x ) * 0.5f, ( z.Max.y - z.Min.y ) * 0.5f, ( z.Max.z - z.Min.z ) * 0.5f );
            centerAmount[i] = XMFLOAT4( c.x, c.y, c.z, z.SubtractLight );
            invRadiusInner[i] = XMFLOAT4( 1.0f / h.x, 1.0f / h.y, 1.0f / h.z, z.InnerRange );
            cameraLight *= FogZones::SubLightAt( z, camPos );
        }
        return cameraLight;
    }
}

void D3D12GraphicsEngine::UploadFogSubConstants() {
    if ( !m_ShadowCBMapped[m_FrameIndex] ) return;
    FogSubCBData sub;
    FillSubZones( Engine::GAPI->GetCameraPosition(), sub.CenterAmount, sub.InvRadiusInner );
    memcpy( m_ShadowCBMapped[m_FrameIndex] + kFogSubCbOffset, &sub, sizeof( sub ) );
}

void D3D12GraphicsEngine::GenerateFogZones() {
    m_FogZoneLayerSrvSlot = UINT_MAX;
    m_FogZoneDepthSrvSlot = UINT_MAX;
    m_FogZoneCompositeActive = false;

    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    GSky* sky = Engine::GAPI->GetSky();
    if ( !settings.EnableFogZoneVolumes ) return;
    if ( !m_FrameOpen || !m_CmdList || !sky || FogZones::All().empty() ) return;
    if ( !m_Pipelines.ZoneFog.GeneratePSO || !m_Pipelines.ZoneFog.CompositePSO || !m_FogZoneCBMapped[m_FrameIndex] ) return;
    if ( !m_DepthBuffer || m_DepthSrvSlot == UINT_MAX ) return;

    const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
    FogZoneConstantBuffer cb = {};
    // Inside a _SUB zone the composite also dims the sky and the view out of it
    cb.FZ_SubCamera = FillSubZones( camPos, cb.FZ_SubCenterAmount, cb.FZ_SubInvRadiusInner );
    const bool subView = cb.FZ_SubCamera < 0.999f;

    uint32_t picked[kFogZoneMaxVolumes];
    uint32_t count = 0;
    if ( settings.DrawFog && settings.FogZoneDensity > 0.0f && EnsureLowCloudNoise() )
        count = FogZones::SelectNear( camPos, settings.FogZoneDistance, picked, kFogZoneMaxVolumes );
    if ( !count && !subView ) return;

    XMStoreFloat4x4( &cb.FZ_InvView, XMMatrixInverse( nullptr, Engine::GAPI->GetViewMatrixXM() ) );
    const XMFLOAT4X4& proj = Engine::GAPI->GetProjectionMatrix();
    cb.FZ_InvProj = XMFLOAT2( 1.0f / proj._11, 1.0f / proj._22 );
    cb.FZ_Time = Engine::GAPI->GetTimeSeconds();
    cb.FZ_Frame = settings.GetIsTAAEnabled() ? static_cast<float>( Engine::GAPI->GetFrameNumber() % 64 ) : 0.0f;
    cb.FZ_CameraPos = camPos;
    cb.FZ_Count = count;
    cb.FZ_NoiseIndex = m_LowCloudNoiseSrvSlot;
    cb.FZ_Speed = settings.FogZoneSpeed;
    // Inside a colour zone the height fog already carries Gothic's override; the volume keeps only its drifting clumps
    cb.FZ_InsideFade = 1.0f - 0.5f * std::clamp( Engine::GAPI->GetFogOverride(), 0.0f, 1.0f );
    cb.FZ_NightFog = sky->GradeNightColor( XMFLOAT3( 0.12f, 0.18f, 0.27f ) );

    const XMFLOAT3 sceneFog = sky->GetGradedFogColorMod( settings.FogColorMod );
    const float rainMix = std::min( 1.0f, Engine::GAPI->GetRainFXWeight() * 2.0f );
    const float fadeStart = settings.FogZoneDistance * 0.75f;
    for ( uint32_t i = 0; i < count; ++i ) {
        const FogZones::Zone& z = FogZones::All()[picked[i]];
        FogZoneVolume& v = cb.FZ_Zones[i];
        const XMVECTOR mn = XMLoadFloat3( &z.Min ), mx = XMLoadFloat3( &z.Max );
        XMFLOAT3 center, radius;
        XMStoreFloat3( &center, ( mn + mx ) * 0.5f );
        XMStoreFloat3( &radius, ( mx - mn ) * 0.5f );
        // Gothic's far plane deep in the zone is fogRangeCenter: nearly opaque there through the mist's thick part
        const float sigma = 4.0f / std::max( z.FogRange, 300.0f ) * settings.FogZoneDensity;
        v.CenterSigma = XMFLOAT4( center.x, center.y, center.z, sigma );
        v.RadiusInner = XMFLOAT4( radius.x, radius.y, radius.z, z.InnerRange );
        // Deep mist: a scale height of a third of the box above the ground, 6 to 30 m
        const float scaleHeight = std::clamp( ( z.Max.y - z.GroundY ) * 0.33f, 600.0f, 3000.0f );
        v.Ground = XMFLOAT4( z.GroundY, 1.0f / scaleHeight, 1.0f - std::clamp( settings.FogZoneAbsorption, 0.0f, 1.0f ), 0.0f );

        XMFLOAT3 color = ZoneFogColor( z, sceneFog );
        XMStoreFloat3( &color, XMVectorLerp( XMLoadFloat3( &color ), XMLoadFloat3( &settings.RainFogColor ), rainMix ) );
        const XMVECTOR nearest = XMVectorClamp( XMLoadFloat3( &camPos ), mn, mx );
        const float distance = XMVectorGetX( XMVector3Length( XMLoadFloat3( &camPos ) - nearest ) );
        const float t = std::clamp( ( distance - fadeStart ) / std::max( 1.0f, settings.FogZoneDistance - fadeStart ), 0.0f, 1.0f );
        v.ColorFade = XMFLOAT4( color.x, color.y, color.z, 1.0f - t * t * ( 3.0f - 2.0f * t ) );
    }
    memcpy( m_FogZoneCBMapped[m_FrameIndex], &cb, sizeof( cb ) );
    const auto& atmo = sky->GetAtmosphereCB();
    memcpy( m_FogZoneCBMapped[m_FrameIndex] + kFogZoneAtmosphereCbOffset, &atmo, sizeof( atmo ) );
    m_FogZoneCompositeActive = true;
    if ( !count ) return;   // no mist near: the composite only dims the view

    const uint32_t width = static_cast<uint32_t>( std::max( 1, ( m_Resolution.x + 1 ) / 2 ) );
    const uint32_t height = static_cast<uint32_t>( std::max( 1, ( m_Resolution.y + 1 ) / 2 ) );

    // Local graph: the textures stay placed in the arena (name-keyed) for the composite.
    D3D12RenderGraph graph( &m_AliasArena );
    RGResourceHandle layerHandle = RG_INVALID_HANDLE;
    RGResourceHandle depthHandle = RG_INVALID_HANDLE;
    graph.AddPass( RG_PASS_NAME( "Fog Zones" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        layerHandle = builder.CreateTexture( { width, height, static_cast<int>( DXGI_FORMAT_R16G16B16A16_FLOAT ), L"FogZoneLayer", 1u },
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        depthHandle = builder.CreateTexture( { width, height, static_cast<int>( DXGI_FORMAT_R32_FLOAT ), L"FogZoneDepth", 1u },
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        builder.Read( ImportSceneDepth( graph ), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
        builder.MarkExternalEffect();

        pass.m_executeCallback = [this, width, height, layerHandle, depthHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
            D3D12RenderTarget* layer = g.GetPhysicalTexture( layerHandle );
            D3D12RenderTarget* depth = g.GetPhysicalTexture( depthHandle );
            if ( !layer || !depth ) return;
            DX_ZONE( cmdList.Get(), "Fog zones" );

            // The depth buffer leaves its DSV binding to be read by the march
            cmdList.OMSetRenderTargets( 0, nullptr, FALSE, nullptr );

            const UINT consts[4] = { m_DepthSrvSlot, layer->GetUavSlot(), depth->GetUavSlot(), 0 };
            cmdList.SetComputeRootSignature( m_Pipelines.ZoneFog.GenerateRootSig.Get() );
            cmdList.SetPipelineState( m_Pipelines.ZoneFog.GeneratePSO.Get() );
            cmdList.SetComputeRoot32BitConstants( 0, 4, consts, 0 );
            cmdList.SetComputeRootConstantBufferView( 1, m_FogZoneCBGpu[m_FrameIndex] );
            cmdList.SetComputeRootConstantBufferView( 2, m_FogZoneCBGpu[m_FrameIndex] + kFogZoneAtmosphereCbOffset );
            cmdList.Dispatch( ( width + 7 ) / 8, ( height + 7 ) / 8, 1 );

            cmdList.TransitionBarriers( {
                { layer->GetResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
                { depth->GetResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
                } );
            layer->State = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            depth->State = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            };
        } );
    graph.Compile();
    graph.Execute( m_CmdList );

    D3D12RenderTarget* layer = graph.GetPhysicalTexture( layerHandle );
    D3D12RenderTarget* depth = graph.GetPhysicalTexture( depthHandle );
    if ( layer && depth ) {
        m_FogZoneLayerSrvSlot = layer->GetSrvSlot();
        m_FogZoneDepthSrvSlot = depth->GetSrvSlot();
    }
    BindSceneColorTarget();   // the march dropped the scene target and its DSV
}


void D3D12GraphicsEngine::AddFogZoneCompositePass( D3D12RenderGraph& graph ) {
    if ( !m_FogZoneCompositeActive ) return;
    if ( !m_Pipelines.ZoneFog.CompositePSO || !m_SceneColor || !m_DepthBuffer || m_DepthSrvSlot == UINT_MAX ) return;

    // Idx3 = 1 when the mist layer was marched this frame
    const bool layer = m_FogZoneLayerSrvSlot != UINT_MAX && m_FogZoneDepthSrvSlot != UINT_MAX;
    const std::array<UINT, 4> consts = { layer ? m_FogZoneLayerSrvSlot : 0u, layer ? m_FogZoneDepthSrvSlot : 0u, m_DepthSrvSlot, layer ? 1u : 0u };
    graph.AddPass( RG_PASS_NAME( "Fog Zone Composite" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        builder.Write( ImportSceneColor( graph ), D3D12_RESOURCE_STATE_RENDER_TARGET );
        builder.Read( ImportSceneDepth( graph ), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        pass.m_executeCallback = [this, consts]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
            DX_ZONE( cmdList.Get(), "Fog zone composite" );

            const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
            const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
            cmdList.RSSetViewports( 1, &vp );
            cmdList.RSSetScissorRects( 1, &sc );
            cmdList.OMSetRenderTargets( 1, &m_SceneColorRtv, FALSE, nullptr );   // depth is read as an SRV
            cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            cmdList.IASetVertexBuffers( 0, 0, nullptr );

            cmdList.SetPipelineState( m_Pipelines.ZoneFog.CompositePSO.Get() );
            cmdList.SetGraphicsRootSignature( m_Pipelines.ZoneFog.CompositeRootSig.Get() );
            cmdList.SetGraphicsRoot32BitConstants( 0, 4, consts.data(), 0 );
            cmdList.SetGraphicsRootConstantBufferView( 1, m_FogZoneCBGpu[m_FrameIndex] );
            cmdList.SetGraphicsRootConstantBufferView( 2, m_FogZoneCBGpu[m_FrameIndex] + kFogZoneAtmosphereCbOffset );
            cmdList.DrawInstanced( 3, 1, 0, 0 );
            };
        } );
}
