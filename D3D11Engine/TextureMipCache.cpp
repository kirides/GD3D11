#include "pch.h"
#include "TextureMipCache.h"
#include "TextureStreamer.h"
#include "ZTexFile.h"
#include "ZstdChunks.h"
#include "SqliteBlobStore.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "GfxTexture.h"
#include "zFILE_VDFS.h"
#include "D3D7/MyDirectDrawSurface7.h"

#include <DirectXTex.h>

#include <array>
#include <bit>
#include <condition_variable>
#include <deque>
#include <thread>

namespace TextureMipCache {
namespace {
    constexpr uint32_t kFormatVersion = 1;              // bump when the created mips change
    constexpr uint64_t kCacheLimitBytes = 256ull << 20;
    constexpr uint32_t kMaxDim = 8192;
    constexpr uint32_t kStripRows = 64;                 // mip 0 is decoded in strips: no full-size RGBA copy
    constexpr size_t kHashPartBytes = 256u << 10;       // a multiple of 8, so the hash equals that of the whole mip
    constexpr uint32_t kGraveyardFrames = 4;            // as TextureStreamer: readers on pool threads
    constexpr char kCompiledDir[] = R"(\_WORK\DATA\TEXTURES\_COMPILED\)";

    struct Job {
        std::string Name;
        MyDirectDrawSurface7* Surface = nullptr;   // holds a reference; null: for the streamer
        uint32_t Skip = 0;
    };
    struct Result {
        Job Source;
        bool Ok = false;
        std::unique_ptr<GfxTexture> Texture;       // with Surface only
    };

    std::mutex s_QueueMutex;
    std::condition_variable s_QueueCv;
    std::deque<Job> s_Queue;
    bool s_Stop = false;
    std::thread s_Worker;

    std::mutex s_DoneMutex;
    std::vector<Result> s_Done;

    std::mutex s_KeyMutex;
    std::unordered_map<std::string, CacheKey> s_Keys;   // by texture name, for this session

    // Main thread only
    std::vector<std::pair<uint32_t, std::unique_ptr<GfxTexture>>> s_Graveyard;
    uint32_t s_Frame = 0;
    bool s_ShutDown = false;

    std::atomic<uint32_t> s_Hits{ 0 }, s_Created{ 0 }, s_Failed{ 0 };
    std::atomic<uint64_t> s_CreateMicros{ 0 };
    uint32_t s_Replaced = 0;

    SqliteBlobStore& GetStore() {
        static SqliteBlobStore s_store( Engine::GAPI->GetStartDirectory() + R"(\system\GD3D11\cache\texmips.db)", kCacheLimitBytes );
        return s_store;
    }

    size_t MipBytes( uint32_t format, uint32_t width, uint32_t height, uint32_t mip ) {
        return DDS::SurfaceBytes( static_cast<DXGI_FORMAT>( format ), ZTex::MipDim( width, mip ), ZTex::MipDim( height, mip ) );
    }

    size_t CreatedBytes( uint32_t format, uint32_t width, uint32_t height ) {
        size_t n = 0;
        for ( uint32_t m = 1; m < ChainMips( width, height ); ++m ) n += MipBytes( format, width, height, m );
        return n;
    }

    CacheKeyHasher HasherFor( uint32_t format, uint32_t width, uint32_t height ) {
        CacheKeyHasher h( ( static_cast<uint64_t>( kFormatVersion ) << 32 ) | format );
        h.AddPod( ( static_cast<uint64_t>( width ) << 32 ) | height );
        return h;
    }

    CacheKey KeyFor( uint32_t format, uint32_t width, uint32_t height, const uint8_t* pixels, size_t bytes ) {
        CacheKeyHasher h = HasherFor( format, width, height );
        h.Add( pixels, bytes );
        return h.Finish();
    }

    // Record: "GTMC", version, the key's check half, then the mips (smallest first) packed by ZstdChunks.
    bool LoadRecord( const CacheKey& key, size_t bytes, std::vector<uint8_t>& mips ) {
        std::vector<uint8_t> blob;
        if ( !GetStore().TryGet( key.Row, blob ) || blob.size() < 16 || memcmp( blob.data(), "GTMC", 4 ) != 0 ) return false;
        uint32_t version = 0;
        uint64_t check = 0;
        memcpy( &version, blob.data() + 4, 4 );
        memcpy( &check, blob.data() + 8, 8 );
        return version == kFormatVersion && check == key.Check
            && ZstdChunks::Unpack( blob.data() + 16, blob.data() + blob.size(), mips, static_cast<uint32_t>( bytes ) ) && mips.size() == bytes;
    }

    void StoreRecord( const CacheKey& key, const std::vector<uint8_t>& mips ) {
        std::vector<uint8_t> blob( 16 );
        memcpy( blob.data(), "GTMC", 4 );
        memcpy( blob.data() + 4, &kFormatVersion, 4 );
        memcpy( blob.data() + 8, &key.Check, 8 );
        if ( ZstdChunks::Pack( mips, blob ) ) GetStore().Put( key.Row, blob.data(), blob.size() );
    }

    /** sRGB <-> 16-bit linear light. */
    struct Gamma {
        std::array<uint16_t, 256> ToLinear;
        std::vector<uint8_t> ToSrgb;
        Gamma() : ToSrgb( 65536 ) {
            for ( int i = 0; i < 256; ++i ) {
                const double c = i / 255.0;
                ToLinear[i] = static_cast<uint16_t>( std::lround( 65535.0 * ( c <= 0.04045 ? c / 12.92 : std::pow( ( c + 0.055 ) / 1.055, 2.4 ) ) ) );
            }
            for ( int i = 0; i < 65536; ++i ) {
                const double l = i / 65535.0;
                ToSrgb[i] = static_cast<uint8_t>( std::lround( 255.0 * ( l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow( l, 1.0 / 2.4 ) - 0.055 ) ) );
            }
        }
    };

    /** Halves `rows` RGBA rows of `width`: a box filter in linear light, colours weighted by alpha so that hidden
        colours of transparent texels don't bleed in. */
    void Halve( const Gamma& g, const uint8_t* src, size_t srcPitch, uint32_t width, uint32_t rows, uint8_t* dst ) {
        for ( uint32_t y = 0; y < rows; y += 2 ) {
            const uint8_t* line[2] = { src + y * srcPitch, src + ( y + 1 ) * srcPitch };
            for ( uint32_t x = 0; x < width; x += 2, dst += 4 ) {
                const uint8_t* t[4] = { line[0] + x * 4, line[0] + x * 4 + 4, line[1] + x * 4, line[1] + x * 4 + 4 };
                const uint32_t alpha = t[0][3] + t[1][3] + t[2][3] + t[3][3];
                for ( int c = 0; c < 3; ++c ) {
                    uint64_t sum = 0;
                    for ( const uint8_t* p : t ) sum += static_cast<uint64_t>( g.ToLinear[p[c]] ) * ( alpha ? p[3] : 1u );
                    const uint32_t weight = alpha ? alpha : 4u;
                    dst[c] = g.ToSrgb[static_cast<size_t>( ( sum + weight / 2 ) / weight )];
                }
                dst[3] = static_cast<uint8_t>( ( alpha + 2 ) / 4 );
            }
        }
    }

    using Histogram = std::array<uint32_t, 256>;

    void CountAlpha( const uint8_t* rgba, size_t texels, Histogram& h ) {
        for ( size_t i = 0; i < texels; ++i ) ++h[rgba[i * 4 + 3]];
    }

    /** Scales a mip's alpha so that as large a share of it passes the shaders' 0.5 alpha test as in mip 0. */
    void KeepCoverage( uint8_t* rgba, size_t texels, double coverage ) {
        Histogram h{};
        CountAlpha( rgba, texels, h );
        const size_t want = static_cast<size_t>( std::llround( coverage * static_cast<double>( texels ) ) );
        size_t passing = 0;
        int ref = 256;
        while ( ref > 1 && passing < want ) passing += h[--ref];   // the alpha that has to become 128
        if ( ref > 255 ) return;
        for ( size_t i = 0; i < texels; ++i ) {
            uint8_t& a = rgba[i * 4 + 3];
            a = static_cast<uint8_t>( std::min( 255, ( a * 128 + ref / 2 ) / ref ) );
        }
    }

    bool Create( uint32_t format, uint32_t width, uint32_t height, const uint8_t* pixels, std::vector<uint8_t>& mips ) {
        ZoneScopedN( "TextureMipCache::Create" );
        static const Gamma s_Gamma;
        const DXGI_FORMAT bc = static_cast<DXGI_FORMAT>( format );
        const uint32_t mipCount = ChainMips( width, height );
        mips.resize( CreatedBytes( format, width, height ) );

        std::vector<uint8_t> level( size_t( width / 2 ) * ( height / 2 ) * 4 );
        Histogram alpha{};
        const size_t rowPitch = MipBytes( format, width, height, 0 ) / ( height / 4 );
        for ( uint32_t y = 0; y < height; y += kStripRows ) {
            const uint32_t rows = std::min( kStripRows, height - y );
            const DirectX::Image strip{ width, rows, bc, rowPitch, rowPitch * ( rows / 4 ), const_cast<uint8_t*>( pixels ) + y / 4 * rowPitch };
            DirectX::ScratchImage rgba;
            if ( FAILED( DirectX::Decompress( strip, DXGI_FORMAT_R8G8B8A8_UNORM, rgba ) ) ) return false;
            const DirectX::Image& d = *rgba.GetImage( 0, 0, 0 );
            for ( uint32_t r = 0; r < rows; ++r ) CountAlpha( d.pixels + r * d.rowPitch, width, alpha );
            Halve( s_Gamma, d.pixels, d.rowPitch, width, rows, level.data() + size_t( y / 2 ) * ( width / 2 ) * 4 );
        }

        // Cutouts (nearly all texels opaque or clear) keep their coverage; soft alpha is just averaged.
        const size_t texels = size_t( width ) * height;
        size_t soft = 0, pass = 0;
        for ( int a = 0; a < 256; ++a ) {
            if ( a > 32 && a < 223 ) soft += alpha[a];
            if ( a >= 128 ) pass += alpha[a];
        }
        const bool cutout = pass > 0 && pass < texels && soft * 4 < texels;
        const double coverage = static_cast<double>( pass ) / static_cast<double>( texels );

        size_t end = mips.size();
        std::vector<uint8_t> scaled;
        for ( uint32_t m = 1; m < mipCount; ++m ) {
            const uint32_t w = width >> m, h = height >> m;
            uint8_t* from = level.data();
            if ( cutout ) {
                scaled.assign( level.begin(), level.begin() + size_t( w ) * h * 4 );
                KeepCoverage( scaled.data(), size_t( w ) * h, coverage );
                from = scaled.data();
            }
            const DirectX::Image image{ w, h, DXGI_FORMAT_R8G8B8A8_UNORM, size_t( w ) * 4, size_t( w ) * h * 4, from };
            DirectX::ScratchImage packed;
            if ( FAILED( DirectX::Compress( image, bc, DirectX::TEX_COMPRESS_DEFAULT, 0.5f, packed ) ) ) return false;
            const size_t bytes = MipBytes( format, width, height, m );
            if ( packed.GetPixelsSize() != bytes ) return false;
            end -= bytes;
            memcpy( mips.data() + end, packed.GetPixels(), bytes );
            if ( m + 1 < mipCount ) Halve( s_Gamma, level.data(), size_t( w ) * 4, w, h, level.data() );   // in place: writes trail reads
        }
        return true;
    }

    void Run( const Job& job, Result& r ) {
        ZoneScopedN( "TextureMipCache Job" );
        zFILE_VDFS::Ptr file = zFILE_VDFS::Create( std::string( kCompiledDir ) + job.Name + "-C.TEX" );
        if ( !file || !file->Exists() || file->Open( false ) != zERROR_NONE ) return;
        ZTex::Header h{};
        ZTex::Layout layout{};
        std::vector<uint8_t> pixels;
        bool ok = file->Read( &h, sizeof( h ) ) == sizeof( h ) && ZTex::IsValid( h ) && ZTex::Describe( h.Format, layout )
            && Wants( layout.Gpu, h.Width, h.Height, h.MipCount );
        if ( ok ) {
            pixels.resize( MipBytes( layout.Gpu, h.Width, h.Height, 0 ) );
            ok = file->Read( pixels.data(), static_cast<long>( pixels.size() ) ) == static_cast<long>( pixels.size() );
        }
        file->Close();
        if ( !ok ) return;

        const CacheKey key = KeyFor( layout.Gpu, h.Width, h.Height, pixels.data(), pixels.size() );
        std::vector<uint8_t> mips;
        if ( !LoadRecord( key, CreatedBytes( layout.Gpu, h.Width, h.Height ), mips ) ) {   // else made for a copy of the texture
            const auto start = std::chrono::steady_clock::now();
            if ( !Create( layout.Gpu, h.Width, h.Height, pixels.data(), mips ) ) return;
            StoreRecord( key, mips );
            ++s_Created;
            s_CreateMicros += static_cast<uint64_t>( std::chrono::duration<double, std::micro>( std::chrono::steady_clock::now() - start ).count() );
        }
        r.Ok = true;
        if ( !job.Surface ) return;

        // The chain largest first, as GfxTexture takes it
        const uint32_t count = ChainMips( h.Width, h.Height ), skip = std::min( job.Skip, count - 1 );
        std::vector<uint8_t> chain;
        size_t end = mips.size();
        for ( uint32_t m = 0; m < count; ++m ) {
            const size_t bytes = MipBytes( layout.Gpu, h.Width, h.Height, m );
            if ( m > 0 ) end -= bytes;
            if ( m < skip ) continue;
            const uint8_t* src = m == 0 ? pixels.data() : mips.data() + end;
            chain.insert( chain.end(), src, src + bytes );
        }
        std::vector<uint8_t>().swap( pixels );
        std::unique_ptr<GfxTexture> texture;
        Engine::GraphicsEngine->CreateTexture( texture );
        const INT2 size( static_cast<int>( ZTex::MipDim( h.Width, skip ) ), static_cast<int>( ZTex::MipDim( h.Height, skip ) ) );
        r.Ok = texture && texture->Init( size, static_cast<GfxTexture::ETextureFormat>( layout.Gpu ), count - skip, chain.data(), job.Name ) == XR_SUCCESS;
        if ( r.Ok ) r.Texture = std::move( texture );
    }

    void WorkerMain() {
        SetThreadDescription( GetCurrentThread(), L"GD3D11-TexMips" );
        SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL );
        for ( ;; ) {
            Result r;
            {
                std::unique_lock lock( s_QueueMutex );
                s_QueueCv.wait( lock, [] { return s_Stop || !s_Queue.empty(); } );
                if ( s_Stop ) return;
                r.Source = std::move( s_Queue.front() );
                s_Queue.pop_front();
            }
            Run( r.Source, r );
            if ( !r.Ok ) {
                ++s_Failed;
                Logging::Wrn( "TextureMipCache: no mips for {}", r.Source.Name );
            }
            std::scoped_lock lock( s_DoneMutex );
            s_Done.push_back( std::move( r ) );
        }
    }
}

bool Wants( uint32_t format, uint32_t width, uint32_t height, uint32_t mipCount ) {
    if ( mipCount != 1 || std::max( width, height ) < kMinDim || std::max( width, height ) > kMaxDim ) return false;
    if ( std::min( width, height ) < 8 || !std::has_single_bit( width ) || !std::has_single_bit( height ) ) return false;
    if ( format != DXGI_FORMAT_BC1_UNORM && format != DXGI_FORMAT_BC2_UNORM && format != DXGI_FORMAT_BC3_UNORM ) return false;
    return Engine::GAPI && Engine::GAPI->GetRendererState().RendererSettings.CreateMissingMips;
}

uint32_t ChainMips( uint32_t width, uint32_t height ) {
    uint32_t n = 1;
    while ( ( std::min( width, height ) >> n ) >= 4 ) ++n;
    return n;
}

bool TryLoad( uint32_t format, uint32_t width, uint32_t height, const uint8_t* pixels, size_t bytes, std::vector<uint8_t>& mips ) {
    const bool hit = LoadRecord( KeyFor( format, width, height, pixels, bytes ), CreatedBytes( format, width, height ), mips );
    if ( hit ) ++s_Hits;
    return hit;
}

bool TryLoad( const std::string& name, uint32_t format, uint32_t width, uint32_t height,
    const std::function<bool( uint8_t* dst, size_t bytes )>& readNext, std::vector<uint8_t>& mips ) {
    CacheKey key;
    bool known = false;
    {
        std::scoped_lock lock( s_KeyMutex );
        if ( auto it = s_Keys.find( name ); it != s_Keys.end() ) {
            key = it->second;
            known = true;
        }
    }
    if ( !known ) {
        CacheKeyHasher h = HasherFor( format, width, height );
        std::vector<uint8_t> part( kHashPartBytes );
        for ( size_t left = MipBytes( format, width, height, 0 ); left; ) {
            const size_t n = std::min( left, part.size() );
            if ( !readNext( part.data(), n ) ) return false;
            h.Add( part.data(), n );
            left -= n;
        }
        key = h.Finish();
        std::scoped_lock lock( s_KeyMutex );
        s_Keys[name] = key;
    }
    const bool hit = LoadRecord( key, CreatedBytes( format, width, height ), mips );
    if ( hit ) ++s_Hits;
    return hit;
}

void Request( const std::string& name ) { Request( name, nullptr, 0 ); }

void Request( const std::string& name, MyDirectDrawSurface7* surface, uint32_t skip ) {
    if ( s_ShutDown || name.empty() ) return;
    if ( surface ) surface->AddRef();
    if ( !s_Worker.joinable() ) s_Worker = std::thread( WorkerMain );
    {
        std::scoped_lock lock( s_QueueMutex );
        s_Queue.push_back( { name, surface, skip } );
    }
    s_QueueCv.notify_one();
}

void OnBeginFrame() {
    if ( s_ShutDown ) return;
    ++s_Frame;
    std::erase_if( s_Graveyard, []( const auto& g ) { return s_Frame - g.first > kGraveyardFrames; } );

    std::vector<Result> done;
    {
        std::scoped_lock lock( s_DoneMutex );
        done.swap( s_Done );
    }
    for ( Result& r : done ) {
        if ( !r.Source.Surface ) {
            if ( r.Ok ) TextureStreamer::OnMipsReady( r.Source.Name );
            continue;
        }
        if ( r.Texture ) {
            Engine::GAPI->WaitForVobReaders();   // cascade jobs read materials through surfaces
            s_Graveyard.emplace_back( s_Frame, r.Source.Surface->ReplaceEngineTexture( std::move( r.Texture ) ) );
            ++s_Replaced;
        }
        r.Source.Surface->Release();
    }

    static uint32_t s_LastLogged = 0;
    if ( const uint32_t total = s_Hits + s_Created + s_Failed; s_Frame % 600 == 0 && total != s_LastLogged ) {
        s_LastLogged = total;
        const uint32_t created = s_Created;
        Logging::Inf( "TextureMipCache: {} loads with cached mips, {} textures got mips created (avg {:.0f} ms), {} replaced while loaded, {} failed",
            s_Hits.load(), created, created ? s_CreateMicros / 1000.0 / created : 0.0, s_Replaced, s_Failed.load() );
    }
}

void Shutdown() {
    s_ShutDown = true;
    {
        std::scoped_lock lock( s_QueueMutex );
        s_Stop = true;
    }
    s_QueueCv.notify_all();
    if ( s_Worker.joinable() ) s_Worker.join();
    for ( const Job& job : s_Queue ) if ( job.Surface ) job.Surface->Release();
    s_Queue.clear();
    for ( const Result& r : s_Done ) if ( r.Source.Surface ) r.Source.Surface->Release();
    s_Done.clear();
    s_Graveyard.clear();
}
}
