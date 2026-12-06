#include "../pch.h"
#include "D3D12VisResolve.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12EngineCommon.h"
#include "D3D12GeometryStreams.h"
#include "D3D12GpuScene.h"
#include "D3D12GpuTimers.h"
#include "D3D12GpuWorld.h"
#include "D3D12RootLayout.h"
#include "../Shaders/D3D12/include/RootLayout_Passes.hlsli"   // VisClassify
#include "D3D12ShaderBackend.h"
#include "D3D12VisGBuffer.h"
#include "../GothicAPI.h"

using Microsoft::WRL::ComPtr;

namespace {
    // VisClassifyCB, and VisResolveCB of the world pass: { VisIndex, Width, Height, Flags, WorldOpaqueCount, GpuOpaqueCapacity }
    constexpr UINT kConstCount = 6;
    // VisResolveVobCB: { VisIndex, Width, Height, Flags, VobVbSlot, VobIbSlot, InstanceStride, AttachVbSlot, AttachIbSlot }
    constexpr UINT kVobConstCount = 9;
    // VisResolveSkelCB: { VisIndex, Width, Height, Flags, PosUvSlot, NrmPrevSlot, SkelIbSlot }
    constexpr UINT kSkelConstCount = 7;
    // include/VisResolveCommon.hlsl VIS_RS_*
    constexpr uint32_t kRsEarly = 1u, kRsLate = 2u, kRsCpu = 4u, kRsVobs = 8u, kRsScene = 16u, kRsAttach = 32u, kRsSkel = 64u,
        kRsPassVob = 1u << 8, kRsPassSkel = 1u << 9;
    constexpr UINT kTileSize = 8;
    constexpr UINT kTileListOffset = 16;   // after the DrawInstanced arguments
    constexpr UINT kWindCount = sizeof( VS_ExConstantBuffer_Wind ) / 4;   // Vob.hlsl WindCB
    static_assert( kWindCount == 12, "Vob.hlsl WindCB is VS_ExConstantBuffer_Wind" );

    // Classification root parameters.
    enum : UINT { kClsConsts, kClsTiles };
    // World pass root parameters: World.hlsl's frame state (as BindWorldFrameRootState binds it), then the pass's own.
    enum : UINT {
        kRsViewProj, kRsFog, kRsLights, kRsLightCb, kRsLightGrid, kRsShadowCb, kRsShadowMap, kRsPointShadows,
        kRsAo, kRsWorldPull, kRsTess, kRsConsts, kRsSrc0, kRsTiles = kRsSrc0 + 6,
    };
    // Which D3D12VisSources::Srv feeds t6..t11 (VisResolve.hlsl): the CPU list, the early and late GPU lists, their IBs.
    constexpr UINT kSrcOf[6] = { 0, 1, 2, 5, 6, 7 };
    // VOB pass root parameters: Vob.hlsl's frame state (as DrawVobsInstanced binds it), then the pass's own.
    enum : UINT {
        kVbViewProj, kVbFog, kVbLights, kVbLightCb, kVbLightGrid, kVbShadowCb, kVbShadowMap, kVbPointShadows,
        kVbWind, kVbAo, kVbConsts, kVbSrc0, kVbTiles = kVbSrc0 + 3,
    };
    // Which D3D12VisSources::Srv feeds t6..t8 (VisResolveVob.hlsl): the CPU VOB list, the GPU scene list, their
    // instances; for the attachment pass, the attachment list and its instances in place of the VOB ones. That
    // signature is at the 64-DWORD limit.
    constexpr UINT kVobSrcOf[3] = { 3, 4, 10 };
    constexpr UINT kAttachSrcOf[3] = { 9, 4, 11 };
    // Skeletal pass root parameters: Skeletal.hlsl's frame state (as DrawSkeletalColor binds it), then the pass's own.
    enum : UINT {
        kSkViewProj, kSkSkelData, kSkFog, kSkLights, kSkLightCb, kSkLightGrid, kSkShadowCb, kSkShadowMap,
        kSkPointShadows, kSkAo, kSkConsts, kSkArgs, kSkTiles,
    };

    // The frame state both lit shaders read, in the same order in both root signatures.
    void AddLitFrameParams( D3D12RootLayout& rs ) {
        rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_PIXEL );                // b0 ViewProj
        rs.AddConstants( 1, 8, D3D12_SHADER_VISIBILITY_PIXEL );                 // b1 fog
        rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_PIXEL );                          // t1 lights
        rs.AddCBV( 2, D3D12_SHADER_VISIBILITY_PIXEL );                          // b2 LightCB
        rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_PIXEL );                          // t2 light grid
        rs.AddCBV( 3, D3D12_SHADER_VISIBILITY_PIXEL );                          // b3 shadow CB
        rs.AddTable( D3D12RootLayout::SRVRange( 4, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );   // t4 CSM
        rs.AddTable( D3D12RootLayout::SRVRange( 5, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );   // t5 point shadows
    }

    void AddLitSamplers( D3D12RootLayout& rs ) {
        rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );
        rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );
        rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 2, D3D12_SHADER_VISIBILITY_PIXEL ) );
        rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 3, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    }

    bool CreateTilePso( Rhi::Device* device, Rhi::RootSignature* rootSig, ID3DBlob* vs, ID3DBlob* ps, ComPtr<Rhi::PipelineState>& out ) {
        Rhi::GraphicsPipelineStateDesc pso = {};
        pso.pRootSignature = rootSig;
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
        return SUCCEEDED( device->CreateGraphicsPipelineState( &pso, out.ReleaseAndGetAddressOf() ) );
    }
}

bool D3D12VisResolve::Enabled() const {
    return Engine::GAPI->GetRendererState().RendererSettings.VisBufferResolve && E.m_FrameOpen && E.VisBufferActive()
        && E.m_VisBufferReadable && E.m_VisBufferSrvSlot != UINT_MAX;
}

bool D3D12VisResolve::EnsureShared() {
    if ( m_ClassifyPso && m_DrawSig ) return true;
    if ( m_SharedFailed ) return false;
    m_SharedFailed = true;   // until everything below succeeded
    Rhi::Device* device = E.GetRhi();

    D3D12RootLayout cls;
    cls.Reset( "VisClassify" );
    static_assert( GdLayout_VisClassify::CB.Dwords == kConstCount, "VisClassifyCB is the resolve's constants" );
    cls.AddPerDrawConstants( GdLayout_VisClassify::CB, D3D12_SHADER_VISIBILITY_ALL );
    cls.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );
    if ( !cls.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: classification root signature failed; everything stays forward." );
        return false;
    }
    ComPtr<ID3DBlob> reset, classify;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisClassify.hlsl", "CSReset", "cs_6_6", reset.GetAddressOf() )
        || !E.m_ShaderBackend.CompileFromFile( "VisClassify.hlsl", "CSClassify", "cs_6_6", classify.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VisClassify.hlsl failed to compile; everything stays forward." );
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
    D3D12_INDIRECT_ARGUMENT_DESC arg = {};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC sig = {};
    sig.ByteStride = sizeof( D3D12_DRAW_ARGUMENTS );
    sig.NumArgumentDescs = 1;
    sig.pArgumentDescs = &arg;
    ok = ok && SUCCEEDED( device->CreateCommandSignature( &sig, nullptr, m_DrawSig.ReleaseAndGetAddressOf() ) );
    if ( !ok ) {
        m_ClassifyPso.Reset();
        Logging::Wrn( "D3D12 visibility-buffer resolve: classification pipeline failed; everything stays forward." );
        return false;
    }
    m_ClassifyRootSig = cls.RootSig();
    m_SharedFailed = false;
    return true;
}

bool D3D12VisResolve::EnsureWorldPipeline() {
    Rhi::RootSignature* worldRs = E.m_Pipelines.World.RootSig.Get();
    if ( m_World.Pso && m_World.BuiltFor == worldRs ) return true;
    // The world root signature is rebuilt with the material sampler settings; ours carries the same static samplers.
    if ( m_World.BuiltFor != worldRs ) { m_World.Failed = false; m_World.Pso.Reset(); }
    if ( m_World.Failed || !worldRs ) return false;
    m_World.Failed = true;   // until everything below succeeded
    m_World.BuiltFor = worldRs;
    Rhi::Device* device = E.GetRhi();

    ComPtr<ID3DBlob> vs, ps;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisResolve.hlsl", "VSResolveTile", "vs_6_6", vs.GetAddressOf() )
        || !E.m_ShaderBackend.CompileFromFile( "VisResolve.hlsl", "PSResolveWorld", "ps_6_6", ps.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VisResolve.hlsl failed to compile; the world stays forward." );
        return false;
    }
    // The registers World.hlsl's lit shading reads, in the slots D3D12PipelineState::CreateWorld gives them.
    D3D12RootLayout rs;
    rs.Reset( "VisResolve" );
    AddLitFrameParams( rs );
    rs.AddConstants( 7, 1, D3D12_SHADER_VISIBILITY_PIXEL );                 // b7 AOCB
    rs.AddConstants( 9, 2, D3D12_SHADER_VISIBILITY_PIXEL );                 // b9 WorldPullCB
    rs.AddCBV( 11, D3D12_SHADER_VISIBILITY_PIXEL );                         // b11 WorldTessCB (height shading)
    rs.AddConstants( 6, kConstCount, D3D12_SHADER_VISIBILITY_ALL );         // b6 VisResolveCB
    for ( UINT t = 0; t < 6; ++t ) rs.AddSRV( 6 + t, D3D12_SHADER_VISIBILITY_PIXEL );   // t6..t11 world lists and IBs
    rs.AddSRV( 12, D3D12_SHADER_VISIBILITY_VERTEX );                        // t12 tile list
    AddLitSamplers( rs );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: world root signature failed; the world stays forward." );
        return false;
    }
    rs.ValidateShaders( {
        { vs.Get(), "VisResolve.hlsl:VSResolveTile", D3D12_SHADER_VISIBILITY_VERTEX },
        { ps.Get(), "VisResolve.hlsl:PSResolveWorld", D3D12_SHADER_VISIBILITY_PIXEL },
    } );
    if ( !CreateTilePso( device, rs.Get(), vs.Get(), ps.Get(), m_World.Pso ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: world pipeline creation failed; the world stays forward." );
        return false;
    }
    m_World.RootSig = rs.RootSig();
    m_World.Failed = false;
    return true;
}

bool D3D12VisResolve::EnsureVobPipeline() {
    Rhi::RootSignature* worldRs = E.m_Pipelines.World.RootSig.Get();
    if ( m_Vob.Pso && m_Vob.BuiltFor == worldRs ) return true;
    if ( m_Vob.BuiltFor != worldRs ) { m_Vob.Failed = false; m_Vob.Pso.Reset(); }
    if ( m_Vob.Failed || !worldRs ) return false;
    m_Vob.Failed = true;   // until everything below succeeded
    m_Vob.BuiltFor = worldRs;
    Rhi::Device* device = E.GetRhi();

    ComPtr<ID3DBlob> vs, ps;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisResolveVob.hlsl", "VSResolveTile", "vs_6_6", vs.GetAddressOf() )
        || !E.m_ShaderBackend.CompileFromFile( "VisResolveVob.hlsl", "PSResolveVob", "ps_6_6", ps.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VisResolveVob.hlsl failed to compile; VOBs stay forward." );
        return false;
    }
    // The registers Vob.hlsl's ShadeVob reads, in the slots DrawVobsInstanced binds them to.
    D3D12RootLayout rs;
    rs.Reset( "VisResolveVob" );
    AddLitFrameParams( rs );
    rs.AddConstants( 4, kWindCount, D3D12_SHADER_VISIBILITY_PIXEL );        // b4 WindCB
    rs.AddConstants( 7, 1, D3D12_SHADER_VISIBILITY_PIXEL );                 // b7 AOCB
    rs.AddConstants( 6, kVobConstCount, D3D12_SHADER_VISIBILITY_ALL );      // b6 VisResolveVobCB
    for ( UINT t = 0; t < 3; ++t ) rs.AddSRV( 6 + t, D3D12_SHADER_VISIBILITY_PIXEL );   // t6..t8 VOB lists, instances
    rs.AddSRV( 12, D3D12_SHADER_VISIBILITY_VERTEX );                        // t12 tile list
    AddLitSamplers( rs );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VOB root signature failed; VOBs stay forward." );
        return false;
    }
    rs.ValidateShaders( {
        { vs.Get(), "VisResolveVob.hlsl:VSResolveTile", D3D12_SHADER_VISIBILITY_VERTEX },
        { ps.Get(), "VisResolveVob.hlsl:PSResolveVob", D3D12_SHADER_VISIBILITY_PIXEL },
    } );
    if ( !CreateTilePso( device, rs.Get(), vs.Get(), ps.Get(), m_Vob.Pso ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VOB pipeline creation failed; VOBs stay forward." );
        return false;
    }
    m_Vob.RootSig = rs.RootSig();
    m_Vob.Failed = false;
    return true;
}

bool D3D12VisResolve::EnsureSkelPipeline() {
    Rhi::RootSignature* worldRs = E.m_Pipelines.World.RootSig.Get();
    if ( m_Skel.Pso && m_Skel.BuiltFor == worldRs ) return true;
    if ( m_Skel.BuiltFor != worldRs ) { m_Skel.Failed = false; m_Skel.Pso.Reset(); }
    if ( m_Skel.Failed || !worldRs ) return false;
    m_Skel.Failed = true;   // until everything below succeeded
    m_Skel.BuiltFor = worldRs;
    Rhi::Device* device = E.GetRhi();

    ComPtr<ID3DBlob> vs, ps;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisResolveSkel.hlsl", "VSResolveTile", "vs_6_6", vs.GetAddressOf() )
        || !E.m_ShaderBackend.CompileFromFile( "VisResolveSkel.hlsl", "PSResolveSkel", "ps_6_6", ps.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VisResolveSkel.hlsl failed to compile; skinned meshes stay forward." );
        return false;
    }
    // The registers ShadeSkeletal reads, in Skeletal.hlsl's own numbering (fog b3, lights b4, shadows b5, AO b8).
    D3D12RootLayout rs;
    rs.Reset( "VisResolveSkel" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_PIXEL );                // b0 ViewProj
    rs.AddSRV( 3, D3D12_SHADER_VISIBILITY_PIXEL );                          // t3 skeletal ring (instance records)
    rs.AddConstants( 3, 8, D3D12_SHADER_VISIBILITY_PIXEL );                 // b3 fog
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_PIXEL );                          // t1 lights
    rs.AddCBV( 4, D3D12_SHADER_VISIBILITY_PIXEL );                          // b4 LightCB
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_PIXEL );                          // t2 light grid
    rs.AddCBV( 5, D3D12_SHADER_VISIBILITY_PIXEL );                          // b5 shadow CB
    rs.AddTable( D3D12RootLayout::SRVRange( 4, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );   // t4 CSM
    rs.AddTable( D3D12RootLayout::SRVRange( 5, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );   // t5 point shadows
    rs.AddConstants( 8, 1, D3D12_SHADER_VISIBILITY_PIXEL );                 // b8 AOCB
    rs.AddConstants( 6, kSkelConstCount, D3D12_SHADER_VISIBILITY_ALL );     // b6 VisResolveSkelCB
    rs.AddSRV( 6, D3D12_SHADER_VISIBILITY_PIXEL );                          // t6 skeletal list
    rs.AddSRV( 12, D3D12_SHADER_VISIBILITY_VERTEX );                        // t12 tile list
    AddLitSamplers( rs );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: skeletal root signature failed; skinned meshes stay forward." );
        return false;
    }
    rs.ValidateShaders( {
        { vs.Get(), "VisResolveSkel.hlsl:VSResolveTile", D3D12_SHADER_VISIBILITY_VERTEX },
        { ps.Get(), "VisResolveSkel.hlsl:PSResolveSkel", D3D12_SHADER_VISIBILITY_PIXEL },
    } );
    if ( !CreateTilePso( device, rs.Get(), vs.Get(), ps.Get(), m_Skel.Pso ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: skeletal pipeline creation failed; skinned meshes stay forward." );
        return false;
    }
    m_Skel.RootSig = rs.RootSig();
    m_Skel.Failed = false;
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

void D3D12VisResolve::Classify( const uint32_t* consts, D3D12VisSources& src ) {
    D3D12CmdList& cmd = E.m_CmdList;
    // The previous pass's draw read the list as arguments; the barrier orders the rewrite behind it.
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
    cmd->Dispatch( ( consts[1] + kTileSize - 1 ) / kTileSize, ( consts[2] + kTileSize - 1 ) / kTileSize, 1 );
    src.Pre.push_back( { m_Tiles.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } );
    m_TilesInUav = false;
    cmd->TransitionBarriers( src.Pre.data(), static_cast<UINT>( src.Pre.size() ) );
}

void D3D12VisResolve::BeginTiles( Pass& pass ) {
    D3D12CmdList& cmd = E.m_CmdList;
    // The quads write the scene color only; the pixels they discard keep what is there.
    cmd->OMSetRenderTargets( 1, &E.m_SceneColorRtv, FALSE, nullptr );
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( E.m_Resolution.x ), static_cast<float>( E.m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, static_cast<LONG>( E.m_Resolution.x ), static_cast<LONG>( E.m_Resolution.y ) };
    cmd->RSSetViewports( 1, &vp );
    cmd->RSSetScissorRects( 1, &sc );
    cmd->SetPipelineState( pass.Pso.Get() );
    cmd->SetGraphicsRootSignature( pass.RootSig.Get() );
    cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
}

void D3D12VisResolve::DrawTiles( D3D12VisSources& src ) {
    D3D12CmdList& cmd = E.m_CmdList;
    cmd->ExecuteIndirect( m_DrawSig.Get(), 1, m_Tiles.Get(), 0, nullptr, 0 );
    if ( !src.Post.empty() ) cmd->TransitionBarriers( src.Post.data(), static_cast<UINT>( src.Post.size() ) );
    E.BindSceneColorTarget();
}

bool D3D12VisResolve::ResolveWorld( const DirectX::XMFLOAT4X4& viewProj ) {
    if ( !Enabled() ) return false;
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
    if ( !src.Gather( E, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) || !EnsureShared() || !EnsureWorldPipeline() || !EnsureTiles() )
        return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer world resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer world resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "resolve" );

    const uint32_t consts[kConstCount] = { E.m_VisBufferSrvSlot, static_cast<uint32_t>( E.m_Resolution.x ),
        static_cast<uint32_t>( E.m_Resolution.y ), flags, opaqueCount, gpuCapacity };
    Classify( consts, src );
    BeginTiles( m_World );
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
    DrawTiles( src );
    return true;
}

bool D3D12VisResolve::ResolveVobs( const DirectX::XMFLOAT4X4& viewProj, bool attachments ) {
    if ( !Enabled() || !E.m_GeometryStreams ) return false;
    if ( attachments ? !E.m_AttachPrepassVis : !E.m_VobPrepassVis ) return false;
    using S = D3D12GeometryStreams::Stream;
    const D3D12GeometryStreams& gs = *E.m_GeometryStreams;
    if ( attachments ? ( gs.Slot( S::AttachVB ) == UINT_MAX || gs.Slot( S::AttachIB ) == UINT_MAX )
                     : ( gs.Slot( S::VobVB ) == UINT_MAX || gs.Slot( S::VobIB ) == UINT_MAX ) )
        return false;
    D3D12VisSources src;
    if ( !src.Gather( E, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) ) return false;
    // Every list the forward pass would draw has to be readable here, or its VOBs would go missing.
    uint32_t flags = kRsPassVob;
    if ( attachments ) {
        if ( !( src.Flags & D3D12VisSources::kAttach ) ) return false;
        flags |= kRsAttach;
    } else {
        const bool cpuDraws = E.m_VobDrawCount > 0 && E.GetVobDrawArgsBuffer();
        const bool sceneDraws = E.m_GpuSceneActive && E.m_GpuScene && E.m_GpuScene->ArgsDrawable;
        if ( cpuDraws && !( src.Flags & D3D12VisSources::kVobs ) ) return false;
        if ( sceneDraws && !( src.Flags & D3D12VisSources::kScene ) ) return false;
        flags |= ( cpuDraws ? kRsVobs : 0u ) | ( sceneDraws ? kRsScene : 0u );
        if ( !( flags & ( kRsVobs | kRsScene ) ) ) return false;
    }
    if ( !EnsureShared() || !EnsureVobPipeline() || !EnsureTiles() ) return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer VOB resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer VOB resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, attachments ? "attach resolve" : "vob resolve" );

    const uint32_t width = static_cast<uint32_t>( E.m_Resolution.x ), height = static_cast<uint32_t>( E.m_Resolution.y );
    const uint32_t clsConsts[kConstCount] = { E.m_VisBufferSrvSlot, width, height, flags, 0u, 0u };
    const uint32_t consts[kVobConstCount] = { E.m_VisBufferSrvSlot, width, height, flags,
        gs.Slot( S::VobVB ), gs.Slot( S::VobIB ), E.VobInstanceStride(), gs.Slot( S::AttachVB ), gs.Slot( S::AttachIB ) };
    Classify( clsConsts, src );
    BeginTiles( m_Vob );
    const FogConstants fog = MakeSceneFogConstants();
    cmd->SetGraphicsRoot32BitConstants( kVbViewProj, 16, &viewProj, 0 );
    cmd->SetGraphicsRoot32BitConstants( kVbFog, 8, &fog, 0 );
    E.BindFrameLights( kVbLights, kVbLightCb, kVbLightGrid );
    cmd->SetGraphicsRootConstantBufferView( kVbShadowCb, E.m_ShadowCBGpu[E.m_FrameIndex] );
    cmd->SetGraphicsRootDescriptorTable( kVbShadowMap, E.GetSrvGpuHandle( E.m_ShadowMap.GetSrvSlot() ) );
    cmd->SetGraphicsRootDescriptorTable( kVbPointShadows, E.GetSrvGpuHandle( E.m_PointShadows.GetStaticSrvSlot() ) );
    cmd->SetGraphicsRoot32BitConstants( kVbWind, kWindCount, &E.m_WindBuffer, 0 );
    cmd->SetGraphicsRoot32BitConstants( kVbAo, 1, &E.m_ActiveAOMaskSrvSlot, 0 );
    cmd->SetGraphicsRoot32BitConstants( kVbConsts, kVobConstCount, consts, 0 );
    for ( UINT t = 0; t < 3; ++t )
        cmd->SetGraphicsRootShaderResourceView( kVbSrc0 + t, src.Srv[attachments ? kAttachSrcOf[t] : kVobSrcOf[t]] );
    cmd->SetGraphicsRootShaderResourceView( kVbTiles, m_Tiles->GetGPUVirtualAddress() );
    DrawTiles( src );
    return true;
}

bool D3D12VisResolve::ResolveSkeletal( const DirectX::XMFLOAT4X4& viewProj ) {
    if ( !Enabled() || !E.m_SkelPrepassVis || !E.m_GeometryStreams || !E.m_SkeletalCBBuffer[E.m_FrameIndex] ) return false;
    using S = D3D12GeometryStreams::Stream;
    const D3D12GeometryStreams& gs = *E.m_GeometryStreams;
    if ( gs.Slot( S::SkinnedPosUv ) == UINT_MAX || gs.Slot( S::SkinnedNrmPrev ) == UINT_MAX || gs.Slot( S::SkelIB ) == UINT_MAX )
        return false;
    D3D12VisSources src;
    if ( !src.Gather( E, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) || !( src.Flags & D3D12VisSources::kSkel ) ) return false;
    if ( !EnsureShared() || !EnsureSkelPipeline() || !EnsureTiles() ) return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer skeletal resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer skeletal resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "skel resolve" );

    const uint32_t width = static_cast<uint32_t>( E.m_Resolution.x ), height = static_cast<uint32_t>( E.m_Resolution.y );
    const uint32_t flags = kRsPassSkel | kRsSkel;
    const uint32_t clsConsts[kConstCount] = { E.m_VisBufferSrvSlot, width, height, flags, 0u, 0u };
    const uint32_t consts[kSkelConstCount] = { E.m_VisBufferSrvSlot, width, height, flags,
        gs.Slot( S::SkinnedPosUv ), gs.Slot( S::SkinnedNrmPrev ), gs.Slot( S::SkelIB ) };
    Classify( clsConsts, src );
    BeginTiles( m_Skel );
    const FogConstants fog = MakeSceneFogConstants();
    cmd->SetGraphicsRoot32BitConstants( kSkViewProj, 16, &viewProj, 0 );
    cmd->SetGraphicsRootShaderResourceView( kSkSkelData, E.m_SkeletalCBBuffer[E.m_FrameIndex]->GetGPUVirtualAddress() );
    cmd->SetGraphicsRoot32BitConstants( kSkFog, 8, &fog, 0 );
    E.BindFrameLights( kSkLights, kSkLightCb, kSkLightGrid );
    cmd->SetGraphicsRootConstantBufferView( kSkShadowCb, E.m_ShadowCBGpu[E.m_FrameIndex] );
    cmd->SetGraphicsRootDescriptorTable( kSkShadowMap, E.GetSrvGpuHandle( E.m_ShadowMap.GetSrvSlot() ) );
    cmd->SetGraphicsRootDescriptorTable( kSkPointShadows, E.GetSrvGpuHandle( E.m_PointShadows.GetStaticSrvSlot() ) );
    cmd->SetGraphicsRoot32BitConstants( kSkAo, 1, &E.m_ActiveAOMaskSrvSlot, 0 );
    cmd->SetGraphicsRoot32BitConstants( kSkConsts, kSkelConstCount, consts, 0 );
    cmd->SetGraphicsRootShaderResourceView( kSkArgs, src.Srv[8] );
    cmd->SetGraphicsRootShaderResourceView( kSkTiles, m_Tiles->GetGPUVirtualAddress() );
    DrawTiles( src );
    return true;
}
