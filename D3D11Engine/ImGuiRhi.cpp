#include "pch.h"
#include "ImGuiRhi.h"
#include "D3D12Engine/D3D12GraphicsEngine.h"
#include "D3D12Engine/D3D12ShaderBackend.h"
#include "RHI/RhiCmdList.h"
#include <imgui.h>

using Microsoft::WRL::ComPtr;

namespace {
    // Markers the draw loop compares against. The bodies differ so the linker can't fold them into one address.
    int g_Marker = 0;
    void ResetRenderState( const ImDrawList*, const ImDrawCmd* ) { g_Marker = 1; }
    void SetSamplerLinear( const ImDrawList*, const ImDrawCmd* ) { g_Marker = 2; }
    void SetSamplerNearest( const ImDrawList*, const ImDrawCmd* ) { g_Marker = 3; }

    D3D12_RESOURCE_DESC BufferDesc( UINT bytes ) {
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return desc;
    }
}

bool ImGuiRhi::Init( D3D12GraphicsEngine* engine, Rhi::Device* device, UINT framesInFlight, DXGI_FORMAT rtvFormat ) {
    m_Engine = engine;
    m_Device = device;
    m_Frames.resize( framesInFlight );

    D3D12ShaderBackend shaders;
    ComPtr<ID3DBlob> vs, ps;
    if ( !shaders.CompileFromFile( "ImGui.hlsl", "VSMain", "vs_6_6", vs.GetAddressOf() )
        || !shaders.CompileFromFile( "ImGui.hlsl", "PSMain", "ps_6_6", ps.GetAddressOf() ) ) {
        Logging::Err( "ImGui: its shaders did not compile; the settings overlay is unavailable." );
        return false;
    }

    const D3D12_INPUT_ELEMENT_DESC elements[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0, static_cast<UINT>( offsetof( ImDrawVert, pos ) ), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0, static_cast<UINT>( offsetof( ImDrawVert, uv ) ),  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, static_cast<UINT>( offsetof( ImDrawVert, col ) ), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pso.InputLayout = { elements, _countof( elements ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = rtvFormat;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    for ( UINT i = 0; i < 2; ++i ) {
        D3D12RootLayout& rs = m_Layouts[i];
        rs.Reset( i ? "ImGui nearest" : "ImGui" );
        rs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_VERTEX );
        rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );
        rs.AddStaticSampler( i ? D3D12RootLayout::SamplerPoint( 0, D3D12_SHADER_VISIBILITY_PIXEL ) : D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );
        pso.pRootSignature = rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) ? rs.Get() : nullptr;
        if ( !pso.pRootSignature || FAILED( device->CreateGraphicsPipelineState( &pso, m_Pipelines[i].ReleaseAndGetAddressOf() ) ) ) {
            Logging::Err( "ImGui: no pipeline; the settings overlay is unavailable." );
            return false;
        }
    }

    ImGuiIO& io = ImGui::GetIO();
    io.BackendRendererName = "gd3d11_rhi";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
    ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
    platform.DrawCallback_ResetRenderState = ResetRenderState;
    platform.DrawCallback_SetSamplerLinear = SetSamplerLinear;
    platform.DrawCallback_SetSamplerNearest = SetSamplerNearest;
    return true;
}

void ImGuiRhi::Shutdown() {
    for ( ImTextureData* tex : ImGui::GetPlatformIO().Textures )
        if ( tex->RefCount == 1 ) DestroyTexture( tex );
    ImGuiIO& io = ImGui::GetIO();
    io.BackendRendererName = nullptr;
    io.BackendFlags &= ~( ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures );
    ImGui::GetPlatformIO().ClearRendererHandlers();
    m_Frames.clear();
}

bool ImGuiRhi::Reserve( Buffer& buffer, UINT bytes, UINT extra, D3D12_HEAP_TYPE heap ) {
    if ( bytes <= buffer.Bytes ) return true;
    buffer = {};   // this frame slot's last use has retired
    const D3D12_RESOURCE_DESC desc = BufferDesc( bytes + extra );
    const D3D12_RANGE none = {};
    void* mapped = nullptr;
    if ( FAILED( m_Device->CreateResource( heap, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, buffer.Resource.GetAddressOf() ) )
        || FAILED( buffer.Resource->Map( 0, &none, &mapped ) ) ) {
        buffer = {};
        return false;
    }
    buffer.Mapped = static_cast<uint8_t*>( mapped );
    buffer.Bytes = bytes + extra;
    return true;
}

void ImGuiRhi::DestroyTexture( ImTextureData* tex ) {
    if ( Texture* own = static_cast<Texture*>( tex->BackendUserData ) ) {
        m_Engine->FreeSrvSlot( own->Slot );
        delete own;
        tex->SetTexID( ImTextureID_Invalid );
        tex->BackendUserData = nullptr;
    }
    tex->SetStatus( ImTextureStatus_Destroyed );
}

void ImGuiRhi::UploadTextures( ImDrawData* drawData, Rhi::CmdList& cmd, Frame& frame ) {
    if ( !drawData->Textures ) return;
    constexpr UINT kPitchMask = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1, kOffsetMask = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1;
    const auto rectOf = []( const ImTextureData* tex ) {
        return tex->Status == ImTextureStatus_WantCreate ? ImTextureRect{ 0, 0, static_cast<unsigned short>( tex->Width ), static_cast<unsigned short>( tex->Height ) } : tex->UpdateRect;
    };
    const auto wantsData = []( const ImTextureData* tex ) { return tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates; };
    UINT bytes = 0;
    for ( const ImTextureData* tex : *drawData->Textures )
        if ( wantsData( tex ) ) {
            const ImTextureRect r = rectOf( tex );
            bytes += ( ( ( r.w * 4u + kPitchMask ) & ~kPitchMask ) * r.h + kOffsetMask ) & ~kOffsetMask;
        }
    if ( bytes && !Reserve( frame.Texels, bytes, 0, D3D12_HEAP_TYPE_UPLOAD ) ) return;   // stays wanted: tried again next frame

    UINT offset = 0;
    for ( ImTextureData* tex : *drawData->Textures ) {
        if ( tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames >= static_cast<int>( m_Frames.size() ) ) DestroyTexture( tex );
        if ( !wantsData( tex ) ) continue;
        const ImTextureRect r = rectOf( tex );
        const UINT pitch = ( r.w * 4u + kPitchMask ) & ~kPitchMask;
        Texture* own = static_cast<Texture*>( tex->BackendUserData );
        const bool fresh = !own;
        if ( fresh ) {
            D3D12_RESOURCE_DESC desc = {};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = tex->Width;
            desc.Height = tex->Height;
            desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            ComPtr<Rhi::Resource> resource;
            if ( FAILED( m_Device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, resource.GetAddressOf(),
                Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) return;
            const UINT slot = m_Engine->AllocateSrvSlot();
            if ( slot == UINT_MAX ) return;
            resource->SetName( L"ImGui texture" );
            m_Device->CreateShaderResourceView( resource.Get(), nullptr, m_Engine->GetSrvCpuHandle( slot ) );
            own = new Texture{ std::move( resource ), slot };
            tex->BackendUserData = own;
            tex->SetTexID( static_cast<ImTextureID>( m_Engine->GetSrvGpuHandle( slot ).ptr ) );
        }
        for ( UINT y = 0; y < r.h; ++y ) memcpy( frame.Texels.Mapped + offset + y * pitch, tex->GetPixelsAt( r.x, r.y + y ), r.w * 4u );

        if ( !fresh ) cmd->TransitionBarrier( own->Resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST );
        Rhi::TextureCopyLocation dst = {}, src = {};
        dst.pResource = own->Resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = frame.Texels.Resource.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = { offset, { DXGI_FORMAT_R8G8B8A8_UNORM, r.w, r.h, 1, pitch } };
        cmd->CopyTextureRegion( &dst, r.x, r.y, 0, &src, nullptr );
        cmd->TransitionBarrier( own->Resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        offset += ( pitch * r.h + kOffsetMask ) & ~kOffsetMask;
        tex->SetStatus( ImTextureStatus_OK );
    }
}

void ImGuiRhi::BindSampler( Rhi::CmdList& cmd, bool nearest ) {
    cmd->SetPipelineState( m_Pipelines[nearest].Get() );
    cmd->SetGraphicsRootSignature( m_Layouts[nearest].Get() );
    cmd->SetGraphicsRoot32BitConstants( 0, 4, m_Constants, 0 );
}

void ImGuiRhi::Bind( const ImDrawData* drawData, Rhi::CmdList& cmd, const Frame& frame ) {
    const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, drawData->DisplaySize.x * drawData->FramebufferScale.x, drawData->DisplaySize.y * drawData->FramebufferScale.y, 0.0f, 1.0f };
    const D3D12_VERTEX_BUFFER_VIEW vertices = { frame.Vertices.Resource->GetGPUVirtualAddress(), static_cast<UINT>( drawData->TotalVtxCount * sizeof( ImDrawVert ) ), sizeof( ImDrawVert ) };
    const D3D12_INDEX_BUFFER_VIEW indices = { frame.Indices.Resource->GetGPUVirtualAddress(), static_cast<UINT>( drawData->TotalIdxCount * sizeof( ImDrawIdx ) ),
        sizeof( ImDrawIdx ) == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT };
    cmd->RSSetViewports( 1, &viewport );
    cmd->IASetVertexBuffers( 0, 1, &vertices );
    cmd->IASetIndexBuffer( &indices );
    cmd->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    BindSampler( cmd, false );
}

void ImGuiRhi::Render( ImDrawData* drawData, Rhi::CmdList& cmd ) {
    if ( drawData->DisplaySize.x <= 0.0f || drawData->DisplaySize.y <= 0.0f ) return;
    Frame& frame = m_Frames[m_FrameNumber++ % m_Frames.size()];
    UploadTextures( drawData, cmd, frame );
    if ( drawData->TotalIdxCount == 0 ) return;
    const D3D12_HEAP_TYPE heap = m_Device->GetCaps().MappedReadHeap();
    const UINT vertexBytes = static_cast<UINT>( drawData->TotalVtxCount * sizeof( ImDrawVert ) );
    const UINT indexBytes = static_cast<UINT>( drawData->TotalIdxCount * sizeof( ImDrawIdx ) );
    if ( !Reserve( frame.Vertices, vertexBytes, 128u << 10, heap ) || !Reserve( frame.Indices, indexBytes, 32u << 10, heap ) ) return;

    uint8_t* vertices = frame.Vertices.Mapped;
    uint8_t* indices = frame.Indices.Mapped;
    for ( const ImDrawList* list : drawData->CmdLists ) {
        memcpy( vertices, list->VtxBuffer.Data, list->VtxBuffer.Size * sizeof( ImDrawVert ) );
        memcpy( indices, list->IdxBuffer.Data, list->IdxBuffer.Size * sizeof( ImDrawIdx ) );
        vertices += list->VtxBuffer.Size * sizeof( ImDrawVert );
        indices += list->IdxBuffer.Size * sizeof( ImDrawIdx );
    }
    frame.Vertices.Resource->NoteWrite( 0, vertexBytes );
    frame.Indices.Resource->NoteWrite( 0, indexBytes );

    const ImVec2 origin = drawData->DisplayPos, scale = drawData->FramebufferScale;
    m_Constants[0] = 2.0f / drawData->DisplaySize.x;
    m_Constants[1] = -2.0f / drawData->DisplaySize.y;
    m_Constants[2] = -1.0f - origin.x * m_Constants[0];
    m_Constants[3] = 1.0f - origin.y * m_Constants[1];
    Bind( drawData, cmd, frame );

    int firstVertex = 0;
    UINT firstIndex = 0;
    for ( const ImDrawList* list : drawData->CmdLists ) {
        for ( const ImDrawCmd& draw : list->CmdBuffer ) {
            if ( draw.UserCallback == ResetRenderState ) { Bind( drawData, cmd, frame ); continue; }
            if ( draw.UserCallback == SetSamplerLinear ) { BindSampler( cmd, false ); continue; }
            if ( draw.UserCallback == SetSamplerNearest ) { BindSampler( cmd, true ); continue; }
            if ( draw.UserCallback ) { draw.UserCallback( list, &draw ); continue; }
            const D3D12_RECT clip = { static_cast<LONG>( ( draw.ClipRect.x - origin.x ) * scale.x ), static_cast<LONG>( ( draw.ClipRect.y - origin.y ) * scale.y ),
                static_cast<LONG>( ( draw.ClipRect.z - origin.x ) * scale.x ), static_cast<LONG>( ( draw.ClipRect.w - origin.y ) * scale.y ) };
            const ImTextureID texture = draw.GetTexID();
            if ( clip.right <= clip.left || clip.bottom <= clip.top || texture == ImTextureID_Invalid ) continue;
            cmd->RSSetScissorRects( 1, &clip );
            cmd->SetGraphicsRootDescriptorTable( 1, D3D12_GPU_DESCRIPTOR_HANDLE{ static_cast<UINT64>( texture ) } );
            cmd->DrawIndexedInstanced( draw.ElemCount, 1, draw.IdxOffset + firstIndex, static_cast<INT>( draw.VtxOffset ) + firstVertex, 0 );
        }
        firstIndex += list->IdxBuffer.Size;
        firstVertex += list->VtxBuffer.Size;
    }
}
