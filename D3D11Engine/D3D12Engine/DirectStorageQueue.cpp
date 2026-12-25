#include "../pch.h"
#include "DirectStorageQueue.h"
#include <dstorage.h>

using Microsoft::WRL::ComPtr;

namespace {
    constexpr uint32_t kStagingBytes = 8u << 20;     // frames are <= 256 KiB; keep the mapped VA small
}

DirectStorageQueue::DirectStorageQueue() = default;

DirectStorageQueue::~DirectStorageQueue() {
    if ( m_Event ) CloseHandle( m_Event );
    // dstorage.dll stays loaded: its worker threads may still be winding down.
}

bool DirectStorageQueue::Init( ID3D12Device* device, const std::wstring& dir ) {
    // dstorage.dll loads dstoragecore.dll by name only when the factory is asked for: have it loaded by then.
    LoadLibraryExW( ( dir + L"dstoragecore.dll" ).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
    const HMODULE dll = LoadLibraryExW( ( dir + L"dstorage.dll" ).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
    if ( !dll ) {
        Logging::Inf( "DirectStorage: GD3D11\\DirectStorage\\dstorage.dll not loaded (error {}); .ZTX textures decode on the CPU.", GetLastError() );
        return false;
    }
    using GetFactoryFn = HRESULT( WINAPI* )( REFIID, void** );
    const auto getFactory = reinterpret_cast<GetFactoryFn>( GetProcAddress( dll, "DStorageGetFactory" ) );
    const HRESULT factory = getFactory ? getFactory( IID_PPV_ARGS( m_Factory.GetAddressOf() ) ) : E_NOINTERFACE;
    if ( FAILED( factory ) ) {
        Logging::Wrn( "DirectStorage: no IDStorageFactory1 (DirectStorage 1.4 needed, hr 0x{:08X}); .ZTX textures decode on the CPU.", static_cast<uint32_t>( factory ) );
        return false;
    }
    m_Factory->SetStagingBufferSize( kStagingBytes );

    DSTORAGE_QUEUE_DESC1 qd{};
    qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    qd.Capacity = 1024;
    qd.Priority = DSTORAGE_PRIORITY_NORMAL;
    qd.Name = "GD3D11 ZTX";
    qd.Device = device;
    qd.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_ZSTD;
    qd.UsesGaclShuffleTransform = TRUE;
    HRESULT hr = m_Factory->CreateQueue1( &qd, IID_PPV_ARGS( m_Queue.GetAddressOf() ) );
    if ( SUCCEEDED( hr ) ) hr = m_Factory->CreateStatusArray( kMaxInFlight, "GD3D11 ZTX", IID_PPV_ARGS( m_Status.GetAddressOf() ) );
    if ( SUCCEEDED( hr ) ) hr = device->CreateFence( 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS( m_Fence.GetAddressOf() ) );
    if ( FAILED( hr ) ) {
        Logging::Wrn( "DirectStorage: queue creation failed (hr 0x{:08X}); .ZTX textures decode on the CPU.", static_cast<uint32_t>( hr ) );
        return false;
    }
    m_Event = CreateEventW( nullptr, FALSE, FALSE, nullptr );
    return true;
}

HRESULT DirectStorageQueue::Load( const wchar_t* path, ID3D12Resource* texture, const Request* requests, uint32_t count, uint64_t value ) {
    ComPtr<IDStorageFile> file;
    if ( const HRESULT hr = m_Factory->OpenFile( path, IID_PPV_ARGS( file.GetAddressOf() ) ); FAILED( hr ) ) return hr;
    for ( uint32_t i = 0; i < count; ++i ) {
        const Request& f = requests[i];
        DSTORAGE_REQUEST r{};
        r.Options.CompressionFormat = f.Zstd ? DSTORAGE_COMPRESSION_FORMAT_ZSTD : DSTORAGE_COMPRESSION_FORMAT_NONE;
        r.Options.GaclTransformType = static_cast<DSTORAGE_GACL_SHUFFLE_TRANSFORM_TYPE>( f.Transform );
        r.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        r.Source.File.Source = file.Get();
        r.Source.File.Offset = f.FileOffset;
        r.Source.File.Size = f.CompressedBytes;
        r.UncompressedSize = f.UncompressedBytes;
        if ( f.SubresourceCount == 0 ) {
            r.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
            r.Destination.Texture.Resource = texture;
            r.Destination.Texture.SubresourceIndex = f.FirstSubresource;
            r.Destination.Texture.Region = D3D12_BOX{ f.Left, f.Top, f.Front, f.Right, f.Bottom, f.Back };
        } else {
            r.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MULTIPLE_SUBRESOURCES_RANGE;
            r.Destination.MultipleSubresourcesRange.Resource = texture;
            r.Destination.MultipleSubresourcesRange.FirstSubresource = f.FirstSubresource;
            r.Destination.MultipleSubresourcesRange.NumSubresources = f.SubresourceCount;
        }
        m_Queue->EnqueueRequest( &r );
    }
    m_Queue->EnqueueStatus( m_Status.Get(), static_cast<uint32_t>( value % kMaxInFlight ) );
    m_Queue->EnqueueSignal( m_Fence.Get(), value );
    m_Pending.push_back( { value, std::move( file ), texture } );
    return S_OK;
}

void DirectStorageQueue::Submit() { m_Queue->Submit(); }

void DirectStorageQueue::Poll( uint64_t oldestPending, Status& status ) {
    status.Completed = m_Fence->GetCompletedValue();
    status.Support = Support();
    status.FirstError = 0;
    for ( uint64_t v = oldestPending; v <= status.Completed && v < oldestPending + kMaxInFlight; ++v ) {
        const uint32_t slot = static_cast<uint32_t>( v % kMaxInFlight );
        status.Results[slot] = m_Status->GetHResult( slot );
        if ( FAILED( status.Results[slot] ) && !status.FirstError ) {
            DSTORAGE_ERROR_RECORD record{};
            m_Queue->RetrieveErrorRecord( &record );
            status.FirstError = record.FirstFailure.HResult;
        }
    }
    while ( !m_Pending.empty() && m_Pending.front().Value <= status.Completed ) {
        m_Pending.front().File->Close();
        m_Pending.pop_front();
    }
}

void DirectStorageQueue::Wait( uint64_t value, DWORD ms ) {
    m_Fence->SetEventOnCompletion( value, m_Event );
    WaitForSingleObject( m_Event, ms );
}

uint32_t DirectStorageQueue::Support() const { return m_Queue->GetCompressionSupport( DSTORAGE_COMPRESSION_FORMAT_ZSTD ); }
