#include "pch.h"
#include "TextureStreamer.h"
#include "ZTexFile.h"
#include "AdditionalTextures.h"
#include "TextureHeaders.h"
#include "TextureLoadPriority.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "GfxTexture.h"
#include "zCTexture.h"
#include "zFILE_VDFS.h"

#include <shared_mutex>
#include <thread>
#include <condition_variable>

namespace TextureStreamer {
namespace {
    constexpr uint32_t kLowMaxDim = 64;            // the always-resident small mips
    constexpr uint32_t kKeepFrames = 120;          // a full chain used this recently is never evicted
    constexpr uint32_t kGraveyardFrames = 4;       // frames a replaced texture outlives readers on pool threads
    constexpr uint32_t kFeedbackWaitFrames = 6;    // a first full load waits this long for mip feedback
    constexpr uint32_t kNeedHoldFrames = 90;       // a feedback value counts this long without being renewed
    constexpr uint32_t kMinFullDim = 2 * kLowMaxDim;
    constexpr uint32_t kTiledMinDim = 1024;        // full chains this large are tiled: mips come and go one by one

    /** kTiledMinDim, or GD3D11_TILED_MIN_DIM (256..4096) so tests can tile on installs without large textures. */
    uint32_t TiledMinDim() {
        static const uint32_t dim = [] {
            char buf[16] = {};
            const DWORD n = GetEnvironmentVariableA( "GD3D11_TILED_MIN_DIM", buf, sizeof( buf ) );
            const unsigned long v = ( n > 0 && n < sizeof( buf ) ) ? strtoul( buf, nullptr, 10 ) : 0;
            return ( v >= 256 && v <= 4096 ) ? static_cast<uint32_t>( v ) : kTiledMinDim;
        }();
        return dim;
    }
    constexpr size_t kScratchRetainBytes = 24ull * 1024 * 1024;
    constexpr char kCompiledDir[] = R"(\_WORK\DATA\TEXTURES\_COMPILED\)";

    enum class State : uint8_t { New, Unsupported, Known };
    enum class JobKind : uint8_t { Low, Full };

    struct Entry {
        std::string Name;

        // Main thread only.
        std::unique_ptr<GfxTexture> Low;
        std::shared_ptr<GfxTexture> Full;   // shared with a grow job while one runs (tiled)
        AdditionalTextures::Set Maps;
        uint32_t LastUsedFrame = 0;
        uint64_t FullBytes = 0;
        uint64_t MapBytes = 0;      // the maps count toward the budget too
        uint32_t SrcDim = 0;        // larger side of mip 0 in the file (header)
        uint32_t FullDim = 0;       // larger side of the resident full chain's top mip
        uint32_t LowFrame = 0;      // frame the small mips were published
        uint32_t NeedFrame = 0;     // frame of the last mip feedback for this texture
        uint8_t NeedLog2 = 0xFF;    // largest log2 size drawn recently (0xFF = no feedback)
        // Tiled full chain: the texture spans every mip up to the quality cap, the resident ones are mapped.
        uint32_t TileBase = 0;      // file mip of the texture's mip 0
        uint32_t ResDim = 0;        // larger side of the texture's mip 0
        uint32_t ResMips = 0;
        bool LowQueued = false;
        bool FullQueued = false;
        bool HasAlpha = false;

        // Load priority (TextureLoadPriority key: squared camera distance), the smallest of the frame's requests.
        // Written by the main thread, read by the workers when they pick their next job.
        std::atomic<float> Key{ TextureLoadPriority::kNeutralKey };
        std::atomic<uint32_t> KeyFrame{ 0 };

        // Published for Peek on any thread.
        std::atomic<State> St{ State::New };
        std::atomic<GfxTexture*> PubDiffuse{ nullptr };
        std::atomic<GfxTexture*> PubNormal{ nullptr };
        std::atomic<GfxTexture*> PubFx{ nullptr };
        std::atomic<GfxTexture*> PubHeight{ nullptr };
        std::atomic<int> PubFxMaterial{ 0 };
        std::atomic<bool> PubFull{ false };

        void Publish() {
            PubNormal.store( Full ? AdditionalTextures::Peek( Maps.Normal ) : nullptr, std::memory_order_release );
            PubFxMaterial.store( Maps.FxMaterial, std::memory_order_release );
            PubFx.store( Full ? AdditionalTextures::Peek( Maps.Fx ) : nullptr, std::memory_order_release );
            PubHeight.store( Full ? AdditionalTextures::Peek( Maps.Height ) : nullptr, std::memory_order_release );
            PubFull.store( Full != nullptr, std::memory_order_release );
            PubDiffuse.store( Full ? Full.get() : Low.get(), std::memory_order_release );
        }
    };
    using EntryPtr = std::shared_ptr<Entry>;

    struct Job {
        EntryPtr E;
        uint32_t Generation;
        JobKind Kind;
        uint32_t MaxDim;
        AdditionalTextures::Context MapCtx;   // Full only
        uint32_t CapDim = 0;                  // the quality cap when queued (a tiled texture's size)
        bool Tiles = false;                   // TextureStreamingTiles when queued
        std::shared_ptr<GfxTexture> Target;   // tiled grow: the texture to stream mips into
        uint32_t TileBase = 0;
        bool Maps = true;                     // tiled grow: also resize the maps to the new top mip
        uint8_t Need = 0;                     // Full: mip feedback log2 size when queued (larger = drawn larger)
    };

    struct JobResult {
        EntryPtr E;
        uint32_t Generation;
        JobKind Queued;               // the queue it came from
        JobKind Kind = Queued;        // what it loaded: a small texture's low job loads it in full
        bool Unsupported = false;
        bool HasAlpha = false;
        std::unique_ptr<GfxTexture> Texture;  // null on failure
        AdditionalTextures::Set Maps;
        uint32_t Dim = 0;             // larger side of the loaded top mip
        uint64_t Bytes = 0;
        double Ms = 0.0;
        std::shared_ptr<GfxTexture> Target;   // tiled grow: also released here, on the main thread
        bool Grown = false;           // Target now holds mips from ResidentMip
        bool MapsLoaded = false;      // Maps replace the entry's maps
        bool Tiled = false;           // Texture is tiled
        uint32_t ResidentMip = 0;
        uint32_t TileBase = 0, ResDim = 0, ResMips = 0;
        float Key = 0.0f;             // priority key when a worker picked it
    };

    struct NameHash {
        using is_transparent = void;
        size_t operator()( std::string_view s ) const { return std::hash<std::string_view>{}( s ); }
    };

    // Map: written by the main thread only, under the unique lock; Peek reads under the shared lock.
    std::shared_mutex s_MapMutex;
    std::unordered_map<std::string, EntryPtr, NameHash, std::equal_to<>> s_Entries;

    std::mutex s_QueueMutex;
    std::condition_variable s_QueueCv;
    // Unordered: a worker takes the job whose texture is nearest now (see TakeNext). s_LowQueue goes first.
    std::vector<Job> s_LowQueue;
    std::vector<Job> s_FullQueue;
    bool s_Stop = false;
    std::vector<std::thread> s_Workers;

    std::mutex s_DoneMutex;
    std::vector<JobResult> s_Done;

    struct Grave {
        uint32_t Frame;
        std::shared_ptr<GfxTexture> Texture;
        AdditionalTextures::Set Maps;
    };
    std::vector<Grave> s_Graveyard;   // main thread only

    std::atomic<uint32_t> s_Generation{ 1 };
    uint32_t s_Frame = 1;
    std::atomic<uint32_t> s_FrameShared{ 1 };   // s_Frame for the workers
    uint64_t s_FullBytes = 0;
    bool s_ShutDown = false;

    std::atomic<uint64_t> s_LoadedLow{ 0 }, s_LoadedFull{ 0 }, s_Evicted{ 0 }, s_Trimmed{ 0 }, s_Grown{ 0 };
    uint32_t s_FeedbackFrame = 0;   // last frame mip feedback arrived; 0 = never
    std::atomic<uint64_t> s_FullLoadMicros{ 0 };

    const GothicRendererSettings& Settings() { return Engine::GAPI->GetRendererState().RendererSettings; }

    /** Reads `bytes` more bytes into `buf`; false on a short read. */
    bool ReadInto( zFILE_VDFS* file, std::vector<uint8_t>& buf, size_t bytes ) {
        buf.resize( bytes );
        return bytes == 0 || file->Read( buf.data(), static_cast<long>( bytes ) ) == static_cast<long>( bytes );
    }

    void TrimScratch( std::vector<uint8_t>& v ) {
        if ( v.capacity() > kScratchRetainBytes ) std::vector<uint8_t>().swap( v );
    }

    /** The normal/material/height maps without the top mips the diffuse texture left out (file mip `diffuseFirst`
        is its top), so they follow its size: drawn small, all of its maps are small too. */
    AdditionalTextures::Set LoadMaps( const Job& job, uint32_t diffuseFirst, std::vector<uint8_t>& storage ) {
        AdditionalTextures::Set maps = AdditionalTextures::Resolve( job.E->Name, job.MapCtx, diffuseFirst );
        AdditionalTextures::Load( maps.Normal, job.E->Name + "_NORMAL.DDS", storage );
        AdditionalTextures::Load( maps.Fx, job.E->Name + maps.FxSuffix, storage );
        AdditionalTextures::Load( maps.Height, job.E->Name + "_HEIGHT.DDS", storage );
        TrimScratch( storage );
        return maps;
    }

    void RunJob( Job& job, JobResult& r ) {
        ZoneScopedN( "TextureStreamer Job" );
        thread_local std::vector<uint8_t> t_Pixels;
        thread_local std::vector<uint8_t> t_Chain;

        const auto start = std::chrono::steady_clock::now();
        const std::string path = std::string( kCompiledDir ) + job.E->Name + "-C.TEX";

        zFILE_VDFS::Ptr file = zFILE_VDFS::Create( path );
        if ( !file || !file->Exists() || file->Open( false ) != zERROR_NONE ) {
            r.Unsupported = true;   // no compiled file (TGA-only mod texture): ZENGIN converts it
            return;
        }

        ZTex::Header h{};
        ZTex::Layout layout{};
        const long fileSize = file->Size();
        if ( file->Read( &h, sizeof( h ) ) != sizeof( h ) || !ZTex::IsValid( h ) || !ZTex::Describe( h.Format, layout )
            || static_cast<size_t>( fileSize ) != sizeof( h ) + ZTex::SrcTailBytes( h, layout, 0 ) ) {
            file->Close();
            r.Unsupported = true;
            return;
        }
        r.HasAlpha = layout.HasAlpha;

        // Tiled grow: stream the mips from the wanted size up to what the texture has into it.
        if ( job.Target ) {
            r.Kind = JobKind::Full;
            r.Grown = true;
            const uint32_t first = std::max( job.TileBase, ZTex::FirstMipFitting( h, job.MaxDim ) );
            r.ResidentMip = first - job.TileBase;
            r.Dim = std::max( ZTex::MipDim( h.Width, first ), ZTex::MipDim( h.Height, first ) );
            bool ok = true;
            if ( r.ResidentMip < job.Target->GetResidentMip() ) {   // else already there (packed tail): just show it
                ok = ReadInto( file.get(), t_Pixels, ZTex::SrcTailBytes( h, layout, first ) );
                if ( ok ) {
                    t_Chain.resize( ZTex::GpuChainBytes( h, layout, first ) );
                    ZTex::BuildChain( h, layout, first, t_Pixels.data(), t_Chain.data() );
                    ok = job.Target->StreamInMips( r.ResidentMip, t_Chain.data() );
                }
            }
            file->Close();
            if ( !ok ) {
                r.Grown = false;
                Logging::Wrn( "TextureStreamer: streaming mips of {} failed", job.E->Name );
            } else if ( job.Maps ) {
                r.Maps = LoadMaps( job, first, t_Pixels );
                r.MapsLoaded = true;
            }
            r.Bytes = job.Target->GetResidentBytes();
            TrimScratch( t_Pixels );
            TrimScratch( t_Chain );
            r.Ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
            return;
        }

        // Small textures have no separate low copy: the low job loads them in full.
        const uint32_t lowFirst = ZTex::FirstMipFitting( h, kLowMaxDim );
        const bool full = job.Kind == JobKind::Full || lowFirst == 0;
        r.Kind = full ? JobKind::Full : JobKind::Low;
        uint32_t first = full ? ZTex::FirstMipFitting( h, job.MaxDim ) : lowFirst;

        // A large full chain becomes a tiled texture as large as the quality cap allows, with only the wanted mips
        // (and the packed tail) resident; later growth and trims map or release single mips.
        std::unique_ptr<GfxTexture> tiled;
        if ( full ) {
            const uint32_t base = ZTex::FirstMipFitting( h, job.CapDim );
            const uint32_t baseDim = std::max( ZTex::MipDim( h.Width, base ), ZTex::MipDim( h.Height, base ) );
            if ( job.Tiles && baseDim >= TiledMinDim() ) {
                Engine::GraphicsEngine->CreateTexture( tiled );
                const INT2 size( static_cast<int>( ZTex::MipDim( h.Width, base ) ), static_cast<int>( ZTex::MipDim( h.Height, base ) ) );
                const int packedStart = tiled ? tiled->CreateTiled( size, static_cast<GfxTexture::ETextureFormat>( layout.Gpu ),
                    h.MipCount - base, job.E->Name ) : -1;
                if ( packedStart >= 0 ) {
                    first = std::min( std::max( first, base ), base + static_cast<uint32_t>( packedStart ) );
                    r.Tiled = true;
                    r.TileBase = base;
                    r.ResDim = baseDim;
                    r.ResMips = h.MipCount - base;
                    r.ResidentMip = first - base;
                } else {
                    tiled.reset();
                }
            }
        }

        // The mips are stored smallest first, so the chain we want is a prefix of the pixel data.
        const bool ok = ReadInto( file.get(), t_Pixels, ZTex::SrcTailBytes( h, layout, first ) );
        file->Close();
        if ( !ok ) {
            Logging::Wrn( "TextureStreamer: short read in {}", path );
            return;
        }

        t_Chain.resize( ZTex::GpuChainBytes( h, layout, first ) );
        ZTex::BuildChain( h, layout, first, t_Pixels.data(), t_Chain.data() );

        std::unique_ptr<GfxTexture> tex;
        const INT2 size( static_cast<int>( ZTex::MipDim( h.Width, first ) ), static_cast<int>( ZTex::MipDim( h.Height, first ) ) );
        if ( tiled ) {
            if ( tiled->StreamInMips( r.ResidentMip, t_Chain.data() ) ) {
                r.Bytes = tiled->GetResidentBytes();
                r.Texture = std::move( tiled );
                r.Dim = static_cast<uint32_t>( std::max( size.x, size.y ) );
            } else {
                Logging::Wrn( "TextureStreamer: tiled upload failed for {}", job.E->Name );
            }
        } else if ( Engine::GraphicsEngine->CreateTexture( tex ), tex && tex->Init( size, static_cast<GfxTexture::ETextureFormat>( layout.Gpu ),
                        h.MipCount - first, t_Chain.data(), job.E->Name ) == XR_SUCCESS ) {
            r.Texture = std::move( tex );
            r.Dim = static_cast<uint32_t>( std::max( size.x, size.y ) );
            r.Bytes = t_Chain.size();
        } else {
            Logging::Wrn( "TextureStreamer: upload failed for {} ({}x{}, format {})", job.E->Name, size.x, size.y, h.Format );
        }
        TrimScratch( t_Pixels );
        TrimScratch( t_Chain );

        if ( full && r.Texture ) {
            r.Maps = LoadMaps( job, first, t_Pixels );
            r.MapsLoaded = true;
        }

        r.Ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
    }

    constexpr uint32_t kStaleFrames = 3;   // a texture not requested this long goes behind every requested one

    /** Queue lock held: removes and returns the most urgent job of `q` - textures requested lately first, then
        the nearest, then (full chains) the one drawn largest. Re-keyed on every pick, so camera moves count. */
    Job TakeNext( std::vector<Job>& q ) {
        if ( !Settings().TextureLoadNearFirst ) {   // first come, first served
            Job job = std::move( q.front() );
            q.erase( q.begin() );
            return job;
        }
        const uint32_t frame = s_FrameShared.load( std::memory_order_relaxed );
        size_t best = 0;
        bool bestStale = true;
        float bestKey = 0.0f;
        uint8_t bestNeed = 0;
        for ( size_t i = 0; i < q.size(); ++i ) {
            const Entry& e = *q[i].E;
            const bool stale = frame - e.KeyFrame.load( std::memory_order_relaxed ) > kStaleFrames;
            const float key = e.Key.load( std::memory_order_relaxed );
            const uint8_t need = q[i].Need;
            if ( i == 0 || std::tie( stale, key ) < std::tie( bestStale, bestKey )
                 || ( stale == bestStale && key == bestKey && need > bestNeed ) ) {
                best = i; bestStale = stale; bestKey = key; bestNeed = need;
            }
        }
        Job job = std::move( q[best] );
        if ( best + 1 != q.size() ) q[best] = std::move( q.back() );
        q.pop_back();
        return job;
    }

    void WorkerMain( int index ) {
        SetThreadDescription( GetCurrentThread(), ( L"GD3D11-TexStream" + std::to_wstring( index ) ).c_str() );
        for ( ;; ) {
            Job job;
            {
                std::unique_lock lock( s_QueueMutex );
                s_QueueCv.wait( lock, [] { return s_Stop || !s_LowQueue.empty() || !s_FullQueue.empty(); } );
                if ( s_Stop ) return;
                job = TakeNext( !s_LowQueue.empty() ? s_LowQueue : s_FullQueue );
            }
            JobResult r{ job.E, job.Generation, job.Kind };
            r.Key = job.E->Key.load( std::memory_order_relaxed );
            if ( job.Generation == s_Generation.load( std::memory_order_acquire ) ) RunJob( job, r );   // else flushed meanwhile
            r.Target = std::move( job.Target );   // the last reference to a texture must not die on a worker
            std::scoped_lock lock( s_DoneMutex );
            s_Done.push_back( std::move( r ) );
        }
    }

    void EnsureWorkers() {
        if ( !s_Workers.empty() ) return;
        const int n = std::clamp( Settings().TextureStreamingThreads, 1, 8 );
        s_Stop = false;
        for ( int i = 0; i < n; ++i ) s_Workers.emplace_back( WorkerMain, i );
        Logging::Inf( "TextureStreamer: started {} worker threads", n );
    }

    uint32_t QualityCap() { return static_cast<uint32_t>( std::max( 32, Settings().textureMaxSize ) ); }

    bool FeedbackActive() { return s_FeedbackFrame && s_Frame - s_FeedbackFrame <= kFeedbackWaitFrames; }
    bool HasRecentNeed( const Entry& e ) { return e.NeedLog2 != 0xFF && s_Frame - e.NeedFrame <= kNeedHoldFrames; }

    /** Size the full chain should have: as large as drawn recently, within the quality cap and the file. */
    uint32_t TargetDim( const Entry& e ) {
        uint32_t dim = QualityCap();
        if ( HasRecentNeed( e ) ) dim = std::min( dim, std::max( kMinFullDim, 1u << e.NeedLog2 ) );
        return e.SrcDim ? std::min( dim, e.SrcDim ) : dim;
    }

    void Enqueue( const EntryPtr& e, JobKind kind, uint32_t maxDim = 0 ) {
        EnsureWorkers();
        Job job{ e, s_Generation.load(), kind, maxDim ? maxDim : QualityCap() };
        job.CapDim = QualityCap();
        job.Tiles = Settings().TextureStreamingTiles;
        if ( kind == JobKind::Full && e->Full && e->Full->IsTiled() ) {
            job.Target = e->Full;
            job.TileBase = e->TileBase;
            job.Maps = !e->Maps.Empty();   // a texture without maps never gains any by growing
        }
        if ( kind == JobKind::Full ) {
            job.MapCtx = AdditionalTextures::CaptureContext();
            job.Need = HasRecentNeed( *e ) ? static_cast<uint8_t>( e->NeedLog2 + 1 ) : 0;
        }
        {
            std::scoped_lock lock( s_QueueMutex );
            ( kind == JobKind::Low ? s_LowQueue : s_FullQueue ).push_back( std::move( job ) );
        }
        s_QueueCv.notify_one();
    }

    void Bury( std::shared_ptr<GfxTexture> tex, AdditionalTextures::Set maps = {} ) {
        if ( tex || !maps.Empty() ) s_Graveyard.push_back( { s_Frame, std::move( tex ), std::move( maps ) } );
    }

    /** Key for a zCTexture, or empty if ZENGIN must keep loading it (procedural, tiled, unnamed). */
    std::string_view KeyOf( zCTexture* tex ) {
        if ( !tex ) return {};
        const unsigned char flags = *reinterpret_cast<unsigned char*>( reinterpret_cast<char*>( tex ) + GothicMemoryLocations::zCTexture::Offset_Flags );
        if ( flags & 0x0C ) return {};   // changingRealtime | isTextureTile
        return TextureHeaders::KeyOf( tex );
    }

    Result Fill( const Entry& e, Resident& out ) {
        if ( e.St.load( std::memory_order_acquire ) == State::Unsupported ) return Result::NotStreamed;
        out.Diffuse = e.PubDiffuse.load( std::memory_order_acquire );
        if ( !out.Diffuse ) return Result::Pending;
        out.Normal = e.PubNormal.load( std::memory_order_acquire );
        out.FxMaterial = e.PubFxMaterial.load( std::memory_order_acquire );
        out.Fx = e.PubFx.load( std::memory_order_acquire );
        out.Height = e.PubHeight.load( std::memory_order_acquire );
        out.FullRes = e.PubFull.load( std::memory_order_acquire );
        return Result::Ready;
    }

    /** Tiled texture mip that is `dim` or the next size below it. */
    uint32_t TiledMipFor( const Entry& e, uint32_t dim ) {
        uint32_t m = 0;
        while ( m + 1 < e.ResMips && ( e.ResDim >> m ) > dim ) ++m;
        return m;
    }

    /** Tiled: shows mips from `mip` down and releases the ones above (shrink) right away; no reload. */
    void SetTiledMip( Entry& e, uint32_t mip ) {
        e.Full->SetResidentMip( mip );
        const uint64_t bytes = e.Full->GetResidentBytes();
        s_FullBytes = s_FullBytes - e.FullBytes + bytes;
        e.FullBytes = bytes;
        e.FullDim = std::max( 1u, e.ResDim >> mip );
    }

    /** Gives the entry new maps (accounted in the budget); returns the old ones to bury once readers moved on. */
    AdditionalTextures::Set SwapMaps( Entry& e, AdditionalTextures::Set maps ) {
        s_FullBytes -= e.MapBytes;
        AdditionalTextures::Set old = std::move( e.Maps );
        e.Maps = std::move( maps );
        e.MapBytes = AdditionalTextures::BytesOf( e.Maps );
        s_FullBytes += e.MapBytes;
        return old;
    }

    void Evict( Entry& e ) {
        s_FullBytes -= e.FullBytes + e.MapBytes;
        e.FullBytes = 0;
        e.MapBytes = 0;
        e.FullDim = 0;
        std::shared_ptr<GfxTexture> full = std::move( e.Full );
        AdditionalTextures::Set maps = std::move( e.Maps );
        e.Maps = {};
        e.Publish();   // readers switch to the low copy before the full one is buried
        Bury( std::move( full ), std::move( maps ) );
        s_Evicted.fetch_add( 1, std::memory_order_relaxed );
    }
}

bool IsActive() {
    return !s_ShutDown && Engine::GAPI && Engine::IsModernBackend() && Settings().TextureStreaming;
}

Result Request( zCTexture* tex, Resident& out ) {
    if ( !IsActive() ) return Result::NotStreamed;
    if ( GetCurrentThreadId() != Engine::GAPI->GetMainThreadID() ) return Peek( tex, out );   // the map has one writer
    const std::string_view key = KeyOf( tex );
    if ( key.empty() ) return Result::NotStreamed;

    EntryPtr e;
    if ( auto it = s_Entries.find( key ); it != s_Entries.end() ) {   // main thread is the only writer: no lock to read
        e = it->second;
    } else {
        e = std::make_shared<Entry>();
        e->Name = std::string( key );
        // The header (usually prefetched at world load) settles alpha and whether we can load it at all before any
        // pixels arrive, so the first frame already draws the texture with the right alpha handling.
        const TextureHeaders::Info info = TextureHeaders::Get( key );
        e->HasAlpha = info.HasAlpha;
        e->SrcDim = std::max( info.Width, info.Height );
        e->St.store( info.Valid ? State::Known : State::Unsupported, std::memory_order_release );
        {
            std::unique_lock lock( s_MapMutex );
            s_Entries.emplace( e->Name, e );
        }
    }
    e->LastUsedFrame = s_Frame;
    {
        const float key = TextureLoadPriority::CurrentKey();
        if ( e->KeyFrame.load( std::memory_order_relaxed ) != s_Frame ) {
            e->Key.store( key, std::memory_order_relaxed );
            e->KeyFrame.store( s_Frame, std::memory_order_relaxed );
        } else if ( key < e->Key.load( std::memory_order_relaxed ) ) {
            e->Key.store( key, std::memory_order_relaxed );
        }
    }

    const State st = e->St.load( std::memory_order_relaxed );
    if ( st == State::Unsupported ) return Result::NotStreamed;
    if ( st == State::Known ) {
        // ZENGIN sets hasAlpha in CacheInNamed, which never runs for a streamed texture. A cached-out texture is not
        // in ZENGIN's hands, so the main thread can write the bit.
        if ( e->HasAlpha && !tex->HasAlphaChannel() && tex->GetCacheState() == zRES_CACHED_OUT ) {
            *reinterpret_cast<unsigned char*>( reinterpret_cast<char*>( tex ) + GothicMemoryLocations::zCTexture::Offset_Flags )
                |= GothicMemoryLocations::zCTexture::Mask_FlagHasAlpha;
        }
        if ( !e->Low && !e->Full ) {
            if ( !e->LowQueued ) {   // first use, or a small texture whose only copy was evicted
                e->LowQueued = true;
                Enqueue( e, JobKind::Low );
            }
        } else if ( !e->Full && !e->FullQueued && !e->LowQueued ) {
            // With feedback running, give the small mips a few frames to be drawn so the first full load is sized.
            if ( !FeedbackActive() || HasRecentNeed( *e ) || s_Frame - e->LowFrame >= kFeedbackWaitFrames ) {
                e->FullQueued = true;
                Enqueue( e, JobKind::Full, TargetDim( *e ) );
            }
        } else if ( e->Full && !e->FullQueued && !e->LowQueued
                    && ( e->ResDim ? std::min( TargetDim( *e ), e->ResDim ) : TargetDim( *e ) ) > e->FullDim ) {
            e->FullQueued = true;   // drawn larger than loaded: grow
            Enqueue( e, JobKind::Full, TargetDim( *e ) );
        }
    }
    return Fill( *e, out );
}

Result Peek( zCTexture* tex, Resident& out ) {
    if ( !IsActive() ) return Result::NotStreamed;
    const std::string_view key = KeyOf( tex );
    if ( key.empty() ) return Result::NotStreamed;
    std::shared_lock lock( s_MapMutex );
    auto it = s_Entries.find( key );
    return it == s_Entries.end() ? Result::Pending : Fill( *it->second, out );
}

void OnBeginFrame() {
    if ( s_ShutDown ) return;
    ZoneScopedN( "TextureStreamer::OnBeginFrame" );
    ++s_Frame;
    s_FrameShared.store( s_Frame, std::memory_order_relaxed );

    std::erase_if( s_Graveyard, []( const Grave& g ) { return s_Frame - g.Frame > kGraveyardFrames; } );

    std::vector<JobResult> done;
    {
        std::scoped_lock lock( s_DoneMutex );
        done.swap( s_Done );
    }
    const uint32_t gen = s_Generation.load();
    if ( TextureLoadPriority::LogEnabled() && !done.empty() ) {
        uint32_t low = 0, full = 0;
        double sum = 0.0;
        float maxKey = 0.0f;
        for ( const JobResult& r : done ) {
            ( r.Kind == JobKind::Low ? low : full ) += 1;
            sum += std::sqrt( std::min( r.Key, 1.0e12f ) ) * 0.01;
            maxKey = std::max( maxKey, r.Key );
        }
        const Stats st = GetStats();
        Logging::Inf( "TexStream f{} done {} low / {} full, dist avg {:.1f} max {:.1f} m, queued {} low / {} full",
            s_Frame, low, full, sum / done.size(), std::sqrt( std::min( maxKey, 1.0e12f ) ) * 0.01f, st.QueuedLow, st.QueuedFull );
    }
    for ( JobResult& r : done ) {
        if ( r.Generation != gen ) continue;   // flushed: the texture dies here, nothing references it
        Entry& e = *r.E;
        ( r.Queued == JobKind::Low ? e.LowQueued : e.FullQueued ) = false;
        if ( r.Target ) {   // tiled grow
            if ( r.Grown && r.Target == e.Full ) {
                const uint32_t before = e.FullDim;
                SetTiledMip( e, r.ResidentMip );
                if ( r.MapsLoaded ) {   // readers switch to the resized maps before the old ones are buried
                    AdditionalTextures::Set old = SwapMaps( e, std::move( r.Maps ) );
                    e.Publish();
                    Bury( nullptr, std::move( old ) );
                }
                if ( e.FullDim <= before ) continue;   // a trim's map job
                s_Grown.fetch_add( 1, std::memory_order_relaxed );
                s_FullLoadMicros.fetch_add( static_cast<uint64_t>( r.Ms * 1000.0 ), std::memory_order_relaxed );
                s_LoadedFull.fetch_add( 1, std::memory_order_relaxed );
            }
            continue;
        }

        // A failed first load hands the texture back to ZENGIN; a failed full load is retried by Request.
        if ( r.Unsupported || ( !r.Texture && r.Queued == JobKind::Low && !e.Low && !e.Full ) ) {
            e.St.store( State::Unsupported, std::memory_order_release );
            continue;
        }
        if ( !r.Texture ) continue;
        e.HasAlpha = r.HasAlpha;
        if ( r.Kind == JobKind::Low ) {
            Bury( std::move( e.Low ) );
            e.Low = std::move( r.Texture );
            e.LowFrame = s_Frame;
            s_LoadedLow.fetch_add( 1, std::memory_order_relaxed );
        } else {
            AdditionalTextures::Set oldMaps = SwapMaps( e, std::move( r.Maps ) );
            if ( e.Full ) s_FullBytes -= e.FullBytes;   // grown or trimmed: the new chain replaces the old one
            Bury( std::move( e.Full ), std::move( oldMaps ) );
            e.Full = std::move( r.Texture );
            e.TileBase = r.TileBase;
            e.ResDim = r.Tiled ? r.ResDim : 0;
            e.ResMips = r.Tiled ? r.ResMips : 0;
            e.FullDim = r.Dim;
            e.FullBytes = r.Bytes;
            s_FullBytes += r.Bytes;
            s_LoadedFull.fetch_add( 1, std::memory_order_relaxed );
            s_FullLoadMicros.fetch_add( static_cast<uint64_t>( r.Ms * 1000.0 ), std::memory_order_relaxed );
        }
        e.Publish();
        e.St.store( State::Known, std::memory_order_release );
    }

    // Activity summary every ~10 s while textures load, for logs from automated runs.
    static uint64_t s_LastLoggedLoads = 0;
    if ( s_Frame % 600 == 0 && s_LoadedLow + s_LoadedFull != s_LastLoggedLoads ) {
        s_LastLoggedLoads = s_LoadedLow + s_LoadedFull;
        const Stats st = GetStats();
        const AdditionalTextures::Stats ms = AdditionalTextures::GetStats();
        Logging::Inf( "TextureStreamer: {} textures, {} full ({} tiled, {:.0f} MB), maps {} ({} smaller, {:.0f} MB), {} not ours, queued {}/{}, loaded {}/{} (avg full {:.2f} ms), grown {}, evicted {}, trimmed {}, feedback {} ({} textures; now {} of {} used)",
            st.Entries, st.FullResident, st.Tiled, st.FullBytes / 1048576.0, ms.Count, ms.Reduced, ms.Bytes / 1048576.0, st.Unsupported, st.QueuedLow, st.QueuedFull,
            st.LoadedLowTotal, st.LoadedFullTotal, st.AvgFullLoadMs, st.GrownTotal, st.EvictedTotal, st.TrimmedTotal,
            st.FeedbackActive ? "on" : "off", st.WithFeedback, st.FeedbackNow, st.UsedNow );
    }

    // Over budget: first reload smaller the chains that are larger than they are drawn (a mip level or more), then
    // drop the least recently used full chains; their small mips stay.
    const uint64_t budget = static_cast<uint64_t>( std::max( 64, Settings().TextureStreamingBudgetMB ) ) * 1024 * 1024;
    uint64_t pendingSavings = 0;
    if ( s_FullBytes > budget && FeedbackActive() ) {
        struct Trim { EntryPtr E; uint64_t Savings; };
        std::vector<Trim> trims;
        for ( auto& [name, e] : s_Entries ) {
            if ( !e->Full || e->FullQueued || e->LowQueued || !HasRecentNeed( *e ) ) continue;
            const uint32_t target = TargetDim( *e );
            if ( target * 2 > e->FullDim ) continue;
            const double ratio = static_cast<double>( target ) / e->FullDim;
            trims.push_back( { e, static_cast<uint64_t>( ( e->FullBytes + e->MapBytes ) * ( 1.0 - ratio * ratio ) ) } );
        }
        std::sort( trims.begin(), trims.end(), []( const Trim& a, const Trim& b ) { return a.Savings > b.Savings; } );
        for ( const Trim& t : trims ) {
            if ( s_FullBytes - pendingSavings <= budget ) break;
            s_Trimmed.fetch_add( 1, std::memory_order_relaxed );
            if ( t.E->Full->IsTiled() ) {
                SetTiledMip( *t.E, TiledMipFor( *t.E, TargetDim( *t.E ) ) );
                if ( !t.E->Maps.Empty() ) {   // the mips are released already; a job shrinks the maps to match
                    t.E->FullQueued = true;
                    Enqueue( t.E, JobKind::Full, TargetDim( *t.E ) );
                }
                continue;
            }
            t.E->FullQueued = true;
            Enqueue( t.E, JobKind::Full, TargetDim( *t.E ) );
            pendingSavings += t.Savings;
        }
    }
    if ( s_FullBytes - std::min( s_FullBytes, pendingSavings ) > budget ) {
        std::vector<Entry*> candidates;
        for ( auto& [name, e] : s_Entries ) {
            if ( e->Full && e->Low && !e->FullQueued && s_Frame - e->LastUsedFrame > kKeepFrames ) candidates.push_back( e.get() );
        }
        std::sort( candidates.begin(), candidates.end(), []( const Entry* a, const Entry* b ) { return a->LastUsedFrame < b->LastUsedFrame; } );
        for ( Entry* e : candidates ) {
            if ( s_FullBytes - std::min( s_FullBytes, pendingSavings ) <= budget ) break;
            Evict( *e );
        }
    }
}

void ApplyMipFeedback( const uint32_t* needBySlot, uint32_t slotCount, uint32_t ( *slotOf )( GfxTexture* ) ) {
    if ( !IsActive() ) return;
    ZoneScopedN( "TextureStreamer::ApplyMipFeedback" );
    s_FeedbackFrame = s_Frame;
    for ( auto& [name, e] : s_Entries ) {
        uint32_t v = 0;
        for ( GfxTexture* t : { e->Low.get(), e->Full.get() } ) {
            const uint32_t slot = t ? slotOf( t ) : UINT32_MAX;
            if ( slot < slotCount ) v = std::max( v, needBySlot[slot] );
        }
        if ( !v ) continue;
        const uint8_t need = static_cast<uint8_t>( std::min( v - 1, 15u ) );
        // A smaller value only takes over once the larger one has aged out (kNeedHoldFrames without being seen).
        if ( HasRecentNeed( *e ) && need < e->NeedLog2 ) continue;
        e->NeedLog2 = need;
        e->NeedFrame = s_Frame;
    }
}

void Flush() {
    s_Generation.fetch_add( 1 );
    {
        std::scoped_lock lock( s_QueueMutex );
        s_LowQueue.clear();
        s_FullQueue.clear();
    }
    std::unordered_map<std::string, EntryPtr, NameHash, std::equal_to<>> old;
    {
        std::unique_lock lock( s_MapMutex );
        old.swap( s_Entries );
    }
    for ( auto& [name, e] : old ) {
        e->PubDiffuse.store( nullptr, std::memory_order_release );
        Bury( std::move( e->Low ) );
        Bury( std::move( e->Full ), std::move( e->Maps ) );
    }
    s_FullBytes = 0;
    if ( !old.empty() ) Logging::Inf( "TextureStreamer: flushed {} textures", old.size() );
}

void Shutdown() {
    {
        std::scoped_lock lock( s_QueueMutex );
        s_Stop = true;
        s_LowQueue.clear();
        s_FullQueue.clear();
    }
    s_QueueCv.notify_all();
    for ( std::thread& t : s_Workers ) t.join();
    s_Workers.clear();
    Flush();
    {
        std::scoped_lock lock( s_DoneMutex );
        s_Done.clear();
    }
    s_Graveyard.clear();
    s_ShutDown = true;
}

Stats GetStats() {
    Stats s;
    s.Entries = static_cast<uint32_t>( s_Entries.size() );
    for ( auto& [name, e] : s_Entries ) {
        if ( e->Full ) ++s.FullResident;
        if ( e->Full && e->Full->IsTiled() ) ++s.Tiled;
        if ( e->St.load( std::memory_order_relaxed ) == State::Unsupported ) ++s.Unsupported;
    }
    {
        std::scoped_lock lock( s_QueueMutex );
        s.QueuedLow = static_cast<uint32_t>( s_LowQueue.size() );
        s.QueuedFull = static_cast<uint32_t>( s_FullQueue.size() );
    }
    s.FullBytes = s_FullBytes;
    s.LoadedLowTotal = s_LoadedLow.load();
    s.LoadedFullTotal = s_LoadedFull.load();
    s.EvictedTotal = s_Evicted.load();
    s.TrimmedTotal = s_Trimmed.load();
    s.GrownTotal = s_Grown.load();
    s.FeedbackActive = FeedbackActive();
    for ( auto& [name, e] : s_Entries ) {
        s.WithFeedback += HasRecentNeed( *e );
        s.UsedNow += s_Frame - e->LastUsedFrame <= 2;
        s.FeedbackNow += e->NeedLog2 != 0xFF && s_Frame - e->NeedFrame <= 4;
    }
    s.AvgFullLoadMs = s.LoadedFullTotal ? s_FullLoadMicros.load() / 1000.0 / static_cast<double>( s.LoadedFullTotal ) : 0.0;
    return s;
}
}
