#include "../pch.h"
#include "D3D12Texture.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../Toolbox.h"
#include "../zFILE_VDFS.h"
#include "../DDSFormat.h"

#include <fstream>
#include <algorithm>
#include <cstdint>
#include "D3D12TilePool.h"

// The failure log names the format; pch.h keeps magic_enum's default range small, so cover every DXGI_FORMAT.
template <> struct magic_enum::customize::enum_range<DXGI_FORMAT> {
    static constexpr int min = 0;
    static constexpr int max = DXGI_FORMAT_A4B4G4R4_UNORM;
};

using Microsoft::WRL::ComPtr;

namespace {
    inline D3D12GraphicsEngine* Engine12() {
        return static_cast<D3D12GraphicsEngine*>( Engine::GraphicsEngine );
    }

    // The three legacy packed 16-bit formats Gothic's DDraw surface wrapper treats specially (see
    // D3D12Texture::Is16BitTexture, consumed by MyDirectDrawSurface7's lock sizing). NOT a general
    // "is 2-byte pixel" test — R8G8 / R16 are also 16 bpp but must not be flagged here. (Format decoding
    // and the pitch/size math live in the shared DDSFormat.h — see the DDS:: namespace.)
    inline bool Is16Bit( DXGI_FORMAT f ) {
        return f == DXGI_FORMAT_B5G6R5_UNORM || f == DXGI_FORMAT_B5G5R5A1_UNORM || f == DXGI_FORMAT_B4G4R4A4_UNORM;
    }

    /** Scratch buffer for the multi-mip UpdateData accumulation, pooled per thread.

        Gothic hands a texture's mips over one after another, synchronously, on the thread that is
        loading it (see FakeDirectDrawSurface7::Unlock) — so a single buffer per thread is enough, and
        keeping it thread_local means no lock and no cross-thread sharing on the async load path
        (UpdateDataDeferred forwards straight to UpdateData here, unlike D3D11). Owner is what the
        chain currently belongs to, purely to catch a violation of that ordering invariant.

        This must NOT be a per-texture member: that retains a full system-memory copy of every
        texture's mip chain for the texture's entire lifetime, growing with resolution — the D3D12/D3D11
        system-memory discrepancy this replaced. D3D11's equivalent is the file-scope `stagingBuffer`
        in D3D11Texture.cpp. */
    struct MipScratch {
        std::vector<uint8_t> Data;
        const void* Owner = nullptr;
    };
    thread_local MipScratch t_MipScratch;

    // Reuse the scratch allocation below this size, release it above. Sized to comfortably cover a
    // 4096² BC3 chain (~22 MB, the practical ceiling for HD texture packs) so the common case never
    // re-allocates, while an 8k/16k outlier doesn't permanently park ~90-350 MB of VA on the thread.
    constexpr size_t kMipScratchRetainBytes = 24ull * 1024 * 1024;
}

XRESULT D3D12Texture::BindToPixelShader( int slot )
{
    Engine12()->SetVideoTextureSlot( slot, this );
    return XR_SUCCESS;
}

D3D12Texture::~D3D12Texture()
{
    D3D12GraphicsEngine* engine = Engine12();
    //engine->UglySyncrhonizationWorkaroundWaitForGpuIdle();
    //engine->FreeSrvSlot( m_SrvSlot );
    m_HasSrv = false;

    // Frames in flight may still sample the tiles: they go back to the pool once those have retired.
    if ( m_Tiled ) engine->QueueAfterFrameRetired( [tiles = std::move( m_Tiled )]() {} );

    // The resource owns its memory, so deferring it keeps the heap block alive for in-flight frames too.
    if ( m_Texture && m_SrvSlot != 0xFFFFFFFFu ) {
        engine->QueueSrvResourceForRelease( m_SrvSlot, m_Texture );
    } else if ( m_Texture ) {
        engine->QueueResourceForRelease( m_Texture );
    }

    m_Texture.Reset();

    /*engine->QueueSrvResourceForRelease( m_SrvSlot, m_Texture );
    engine->QueueSrvResourceForRelease( m_SrvSlot, m_Texture );
    m_Texture.Reset();*/
}

XRESULT D3D12Texture::Init( INT2 size, ETextureFormat format, unsigned int mipMapCount, const void* data, const std::string& fileName ) {
    m_Format = static_cast<DXGI_FORMAT>( format );
    m_Size = size;
    m_MipMapCount = std::max<unsigned int>( 1, mipMapCount );
    if ( !fileName.empty() ) m_DebugName = fileName;
    return CreateAndUpload( data ) ? XR_SUCCESS : XR_FAILED;
}

XRESULT D3D12Texture::InitFromRows( INT2 size, ETextureFormat format, unsigned int mipMapCount, const TextureRowSource& rows, const std::string& fileName ) {
    m_Format = static_cast<DXGI_FORMAT>( format );
    m_Size = size;
    m_MipMapCount = std::max<unsigned int>( 1, mipMapCount );
    if ( !fileName.empty() ) m_DebugName = fileName;
    if ( !CreateResource() || !Engine12()->UploadTextureRows( m_Texture.Get(), 0, m_MipMapCount, rows ) ) return XR_FAILED;
    CreateSRV();
    return XR_SUCCESS;
}

XRESULT D3D12Texture::Init( const uint8_t* data, size_t size, const std::string& debugFileName ) {
    if ( !debugFileName.empty() ) m_DebugName = debugFileName;
    return InitFromDDS( data, size, debugFileName );
}

XRESULT D3D12Texture::Init( const std::string& file ) {
    if ( !file.empty() ) m_DebugName = file;
    std::vector<uint8_t> bytes;

    if ( std::filesystem::path( file ).is_absolute() ) {
        std::ifstream f( file, std::ios::binary | std::ios::ate );
        if ( !f ) { Logging::Err( "D3D12Texture: failed to open {}", file ); return XR_FAILED; }
        std::streamsize sz = f.tellg();
        f.seekg( 0, std::ios::beg );
        bytes.resize( static_cast<size_t>( sz ) );
        if ( !f.read( reinterpret_cast<char*>( bytes.data() ), sz ) ) return XR_FAILED;
    } else {
        zFILE_VDFS::Ptr vdfsFile = ( !file.empty() && file[0] != '\\' )
            ? zFILE_VDFS::Create( ( "\\" + file ).c_str() )
            : zFILE_VDFS::Create( file.c_str() );
        if ( !vdfsFile || !vdfsFile->Exists() || vdfsFile->Open( false ) != zERROR_NONE ) {
            Logging::Err( "D3D12Texture: failed to load texture from VDFS: {}", file );
            return XR_FAILED;
        }
        bytes.resize( vdfsFile->Size() );
        vdfsFile->Read( bytes.data(), bytes.size() );
        vdfsFile->Close();
    }

    return InitFromDDS( bytes.data(), bytes.size(), file );
}

void D3D12Texture::SetDebugName( const char* debugName )
{
    if ( m_Texture ) {
        m_Texture->SetNameA( debugName, std::strlen( debugName ) );
    }
}

/** DDS parser covering the common resource types: BC1..BC7 (via FOURCC or the DX10-extended header),
    the legacy float/16-bit FOURCC D3DFMT codes, DX10-extended arbitrary DXGI formats, and uncompressed
    8/16/32-bit surfaces resolved from their channel masks (RGBA/BGRA/BGRX, 10:10:10:2, 5:6:5, 5:5:5:1,
    4:4:4:4, R8G8, R8/L8, A8, R16, R16G16, R32F). Sets format/size/mips, then creates + uploads. Formats
    with no direct DXGI equivalent (e.g. 24-bit RGB) fail gracefully — the texture is skipped and logged. */
XRESULT D3D12Texture::InitFromDDS( const uint8_t* bytes, size_t size, const std::string& /*name*/ ) {
    if ( !bytes || size < 128 ) {
        return XR_FAILED;
    }
    auto rd = [&]( size_t off ) -> uint32_t { uint32_t v; memcpy( &v, bytes + off, 4 ); return v; };

    if ( rd( 0 ) != DDS::Magic ) {
        return XR_FAILED; // 'DDS '
    }

    const uint32_t height = rd( 12 );
    const uint32_t width  = rd( 16 );
    uint32_t mips = rd( 28 );
    if ( mips == 0 ) mips = 1;

    const uint32_t pfFlags = rd( 80 ); // DDS_PIXELFORMAT.dwFlags       (file offset 4 + 72 + 4)
    const uint32_t fourCC  = rd( 84 ); // DDS_PIXELFORMAT.dwFourCC      (file offset 4 + 72 + 8)

    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    size_t dataOffset = 128;

    if ( pfFlags & DDS::FlagFourCC ) {
        if ( fourCC == DDS::Dx10 ) {
            if ( size < 148 ) return XR_FAILED;
            fmt = static_cast<DXGI_FORMAT>( rd( 128 ) );   // DDS_HEADER_DXT10.dxgiFormat
            dataOffset = 148;
        } else {
            fmt = DDS::FromFourCC( fourCC );               // BC1..BC5 + legacy float/wide D3DFMT codes
        }
    } else {
        // Uncompressed: resolve the DXGI format from the pixel-format flags + channel masks.
        fmt = DDS::FromPixelFormat( pfFlags, rd( 88 ), rd( 92 ), rd( 96 ), rd( 100 ), rd( 104 ) );
    }

    // Reject anything the size math can't describe (neither a known BC format nor a known bpp).
    if ( DDS::BCBlockBytes( fmt ) == 0 && DDS::BitsPerPixel( fmt ) == 0 ) {
        Logging::Wrn("D3D12Texture: unsupported DDS format (fourCC={} flags={} bpp={} -> DXGI {}) — texture skipped.",
            fourCC, pfFlags, rd( 88 ), static_cast<int>( fmt ));
        return XR_FAILED;
    }

    m_Format = fmt;
    m_Size = INT2( static_cast<int>( width ), static_cast<int>( height ) );
    m_MipMapCount = mips;

    // Clamp mip count to what the payload actually contains (avoid reading past the buffer).
    const size_t avail = size - dataOffset;
    size_t consumed = 0;
    unsigned int fit = 0;
    for ( unsigned int i = 0; i < mips; ++i ) {
        const size_t mipSize = GetSizeInBytes( static_cast<int>( i ) );
        if ( consumed + mipSize > avail ) break;
        consumed += mipSize;
        ++fit;
    }
    if ( fit == 0 ) {
        return XR_FAILED;
    }
    m_MipMapCount = fit;

    if ( dataOffset > size ) {
        return XR_FAILED;
    }
    return CreateAndUpload( const_cast<uint8_t*>( bytes + dataOffset ) ) ? XR_SUCCESS : XR_FAILED;
}

bool D3D12Texture::CreateResource() {
    D3D12GraphicsEngine* engine = Engine12();
    Rhi::Device* device = engine ? engine->GetRhi() : nullptr;
    if ( !device || m_Size.x <= 0 || m_Size.y <= 0 || m_Format == DXGI_FORMAT_UNKNOWN ) {
        return false;
    }

    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = static_cast<UINT64>( m_Size.x );
    td.Height = static_cast<UINT>( m_Size.y );
    td.DepthOrArraySize = 1;
    td.MipLevels = static_cast<UINT16>( m_MipMapCount );
    td.Format = m_Format;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_NONE;

    // Recreating (animated textures): the old resource, and with it its memory, outlives in-flight frames.
    if ( m_Texture ) {
        engine->QueueResourceForRelease( std::move( m_Texture ) );
    }
    
    D3D12MA::ALLOCATION_DESC allocDesc = {};
    allocDesc.HeapType = D3D12_HEAP_TYPE_DEFAULT;

    const D3D12_RESOURCE_STATES initState = D3D12_RESOURCE_STATE_COMMON;
    
    if ( FAILED( device->CreateResource( allocDesc.HeapType, &td, initState, nullptr, m_Texture.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn("D3D12Texture: D3D12MA::CreateResource failed (format {}, {}x{}, mips {}).", magic_enum::enum_name(m_Format)
                  , m_Size.x, m_Size.y, m_MipMapCount);
        return false;
    }

    {
        const std::string debugName = "Tex:" + ( m_DebugName.empty() ? std::string( "unnamed" ) : m_DebugName );
        m_Texture->SetNameA( debugName.c_str(), static_cast<UINT>( debugName.size() ) );
    }

    return true;
}

bool D3D12Texture::CreateAndUpload( const void* data ) {
    if ( !CreateResource() ) return false;
    if ( !data ) {
        CreateSRV();
        return true;
    }
    D3D12GraphicsEngine* engine = Engine12();

    std::vector<D3D12_SUBRESOURCE_DATA> subs( m_MipMapCount );
    const uint8_t* src = reinterpret_cast<const uint8_t*>( data );
    size_t offset = 0;
    for ( unsigned int i = 0; i < m_MipMapCount; ++i ) {
        subs[i].pData = src + offset;
        subs[i].RowPitch = GetRowPitchBytes( static_cast<int>( i ) );
        subs[i].SlicePitch = GetSizeInBytes( static_cast<int>( i ) );
        offset += GetSizeInBytes( static_cast<int>( i ) );
    }

    // Fully async upload submission
    if ( !engine->UploadTextureSubresources( m_Texture.Get(), subs.data(), m_MipMapCount ) )
        return false;

    // Immediately create SRV; GPU sync is queued on the direct command queue asynchronously
    CreateSRV();
    return true;
}

/** (Re)creates the shader-visible SRV for the current resource. The heap slot is allocated once and
    reused across resource recreations (UpdateData), so a texture's GPU descriptor handle is stable. */
void D3D12Texture::CreateSRV() {
    D3D12GraphicsEngine* engine = Engine12();
    Rhi::Device* device = engine ? engine->GetRhi() : nullptr;
    if ( !device || !m_Texture ) return;

    if ( m_SrvSlot == 0xFFFFFFFFu ) {
        m_SrvSlot = engine->AllocateSrvSlot();
        if ( m_SrvSlot == 0xFFFFFFFFu ) return; // heap exhausted — stays unbindable (white fallback used)
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = m_Format;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = m_MipMapCount;
    srvd.Texture2D.ResourceMinLODClamp = static_cast<float>( m_MinLod );
    device->CreateShaderResourceView( m_Texture.Get(), &srvd, engine->GetSrvCpuHandle( m_SrvSlot ) );
    engine->SetTextureSize( m_SrvSlot, static_cast<uint32_t>( m_Size.x ), static_cast<uint32_t>( m_Size.y ) );
    m_SrvGpu = engine->GetSrvGpuHandle( m_SrvSlot );
    m_HasSrv = true;
}

XRESULT D3D12Texture::UpdateData( void* data, int mip ) {
    if ( m_MipMapCount == 1 ) {
        // Single-mip surfaces (fonts / dynamic UI): recreate immutable + upload (mirrors D3D11).
        return CreateAndUpload( data ) ? XR_SUCCESS : XR_FAILED;
    }

    // Multi-mip: accumulate the concatenated chain in the per-thread scratch, build the texture once
    // the last mip arrives.
    MipScratch& scratch = t_MipScratch;

    if ( mip == 0 ) {
        size_t total = 0;
        for ( unsigned int i = 0; i < m_MipMapCount; ++i ) total += GetSizeInBytes( static_cast<int>( i ) );
        scratch.Data.resize( total );   // reuses the existing capacity; only grows for a bigger texture
        scratch.Owner = this;
    } else if ( scratch.Owner != this ) {
        // The chain was interrupted by another texture on this thread (see the invariant above). The
        // earlier mips are gone and the buffer is sized for the other texture, so continuing would
        // both corrupt this texture and risk writing past the end — drop it instead.
        Logging::Wrn( "D3D12Texture: interleaved mip upload for '{}' (mip {}) — texture skipped.",
                  ( m_DebugName.empty() ? std::string( "unnamed" ) : m_DebugName ), mip );
        return XR_FAILED;
    }

    size_t off = 0;
    for ( int i = 0; i < mip; ++i ) off += GetSizeInBytes( i );
    memcpy( scratch.Data.data() + off, data, GetSizeInBytes( mip ) );

    if ( mip + 1 == static_cast<int>( m_MipMapCount ) ) {
        const bool ok = CreateAndUpload( scratch.Data.data() );
        scratch.Owner = nullptr;

        // UploadTextureSubresources has already memcpy'd the chain into the upload heap, so nothing
        // reads the scratch again. Keep the allocation for the next texture on this thread, but hand
        // the outliers back: an 8k/16k chain is 90-350 MB, and parking that on a loader thread for the
        // rest of the process is exactly the kind of reservation the 32-bit address space can't afford.
        if ( scratch.Data.capacity() > kMipScratchRetainBytes ) {
            std::vector<uint8_t>().swap( scratch.Data );
        }
        return ok ? XR_SUCCESS : XR_FAILED;
    }
    return XR_SUCCESS;
}

XRESULT D3D12Texture::UpdateDataDeferred( void* data, int mip ) {
    // Synchronous for now (safe with the default single-threaded resource manager). A true async
    // copy-queue path lands with the D3D12 upload-ring / copy-queue work.
    return UpdateData( data, mip );
}

unsigned int D3D12Texture::GetRowPitchBytes( int mip ) {
    return DDS::RowPitch( m_Format, static_cast<uint32_t>( std::max( 1, m_Size.x >> mip ) ) );
}

unsigned int D3D12Texture::GetSizeInBytes( int mip ) {
    return DDS::SurfaceBytes( m_Format,
        static_cast<uint32_t>( std::max( 1, m_Size.x >> mip ) ),
        static_cast<uint32_t>( std::max( 1, m_Size.y >> mip ) ) );
}

bool D3D12Texture::Is16BitTexture() {
    return Is16Bit( m_Format );
}


// ---- Tiled textures ------------------------------------------------------------------------------------------------

/** Which tiles back a reserved texture. Mips MappedTop..StandardMips-1 have their own tiles; the packed tail (the
    small mips that share tiles) is mapped at creation and stays. Outlives the texture by a frame (destructor), so
    tiles still sampled by frames in flight go back to the pool only after those. */
struct D3D12Texture::TiledState {
    std::shared_ptr<D3D12TilePool> Pool;
    UINT StandardMips = 0;
    std::vector<D3D12_SUBRESOURCE_TILING> Tilings;            // per standard mip
    std::vector<std::vector<D3D12TilePool::Tile>> MipTiles;   // per standard mip; empty = unmapped
    std::vector<D3D12TilePool::Tile> PackedTiles;
    std::atomic<unsigned int> MappedTop{ 0 };   // first mip with data (StandardMips until the first upload)
    std::atomic<unsigned int> WantMip{ 0 };     // last SetResidentMip: a stale deferred SRV rewrite skips itself
    std::atomic<uint64_t> TileCount{ 0 };

    ~TiledState() {
        for ( const auto& t : MipTiles ) Pool->Free( t );
        Pool->Free( PackedTiles );
    }
};

namespace {
    /** UpdateTileMappings calls (one per heap) mapping `tiles` onto the tiles of subresource `sub`, linear order. */
    void QueueMapping( D3D12GraphicsEngine* engine, D3D12TilePool& pool, Rhi::Resource* resource, UINT sub, UINT widthInTiles,
        UINT heightInTiles, const std::vector<D3D12TilePool::Tile>& tiles ) {
        std::vector<D3D12TileMapping> perHeap;
        auto groupOf = [&]( uint32_t heap ) -> D3D12TileMapping& {
            for ( D3D12TileMapping& m : perHeap ) if ( m.Heap == pool.GetHeap( heap ) ) return m;
            D3D12TileMapping& m = perHeap.emplace_back();
            m.Resource = resource;
            m.Heap = pool.GetHeap( heap );
            return m;
        };
        const UINT w = std::max<UINT>( 1, widthInTiles ), h = std::max<UINT>( 1, heightInTiles );
        for ( size_t i = 0; i < tiles.size(); ++i ) {
            D3D12TileMapping& m = groupOf( tiles[i].Heap );
            // Consecutive coordinates onto consecutive heap tiles extend the last run.
            const bool extends = i > 0 && tiles[i - 1].Heap == tiles[i].Heap && tiles[i - 1].Index + 1 == tiles[i].Index
                && !m.Counts.empty() && m.Offsets.back() + m.Counts.back() == tiles[i].Index;
            if ( extends ) {
                ++m.Sizes.back().NumTiles;
                ++m.Counts.back();
                continue;
            }
            D3D12_TILED_RESOURCE_COORDINATE c = {};
            c.X = static_cast<UINT>( i % w );
            c.Y = static_cast<UINT>( ( i / w ) % h );
            c.Z = static_cast<UINT>( i / ( size_t( w ) * h ) );
            c.Subresource = sub;
            D3D12_TILE_REGION_SIZE s = {};
            s.NumTiles = 1;
            s.UseBox = FALSE;
            m.Coords.push_back( c );
            m.Sizes.push_back( s );
            m.Flags.push_back( D3D12_TILE_RANGE_FLAG_NONE );
            m.Offsets.push_back( tiles[i].Index );
            m.Counts.push_back( 1 );
        }
        for ( D3D12TileMapping& m : perHeap ) engine->QueueTileMapping( std::move( m ) );
    }

    void WriteSrv( D3D12GraphicsEngine* engine, Rhi::Resource* resource, DXGI_FORMAT format, unsigned int mips, unsigned int slot,
        unsigned int minLod ) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
        srvd.Format = format;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = mips;
        srvd.Texture2D.ResourceMinLODClamp = static_cast<float>( minLod );
        engine->GetRhi()->CreateShaderResourceView( resource, &srvd, engine->GetSrvCpuHandle( slot ) );
    }
}

int D3D12Texture::CreateTiled( INT2 size, ETextureFormat format, unsigned int mipCount, const std::string& name ) {
    D3D12GraphicsEngine* engine = Engine12();
    Rhi::Device* device = engine ? engine->GetRhi() : nullptr;
    if ( !device || !engine->GetTilePool() || m_Texture || size.x <= 0 || size.y <= 0 ) return -1;

    m_Format = static_cast<DXGI_FORMAT>( format );
    m_Size = size;
    m_MipMapCount = std::max( 1u, mipCount );
    if ( !name.empty() ) m_DebugName = name;

    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = static_cast<UINT64>( m_Size.x );
    td.Height = static_cast<UINT>( m_Size.y );
    td.DepthOrArraySize = 1;
    td.MipLevels = static_cast<UINT16>( m_MipMapCount );
    td.Format = m_Format;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    ComPtr<Rhi::Resource> resource;
    if ( FAILED( device->CreateReservedResource( &td, D3D12_RESOURCE_STATE_COMMON, resource.GetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12Texture: reserved texture failed ({}x{}, {} mips, format {})", m_Size.x, m_Size.y, m_MipMapCount,
            static_cast<int>( m_Format ) );
        return -1;
    }

    auto st = std::make_shared<TiledState>();
    st->Pool = engine->GetTilePool();
    UINT numTiles = 0, numTilings = m_MipMapCount;
    D3D12_PACKED_MIP_INFO packed = {};
    D3D12_TILE_SHAPE shape = {};
    std::vector<D3D12_SUBRESOURCE_TILING> tilings( m_MipMapCount );
    device->GetResourceTiling( resource.Get(), &numTiles, &packed, &shape, &numTilings, tilings.data() );
    st->StandardMips = std::min<UINT>( packed.NumStandardMips, m_MipMapCount );
    st->Tilings.assign( tilings.begin(), tilings.begin() + st->StandardMips );
    st->MipTiles.resize( st->StandardMips );
    st->MappedTop = st->StandardMips;
    st->WantMip = st->StandardMips;

    if ( packed.NumPackedMips && packed.NumTilesForPackedMips ) {
        if ( !st->Pool->Allocate( packed.NumTilesForPackedMips, st->PackedTiles ) ) return -1;
        st->TileCount = packed.NumTilesForPackedMips;
        // The packed tail is addressed as subresource NumStandardMips, tiles in a row.
        QueueMapping( engine, *st->Pool, resource.Get(), packed.NumStandardMips, packed.NumTilesForPackedMips, 1, st->PackedTiles );
    }

    m_Texture = std::move( resource );
    m_Tiled = std::move( st );
    const std::string debugName = "TexTiled:" + ( m_DebugName.empty() ? std::string( "unnamed" ) : m_DebugName );
    m_Texture->SetNameA( debugName.c_str(), static_cast<UINT>( debugName.size() ) );
    return static_cast<int>( m_Tiled->StandardMips );
}

bool D3D12Texture::StreamInMips( unsigned int first, const TextureRowSource& rows ) {
    TiledState* st = m_Tiled.get();
    D3D12GraphicsEngine* engine = Engine12();
    if ( !st || !engine ) return false;
    const bool initial = !m_HasSrv;
    const unsigned int top = st->MappedTop.load();
    // The first upload brings the packed tail along, so it must reach it.
    if ( initial ? first > st->StandardMips || first >= m_MipMapCount : first >= top ) return false;
    const unsigned int uploadEnd = initial ? m_MipMapCount : top;

    for ( unsigned int m = first; m < std::min( top, st->StandardMips ); ++m ) {
        const D3D12_SUBRESOURCE_TILING& t = st->Tilings[m];
        const uint32_t count = t.WidthInTiles * t.HeightInTiles * std::max<uint32_t>( 1, t.DepthInTiles );
        std::vector<D3D12TilePool::Tile> tiles;
        if ( !st->Pool->Allocate( count, tiles ) ) {
            // Give back what this call took; nothing was queued for the mips that got tiles either way.
            for ( unsigned int k = first; k < m; ++k ) {
                st->Pool->Free( st->MipTiles[k] );
                st->TileCount -= st->MipTiles[k].size();
                st->MipTiles[k].clear();
            }
            return false;
        }
        st->MipTiles[m] = std::move( tiles );
        st->TileCount += count;
    }
    for ( unsigned int m = first; m < std::min( top, st->StandardMips ); ++m ) {
        const D3D12_SUBRESOURCE_TILING& t = st->Tilings[m];
        QueueMapping( engine, *st->Pool, m_Texture.Get(), m, t.WidthInTiles, t.HeightInTiles, st->MipTiles[m] );
    }

    if ( !engine->UploadTextureRows( m_Texture.Get(), first, uploadEnd - first, rows ) ) {
        // Copies into these tiles may be on their way: they go back to the pool once this frame has retired.
        std::vector<D3D12TilePool::Tile> unused;
        for ( unsigned int m = first; m < std::min( top, st->StandardMips ); ++m ) {
            unused.insert( unused.end(), st->MipTiles[m].begin(), st->MipTiles[m].end() );
            st->MipTiles[m].clear();
        }
        st->TileCount -= unused.size();
        if ( !unused.empty() ) engine->QueueAfterFrameRetired( [pool = st->Pool, unused = std::move( unused )]() { pool->Free( unused ); } );
        return false;
    }
    st->MappedTop = first;

    if ( initial ) {   // not published yet: no frame samples it, so the view can say so right away
        m_MinLod = first;
        st->WantMip = first;
        CreateSRV();
    }
    return true;
}

void D3D12Texture::SetResidentMip( unsigned int first ) {
    TiledState* st = m_Tiled.get();
    D3D12GraphicsEngine* engine = Engine12();
    if ( !st || !engine || !m_HasSrv ) return;
    first = std::min( std::max( first, st->MappedTop.load() ), m_MipMapCount - 1 );   // never above the data, never past the last mip
    if ( first == st->WantMip ) return;
    st->WantMip = first;

    if ( first < m_MinLod ) {
        // Larger mips: their copies go out with this frame's upload flush, ahead of this frame on the direct queue,
        // but frames already in flight could read the new view before then. Rewrite it once this frame has retired.
        engine->QueueAfterFrameRetired( [engine, tiles = m_Tiled, resource = m_Texture, format = m_Format, mips = m_MipMapCount,
            slot = m_SrvSlot, first]() {
            if ( tiles->WantMip.load() != first ) return;   // trimmed meanwhile; that view is already written
            WriteSrv( engine, resource.Get(), format, mips, slot, first );
        } );
        m_MinLod = first;
        return;
    }

    // Smaller: frames from now on sample from `first`; the tiles above go back to the pool after the frames in flight.
    m_MinLod = first;
    WriteSrv( engine, m_Texture.Get(), m_Format, m_MipMapCount, m_SrvSlot, first );
    std::vector<D3D12TilePool::Tile> freed;
    for ( unsigned int m = st->MappedTop; m < std::min( first, st->StandardMips ); ++m ) {
        freed.insert( freed.end(), st->MipTiles[m].begin(), st->MipTiles[m].end() );
        st->MipTiles[m].clear();
    }
    st->TileCount -= freed.size();
    st->MappedTop = std::min( first, st->StandardMips );
    // The mips stay mapped onto those tiles until remapped: harmless, the view never reaches them.
    if ( !freed.empty() ) engine->QueueAfterFrameRetired( [pool = st->Pool, freed = std::move( freed )]() { pool->Free( freed ); } );
}

unsigned int D3D12Texture::GetResidentMip() const {
    return m_Tiled ? m_Tiled->MappedTop.load() : 0;
}

uint64_t D3D12Texture::GetResidentBytes() const {
    if ( m_Tiled ) return m_Tiled->TileCount.load() * uint64_t( D3D12TilePool::kTileBytes );
    return 0;
}
