#include "../pch.h"
#include "D3D12VisResolve.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12EngineCommon.h"
#include "D3D12GpuTimers.h"
#include "D3D12GpuWorld.h"
#include "D3D12RootLayout.h"
#include "D3D12ShaderBackend.h"
#include "D3D12VisGBuffer.h"
#include "../GothicAPI.h"

using Microsoft::WRL::ComPtr;

namespace {
    // VisClassifyCB / VisResolveCB: { VisIndex, Width, Height, Flags, WorldOpaqueCount, GpuOpaqueCapacity }
    constexpr UINT kConstCount = 6;
    constexpr uint32_t kRsEarly = 1u, kRsLate = 2u, kRsCpu = 4u;   // include/VisResolveCommon.hlsl VIS_RS_*
    constexpr UINT kTileSize = 8;
    constexpr UINT kTileListOffset = 16;   // after the DrawInstanced arguments

    // Classification root parameters.
    enum : UINT { kClsConsts, kClsTiles };
    // Resolve root parameters: World.hlsl's frame state (as BindWorldFrameRootState binds it), then the resolve's own.
    enum : UINT {
        kRsViewProj, kRsFog, kRsLights, kRsLightCb, kRsLightGrid, kRsShadowCb, kRsShadowMap, kRsPointShadows,
        kRsAo, kRsWorldPull, kRsTess, kRsConsts, kRsSrc0, kRsTiles = kRsSrc0 + 6,
    };
    // Which D3D12VisSources::Srv feeds t6..t11 (VisResolve.hlsl): the CPU list, the early and late GPU lists, their IBs.
    constexpr UINT kSrcOf[6] = { 0, 1, 2, 5, 6, 7 };
}

bool D3D12VisResolve::EnsurePipeline() {
    Rhi::RootSignature* worldRs = E.m_Pipelines.World.RootSig.Get();
    if ( m_Pso && m_BuiltFor == worldRs ) return true;
    // The world root signature is rebuilt with the material sampler settings; ours carries the same static samplers.
    if ( m_BuiltFor != worldRs ) { m_PipelineFailed = false; m_Pso.Reset(); }
    if ( m_PipelineFailed || !worldRs ) return false;
    m_PipelineFailed = true;   // until everything below succeeded
    m_BuiltFor = worldRs;
    Rhi::Device* device = E.GetRhi();

    D3D12RootLayout cls;
    cls.Reset( "VisClassify" );
    cls.AddConstants( 0, kConstCount, D3D12_SHADER_VISIBILITY_ALL );
    cls.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );
    if ( !cls.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: classification root signature failed; the world stays forward." );
        return false;
    }
    ComPtr<ID3DBlob> reset, classify, vs, ps;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisClassify.hlsl", "CSReset", "cs_6_6", reset.GetAddressOf() )
        || !E.m_ShaderBackend.CompileFromFile( "VisClassify.hlsl", "CSClassify", "cs_6_6", classify.GetAddressOf() )
        || !E.m_ShaderBackend.CompileFromFile( "VisResolve.hlsl", "VSResolveTile", "vs_6_6", vs.GetAddressOf() )
        || !E.m_ShaderBackend.CompileFromFile( "VisResolve.hlsl", "PSResolveWorld", "ps_6_6", ps.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VisClassify.hlsl or VisResolve.hlsl failed to compile; the world stays forward." );
        return false;
    }
    cls.ValidateShaders( {
        { reset.Get(), "VisClassify.hlsl:CSReset", D3D12_SHADER_VISIBILITY_ALL },
        { classify.Get(), "VisClassify.hlsl:CSClassify", D3D12_SHADER_VISIBILITY_ALL },
    } );
    Rhi::ComputePipelineStateDesc cdesc = {};
    cdesc.pRootSignature = cls.Get();
    cdesc.CS = { reset->GetBufferPointer(), reset->GetBufferSize() };
    bool ok = SUCCEEDED( device->CreateComputePipelineState( &cdesc, m_ResetPso.ReleaseAndGetAddressOf() ) );
    cdesc.CS = { classify->GetBufferPointer(), classify->GetBufferSize() };
    ok = ok && SUCCEEDED( device->CreateComputePipelineState( &cdesc, m_ClassifyPso.ReleaseAndGetAddressOf() ) );
    if ( !ok ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: classification pipeline failed; the world stays forward." );
        return false;
    }
    m_ClassifyRootSig = cls.RootSig();

    // The registers World.hlsl's lit shading reads, in the slots D3D12PipelineState::CreateWorld gives them.
    D3D12RootLayout rs;
    rs.Reset( "VisResolve" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_PIXEL );                // b0 ViewProj
    rs.AddConstants( 1, 8, D3D12_SHADER_VISIBILITY_PIXEL );                 // b1 fog
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_PIXEL );                          // t1 lights
    rs.AddCBV( 2, D3D12_SHADER_VISIBILITY_PIXEL );                          // b2 LightCB
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_PIXEL );                          // t2 light grid
    rs.AddCBV( 3, D3D12_SHADER_VISIBILITY_PIXEL );                          // b3 shadow CB
    rs.AddTable( D3D12RootLayout::SRVRange( 4, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );   // t4 CSM
    rs.AddTable( D3D12RootLayout::SRVRange( 5, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );   // t5 point shadows
    rs.AddConstants( 7, 1, D3D12_SHADER_VISIBILITY_PIXEL );                 // b7 AOCB
    rs.AddConstants( 9, 2, D3D12_SHADER_VISIBILITY_PIXEL );                 // b9 WorldPullCB
    rs.AddCBV( 11, D3D12_SHADER_VISIBILITY_PIXEL );                         // b11 WorldTessCB (height shading)
    rs.AddConstants( 6, kConstCount, D3D12_SHADER_VISIBILITY_ALL );         // b6 VisResolveCB
    for ( UINT t = 0; t < 6; ++t ) rs.AddSRV( 6 + t, D3D12_SHADER_VISIBILITY_PIXEL );   // t6..t11 world lists and IBs
    rs.AddSRV( 12, D3D12_SHADER_VISIBILITY_VERTEX );                        // t12 tile list
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );
    rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 2, D3D12_SHADER_VISIBILITY_PIXEL ) );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 3, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: root signature failed; the world stays forward." );
        return false;
    }
    rs.ValidateShaders( {
        { vs.Get(), "VisResolve.hlsl:VSResolveTile", D3D12_SHADER_VISIBILITY_VERTEX },
        { ps.Get(), "VisResolve.hlsl:PSResolveWorld", D3D12_SHADER_VISIBILITY_PIXEL },
    } );

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = rs.Get();
    pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pso.InputLayout = { nullptr, 0 };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, m_Pso.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: pipeline creation failed; the world stays forward." );
        return false;
    }
    m_RootSig = rs.RootSig();

    if ( !m_DrawSig ) {
        D3D12_INDIRECT_ARGUMENT_DESC arg = {};
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        D3D12_COMMAND_SIGNATURE_DESC sig = {};
        sig.ByteStride = sizeof( D3D12_DRAW_ARGUMENTS );
        sig.NumArgumentDescs = 1;
        sig.pArgumentDescs = &arg;
        if ( FAILED( device->CreateCommandSignature( &sig, nullptr, m_DrawSig.ReleaseAndGetAddressOf() ) ) ) {
            m_Pso.Reset();
            Logging::Wrn( "D3D12 visibility-buffer resolve: command signature failed; the world stays forward." );
            return false;
        }
    }
    m_PipelineFailed = false;
    return true;
}

bool D3D12VisResolve::EnsureTiles() {
    const UINT count = ( ( E.m_Resolution.x + kTileSize - 1 ) / kTileSize ) * ( ( E.m_Resolution.y + kTileSize - 1 ) / kTileSize );
    if ( m_Tiles && m_TilesFor >= count ) return true;
    // Resized up: the frame holding the old buffer may still be in flight.
    if ( m_Tiles ) E.QueueResourceForRelease( m_Tiles );
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kTileListOffset + static_cast<UINT64>( count ) * 4u;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( E.GetRhi()->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            m_Tiles.ReleaseAndGetAddressOf() ) ) ) {
        m_TilesFor = 0;
        return false;
    }
    m_Tiles->SetName( L"VisResolveTiles" );
    m_TilesFor = count;
    m_TilesInUav = true;
    return true;
}

bool D3D12VisResolve::ResolveWorld( const DirectX::XMFLOAT4X4& viewProj ) {
    if ( !Engine::GAPI->GetRendererState().RendererSettings.VisBufferResolve ) return false;
    if ( !E.m_FrameOpen || !E.VisBufferActive() || !E.m_VisBufferReadable || E.m_VisBufferSrvSlot == UINT_MAX ) return false;
    // Tessellated patches name the patch, not the triangle; the merged depth-only world draws carry no material.
    if ( E.m_WorldTessActive || !E.m_WorldPrepassDrawn || !E.m_VertexPullWorld || E.m_WorldVbSlot == UINT_MAX ) return false;

    uint32_t flags = 0, opaqueCount = 0, gpuCapacity = 0;
    if ( E.m_GpuWorldActive ) {
        if ( !E.m_GpuWorld ) return false;
        if ( E.m_GpuWorld->Drawable( D3D12GpuWorld::kViewMain ) ) flags |= kRsEarly;
        if ( E.m_GpuWorldTwoPhase && E.m_GpuWorld->Drawable( D3D12GpuWorld::kViewMainLate ) ) flags |= kRsLate;
        gpuCapacity = E.m_GpuWorld->OpaqueCapacity( D3D12GpuWorld::kViewMain );
    } else {
        flags = kRsCpu;
        opaqueCount = E.m_WorldOpaqueDrawCount;
    }
    if ( !( flags & kRsCpu ) && !( flags & kRsEarly ) ) return false;
    D3D12VisSources src;
    if ( !src.Gather( E, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) || !EnsurePipeline() || !EnsureTiles() ) return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer world resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer world resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "resolve" );

    const UINT width = static_cast<UINT>( E.m_Resolution.x ), height = static_cast<UINT>( E.m_Resolution.y );
    const uint32_t consts[kConstCount] = { E.m_VisBufferSrvSlot, width, height, flags, opaqueCount, gpuCapacity };

    // Tiles: reset the arguments, then append every tile with something to resolve.
    if ( !m_TilesInUav )
        cmd->TransitionBarrier( m_Tiles.Get(),
            D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    m_TilesInUav = true;
    cmd->SetPipelineState( m_ResetPso.Get() );
    cmd->SetComputeRootSignature( m_ClassifyRootSig.Get() );
    cmd->SetComputeRoot32BitConstants( kClsConsts, kConstCount, consts, 0 );
    cmd->SetComputeRootUnorderedAccessView( kClsTiles, m_Tiles->GetGPUVirtualAddress() );
    cmd->Dispatch( 1, 1, 1 );
    cmd->UAVBarrier( m_Tiles.Get(), D3D12_BARRIER_SYNC_COMPUTE_SHADING );
    cmd->SetPipelineState( m_ClassifyPso.Get() );
    cmd->Dispatch( ( width + kTileSize - 1 ) / kTileSize, ( height + kTileSize - 1 ) / kTileSize, 1 );
    src.Pre.push_back( { m_Tiles.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } );
    m_TilesInUav = false;
    cmd->TransitionBarriers( src.Pre.data(), static_cast<UINT>( src.Pre.size() ) );

    // The quads write the scene color only; the pixels they discard keep the sky.
    cmd->OMSetRenderTargets( 1, &E.m_SceneColorRtv, FALSE, nullptr );
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( width ), static_cast<float>( height ), 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, static_cast<LONG>( width ), static_cast<LONG>( height ) };
    cmd->RSSetViewports( 1, &vp );
    cmd->RSSetScissorRects( 1, &sc );
    cmd->SetPipelineState( m_Pso.Get() );
    cmd->SetGraphicsRootSignature( m_RootSig.Get() );
    const FogConstants fog = MakeSceneFogConstants();
    cmd->SetGraphicsRoot32BitConstants( kRsViewProj, 16, &viewProj, 0 );
    cmd->SetGraphicsRoot32BitConstants( kRsFog, 8, &fog, 0 );
    E.BindFrameLights( kRsLights, kRsLightCb, kRsLightGrid );
    cmd->SetGraphicsRootConstantBufferView( kRsShadowCb, E.m_ShadowCBGpu[E.m_FrameIndex] );
    cmd->SetGraphicsRootDescriptorTable( kRsShadowMap, E.GetSrvGpuHandle( E.m_ShadowMap.GetSrvSlot() ) );
    cmd->SetGraphicsRootDescriptorTable( kRsPointShadows, E.GetSrvGpuHandle( E.m_PointShadows.GetStaticSrvSlot() ) );
    cmd->SetGraphicsRoot32BitConstants( kRsAo, 1, &E.m_ActiveAOMaskSrvSlot, 0 );
    const UINT pull[2] = { E.m_WorldVbSlot, 0u };
    cmd->SetGraphicsRoot32BitConstants( kRsWorldPull, 2, pull, 0 );
    cmd->SetGraphicsRootConstantBufferView( kRsTess, E.m_ShadowCBGpu[E.m_FrameIndex] + D3D12GraphicsEngine::kWorldTessCbOffset );
    cmd->SetGraphicsRoot32BitConstants( kRsConsts, kConstCount, consts, 0 );
    for ( UINT t = 0; t < 6; ++t ) cmd->SetGraphicsRootShaderResourceView( kRsSrc0 + t, src.Srv[kSrcOf[t]] );
    cmd->SetGraphicsRootShaderResourceView( kRsTiles, m_Tiles->GetGPUVirtualAddress() );
    cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    cmd->ExecuteIndirect( m_DrawSig.Get(), 1, m_Tiles.Get(), 0, nullptr, 0 );

    if ( !src.Post.empty() ) cmd->TransitionBarriers( src.Post.data(), static_cast<UINT>( src.Post.size() ) );
    E.BindSceneColorTarget();
    return true;
}
