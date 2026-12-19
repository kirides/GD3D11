// TexZstd: batch converter from DDS (and ZenGin -C.TEX) to the GZTX zstd texture envelope (Shared/TextureZstd.h).
// One static x64 exe: DirectXTex reads DDS, GACL conditions and compresses with DirectStorage-compatible zstd.
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>

#include <DirectXTex.h>
#include <gacl/gacl.h>

#include "../../Shared/TextureZstd.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace TextureZstd;

namespace {
    enum class OutMode { Ztx, Tex };

    struct Options {
        std::vector<fs::path> Inputs;
        fs::path OutDir;
        int Level = 0;              // 0 = GACL's size-based default (12/14/18)
        unsigned Threads = 0;
        bool Verify = false, DryRun = false, Force = false, Shuffle = true, Quiet = false;
        float Bler = 0.0f;          // > 0: lossy block entropy reduction, fraction of unique blocks to merge
        OutMode Mode = OutMode::Ztx;
        bool ModeSet = false;
    };

    /** A texture in the tight layout: each subresource's rows back to back, subresources in index order. */
    struct Texture {
        DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
        uint32_t Width = 0, Height = 0, Depth = 1, Mips = 1, ArraySize = 1, Flags = 0;
        uint32_t AverageColor = 0xFF808080;   // ZTEX header field (zCOLOR as BGRA bytes)
        uint32_t RefWidth = 0, RefHeight = 0; // ZTEX reference size (ZenGin's mip skip); 0 = Width/Height
        std::vector<uint8_t> Tight;
    };

    std::mutex g_printMutex;

    // BLER error over all converted textures: squared error and sample count (channels the format stores).
    std::mutex g_blerMutex;
    double g_blerSse = 0.0, g_blerSamples = 0.0, g_blerWorstPsnr = 1e9;

    double Psnr( double sse, double samples ) { return sse <= 0.0 ? 99.0 : 10.0 * log10( 255.0 * 255.0 * samples / sse ); }
    template <class... A> void Print( const char* fmt, A... a ) {
        std::scoped_lock lock( g_printMutex );
        printf( fmt, a... );
    }

    std::string Narrow( const fs::path& p ) { return p.u8string().empty() ? std::string() : reinterpret_cast<const char*>( p.u8string().c_str() ); }

    std::string Upper( std::string s ) {
        for ( char& c : s ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
        return s;
    }

    bool ReadFile( const fs::path& p, std::vector<uint8_t>& out ) {
        std::ifstream f( p, std::ios::binary | std::ios::ate );
        if ( !f ) return false;
        out.resize( static_cast<size_t>( f.tellg() ) );
        f.seekg( 0 );
        return static_cast<bool>( f.read( reinterpret_cast<char*>( out.data() ), out.size() ) );
    }

    // ------------------------------------------------------------ inputs

    bool AlphaUsed( const DirectX::Image& top ) {
        if ( !DirectX::HasAlpha( top.format ) ) return false;
        DirectX::ScratchImage rgba;
        const DirectX::Image* img = &top;
        if ( DirectX::IsCompressed( top.format ) ) {
            if ( FAILED( DirectX::Decompress( top, DXGI_FORMAT_R8G8B8A8_UNORM, rgba ) ) ) return true;
            img = rgba.GetImage( 0, 0, 0 );
        }
        DirectX::ScratchImage tmp;
        if ( FAILED( tmp.InitializeFromImage( *img ) ) ) return true;
        return !tmp.IsAlphaAllOpaque();
    }

    uint32_t AverageColorOf( const DirectX::Image& smallest ) {
        DirectX::ScratchImage rgba;
        if ( FAILED( DirectX::Decompress( smallest, DXGI_FORMAT_R8G8B8A8_UNORM, rgba ) ) &&
             FAILED( DirectX::Convert( smallest, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, rgba ) ) )
            return 0xFF808080;
        const DirectX::Image* i = rgba.GetImage( 0, 0, 0 );
        uint64_t sum[4] = {};
        const size_t n = i->width * i->height;
        for ( size_t y = 0; y < i->height; ++y )
            for ( size_t x = 0; x < i->width; ++x )
                for ( int c = 0; c < 4; ++c ) sum[c] += i->pixels[y * i->rowPitch + x * 4 + c];
        const auto avg = [&]( int c ) { return static_cast<uint32_t>( sum[c] / n ); };
        return ( avg( 3 ) << 24 ) | ( avg( 0 ) << 16 ) | ( avg( 1 ) << 8 ) | avg( 2 );   // ARGB dword = B,G,R,A bytes
    }

    bool LoadDds( const fs::path& path, Texture& t, std::string& err ) {
        DirectX::TexMetadata meta;
        DirectX::ScratchImage img;
        HRESULT hr = DirectX::LoadFromDDSFile( path.c_str(), DirectX::DDS_FLAGS_NONE, &meta, img );
        if ( FAILED( hr ) ) { err = "DirectXTex could not read it (hr 0x" + std::to_string( static_cast<uint32_t>( hr ) ) + ")"; return false; }
        if ( !IsSupportedFormat( meta.format ) ) {
            DirectX::ScratchImage conv;   // a few legacy layouts (24-bit, L8A8...) arrive in formats we don't carry
            if ( DirectX::IsCompressed( meta.format ) ||
                 FAILED( DirectX::Convert( img.GetImages(), img.GetImageCount(), meta, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, conv ) ) ) {
                err = "unsupported DXGI format " + std::to_string( meta.format );
                return false;
            }
            img = std::move( conv );
            meta = img.GetMetadata();
        }
        t.Format = meta.format;
        t.Width = static_cast<uint32_t>( meta.width );
        t.Height = static_cast<uint32_t>( meta.height );
        t.Depth = static_cast<uint32_t>( meta.depth );
        t.Mips = static_cast<uint32_t>( meta.mipLevels );
        t.ArraySize = static_cast<uint32_t>( meta.arraySize );
        t.Flags = 0;
        if ( meta.IsCubemap() ) t.Flags |= FlagCube;
        if ( meta.dimension == DirectX::TEX_DIMENSION_TEXTURE3D ) t.Flags |= FlagVolume;
        if ( AlphaUsed( *img.GetImage( 0, 0, 0 ) ) ) t.Flags |= FlagHasAlpha;
        const std::string stem = Upper( Narrow( path.stem() ) );
        if ( stem.ends_with( "_NORMAL" ) || stem.ends_with( "_NRM" ) || stem.ends_with( "_N" ) ) t.Flags |= FlagNormalMap;
        t.AverageColor = AverageColorOf( *img.GetImage( t.Mips - 1, 0, 0 ) );

        std::vector<Subresource> subs;
        BuildFootprints( t.Format, t.Width, t.Height, t.Depth, t.Mips, t.ArraySize, subs );
        t.Tight.clear();
        for ( uint32_t slice = 0; slice < t.ArraySize; ++slice ) {
            for ( uint32_t m = 0; m < t.Mips; ++m ) {
                const Subresource& s = subs[m + slice * t.Mips];
                for ( uint32_t z = 0; z < s.Depth; ++z ) {
                    const DirectX::Image* im = img.GetImage( m, meta.dimension == DirectX::TEX_DIMENSION_TEXTURE3D ? 0 : slice,
                        meta.dimension == DirectX::TEX_DIMENSION_TEXTURE3D ? z : 0 );
                    if ( !im || im->rowPitch < s.RowBytes ) { err = "unexpected image layout"; return false; }
                    for ( uint32_t r = 0; r < s.Rows; ++r )
                        t.Tight.insert( t.Tight.end(), im->pixels + r * im->rowPitch, im->pixels + r * im->rowPitch + s.RowBytes );
                }
            }
        }
        return true;
    }

#pragma pack(push, 1)
    struct ZTexHeader {
        char Magic[4];
        uint32_t Version, Format, Width, Height, MipCount, RefWidth, RefHeight, AverageColor;
    };
#pragma pack(pop)
    static_assert( sizeof( ZTexHeader ) == 36 );

    /** A ZenGin compiled texture (mips smallest first, ZenGin byte orders) into DXGI terms. */
    bool LoadTex( const fs::path& path, Texture& t, std::string& err ) {
        std::vector<uint8_t> file;
        if ( !ReadFile( path, file ) || file.size() < sizeof( ZTexHeader ) ) { err = "cannot read"; return false; }
        ZTexHeader h;
        memcpy( &h, file.data(), sizeof( h ) );
        if ( memcmp( h.Magic, "ZTEX", 4 ) != 0 || h.Version != 0 ) { err = "not a ZTEX file"; return false; }
        if ( h.Format == kZTexFormat ) { err = "already a GZTX texture"; return false; }
        // ZenGin zTRnd_TextureFormat -> DXGI; bpp of the source, byte order to reach B,G,R,A
        struct Map { DXGI_FORMAT Dxgi; uint32_t SrcBpp; int Order[4]; bool Alpha; };
        static const Map kMaps[] = {
            { DXGI_FORMAT_B8G8R8A8_UNORM, 4, { 3, 2, 1, 0 }, true },    // ARGB_8888: bytes A,R,G,B
            { DXGI_FORMAT_B8G8R8A8_UNORM, 4, { 1, 2, 3, 0 }, true },    // ABGR_8888: bytes A,B,G,R
            { DXGI_FORMAT_B8G8R8A8_UNORM, 4, { 2, 1, 0, 3 }, true },    // RGBA_8888: bytes R,G,B,A
            { DXGI_FORMAT_B8G8R8A8_UNORM, 4, { 0, 1, 2, 3 }, true },    // BGRA_8888
            { DXGI_FORMAT_B8G8R8A8_UNORM, 3, { 2, 1, 0, -1 }, false },  // RGB_888
            { DXGI_FORMAT_B8G8R8A8_UNORM, 3, { 0, 1, 2, -1 }, false },  // BGR_888
            { DXGI_FORMAT_B4G4R4A4_UNORM, 2, {}, true },                // ARGB_4444
            { DXGI_FORMAT_B5G5R5A1_UNORM, 2, {}, true },                // ARGB_1555
            { DXGI_FORMAT_B5G6R5_UNORM, 2, {}, false },                 // RGB_565
            { DXGI_FORMAT_B8G8R8A8_UNORM, 1, {}, false },               // PAL_8 (expanded through the palette)
            { DXGI_FORMAT_BC1_UNORM, 0, {}, false },                    // DXT1
            { DXGI_FORMAT_BC2_UNORM, 0, {}, false },                    // DXT2
            { DXGI_FORMAT_BC2_UNORM, 0, {}, true },                     // DXT3
            { DXGI_FORMAT_BC3_UNORM, 0, {}, false },                    // DXT4
            { DXGI_FORMAT_BC3_UNORM, 0, {}, false },                    // DXT5
        };
        if ( h.Format >= std::size( kMaps ) || !h.Width || !h.Height || !h.MipCount || h.MipCount > 16 ) { err = "unsupported TEX format"; return false; }
        const Map& map = kMaps[h.Format];
        size_t at = sizeof( ZTexHeader );
        const uint8_t* palette = nullptr;
        if ( h.Format == 9 ) {
            if ( file.size() < at + 768 ) { err = "short palette"; return false; }
            palette = file.data() + at;
            at += 768;
        }
        t.Format = map.Dxgi;
        t.Width = h.Width;
        t.Height = h.Height;
        t.RefWidth = h.RefWidth;
        t.RefHeight = h.RefHeight;
        t.Depth = t.ArraySize = 1;
        t.Mips = h.MipCount;
        t.Flags = map.Alpha ? FlagHasAlpha : 0;
        t.AverageColor = h.AverageColor;
        std::vector<Subresource> subs;
        BuildFootprints( t.Format, t.Width, t.Height, 1, t.Mips, 1, subs );
        std::vector<std::vector<uint8_t>> mips( t.Mips );
        for ( int m = static_cast<int>( t.Mips ) - 1; m >= 0; --m ) {   // smallest first in the file
            const Subresource& s = subs[m];
            const size_t src = map.SrcBpp ? size_t( s.Width ) * s.Height * map.SrcBpp : size_t( s.RowBytes ) * s.Rows;
            if ( file.size() < at + src ) { err = "short pixel data"; return false; }
            const uint8_t* p = file.data() + at;
            std::vector<uint8_t>& out = mips[m];
            out.resize( size_t( s.RowBytes ) * s.Rows );
            if ( map.SrcBpp == 1 ) {
                for ( size_t i = 0; i < size_t( s.Width ) * s.Height; ++i ) {
                    const uint8_t* c = palette + 3 * p[i];   // palette entries R,G,B
                    out[4 * i] = c[2]; out[4 * i + 1] = c[1]; out[4 * i + 2] = c[0]; out[4 * i + 3] = 255;
                }
            } else if ( map.SrcBpp >= 3 ) {
                for ( size_t i = 0; i < size_t( s.Width ) * s.Height; ++i )
                    for ( int c = 0; c < 4; ++c ) out[4 * i + c] = map.Order[c] < 0 ? 255 : p[i * map.SrcBpp + map.Order[c]];
            } else {
                memcpy( out.data(), p, out.size() );
            }
            at += src;
        }
        t.Tight.clear();
        for ( auto& m : mips ) t.Tight.insert( t.Tight.end(), m.begin(), m.end() );
        return true;
    }

    // ------------------------------------------------------------ BLER

    /** Lossy: merges near-identical BC blocks per mip so zstd finds more matches. Output stays plain BC data. */
    bool ApplyBler( Texture& t, float reduce ) {
        const uint32_t bb = BlockBytes( t.Format );
        if ( !bb || t.Format == DXGI_FORMAT_BC6H_UF16 || t.Format == DXGI_FORMAT_BC6H_SF16 || ( t.Flags & FlagVolume ) ) return false;
        std::vector<Subresource> subs;
        BuildFootprints( t.Format, t.Width, t.Height, t.Depth, t.Mips, t.ArraySize, subs );
        size_t off = 0;
        double texSse = 0.0, texSamples = 0.0;
        for ( const Subresource& s : subs ) {
            const size_t bytes = size_t( s.RowBytes ) * s.Rows;
            DirectX::Image src{ s.Width, s.Height, t.Format, s.RowBytes, bytes, t.Tight.data() + off };
            DirectX::ScratchImage rgba;
            if ( SUCCEEDED( DirectX::Decompress( src, DXGI_FORMAT_R8G8B8A8_UNORM, rgba ) ) ) {
                const DirectX::Image* d = rgba.GetImage( 0, 0, 0 );
                const uint32_t blocks = static_cast<uint32_t>( bytes / bb );
                std::vector<uint8_t> grouped( size_t( 64 ) * blocks );
                // BLER compares whole 4x4 groups: pad the decoded image to block multiples
                const size_t pw = ( s.Width + 3 ) & ~3u, ph = ( s.Height + 3 ) & ~3u;
                std::vector<uint8_t> padded( pw * ph * 4 );
                for ( size_t y = 0; y < ph; ++y )
                    memcpy( padded.data() + y * pw * 4, d->pixels + std::min<size_t>( y, s.Height - 1 ) * d->rowPitch, size_t( s.Width ) * 4 );
                GACL_RDO_R8G8B8A8LinearToBlockGrouped( grouped.data(), padded.data(), pw * 4, pw, ph );
                GACL_RDO_BlockLevelEntropyReduce( blocks, t.Tight.data() + off, bb, grouped.data(), reduce );
                // Error vs the original BC data (decoded), over the channels the format stores.
                DirectX::ScratchImage after;
                if ( SUCCEEDED( DirectX::Decompress( src, DXGI_FORMAT_R8G8B8A8_UNORM, after ) ) ) {
                    const DirectX::Image* e = after.GetImage( 0, 0, 0 );
                    const uint32_t ch = ( t.Format == DXGI_FORMAT_BC4_UNORM || t.Format == DXGI_FORMAT_BC4_SNORM ) ? 1
                                        : ( t.Format == DXGI_FORMAT_BC5_UNORM || t.Format == DXGI_FORMAT_BC5_SNORM ) ? 2
                                        : ( t.Flags & FlagHasAlpha ) ? 4 : 3;
                    double sse = 0.0;
                    for ( size_t y = 0; y < s.Height; ++y )
                        for ( size_t x = 0; x < s.Width; ++x )
                            for ( uint32_t c = 0; c < ch; ++c ) {
                                const double dv = double( d->pixels[y * d->rowPitch + x * 4 + c] ) - e->pixels[y * e->rowPitch + x * 4 + c];
                                sse += dv * dv;
                            }
                    texSse += sse;
                    texSamples += double( s.Width ) * s.Height * ch;
                }
            }
            off += bytes;
        }
        {
            std::scoped_lock lock( g_blerMutex );
            g_blerSse += texSse;
            g_blerSamples += texSamples;
            if ( texSamples > 0 ) g_blerWorstPsnr = std::min( g_blerWorstPsnr, Psnr( texSse, texSamples ) );
        }
        t.Flags |= FlagLossy;
        return true;
    }

    // ------------------------------------------------------------ encode

    struct Encoded {
        std::vector<uint8_t> File;
        uint64_t RawBytes = 0;
        uint32_t Shuffled = 0, Frames = 0;
    };

    /** Splits the footprint layout into frames: whole small subresources together, large ones by rows. */
    std::vector<Frame> PlanFrames( const std::vector<Subresource>& subs ) {
        std::vector<Frame> frames;
        for ( uint32_t i = 0; i < subs.size(); ) {
            const Subresource& s = subs[i];
            if ( SubresourceBytes( s ) > kFrameBytes ) {
                const uint32_t rowsPerFrame = std::max( 1u, ( kFrameBytes - s.RowBytes ) / s.RowPitch + 1 );
                for ( uint32_t z = 0; z < s.Depth; ++z ) {
                    for ( uint32_t r = 0; r < s.Rows; r += rowsPerFrame ) {
                        Frame f{};
                        f.Dest = DestRows;
                        f.FirstSubresource = i;
                        f.FirstRow = r;
                        f.RowCount = std::min( rowsPerFrame, s.Rows - r );
                        f.Slice = static_cast<uint16_t>( z );
                        frames.push_back( f );
                    }
                }
                ++i;
                continue;
            }
            uint32_t j = i + 1;
            while ( j < subs.size() && subs[j].Offset + SubresourceBytes( subs[j] ) - s.Offset <= kFrameBytes ) ++j;
            Frame f{};
            f.Dest = DestSubresources;
            f.FirstSubresource = i;
            f.SubresourceCount = j - i;
            frames.push_back( f );
            i = j;
        }
        for ( Frame& f : frames ) f.UncompressedBytes = static_cast<uint32_t>( FrameExpectedBytes( f, subs.data() ) );
        return frames;
    }

    uint8_t GaclToTransform( GACL_SHUFFLE_TRANSFORM t ) {
        switch ( t ) {
        case GACL_SHUFFLE_TRANSFORM_ZSTD_BC1_224: return ShuffleBC1;
        case GACL_SHUFFLE_TRANSFORM_ZSTD_BC3_116224: return ShuffleBC3;
        case GACL_SHUFFLE_TRANSFORM_ZSTD_BC4_116: return ShuffleBC4;
        case GACL_SHUFFLE_TRANSFORM_ZSTD_BC5_116116: return ShuffleBC5;
        default: return 0xFF;
        }
    }

    /** One frame through GACL: shuffle+zstd for BC1/3/4/5 (only transforms we can reverse on the CPU), zstd with
        GACL's DirectStorage-safe settings otherwise; stored if it does not shrink. */
    void CompressFrame( const Options& o, DXGI_FORMAT fmt, const uint8_t* src, Frame& f, std::vector<uint8_t>& out ) {
        out.resize( f.UncompressedBytes );
        size_t written = 0;
        f.Codec = CodecZstd;
        f.Transform = ShuffleNone;
        const uint32_t bb = BlockBytes( fmt );
        const bool shuffleable = o.Shuffle && bb && fmt != DXGI_FORMAT_BC6H_UF16 && fmt != DXGI_FORMAT_BC6H_SF16 &&
                                 fmt != DXGI_FORMAT_BC2_UNORM && fmt != DXGI_FORMAT_BC2_UNORM_SRGB && fmt != DXGI_FORMAT_BC2_TYPELESS &&
                                 fmt != DXGI_FORMAT_BC7_UNORM && fmt != DXGI_FORMAT_BC7_UNORM_SRGB && fmt != DXGI_FORMAT_BC7_TYPELESS &&
                                 f.UncompressedBytes % bb == 0;
        HRESULT hr = E_FAIL;
        if ( shuffleable ) {
            SHUFFLE_COMPRESS_PARAMETERS p{};
            p.SizeInBytes = f.UncompressedBytes;
            p.Format = fmt;
            p.TextureData = src;
            p.CompressSettings.Default.ZstdCompressionLevel = o.Level;
            GACL_SHUFFLE_TRANSFORM tid = GACL_SHUFFLE_TRANSFORM_GROUP_DS_1_4_PREVIEW;   // BC1/3/4/5 v1 shuffles or plain zstd
            hr = GACL_ShuffleCompress_BCn( out.data(), &tid, &written, p );
            if ( hr == S_OK ) {
                const uint8_t t = GaclToTransform( tid );
                if ( t != 0xFF ) f.Transform = t;
                else if ( tid != GACL_SHUFFLE_TRANSFORM_ZSTD_ONLY ) hr = E_FAIL;   // a pattern we can't reverse: redo plain
            }
        }
        if ( hr != S_OK && hr != S_FALSE ) {
            f.Transform = ShuffleNone;
            GACL_COMPRESS_BUFFER_PARAMETERS bp{ o.Level, 0 };
            hr = GACL_Compression_CompressBuffer( out.data(), f.UncompressedBytes, &written, src, &bp );
        }
        if ( hr != S_OK ) {   // S_FALSE: incompressible
            f.Codec = CodecStored;
            f.Transform = ShuffleNone;
            memcpy( out.data(), src, f.UncompressedBytes );
            written = f.UncompressedBytes;
        }
        out.resize( written );
        f.CompressedBytes = static_cast<uint32_t>( written );
    }

    bool Encode( const Options& o, const Texture& t, Encoded& e, std::string& err ) {
        std::vector<Subresource> subs;
        const uint64_t total = BuildFootprints( t.Format, t.Width, t.Height, t.Depth, t.Mips, t.ArraySize, subs );
        for ( const Subresource& s : subs )
            if ( s.RowBytes > kFrameBytes ) { err = "rows wider than a frame"; return false; }
        std::vector<uint8_t> footprint( static_cast<size_t>( total ), 0 );
        size_t off = 0;
        for ( const Subresource& s : subs ) {
            for ( uint32_t r = 0; r < s.Rows * s.Depth; ++r, off += s.RowBytes )
                memcpy( footprint.data() + s.Offset + uint64_t( r ) * s.RowPitch, t.Tight.data() + off, s.RowBytes );
        }
        if ( off != t.Tight.size() ) { err = "pixel data size mismatch"; return false; }

        std::vector<Frame> frames = PlanFrames( subs );
        std::vector<std::vector<uint8_t>> packed( frames.size() );
        for ( size_t i = 0; i < frames.size(); ++i )
            CompressFrame( o, t.Format, footprint.data() + FrameFootprintOffset( frames[i], subs.data() ), frames[i], packed[i] );

        FileHeader h{};
        memcpy( h.Magic, kMagic, 4 );
        h.Version = kVersion;
        h.HeaderBytes = sizeof( FileHeader );
        h.Format = t.Format;
        h.Width = t.Width; h.Height = t.Height; h.Depth = t.Depth;
        h.MipCount = static_cast<uint16_t>( t.Mips );
        h.ArraySize = static_cast<uint16_t>( t.ArraySize );
        h.Flags = t.Flags;
        h.SubresourceCount = static_cast<uint32_t>( subs.size() );
        h.FrameCount = static_cast<uint32_t>( frames.size() );
        h.SubresourceTable = sizeof( FileHeader );
        h.FrameTable = h.SubresourceTable + h.SubresourceCount * sizeof( Subresource );
        h.FootprintBytes = total;
        uint64_t at = h.FrameTable + uint64_t( h.FrameCount ) * sizeof( Frame );
        // Payload smallest mips first, so a reader that skips the top mips reads one prefix of the file.
        for ( size_t k = frames.size(); k-- > 0; ) {
            frames[k].FileOffset = at;
            at += frames[k].CompressedBytes;
            h.PayloadBytes += frames[k].CompressedBytes;
            e.Shuffled += frames[k].Transform != ShuffleNone;
        }
        e.File.resize( static_cast<size_t>( at ) );
        memcpy( e.File.data(), &h, sizeof( h ) );
        memcpy( e.File.data() + h.SubresourceTable, subs.data(), subs.size() * sizeof( Subresource ) );
        memcpy( e.File.data() + h.FrameTable, frames.data(), frames.size() * sizeof( Frame ) );
        for ( size_t k = 0; k < frames.size(); ++k ) memcpy( e.File.data() + frames[k].FileOffset, packed[k].data(), packed[k].size() );
        e.RawBytes = t.Tight.size();
        e.Frames = h.FrameCount;
        return true;
    }

    bool VerifyEnvelope( const uint8_t* data, size_t size, const Texture& t, std::string& err ) {
        View v;
        if ( !Parse( data, size, size, v ) ) { err = "verify: tables do not parse"; return false; }
        std::vector<uint8_t> tight;
        DecodeBuffers buf;
        auto read = [&]( const Frame& f, std::vector<uint8_t>& ) { return data + f.FileOffset; };
        if ( !DecodeTight( v, 0, v.Header->SubresourceCount, tight, 0, read, buf ) ) { err = "verify: decode failed"; return false; }
        if ( tight != t.Tight ) { err = "verify: decoded pixels differ"; return false; }
        return true;
    }

    // ------------------------------------------------------------ driver

    struct Job {
        fs::path In, Out;
        bool Tex = false;   // input is a ZenGin TEX
    };

    struct Totals {
        std::atomic<uint64_t> In{ 0 }, Out{ 0 }, Raw{ 0 }, Files{ 0 }, Skipped{ 0 }, Failed{ 0 }, Frames{ 0 }, Shuffled{ 0 };
    };

    bool UpToDate( const Job& j ) {
        std::error_code ec;
        if ( !fs::exists( j.Out, ec ) ) return false;
        return fs::last_write_time( j.Out, ec ) >= fs::last_write_time( j.In, ec );
    }

    void RunJob( const Options& o, const Job& j, Totals& tot ) {
        std::string err;
        Texture t;
        const bool ok = j.Tex ? LoadTex( j.In, t, err ) : LoadDds( j.In, t, err );
        if ( !ok ) {
            Print( "FAIL %s: %s\n", Narrow( j.In ).c_str(), err.c_str() );
            ++tot.Failed;
            return;
        }
        if ( o.Bler > 0.0f ) {
            if ( t.Flags & FlagNormalMap ) Print( "warn %s: BLER on a normal map can show as faceting\n", Narrow( j.In ).c_str() );
            ApplyBler( t, o.Bler );
        }
        Encoded e;
        if ( !Encode( o, t, e, err ) ) {
            Print( "FAIL %s: %s\n", Narrow( j.In ).c_str(), err.c_str() );
            ++tot.Failed;
            return;
        }
        if ( o.Verify && !VerifyEnvelope( e.File.data(), e.File.size(), t, err ) ) {
            Print( "FAIL %s: %s\n", Narrow( j.In ).c_str(), err.c_str() );
            ++tot.Failed;
            return;
        }
        std::vector<uint8_t> prefix;
        if ( o.Mode == OutMode::Tex ) {
            ZTexHeader zh{ { 'Z', 'T', 'E', 'X' }, 0, kZTexFormat, t.Width, t.Height, t.Mips,
                t.RefWidth ? t.RefWidth : t.Width, t.RefHeight ? t.RefHeight : t.Height, t.AverageColor };
            prefix.resize( sizeof( zh ) );
            memcpy( prefix.data(), &zh, sizeof( zh ) );
        }
        const uint64_t inBytes = fs::file_size( j.In );
        const uint64_t outBytes = prefix.size() + e.File.size();
        if ( !o.DryRun ) {
            std::error_code ec;
            fs::create_directories( j.Out.parent_path(), ec );
            const fs::path tmp = fs::path( j.Out ).concat( ".tmp" );
            {
                std::ofstream f( tmp, std::ios::binary | std::ios::trunc );
                f.write( reinterpret_cast<const char*>( prefix.data() ), prefix.size() );
                f.write( reinterpret_cast<const char*>( e.File.data() ), e.File.size() );
                if ( !f ) { Print( "FAIL %s: write error\n", Narrow( j.Out ).c_str() ); ++tot.Failed; return; }
            }
            fs::rename( tmp, j.Out, ec );
            if ( ec ) { Print( "FAIL %s: %s\n", Narrow( j.Out ).c_str(), ec.message().c_str() ); ++tot.Failed; return; }
        }
        tot.In += inBytes;
        tot.Out += outBytes;
        tot.Raw += e.RawBytes;
        tot.Frames += e.Frames;
        tot.Shuffled += e.Shuffled;
        ++tot.Files;
        if ( !o.Quiet )
            Print( "%s -> %s  %llu -> %llu (%.1f%%)%s\n", Narrow( j.In.filename() ).c_str(), Narrow( j.Out.filename() ).c_str(),
                static_cast<unsigned long long>( inBytes ), static_cast<unsigned long long>( outBytes ), 100.0 * outBytes / std::max<uint64_t>( 1, inBytes ),
                o.Verify ? "  verified" : "" );
    }

    void Usage() {
        printf(
            "TexZstd - DDS / ZenGin TEX to GZTX zstd textures (GD3D11, DirectStorage)\n\n"
            "usage: TexZstd [options] <file|folder|@list>...\n"
            "  -o <dir>       output folder (mirrors input folders); default: beside the input\n"
            "  --tex          write ZenGin -C.TEX containers (format %u) instead of .ZTX files\n"
            "  -l <level>     zstd level (default: GACL's choice by frame size, 12-18)\n"
            "  -j <threads>   files in parallel (default: CPU count)\n"
            "  --no-shuffle   no GACL shuffle (plain zstd)\n"
            "  --bler <0..1>  LOSSY block entropy reduction, fraction of unique blocks to merge (off by default)\n"
            "  --verify       decode every output again and compare with the input pixels\n"
            "  --dry-run      convert in memory, write nothing\n"
            "  --force        convert even when the output is newer than the input\n"
            "  -q             only failures and the summary\n\n"
            "DDS inputs become <name>.ZTX (or <NAME>-C.TEX with --tex); *-C.TEX inputs become GZTX -C.TEX files and need -o.\n",
            kZTexFormat );
    }

    bool IsDds( const fs::path& p ) { return Upper( Narrow( p.extension() ) ) == ".DDS"; }
    bool IsTex( const fs::path& p ) { return Upper( Narrow( p.extension() ) ) == ".TEX"; }

    void AddJob( const Options& o, const fs::path& file, const fs::path& root, std::vector<Job>& jobs ) {
        if ( !IsDds( file ) && !IsTex( file ) ) return;
        Job j;
        j.In = file;
        j.Tex = IsTex( file );
        const bool tex = j.Tex || o.Mode == OutMode::Tex;
        std::string name = Narrow( file.stem() );
        if ( tex && !j.Tex ) name = Upper( name ) + "-C.TEX";
        else if ( tex ) name = Narrow( file.filename() );
        else name += kExtension;
        fs::path dir = file.parent_path();
        if ( !o.OutDir.empty() ) {
            std::error_code ec;
            const fs::path rel = root.empty() ? fs::path() : fs::relative( file.parent_path(), root, ec );
            dir = o.OutDir / rel;
        }
        j.Out = dir / name;
        jobs.push_back( std::move( j ) );
    }
}

int wmain( int argc, wchar_t** argv ) {
    Options o;
    for ( int i = 1; i < argc; ++i ) {
        const std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : std::wstring(); };
        if ( a == L"-o" ) o.OutDir = next();
        else if ( a == L"-l" ) o.Level = _wtoi( next().c_str() );
        else if ( a == L"-j" ) o.Threads = static_cast<unsigned>( _wtoi( next().c_str() ) );
        else if ( a == L"--tex" ) o.Mode = OutMode::Tex;
        else if ( a == L"--verify" ) o.Verify = true;
        else if ( a == L"--dry-run" ) o.DryRun = true;
        else if ( a == L"--force" ) o.Force = true;
        else if ( a == L"--no-shuffle" ) o.Shuffle = false;
        else if ( a == L"--bler" ) o.Bler = std::clamp( static_cast<float>( _wtof( next().c_str() ) ), 0.0f, 1.0f );
        else if ( a == L"-q" ) o.Quiet = true;
        else if ( a == L"-h" || a == L"--help" || a == L"/?" ) { Usage(); return 0; }
        else if ( !a.empty() && a[0] == L'@' ) {
            std::wifstream list( a.substr( 1 ) );
            for ( std::wstring line; std::getline( list, line ); )
                if ( !line.empty() ) o.Inputs.emplace_back( line );
        } else o.Inputs.emplace_back( a );
    }
    if ( o.Inputs.empty() ) { Usage(); return 1; }

    std::vector<Job> jobs;
    for ( const fs::path& in : o.Inputs ) {
        std::error_code ec;
        if ( fs::is_directory( in, ec ) ) {
            for ( auto& e : fs::recursive_directory_iterator( in, ec ) )
                if ( e.is_regular_file() ) AddJob( o, e.path(), in, jobs );
        } else if ( fs::exists( in, ec ) ) {
            AddJob( o, in, {}, jobs );
        } else {
            printf( "FAIL %s: not found\n", Narrow( in ).c_str() );
        }
    }
    Totals tot;
    std::vector<Job> todo;
    for ( Job& j : jobs ) {
        std::error_code ec;
        if ( fs::equivalent( j.In, j.Out, ec ) ) { printf( "FAIL %s: output would overwrite the input (use -o)\n", Narrow( j.In ).c_str() ); ++tot.Failed; continue; }
        if ( !o.Force && !o.DryRun && UpToDate( j ) ) { ++tot.Skipped; continue; }
        todo.push_back( std::move( j ) );
    }

    const auto t0 = std::chrono::steady_clock::now();
    const unsigned threads = std::max( 1u, std::min<unsigned>( o.Threads ? o.Threads : std::thread::hardware_concurrency(), static_cast<unsigned>( todo.size() ) ) );
    std::atomic<size_t> next{ 0 };
    std::vector<std::thread> pool;
    for ( unsigned t = 0; t < threads; ++t )
        pool.emplace_back( [&] {
            for ( size_t k; ( k = next++ ) < todo.size(); ) RunJob( o, todo[k], tot );
        } );
    for ( auto& t : pool ) t.join();
    const double secs = std::chrono::duration<double>( std::chrono::steady_clock::now() - t0 ).count();

    const double in = static_cast<double>( tot.In ), out = static_cast<double>( tot.Out ), raw = static_cast<double>( tot.Raw );
    printf( "\n%llu converted, %llu up to date, %llu failed%s%s\n", static_cast<unsigned long long>( tot.Files.load() ),
        static_cast<unsigned long long>( tot.Skipped.load() ), static_cast<unsigned long long>( tot.Failed.load() ),
        o.DryRun ? " (dry run)" : "", o.Verify ? ", all verified" : "" );
    if ( tot.Files ) {
        printf( "input %.1f MB, pixel data %.1f MB, output %.1f MB: %.1f%% of the input (ratio %.2f:1)\n", in / 1048576, raw / 1048576,
            out / 1048576, 100.0 * out / in, in / std::max( 1.0, out ) );
        printf( "%llu frames, %llu GACL-shuffled; %.2f s, %.1f MB/s input, %u threads\n", static_cast<unsigned long long>( tot.Frames.load() ),
            static_cast<unsigned long long>( tot.Shuffled.load() ), secs, in / 1048576 / std::max( 1e-6, secs ), threads );
        if ( g_blerSamples > 0 )
            printf( "BLER error: PSNR %.2f dB over all textures, worst texture %.2f dB\n", Psnr( g_blerSse, g_blerSamples ), g_blerWorstPsnr );
    }
    return tot.Failed ? 2 : 0;
}
