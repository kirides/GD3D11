#include "../pch.h"
#include "D3D12MipFeedback.h"
#include "D3D12Texture.h"
#include "../TextureStreamer.h"
#include "../Logger.h"

namespace {
    D3D12_RESOURCE_DESC BufferDesc( UINT64 bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE ) {
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        return d;
    }

    uint32_t SlotOf( GfxTexture* tex ) {
        D3D12Texture* d = tex ? D3D12Texture::From( tex ) : nullptr;
        return d && d->HasSRV() ? d->GetSrvSlot() : UINT32_MAX;
    }
}

bool D3D12MipFeedback::Init( Rhi::Device* device, D3D12_CPU_DESCRIPTOR_HANDLE uav, UINT frameSlots ) {
    const D3D12_RESOURCE_DESC zeroDesc = BufferDesc( kBytes );
    const D3D12_RESOURCE_DESC bufDesc = BufferDesc( kBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
    const D3D12_RESOURCE_DESC readbackDesc = BufferDesc( static_cast<UINT64>( kBytes ) * frameSlots );
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_UPLOAD, &zeroDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, m_Zero.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, m_Buffer.ReleaseAndGetAddressOf() ) )
        || FAILED( device->CreateResource( D3D12_HEAP_TYPE_READBACK, &readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, m_Readback.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "Mip feedback: buffer creation failed; texture streaming falls back to the quality cap." );
        return false;
    }
    m_Zero->SetName( L"MipFeedbackZero" );
    m_Buffer->SetName( L"MipFeedback" );
    m_Readback->SetName( L"MipFeedbackReadback" );

    D3D12_RANGE noRead = { 0, 0 };
    void* mapped = nullptr;
    if ( FAILED( m_Zero->Map( 0, &noRead, &mapped ) ) || !mapped ) return false;
    std::memset( mapped, 0, kBytes );
    D3D12_RANGE written = { 0, kBytes };
    m_Zero->Unmap( 0, &written );
    m_Captured.assign( frameSlots, false );

    D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    desc.Buffer.NumElements = kSlots;
    desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView( m_Buffer.Get(), nullptr, &desc, uav );
    return true;
}

void D3D12MipFeedback::BeginFrame( Rhi::CmdList& cmd, UINT frameIndex, bool consume ) {
    if ( !m_Buffer || frameIndex >= m_Captured.size() ) return;
    if ( m_Captured[frameIndex] ) {
        m_Captured[frameIndex] = false;
        if ( consume ) {
            ZoneScopedN( "MipFeedback readback" );
            const SIZE_T begin = static_cast<SIZE_T>( frameIndex ) * kBytes;
            D3D12_RANGE range = { begin, begin + kBytes };
            void* mapped = nullptr;
            if ( SUCCEEDED( m_Readback->Map( 0, &range, &mapped ) ) && mapped ) {
                TextureStreamer::ApplyMipFeedback( reinterpret_cast<const uint32_t*>( static_cast<const uint8_t*>( mapped ) + begin ), kSlots, SlotOf );
                D3D12_RANGE noWrite = { 0, 0 };
                m_Readback->Unmap( 0, &noWrite );
            }
        }
    }

    // Buffers decay to COMMON between submits, so the list starts with the buffer in COMMON.
    if ( m_Cleared && consume ) {
        cmd->CopyBufferRegion( m_Readback.Get(), static_cast<UINT64>( frameIndex ) * kBytes, m_Buffer.Get(), 0, kBytes );
        cmd->TransitionBarrier( m_Buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST );
        m_Captured[frameIndex] = true;
    }
    cmd->CopyBufferRegion( m_Buffer.Get(), 0, m_Zero.Get(), 0, kBytes );
    cmd->TransitionBarrier( m_Buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    m_Cleared = true;
}
