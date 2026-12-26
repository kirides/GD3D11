#include "../pch.h"
#include "D3D12VisOutline.h"
#include "D3D12VisGBuffer.h"
#include "D3D12VisPick.h"
#include "D3D12GpuScene.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12EngineCommon.h"
#include "D3D12RootLayout.h"
#include "D3D12ShaderBackend.h"
#include "../GothicAPI.h"
#include "../zCVob.h"
#include "../Shaders/include/PackedSize.h"

using Microsoft::WRL::ComPtr;

namespace {
    // The editor sets the highlight every frame it is open; half a second without and the outline goes.
    constexpr ULONGLONG kHighlightTimeoutMs = 500;
    constexpr UINT kConstCount = 6;   // VisOutline.hlsl VisOutlineCB
    enum : UINT { kCsConsts, kCsSrv0 };   // t0..t11 the visibility-buffer sources, t12 the entries
    constexpr uint32_t kKindWorld = 1, kKindVob = 2, kKindSkel = 3;
}

D3D12VisOutline::Target D3D12VisOutline::Take( const EditorHighlight::Item& item ) {
    Target t;
    if ( auto* world = dynamic_cast<WorldMeshInfo*>( item.WorldMesh ) ) {
        if ( world->VertexCount ) {
            t.Kind = kKindWorld;
            t.WorldLo = world->BaseVertexLocation;
            t.WorldHi = world->BaseVertexLocation + world->VertexCount;
        }
    } else if ( item.Vob && item.Vob->Vob ) {
        t.Kind = kKindVob;
        const DirectX::XMFLOAT3 p = item.Vob->Vob->GetPositionWorld();
        t.VobPos[0] = p.x;
        t.VobPos[1] = p.y;
        t.VobPos[2] = p.z;
    } else if ( item.SkeletalVob && item.SkeletalVob->Vob ) {
        t.Kind = kKindSkel;
        t.Skel = item.SkeletalVob;
        t.SkelVob = item.SkeletalVob->Vob;
    }
    return t;
}

bool D3D12VisOutline::SetHighlight( const EditorHighlight& h ) {
    if ( !E.m_VisBuffer || m_Failed ) return false;
    m_Targets[0] = Take( h.Selected );
    m_Targets[1] = Take( h.Hovered );
    m_HighlightTime = GetTickCount64();
    return true;
}

bool D3D12VisOutline::Active() const {
    return m_HighlightTime && GetTickCount64() - m_HighlightTime <= kHighlightTimeoutMs
        && ( m_Targets[0].Kind || m_Targets[1].Kind );
}

void D3D12VisOutline::BeginFrame() {
    m_Ready = false;
    // Skinned meshes are named through the commands the pick records.
    if ( Active() && E.m_VisPick && ( m_Targets[0].Kind == kKindSkel || m_Targets[1].Kind == kKindSkel ) )
        E.m_VisPick->KeepRecording();
}

void D3D12VisOutline::Fill( Entry& e, const Target& t ) const {
    e = Entry{};
    e.Kind = t.Kind;
    e.WorldLo = t.WorldLo;
    e.WorldHi = t.WorldHi;
    if ( t.Kind == kKindVob ) {
        memcpy( e.Pos[0], t.VobPos, sizeof( t.VobPos ) );
        e.PosCount = 1;
    }
    if ( t.Kind != kKindSkel ) return;

    // A still MOB drawn from the GPU scene's snapshots: its node meshes, by where they sit.
    if ( E.m_GpuSceneActive && E.m_GpuScene ) {
        static std::vector<DirectX::XMFLOAT3> nodes;
        E.m_GpuScene->MobNodePositions( t.Skel, nodes );
        for ( const auto& p : nodes ) {
            if ( e.PosCount >= kMaxPos ) break;
            e.Pos[e.PosCount][0] = p.x;
            e.Pos[e.PosCount][1] = p.y;
            e.Pos[e.PosCount][2] = p.z;
            ++e.PosCount;
        }
    }
    if ( !E.m_VisPick || !E.m_VisPick->Recording() ) return;

    // The model's own commands (one per sub-mesh), and its attachments' instances (armour, head, weapons).
    const auto& skel = E.m_VisPick->FrameSkeletal();
    for ( size_t i = 0; i < skel.size() && e.SkelCount < kMaxList; ++i )
        if ( skel[i].Vob == t.Skel ) e.Skel[e.SkelCount++] = static_cast<uint32_t>( i );
    const auto& attach = E.m_VisPick->FrameAttach();
    const auto& owners = E.m_VisPick->FrameAttachOwners();
    for ( size_t i = 0; i < attach.size() && e.AttachCount < kMaxList; ++i ) {
        for ( uint32_t k = 0; k < attach[i].OwnerCount && e.AttachCount < kMaxList; ++k ) {
            if ( owners[attach[i].OwnerFirst + k] == t.SkelVob )
                e.Attach[e.AttachCount++] = ( static_cast<uint32_t>( i ) << 16 ) | k;
        }
    }
}

bool D3D12VisOutline::EnsurePipelines() {
    if ( m_CsPso && m_PsPso && m_PsFormat == E.m_Pipelines.DisplayFormat ) return true;
    if ( m_Failed ) return false;
    m_Failed = true;   // until everything below succeeded
    Rhi::Device* device = E.GetRhi();

    if ( !m_CsPso ) {
        D3D12RootLayout layout;
        layout.Reset( "VisOutline" );
        layout.AddConstants( 0, kConstCount, D3D12_SHADER_VISIBILITY_ALL );   // b0 VisOutlineCB
        for ( UINT t = 0; t <= D3D12VisSources::kCount; ++t ) layout.AddSRV( t, D3D12_SHADER_VISIBILITY_ALL );   // t0..t12
        if ( !layout.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
            Logging::Wrn( "D3D12 editor outline: root signature failed; the editor draws its line overlays instead." );
            return false;
        }
        ComPtr<ID3DBlob> cs;
        if ( !E.m_ShaderBackend.CompileFromFile( "VisOutline.hlsl", "CSVisOutline", "cs_6_6", cs.GetAddressOf() ) ) {
            Logging::Wrn( "D3D12 editor outline: VisOutline.hlsl failed to compile; the editor draws its line overlays instead." );
            return false;
        }
        layout.ValidateShaders( { { cs.Get(), "VisOutline.hlsl:CSVisOutline", D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc desc = {};
        desc.pRootSignature = layout.Get();
        desc.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &desc, m_CsPso.ReleaseAndGetAddressOf() ) ) ) return false;
        m_CsRootSig = layout.RootSig();

        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = sizeof( Entry ) * 2;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for ( auto& buf : m_Entries ) {
            if ( FAILED( device->CreateResource( device->GetCaps().MappedReadHeap(), &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                    buf.ReleaseAndGetAddressOf() ) ) ) { m_CsPso.Reset(); return false; }
            buf->SetName( L"VisOutlineEntries" );
        }
    }

    if ( !m_Vs || !m_Ps ) {
        if ( !E.m_ShaderBackend.CompileFromFile( "VisOutline.hlsl", "VSFullscreen", "vs_6_6", m_Vs.ReleaseAndGetAddressOf() )
            || !E.m_ShaderBackend.CompileFromFile( "VisOutline.hlsl", "PSOutline", "ps_6_6", m_Ps.ReleaseAndGetAddressOf() ) ) {
            Logging::Wrn( "D3D12 editor outline: VisOutline.hlsl failed to compile; the editor draws its line overlays instead." );
            return false;
        }
    }
    if ( !m_PsRootSig ) {
        D3D12RootLayout layout;
        layout.Reset( "VisOutlineDraw" );
        layout.AddConstants( 0, kConstCount, D3D12_SHADER_VISIBILITY_PIXEL );   // b0 VisOutlineCB
        if ( !layout.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                                  | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
            return false;
        layout.ValidateShaders( {
            { m_Vs.Get(), "VisOutline.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
            { m_Ps.Get(), "VisOutline.hlsl:PSOutline", D3D12_SHADER_VISIBILITY_PIXEL },
        } );
        m_PsRootSig = layout.RootSig();
    }

    // The display format changes with HDR output, so the PSO follows it.
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = m_PsRootSig.Get();
    pso.VS = { m_Vs->GetBufferPointer(), m_Vs->GetBufferSize() };
    pso.PS = { m_Ps->GetBufferPointer(), m_Ps->GetBufferSize() };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = E.m_Pipelines.DisplayFormat;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    auto& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ZERO;
    rt.DestBlendAlpha = D3D12_BLEND_ONE;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    m_OldPsPso = std::move( m_PsPso );   // a frame in flight may still draw with it; the next swap lets it go
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, m_PsPso.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12 editor outline: pipeline creation failed; the editor draws its line overlays instead." );
        return false;
    }
    m_PsFormat = E.m_Pipelines.DisplayFormat;
    m_Failed = false;
    return true;
}

bool D3D12VisOutline::EnsureTarget() {
    const UINT w = static_cast<UINT>( E.m_Resolution.x ), h = static_cast<UINT>( E.m_Resolution.y );
    if ( m_Ids && m_Width == w && m_Height == h ) return true;
    if ( m_IdsSrv == UINT_MAX ) m_IdsSrv = E.AllocateSrvSlot();
    if ( m_IdsUav == UINT_MAX ) m_IdsUav = E.AllocateSrvSlot();
    if ( m_IdsSrv == UINT_MAX || m_IdsUav == UINT_MAX || !w || !h ) return false;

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
        Logging::Wrn( "D3D12 editor outline: failed to create its ID target ({}x{}).", w, h );
        return false;
    }
    ids->SetName( L"VisOutlineIds(R32U)" );
    if ( m_Ids ) E.QueueResourceForRelease( std::move( m_Ids ) );   // a frame in flight may still read it
    m_Ids = ids;
    m_Width = w;
    m_Height = h;
    m_IdsInPixel = false;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    E.GetRhi()->CreateShaderResourceView( m_Ids.Get(), &srv, E.GetSrvCpuHandle( m_IdsSrv ) );
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    E.GetRhi()->CreateUnorderedAccessView( m_Ids.Get(), nullptr, &uav, E.GetSrvCpuHandle( m_IdsUav ) );
    return true;
}

void D3D12VisOutline::Dispatch() {
    m_Ready = false;
    if ( !Active() || !E.m_FrameOpen || !E.VisBufferActive() || E.m_VisBufferSrvSlot == UINT_MAX
        || !E.m_VisBufferReadable ) return;
    D3D12VisSources src;
    if ( !src.Gather( E ) || !EnsurePipelines() || !EnsureTarget() ) return;

    Rhi::Resource* entries = m_Entries[E.m_FrameIndex % m_Entries.size()].Get();
    void* mapped = nullptr;
    const D3D12_RANGE none = { 0, 0 };
    if ( FAILED( entries->Map( 0, &none, &mapped ) ) || !mapped ) return;
    Entry e[2];
    Fill( e[0], m_Targets[0] );
    Fill( e[1], m_Targets[1] );
    memcpy( mapped, e, sizeof( e ) );
    entries->Unmap( 0, nullptr );

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Editor outline IDs" );
    if ( m_IdsInPixel )
        src.Pre.push_back( { m_Ids.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } );
    if ( !src.Pre.empty() ) cmd->TransitionBarriers( src.Pre.data(), static_cast<UINT>( src.Pre.size() ) );

    const uint32_t consts[kConstCount] = { E.m_VisBufferSrvSlot, m_IdsUav, PackSize( m_Width, m_Height ), src.Flags,
        E.VobInstanceStride(), 0u };
    cmd->SetPipelineState( m_CsPso.Get() );
    cmd->SetComputeRootSignature( m_CsRootSig.Get() );
    cmd->SetComputeRoot32BitConstants( kCsConsts, kConstCount, consts, 0 );
    for ( UINT t = 0; t < D3D12VisSources::kCount; ++t ) cmd->SetComputeRootShaderResourceView( kCsSrv0 + t, src.Srv[t] );
    cmd->SetComputeRootShaderResourceView( kCsSrv0 + D3D12VisSources::kCount, entries->GetGPUVirtualAddress() );
    cmd->Dispatch( ( m_Width + 7 ) / 8, ( m_Height + 7 ) / 8, 1 );

    src.Post.push_back( { m_Ids.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } );
    cmd->TransitionBarriers( src.Post.data(), static_cast<UINT>( src.Post.size() ) );
    m_IdsInPixel = true;
    m_Ready = true;
}

void D3D12VisOutline::DrawOverlay() {
    if ( !m_Ready || !E.m_FrameOpen || !m_PsPso || m_PsFormat != E.m_Pipelines.DisplayFormat ) return;
    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Editor outline" );
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = E.GetDisplayRtv();
    cmd->OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
    const INT2 bb = E.m_BackbufferResolution;
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( bb.x ), static_cast<float>( bb.y ), 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, bb.x, bb.y };
    cmd->RSSetViewports( 1, &vp );
    cmd->RSSetScissorRects( 1, &sc );
    const uint32_t consts[kConstCount] = { 0u, m_IdsSrv, PackSize( m_Width, m_Height ), 0u, 0u,
        PackSize( static_cast<uint32_t>( bb.x ), static_cast<uint32_t>( bb.y ) ) };
    cmd->SetPipelineState( m_PsPso.Get() );
    cmd->SetGraphicsRootSignature( m_PsRootSig.Get() );
    cmd->SetGraphicsRoot32BitConstants( 0, kConstCount, consts, 0 );
    cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    cmd->IASetVertexBuffers( 0, 0, nullptr );
    cmd->IASetIndexBuffer( nullptr );
    cmd->DrawInstanced( 3, 1, 0, 0 );
    m_Ready = false;
}
