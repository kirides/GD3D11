#include "pch.h"
#include "TextureStreamer.h"
#include "ZTexFile.h"
#include "ZTexGztxHooks.h"
#include "AdditionalTextures.h"
#include "TextureHeaders.h"
#include "TextureMipCache.h"
#include "TextureLoadPriority.h"
#include "RHI/GpuDebug.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "GfxTexture.h"
#include "zCTexture.h"
#include "D3D7/MyDirectDrawSurface7.h"
#include "zFILE_VDFS.h"

#include <bit>
#include <shared_mutex>
#include <thread>
#include <condition_variable>

namespace TextureStreamer {
namespace {
    constexpr uint32_t kLowMaxDim = 64;            // the always-resident small mips
    constexpr uint32_t kKeepFrames = 120;          // a full chain used this recently is never evicted
    constexpr uint32_t kGraveyardFrames = 4;       // frames a replaced texture outlives readers on pool threads
    constexpr uint32_t kFeedbackWaitFrames = 6;    // a first full load waits this long for mip feedback
    constexpr uint32_t kRegrowFrames = 600;        // a grow this soon after a trim means the size keeps changing, ...
    constexpr uint32_t kRegrowKeepFrames = 1800;   // ... so the texture is left alone for this long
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
    constexpr uint32_t kItemKeepFrames = 1800;     // an inventory copy goes away this long after its last use
    constexpr size_t kScratchRetainBytes = 24ull * 1024 * 1024;
    constexpr char kCompiledDir[] = R"(\_WORK\DATA\TEXTURES\_COMPILED\)";

    enum class State : uint8_t { New, Unsupported, Known };
    enum class JobKind : uint8_t { Low, Full, Map };
    // Map jobs: which replacement map. Also their rank after the diffuse (Full = 0) within a distance band.
    enum MapKind : uint8_t { kMapNormal = 1, kMapFx = 2, kMapHeight = 3 };

    std::shared_ptr<SharedAdditionalTexture>& MapSlot( AdditionalTextures::Set& set, uint8_t kind ) {
        return kind == kMapNormal ? set.Normal : kind == kMapFx ? set.Fx : set.Height;
    }

    struct Entry {
        std::string Name;

        // Main thread only.
        std::unique_ptr<GfxTexture> Low;
        std::shared_ptr<GfxTexture> Full;   // shared with a grow job while one runs (tiled)
        AdditionalTextures::Set Maps;          // published: loaded maps (old ones stay until their successors load)
        AdditionalTextures::Set PendingMaps;   // resolved for the current full chain, waiting for their map job
        uint32_t LastUsedFrame = 0;
        uint64_t FullBytes = 0;
        uint64_t MapBytes = 0;      // the maps count toward the budget too
        uint32_t SrcDim = 0;        // larger side of mip 0 in the file (header)
        uint32_t FullDim = 0;       // larger side of the resident full chain's top mip
        uint32_t LowFrame = 0;      // frame the small mips were published
        uint32_t NeedFrame = 0;     // frame of the last mip feedback for this texture
        uint8_t NeedLog2 = 0xFF;    // largest log2 size drawn recently (0xFF = no feedback)
        float NeedKey = 0.0f;       // SeenKey when NeedLog2 was measured
        float SeenKey = -1.0f;      // squared distance of the latest request that knew it (-1 = none)
        uint32_t PlainFrame = 0;    // last request from a pass without mip feedback (0 = never)
        uint32_t TrimFrom = 0;      // FullDim and target of the last trim: if FullDim stayed, the file has no such mip
        uint32_t TrimTarget = 0;
        uint32_t TrimFrame = 0;     // last trim (0 = none since the last grow)
        uint32_t KeepUntil = 0;     // grew soon after a trim: no trim before this frame
        // Tiled full chain: the texture spans every mip up to the quality cap, the resident ones are mapped.
        uint32_t TileBase = 0;      // file mip of the texture's mip 0
        uint32_t ResDim = 0;        // larger side of the texture's mip 0
        uint32_t ResMips = 0;
        bool LowQueued = false;
        bool FullQueued = false;
        bool HasAlpha = false;
        bool Item = false;          // inventory copy (s_ItemEntries): Full only, no maps, not in the budget
        uint32_t AskedDim = 0;      // Item: size of the last load queued
        float DimPerTexel = 1.0f;   // Item: larger side / sqrt( width * height )
        bool MipsAsked = false;     // TextureMipCache was asked once for the mips the file lacks
        bool MipsReady = false;     // they exist now: reload the small mips, ...
        bool RemakeFull = false;    // ... then the full chain, as a new texture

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
        uint8_t Map = 0;                      // Map: MapKind
        std::shared_ptr<SharedAdditionalTexture> MapEntry;   // Map: what to load
        std::string MapName;                  // Map: file name
    };

    struct JobResult {
        EntryPtr E;
        uint32_t Generation;
        JobKind Queued;               // the queue it came from
        JobKind Kind = Queued;        // what it loaded: a small texture's low job loads it in full
        bool Unsupported = false;
        bool HasAlpha = false;
        bool MissingMips = false;     // TextureMipCache can create the mips the file lacks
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
        uint8_t Map = 0;              // Map job: MapKind
        std::shared_ptr<SharedAdditionalTexture> MapEntry;   // Map job: released on the main thread
    };

    struct NameHash {
        using is_transparent = void;
        size_t operator()( std::string_view s ) const { return std::hash<std::string_view>{}( s ); }
    };

    // Map: written by the main thread only, under the unique lock; Peek reads under the shared lock.
    std::shared_mutex s_MapMutex;
    std::unordered_map<std::string, EntryPtr, NameHash, std::equal_to<>> s_Entries;

    std::unordered_map<std::string, EntryPtr, NameHash, std::equal_to<>> s_ItemEntries;   // main thread only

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

    uint64_t s_Regrown = 0;   // grown soon after a trim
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
        is its top), so they follow its size: drawn small, all of its maps are small too. Only resolved here (file
        probes); each map then loads in a job of its own, after the diffuse textures at the same distance. */
    AdditionalTextures::Set ResolveMaps( const Job& job, uint32_t diffuseFirst ) {
        return AdditionalTextures::Resolve( job.E->Name, job.MapCtx, diffuseFirst );
    }

    /** Format 90: the GZTX envelope in the -C.TEX, every format at full quality (never tiled). */
    void RunGztxJob( Job& job, JobResult& r, zFILE_VDFS& file, long fileSize, std::chrono::steady_clock::time_point start ) {
        thread_local std::vector<uint8_t> t_Tables, t_Packed, t_Chain;
        thread_local TextureZstd::DecodeBuffers t_Bufs;
        TextureZstd::View v;
        if ( !ZTex::ReadGztx( file, fileSize, t_Tables, v ) ) {
            ZTexGztxHooks::NoteStreamed( false );
            r.Unsupported = true;   // ZenGin's path (our hooks) gets to fail it
            return;
        }
        const TextureZstd::FileHeader& g = *v.Header;
        r.HasAlpha = ( g.Flags & TextureZstd::FlagHasAlpha ) != 0;
        auto firstFitting = [&]( uint32_t maxDim ) {
            uint32_t m = 0;
            while ( m + 1 < g.MipCount && ( TextureZstd::MipDim( g.Width, m ) > maxDim || TextureZstd::MipDim( g.Height, m ) > maxDim ) ) ++m;
            return m;
        };
        const uint32_t lowFirst = firstFitting( kLowMaxDim );
        const bool full = job.Kind == JobKind::Full || lowFirst == 0;
        r.Kind = full ? JobKind::Full : JobKind::Low;
        uint32_t first = full ? firstFitting( job.MaxDim ) : lowFirst;
        // BC needs the top mip to be whole blocks unless it is the full texture
        if ( TextureZstd::BlockBytes( v.Format ) )
            while ( first > 0 && ( TextureZstd::MipDim( g.Width, first ) % 4 || TextureZstd::MipDim( g.Height, first ) % 4 ) ) --first;
        const uint32_t count = g.MipCount - first;

        // One read of the frames those mips need (smallest mips first in the payload).
        uint64_t lo = UINT64_MAX, hi = 0;
        for ( uint32_t i = 0; i < g.FrameCount; ++i ) {
            const TextureZstd::Frame& f = v.Frames[i];
            if ( f.FirstSubresource + ( f.Dest == TextureZstd::DestRows ? 1 : f.SubresourceCount ) <= first ) continue;
            lo = std::min( lo, f.FileOffset );
            hi = std::max( hi, f.FileOffset + f.CompressedBytes );
        }
        bool ok = lo < hi && file.Seek( static_cast<long>( sizeof( ZTex::Header ) + lo ) ) == zERROR_NONE &&
                  ReadInto( &file, t_Packed, static_cast<size_t>( hi - lo ) );
        auto readFrame = [&]( const TextureZstd::Frame& f, std::vector<uint8_t>& ) -> const uint8_t* { return t_Packed.data() + ( f.FileOffset - lo ); };
        ok = ok && TextureZstd::DecodeTight( v, first, count, t_Chain, 0, readFrame, t_Bufs );

        std::unique_ptr<GfxTexture> tex;
        const INT2 size( static_cast<int>( TextureZstd::MipDim( g.Width, first ) ), static_cast<int>( TextureZstd::MipDim( g.Height, first ) ) );
        if ( ok && ( Engine::GraphicsEngine->CreateTexture( tex ), tex ) &&
             tex->Init( size, static_cast<GfxTexture::ETextureFormat>( v.Format ), count, t_Chain.data(), job.E->Name ) == XR_SUCCESS ) {
            r.Texture = std::move( tex );
            r.Dim = static_cast<uint32_t>( std::max( size.x, size.y ) );
            r.Bytes = t_Chain.size();
            if ( full ) {
                r.Maps = ResolveMaps( job, first );
                r.MapsLoaded = true;
            }
        } else {
            Logging::Wrn( "TextureStreamer: zstd texture {} failed", job.E->Name );
        }
        ZTexGztxHooks::NoteStreamed( r.Texture != nullptr );
        TrimScratch( t_Packed );
        TrimScratch( t_Chain );
        r.Ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
    }

    void RunJob( Job& job, JobResult& r ) {
        ZoneScopedN( "TextureStreamer Job" );
        thread_local std::vector<uint8_t> t_Pixels;
        thread_local std::vector<uint8_t> t_Chain;

        const auto start = std::chrono::steady_clock::now();
        if ( job.Kind == JobKind::Map ) {
            r.Map = job.Map;
            AdditionalTextures::Load( job.MapEntry, job.MapName, t_Pixels );
            TrimScratch( t_Pixels );
            r.Ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
            return;
        }
        const std::string path = std::string( kCompiledDir ) + job.E->Name + "-C.TEX";

        zFILE_VDFS::Ptr file = zFILE_VDFS::Create( path );
        if ( !file || !file->Exists() || file->Open( false ) != zERROR_NONE ) {
            r.Unsupported = true;   // no compiled file (TGA-only mod texture): ZENGIN converts it
            return;
        }

        ZTex::Header h{};
        ZTex::Layout layout{};
        const long fileSize = file->Size();
        if ( file->Read( &h, sizeof( h ) ) == sizeof( h ) && ZTex::IsValid( h ) && h.Format == TextureZstd::kZTexFormat && !job.Target ) {
            RunGztxJob( job, r, *file, fileSize, start );
            file->Close();
            return;
        }
        file->Seek( 0 );
        if ( file->Read( &h, sizeof( h ) ) != sizeof( h ) || !ZTex::IsValid( h ) || !ZTex::Describe( h.Format, layout )
            || static_cast<size_t>( fileSize ) != sizeof( h ) + ZTex::SrcTailBytes( h, layout, 0 ) ) {
            file->Close();
            r.Unsupported = true;
            return;
        }
        r.HasAlpha = layout.HasAlpha;

        // Created mips count as the file's own from here on; t_Mips holds them, smallest first.
        thread_local std::vector<uint8_t> t_Mips;
        bool created = false;
        if ( TextureMipCache::Wants( layout.Gpu, h.Width, h.Height, h.MipCount ) ) {
            created = TextureMipCache::TryLoad( job.E->Name, layout.Gpu, h.Width, h.Height,
                [&]( std::vector<uint8_t>& pixels ) { return ReadInto( file.get(), pixels, ZTex::SrcTailBytes( h, layout, 0 ) ); }, t_Mips );
            r.MissingMips = !created;
            if ( created ) h.MipCount = TextureMipCache::ChainMips( h.Width, h.Height );
            file->Seek( sizeof( h ) );
        }
        auto readTail = [&]( uint32_t firstMip ) {
            const size_t bytes = ZTex::SrcTailBytes( h, layout, firstMip );
            if ( !created ) return ReadInto( file.get(), t_Pixels, bytes );
            t_Pixels.assign( t_Mips.begin(), t_Mips.begin() + std::min( bytes, t_Mips.size() ) );
            if ( firstMip > 0 ) return true;
            const size_t top = ZTex::SrcMipBytes( h, layout, 0 );   // mip 0 is all the file has
            t_Pixels.resize( bytes );
            return file->Read( t_Pixels.data() + bytes - top, static_cast<long>( top ) ) == static_cast<long>( top );
        };

        // Tiled grow: stream the mips from the wanted size up to what the texture has into it.
        if ( job.Target ) {
            r.Kind = JobKind::Full;
            r.Grown = true;
            const uint32_t first = std::max( job.TileBase, ZTex::FirstMipFitting( h, job.MaxDim ) );
            r.ResidentMip = first - job.TileBase;
            r.Dim = std::max( ZTex::MipDim( h.Width, first ), ZTex::MipDim( h.Height, first ) );
            bool ok = true;
            if ( r.ResidentMip < job.Target->GetResidentMip() ) {   // else already there (packed tail): just show it
                ok = readTail( first );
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
                r.Maps = ResolveMaps( job, first );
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
        const bool ok = readTail( first );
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
            r.Maps = ResolveMaps( job, first );
            r.MapsLoaded = true;
        }

        r.Ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
    }

    constexpr uint32_t kStaleFrames = 3;   // a texture not requested this long goes behind every requested one

    /** Distance band of a priority key: 0 up to 4 m, then one band per doubling (4-8 m, 8-16 m, ...). Fine where it
        matters and coarse far away, so a band holds the diffuse textures of everything around one distance, which
        all go before that band's maps; exact distances would almost never tie. */
    uint32_t DistanceBand( float key ) {
        const float meters = std::sqrt( std::max( 0.0f, key ) ) * 0.01f;
        if ( !( meters >= 4.0f ) ) return 0;
        return 1 + static_cast<uint32_t>( std::min( 60.0f, std::log2( meters / 4.0f ) ) );
    }

    /** Queue lock held: removes and returns the most urgent job of `q` - textures requested lately first, then by
        distance band, then diffuse > normal > ORM > height, then the nearest, then (full chains) the one drawn
        largest. Re-keyed on every pick, so camera moves count. */
    Job TakeNext( std::vector<Job>& q ) {
        if ( !Settings().TextureLoadNearFirst ) {   // first come, first served
            Job job = std::move( q.front() );
            q.erase( q.begin() );
            return job;
        }
        const uint32_t frame = s_FrameShared.load( std::memory_order_relaxed );
        size_t best = 0;
        std::tuple<bool, uint32_t, uint8_t, float, int> bestRank;
        for ( size_t i = 0; i < q.size(); ++i ) {
            const Entry& e = *q[i].E;
            const bool stale = frame - e.KeyFrame.load( std::memory_order_relaxed ) > kStaleFrames;
            const float key = e.Key.load( std::memory_order_relaxed );
            const std::tuple<bool, uint32_t, uint8_t, float, int> rank( stale, DistanceBand( key ), q[i].Map, key, -int( q[i].Need ) );
            if ( i == 0 || rank < bestRank ) {
                best = i;
                bestRank = rank;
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
            r.MapEntry = std::move( job.MapEntry );
            std::scoped_lock lock( s_DoneMutex );
            s_Done.push_back( std::move( r ) );
        }
    }

    void EnsureWorkers() {
        // Inventory copies alone get by with one worker.
        const int n = Settings().TextureStreaming ? std::clamp( Settings().TextureStreamingThreads, 1, 8 ) : 1;
        const int have = static_cast<int>( s_Workers.size() );
        if ( have >= n ) return;
        if ( !have ) s_Stop = false;
        for ( int i = have; i < n; ++i ) s_Workers.emplace_back( WorkerMain, i );
        Logging::Inf( "TextureStreamer: started {} worker threads", n );
    }

    uint32_t QualityCap() { return static_cast<uint32_t>( std::max( 32, Settings().textureMaxSize ) ); }

    bool FeedbackActive() { return s_FeedbackFrame && s_Frame - s_FeedbackFrame <= kFeedbackWaitFrames; }
    bool HasRecentNeed( const Entry& e ) { return e.NeedLog2 != 0xFF && s_Frame - e.NeedFrame <= kNeedHoldFrames; }

    /** Requested but not drawn (occluded, off screen, only casting shadows): the size it would likely be drawn at from
        here, so a turn of the camera finds it sharp. 0 = unknown. */
    uint32_t OffScreenDim( const Entry& e ) {
        if ( !s_FeedbackFrame || ( e.PlainFrame && s_Frame - e.PlainFrame <= kNeedHoldFrames ) ) return 0;
        if ( e.SeenKey < 0.0f ) return e.NeedLog2 != 0xFF ? 1u << e.NeedLog2 : kMinFullDim;   // shadow casters
        constexpr float kMinKey = 100.0f * 100.0f;   // 1 m
        const float key = std::max( e.SeenKey, kMinKey );
        float dim;
        if ( e.NeedLog2 != 0xFF ) {
            dim = std::ldexp( std::sqrt( ( e.NeedKey < 0.0f ? key : std::max( e.NeedKey, kMinKey ) ) / key ), e.NeedLog2 );
        } else {
            constexpr float kTextureSpan = 300.0f;   // never drawn yet: assume the texture covers 3 m
            const float focal = 0.8f * static_cast<float>( Engine::GraphicsEngine->GetResolution().y );
            dim = focal * kTextureSpan / std::sqrt( key );
        }
        return std::bit_ceil( static_cast<uint32_t>( std::clamp( dim * 0.75f, 1.0f, 16384.0f ) ) );   // nearest power of two
    }

    /** Size the full chain should have: as large as drawn recently, within the quality cap and the file. */
    uint32_t TargetDim( const Entry& e ) {
        uint32_t dim = QualityCap();
        const uint32_t need = HasRecentNeed( e ) ? 1u << e.NeedLog2 : OffScreenDim( e );
        if ( need ) dim = std::min( dim, std::max( kMinFullDim, need ) );
        return e.SrcDim ? std::min( dim, e.SrcDim ) : dim;
    }

    /** `remake`: a full job builds a new texture even if the current one is tiled and could grow. */
    void Enqueue( const EntryPtr& e, JobKind kind, uint32_t maxDim = 0, bool remake = false ) {
        EnsureWorkers();
        Job job{ e, s_Generation.load(), kind, maxDim ? maxDim : QualityCap() };
        job.CapDim = QualityCap();
        job.Tiles = Settings().TextureStreamingTiles && !e->Item;
        if ( kind == JobKind::Full && !remake && e->Full && e->Full->IsTiled() ) {
            job.Target = e->Full;
            job.TileBase = e->TileBase;
            job.Maps = !e->Maps.Empty() || !e->PendingMaps.Empty();   // a texture without maps never gains any by growing
        }
        if ( kind == JobKind::Full ) {
            if ( e->Item ) job.MapCtx.AllowNormalmaps = false;
            else job.MapCtx = AdditionalTextures::CaptureContext();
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

    void EnqueueMap( const EntryPtr& e, uint8_t kind, const std::shared_ptr<SharedAdditionalTexture>& entry, std::string name ) {
        EnsureWorkers();
        Job job{ e, s_Generation.load(), JobKind::Map, 0 };
        job.Map = kind;
        job.MapEntry = entry;
        job.MapName = std::move( name );
        {
            std::scoped_lock lock( s_QueueMutex );
            s_FullQueue.push_back( std::move( job ) );
        }
        s_QueueCv.notify_one();
    }

    void RecountMapBytes( Entry& e ) {
        s_FullBytes -= e.MapBytes;
        e.MapBytes = AdditionalTextures::BytesOf( e.Maps );
        s_FullBytes += e.MapBytes;
    }

    /** Main thread: the maps resolved for a new or resized full chain. Each existing one loads in its own job and
        replaces its predecessor when done (OnMapLoaded); a kind the new set lacks goes away now. */
    void InstallMaps( const EntryPtr& ep, AdditionalTextures::Set maps ) {
        Entry& e = *ep;
        e.PendingMaps = std::move( maps );
        AdditionalTextures::Set old;
        for ( uint8_t kind : { kMapNormal, kMapFx, kMapHeight } ) {
            std::shared_ptr<SharedAdditionalTexture>& next = MapSlot( e.PendingMaps, kind );
            if ( !next ) {
                MapSlot( old, kind ) = std::move( MapSlot( e.Maps, kind ) );
                continue;
            }
            const char* suffix = kind == kMapNormal ? "_NORMAL.DDS" : kind == kMapFx ? e.PendingMaps.FxSuffix : "_HEIGHT.DDS";
            EnqueueMap( ep, kind, next, e.Name + suffix );
        }
        if ( old.Empty() ) return;
        RecountMapBytes( e );
        e.Publish();
        Bury( nullptr, std::move( old ) );
    }

    /** Main thread: a map job finished. Ignored if the entry moved on to other maps meanwhile. */
    void OnMapLoaded( Entry& e, uint8_t kind, std::shared_ptr<SharedAdditionalTexture>& loaded ) {
        std::shared_ptr<SharedAdditionalTexture>& pending = MapSlot( e.PendingMaps, kind );
        if ( !loaded || pending != loaded ) return;
        AdditionalTextures::Set old;
        MapSlot( old, kind ) = std::move( MapSlot( e.Maps, kind ) );
        MapSlot( e.Maps, kind ) = std::move( pending );
        if ( kind == kMapFx ) {
            e.Maps.FxMaterial = e.PendingMaps.FxMaterial;
            e.Maps.FxSuffix = e.PendingMaps.FxSuffix;
        }
        RecountMapBytes( e );
        e.Publish();   // readers switch to the new map before the old one is buried
        Bury( nullptr, std::move( old ) );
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
        out.Normal = IfContentReady( e.PubNormal.load( std::memory_order_acquire ) );
        out.FxMaterial = e.PubFxMaterial.load( std::memory_order_acquire );
        out.Fx = IfContentReady( e.PubFx.load( std::memory_order_acquire ) );
        out.Height = IfContentReady( e.PubHeight.load( std::memory_order_acquire ) );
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

    void Evict( Entry& e ) {
        s_FullBytes -= e.FullBytes + e.MapBytes;
        e.FullBytes = 0;
        e.MapBytes = 0;
        e.FullDim = 0;
        std::shared_ptr<GfxTexture> full = std::move( e.Full );
        AdditionalTextures::Set maps = std::move( e.Maps );
        e.Maps = {};
        e.PendingMaps = {};   // their jobs' results are ignored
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
        const bool known = key != TextureLoadPriority::kNeutralKey && key < TextureLoadPriority::kLowestKey;
        if ( known ) e->SeenKey = e->KeyFrame.load( std::memory_order_relaxed ) == s_Frame && e->SeenKey >= 0.0f ? std::min( e->SeenKey, key ) : key;
        if ( !TextureLoadPriority::CurrentHasMipFeedback() ) e->PlainFrame = s_Frame;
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
        if ( e->MipsReady && !e->LowQueued && !e->FullQueued ) {
            e->MipsReady = false;
            e->RemakeFull = e->Full != nullptr;
            e->LowQueued = true;
            Enqueue( e, JobKind::Low );
        } else if ( e->RemakeFull && e->Low && !e->LowQueued && !e->FullQueued ) {
            e->RemakeFull = false;
            e->FullQueued = true;
            Enqueue( e, JobKind::Full, TargetDim( *e ), true );
        } else if ( !e->Low && !e->Full ) {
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
            e->TrimFrom = 0;
            if ( e->TrimFrame && s_Frame - e->TrimFrame <= kRegrowFrames ) {
                e->KeepUntil = s_Frame + kRegrowKeepFrames;
                ++s_Regrown;
            }
            e->TrimFrame = 0;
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

Result RequestItem( zCTexture* tex, float texels, GfxTexture*& out ) {
    out = nullptr;
    if ( s_ShutDown || !Engine::GAPI || !Engine::IsModernBackend() ) return Result::NotStreamed;
    const std::string_view key = KeyOf( tex );
    if ( key.empty() ) return Result::NotStreamed;

    // ZENGIN already has it: no second copy.
    if ( tex->GetCacheState() == zRES_CACHED_IN ) {
        MyDirectDrawSurface7* surface = tex->GetSurface();
        if ( surface && surface->IsSurfaceReady() && surface->GetEngineTexture() ) {
            out = surface->GetEngineTexture();
            return Result::Ready;
        }
    }

    auto it = s_ItemEntries.find( key );
    if ( it == s_ItemEntries.end() ) {
        EntryPtr e = std::make_shared<Entry>();
        e->Name = std::string( key );
        e->Item = true;
        const TextureHeaders::Info info = TextureHeaders::Get( key );
        e->SrcDim = std::max( info.Width, info.Height );
        const bool valid = info.Valid && info.Width && info.Height;
        if ( valid ) e->DimPerTexel = e->SrcDim / std::sqrt( static_cast<float>( info.Width ) * info.Height );
        e->Key.store( 0.0f, std::memory_order_relaxed );
        e->St.store( valid ? State::Known : State::Unsupported, std::memory_order_release );
        it = s_ItemEntries.emplace( e->Name, std::move( e ) ).first;
    }
    const EntryPtr& e = it->second;
    if ( !e->Full ) e->LastUsedFrame = s_Frame;   // only a copy that isn't drawn may go
    if ( e->St.load( std::memory_order_relaxed ) == State::Unsupported ) return Result::NotStreamed;

    const uint32_t cap = std::min( QualityCap(), e->SrcDim );
    const float dim = texels * e->DimPerTexel;
    const uint32_t want = dim < static_cast<float>( cap ) ? std::min( cap, std::bit_ceil( std::max( kLowMaxDim, static_cast<uint32_t>( std::ceil( dim ) ) ) ) ) : cap;

    // The world's copy will do if its next larger mip exceeds `want`. Not a request, which would keep it alive.
    GfxTexture* fallback = nullptr;
    if ( auto world = s_Entries.find( key ); IsActive() && world != s_Entries.end() ) {
        const Entry& w = *world->second;
        if ( w.Full && w.FullDim * 2 > want ) {
            out = w.Full.get();
            return Result::Ready;
        }
        fallback = w.Full ? w.Full.get() : w.Low.get();
    }

    e->LastUsedFrame = s_Frame;
    e->KeyFrame.store( s_Frame, std::memory_order_relaxed );

    if ( e->MipsReady && !e->FullQueued ) {   // the size asked for exists now
        e->MipsReady = false;
        e->AskedDim = 0;
    }
    if ( !e->FullQueued && want > e->AskedDim ) {   // only ever grows
        e->AskedDim = want;
        e->FullQueued = true;
        Enqueue( e, JobKind::Full, want );
    }
    out = e->Full ? e->Full.get() : fallback;
    return out ? Result::Ready : Result::Pending;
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
        uint32_t maps = 0;
        for ( const JobResult& r : done ) {
            ( r.Kind == JobKind::Low ? low : r.Kind == JobKind::Map ? maps : full ) += 1;
            sum += std::sqrt( std::min( r.Key, 1.0e12f ) ) * 0.01;
            maxKey = std::max( maxKey, r.Key );
        }
        static const bool s_JobLog = GpuDebug::CommandLineHas( "-TEXPRIOJOBLOG" );
        if ( s_JobLog ) {   // one line per finished job, in completion order
            for ( const JobResult& r : done ) {
                const char* kind = r.Kind == JobKind::Low ? "low" : r.Kind == JobKind::Full ? "diffuse"
                    : r.Map == kMapNormal ? "normal" : r.Map == kMapFx ? "orm" : "height";
                Logging::Inf( "TexJob f{} {} band {} {:.1f} m {}", s_Frame, kind, DistanceBand( r.Key ),
                    std::sqrt( std::min( r.Key, 1.0e12f ) ) * 0.01f, r.E->Name );
            }
        }
        const Stats st = GetStats();
        Logging::Inf( "TexStream f{} done {} low / {} full / {} maps, dist avg {:.1f} max {:.1f} m, queued {} low / {} full",
            s_Frame, low, full, maps, sum / done.size(), std::sqrt( std::min( maxKey, 1.0e12f ) ) * 0.01f, st.QueuedLow, st.QueuedFull );
    }
    for ( JobResult& r : done ) {
        if ( r.Generation != gen ) continue;   // flushed: the texture dies here, nothing references it
        Entry& e = *r.E;
        if ( r.MissingMips && !e.MipsAsked ) {
            e.MipsAsked = true;
            TextureMipCache::Request( e.Name );
        }
        if ( e.Item ) {
            e.FullQueued = false;
            if ( r.Texture ) {
                Bury( std::move( e.Full ) );
                e.Full = std::move( r.Texture );
                e.FullDim = r.Dim;
                e.FullBytes = r.Bytes;
            } else if ( !e.Full ) {
                e.St.store( State::Unsupported, std::memory_order_release );   // ZENGIN's CacheIn takes over
            }
            continue;
        }
        if ( r.Queued == JobKind::Map ) {
            OnMapLoaded( e, r.Map, r.MapEntry );
            continue;
        }
        ( r.Queued == JobKind::Low ? e.LowQueued : e.FullQueued ) = false;
        if ( r.Target ) {   // tiled grow
            if ( r.Grown && r.Target == e.Full ) {
                const uint32_t before = e.FullDim;
                SetTiledMip( e, r.ResidentMip );
                if ( r.MapsLoaded ) InstallMaps( r.E, std::move( r.Maps ) );   // resized maps, loaded one by one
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
            if ( e.Full ) s_FullBytes -= e.FullBytes;   // grown or trimmed: the new chain replaces the old one
            Bury( std::move( e.Full ) );
            e.Full = std::move( r.Texture );
            e.TileBase = r.TileBase;
            e.ResDim = r.Tiled ? r.ResDim : 0;
            e.ResMips = r.Tiled ? r.ResMips : 0;
            e.FullDim = r.Dim;
            e.FullBytes = r.Bytes;
            s_FullBytes += r.Bytes;
            s_LoadedFull.fetch_add( 1, std::memory_order_relaxed );
            s_FullLoadMicros.fetch_add( static_cast<uint64_t>( r.Ms * 1000.0 ), std::memory_order_relaxed );
            e.Publish();   // the diffuse draws now; the maps follow by priority
            InstallMaps( r.E, std::move( r.Maps ) );
        }
        e.Publish();
        e.St.store( State::Known, std::memory_order_release );
    }

    std::erase_if( s_ItemEntries, []( auto& item ) {
        Entry& e = *item.second;
        if ( e.FullQueued || s_Frame - e.LastUsedFrame <= kItemKeepFrames ) return false;
        Bury( std::move( e.Full ) );
        return true;
        } );
    static size_t s_LastItemCount = 0;
    if ( s_Frame % 600 == 0 && s_ItemEntries.size() != s_LastItemCount ) {
        s_LastItemCount = s_ItemEntries.size();
        uint64_t bytes = 0, full = 0;
        size_t copies = 0;
        for ( const auto& [name, e] : s_ItemEntries ) {
            copies += e->Full != nullptr;
            bytes += e->FullBytes;
            const uint64_t ratio = e->FullDim ? std::max( 1u, std::min( QualityCap(), e->SrcDim ) / e->FullDim ) : 0;
            full += e->FullBytes * ratio * ratio;
        }
        Logging::Inf( "TextureStreamer: {} inventory textures, {:.1f} MB instead of {:.1f} MB", copies, bytes / 1048576.0, full / 1048576.0 );
    }

    // Activity summary every ~10 s while textures load, for logs from automated runs.
    static uint64_t s_LastLoggedLoads = 0;
    if ( s_Frame % 600 == 0 && s_LoadedLow + s_LoadedFull != s_LastLoggedLoads ) {
        s_LastLoggedLoads = s_LoadedLow + s_LoadedFull;
        const Stats st = GetStats();
        const AdditionalTextures::Stats ms = AdditionalTextures::GetStats();
        Logging::Inf( "TextureStreamer: {} textures, {} full ({} tiled, {:.0f} MB), maps {} ({} smaller, {:.0f} MB), {} not ours, queued {}/{}, loaded {}/{} (avg full {:.2f} ms), grown {}, evicted {}, trimmed {}, regrown {}, feedback {} ({} textures; now {} of {} used)",
            st.Entries, st.FullResident, st.Tiled, st.FullBytes / 1048576.0, ms.Count, ms.Reduced, ms.Bytes / 1048576.0, st.Unsupported, st.QueuedLow, st.QueuedFull,
            st.LoadedLowTotal, st.LoadedFullTotal, st.AvgFullLoadMs, st.GrownTotal, st.EvictedTotal, st.TrimmedTotal, s_Regrown,
            st.FeedbackActive ? "on" : "off", st.WithFeedback, st.FeedbackNow, st.UsedNow );
    }

    // Over budget: first reload smaller the chains that are larger than they are drawn or, hidden, would be, then
    // drop the least recently used full chains; their small mips stay.
    const uint64_t budget = static_cast<uint64_t>( std::max( 64, Settings().TextureStreamingBudgetMB ) ) * 1024 * 1024;
    uint64_t pendingSavings = 0;
    if ( s_FullBytes > budget && FeedbackActive() ) {
        struct Trim { EntryPtr E; uint64_t Savings; };
        std::vector<Trim> trims;
        for ( auto& [name, e] : s_Entries ) {
            if ( !e->Full || e->FullQueued || e->LowQueued || s_Frame < e->KeepUntil ) continue;
            if ( e->Low && s_Frame - e->LastUsedFrame > kKeepFrames ) continue;   // not even requested: evicted below
            const uint32_t target = TargetDim( *e );
            if ( target * 2 > e->FullDim || ( e->TrimFrom == e->FullDim && target >= e->TrimTarget ) ) continue;
            const double ratio = static_cast<double>( target ) / e->FullDim;
            trims.push_back( { e, static_cast<uint64_t>( ( e->FullBytes + e->MapBytes ) * ( 1.0 - ratio * ratio ) ) } );
        }
        std::sort( trims.begin(), trims.end(), []( const Trim& a, const Trim& b ) { return a.Savings > b.Savings; } );
        for ( const Trim& t : trims ) {
            if ( s_FullBytes - pendingSavings <= budget ) break;
            s_Trimmed.fetch_add( 1, std::memory_order_relaxed );
            t.E->TrimFrom = t.E->FullDim;
            t.E->TrimFrame = s_Frame;
            t.E->TrimTarget = TargetDim( *t.E );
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
        e->NeedKey = e->SeenKey;
        e->NeedFrame = s_Frame;
    }
}

void OnMipsReady( const std::string& name ) {
    if ( auto it = s_Entries.find( name ); it != s_Entries.end() ) it->second->MipsReady = true;
    if ( auto it = s_ItemEntries.find( name ); it != s_ItemEntries.end() ) it->second->MipsReady = true;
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
    for ( auto& [name, e] : s_ItemEntries ) Bury( std::move( e->Full ) );
    s_ItemEntries.clear();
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
