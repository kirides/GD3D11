#pragma once
// GZTX inside a ZenGin -C.TEX (ZTEX header with format kZTexFormat = 90, then the GZTX envelope). The logic of the
// two zCTextureFileFormatInternal hooks, shared by ddraw.dll and the zZstdTextures Union plugin. 32-bit only.
//
// LoadTexture(zFILE&, exchange) reads the header inline (no ReadHeader call): its hook peeks at the header and, for
// format 90, does what the original does (texInfo, then ReadData) through BeforeLoadTexture.
// ReadHeader (after the original): reads the GZTX tables and replaces format 90 with a real zTRnd_TextureFormat,
// so ZenGin's format tables (CalcNextBestTexFormat, GetTexFormatInfo, hasAlpha) never see 90.
// ReadData (instead of the original, for textures ReadHeader took): decodes the mips ZenGin wants into the
// zCTextureExchange. BC1/BC2 pass through as DXT1/DXT3 (mips below 4x4 dropped, as zCTex_D3D refuses them); everything
// else is decoded to ARGB_4444 or RGB_565, the only other formats zCTex_D3D builds surfaces for (no DXT5, no 32 bit).
// Each module keeps its own State, so a second hook on the same functions just passes these textures through.

#include "TextureZstd.h"

#include <memory>
#include <mutex>
#include <unordered_map>

namespace ZTexGztx {
    // zCTextureFileFormatInternal members (G1 1.08k and G2 2.6: constructor stores maxPixelDim at +0x44)
    constexpr uint32_t kTexInfoOffset = 0x24, kNumHigherOffset = 0x40, kMaxPixelOffset = 0x44;
    // zFILE virtual slots (same in G1 and G2; MSVC groups the Read overloads, so Read(void*,long) is 51)
    constexpr int kFileSize = 41, kFilePos = 42, kFileSeek = 43, kFileRead = 51;
    // zCTextureExchange virtual slots
    constexpr int kLock = 1, kUnlock = 2, kSetTextureInfo = 3, kGetTextureBuffer = 5;
    // zTRnd_TextureFormat values
    enum ZenFormat : int { ZenARGB4444 = 6, ZenRGB565 = 8, ZenDXT1 = 10, ZenDXT3 = 12 };

    struct TexInfo {   // zCTextureInfo
        int Format, SizeX, SizeY, NumMipMap, RefSizeX, RefSizeY;
        uint32_t AverageColor;
    };

    template <class TRet, class... TArgs> TRet VCall( void* obj, int slot, TArgs... args ) {
        using Fn = TRet( __thiscall* )( void*, TArgs... );
        return ( *reinterpret_cast<Fn**>( obj ) )[slot]( obj, args... );
    }

    /** Converts one w x h subresource of `format` (tight rows) to `target` (B4G4R4A4 or B5G6R5), tight rows of w*2
        bytes. Supplied by the module. */
    using DecodeFn = bool ( * )( DXGI_FORMAT format, const uint8_t* src, uint32_t w, uint32_t h, DXGI_FORMAT target, uint8_t* dst );

    struct Pending {
        std::vector<uint8_t> Tables;
        TextureZstd::View View{};
        long Start = 0;     // file position of the GZTX header
        bool Broken = false;
    };

    struct State {
        std::mutex Mutex;
        std::unordered_map<void*, std::unique_ptr<Pending>> Map;   // by zCTextureFileFormatInternal*
    };

    inline int ZenFormatFor( const TextureZstd::FileHeader& h ) {
        const bool dxtOk = h.Width >= 4 && h.Height >= 4;
        switch ( static_cast<DXGI_FORMAT>( h.Format ) ) {
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: if ( dxtOk ) return ZenDXT1; break;
        case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB: if ( dxtOk ) return ZenDXT3; break;
        default: break;
        }
        return ( h.Flags & TextureZstd::FlagHasAlpha ) ? ZenARGB4444 : ZenRGB565;
    }

    /** Bytes per pixel as ZenGin's texFormatInfoList has them (its pitch rule in ReadData). */
    inline float ZenBpp( int zen ) { return zen == ZenDXT1 ? 0.5f : zen == ZenDXT3 ? 1.0f : 2.0f; }

    /** After the original ReadHeader returned TRUE. Returns true if the texture is a GZTX one (now ours). */
    inline bool AfterReadHeader( State& st, void* ffi, void* file ) {
        using namespace TextureZstd;
        TexInfo& ti = *reinterpret_cast<TexInfo*>( static_cast<uint8_t*>( ffi ) + kTexInfoOffset );
        {
            std::scoped_lock lock( st.Mutex );
            st.Map.erase( ffi );
        }
        if ( ti.Format != static_cast<int>( kZTexFormat ) ) return false;

        auto p = std::make_unique<Pending>();
        p->Start = VCall<long>( file, kFilePos );
        const long size = VCall<long>( file, kFileSize ) - p->Start;
        p->Tables.resize( sizeof( FileHeader ) );
        bool ok = size > static_cast<long>( sizeof( FileHeader ) ) &&
                  VCall<long>( file, kFileRead, static_cast<void*>( p->Tables.data() ), static_cast<long>( sizeof( FileHeader ) ) ) ==
                      static_cast<long>( sizeof( FileHeader ) );
        const size_t need = ok ? TablesBytes( p->Tables.data(), p->Tables.size() ) : 0;
        ok = ok && need && need <= static_cast<size_t>( size );
        if ( ok ) {
            p->Tables.resize( need );
            const long rest = static_cast<long>( need - sizeof( FileHeader ) );
            ok = VCall<long>( file, kFileRead, static_cast<void*>( p->Tables.data() + sizeof( FileHeader ) ), rest ) == rest &&
                 Parse( p->Tables.data(), p->Tables.size(), static_cast<uint64_t>( size ), p->View );
        }
        const FileHeader* h = ok ? p->View.Header : nullptr;
        ok = ok && h->ArraySize == 1 && h->Depth == 1 && !( h->Flags & ( FlagCube | FlagVolume ) );
        // A broken file still gets a real format, so ZenGin's tables stay in range; ReadData then fails cleanly.
        ti.Format = ok ? ZenFormatFor( *h ) : ZenDXT1;
        p->Broken = !ok;
        std::scoped_lock lock( st.Mutex );
        st.Map[ffi] = std::move( p );
        return true;
    }

    /** For the LoadTexture hook: reads the 36-byte header the original reads inline. -1: not ours (file position
        restored, call the original); 1: texInfo set as the original would, and AfterReadHeader ran; now call ReadData. */
    inline int BeforeLoadTexture( State& st, void* ffi, void* file ) {
        const long pos = VCall<long>( file, kFilePos );
        uint32_t hdr[9] = {};
        const bool read = VCall<long>( file, kFileRead, static_cast<void*>( hdr ), static_cast<long>( sizeof( hdr ) ) ) == static_cast<long>( sizeof( hdr ) );
        if ( !read || hdr[1] != 0 || hdr[2] != TextureZstd::kZTexFormat ) {
            VCall<int>( file, kFileSeek, pos );
            return -1;
        }
        memcpy( static_cast<uint8_t*>( ffi ) + kTexInfoOffset, &hdr[2], sizeof( TexInfo ) );
        AfterReadHeader( st, ffi, file );
        return 1;
    }

    /** ZenGin's rule: top mips to drop, while larger than the reference size shifted by numHigherThanRef. */
    inline uint32_t MipsToSkip( const uint8_t* ffi, const TexInfo& ti, uint32_t width, uint32_t height, uint32_t mips ) {
        const int numHigher = *reinterpret_cast<const int*>( ffi + kNumHigherOffset );
        const int maxPixel = *reinterpret_cast<const int*>( ffi + kMaxPixelOffset );
        int maxX = std::min( maxPixel, numHigher >= 0 ? ti.RefSizeX << numHigher : ti.RefSizeX >> -numHigher );
        int maxY = std::min( maxPixel, numHigher >= 0 ? ti.RefSizeY << numHigher : ti.RefSizeY >> -numHigher );
        maxX = std::max( maxX, 1 );
        maxY = std::max( maxY, 1 );
        uint32_t skip = 0;
        while ( mips - skip > 1 && ( static_cast<int>( TextureZstd::MipDim( width, skip ) ) > maxX || static_cast<int>( TextureZstd::MipDim( height, skip ) ) > maxY ) ) ++skip;
        return skip;
    }

    /** ZenGin's own copy rule: srcPitch = bpp * width, whole mip if the pitches match, else line by line. */
    inline void CopyMip( int zenFormat, uint32_t w, uint32_t h, const uint8_t* src, size_t avail, void* data, int destPitch ) {
        const float bpp = ZenBpp( zenFormat );
        const int srcPitch = static_cast<int>( bpp * w );
        const size_t mipBytes = static_cast<size_t>( bpp * w * h );
        if ( destPitch == srcPitch ) {
            memcpy( data, src, std::min( mipBytes, avail ) );
        } else {
            for ( uint32_t y = 0; y < h && size_t( y + 1 ) * srcPitch <= avail; ++y )
                memcpy( static_cast<uint8_t*>( data ) + size_t( y ) * destPitch, src + size_t( y ) * srcPitch, srcPitch );
        }
    }

    /** Instead of the original ReadData. -1: not ours (call the original), else ZenGin's zBOOL. */
    inline int ReadData( State& st, void* ffi, void* file, void* exchange, DecodeFn decode ) {
        using namespace TextureZstd;
        std::unique_ptr<Pending> p;
        {
            std::scoped_lock lock( st.Mutex );
            auto it = st.Map.find( ffi );
            if ( it == st.Map.end() ) return -1;
            p = std::move( it->second );
            st.Map.erase( it );
        }
        if ( p->Broken ) return 0;
        uint8_t* base = static_cast<uint8_t*>( ffi );
        TexInfo& ti = *reinterpret_cast<TexInfo*>( base + kTexInfoOffset );
        const View& v = p->View;
        const FileHeader& h = *v.Header;

        const uint32_t mips = h.MipCount, skip = MipsToSkip( base, ti, h.Width, h.Height, mips );
        uint32_t count = mips - skip;
        const bool passThrough = ti.Format == ZenDXT1 || ti.Format == ZenDXT3;
        if ( passThrough ) {   // zCTex_D3D fails DXT mips under 4x4
            while ( count > 1 && ( MipDim( h.Width, skip + count - 1 ) < 4 || MipDim( h.Height, skip + count - 1 ) < 4 ) ) --count;
            if ( MipDim( h.Width, skip ) < 4 || MipDim( h.Height, skip ) < 4 ) return 0;
        }

        // One read of the frames those mips need (smallest mips come first in the payload).
        uint64_t lo = UINT64_MAX, hi = 0;
        for ( uint32_t i = 0; i < h.FrameCount; ++i ) {
            const Frame& f = v.Frames[i];
            if ( f.FirstSubresource + ( f.Dest == DestRows ? 1 : f.SubresourceCount ) <= skip ) continue;
            lo = std::min( lo, f.FileOffset );
            hi = std::max( hi, f.FileOffset + f.CompressedBytes );
        }
        if ( lo >= hi ) return 0;
        std::vector<uint8_t> packed( static_cast<size_t>( hi - lo ) );
        VCall<int>( file, kFileSeek, static_cast<long>( p->Start + lo ) );
        if ( VCall<long>( file, kFilePos ) != static_cast<long>( p->Start + lo ) ) return 0;
        if ( VCall<long>( file, kFileRead, static_cast<void*>( packed.data() ), static_cast<long>( packed.size() ) ) != static_cast<long>( packed.size() ) )
            return 0;
        std::vector<uint8_t> tight;
        DecodeBuffers bufs;
        auto readFrame = [&]( const Frame& f, std::vector<uint8_t>& ) -> const uint8_t* { return packed.data() + ( f.FileOffset - lo ); };
        if ( !DecodeTight( v, skip, mips - skip, tight, 0, readFrame, bufs ) ) return 0;

        ti.SizeX = static_cast<int>( MipDim( h.Width, skip ) );
        ti.SizeY = static_cast<int>( MipDim( h.Height, skip ) );
        ti.NumMipMap = static_cast<int>( count );
        if ( !VCall<int>( exchange, kLock, 2 /* zTEX_LOCK_WRITE */ ) ) return 0;
        VCall<int>( exchange, kSetTextureInfo, static_cast<const TexInfo*>( &ti ) );

        const DXGI_FORMAT target = ti.Format == ZenARGB4444 ? DXGI_FORMAT_B4G4R4A4_UNORM : DXGI_FORMAT_B5G6R5_UNORM;
        std::vector<uint8_t> conv;
        for ( int i = static_cast<int>( count ) - 1; i >= 0; --i ) {
            void* data = nullptr;
            int destPitch = 0;
            if ( !VCall<int>( exchange, kGetTextureBuffer, i, &data, &destPitch ) || !data ) return 0;
            const uint32_t sub = skip + static_cast<uint32_t>( i );
            const uint32_t w = MipDim( h.Width, sub ), ht = MipDim( h.Height, sub );
            const uint8_t* src = tight.data() + ( TightOffset( v, skip, sub ) - TightOffset( v, skip, skip ) );
            const size_t srcBytes = size_t( v.Subs[sub].RowBytes ) * v.Subs[sub].Rows;
            if ( !passThrough ) {
                conv.resize( size_t( w ) * ht * 2 );
                if ( !decode || !decode( v.Format, src, w, ht, target, conv.data() ) ) return 0;
                src = conv.data();
            }
            CopyMip( ti.Format, w, ht, src, passThrough ? srcBytes : conv.size(), data, destPitch );
        }
        // Leave the file at its end, as the original does with skipUnreadBytes.
        VCall<int>( file, kFileSeek, VCall<long>( file, kFileSize ) );
        return VCall<int>( exchange, kUnlock ) ? 1 : 0;
    }
}
