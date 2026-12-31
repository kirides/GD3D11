#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <dxgiformat.h>

#include "Types.h"

enum XRESULT : int;

/** Pixels of a mip chain that is never whole in memory. Read fills `dst` with rows [firstRow, firstRow + rowCount) of
    `mip` (rows of blocks for BC formats), packed at DDS::RowPitch; false aborts the upload. */
struct TextureRowSource {
    std::function<bool( uint32_t mip, uint32_t firstRow, uint32_t rowCount, uint8_t* dst )> Read;
    bool SmallestFirst = false;   // mip order that reads the file front to back
};

/** Backend-neutral 2D texture.
    Both D3D11Texture and the future D3D12Texture derive from this. Scene code holds GfxTexture
    pointers and only touches this neutral API; the native texture / view objects stay on the
    concrete backend classes.

    ETextureFormat intentionally uses DXGI_FORMAT values: DXGI is the shared format currency for
    both the D3D11 and D3D12 backends (see the shared DXGIHelper in the plan), so no translation
    is needed and existing DXGI round-trips keep working. */
class GfxTexture {
public:
    virtual ~GfxTexture() = default;

    enum ETextureFormat {
        TF_R8       = DXGI_FORMAT_R8_UNORM,
        TF_B8G8R8A8 = DXGI_FORMAT_B8G8R8A8_UNORM,
        TF_R8G8B8A8 = DXGI_FORMAT_R8G8B8A8_UNORM,
        TF_B5G6R5   = DXGI_FORMAT_B5G6R5_UNORM,
        TF_B5G5R5A1 = DXGI_FORMAT_B5G5R5A1_UNORM,
        TF_B4G4R4A4 = DXGI_FORMAT_B4G4R4A4_UNORM,
        TF_DXT1     = DXGI_FORMAT_BC1_UNORM,
        TF_DXT3     = DXGI_FORMAT_BC2_UNORM,
        TF_DXT5     = DXGI_FORMAT_BC3_UNORM,
        TF_R16G16B16A16_FLOAT = DXGI_FORMAT_R16G16B16A16_FLOAT,
    };

    /** Initializes the texture object */
    virtual XRESULT Init( INT2 size, ETextureFormat format, unsigned int mipMapCount = 1, const void* data = nullptr, const std::string& fileName = "" ) = 0;

    /** Loader thread: as Init with data, the pixels read from `rows`. This default collects the whole chain first;
        backends that upload strip by strip override it and StreamsRows. */
    virtual XRESULT InitFromRows( INT2 size, ETextureFormat format, unsigned int mipMapCount, const TextureRowSource& rows, const std::string& fileName );
    virtual bool StreamsRows() const { return false; }

    /** Initializes the texture from a file / from an in-memory encoded image */
    virtual XRESULT Init( const std::string& file ) = 0;
    virtual XRESULT Init( const uint8_t* data, size_t size, const std::string& debugFileName ) = 0;

    /** Updates the texture (immediate / deferred context) */
    virtual XRESULT UpdateData( void* data, int mip = 0 ) = 0;
    virtual XRESULT UpdateDataDeferred( void* data, int mip ) = 0;

    /** Returns the row-pitch / total size in bytes for a mip level */
    virtual unsigned int GetRowPitchBytes( int mip ) = 0;
    virtual unsigned int GetSizeInBytes( int mip ) = 0;

    /** Returns if texture is a 16bit type */
    virtual bool Is16BitTexture() = 0;

    /** Binds this texture to the given shader stage slot */
    virtual XRESULT BindToPixelShader( int slot ) = 0;
    virtual XRESULT BindToVertexShader( int slot ) = 0;
    virtual XRESULT BindToDomainShader( int slot ) = 0;

    /** Creates a thumbnail for this texture */
    virtual XRESULT CreateThumbnail() = 0;

    /** Generates mipmaps for this texture (may be slow!) */
    virtual XRESULT GenerateMipMaps() = 0;
    virtual XRESULT GenerateMipMapsDeferred() = 0;

    /** Returns this texture's ID */
    virtual uint16_t GetID() = 0;

    virtual void SetDebugName( const char* name ) {}

    // --- Tiled textures: every mip addressable, only some backed by memory. Backends without tiles return false. ---

    /** Loader thread: creates a texture with `mipCount` mips of `size` and no pixels yet. Returns the first mip of the
        packed tail (the mips that are always resident), or -1 if the backend can't tile. The first StreamInMips must
        start at or before that mip. */
    virtual int CreateTiled( INT2 /*size*/, ETextureFormat /*format*/, unsigned int /*mipCount*/, const std::string& /*name*/ ) { return -1; }
    /** Loader thread: backs mips first..GetResidentMip()-1 with memory and uploads them from `rows` (mip 0 is the
        texture's; only those mips are read). The first call uploads the packed tail too and makes the texture sampleable from
        `first`; after that shaders see new mips only after SetResidentMip(first). */
    virtual bool StreamInMips( unsigned int /*first*/, const TextureRowSource& /*rows*/ ) { return false; }
    /** Main thread: shaders sample from mip `first` down. Raising it releases the mips above once frames in flight
        are done with them; lowering it takes effect once the mips' uploads have reached the GPU. */
    virtual void SetResidentMip( unsigned int /*first*/ ) {}
    virtual unsigned int GetResidentMip() const { return 0; }
    virtual bool IsTiled() const { return false; }
    /** Memory backing the texture now (tiles for a tiled texture). */
    virtual uint64_t GetResidentBytes() const { return 0; }

    /** Content written asynchronously (DirectStorage): 1 until the writes finish, 0 then, 2 if they failed.
        Set before the texture is published, never replaced. Readers bind it only once ContentReady. */
    std::shared_ptr<std::atomic<uint8_t>> AsyncState;
    bool ContentReady() const { return !AsyncState || AsyncState->load( std::memory_order_acquire ) == 0; }
};

/** `t` if its content is there to be sampled, else null (see GfxTexture::AsyncState). */
inline GfxTexture* IfContentReady( GfxTexture* t ) { return t && t->ContentReady() ? t : nullptr; }
