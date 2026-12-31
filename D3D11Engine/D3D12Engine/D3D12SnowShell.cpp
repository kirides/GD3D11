// Snow as geometry on the GPU; see D3D12SnowShell.h.
#include "../pch.h"
#include "D3D12SnowShell.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12EngineCommon.h"
#include "D3D12GpuTimers.h"
#include "D3D12GpuWorld.h"
#include "D3D12RootLayout.h"
#include "D3D12ShaderBackend.h"
#include "D3D12VertexBuffer.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../GothicGraphicsState.h"
#include "../SnowTracks.h"
#include "../WorldObjects.h"
#include "../RHI/GpuDebug.h"
#include "../RHI/RhiCmdList.h"
#include <algorithm>
#include <bit>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace {
    constexpr UINT kStride = 24;                // SnowShell.hlsl SHELL_STRIDE
    constexpr UINT kCapacity = 3u * 200000u;    // vertices: 14.4 MB, the up-facing world triangles over the field
    constexpr UINT kGroups = 4096;              // CSSelect groups; each walks every kGroups-th mesh
    constexpr UINT kFieldN = 512;               // SnowShell.hlsl FIELD_N (10 cm texels)
    constexpr UINT kHeightN = 1024;             // HEIGHT_N (5 cm)
    constexpr UINT kPressN = 256;               // PRESS_N
    constexpr UINT kCoarseN = 256;              // COARSE_N: the whole field at 20 cm
    constexpr float kFieldSize = 5120.0f;       // FIELD_SIZE
    constexpr float kHeightAbove = 30000.0f;    // the height map sees this far above the camera
    constexpr float kHeightRange = 60000.0f;    // ...and down to this far below that
    // The field moves in whole metres (20 height texels) and the height map's top in 10 m steps, so the triangle
    // selection and the height map are redone only every metre walked (as D3D11SnowShell); the camera stays within a
    // metre of the centre, well inside the press map (PRESS_BASE) and the coarsest grid level
    constexpr float kOriginSnap = 100.0f;
    constexpr float kTopSnap = 1000.0f;
    constexpr UINT kGridVertices = 4u * 128u * 128u * 6u;   // include/SnowField.hlsl SNOW_GRID_VERTICES
    constexpr UINT kGridRecords = 4u * 129u * 129u;           // SNOW_GRID_RECORDS: a lattice point per level
    constexpr UINT kGridStride = 48u;                         // SNOW_GRID_STRIDE
    constexpr UINT kWorldFogParam = 2;          // World.RootSig (D3D12PipelineState::CreateWorld): b1 FogCB
    constexpr UINT kWorldShadowCbParam = 7;     // b3 ShadowCB
    constexpr UINT kWorldMaterialParam = 10;    // b6 MaterialCB

    // SnowShell.hlsl SnowShellCB
    struct ShellCB {
        float Cam[3];
        float Depth;
        uint32_t MeshCount, Capacity, Groups, RainIndex;
        float Origin[2];
        float HeightTop, HeightRange;
        uint32_t HeightIndex, RawUav, RawSrv, TempUav, TempSrv, SnowUav, Stats, LightIndex;
        DirectX::XMFLOAT4X4 RainViewProj;
        uint32_t PressTempUav, PressTempSrv, PressUav, GridUav;
        uint32_t SnowSrv, PressSrv, CoarseUav, CoarseSrv;
    };
    static_assert( sizeof( ShellCB ) == 44 * 4, "SnowShellCB" );
    enum : UINT { kRpConsts, kRpShadowCb, kRpMeshes, kRpClusters, kRpMaterials, kRpIndices, kRpVertices, kRpOut, kRpArgs };
    static_assert( kCapacity % 3 == 0, "whole triangles" );
    bool StatsLog() { static const bool s = GpuDebug::CommandLineHas( "-SNOWFIELDLOG" ); return s; }

    // Straight down onto the field: x to clip x, z to clip y (row 0 = the far z edge), normal-Z depth 0 = HeightTop
    DirectX::XMFLOAT4X4 HeightViewProj( const float origin[2], float top ) {
        DirectX::XMFLOAT4X4 m = {};
        m._11 = 2.0f / kFieldSize;
        m._41 = -2.0f * origin[0] / kFieldSize - 1.0f;
        m._32 = 2.0f / kFieldSize;
        m._42 = -2.0f * origin[1] / kFieldSize - 1.0f;
        m._23 = -1.0f / kHeightRange;
        m._43 = top / kHeightRange;
        m._44 = 1.0f;
        DirectX::XMFLOAT4X4 t;
        DirectX::XMStoreFloat4x4( &t, DirectX::XMMatrixTranspose( DirectX::XMLoadFloat4x4( &m ) ) );
        return t;
    }
}

struct D3D12SnowShell::PipelineSet {
    // What the set is made for
    Rhi::Device* Device = nullptr;
    ComPtr<Rhi::RootSignature> WorldRs;   // held, so a new root signature can't take the same address
    UINT MsaaSamples = 0;                 // 0: no MSAA twins
    bool MsaaVis = false;                 // MsaaVisIds is built
    bool Vis = false;                     // GBuf writes the visibility buffer (PSSnowFieldVis)
    DXGI_FORMAT NormalFormat = DXGI_FORMAT_UNKNOWN;
    D3D12ShaderBackend Shaders, MsaaShaders;   // copies: the engine may reconfigure its own during a build

    ComPtr<Rhi::RootSignature> RootSig;
    ComPtr<Rhi::PipelineState> Reset, Select, Finalize, Field, BlurX, BlurY, PressX, PressY, ResetStats, Grid, Coarse;
    // World.RootSig: height map, lit grid, prepass depth-only, prepass motion G-buffer, sun caster
    ComPtr<Rhi::PipelineState> Height, Draw, Depth, GBuf, Caster;
    ComPtr<Rhi::PipelineState> MsaaDraw, MsaaDepth, MsaaVisIds;   // for the MSAA phase, at MsaaSamples
    ComPtr<Rhi::CommandSignature> DrawSig;

    /** Any thread: compiles the shaders and creates everything above. */
    bool Create( const std::atomic<bool>& cancel );
};

D3D12SnowShell::D3D12SnowShell( D3D12GraphicsEngine& engine ) : E( engine ) {}
D3D12SnowShell::~D3D12SnowShell() { CancelBuild(); }

bool D3D12SnowShell::SettingsWant() {
    const GothicRendererSettings& s = Engine::GAPI->GetRendererState().RendererSettings;
    return s.SnowGeometry && s.GroundSnow && s.SnowGeometryDepth > 0.0f;
}

bool D3D12SnowShell::Wanted() const {
    if ( !SettingsWant() ) return false;
    if ( !E.m_FrameOpen || !E.m_GpuWorldActive || !E.m_GpuWorld || E.m_GpuWorld->MeshCount() == 0 ) return false;
    // Last frame's rain map, still readable: this frame's rain pass runs after the prepass on the GPU
    if ( !m_RainValid || !E.m_RainShadowResourcesReady || E.m_RainShadowMap.Get() != m_RainMap ) return false;
    return SnowTracks::ShadedCover() > 0.0f;
}

/** The set matches the world root signature (shader reloads recreate it) and the MSAA state. */
bool D3D12SnowShell::Usable( const PipelineSet& set ) const {
    const UINT msaa = E.m_MsaaPipelines ? E.m_MsaaPipelines->SampleCount : 0u;
    return set.WorldRs.Get() == E.m_Pipelines.World.RootSig.Get()
        && ( !msaa || ( set.MsaaSamples == msaa && set.MsaaVis == E.m_MsaaPipelines->MsaaVis ) );
}

void D3D12SnowShell::CancelBuild() {
    if ( !m_Build ) return;
    m_Build->Cancel = true;
    if ( m_Build->Thread.joinable() ) m_Build->Thread.join();
    m_Build.reset();
}

void D3D12SnowShell::UpdatePipelines() {
    if ( m_Build ) {
        if ( !Usable( *m_Build->Set ) ) m_Build->Cancel = true;   // outdated: only its thread still has to end
        if ( !m_Build->Done.load( std::memory_order_acquire ) ) return;
        if ( m_Build->Thread.joinable() ) m_Build->Thread.join();
        const std::unique_ptr<PipelineBuild> build = std::move( m_Build );
        if ( !build->Cancel && Usable( *build->Set ) ) {
            // The set this replaces was made for a root signature or MSAA state the GPU has been idle since
            ( build->Ok ? m_Pipes : m_Failed ) = std::move( build->Set );
            if ( build->Ok ) D3D12ShaderBackend::SaveManifest();
        }
    }
    if ( !SettingsWant() || !E.m_Pipelines.World.RootSig || E.m_Pipelines.World.PullRootParam == UINT_MAX ) return;
    if ( ( m_Pipes && Usable( *m_Pipes ) ) || ( m_Failed && Usable( *m_Failed ) ) ) return;
    // A reload is about to replace the root signature, an MSAA build the sample count
    if ( E.m_ReloadStage != D3D12GraphicsEngine::ReloadStage::Idle || E.m_MsaaBuildSamples ) return;

    m_Build = std::make_unique<PipelineBuild>();
    m_Build->Set = std::make_unique<PipelineSet>();
    PipelineSet& set = *m_Build->Set;
    set.Device = E.GetRhi();
    set.WorldRs = E.m_Pipelines.World.RootSig;
    set.MsaaSamples = E.m_MsaaPipelines ? E.m_MsaaPipelines->SampleCount : 0u;
    set.MsaaVis = E.m_MsaaPipelines && E.m_MsaaPipelines->MsaaVis;
    set.Vis = E.m_Pipelines.VisBuffer;
    set.NormalFormat = E.m_Pipelines.NormalFormat;
    set.Shaders = E.m_ShaderBackend;
    set.MsaaShaders = E.m_MsaaShaderBackend;
    auto run = [build = m_Build.get()] {
        build->Ok = build->Set->Create( build->Cancel );
        build->Done.store( true, std::memory_order_release );
    };
    try {
        m_Build->Thread = std::thread( [run] {
            SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL );
            run();
        } );
    } catch ( const std::system_error& ) {
        run();   // no thread to build on
    }
}

bool D3D12SnowShell::PipelineSet::Create( const std::atomic<bool>& cancel ) {
    D3D12RootLayout rs;
    rs.Reset( "SnowShell" );
    rs.AddConstants( 0, sizeof( ShellCB ) / 4, D3D12_SHADER_VISIBILITY_ALL );   // b0 SnowShellCB
    rs.AddCBV( 1, D3D12_SHADER_VISIBILITY_ALL );                                 // b1 ShadowCB
    for ( UINT t = 0; t < 5; ++t ) rs.AddSRV( t, D3D12_SHADER_VISIBILITY_ALL );   // t0..t4 meshes, clusters, materials, world IB/VB
    rs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );                                 // u0 selected triangles
    rs.AddUAV( 1, D3D12_SHADER_VISIBILITY_ALL );                                 // u1 arguments
    if ( !rs.Build( Device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 snow geometry: root signature failed; the snow stays flat." );
        return false;
    }
    static const char* const kCompute[] = { "CSReset", "CSSelect", "CSFinalize", "CSField", "CSBlurX", "CSBlurY", "CSPressX", "CSPressY",
        "CSResetStats", "CSGrid", "CSPressCoarse" };
    ComPtr<ID3DBlob> cs[11];
    for ( UINT i = 0; i < 11; ++i ) {
        if ( cancel ) return false;
        if ( !Shaders.CompileFromFile( "SnowShell.hlsl", kCompute[i], "cs_6_6", cs[i].GetAddressOf() ) ) {
            Logging::Wrn( "D3D12 snow geometry: SnowShell.hlsl failed to compile; the snow stays flat." );
            return false;
        }
    }
    ComPtr<ID3DBlob> vsHeight, psHeight, vs, ps, psGBuf, psVis;
    const D3D_SHADER_MACRO pull[] = { { "VERTEX_PULL", "1" }, { nullptr, nullptr } };
    if ( cancel ) return false;
    if ( !Shaders.CompileFromFile( "World.hlsl", "VSSnowHeight", "vs_6_6", vsHeight.GetAddressOf(), pull )
        || !Shaders.CompileFromFile( "World.hlsl", "PSSnowHeight", "ps_6_6", psHeight.GetAddressOf() )
        || !Shaders.CompileFromFile( "World.hlsl", "VSSnowField", "vs_6_6", vs.GetAddressOf() )
        || !Shaders.CompileFromFile( "World.hlsl", "PSSnowField", "ps_6_6", ps.GetAddressOf() )
        || !Shaders.CompileFromFile( "World.hlsl", "PSSnowFieldGBuf", "ps_6_6", psGBuf.GetAddressOf() )
        || !Shaders.CompileFromFile( "World.hlsl", "PSSnowFieldVis", "ps_6_6", psVis.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 snow geometry: World.hlsl's snow field shaders failed to compile; the snow stays flat." );
        return false;
    }
    rs.ValidateShaders( {
        { cs[0].Get(), "SnowShell.hlsl:CSReset", D3D12_SHADER_VISIBILITY_ALL },
        { cs[1].Get(), "SnowShell.hlsl:CSSelect", D3D12_SHADER_VISIBILITY_ALL },
        { cs[2].Get(), "SnowShell.hlsl:CSFinalize", D3D12_SHADER_VISIBILITY_ALL },
        { cs[3].Get(), "SnowShell.hlsl:CSField", D3D12_SHADER_VISIBILITY_ALL },
        { cs[4].Get(), "SnowShell.hlsl:CSBlurX", D3D12_SHADER_VISIBILITY_ALL },
        { cs[5].Get(), "SnowShell.hlsl:CSBlurY", D3D12_SHADER_VISIBILITY_ALL },
        { cs[6].Get(), "SnowShell.hlsl:CSPressX", D3D12_SHADER_VISIBILITY_ALL },
        { cs[7].Get(), "SnowShell.hlsl:CSPressY", D3D12_SHADER_VISIBILITY_ALL },
        { cs[8].Get(), "SnowShell.hlsl:CSResetStats", D3D12_SHADER_VISIBILITY_ALL },
        { cs[9].Get(), "SnowShell.hlsl:CSGrid", D3D12_SHADER_VISIBILITY_ALL },
        { cs[10].Get(), "SnowShell.hlsl:CSPressCoarse", D3D12_SHADER_VISIBILITY_ALL },
    } );
    if ( cancel ) return false;
    Rhi::ComputePipelineStateDesc cdesc = {};
    cdesc.pRootSignature = rs.Get();
    bool ok = true;
    ComPtr<Rhi::PipelineState>* const computeOut[] = { &Reset, &Select, &Finalize, &Field, &BlurX, &BlurY,
        &PressX, &PressY, &ResetStats, &Grid, &Coarse };
    for ( UINT i = 0; i < 11; ++i ) {
        cdesc.CS = { cs[i]->GetBufferPointer(), cs[i]->GetBufferSize() };
        ok = ok && SUCCEEDED( Device->CreateComputePipelineState( &cdesc, computeOut[i]->ReleaseAndGetAddressOf() ) );
    }

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = WorldRs.Get();
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.StencilEnable = FALSE;

    // Height map: the topmost surface from above (normal-Z, nearest = highest) and its baked light
    Rhi::GraphicsPipelineStateDesc height = pso;
    height.VS = { vsHeight->GetBufferPointer(), vsHeight->GetBufferSize() };
    height.PS = { psHeight->GetBufferPointer(), psHeight->GetBufferSize() };
    height.NumRenderTargets = 1;
    height.RTVFormats[0] = DXGI_FORMAT_R8_UNORM;
    height.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    height.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    height.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    ok = ok && SUCCEEDED( Device->CreateGraphicsPipelineState( &height, Height.ReleaseAndGetAddressOf() ) );

    pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    // Lit: exactly where the prepass left the grid
    Rhi::GraphicsPipelineStateDesc lit = pso;
    lit.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    lit.NumRenderTargets = 1;
    lit.RTVFormats[0] = kSceneColorFormat;
    lit.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    lit.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    lit.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
    ok = ok && SUCCEEDED( Device->CreateGraphicsPipelineState( &lit, Draw.ReleaseAndGetAddressOf() ) );
    if ( MsaaSamples ) {
        lit.SampleDesc.Count = MsaaSamples;
        ok = ok && SUCCEEDED( Device->CreateGraphicsPipelineState( &lit, MsaaDraw.ReleaseAndGetAddressOf() ) );
    }

    // Prepass as the world's (reversed-Z, depth write, no PS); the GBuf variant writes only the normal (velocity masked:
    // the camera fill covers a static grid; nothing when the visibility buffer owns that target)
    Rhi::GraphicsPipelineStateDesc depth = pso;
    depth.NumRenderTargets = 1;
    depth.RTVFormats[0] = kSceneColorFormat;
    depth.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
    depth.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    depth.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    ok = ok && SUCCEEDED( Device->CreateGraphicsPipelineState( &depth, Depth.ReleaseAndGetAddressOf() ) );
    if ( MsaaSamples ) {
        Rhi::GraphicsPipelineStateDesc depthMsaa = depth;
        depthMsaa.SampleDesc.Count = MsaaSamples;
        ok = ok && SUCCEEDED( Device->CreateGraphicsPipelineState( &depthMsaa, MsaaDepth.ReleaseAndGetAddressOf() ) );
        if ( MsaaVis ) {   // the sheet's IDs into the multisampled visibility buffer, its only target
            ComPtr<ID3DBlob> psMsaaVis;
            ok = ok && MsaaShaders.CompileFromFile( "World.hlsl", "PSSnowFieldVis", "ps_6_6", psMsaaVis.GetAddressOf() );
            if ( ok ) {
                depthMsaa.PS = { psMsaaVis->GetBufferPointer(), psMsaaVis->GetBufferSize() };
                depthMsaa.RTVFormats[0] = kVisBufferFormat;
                depthMsaa.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                ok = SUCCEEDED( Device->CreateGraphicsPipelineState( &depthMsaa, MsaaVisIds.ReleaseAndGetAddressOf() ) );
            }
        }
    }
    Rhi::GraphicsPipelineStateDesc gbuf = depth;
    gbuf.NumRenderTargets = 2;
    gbuf.RTVFormats[0] = kVelocityFormat;
    gbuf.RTVFormats[1] = Vis ? kVisBufferFormat : NormalFormat;
    gbuf.BlendState.IndependentBlendEnable = TRUE;
    gbuf.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
    gbuf.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    // With the visibility buffer the sheet writes its own IDs: the resolve shades it and VisGBuffer.hlsl rebuilds its normal
    gbuf.PS = Vis ? D3D12_SHADER_BYTECODE{ psVis->GetBufferPointer(), psVis->GetBufferSize() }
                  : D3D12_SHADER_BYTECODE{ psGBuf->GetBufferPointer(), psGBuf->GetBufferSize() };
    ok = ok && SUCCEEDED( Device->CreateGraphicsPipelineState( &gbuf, GBuf.ReleaseAndGetAddressOf() ) );

    // Sun caster: the world casters' normal-Z state, no target, slope bias for a one-layer surface that faces the sun
    Rhi::GraphicsPipelineStateDesc caster = depth;
    caster.NumRenderTargets = 0;
    caster.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    caster.RasterizerState.DepthClipEnable = FALSE;   // pancaked like the world casters
    caster.RasterizerState.SlopeScaledDepthBias = 1.5f;
    caster.RasterizerState.DepthBiasClamp = 0.01f;
    caster.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    ok = ok && SUCCEEDED( Device->CreateGraphicsPipelineState( &caster, Caster.ReleaseAndGetAddressOf() ) );

    D3D12_INDIRECT_ARGUMENT_DESC arg = {};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC sig = {};
    sig.ByteStride = sizeof( D3D12_DRAW_ARGUMENTS );
    sig.NumArgumentDescs = 1;
    sig.pArgumentDescs = &arg;
    ok = ok && SUCCEEDED( Device->CreateCommandSignature( &sig, nullptr, DrawSig.ReleaseAndGetAddressOf() ) );
    if ( !ok ) {
        Logging::Wrn( "D3D12 snow geometry: pipeline creation failed; the snow stays flat." );
        return false;
    }
    RootSig = rs.RootSig();
    return true;
}

bool D3D12SnowShell::EnsureBuffers() {
    if ( m_Vertices ) return true;
    if ( m_BuffersFailed ) return false;
    m_BuffersFailed = true;
    Rhi::Device* device = E.GetRhi();
    auto desc = []( UINT64 bytes, bool uav ) {
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        return bd;
    };
    const D3D12_RESOURCE_DESC vd = desc( static_cast<UINT64>( kCapacity ) * kStride, true );
    const D3D12_RESOURCE_DESC ad = desc( kArgsBytes, true );
    const D3D12_RESOURCE_DESC rd = desc( kArgsBytes * kFrames, false );
    const D3D12_RESOURCE_DESC gd = desc( static_cast<UINT64>( kGridRecords ) * kGridStride, true );
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &gd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, m_Grid.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &vd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, m_Vertices.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &ad, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, m_Args.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateResource( D3D12_HEAP_TYPE_READBACK, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, m_Readback.ReleaseAndGetAddressOf() ) ) ) {
        m_Vertices.Reset();
        m_Args.Reset();
        m_Readback.Reset();
        m_Grid.Reset();
        Logging::Wrn( "D3D12 snow geometry: buffer creation failed; the snow stays flat." );
        return false;
    }
    void* mapped = nullptr;
    const D3D12_RANGE all = { 0, kArgsBytes * kFrames };
    if ( FAILED( m_Readback->Map( 0, &all, &mapped ) ) ) mapped = nullptr;
    m_ReadbackPtr = static_cast<const uint32_t*>( mapped );
    for ( UINT* slot : { &m_VertexSlot, &m_GridSrv, &m_GridUav } )
        if ( *slot == UINT_MAX ) *slot = E.AllocateSrvSlot();   // kept for the engine's lifetime
    if ( m_VertexSlot == UINT_MAX || m_GridSrv == UINT_MAX || m_GridUav == UINT_MAX ) {
        m_Vertices.Reset();
        m_Grid.Reset();
        Logging::Wrn( "D3D12 snow geometry: no descriptor slot left; the snow stays flat." );
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
    s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Format = DXGI_FORMAT_R32_TYPELESS;
    s.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    s.Buffer.NumElements = kCapacity * kStride / 4;
    device->CreateShaderResourceView( m_Vertices.Get(), &s, E.GetSrvCpuHandle( m_VertexSlot ) );
    s.Buffer.NumElements = kGridRecords * kGridStride / 4;
    device->CreateShaderResourceView( m_Grid.Get(), &s, E.GetSrvCpuHandle( m_GridSrv ) );
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Format = DXGI_FORMAT_R32_TYPELESS;
    u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    u.Buffer.NumElements = kGridRecords * kGridStride / 4;
    device->CreateUnorderedAccessView( m_Grid.Get(), nullptr, &u, E.GetSrvCpuHandle( m_GridUav ) );
    m_Grid->SetName( L"SnowGridVertices" );
    m_GridInUav = true;
    m_Vertices->SetName( L"SnowShellVertices" );
    m_Args->SetName( L"SnowShellArgs" );
    m_Readback->SetName( L"SnowShellReadback" );
    m_InUav = true;
    m_BuffersFailed = false;
    Logging::Inf( "D3D12 snow geometry: {} KB of shell vertices ({} triangles at most).", kCapacity * kStride / 1024, kCapacity / 3 );
    return true;
}

void D3D12SnowShell::LogOverflow() {
    const UINT frame = E.GetFrameIndex();
    if ( !m_ReadbackPtr || !m_ReadbackPending[frame] ) return;
    m_ReadbackPending[frame] = false;
    const uint32_t* r = m_ReadbackPtr + frame * kArgsBytes / 4;
    const uint32_t wanted = r[5];
    if ( wanted > kCapacity && m_OverflowLogs < 10 ) {
        ++m_OverflowLogs;
        Logging::Wrn( "D3D12 snow geometry: {} triangle vertices over the field wanted, {} fit; the rest stays out of the height map this frame.",
            wanted, kCapacity );
    }
    static uint32_t s_Frames = 0;
    if ( StatsLog() && ( s_Frames++ % 120u ) == 0u ) {
        Logging::Inf( "Snow field: {} tri vertices ({} wanted), texels: {} no surface, {} step, {} no snow, {} snow, {} >= 1 cm, "
            "max depth {:.1f}; camera {:.0f},{:.0f},{:.0f}, origin {:.0f},{:.0f}, {} meshes",
            r[0], r[5], r[6], r[7], r[8], r[9], r[10], std::bit_cast<float>( r[11] ), m_Fog[4], m_Fog[5], m_Fog[6], m_Origin[0], m_Origin[1],
            E.m_GpuWorld->MeshCount() );
        Logging::Inf( "Snow select: {} meshes, {} main, {} over the field, {} clusters, {} triangles, {} non-zero, {} kept",
            r[12], r[13], r[14], r[15], r[16], r[17], r[18] );
    }
}

bool D3D12SnowShell::EnsureTextures() {
    if ( m_Press && m_Coarse ) return true;
    if ( m_TexturesFailed ) return false;
    m_TexturesFailed = true;
    Rhi::Device* device = E.GetRhi();
    auto fail = [&]( const char* what ) {
        m_Height.Reset(); m_Light.Reset(); m_Raw.Reset(); m_Temp.Reset(); m_Snow.Reset(); m_PressTemp.Reset(); m_Press.Reset();
        m_Coarse.Reset();
        Logging::Wrn( "D3D12 snow geometry: {} failed; the snow stays flat.", what );
        return false;
    };
    auto texture = [&]( UINT size, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE* clear, const wchar_t* name, ComPtr<Rhi::Resource>& out ) {
        D3D12_RESOURCE_DESC dd = {};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = dd.Height = size;
        dd.DepthOrArraySize = dd.MipLevels = 1;
        dd.Format = format;
        dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dd.Flags = flags;
        if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, state, clear, out.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) )
            return false;
        out->SetName( name );
        return true;
    };
    D3D12_CLEAR_VALUE depthClear = {};
    depthClear.Format = DXGI_FORMAT_D32_FLOAT;
    depthClear.DepthStencil.Depth = 1.0f;
    D3D12_CLEAR_VALUE lightClear = {};
    lightClear.Format = DXGI_FORMAT_R8_UNORM;
    if ( !texture( kHeightN, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear, L"SnowHeightMap", m_Height )
        || !texture( kHeightN, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &lightClear, L"SnowHeightLight", m_Light )
        || !texture( kFieldN, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"SnowFieldRaw", m_Raw )
        || !texture( kFieldN, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"SnowFieldTemp", m_Temp )
        || !texture( kFieldN, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"SnowField", m_Snow )
        || !texture( kPressN, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"SnowPressTemp", m_PressTemp )
        || !texture( kPressN, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"SnowPress", m_Press )
        || !texture( kCoarseN, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"SnowPressCoarse", m_Coarse ) )
        return fail( "texture creation" );
    if ( !m_DsvHeap ) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hd.NumDescriptors = 1;
        if ( FAILED( device->CreateDescriptorHeap( &hd, m_DsvHeap.ReleaseAndGetAddressOf() ) ) ) return fail( "the DSV heap" );
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        if ( FAILED( device->CreateDescriptorHeap( &hd, m_RtvHeap.ReleaseAndGetAddressOf() ) ) ) return fail( "the RTV heap" );
    }
    // Slots are kept for the engine's lifetime
    for ( UINT* slot : { &m_HeightSrv, &m_LightSrv, &m_RawSrv, &m_TempSrv, &m_SnowSrv, &m_RawUav, &m_TempUav, &m_SnowUav,
              &m_PressTempSrv, &m_PressTempUav, &m_PressSrv, &m_PressUav, &m_CoarseSrv, &m_CoarseUav } ) {
        if ( *slot == UINT_MAX ) *slot = E.AllocateSrvSlot();
        if ( *slot == UINT_MAX ) return fail( "descriptor allocation" );
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView( m_Height.Get(), &dsv, m_DsvHeap->GetCPUDescriptorHandleForHeapStart() );
    D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
    rtv.Format = DXGI_FORMAT_R8_UNORM;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView( m_Light.Get(), &rtv, m_RtvHeap->GetCPUDescriptorHandleForHeapStart() );
    E.m_CmdList.InvalidateRenderTargets();   // descriptors written in place, see D3D12StateCache.h
    auto srv = [&]( Rhi::Resource* res, DXGI_FORMAT format, UINT slot ) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
        d.Format = format;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView( res, &d, E.GetSrvCpuHandle( slot ) );
    };
    auto uav = [&]( Rhi::Resource* res, DXGI_FORMAT format, UINT slot ) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = format;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView( res, nullptr, &d, E.GetSrvCpuHandle( slot ) );
    };
    srv( m_Height.Get(), DXGI_FORMAT_R32_FLOAT, m_HeightSrv );
    srv( m_Light.Get(), DXGI_FORMAT_R8_UNORM, m_LightSrv );
    srv( m_Raw.Get(), DXGI_FORMAT_R32G32_FLOAT, m_RawSrv );
    srv( m_Temp.Get(), DXGI_FORMAT_R32G32_FLOAT, m_TempSrv );
    srv( m_Snow.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, m_SnowSrv );
    srv( m_PressTemp.Get(), DXGI_FORMAT_R16_FLOAT, m_PressTempSrv );
    srv( m_Press.Get(), DXGI_FORMAT_R16_FLOAT, m_PressSrv );
    uav( m_Raw.Get(), DXGI_FORMAT_R32G32_FLOAT, m_RawUav );
    uav( m_Temp.Get(), DXGI_FORMAT_R32G32_FLOAT, m_TempUav );
    uav( m_Snow.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, m_SnowUav );
    uav( m_PressTemp.Get(), DXGI_FORMAT_R16_FLOAT, m_PressTempUav );
    uav( m_Press.Get(), DXGI_FORMAT_R16_FLOAT, m_PressUav );
    srv( m_Coarse.Get(), DXGI_FORMAT_R16_FLOAT, m_CoarseSrv );
    uav( m_Coarse.Get(), DXGI_FORMAT_R16_FLOAT, m_CoarseUav );
    m_HeightReadable = m_FieldReadable = false;
    m_SelectValid = false;
    m_TexturesFailed = false;
    Logging::Inf( "D3D12 snow geometry: {}x{} height map, {}x{} snow field over {} m.", kHeightN, kHeightN, kFieldN, kFieldN,
        static_cast<int>( kFieldSize / 100.0f ) );
    return true;
}

void D3D12SnowShell::Prepare() {
    m_Active = false;
    m_VisWritten = false;
    static_assert( kFrames == D3D12GraphicsEngine::kBackBufferMax, "a readback slot per frame in flight" );
    if ( !Wanted() || !m_Pipes || !Usable( *m_Pipes ) || !EnsureBuffers() || !EnsureTextures() ) return;
    // Everything Build needs is checked here: the cascades draw the grid once this says so
    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    D3D12VertexBuffer* wvb = wm && wm->GetMeshVertexBuffer() ? D3D12VertexBuffer::From( wm->GetMeshVertexBuffer() ) : nullptr;
    D3D12VertexBuffer* wib = wm && wm->GetMeshIndexBuffer() ? D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() ) : nullptr;
    if ( !wvb || !wib || !wvb->GetResource() || !wib->GetResource() ) return;
    const D3D12GpuWorld::Tables tables = E.m_GpuWorld->GetTables();
    if ( !tables.Meshes || !tables.Clusters || !tables.Materials ) return;
    m_Depth = Engine::GAPI->GetRendererState().RendererSettings.SnowGeometryDepth;
    const DirectX::XMFLOAT3 cam = Engine::GAPI->GetCameraPosition();
    m_Fog[4] = cam.x; m_Fog[5] = cam.y; m_Fog[6] = cam.z;
    m_Fog[3] = 0.0f; m_Fog[7] = 1.0f;
    // Snapped to whole metres (whole field texels), so the field holds still under a moving camera
    m_Origin[0] = std::floor( ( cam.x - kFieldSize * 0.5f ) / kOriginSnap ) * kOriginSnap;
    m_Origin[1] = std::floor( ( cam.z - kFieldSize * 0.5f ) / kOriginSnap ) * kOriginSnap;
    m_HeightTop = std::ceil( ( cam.y + kHeightAbove ) / kTopSnap ) * kTopSnap;
    m_Active = true;
}

void D3D12SnowShell::Build() {
    if ( !m_Active ) return;
    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    D3D12VertexBuffer* wvb = D3D12VertexBuffer::From( wm->GetMeshVertexBuffer() );
    D3D12VertexBuffer* wib = D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() );
    const D3D12GpuWorld::Tables tables = E.m_GpuWorld->GetTables();
    LogOverflow();

    ShellCB cb = {};
    cb.Cam[0] = m_Fog[4]; cb.Cam[1] = m_Fog[5]; cb.Cam[2] = m_Fog[6];
    cb.Depth = m_Depth;
    cb.MeshCount = E.m_GpuWorld->MeshCount();
    cb.Capacity = kCapacity;
    cb.Groups = std::min( kGroups, cb.MeshCount );
    cb.RainIndex = m_RainSlot;
    cb.Origin[0] = m_Origin[0];
    cb.Origin[1] = m_Origin[1];
    cb.HeightTop = m_HeightTop;
    cb.HeightRange = kHeightRange;
    cb.HeightIndex = m_HeightSrv;
    cb.RawUav = m_RawUav; cb.RawSrv = m_RawSrv;
    cb.TempUav = m_TempUav; cb.TempSrv = m_TempSrv;
    cb.SnowUav = m_SnowUav;
    cb.Stats = StatsLog() ? 1u : 0u;
    cb.LightIndex = m_LightSrv;
    cb.PressTempUav = m_PressTempUav; cb.PressTempSrv = m_PressTempSrv;
    cb.PressUav = m_PressUav;
    cb.RainViewProj = m_RainViewProj;
    cb.GridUav = m_GridUav;
    cb.SnowSrv = m_SnowSrv;
    cb.PressSrv = m_PressSrv;
    cb.CoarseUav = m_CoarseUav;
    cb.CoarseSrv = m_CoarseSrv;

    // The triangle selection and the height map only when the field moved or the world changed
    const bool reselect = !m_SelectValid || m_SelectOrigin[0] != m_Origin[0] || m_SelectOrigin[1] != m_Origin[1]
        || m_SelectTop != m_HeightTop || m_SelectMeshes != tables.Meshes || m_SelectMeshCount != cb.MeshCount
        || m_SelectIndices != wib || m_SelectVertices != wvb;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Snow geometry" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "snow build" );
    if ( reselect && !m_InUav ) {
        cmd->TransitionBarriers( {
            { m_Vertices.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { m_Args.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
        } );
        m_InUav = true;
    }
    constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    if ( reselect && m_HeightReadable ) {
        cmd->TransitionBarriers( {
            { m_Height.Get(), kRead, D3D12_RESOURCE_STATE_DEPTH_WRITE },
            { m_Light.Get(), kRead, D3D12_RESOURCE_STATE_RENDER_TARGET },
        } );
        m_HeightReadable = false;
    }
    if ( m_FieldReadable ) {
        cmd->TransitionBarriers( {
            { m_Raw.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { m_Temp.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { m_Snow.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { m_PressTemp.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { m_Press.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
            { m_Coarse.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
        } );
        m_FieldReadable = false;
    }
    auto bindCompute = [&]() {
        cmd->SetComputeRootSignature( m_Pipes->RootSig.Get() );
        cmd->SetComputeRoot32BitConstants( kRpConsts, sizeof( cb ) / 4, &cb, 0 );
        cmd->SetComputeRootConstantBufferView( kRpShadowCb, E.m_ShadowCBGpu[E.m_FrameIndex] );
        cmd->SetComputeRootShaderResourceView( kRpMeshes, tables.Meshes->GetGPUVirtualAddress() );
        cmd->SetComputeRootShaderResourceView( kRpClusters, tables.Clusters->GetGPUVirtualAddress() );
        cmd->SetComputeRootShaderResourceView( kRpMaterials, tables.Materials->GetGPUVirtualAddress() );
        cmd->SetComputeRootShaderResourceView( kRpIndices, wib->GetGpuVirtualAddress() );
        cmd->SetComputeRootShaderResourceView( kRpVertices, wvb->GetGpuVirtualAddress() );
        cmd->SetComputeRootUnorderedAccessView( kRpOut, m_Vertices->GetGPUVirtualAddress() );
        cmd->SetComputeRootUnorderedAccessView( kRpArgs, m_Args->GetGPUVirtualAddress() );
    };

    // 1. The up-facing world triangles over the field
    if ( reselect ) {
        cmd->SetPipelineState( m_Pipes->Reset.Get() );
        bindCompute();
        cmd->Dispatch( 1, 1, 1 );
        cmd->UAVBarrier( m_Args.Get(), D3D12_BARRIER_SYNC_COMPUTE_SHADING );
        cmd->SetPipelineState( m_Pipes->Select.Get() );
        cmd->Dispatch( cb.Groups, 1, 1 );
        cmd->UAVBarrier( m_Args.Get(), D3D12_BARRIER_SYNC_COMPUTE_SHADING );
        cmd->SetPipelineState( m_Pipes->Finalize.Get() );
        cmd->Dispatch( 1, 1, 1 );
        cmd->TransitionBarriers( {
            { m_Vertices.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { m_Args.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT },
        } );

        // 2. Drawn from above into the height map; then the scene's targets go back as the prepass expects them
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_DsvHeap->GetCPUDescriptorHandleForHeapStart();
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
            cmd->OMSetRenderTargets( 1, &rtv, FALSE, &dsv );
            cmd->ClearBoundDepthStencil( m_Height.Get(), dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0 );
            cmd->ClearBoundRenderTargets( { { 0, m_Light.Get(), rtv } } );
            const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( kHeightN ), static_cast<float>( kHeightN ), 0.0f, 1.0f };
            const D3D12_RECT sc = { 0, 0, static_cast<LONG>( kHeightN ), static_cast<LONG>( kHeightN ) };
            cmd->RSSetViewports( 1, &vp );
            cmd->RSSetScissorRects( 1, &sc );
            cmd->SetPipelineState( m_Pipes->Height.Get() );
            cmd->SetGraphicsRootSignature( E.m_Pipelines.World.RootSig.Get() );
            const DirectX::XMFLOAT4X4 viewProj = HeightViewProj( m_Origin, cb.HeightTop );
            cmd->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
            const UINT pull[2] = { m_VertexSlot, 0u };
            cmd->SetGraphicsRoot32BitConstants( E.m_Pipelines.World.PullRootParam, 2, pull, 0 );
            cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            cmd->ExecuteIndirect( m_Pipes->DrawSig.Get(), 1, m_Args.Get(), 0, nullptr, 0 );
            cmd->TransitionBarriers( {
                { m_Height.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, kRead },
                { m_Light.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kRead },
            } );
            m_HeightReadable = true;
            E.BindSceneColorTarget();
            const D3D12_VIEWPORT svp = { 0.0f, 0.0f, static_cast<float>( E.m_Resolution.x ), static_cast<float>( E.m_Resolution.y ), 0.0f, 1.0f };
            const D3D12_RECT ssc = { 0, 0, E.m_Resolution.x, E.m_Resolution.y };
            cmd->RSSetViewports( 1, &svp );
            cmd->RSSetScissorRects( 1, &ssc );
        }
        m_SelectValid = true;
        m_SelectOrigin[0] = m_Origin[0];
        m_SelectOrigin[1] = m_Origin[1];
        m_SelectTop = m_HeightTop;
        m_SelectMeshes = tables.Meshes;
        m_SelectMeshCount = cb.MeshCount;
        m_SelectIndices = wib;
        m_SelectVertices = wvb;
    }

    // 3. The depth field: raw, blurred across, blurred down into (surface, depth). The arguments take its stats.
    cmd->TransitionBarrier( m_Args.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    if ( !reselect && cb.Stats ) {
        // -SNOWFIELDLOG: the field's counters start over (the selection's stay from its last run)
        cmd->SetPipelineState( m_Pipes->ResetStats.Get() );
        bindCompute();
        cmd->Dispatch( 1, 1, 1 );
        cmd->UAVBarrier( m_Args.Get(), D3D12_BARRIER_SYNC_COMPUTE_SHADING );
    }
    const UINT groups = kFieldN / 8;
    cmd->SetPipelineState( m_Pipes->Field.Get() );
    bindCompute();
    cmd->Dispatch( groups, groups, 1 );
    cmd->TransitionBarrier( m_Raw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead );
    cmd->SetPipelineState( m_Pipes->BlurX.Get() );
    cmd->Dispatch( groups, groups, 1 );
    cmd->TransitionBarrier( m_Temp.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead );
    cmd->SetPipelineState( m_Pipes->BlurY.Get() );
    cmd->Dispatch( groups, groups, 1 );
    // 4. Prints and trenches, smoothed, around the camera
    const UINT pressGroups = kPressN / 8;
    cmd->SetPipelineState( m_Pipes->PressX.Get() );
    cmd->Dispatch( pressGroups, pressGroups, 1 );
    cmd->TransitionBarrier( m_PressTemp.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead );
    cmd->SetPipelineState( m_Pipes->PressY.Get() );
    cmd->Dispatch( pressGroups, pressGroups, 1 );
    cmd->SetPipelineState( m_Pipes->Coarse.Get() );
    cmd->Dispatch( kCoarseN / 8, kCoarseN / 8, 1 );
    cmd->TransitionBarriers( {
        { m_Press.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead },
        { m_Coarse.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead },
        { m_Snow.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead },
    } );
    m_FieldReadable = true;
    // 5. The grid's vertices, once for the prepass, the lit pass and the cascades
    if ( !m_GridInUav ) {
        cmd->TransitionBarrier( m_Grid.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        m_GridInUav = true;
    }
    cmd->SetPipelineState( m_Pipes->Grid.Get() );
    cmd->Dispatch( ( kGridRecords + 63u ) / 64u, 1, 1 );
    cmd->TransitionBarriers( {
        { m_Grid.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead },
        { m_Args.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE },
    } );
    m_GridInUav = false;
    if ( m_ReadbackPtr ) {
        cmd->CopyBufferRegion( m_Readback.Get(), E.m_FrameIndex * kArgsBytes, m_Args.Get(), 0, kArgsBytes );
        m_ReadbackPending[E.m_FrameIndex] = true;
    }
    cmd->TransitionBarrier( m_Args.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT );
    m_InUav = false;
}

void D3D12SnowShell::BindGridState( D3D12CmdList& cmd, const DirectX::XMFLOAT4X4* viewProj ) const {
    // With a view: b0 it, b1 the camera, b3 the snow constants (the lit pass has its whole frame state bound instead).
    // b6 names the grid's vertex records (CSGrid).
    if ( viewProj ) {
        cmd->SetGraphicsRootSignature( E.m_Pipelines.World.RootSig.Get() );
        cmd->SetGraphicsRoot32BitConstants( 0, 16, viewProj, 0 );
        cmd->SetGraphicsRoot32BitConstants( kWorldFogParam, 8, m_Fog, 0 );
        cmd->SetGraphicsRootConstantBufferView( kWorldShadowCbParam, E.m_ShadowCBGpu[E.m_FrameIndex] );
    }
    const uint32_t material[5] = { m_GridSrv, 0u, 0u, 0u, 0u };
    cmd->SetGraphicsRoot32BitConstants( kWorldMaterialParam, 5, material, 0 );
    cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
}

void D3D12SnowShell::DrawDepth( const DirectX::XMFLOAT4X4& viewProj, bool gbuf ) {
    if ( !m_Active ) return;
    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Snow geometry prepass" );
    cmd->SetPipelineState( gbuf ? ( E.m_MsaaPhase ? m_Pipes->MsaaVisIds.Get() : m_Pipes->GBuf.Get() ) : E.m_MsaaPhase ? m_Pipes->MsaaDepth.Get() : m_Pipes->Depth.Get() );
    if ( !E.m_MsaaPhase ) m_VisWritten = gbuf && m_Pipes->Vis;
    BindGridState( cmd, &viewProj );
    cmd->DrawInstanced( kGridVertices, 1, 0, 0 );
}

void D3D12SnowShell::DrawCaster( D3D12CmdList& cmd, const DirectX::XMFLOAT4X4& viewProj ) const {
    if ( !m_Active ) return;
    DX_ZONE( cmd.Get(), "Snow geometry" );
    cmd->SetPipelineState( m_Pipes->Caster.Get() );
    BindGridState( cmd, &viewProj );
    cmd->DrawInstanced( kGridVertices, 1, 0, 0 );
}

void D3D12SnowShell::Draw( const DirectX::XMFLOAT4X4& viewProj ) {
    if ( !m_Active || !E.m_FrameOpen ) return;
    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Draw snow geometry" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "snow draw" );
    cmd->SetPipelineState( E.m_MsaaPhase ? m_Pipes->MsaaDraw.Get() : m_Pipes->Draw.Get() );
    E.BindWorldFrameRootState( viewProj );
    BindGridState( cmd, nullptr );
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( E.m_Resolution.x ), static_cast<float>( E.m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, E.m_Resolution.x, E.m_Resolution.y };
    cmd->RSSetViewports( 1, &vp );
    cmd->RSSetScissorRects( 1, &sc );
    cmd->DrawInstanced( kGridVertices, 1, 0, 0 );
}

void D3D12SnowShell::AfterRainMap() {
    m_RainValid = E.m_RainShadowResourcesReady && E.m_RainShadowViewProjValid && E.m_RainShadowInReadState
        && E.m_RainShadowSrvSlot != UINT_MAX;
    m_RainMap = E.m_RainShadowMap.Get();
    m_RainViewProj = E.m_RainShadowViewProj;
    m_RainSlot = E.m_RainShadowSrvSlot;
}
