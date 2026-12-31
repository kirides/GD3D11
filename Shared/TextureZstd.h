#pragma once
// Header-only: the GZTX zstd texture envelope (docs/TEXTURE_ZSTD.md). Shared by ddraw, the zZstdTextures Union plugin
// and the TexZstd converter. Needs only the CRT, <dxgiformat.h> and <zstd.h>.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include <dxgiformat.h>
#include <zstd.h>

namespace TextureZstd {
    constexpr char kMagic[4] = { 'G', 'Z', 'T', 'X' };
    constexpr uint16_t kVersion = 1;
    /** Largest uncompressed frame: one DirectStorage request each, also the CPU decode unit. */
    constexpr uint32_t kFrameBytes = 256u << 10;
    /** D3D12 placed-footprint rules the payload is laid out by (D3D12_TEXTURE_DATA_PITCH/PLACEMENT_ALIGNMENT). */
    constexpr uint32_t kPitchAlign = 256, kPlacementAlign = 512;
    /** File extension of standalone replacement files (`<name>_NORMAL.ZTX` beside `<name>_NORMAL.DDS`). */
    constexpr const char* kExtension = ".ZTX";
    /** zTRnd_TextureFormat of a compiled `-C.TEX` whose pixel data is a GZTX envelope. ZenGin's list ends at
        DXT5 = 14 (zRND_TEX_FORMAT_COUNT = 15) in G1 and G2, so 90 ('Z') is unused by both. */
    constexpr uint32_t kZTexFormat = 90;

    enum Flags : uint32_t {
        FlagCube = 1u << 0,
        FlagVolume = 1u << 1,
        FlagHasAlpha = 1u << 2,     // alpha carries data (alpha test/blend), as ZenGin's hasAlpha
        FlagNormalMap = 1u << 3,    // informational: a tangent-space normal map
        FlagLossy = 1u << 4,        // informational: BLER (lossy block entropy reduction) was applied
    };

    /** How a frame maps onto the texture, as a DirectStorage destination. */
    enum Dest : uint8_t {
        DestRows = 0,          // rows [FirstRow, FirstRow+RowCount) of one depth slice of one subresource (TEXTURE_REGION)
        DestSubresources = 1,  // whole subresources [First, First+Count) (MULTIPLE_SUBRESOURCES_RANGE)
    };
    enum Codec : uint8_t { CodecStored = 0, CodecZstd = 1 };
    /** = DSTORAGE_GACL_SHUFFLE_TRANSFORM_TYPE (and GACL's 1..4 transform ids). BC7 (5) has no CPU reverse here. */
    enum Transform : uint8_t { ShuffleNone = 0, ShuffleBC1 = 1, ShuffleBC3 = 2, ShuffleBC4 = 3, ShuffleBC5 = 4 };

#pragma pack(push, 1)
    struct FileHeader {
        char Magic[4];
        uint16_t Version;
        uint16_t HeaderBytes;           // sizeof(FileHeader)
        uint32_t Format;                // DXGI_FORMAT
        uint32_t Width, Height, Depth;
        uint16_t MipCount, ArraySize;   // ArraySize counts cube faces (6 per cube)
        uint32_t Flags;
        uint32_t SubresourceCount;      // MipCount * ArraySize, index = mip + slice * MipCount
        uint32_t FrameCount;
        uint32_t SubresourceTable;      // offsets from the start of FileHeader
        uint32_t FrameTable;
        uint64_t PayloadBytes;          // compressed frames, total
        uint64_t FootprintBytes;        // uncompressed size in footprint layout (GetCopyableFootprints TotalBytes)
        uint32_t Reserved[4];
    };
    struct Subresource {
        uint32_t Width, Height, Depth;
        uint32_t Rows;                  // rows of blocks (pixel rows for uncompressed formats)
        uint32_t RowBytes;              // tight bytes per row
        uint32_t RowPitch;              // RowBytes rounded up to kPitchAlign
        uint64_t Offset;                // in the footprint layout, kPlacementAlign aligned
    };
    struct Frame {
        uint64_t FileOffset;            // from the start of FileHeader
        uint32_t CompressedBytes;
        uint32_t UncompressedBytes;     // exactly the DirectStorage destination size
        uint32_t FirstSubresource;
        uint32_t SubresourceCount;      // DestSubresources
        uint32_t FirstRow, RowCount;    // DestRows
        uint16_t Slice;                 // DestRows: depth slice of a volume
        uint8_t Dest, Codec, Transform;
        uint8_t Reserved[3];
    };
#pragma pack(pop)
    static_assert( sizeof( FileHeader ) == 80 && sizeof( Subresource ) == 32 && sizeof( Frame ) == 40 );

    // ---------------------------------------------------------------- formats

    inline uint32_t BlockBytes( DXGI_FORMAT f ) {
        switch ( f ) {
        case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
            return 8;
        case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
            return 16;
        default:
            return 0;
        }
    }

    /** Bits per pixel of the uncompressed formats the envelope accepts; 0 = unsupported or block compressed. */
    inline uint32_t PixelBits( DXGI_FORMAT f ) {
        switch ( f ) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: return 128;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R32G32_FLOAT: return 64;
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R32_FLOAT: return 32;
        case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM: return 16;
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_A8_UNORM: return 8;
        default: return 0;
        }
    }

    inline bool IsSupportedFormat( DXGI_FORMAT f ) { return BlockBytes( f ) || PixelBits( f ); }

    /** Tight bytes per row and the number of rows of one depth slice of a w x h surface. */
    inline void RowLayout( DXGI_FORMAT f, uint32_t w, uint32_t h, uint32_t& rowBytes, uint32_t& rows ) {
        if ( const uint32_t bb = BlockBytes( f ) ) {
            rowBytes = std::max( 1u, ( w + 3 ) / 4 ) * bb;
            rows = std::max( 1u, ( h + 3 ) / 4 );
        } else {
            rowBytes = ( w * PixelBits( f ) + 7 ) / 8;
            rows = h;
        }
    }

    inline uint64_t AlignUp( uint64_t v, uint64_t a ) { return ( v + a - 1 ) / a * a; }
    inline uint32_t MipDim( uint32_t v, uint32_t mip ) { return std::max( 1u, v >> mip ); }

    /** Uncompressed footprint bytes of one subresource: what GetCopyableFootprints counts for it alone. */
    inline uint64_t SubresourceBytes( const Subresource& s ) {
        return uint64_t( s.RowPitch ) * ( uint64_t( s.Rows ) * s.Depth - 1 ) + s.RowBytes;
    }

    /** The D3D12 placed-footprint layout of the whole resource (= GetCopyableFootprints from subresource 0, base 0).
        Returns the total bytes. */
    inline uint64_t BuildFootprints( DXGI_FORMAT f, uint32_t width, uint32_t height, uint32_t depth, uint32_t mips,
        uint32_t arraySize, std::vector<Subresource>& out ) {
        out.clear();
        uint64_t offset = 0, total = 0;
        for ( uint32_t slice = 0; slice < arraySize; ++slice ) {
            for ( uint32_t m = 0; m < mips; ++m ) {
                Subresource s{};
                s.Width = MipDim( width, m );
                s.Height = MipDim( height, m );
                s.Depth = MipDim( depth, m );
                RowLayout( f, s.Width, s.Height, s.RowBytes, s.Rows );
                s.RowPitch = static_cast<uint32_t>( AlignUp( s.RowBytes, kPitchAlign ) );
                s.Offset = AlignUp( offset, kPlacementAlign );
                total = s.Offset + SubresourceBytes( s );
                offset = s.Offset + uint64_t( s.RowPitch ) * s.Rows * s.Depth;
                out.push_back( s );
            }
        }
        return total;
    }

    /** Where a frame's uncompressed bytes go in the footprint layout. */
    inline uint64_t FrameFootprintOffset( const Frame& fr, const Subresource* subs ) {
        const Subresource& s = subs[fr.FirstSubresource];
        if ( fr.Dest == DestRows ) return s.Offset + uint64_t( s.RowPitch ) * ( uint64_t( fr.Slice ) * s.Rows + fr.FirstRow );
        return s.Offset;
    }

    /** The uncompressed size a frame must have (DirectStorage checks it against the destination). */
    inline uint64_t FrameExpectedBytes( const Frame& fr, const Subresource* subs ) {
        if ( fr.Dest == DestRows ) {
            const Subresource& s = subs[fr.FirstSubresource];
            return uint64_t( s.RowPitch ) * ( fr.RowCount - 1 ) + s.RowBytes;
        }
        const Subresource& first = subs[fr.FirstSubresource];
        const Subresource& last = subs[fr.FirstSubresource + fr.SubresourceCount - 1];
        return last.Offset + SubresourceBytes( last ) - first.Offset;
    }

    // ---------------------------------------------------------------- parsing

    /** A parsed envelope; pointers into the caller's buffer (header + tables; the payload may be elsewhere). */
    struct View {
        const FileHeader* Header = nullptr;
        const Subresource* Subs = nullptr;
        const Frame* Frames = nullptr;
        DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
        /** Bytes from the start of the header that hold the header and both tables. */
        size_t TablesEnd = 0;
    };

    /** Bytes needed to parse the tables (read the first sizeof(FileHeader) bytes, then this many). 0 = not GZTX. */
    inline size_t TablesBytes( const void* data, size_t size ) {
        if ( size < sizeof( FileHeader ) ) return 0;
        FileHeader h;
        memcpy( &h, data, sizeof( h ) );
        if ( memcmp( h.Magic, kMagic, 4 ) != 0 || h.Version != kVersion || h.HeaderBytes != sizeof( FileHeader ) ) return 0;
        const uint64_t subsEnd = uint64_t( h.SubresourceTable ) + uint64_t( h.SubresourceCount ) * sizeof( Subresource );
        const uint64_t framesEnd = uint64_t( h.FrameTable ) + uint64_t( h.FrameCount ) * sizeof( Frame );
        const uint64_t end = std::max( subsEnd, framesEnd );
        return end > ( 64u << 20 ) ? 0 : static_cast<size_t>( end );
    }

    /** Validates header and tables in [data, data+size) (size must cover TablesBytes); payload bounds are checked
        against fileSize. Every frame is checked against the footprint layout, so a decoder can trust the tables. */
    inline bool Parse( const void* data, size_t size, uint64_t fileSize, View& out ) {
        out = {};
        const size_t need = TablesBytes( data, size );
        if ( !need || size < need ) return false;
        const auto* base = static_cast<const uint8_t*>( data );
        const auto* h = reinterpret_cast<const FileHeader*>( base );
        const DXGI_FORMAT f = static_cast<DXGI_FORMAT>( h->Format );
        if ( !IsSupportedFormat( f ) || !h->Width || !h->Height || !h->Depth || !h->MipCount || !h->ArraySize ) return false;
        if ( h->MipCount > 16 || h->Width > 16384 || h->Height > 16384 || h->Depth > 2048 ) return false;
        if ( h->SubresourceCount != uint32_t( h->MipCount ) * h->ArraySize || !h->FrameCount ) return false;
        if ( ( h->Flags & FlagVolume ) && h->ArraySize != 1 ) return false;
        if ( h->SubresourceTable % 8 || h->FrameTable % 8 ) return false;

        std::vector<Subresource> expect;
        const uint64_t total = BuildFootprints( f, h->Width, h->Height, h->Depth, h->MipCount, h->ArraySize, expect );
        const auto* subs = reinterpret_cast<const Subresource*>( base + h->SubresourceTable );
        if ( total != h->FootprintBytes || memcmp( subs, expect.data(), expect.size() * sizeof( Subresource ) ) != 0 ) return false;

        const auto* frames = reinterpret_cast<const Frame*>( base + h->FrameTable );
        uint64_t payload = 0;
        for ( uint32_t i = 0; i < h->FrameCount; ++i ) {
            const Frame& fr = frames[i];
            if ( fr.FirstSubresource >= h->SubresourceCount || fr.Codec > CodecZstd || fr.Transform > ShuffleBC5 ) return false;
            if ( fr.Dest == DestRows ) {
                const Subresource& s = subs[fr.FirstSubresource];
                if ( !fr.RowCount || fr.FirstRow + uint64_t( fr.RowCount ) > s.Rows || fr.Slice >= s.Depth ) return false;
            } else if ( fr.Dest == DestSubresources ) {
                if ( !fr.SubresourceCount || fr.FirstSubresource + uint64_t( fr.SubresourceCount ) > h->SubresourceCount ) return false;
            } else {
                return false;
            }
            const uint64_t bytes = FrameExpectedBytes( fr, subs );
            if ( bytes != fr.UncompressedBytes || bytes > kFrameBytes ) return false;
            if ( fr.Codec == CodecStored && fr.CompressedBytes != fr.UncompressedBytes ) return false;
            if ( fr.FileOffset + fr.CompressedBytes > fileSize || fr.FileOffset < need ) return false;
            payload += fr.CompressedBytes;
        }
        if ( payload != h->PayloadBytes ) return false;

        out.Header = h;
        out.Subs = subs;
        out.Frames = frames;
        out.Format = f;
        out.TablesEnd = need;
        return true;
    }

    // ---------------------------------------------------------------- GACL shuffle reverse (v1 patterns)

    /** Reverses GACL's BC1/BC3/BC4/BC5 shuffle (Lib/shuffle/bc*.cpp, version 1) of `size` bytes from src into dst. */
    inline bool Unshuffle( uint8_t transform, const uint8_t* src, uint8_t* dst, size_t size ) {
        auto copyN = []( uint8_t*& d, const uint8_t*& s, size_t n ) { memcpy( d, s, n ); d += n; s += n; };
        switch ( transform ) {
        case ShuffleNone:
            memcpy( dst, src, size );
            return true;
        case ShuffleBC1: {   // blocks in pairs: e0 (2), e1 (2), indices (4)
            if ( size % 8 ) return false;
            const size_t blocks = size / 8, shuffled = blocks / 2 * 16;
            const uint8_t *e0 = src, *e1 = src + shuffled / 4, *ix = src + shuffled / 2;
            uint8_t* d = dst;
            for ( size_t b = 0; b < blocks / 2 * 2; ++b ) { copyN( d, e0, 2 ); copyN( d, e1, 2 ); copyN( d, ix, 4 ); }
            memcpy( d, src + shuffled, size - shuffled );
            return true;
        }
        case ShuffleBC3: {   // blocks in quads: a0 (1), a1 (1), alpha indices (6), e0 (2), e1 (2), color indices (4)
            if ( size % 16 ) return false;
            const size_t blocks = size / 16, S = blocks / 4 * 64;
            const uint8_t *a0 = src, *a1 = src + S / 16, *ai = src + S / 8, *e0 = src + S / 2, *e1 = src + S / 2 + S / 8,
                          *ci = src + S / 2 + S / 4;
            uint8_t* d = dst;
            for ( size_t b = 0; b < blocks / 4 * 4; ++b ) {
                copyN( d, a0, 1 ); copyN( d, a1, 1 ); copyN( d, ai, 6 ); copyN( d, e0, 2 ); copyN( d, e1, 2 ); copyN( d, ci, 4 );
            }
            memcpy( d, src + S, size - S );
            return true;
        }
        case ShuffleBC4: {   // quads: r0 (1), r1 (1), indices (6)
            if ( size % 8 ) return false;
            const size_t blocks = size / 8, S = blocks / 4 * 32;
            const uint8_t *r0 = src, *r1 = src + S / 8, *ix = src + S / 4;
            uint8_t* d = dst;
            for ( size_t b = 0; b < blocks / 4 * 4; ++b ) { copyN( d, r0, 1 ); copyN( d, r1, 1 ); copyN( d, ix, 6 ); }
            memcpy( d, src + S, size - S );
            return true;
        }
        case ShuffleBC5: {   // quads: r0, r1, red indices, g0, g1, green indices
            if ( size % 16 ) return false;
            const size_t blocks = size / 16, S = blocks / 4 * 64;
            const uint8_t *r0 = src, *r1 = src + S / 16, *ri = src + 2 * S / 16, *g0 = src + 8 * S / 16, *g1 = src + 9 * S / 16,
                          *gi = src + 10 * S / 16;
            uint8_t* d = dst;
            for ( size_t b = 0; b < blocks / 4 * 4; ++b ) {
                copyN( d, r0, 1 ); copyN( d, r1, 1 ); copyN( d, ri, 6 ); copyN( d, g0, 1 ); copyN( d, g1, 1 ); copyN( d, gi, 6 );
            }
            memcpy( d, src + S, size - S );
            return true;
        }
        default:
            return false;
        }
    }

    // ---------------------------------------------------------------- CPU decode

    /** Decodes one frame (compressed bytes at `src`) into `dst` (UncompressedBytes). `scratch` holds the shuffled
        stream when there is a transform. */
    inline bool DecodeFrame( const Frame& fr, const uint8_t* src, uint8_t* dst, std::vector<uint8_t>& scratch ) {
        if ( fr.Codec == CodecStored ) {
            if ( fr.Transform != ShuffleNone ) return false;
            memcpy( dst, src, fr.UncompressedBytes );
            return true;
        }
        uint8_t* out = dst;
        if ( fr.Transform != ShuffleNone ) {
            if ( scratch.size() < fr.UncompressedBytes ) scratch.resize( kFrameBytes );
            out = scratch.data();
        }
        const size_t got = ZSTD_decompress( out, fr.UncompressedBytes, src, fr.CompressedBytes );
        if ( ZSTD_isError( got ) || got != fr.UncompressedBytes ) return false;
        return fr.Transform == ShuffleNone || Unshuffle( fr.Transform, out, dst, fr.UncompressedBytes );
    }

    /** Tight layout of subresources [first, count) of one array slice range: each subresource's rows back to back
        at RowBytes pitch, the subresources one after another (the DDS / GfxTexture::Init chain order). */
    inline uint64_t TightOffset( const View& v, uint32_t first, uint32_t sub ) {
        uint64_t o = 0;
        for ( uint32_t i = first; i < sub; ++i ) o += uint64_t( v.Subs[i].RowBytes ) * v.Subs[i].Rows * v.Subs[i].Depth;
        return o;
    }

    /** Decodes every frame that touches subresources [first, first+count) and writes them in the tight layout into
        `out` after `prefix` bytes (resized). `readFrame(frame, buffer)` must return a pointer to the frame's CompressedBytes (it may use
        `buffer`). Frames wholly outside the range are not read. */
    struct DecodeBuffers {
        std::vector<uint8_t> Frame;     // readFrame's buffer
        std::vector<uint8_t> Scratch;   // shuffled stream
        std::vector<uint8_t> Out;       // one decoded frame
    };

    /** Decodes tight rows of a plain 2D texture on demand, holding one frame at a time. `ReadAt( offset, dst, bytes )`
        reads from the envelope (offset 0 = FileHeader). */
    template <class ReadAt>
    class RowDecoder {
    public:
        RowDecoder( const View& v, DecodeBuffers& buf, ReadAt readAt ) : m_View( v ), m_Buf( buf ), m_ReadAt( std::move( readAt ) ) {}

        bool Read( uint32_t sub, uint32_t firstRow, uint32_t rowCount, uint8_t* dst ) {
            if ( sub >= m_View.Header->SubresourceCount ) return false;
            const Subresource& s = m_View.Subs[sub];
            for ( const uint32_t end = firstRow + rowCount; firstRow < end; ) {
                if ( !Holds( m_Current, sub, firstRow ) && !Decode( sub, firstRow ) ) return false;
                const Frame& fr = m_View.Frames[m_Current];
                const bool rows = fr.Dest == DestRows;
                const uint32_t begin = rows ? fr.FirstRow : 0, stop = std::min( end, begin + ( rows ? fr.RowCount : s.Rows ) );
                const uint8_t* src = m_Buf.Out.data() + ( rows ? 0 : static_cast<size_t>( s.Offset - m_View.Subs[fr.FirstSubresource].Offset ) );
                for ( ; firstRow < stop; ++firstRow, dst += s.RowBytes )
                    memcpy( dst, src + size_t( firstRow - begin ) * s.RowPitch, s.RowBytes );
            }
            return true;
        }

    private:
        bool Holds( uint32_t frame, uint32_t sub, uint32_t row ) const {
            if ( frame >= m_View.Header->FrameCount ) return false;
            const Frame& fr = m_View.Frames[frame];
            if ( fr.Dest == DestRows ) return fr.FirstSubresource == sub && row >= fr.FirstRow && row - fr.FirstRow < fr.RowCount;
            return sub >= fr.FirstSubresource && sub - fr.FirstSubresource < fr.SubresourceCount && row < m_View.Subs[sub].Rows;
        }
        bool Decode( uint32_t sub, uint32_t row ) {
            uint32_t i = 0;
            while ( i < m_View.Header->FrameCount && !Holds( i, sub, row ) ) ++i;
            m_Current = UINT32_MAX;
            if ( i == m_View.Header->FrameCount ) return false;
            const Frame& fr = m_View.Frames[i];
            m_Buf.Frame.resize( fr.CompressedBytes );
            m_Buf.Out.resize( fr.UncompressedBytes );
            if ( !m_ReadAt( fr.FileOffset, m_Buf.Frame.data(), fr.CompressedBytes ) || !DecodeFrame( fr, m_Buf.Frame.data(), m_Buf.Out.data(), m_Buf.Scratch ) )
                return false;
            m_Current = i;
            return true;
        }

        const View& m_View;
        DecodeBuffers& m_Buf;
        ReadAt m_ReadAt;
        uint32_t m_Current = UINT32_MAX;
    };

    template <class ReadFrame>
    bool DecodeTight( const View& v, uint32_t first, uint32_t count, std::vector<uint8_t>& out, size_t prefix, ReadFrame&& readFrame,
        DecodeBuffers& buf ) {
        const uint32_t end = first + count;
        out.resize( prefix + static_cast<size_t>( TightOffset( v, first, end ) ) );
        std::vector<uint8_t>& frameOut = buf.Out;
        for ( uint32_t i = 0; i < v.Header->FrameCount; ++i ) {
            const Frame& fr = v.Frames[i];
            const uint32_t fFirst = fr.FirstSubresource, fEnd = fr.Dest == DestRows ? fFirst + 1 : fFirst + fr.SubresourceCount;
            if ( fEnd <= first || fFirst >= end ) continue;
            const uint8_t* src = readFrame( fr, buf.Frame );
            if ( !src ) return false;
            frameOut.resize( fr.UncompressedBytes );
            if ( !DecodeFrame( fr, src, frameOut.data(), buf.Scratch ) ) return false;
            const uint64_t base = FrameFootprintOffset( fr, v.Subs );
            for ( uint32_t s = std::max( fFirst, first ); s < std::min( fEnd, end ); ++s ) {
                const Subresource& sr = v.Subs[s];
                uint8_t* dst = out.data() + prefix + TightOffset( v, first, s );
                uint32_t rowBegin = 0, rowEnd = sr.Rows * sr.Depth;   // rows over all depth slices
                uint64_t srcStart = sr.Offset - base;                  // footprint offset of the subresource's row 0
                if ( fr.Dest == DestRows ) {
                    rowBegin = fr.Slice * sr.Rows + fr.FirstRow;
                    rowEnd = rowBegin + fr.RowCount;
                    srcStart = 0;
                    for ( uint32_t r = rowBegin; r < rowEnd; ++r )
                        memcpy( dst + uint64_t( r ) * sr.RowBytes, frameOut.data() + uint64_t( r - rowBegin ) * sr.RowPitch, sr.RowBytes );
                    continue;
                }
                for ( uint32_t r = rowBegin; r < rowEnd; ++r )
                    memcpy( dst + uint64_t( r ) * sr.RowBytes, frameOut.data() + srcStart + uint64_t( r ) * sr.RowPitch, sr.RowBytes );
            }
        }
        return true;
    }
}
