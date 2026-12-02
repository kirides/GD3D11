#include "../pch.h"
#include "D3D12VisNormals.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12EngineCommon.h"
#include "D3D12GeometryStreams.h"
#include "D3D12GpuScene.h"
#include "D3D12GpuTimers.h"
#include "D3D12GpuWorld.h"
#include "D3D12RootLayout.h"
#include "D3D12ShaderBackend.h"
#include "D3D12VertexBuffer.h"
#include "../GothicAPI.h"

using Microsoft::WRL::ComPtr;

namespace {
    // Root parameters of the normals signature.
    enum : UINT { kRootConsts, kRootMotion, kRootSrv0 };
    constexpr UINT kConstCount = 16;   // VisNormals.hlsl VisNormalsCB
}

bool D3D12VisSources::Gather( D3D12GraphicsEngine& E ) {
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

    // The GPU-written lists rest in a state compute can't read; read them alongside it for the dispatch.
    auto readAlso = [&]( Rhi::Resource* r, D3D12_RESOURCE_STATES rest ) {
        Pre.push_back( { r, rest, rest | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } );
        Post.push_back( { r, rest | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, rest } );
    };
    if ( E.m_GpuWorldActive && E.m_GpuWorld ) {
        const UINT views[2] = { D3D12GpuWorld::kViewMain, D3D12GpuWorld::kViewMainLate };
        for ( UINT i = 0; i < 2; ++i ) {
            if ( !E.m_GpuWorld->Drawable( views[i] ) || !E.m_GpuWorld->Args( views[i] ) ) continue;
            Rhi::Resource* args = E.m_GpuWorld->Args( views[i] );
            readAlso( args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT );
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
        readAlso( E.m_GpuScene->Args(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT );
        Srv[4] = E.m_GpuScene->Args()->GetGPUVirtualAddress();
        Flags |= kScene;
    }
    if ( vobInstances ) Srv[10] = vobInstances->GetGPUVirtualAddress();
    if ( E.m_SkeletalDrawArgs[E.m_FrameIndex] && E.m_SkeletalDrawCount > 0 && E.m_SkinnedPosUv && E.m_SkinnedNrmPrev ) {
        Srv[8] = E.m_SkeletalDrawArgs[E.m_FrameIndex]->GetGPUVirtualAddress();
        Flags |= kSkel;
    }
    if ( E.m_AttachDrawArgs[E.m_FrameIndex] && E.m_AttachDrawCount > 0 && E.m_VobInstanceBuffer[E.m_FrameIndex] ) {
        Srv[9] = E.m_AttachDrawArgs[E.m_FrameIndex]->GetGPUVirtualAddress();
        Srv[11] = E.m_VobInstanceBuffer[E.m_FrameIndex]->GetGPUVirtualAddress();
        Flags |= kAttach;
    }
    return true;
}

bool D3D12VisNormals::EnsurePipeline() {
    if ( m_Pso ) return true;
    if ( m_PipelineFailed ) return false;
    m_PipelineFailed = true;   // until everything below succeeded

    Rhi::Device* device = E.GetRhi();
    D3D12RootLayout layout;
    layout.Reset( "VisNormals" );
    layout.AddConstants( 0, kConstCount, D3D12_SHADER_VISIBILITY_ALL );   // b0 VisNormalsCB
    layout.AddCBV( 1, D3D12_SHADER_VISIBILITY_ALL );                       // b1 MotionCB
    for ( UINT t = 0; t < D3D12VisSources::kCount; ++t ) layout.AddSRV( t, D3D12_SHADER_VISIBILITY_ALL );   // t0..t11
    if ( !layout.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer normals: root signature failed; XeGTAO and SSGI lose their normals." );
        return false;
    }
    ComPtr<ID3DBlob> cs;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisNormals.hlsl", "CSVisNormals", "cs_6_6", cs.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer normals: VisNormals.hlsl failed to compile; XeGTAO and SSGI lose their normals." );
        return false;
    }
    layout.ValidateShaders( { { cs.Get(), "VisNormals.hlsl:CSVisNormals", D3D12_SHADER_VISIBILITY_ALL } } );
    Rhi::ComputePipelineStateDesc desc = {};
    desc.pRootSignature = layout.Get();
    desc.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &desc, m_Pso.ReleaseAndGetAddressOf() ) ) ) return false;
    m_RootSig = layout.RootSig();
    m_PipelineFailed = false;
    return true;
}

void D3D12VisNormals::Dispatch() {
    if ( !E.m_FrameOpen || !E.VisBufferActive() || !E.m_NormalBuffer || E.m_NormalUavSlot == UINT_MAX
        || E.m_VisBufferSrvSlot == UINT_MAX || E.m_DepthSrvSlot == UINT_MAX || !E.m_DepthBuffer ) return;
    // Only for a frame something reads the normals in: XeGTAO at full resolution, SSGI, the normals debug view.
    const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
    const bool gtao = E.IsGtaoEnabled() && rs.AoResolution != AoResolutionScale::Half;
    if ( !gtao && !E.IsSsgiEnabled() && !rs.DebugSettings.TAA.DisplayNormals ) return;
    const D3D12_GPU_VIRTUAL_ADDRESS motionCb = E.GetMotionCbAddress();
    if ( !motionCb || !E.m_GeometryStreams ) return;
    using S = D3D12GeometryStreams::Stream;
    const D3D12GeometryStreams& gs = *E.m_GeometryStreams;
    if ( gs.Slot( S::WorldVB ) == UINT_MAX ) return;
    D3D12VisSources src;
    if ( !src.Gather( E ) || !EnsurePipeline() ) return;

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer normals" );
    TracyD3D12ZoneCGX( cmd.Get(), "Visibility buffer normals" );
    const D3D12GpuTimerScope timer( E.m_GpuTimers.get(), cmd, "normals" );

    // The DSV must be unbound before the depth leaves DEPTH_WRITE (see FillCameraVelocity).
    cmd->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
    E.TransitionSceneDepth( cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
    src.Pre.push_back( { E.m_NormalBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } );
    cmd->TransitionBarriers( src.Pre.data(), static_cast<UINT>( src.Pre.size() ) );

    const uint32_t consts[kConstCount] = {
        E.m_VisBufferSrvSlot, E.m_DepthSrvSlot, E.m_NormalUavSlot,
        static_cast<uint32_t>( E.m_Resolution.x ), static_cast<uint32_t>( E.m_Resolution.y ), src.Flags,
        gs.Slot( S::WorldVB ), gs.Slot( S::VobVB ), gs.Slot( S::VobIB ), gs.Slot( S::AttachVB ), gs.Slot( S::AttachIB ),
        gs.Slot( S::SkelIB ), gs.Slot( S::SkinnedPosUv ), gs.Slot( S::SkinnedNrmPrev ), E.VobInstanceStride(), 0u,
    };
    cmd->SetPipelineState( m_Pso.Get() );
    cmd->SetComputeRootSignature( m_RootSig.Get() );
    cmd->SetComputeRoot32BitConstants( kRootConsts, kConstCount, consts, 0 );
    cmd->SetComputeRootConstantBufferView( kRootMotion, motionCb );
    for ( UINT t = 0; t < D3D12VisSources::kCount; ++t ) cmd->SetComputeRootShaderResourceView( kRootSrv0 + t, src.Srv[t] );
    cmd->Dispatch( ( E.m_Resolution.x + 7 ) / 8, ( E.m_Resolution.y + 7 ) / 8, 1 );

    // Back where XeGTAO, SSGI and FillCameraVelocity expect the normals between prepass and frame end.
    src.Post.push_back( { E.m_NormalBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET } );
    cmd->TransitionBarriers( src.Post.data(), static_cast<UINT>( src.Post.size() ) );
    E.BindSceneColorTarget();
}
