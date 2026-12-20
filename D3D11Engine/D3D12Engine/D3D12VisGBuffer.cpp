#include "../pch.h"
#include "D3D12VisGBuffer.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12EngineCommon.h"
#include "D3D12GeometryStreams.h"
#include "D3D12GpuScene.h"
#include "D3D12GpuTimers.h"
#include "D3D12GpuWorld.h"
#include "D3D12RootLayout.h"
#include "D3D12SnowShell.h"
#include "D3D12ShaderBackend.h"
#include "D3D12VertexBuffer.h"
#include "../GothicAPI.h"
#include "../Shaders/include/PackedSize.h"

using Microsoft::WRL::ComPtr;

namespace {
    // Root parameters of the G-buffer signature.
    enum : UINT { kRootConsts, kRootMotion, kRootWind, kRootSrv0 };
    constexpr UINT kConstCount = 17;   // VisGBuffer.hlsl VisGBufferCB
    constexpr UINT kWindCount = sizeof( VS_ExConstantBuffer_Wind ) / 4;   // VisGBuffer.hlsl WindCB
    static_assert( kWindCount == 12, "VisGBuffer.hlsl WindCB is VS_ExConstantBuffer_Wind" );
    // VisGBufferCB::Flags above the VIS_SRC_* bits: what this dispatch writes.
    constexpr uint32_t kWriteNormals = 1u << 8, kWriteVelocity = 1u << 9, kWriteDebug = 1u << 10, kDebugTriangles = 1u << 11;
}

bool D3D12VisSources::Gather( D3D12GraphicsEngine& E, D3D12_RESOURCE_STATES read ) {
    Pre.clear();
    Post.clear();
    Flags = 0;
    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    D3D12VertexBuffer* wib = wm && wm->GetMeshIndexBuffer() ? D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() ) : nullptr;
    Rhi::Resource* worldArgs = E.m_WorldDrawArgs[E.m_FrameIndex].Get();
    if ( !wib || !wib->GetResource() || !worldArgs ) return false;

    // Every list stands in for the ones this frame did not draw from, so each root SRV is valid; their bits stay clear.
    const D3D12_GPU_VIRTUAL_ADDRESS fallback = worldArgs->GetGPUVirtualAddress();
    for ( D3D12_GPU_VIRTUAL_ADDRESS& a : Srv ) a = fallback;
    Srv[5] = Srv[6] = Srv[7] = wib->GetGpuVirtualAddress();

    // The GPU-written lists rest in a state a shader can't read; read them alongside it for the pass.
    auto readAlso = [&]( Rhi::Resource* r, D3D12_RESOURCE_STATES rest ) {
        Pre.push_back( { r, rest, rest | read } );
        Post.push_back( { r, rest | read, rest } );
    };
    if ( E.m_GpuWorldActive && E.m_GpuWorld ) {
        const UINT views[2] = { D3D12GpuWorld::kViewMain, D3D12GpuWorld::kViewMainLate };
        for ( UINT i = 0; i < 2; ++i ) {
            if ( !E.m_GpuWorld->Drawable( views[i] ) || !E.m_GpuWorld->Args( views[i] ) ) continue;
            Rhi::Resource* args = E.m_GpuWorld->Args( views[i] );
            readAlso( args, D3D12GpuWorld::kArgsRestState );
            Srv[1 + i] = args->GetGPUVirtualAddress();
            if ( Rhi::Resource* compact = E.m_GpuWorld->CompactIndices( views[i] ) ) {
                readAlso( compact, D3D12_RESOURCE_STATE_INDEX_BUFFER );
                Srv[6 + i] = compact->GetGPUVirtualAddress();
            }
            Flags |= i == 0 ? kEarly : kLate;
        }
    }
    // The UPLOAD rings (CPU VOB, skeletal and attachment lists, the instance ring) are GENERIC_READ already. The
    // CPU VOB ring and its GPU-culled copy agree on everything read here; only the instance counts differ.
    Rhi::Resource* vobInstances = E.GetVobInstanceBufferForDraws();   // kVobInstanceRead when compacted
    if ( E.m_VobDrawArgs[E.m_FrameIndex] && E.m_VobDrawCount > 0 && vobInstances ) {
        Srv[3] = E.m_VobDrawArgs[E.m_FrameIndex]->GetGPUVirtualAddress();
        Flags |= kVobs;
    }
    if ( E.m_GpuSceneActive && E.m_GpuScene && E.m_GpuScene->ArgsDrawable && E.m_GpuScene->Args() && vobInstances ) {
        readAlso( E.m_GpuScene->Args(), D3D12GraphicsEngine::kVobArgsRestState );
        Srv[4] = E.m_GpuScene->Args()->GetGPUVirtualAddress();
        Flags |= kScene;
    }
    if ( vobInstances ) Srv[10] = vobInstances->GetGPUVirtualAddress();
    // The compacted instances rest where the VOB vertex shaders read them, which covers compute but not a pixel shader.
    if ( vobInstances && vobInstances != E.m_VobInstanceBuffer[E.m_FrameIndex].Get()
        && ( read & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) )
        readAlso( vobInstances, D3D12GraphicsEngine::kVobInstanceRead );
    if ( E.m_SkeletalDrawArgs[E.m_FrameIndex] && E.m_SkeletalDrawCount > 0 && E.m_SkinnedPosUv && E.m_SkinnedNrmPrev ) {
        Srv[8] = E.m_SkeletalDrawArgs[E.m_FrameIndex]->GetGPUVirtualAddress();
        Flags |= kSkel;
        // The posed streams, likewise: where the skeletal vertex shaders and compute read them.
        if ( read & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ) {
            readAlso( E.m_SkinnedPosUv.Get(), D3D12GraphicsEngine::kSkinnedRead );
            readAlso( E.m_SkinnedNrmPrev.Get(), D3D12GraphicsEngine::kSkinnedRead );
        }
    }
    if ( E.m_AttachDrawArgs[E.m_FrameIndex] && E.m_AttachDrawCount > 0 && E.m_VobInstanceBuffer[E.m_FrameIndex] ) {
        Srv[9] = E.m_AttachDrawArgs[E.m_FrameIndex]->GetGPUVirtualAddress();
        Srv[11] = E.m_VobInstanceBuffer[E.m_FrameIndex]->GetGPUVirtualAddress();
        Flags |= kAttach;
    }
    return true;
}

bool D3D12VisGBuffer::EnsurePipeline() {
    if ( m_Pso ) return true;
    if ( m_PipelineFailed ) return false;
    m_PipelineFailed = true;   // until everything below succeeded

    Rhi::Device* device = E.GetRhi();
    D3D12RootLayout layout;
    layout.Reset( "VisGBuffer" );
    layout.AddConstants( 0, kConstCount, D3D12_SHADER_VISIBILITY_ALL );   // b0 VisGBufferCB
    layout.AddCBV( 1, D3D12_SHADER_VISIBILITY_ALL );                       // b1 MotionCB
    layout.AddConstants( 4, kWindCount, D3D12_SHADER_VISIBILITY_ALL );     // b4 WindCB
    for ( UINT t = 0; t < D3D12VisSources::kCount; ++t ) layout.AddSRV( t, D3D12_SHADER_VISIBILITY_ALL );   // t0..t11
    if ( !layout.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer G-buffer: root signature failed; no normals, and moving objects get the camera's velocity." );
        return false;
    }
    ComPtr<ID3DBlob> cs;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisGBuffer.hlsl", "CSVisGBuffer", "cs_6_6", cs.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer G-buffer: VisGBuffer.hlsl failed to compile; no normals, and moving objects get the camera's velocity." );
        return false;
    }
    layout.ValidateShaders( { { cs.Get(), "VisGBuffer.hlsl:CSVisGBuffer", D3D12_SHADER_VISIBILITY_ALL } } );
    Rhi::ComputePipelineStateDesc desc = {};
    desc.pRootSignature = layout.Get();
    desc.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &desc, m_Pso.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12 visibility-buffer G-buffer: pipeline creation failed; no normals, and moving objects get the camera's velocity." );
        return false;
    }
    m_RootSig = layout.RootSig();
    m_PipelineFailed = false;
    return true;
}

bool D3D12VisGBuffer::EnsureDebugIds() {
    const UINT w = static_cast<UINT>( E.m_Resolution.x ), h = static_cast<UINT>( E.m_Resolution.y );
    if ( m_DebugIds && m_DebugWidth == w && m_DebugHeight == h ) return true;
    if ( m_DebugSrv == UINT_MAX ) m_DebugSrv = E.AllocateSrvSlot();
    if ( m_DebugUav == UINT_MAX ) m_DebugUav = E.AllocateSrvSlot();
    if ( m_DebugSrv == UINT_MAX || m_DebugUav == UINT_MAX || !w || !h ) return false;

    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = w;
    dd.Height = h;
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = DXGI_FORMAT_R32_UINT;
    dd.SampleDesc.Count = 1;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<Rhi::Resource> ids;
    if ( FAILED( E.m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            ids.GetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12 visibility-buffer debug view: failed to create its ID target ({}x{}).", w, h );
        return false;
    }
    ids->SetName( L"VisDebugIds(R32U)" );
    if ( m_DebugIds ) E.QueueResourceForRelease( std::move( m_DebugIds ) );   // a frame in flight may still read it
    m_DebugIds = ids;
    m_DebugWidth = w;
    m_DebugHeight = h;
    m_DebugInPixel = false;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    E.GetRhi()->CreateShaderResourceView( m_DebugIds.Get(), &srv, E.GetSrvCpuHandle( m_DebugSrv ) );
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    E.GetRhi()->CreateUnorderedAccessView( m_DebugIds.Get(), nullptr, &uav, E.GetSrvCpuHandle( m_DebugUav ) );
    return true;
}

void D3D12VisGBuffer::Dispatch() {
    m_DebugReady = false;
    if ( !E.m_FrameOpen || !E.VisBufferActive() || !E.m_NormalBuffer || E.m_NormalUavSlot == UINT_MAX
        || !E.m_VelocityBuffer || E.m_VelocityUavSlot == UINT_MAX
        || E.m_VisBufferSrvSlot == UINT_MAX || !E.m_VisBufferReadable || E.m_DepthSrvSlot == UINT_MAX || !E.m_DepthBuffer ) return;
    // The velocity on every frame (the prepass wrote none); the normals only for a frame something reads them in:
    // XeGTAO at full resolution, SSGI, the normals debug view.
    const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
    const bool gtao = E.IsGtaoEnabled() && rs.AoResolution != AoResolutionScale::Half;
    const bool normals = gtao || E.IsSsgiEnabled() || rs.DebugSettings.TAA.DisplayNormals;
    // [Debug] Display Visibility Buffer: 1 by draw, 2 by triangle (3, by kind, reads the keys themselves).
    const int debugMode = rs.DebugSettings.TAA.DisplayVisBuffer;
    const D3D12_GPU_VIRTUAL_ADDRESS motionCb = E.GetMotionCbAddress();
    if ( !motionCb || !E.m_GeometryStreams ) return;
    using S = D3D12GeometryStreams::Stream;
    const D3D12GeometryStreams& gs = *E.m_GeometryStreams;
    if ( gs.Slot( S::WorldVB ) == UINT_MAX ) return;
    D3D12VisSources src;
    if ( !src.Gather( E ) || !EnsurePipeline() ) return;
    const bool debug = ( debugMode == 1 || debugMode == 2 ) && EnsureDebugIds();

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer G-buffer" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer G-buffer" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "visgbuffer" );

    // The DSV must be unbound before the depth leaves DEPTH_WRITE (see FillCameraVelocity).
    cmd->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
    E.TransitionSceneDepth( cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
    src.Pre.push_back( { E.m_VelocityBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } );
    if ( normals )
        src.Pre.push_back( { E.m_NormalBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } );
    if ( debug && m_DebugInPixel )
        src.Pre.push_back( { m_DebugIds.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } );
    cmd->TransitionBarriers( src.Pre.data(), static_cast<UINT>( src.Pre.size() ) );

    const uint32_t flags = src.Flags | kWriteVelocity | ( normals ? kWriteNormals : 0u )
        | ( debug ? kWriteDebug | ( debugMode == 2 ? kDebugTriangles : 0u ) : 0u );
    const uint32_t consts[kConstCount] = {
        E.m_VisBufferSrvSlot, E.m_DepthSrvSlot, E.m_NormalUavSlot,
        PackSize( static_cast<uint32_t>( E.m_Resolution.x ), static_cast<uint32_t>( E.m_Resolution.y ) ), flags,
        gs.Slot( S::WorldVB ), gs.Slot( S::VobVB ), gs.Slot( S::VobIB ), gs.Slot( S::AttachVB ), gs.Slot( S::AttachIB ),
        gs.Slot( S::SkelIB ), gs.Slot( S::SkinnedPosUv ), gs.Slot( S::SkinnedNrmPrev ), E.VobInstanceStride(),
        E.m_VelocityUavSlot, debug ? m_DebugUav : 0u,
        E.m_SnowShell && E.m_SnowShell->WroteVis() ? E.m_SnowShell->GridSrv() : UINT_MAX,
    };
    cmd->SetPipelineState( m_Pso.Get() );
    cmd->SetComputeRootSignature( m_RootSig.Get() );
    cmd->SetComputeRoot32BitConstants( kRootConsts, kConstCount, consts, 0 );
    cmd->SetComputeRootConstantBufferView( kRootMotion, motionCb );
    // The frame's wind clocks, direction and player position; the per-visual heights come from each command.
    cmd->SetComputeRoot32BitConstants( kRootWind, kWindCount, &E.m_WindBuffer, 0 );
    for ( UINT t = 0; t < D3D12VisSources::kCount; ++t ) cmd->SetComputeRootShaderResourceView( kRootSrv0 + t, src.Srv[t] );
    cmd->Dispatch( ( E.m_Resolution.x + 7 ) / 8, ( E.m_Resolution.y + 7 ) / 8, 1 );

    // Back where XeGTAO, SSGI and FillCameraVelocity expect them between prepass and frame end.
    src.Post.push_back( { E.m_VelocityBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET } );
    if ( normals )
        src.Post.push_back( { E.m_NormalBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET } );
    if ( debug ) {   // the debug overlay reads them at the end of the frame
        src.Post.push_back( { m_DebugIds.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } );
        m_DebugInPixel = true;
        m_DebugReady = true;
    }
    cmd->TransitionBarriers( src.Post.data(), static_cast<UINT>( src.Post.size() ) );
    E.BindSceneColorTarget();
}
