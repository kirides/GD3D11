#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <deque>
#include <string>

struct IDStorageFactory1;
struct IDStorageQueue2;
struct IDStorageStatusArray;
struct IDStorageFile;

/** The DirectStorage side of .ZTX loading. Lives next to the device: in the game, or in the 64-bit render host
    (RenderHost/ compiles this file too). D3D12DirectStorage.cpp decides what to load and what happens on errors. */
class DirectStorageQueue {
public:
    static constexpr uint32_t kMaxInFlight = 256;   // textures enqueued and not finished (one status slot each)

    /** One zstd or raw frame of a file; plain data, sent to the render host as it is. */
    struct Request {
        uint64_t FileOffset;
        uint32_t CompressedBytes, UncompressedBytes;
        uint32_t Zstd, Transform;                              // Transform = DSTORAGE_GACL_SHUFFLE_TRANSFORM_TYPE
        uint32_t FirstSubresource, SubresourceCount;           // SubresourceCount 0: `Box` of FirstSubresource
        uint32_t Left, Top, Front, Right, Bottom, Back;
    };
    static_assert( sizeof( Request ) == 56 );

    struct Status {
        uint64_t Completed = 0;            // every texture up to this value is done
        int32_t  FirstError = 0;           // error record, when a status below failed
        uint32_t Support = 0;              // DSTORAGE_COMPRESSION_SUPPORT for zstd
        int32_t  Results[kMaxInFlight] = {};   // of value % kMaxInFlight
    };

    DirectStorageQueue();
    ~DirectStorageQueue();
    /** `dir`: the folder with dstorage.dll and dstoragecore.dll, with a trailing backslash. Logs why it failed. */
    bool Init( ID3D12Device* device, const std::wstring& dir );
    /** Enqueues one texture; it finishes as `value` (rising by one). The file stays open and the texture alive until then. */
    HRESULT Load( const wchar_t* path, ID3D12Resource* texture, const Request* requests, uint32_t count, uint64_t value );
    void Submit();
    void Poll( uint64_t oldestPending, Status& status );
    /** Waits up to `ms` for `value`. */
    void Wait( uint64_t value, DWORD ms );
    uint32_t Support() const;

private:
    struct Pending { uint64_t Value; Microsoft::WRL::ComPtr<IDStorageFile> File; Microsoft::WRL::ComPtr<ID3D12Resource> Texture; };
    Microsoft::WRL::ComPtr<IDStorageFactory1> m_Factory;
    Microsoft::WRL::ComPtr<IDStorageQueue2> m_Queue;
    Microsoft::WRL::ComPtr<IDStorageStatusArray> m_Status;
    Microsoft::WRL::ComPtr<ID3D12Fence> m_Fence;
    HANDLE m_Event = nullptr;
    std::deque<Pending> m_Pending;   // in value order
};
