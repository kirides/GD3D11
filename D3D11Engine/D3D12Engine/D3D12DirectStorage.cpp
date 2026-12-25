#include "../pch.h"
#include "D3D12DirectStorage.h"
#include "DirectStorageQueue.h"
#include "D3D12GraphicsEngine.h"
#include "../RenderHost/RenderHostClient.h"
#include "D3D12Texture.h"
#include "D3D12Rhi.h"
#include "../Engine.h"
#include "../BaseGraphicsEngine.h"
#include "../TextureZstdLoader.h"
#include "../RHI/GpuDebug.h"
#include "../../Shared/TextureZstd.h"

#include <dstorage.h>
#include <dxgi1_4.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace D3D12DirectStorage {
    namespace {
        constexpr uint32_t kMaxInFlight = DirectStorageQueue::kMaxInFlight;
        constexpr uint64_t kMaxInFlightBytes = 96ull << 20;   // their compressed bytes; workers wait above either
        constexpr uint32_t kBatchTextures = 32;          // Submit at once at this many queued textures...
        constexpr uint64_t kBatchBytes = 16ull << 20;    // ...or bytes; else the completion thread submits within 2 ms
        constexpr uint32_t kMaxFailures = 4;             // then DirectStorage is switched off for the session
        constexpr auto kTimeout = std::chrono::seconds( 10 );

        ComPtr<Rhi::Device> g_Rhi;
        ComPtr<ID3D12Device> g_Device;   // null in the render host's client

        std::wstring DllDir() {
            wchar_t exe[MAX_PATH] = {};
            GetModuleFileNameW( nullptr, exe, MAX_PATH );
            return std::filesystem::path( exe ).parent_path().wstring() + L"\\GD3D11\\DirectStorage\\";
        }

        /** The queue: in this process, or in the 64-bit render host. */
        std::unique_ptr<DirectStorageQueue> g_Local;
        bool QueueInit() {
            if ( RenderHostClient::Requested() ) return RenderHostClient::StorageInit();
            g_Local = std::make_unique<DirectStorageQueue>();
            if ( g_Local->Init( g_Device.Get(), DllDir() ) ) return true;
            g_Local.reset();
            return false;
        }
        HRESULT QueueLoad( const wchar_t* path, Rhi::Resource* texture, const std::vector<DirectStorageQueue::Request>& requests, uint64_t value ) {
            const uint32_t n = static_cast<uint32_t>( requests.size() );
            return g_Local ? g_Local->Load( path, D3D12Rhi::Native( texture ), requests.data(), n, value )
                           : RenderHostClient::StorageLoad( path, texture, requests.data(), n, value );
        }
        void QueueSubmit() { if ( g_Local ) g_Local->Submit(); else RenderHostClient::StorageSubmit(); }
        void QueuePoll( uint64_t oldest, DirectStorageQueue::Status& s ) { if ( g_Local ) g_Local->Poll( oldest, s ); else RenderHostClient::StoragePoll( oldest, s ); }

        /** One texture whose requests are enqueued: done when the queue has completed Value. Holds the resource, so
            it doesn't go while DirectStorage still writes it. */
        struct Pending {
            uint64_t Value;
            uint64_t Bytes;
            ComPtr<Rhi::Resource> Resource;
            std::shared_ptr<std::atomic<uint8_t>> State;
            std::string Name;
            std::chrono::steady_clock::time_point Enqueued;
        };
        std::mutex g_Mutex;                  // everything below, and the queue's Enqueue*/Submit
        std::condition_variable g_SpaceCv;   // workers waiting for in-flight room
        std::deque<Pending> g_Pending;       // in fence order
        uint64_t g_FenceValue = 0, g_InFlightBytes = 0, g_UnsubmittedBytes = 0;
        uint32_t g_Unsubmitted = 0;
        bool g_Stop = false;
        std::thread g_Completion;
        std::atomic<uint64_t> g_LatencyMicros{ 0 }, g_Completed{ 0 }, g_Batches{ 0 };
        std::atomic<uint32_t> g_Failures{ 0 };
        std::atomic<bool> g_Disabled{ false }, g_LoggedLayout{ false };

        /** Adapter name and UMD version, for driver-related decode failures. */
        std::string AdapterInfo() {
            if ( !g_Device && g_Rhi ) return g_Rhi->GetDescription();
            ComPtr<IDXGIFactory4> factory;
            ComPtr<IDXGIAdapter1> adapter;
            if ( !g_Device || FAILED( CreateDXGIFactory1( IID_PPV_ARGS( &factory ) ) ) ||
                 FAILED( factory->EnumAdapterByLuid( g_Device->GetAdapterLuid(), IID_PPV_ARGS( &adapter ) ) ) )
                return "unknown adapter";
            DXGI_ADAPTER_DESC1 d{};
            adapter->GetDesc1( &d );
            char name[128] = {};
            WideCharToMultiByte( CP_UTF8, 0, d.Description, -1, name, sizeof( name ) - 1, nullptr, nullptr );
            LARGE_INTEGER umd{};
            if ( FAILED( adapter->CheckInterfaceSupport( __uuidof( IDXGIDevice ), &umd ) ) ) return name;
            return std::format( "{} (driver {}.{}.{}.{})", name, HIWORD( umd.HighPart ), LOWORD( umd.HighPart ), HIWORD( umd.LowPart ),
                LOWORD( umd.LowPart ) );
        }

        std::string SupportText( DSTORAGE_COMPRESSION_SUPPORT s ) {
            std::string t = ( s & DSTORAGE_COMPRESSION_SUPPORT_GPU_OPTIMIZED ) ? "GPU (driver metacommand)"
                            : ( s & DSTORAGE_COMPRESSION_SUPPORT_GPU_FALLBACK ) ? "GPU (built-in shader)"
                            : ( s & DSTORAGE_COMPRESSION_SUPPORT_CPU_FALLBACK ) ? "CPU (DirectStorage worker threads)"
                                                                                : "none";
            if ( s & DSTORAGE_COMPRESSION_SUPPORT_USES_COMPUTE_QUEUE ) t += ", compute queue";
            if ( s & DSTORAGE_COMPRESSION_SUPPORT_USES_COPY_QUEUE ) t += ", copy queue";
            return t;
        }

        /** Our footprint table against the device's (they must match, or DirectStorage writes rows to the wrong place). */
        bool FootprintsMatch( Rhi::Resource* res, const TextureZstd::View& v, uint32_t skip, uint32_t count ) {
            thread_local std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> t_Fp;
            thread_local std::vector<UINT> t_Rows;
            thread_local std::vector<UINT64> t_RowBytes;
            t_Fp.resize( count );
            t_Rows.resize( count );
            t_RowBytes.resize( count );
            const D3D12_RESOURCE_DESC desc = res->GetDesc();
            UINT64 total = 0;
            g_Rhi->GetCopyableFootprints( &desc, 0, count, 0, t_Fp.data(), t_Rows.data(), t_RowBytes.data(), &total );
            const uint64_t base = v.Subs[skip].Offset;
            for ( uint32_t i = 0; i < count; ++i ) {
                const TextureZstd::Subresource& s = v.Subs[skip + i];
                if ( t_Fp[i].Offset != s.Offset - base || t_Fp[i].Footprint.RowPitch != s.RowPitch || t_Rows[i] != s.Rows ||
                     t_RowBytes[i] != s.RowBytes )
                    return false;
            }
            return true;
        }

        void Fail( const std::string& what );

        /** Submits partial batches, retires finished textures (status per texture), wakes waiting workers. */
        void CompletionLoop() {
            SetThreadDescription( GetCurrentThread(), L"GD3D11-DirectStorage" );
            auto nextLog = std::chrono::steady_clock::now();
            uint64_t loggedDone = 0, loggedLatency = 0, loggedBatches = 0;
            for ( ;; ) {
                if ( const auto now = std::chrono::steady_clock::now(); now >= nextLog ) {
                    nextLog = now + std::chrono::seconds( 10 );
                    const uint64_t done = g_Completed.load(), lat = g_LatencyMicros.load(), batches = g_Batches.load();
                    if ( done != loggedDone )
                        Logging::Inf( "DirectStorage: {} textures done in {} batches, {:.1f} ms from enqueue to done on average", done - loggedDone,
                            batches - loggedBatches, ( lat - loggedLatency ) / 1000.0 / ( done - loggedDone ) );
                    loggedDone = done;
                    loggedLatency = lat;
                    loggedBatches = batches;
                }
                uint64_t waitFor = 0;
                static DirectStorageQueue::Status status;   // this thread only
                {
                    std::scoped_lock lock( g_Mutex );
                    if ( g_Unsubmitted ) {
                        QueueSubmit();
                        g_Unsubmitted = 0;
                        g_UnsubmittedBytes = 0;
                        ++g_Batches;
                    }
                    status.Completed = 0;
                    if ( !g_Pending.empty() ) QueuePoll( g_Pending.front().Value, status );
                    const uint64_t done = status.Completed;
                    bool freed = false;
                    while ( !g_Pending.empty() && g_Pending.front().Value <= done ) {
                        Pending& p = g_Pending.front();
                        const HRESULT hr = status.Results[p.Value % kMaxInFlight];
                        if ( FAILED( hr ) ) {
                            p.State->store( 2, std::memory_order_release );   // never shown; see Fail
                            Fail( std::format( "request failed (hr 0x{:08X}, first failure 0x{:08X}, {}; {})", static_cast<uint32_t>( hr ),
                                static_cast<uint32_t>( status.FirstError ),
                                SupportText( static_cast<DSTORAGE_COMPRESSION_SUPPORT>( status.Support ) ), p.Name ) );
                        } else {
                            p.State->store( 0, std::memory_order_release );
                        }
                        g_LatencyMicros += static_cast<uint64_t>( std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - p.Enqueued ).count() );
                        ++g_Completed;
                        g_InFlightBytes -= p.Bytes;
                        g_Pending.pop_front();
                        freed = true;
                    }
                    if ( freed ) g_SpaceCv.notify_all();
                    if ( !g_Pending.empty() ) {
                        if ( std::chrono::steady_clock::now() - g_Pending.front().Enqueued > kTimeout && !g_Disabled ) {
                            // DirectStorage may still write these textures: they stay alive (and hidden), DS goes off.
                            g_Failures = kMaxFailures - 1;
                            Fail( "a request did not finish within 10 s" );
                            g_SpaceCv.notify_all();
                        }
                        waitFor = g_Pending.front().Value;
                    } else if ( g_Stop ) {
                        return;
                    }
                    if ( g_Stop && g_Disabled ) return;   // a hung request: nothing more will finish
                }
                if ( waitFor && g_Local ) g_Local->Wait( waitFor, 2 );
                else Sleep( 2 );
            }
        }

        void Fail( const std::string& what ) {
            const uint32_t n = ++g_Failures;
            if ( n <= 2 ) Logging::Wrn( "DirectStorage: {} on {}; the texture decodes on the CPU.", what, AdapterInfo() );
            if ( n == kMaxFailures ) {
                g_Disabled = true;
                Logging::Wrn( "DirectStorage: {} failures, switched off for this session (.ZTX textures decode on the CPU).", n );
            }
        }

        GfxTexture* LoadGpu( TextureZstdLoader::GpuLoadArgs& a ) {
            using namespace TextureZstd;
            if ( g_Disabled ) return nullptr;
            const View& v = *a.View;
            const FileHeader& h = *v.Header;
            const uint32_t mips = h.MipCount;
            const bool bc = BlockBytes( v.Format ) != 0;

            // A frame holding several small mips can't be split, so the texture starts at that frame's first mip.
            uint32_t skip = a.FirstMip;
            for ( bool moved = true; moved && skip > 0; ) {
                moved = false;
                for ( uint32_t i = 0; i < h.FrameCount; ++i ) {
                    const Frame& f = v.Frames[i];
                    if ( f.Dest == DestSubresources && f.FirstSubresource < skip && f.FirstSubresource + f.SubresourceCount > skip ) {
                        skip = f.FirstSubresource;
                        moved = true;
                    }
                }
                if ( skip > 0 && bc && ( MipDim( h.Width, skip ) % 4 || MipDim( h.Height, skip ) % 4 ) ) {
                    --skip;
                    moved = true;
                }
            }
            const uint32_t count = mips - skip;

            GfxTexture* tex = nullptr;
            Engine::GraphicsEngine->CreateTexture( &tex );
            const INT2 size( static_cast<int>( MipDim( h.Width, skip ) ), static_cast<int>( MipDim( h.Height, skip ) ) );
            if ( !tex || tex->Init( size, static_cast<GfxTexture::ETextureFormat>( h.Format ), count, nullptr, *a.Name ) != XR_SUCCESS ) {
                delete tex;
                return nullptr;
            }
            Rhi::Resource* res = D3D12Texture::From( tex )->GetResource();
            if ( !res || !FootprintsMatch( res, v, skip, count ) ) {
                if ( !g_LoggedLayout.exchange( true ) ) Logging::Wrn( "DirectStorage: footprint layout differs from the device's ({}).", *a.Name );
                delete tex;
                return nullptr;
            }

            uint64_t bytes = 0;
            thread_local std::vector<DirectStorageQueue::Request> t_Requests;
            t_Requests.clear();
            for ( uint32_t i = 0; i < h.FrameCount; ++i ) {
                const Frame& f = v.Frames[i];
                const uint32_t last = f.FirstSubresource + ( f.Dest == DestRows ? 1 : f.SubresourceCount );
                if ( last <= skip ) continue;
                bytes += f.CompressedBytes;
                DirectStorageQueue::Request r{};
                r.FileOffset = a.EnvelopeOffset + f.FileOffset;
                r.CompressedBytes = f.CompressedBytes;
                r.UncompressedBytes = f.UncompressedBytes;
                r.Zstd = f.Codec == CodecZstd;
                r.Transform = f.Transform;   // same values as DirectStorage's
                r.FirstSubresource = f.FirstSubresource - skip;
                if ( f.Dest == DestRows ) {
                    const Subresource& s = v.Subs[f.FirstSubresource];
                    const uint32_t bh = bc ? 4 : 1;
                    r.Top = f.FirstRow * bh;
                    r.Front = f.Slice;
                    r.Right = s.Width;
                    r.Bottom = std::min( ( f.FirstRow + f.RowCount ) * bh, s.Height );
                    r.Back = f.Slice + 1u;
                } else {
                    r.SubresourceCount = f.SubresourceCount;
                }
                t_Requests.push_back( r );
            }
            auto state = std::make_shared<std::atomic<uint8_t>>( uint8_t( 1 ) );
            {
                std::unique_lock lock( g_Mutex );
                // Bounded in flight: the textures stay allocated meanwhile, and the queue holds 1024 requests.
                g_SpaceCv.wait( lock, [&] { return g_Stop || g_Disabled || ( g_Pending.size() < kMaxInFlight &&
                                                   ( g_InFlightBytes + bytes <= kMaxInFlightBytes || g_Pending.empty() ) ); } );
                if ( g_Stop || g_Disabled ) {
                    delete tex;
                    return nullptr;
                }
                if ( FAILED( QueueLoad( a.PhysicalPath->c_str(), res, t_Requests, g_FenceValue + 1 ) ) ) {
                    delete tex;
                    return nullptr;
                }
                const uint64_t value = ++g_FenceValue;
                g_Pending.push_back( Pending{ value, bytes, res, state, *a.Name, std::chrono::steady_clock::now() } );
                g_InFlightBytes += bytes;
                g_UnsubmittedBytes += bytes;
                if ( ++g_Unsubmitted >= kBatchTextures || g_UnsubmittedBytes >= kBatchBytes ) {
                    QueueSubmit();
                    g_Unsubmitted = 0;
                    g_UnsubmittedBytes = 0;
                    ++g_Batches;
                }
            }
            // Readers bind it only once the completion thread has seen the fence pass.
            tex->AsyncState = std::move( state );
            a.FirstMip = skip;
            return tex;
        }
    }

    void Init( Rhi::Device* device ) {
        if ( GpuDebug::CommandLineHas( "-NODSTORAGE" ) ) {
            Logging::Inf( "DirectStorage: off (-NODSTORAGE); .ZTX textures decode on the CPU." );
            return;
        }
        g_Rhi = device;
        g_Device = device->GetCaps().NativeAccess ? D3D12Rhi::NativeDevice( device ) : nullptr;
        if ( ( !g_Device && !RenderHostClient::Requested() ) || !QueueInit() ) {
            g_Device.Reset();
            g_Rhi.Reset();
            return;
        }
        DirectStorageQueue::Status status;
        QueuePoll( 1, status );
        g_FenceValue = 0;
        g_Failures = 0;
        g_Disabled = false;
        g_Stop = false;
        g_Completion = std::thread( CompletionLoop );
        Logging::Inf( "DirectStorage: ready, zstd decode on {} ({}).", SupportText( static_cast<DSTORAGE_COMPRESSION_SUPPORT>( status.Support ) ),
            AdapterInfo() );
        TextureZstdLoader::SetGpuLoader( &LoadGpu );
    }

    void Shutdown() {
        TextureZstdLoader::SetGpuLoader( nullptr );   // waits for workers inside LoadGpu
        if ( g_Completion.joinable() ) {
            {
                std::scoped_lock lock( g_Mutex );
                g_Stop = true;
            }
            g_SpaceCv.notify_all();
            g_Completion.join();   // after the last texture in flight finished
        }
        if ( const uint64_t n = g_Completed.load() )
            Logging::Inf( "DirectStorage: {} textures in {} batches, {:.1f} ms from enqueue to done on average.", n, g_Batches.load(),
                g_LatencyMicros.load() / 1000.0 / n );
        g_Local.reset();
        g_Device.Reset();
        g_Rhi.Reset();
    }
}
