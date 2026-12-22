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

void D3D12GraphicsEngine::UploadFogSubConstants() {
    if ( !m_ShadowCBMapped[m_FrameIndex] ) return;
    FogSubCBData sub;
    FogZones::FillSubSlots( Engine::GAPI->GetCameraPosition(), sub.CenterAmount, sub.InvRadiusInner );
    memcpy( m_ShadowCBMapped[m_FrameIndex] + kFogSubCbOffset, &sub, sizeof( sub ) );
}

void D3D12GraphicsEngine::GenerateFogZones() {
    m_FogZoneLayerSrvSlot = UINT_MAX;
    m_FogZoneDepthSrvSlot = UINT_MAX;
    m_FogZoneCompositeActive = false;
    m_FogZoneSubView = false;

    if ( !m_FrameOpen || !m_CmdList ) return;
    if ( !m_Pipelines.ZoneFog.GeneratePSO || !m_Pipelines.ZoneFog.CompositePSO || !m_FogZoneCBMapped[m_FrameIndex] ) return;
    if ( !m_DepthBuffer || m_DepthSrvSlot == UINT_MAX ) return;

    FogZoneConstantBuffer cb;
    uint32_t count = FogZones::FillConstants( cb );
    if ( count && !EnsureLowCloudNoise() ) count = cb.FZ_Count = 0;
    if ( !count && cb.FZ_SubCamera >= 0.999f ) return;
    cb.FZ_NoiseIndex = count ? m_LowCloudNoiseSrvSlot : 0u;
    memcpy( m_FogZoneCBMapped[m_FrameIndex], &cb, sizeof( cb ) );
    const auto& atmo = Engine::GAPI->GetSky()->GetAtmosphereCB();
    memcpy( m_FogZoneCBMapped[m_FrameIndex] + kFogZoneAtmosphereCbOffset, &atmo, sizeof( atmo ) );
    m_FogZoneCompositeActive = true;
    m_FogZoneSubView = cb.FZ_SubCamera < 0.999f;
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
    // With MSAA the twin takes the mist of every sample of an edge pixel (D3D12Msaa.cpp)
    const auto& zonePipes = m_MsaaSceneReady && m_MsaaPipelines->ZoneFog.CompositePSO ? m_MsaaPipelines->ZoneFog : m_Pipelines.ZoneFog;
    const UINT msaaDepth = &zonePipes != &m_Pipelines.ZoneFog ? m_MsaaDepthSrvSlot << 1 : 0u;
    const std::array<UINT, 4> consts = { layer ? m_FogZoneLayerSrvSlot : 0u, layer ? m_FogZoneDepthSrvSlot : 0u, m_DepthSrvSlot, ( layer ? 1u : 0u ) | msaaDepth };
    graph.AddPass( RG_PASS_NAME( "Fog Zone Composite" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        builder.Write( ImportSceneColor( graph ), D3D12_RESOURCE_STATE_RENDER_TARGET );
        builder.Read( ImportSceneDepth( graph ), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        pass.m_executeCallback = [this, consts, &zonePipes]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
            DX_ZONE( cmdList.Get(), "Fog zone composite" );

            const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
            const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
            cmdList.RSSetViewports( 1, &vp );
            cmdList.RSSetScissorRects( 1, &sc );
            cmdList.OMSetRenderTargets( 1, &m_SceneColorRtv, FALSE, nullptr );   // depth is read as an SRV
            cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            cmdList.IASetVertexBuffers( 0, 0, nullptr );

            cmdList.SetPipelineState( zonePipes.CompositePSO.Get() );
            cmdList.SetGraphicsRootSignature( zonePipes.CompositeRootSig.Get() );
            cmdList.SetGraphicsRoot32BitConstants( 0, 4, consts.data(), 0 );
            cmdList.SetGraphicsRootConstantBufferView( 1, m_FogZoneCBGpu[m_FrameIndex] );
            cmdList.SetGraphicsRootConstantBufferView( 2, m_FogZoneCBGpu[m_FrameIndex] + kFogZoneAtmosphereCbOffset );
            cmdList.DrawInstanced( 3, 1, 0, 0 );
            };
        } );
}
