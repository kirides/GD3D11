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
#include "../Shaders/include/PackedSize.h"
#include "D3D12ShaderBackend.h"
#include "D3D12VisGBuffer.h"
#include "../GothicAPI.h"
#include "../RHI/GpuDebug.h"
#include "../RHI/RhiCmdList.h"
#include <algorithm>
#include <cstring>
#include <format>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {
    // VisClassifyCB, and VisResolveCB of the world pass: { VisIndex, TargetSize, Flags, WorldOpaqueCount, GpuOpaqueCapacity }
    constexpr UINT kConstCount = 5;
    // VisResolveVobCB: { VisIndex, TargetSize, Flags, VobVbSlot, VobIbSlot, InstanceStride, AttachVbSlot, AttachIbSlot }
    constexpr UINT kVobConstCount = 8;
    // VisResolveSkelCB: { VisIndex, TargetSize, Flags, PosUvSlot, NrmPrevSlot, SkelIbSlot }
    constexpr UINT kSkelConstCount = 6;
    // include/VisResolveCommon.hlsl VIS_RS_*
    constexpr uint32_t kRsEarly = 1u, kRsLate = 2u, kRsCpu = 4u, kRsVobs = 8u, kRsScene = 16u, kRsAttach = 32u, kRsSkel = 64u,
        kRsPassVob = 1u << 8, kRsPassSkel = 1u << 9, kRsPassSnow = 1u << 10;
    constexpr UINT kTileSize = 8;
    constexpr UINT kRsRankShift = 12;   // include/VisMsaa.hlsl VIS_RS_RANK_SHIFT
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
        rs.AddMaterialSampler();
        rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );
        rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 2, D3D12_SHADER_VISIBILITY_PIXEL ) );
        rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 3, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    }

    bool CreateTilePso( Rhi::Device* device, Rhi::RootSignature* rootSig, UINT samples, ID3DBlob* vs, ID3DBlob* ps, ComPtr<Rhi::PipelineState>& out ) {
        Rhi::GraphicsPipelineStateDesc pso = {};
        pso.pRootSignature = rootSig;
        pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pso.InputLayout = { nullptr, 0 };
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = kSceneColorFormat;
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pso.SampleDesc.Count = samples;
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
    if ( m_Samples > 1 ) return E.m_MsaaPhase && E.m_MsaaVisPhase && E.m_FrameOpen;   // D3D12Msaa.cpp decided and drew the IDs
    return Engine::GAPI->GetRendererState().RendererSettings.VisBufferResolve && !E.m_MsaaPhase && E.m_FrameOpen && E.VisBufferActive()
        && E.m_VisBufferReadable && E.m_VisBufferSrvSlot != UINT_MAX;
}

D3D12ShaderBackend& D3D12VisResolve::Shaders() const { return m_Samples > 1 ? E.m_MsaaShaderBackend : E.m_ShaderBackend; }
UINT D3D12VisResolve::VisSlot() const { return m_Samples > 1 ? E.m_MsaaVisSrvSlot : E.m_VisBufferSrvSlot; }

bool D3D12VisResolve::Prepare( Rhi::RootSignature* worldRs ) {
    return EnsureShared() && EnsureWorldPipeline( worldRs ) && EnsureVobPipeline( worldRs ) && EnsureSkelPipeline( worldRs );
}

UINT D3D12VisResolve::TileListStride() const {
    const UINT tiles = ( ( E.m_Resolution.x + kTileSize - 1 ) / kTileSize ) * ( ( E.m_Resolution.y + kTileSize - 1 ) / kTileSize );
    return ( kTileListOffset + tiles * 4u + 255u ) & ~255u;   // VisClassify.hlsl VisTileListStride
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
    if ( !Shaders().CompileFromFile( "VisClassify.hlsl", "CSReset", "cs_6_6", reset.GetAddressOf() )
        || !Shaders().CompileFromFile( "VisClassify.hlsl", "CSClassify", "cs_6_6", classify.GetAddressOf() ) ) {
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

bool D3D12VisResolve::CompileResolvePs( const char* file, const char* entry, ComPtr<ID3DBlob>& ps, ComPtr<ID3DBlob>& psLoop ) {
    const bool stats = GpuDebug::VisMatStats();
    const D3D_SHADER_MACRO plain[] = { { "VIS_MAT_STATS", "1" }, { nullptr, nullptr } };
    const D3D_SHADER_MACRO loop[] = { { "VIS_MATERIAL_LOOP", "1" }, { "VIS_MAT_STATS", "1" }, { nullptr, nullptr } };
    const D3D_SHADER_MACRO loopOnly[] = { { "VIS_MATERIAL_LOOP", "1" }, { nullptr, nullptr } };
    if ( !Shaders().CompileFromFile( file, entry, "ps_6_6", ps.ReleaseAndGetAddressOf(), stats ? plain : nullptr ) ) return false;
    if ( !Shaders().CompileFromFile( file, entry, "ps_6_6", psLoop.ReleaseAndGetAddressOf(), stats ? loop : loopOnly ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: {} with VIS_MATERIAL_LOOP failed to compile; that pass keeps the waterfall fetches.", file );
        psLoop.Reset();
    }
    return true;
}

bool D3D12VisResolve::EnsureWorldPipeline( Rhi::RootSignature* worldRs ) {
    if ( m_World.Pso && m_World.BuiltFor == worldRs ) return true;
    // The world root signature is rebuilt with the material sampler settings; ours carries the same static samplers.
    if ( m_World.BuiltFor != worldRs ) { m_World.Failed = false; m_World.Pso.Reset(); m_World.PsoMatLoop.Reset(); }
    if ( m_World.Failed || !worldRs ) return false;
    m_World.Failed = true;   // until everything below succeeded
    m_World.BuiltFor = worldRs;
    Rhi::Device* device = E.GetRhi();

    m_Snow.Pso.Reset();
    m_Snow.RootSig.Reset();
    ComPtr<ID3DBlob> vs, ps, psLoop, psSnow;
    if ( !Shaders().CompileFromFile( "VisResolve.hlsl", "VSResolveTile", "vs_6_6", vs.GetAddressOf() )
        || !CompileResolvePs( "VisResolve.hlsl", "PSResolveWorld", ps, psLoop ) ) {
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
    if ( psLoop ) rs.ValidateShaders( { { psLoop.Get(), "VisResolve.hlsl:PSResolveWorld (VIS_MATERIAL_LOOP)", D3D12_SHADER_VISIBILITY_PIXEL } } );
    if ( !psLoop || !CreateTilePso( device, rs.Get(), m_Samples, vs.Get(), psLoop.Get(), m_World.PsoMatLoop ) ) m_World.PsoMatLoop.Reset();
    if ( !CreateTilePso( device, rs.Get(), m_Samples, vs.Get(), ps.Get(), m_World.Pso ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: world pipeline creation failed; the world stays forward." );
        return false;
    }
    m_World.RootSig = rs.RootSig();
    m_World.Failed = false;
    // The snow sheet's pass shares the world's signature (World.hlsl's frame state); without it the sheet stays forward
    if ( Shaders().CompileFromFile( "VisResolve.hlsl", "PSResolveSnow", "ps_6_6", psSnow.GetAddressOf() ) ) {
        rs.ValidateShaders( { { psSnow.Get(), "VisResolve.hlsl:PSResolveSnow", D3D12_SHADER_VISIBILITY_PIXEL } } );
        if ( CreateTilePso( device, rs.Get(), m_Samples, vs.Get(), psSnow.Get(), m_Snow.Pso ) ) m_Snow.RootSig = m_World.RootSig;
        else m_Snow.Pso.Reset();
    }
    if ( !m_Snow.Pso ) Logging::Wrn( "D3D12 visibility-buffer resolve: the snow sheet's pass failed; the sheet stays forward." );
    return true;
}

bool D3D12VisResolve::EnsureVobPipeline( Rhi::RootSignature* worldRs ) {
    if ( m_Vob.Pso && m_Vob.BuiltFor == worldRs ) return true;
    if ( m_Vob.BuiltFor != worldRs ) { m_Vob.Failed = false; m_Vob.Pso.Reset(); m_Vob.PsoMatLoop.Reset(); }
    if ( m_Vob.Failed || !worldRs ) return false;
    m_Vob.Failed = true;   // until everything below succeeded
    m_Vob.BuiltFor = worldRs;
    Rhi::Device* device = E.GetRhi();

    ComPtr<ID3DBlob> vs, ps, psLoop;
    if ( !Shaders().CompileFromFile( "VisResolveVob.hlsl", "VSResolveTile", "vs_6_6", vs.GetAddressOf() )
        || !CompileResolvePs( "VisResolveVob.hlsl", "PSResolveVob", ps, psLoop ) ) {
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
    if ( psLoop ) rs.ValidateShaders( { { psLoop.Get(), "VisResolveVob.hlsl:PSResolveVob (VIS_MATERIAL_LOOP)", D3D12_SHADER_VISIBILITY_PIXEL } } );
    if ( !psLoop || !CreateTilePso( device, rs.Get(), m_Samples, vs.Get(), psLoop.Get(), m_Vob.PsoMatLoop ) ) m_Vob.PsoMatLoop.Reset();
    if ( !CreateTilePso( device, rs.Get(), m_Samples, vs.Get(), ps.Get(), m_Vob.Pso ) ) {
        Logging::Wrn( "D3D12 visibility-buffer resolve: VOB pipeline creation failed; VOBs stay forward." );
        return false;
    }
    m_Vob.RootSig = rs.RootSig();
    m_Vob.Failed = false;
    return true;
}

bool D3D12VisResolve::EnsureSkelPipeline( Rhi::RootSignature* worldRs ) {
    if ( m_Skel.Pso && m_Skel.BuiltFor == worldRs ) return true;
    if ( m_Skel.BuiltFor != worldRs ) { m_Skel.Failed = false; m_Skel.Pso.Reset(); m_Skel.PsoMatLoop.Reset(); }
    if ( m_Skel.Failed || !worldRs ) return false;
    m_Skel.Failed = true;   // until everything below succeeded
    m_Skel.BuiltFor = worldRs;
    Rhi::Device* device = E.GetRhi();

    ComPtr<ID3DBlob> vs, ps, psLoop;
    if ( !Shaders().CompileFromFile( "VisResolveSkel.hlsl", "VSResolveTile", "vs_6_6", vs.GetAddressOf() )
        || !CompileResolvePs( "VisResolveSkel.hlsl", "PSResolveSkel", ps, psLoop ) ) {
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
    if ( psLoop ) rs.ValidateShaders( { { psLoop.Get(), "VisResolveSkel.hlsl:PSResolveSkel (VIS_MATERIAL_LOOP)", D3D12_SHADER_VISIBILITY_PIXEL } } );
    if ( !psLoop || !CreateTilePso( device, rs.Get(), m_Samples, vs.Get(), psLoop.Get(), m_Skel.PsoMatLoop ) ) m_Skel.PsoMatLoop.Reset();
    if ( !CreateTilePso( device, rs.Get(), m_Samples, vs.Get(), ps.Get(), m_Skel.Pso ) ) {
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
    bd.Width = m_Samples > 1 ? static_cast<UINT64>( TileListStride() ) * m_Samples : kTileListOffset + static_cast<UINT64>( count ) * 4u;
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
    cmd->Dispatch( ( ( consts[1] & 0xFFFFu ) + kTileSize - 1 ) / kTileSize, ( ( consts[1] >> 16 ) + kTileSize - 1 ) / kTileSize, 1 );
    src.Pre.push_back( { m_Tiles.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } );
    m_TilesInUav = false;
    cmd->TransitionBarriers( src.Pre.data(), static_cast<UINT>( src.Pre.size() ) );
}

void D3D12VisResolve::BeginTiles( Pass& pass ) {
    D3D12CmdList& cmd = E.m_CmdList;
    // The quads write the scene color only; the pixels they discard keep what is there.
    cmd->OMSetRenderTargets( 1, m_Samples > 1 ? &E.m_MsaaRtv : &E.m_SceneColorRtv, FALSE, nullptr );
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( E.m_Resolution.x ), static_cast<float>( E.m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, static_cast<LONG>( E.m_Resolution.x ), static_cast<LONG>( E.m_Resolution.y ) };
    cmd->RSSetViewports( 1, &vp );
    cmd->RSSetScissorRects( 1, &sc );
    cmd->SetPipelineState( GpuDebug::VisMatLoop() && pass.PsoMatLoop ? pass.PsoMatLoop.Get() : pass.Pso.Get() );
    cmd->SetGraphicsRootSignature( pass.RootSig.Get() );
    cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
}

void D3D12VisResolve::DrawTiles( D3D12VisSources& src, UINT constsParam, uint32_t flags, UINT tilesParam ) {
    D3D12CmdList& cmd = E.m_CmdList;
    // With MSAA one draw per rank (include/VisMsaa.hlsl), each over its own tile list; Flags is constant 2 of every pass
    for ( UINT rank = 0; rank < m_Samples; ++rank ) {
        const UINT64 list = static_cast<UINT64>( rank ) * TileListStride();
        if ( rank ) {
            const uint32_t rankFlags = flags | rank << kRsRankShift;
            cmd->SetGraphicsRoot32BitConstants( constsParam, 1, &rankFlags, 2 );
            cmd->SetGraphicsRootShaderResourceView( tilesParam, m_Tiles->GetGPUVirtualAddress() + list );
        }
        cmd->ExecuteIndirect( m_DrawSig.Get(), 1, m_Tiles.Get(), list, nullptr, 0 );
    }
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
    if ( !src.Gather( E, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) || !EnsureShared() || !EnsureWorldPipeline( E.m_Pipelines.World.RootSig.Get() ) || !EnsureTiles() )
        return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer world resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer world resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "resolve" );

    const uint32_t clsConsts[kConstCount] = { VisSlot(), PackSize( static_cast<uint32_t>( E.m_Resolution.x ),
        static_cast<uint32_t>( E.m_Resolution.y ) ), flags, opaqueCount, gpuCapacity };
    uint32_t consts[kConstCount];
    std::copy( std::begin( clsConsts ), std::end( clsConsts ), consts );
    consts[2] |= StatsFlags();
    Classify( clsConsts, src );
    BeginTiles( m_World );
    BindWorldPass( viewProj, consts, src );
    DrawTiles( src, kRsConsts, consts[2], kRsTiles );
    return true;
}

void D3D12VisResolve::BindWorldPass( const DirectX::XMFLOAT4X4& viewProj, const uint32_t* consts, const D3D12VisSources& src ) {
    D3D12CmdList& cmd = E.m_CmdList;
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
}

bool D3D12VisResolve::ResolveSnow( const DirectX::XMFLOAT4X4& viewProj, UINT gridSrv ) {
    if ( !Enabled() || gridSrv == UINT_MAX || E.m_WorldVbSlot == UINT_MAX ) return false;
    D3D12VisSources src;   // the world pass's lists stand in for t6..t11, which the snow shader does not read
    if ( !src.Gather( E, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) || !EnsureShared() || !EnsureWorldPipeline( E.m_Pipelines.World.RootSig.Get() ) || !m_Snow.Pso
        || !EnsureTiles() )
        return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer snow resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer snow resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "snow resolve" );
    // { VisIndex, TargetSize, Flags, the records' slot (in WorldOpaqueCount), unused }
    const uint32_t consts[kConstCount] = { VisSlot(), PackSize( static_cast<uint32_t>( E.m_Resolution.x ),
        static_cast<uint32_t>( E.m_Resolution.y ) ), kRsPassSnow, gridSrv, 0u };
    Classify( consts, src );
    BeginTiles( m_Snow );
    BindWorldPass( viewProj, consts, src );
    DrawTiles( src, kRsConsts, consts[2], kRsTiles );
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
    if ( !EnsureShared() || !EnsureVobPipeline( E.m_Pipelines.World.RootSig.Get() ) || !EnsureTiles() ) return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer VOB resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer VOB resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, attachments ? "attach resolve" : "vob resolve" );

    const uint32_t size = PackSize( static_cast<uint32_t>( E.m_Resolution.x ), static_cast<uint32_t>( E.m_Resolution.y ) );
    const uint32_t clsConsts[kConstCount] = { VisSlot(), size, flags, 0u, 0u };
    const uint32_t consts[kVobConstCount] = { VisSlot(), size, flags | StatsFlags(),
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
    DrawTiles( src, kVbConsts, consts[2], kVbTiles );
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
    if ( !EnsureShared() || !EnsureSkelPipeline( E.m_Pipelines.World.RootSig.Get() ) || !EnsureTiles() ) return false;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer skeletal resolve" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer skeletal resolve" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "skel resolve" );

    const uint32_t size = PackSize( static_cast<uint32_t>( E.m_Resolution.x ), static_cast<uint32_t>( E.m_Resolution.y ) );
    const uint32_t flags = kRsPassSkel | kRsSkel;
    const uint32_t clsConsts[kConstCount] = { VisSlot(), size, flags, 0u, 0u };
    const uint32_t consts[kSkelConstCount] = { VisSlot(), size, flags | StatsFlags(),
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
    DrawTiles( src, kSkConsts, consts[2], kSkTiles );
    return true;
}

uint32_t D3D12VisResolve::StatsFlags() const {
    return m_Stats.Slot != UINT_MAX && m_Stats.Cleared ? m_Stats.Slot << 16 : 0u;
}

bool D3D12VisResolve::EnsureStats() {
    if ( m_Stats.Buffer ) return true;
    if ( m_Stats.Failed ) return false;
    m_Stats.Failed = true;   // until everything below succeeded
    Rhi::Device* device = E.GetRhi();
    auto desc = []( UINT64 bytes, D3D12_RESOURCE_FLAGS flags ) {
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        return d;
    };
    const UINT frameSlots = D3D12GraphicsEngine::kBackBufferMax;
    const D3D12_RESOURCE_DESC zeroDesc = desc( kStatsBytes, D3D12_RESOURCE_FLAG_NONE );
    const D3D12_RESOURCE_DESC bufDesc = desc( kStatsBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
    const D3D12_RESOURCE_DESC readbackDesc = desc( static_cast<UINT64>( kStatsBytes ) * frameSlots, D3D12_RESOURCE_FLAG_NONE );
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_UPLOAD, &zeroDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, m_Stats.Zero.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, m_Stats.Buffer.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateResource( D3D12_HEAP_TYPE_READBACK, &readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, m_Stats.Readback.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "VisMatStats: buffer creation failed; no material statistics." );
        m_Stats.Buffer.Reset();
        return false;
    }
    void* mapped = nullptr;
    D3D12_RANGE noRead = { 0, 0 };
    if ( FAILED( m_Stats.Zero->Map( 0, &noRead, &mapped ) ) || !mapped ) { m_Stats.Buffer.Reset(); return false; }
    std::memset( mapped, 0, kStatsBytes );
    D3D12_RANGE written = { 0, kStatsBytes };
    m_Stats.Zero->Unmap( 0, &written );
    m_Stats.Slot = E.AllocateSrvSlot();
    if ( m_Stats.Slot == UINT_MAX ) { m_Stats.Buffer.Reset(); return false; }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = kStatsCounters;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView( m_Stats.Buffer.Get(), nullptr, &uav, E.GetSrvCpuHandle( m_Stats.Slot ) );
    m_Stats.Buffer->SetName( L"VisMatStats" );
    m_Stats.Captured.assign( frameSlots, false );
    m_Stats.Failed = false;
    Logging::Inf( "VisMatStats: counting materials per resolve wave (heap slot {}), logged every 5 s.", m_Stats.Slot );
    return true;
}

void D3D12VisResolve::BeginFrame( Rhi::CmdList& cmd, UINT frameIndex ) {
    if ( !GpuDebug::VisMatStats() || !EnsureStats() || frameIndex >= m_Stats.Captured.size() ) return;
    // Same scheme as D3D12MipFeedback: the copy captured when this frame slot last ran is complete by now.
    if ( m_Stats.Captured[frameIndex] ) {
        m_Stats.Captured[frameIndex] = false;
        const SIZE_T begin = static_cast<SIZE_T>( frameIndex ) * kStatsBytes;
        D3D12_RANGE range = { begin, begin + kStatsBytes };
        void* mapped = nullptr;
        if ( SUCCEEDED( m_Stats.Readback->Map( 0, &range, &mapped ) ) && mapped ) {
            uint32_t counters[kStatsCounters];
            std::memcpy( counters, static_cast<const uint8_t*>( mapped ) + begin, kStatsBytes );
            D3D12_RANGE noWrite = { 0, 0 };
            m_Stats.Readback->Unmap( 0, &noWrite );
            LogStats( counters );
        }
    }
    // Buffers decay to COMMON between submits, so the list starts with the buffer in COMMON.
    if ( m_Stats.Cleared ) {
        cmd->CopyBufferRegion( m_Stats.Readback.Get(), static_cast<UINT64>( frameIndex ) * kStatsBytes, m_Stats.Buffer.Get(), 0, kStatsBytes );
        cmd->TransitionBarrier( m_Stats.Buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST );
        m_Stats.Captured[frameIndex] = true;
    }
    cmd->CopyBufferRegion( m_Stats.Buffer.Get(), 0, m_Stats.Zero.Get(), 0, kStatsBytes );
    cmd->TransitionBarrier( m_Stats.Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    m_Stats.Cleared = true;
}

void D3D12VisResolve::LogStats( const uint32_t* counters ) {
    const bool loop = GpuDebug::VisMatLoop();
    const auto now = std::chrono::steady_clock::now();
    if ( loop != m_Stats.Loop ) {   // automation `vismatloop` flipped it: start a new window
        std::fill( std::begin( m_Stats.Sum ), std::end( m_Stats.Sum ), 0ull );
        m_Stats.Frames = 0;
        m_Stats.Loop = loop;
        m_Stats.Since = now;
    }
    for ( UINT i = 0; i < kStatsCounters; ++i ) m_Stats.Sum[i] += counters[i];
    m_Stats.Frames += 1;
    if ( now - m_Stats.Since < std::chrono::seconds( 5 ) ) return;
    static const char* const kPass[4] = { "world", "vob", "attach", "skel" };
    std::string line;
    for ( UINT p = 0; p < 4; ++p ) {
        const uint64_t* c = m_Stats.Sum + p * 4;
        if ( !c[0] ) continue;
        const double waves = static_cast<double>( c[0] );
        line += std::format( " {}: {:.0f} waves/frame, {:.1f} lanes/wave, {:.2f} materials/wave, {:.1f}% mixed;", kPass[p],
            waves / static_cast<double>( m_Stats.Frames ), static_cast<double>( c[1] ) / waves, static_cast<double>( c[2] ) / waves,
            100.0 * static_cast<double>( c[3] ) / waves );
    }
    Logging::Inf( "VisMatStats ({} frames, material loop {}):{}", m_Stats.Frames, loop ? "on" : "off", line.empty() ? " no resolve waves" : line );
    std::fill( std::begin( m_Stats.Sum ), std::end( m_Stats.Sum ), 0ull );
    m_Stats.Frames = 0;
    m_Stats.Since = now;
}
