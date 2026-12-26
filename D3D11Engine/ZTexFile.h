#pragma once
#include <cstdint>
#include <cstring>
#include <dxgiformat.h>
#include "DDSFormat.h"
#include "../Shared/TextureZstd.h"
#include <vector>

/** ZENGIN's compiled texture file (_COMPILED/<name>-C.TEX), as zCTextureFileFormatInternal reads it (G2 2.6
    0x005F25C0): a 36-byte header, a 256-entry RGB palette for PAL8 only, then the mips smallest first. */
namespace ZTex {
    enum Format : uint32_t {
        ARGB_8888 = 0, ABGR_8888, RGBA_8888, BGRA_8888, RGB_888, BGR_888,
        ARGB_4444, ARGB_1555, RGB_565, PAL_8, DXT1, DXT2, DXT3, DXT4, DXT5, FormatCount
    };

#pragma pack(push, 1)
    struct Header {
        char Magic[4];          // "ZTEX"
        uint32_t Version;
        uint32_t Format;
        uint32_t Width;
        uint32_t Height;
        uint32_t MipCount;
        uint32_t RefWidth;
        uint32_t RefHeight;
        uint32_t AverageColor;
    };
#pragma pack(pop)
    static_assert(sizeof( Header ) == 36);

    /** How one file format becomes a GPU texture. Byte orders follow zCRenderer's texFormatInfoList (0x008A56F8). */
    struct Layout {
        DXGI_FORMAT Gpu = DXGI_FORMAT_UNKNOWN;
        uint32_t SrcBytesPerPixel = 0;  // 0 = block compressed (Gpu decides the size)
        bool Swizzle = false;           // source bytes need reordering into B,G,R,A
        bool HasAlpha = false;          // what ZENGIN sets zCTexture::hasAlpha to (DXT3 is the only BC format)
    };

    /** False for formats we leave to ZENGIN (PAL8, anything unknown). */
    inline bool Describe( uint32_t format, Layout& out ) {
        out = {};
        switch ( format ) {
        case ARGB_8888: out = { DXGI_FORMAT_B8G8R8A8_UNORM, 4, true, true }; return true;
        case ABGR_8888: out = { DXGI_FORMAT_B8G8R8A8_UNORM, 4, true, true }; return true;
        case RGBA_8888: out = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, false, true }; return true;
        case BGRA_8888: out = { DXGI_FORMAT_B8G8R8A8_UNORM, 4, false, true }; return true;
        case RGB_888:   out = { DXGI_FORMAT_B8G8R8A8_UNORM, 3, true, false }; return true;
        case BGR_888:   out = { DXGI_FORMAT_B8G8R8A8_UNORM, 3, true, false }; return true;
        case ARGB_4444: out = { DXGI_FORMAT_B4G4R4A4_UNORM, 2, false, true }; return true;
        case ARGB_1555: out = { DXGI_FORMAT_B5G5R5A1_UNORM, 2, false, true }; return true;
        case RGB_565:   out = { DXGI_FORMAT_B5G6R5_UNORM, 2, false, false }; return true;
        case DXT1:      out = { DXGI_FORMAT_BC1_UNORM, 0, false, false }; return true;
        case DXT2:      out = { DXGI_FORMAT_BC2_UNORM, 0, false, false }; return true;
        case DXT3:      out = { DXGI_FORMAT_BC2_UNORM, 0, false, true }; return true;
        case DXT4:
        case DXT5:      out = { DXGI_FORMAT_BC3_UNORM, 0, false, false }; return true;
        default:        return false;
        }
    }

    inline uint32_t MipDim( uint32_t size, uint32_t mip ) {
        const uint32_t d = size >> mip;
        return d ? d : 1u;
    }

    /** Bytes of mip `mip` as stored in the file. */
    inline size_t SrcMipBytes( const Header& h, const Layout& l, uint32_t mip ) {
        const uint32_t w = MipDim( h.Width, mip ), ht = MipDim( h.Height, mip );
        return l.SrcBytesPerPixel ? size_t( w ) * ht * l.SrcBytesPerPixel : DDS::SurfaceBytes( l.Gpu, w, ht );
    }

    inline size_t GpuMipBytes( const Header& h, const Layout& l, uint32_t mip ) {
        return DDS::SurfaceBytes( l.Gpu, MipDim( h.Width, mip ), MipDim( h.Height, mip ) );
    }

    /** Bytes of the mips firstMip..last at the start of the pixel data (smallest first, so a prefix). */
    inline size_t SrcTailBytes( const Header& h, const Layout& l, uint32_t firstMip ) {
        size_t n = 0;
        for ( uint32_t m = firstMip; m < h.MipCount; ++m ) n += SrcMipBytes( h, l, m );
        return n;
    }

    /** First mip whose larger side fits `maxDim`; never past the smallest mip. */
    inline uint32_t FirstMipFitting( const Header& h, uint32_t maxDim ) {
        uint32_t m = 0;
        while ( m + 1 < h.MipCount && ( MipDim( h.Width, m ) > maxDim || MipDim( h.Height, m ) > maxDim ) ) ++m;
        return m;
    }

    inline bool IsValid( const Header& h ) {
        return std::memcmp( h.Magic, "ZTEX", 4 ) == 0 && h.Width && h.Height && h.MipCount && h.MipCount <= 16
            && h.Width <= 16384 && h.Height <= 16384;
    }

    /** Converts `pixels` pixels of a Swizzle format into the GPU layout. */
    inline void ConvertPixels( uint32_t format, const uint8_t* src, uint8_t* dst, size_t pixels ) {
        for ( size_t i = 0; i < pixels; ++i, dst += 4 ) {
            switch ( format ) {
            case ARGB_8888: dst[0] = src[3]; dst[1] = src[2]; dst[2] = src[1]; dst[3] = src[0]; src += 4; break;
            case ABGR_8888: dst[0] = src[1]; dst[1] = src[2]; dst[2] = src[3]; dst[3] = src[0]; src += 4; break;
            case RGB_888:   dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = 0xFF; src += 3; break;
            default:        dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 0xFF; src += 3; break; // BGR_888
            }
        }
    }

    /** Bytes of one stored row (of blocks for BC formats) of mip `mip`. */
    inline size_t SrcRowBytes( const Header& h, const Layout& l, uint32_t mip ) {
        const uint32_t w = MipDim( h.Width, mip );
        return l.SrcBytesPerPixel ? size_t( w ) * l.SrcBytesPerPixel : DDS::RowPitch( l.Gpu, w );
    }

    /** Reads rows of file mip `mip` in the GPU layout. `created`: the mips below mip 0, smallest first, when the file
        only holds mip 0 (h.MipCount counts them all); else null. `scratch` holds rows that need converting. */
    template <class File>
    bool ReadRows( File& file, const Header& h, const Layout& l, const std::vector<uint8_t>* created, uint32_t mip, uint32_t firstRow,
        uint32_t rowCount, uint8_t* dst, std::vector<uint8_t>& scratch ) {
        const size_t rowBytes = SrcRowBytes( h, l, mip ), bytes = rowBytes * rowCount;
        size_t at = rowBytes * firstRow;
        if ( !created || mip > 0 ) at += SrcTailBytes( h, l, mip + 1 );   // smaller mips come first
        uint8_t* to = dst;
        if ( l.Swizzle ) {
            if ( scratch.size() < bytes ) scratch.resize( bytes );
            to = scratch.data();
        }
        if ( created && mip > 0 ) {
            if ( at + bytes > created->size() ) return false;
            std::memcpy( to, created->data() + at, bytes );
        } else {
            const long pos = static_cast<long>( sizeof( Header ) + at );
            if ( file.Pos() != pos && file.Seek( pos ) != 0 ) return false;
            if ( file.Read( to, static_cast<long>( bytes ) ) != static_cast<long>( bytes ) ) return false;
        }
        if ( l.Swizzle ) ConvertPixels( h.Format, to, dst, bytes / l.SrcBytesPerPixel );
        return true;
    }

    inline size_t GpuChainBytes( const Header& h, const Layout& l, uint32_t firstMip ) {
        size_t n = 0;
        for ( uint32_t m = firstMip; m < h.MipCount; ++m ) n += GpuMipBytes( h, l, m );
        return n;
    }

    /** Format 90 (TextureZstd::kZTexFormat): the pixel data is a GZTX envelope (Shared/ZTexGztx.h). Reads its header
        and tables from `file` (positioned after the ZTEX header) into `tables`; `view` points into it. False if broken
        or not a plain 2D texture. */
    template <class File>
    bool ReadGztx( File& file, long fileSize, std::vector<uint8_t>& tables, TextureZstd::View& view ) {
        const long size = fileSize - static_cast<long>( sizeof( Header ) );
        tables.resize( sizeof( TextureZstd::FileHeader ) );
        if ( size <= static_cast<long>( tables.size() ) || file.Read( tables.data(), static_cast<long>( tables.size() ) ) != static_cast<long>( tables.size() ) )
            return false;
        const size_t need = TextureZstd::TablesBytes( tables.data(), tables.size() );
        if ( !need || need > static_cast<size_t>( size ) ) return false;
        const size_t had = tables.size();
        tables.resize( need );
        if ( file.Read( tables.data() + had, static_cast<long>( need - had ) ) != static_cast<long>( need - had ) ) return false;
        if ( !TextureZstd::Parse( tables.data(), tables.size(), static_cast<uint64_t>( size ), view ) ) return false;
        const TextureZstd::FileHeader& g = *view.Header;
        return g.ArraySize == 1 && g.Depth == 1 && !( g.Flags & ( TextureZstd::FlagCube | TextureZstd::FlagVolume ) );
    }
}
