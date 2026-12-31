#pragma once
#include "../RHI/Rhi.h"
#include <wrl/client.h>
#include <d3d12.h>
#include <D3D12MemAlloc.h>
#include <vector>
#include "../GfxTexture.h"

/** D3D12 2D texture (Phase 1).

    Creates a real committed DEFAULT-heap texture and uploads pixel data synchronously through the
    engine's uploader. The CPU-side size math (GetRowPitchBytes/GetSizeInBytes/Is16BitTexture)
    mirrors D3D11Texture exactly — Gothic's DDraw surface wrapper relies on it to size the staging
    buffer it locks and writes into (a wrong/zero size there overflows before the first frame).

    Binding is still a no-op (no descriptor tables / draw path yet) — that lands with the D3D12
    descriptor + PSO work. 16-bit formats are created natively; if the GPU rejects one, creation
    fails gracefully (texture skipped, logged) rather than crashing. */
class D3D12Texture : public GfxTexture {
public:
    D3D12Texture() = default;
    ~D3D12Texture() override;

    XRESULT Init( INT2 size, ETextureFormat format, unsigned int mipMapCount = 1, const void* data = nullptr, const std::string& fileName = "" ) override;
    XRESULT InitFromRows( INT2 size, ETextureFormat format, unsigned int mipMapCount, const TextureRowSource& rows, const std::string& fileName ) override;
    bool StreamsRows() const override { return true; }
    XRESULT Init( const std::string& file ) override;
    XRESULT Init( const uint8_t* data, size_t size, const std::string& debugFileName ) override;

    XRESULT UpdateData( void* data, int mip = 0 ) override;
    XRESULT UpdateDataDeferred( void* data, int mip ) override;

    unsigned int GetRowPitchBytes( int mip ) override;
    unsigned int GetSizeInBytes( int mip ) override;
    bool Is16BitTexture() override;

    /** Only meaningful for zBinkPlayer's PS_Video draw (slots 0/1/2 = Y/U/V plane); D3D12 has no generic
        per-shader texture-slot binding like D3D11 (see D3D12GraphicsEngine::SetVideoTextureSlot). Slots
        outside that range are silently ignored — nothing else in the D3D12 backend consumes this path. */
    XRESULT BindToPixelShader( int slot ) override;
    XRESULT BindToVertexShader( int /*slot*/ ) override { return XR_SUCCESS; }
    XRESULT BindToDomainShader( int /*slot*/ ) override { return XR_SUCCESS; }

    XRESULT CreateThumbnail() override { return XR_SUCCESS; }
    XRESULT GenerateMipMaps() override { return XR_SUCCESS; }
    XRESULT GenerateMipMapsDeferred() override { return XR_SUCCESS; }

    uint16_t GetID() override { return m_ID; }

    Rhi::Resource* GetResource() const { return m_Texture.Get(); }
    DXGI_FORMAT GetFormat() const { return m_Format; }
    INT2 GetSize() const { return m_Size; }
    unsigned int GetMipMapCount() const { return m_MipMapCount; }

    /** True once a shader-visible SRV has been created for the current resource (bindable in a draw). */
    bool HasSRV() const { return m_HasSrv; }
    D3D12_GPU_DESCRIPTOR_HANDLE GetSrvGpuHandle() const { return m_SrvGpu; }
    /** Index of this texture's SRV in the engine's shader-visible heap — the value SM6.6 shaders pass to
        ResourceDescriptorHeap[...] for bindless sampling (UINT_MAX when unbindable). */
    unsigned int GetSrvSlot() const { return m_SrvSlot; }

    /** Backend downcast from the neutral base. Safe by construction while the D3D12 backend is active. */
    static D3D12Texture* From( GfxTexture* texture ) { return static_cast<D3D12Texture*>( texture ); }

    void SetDebugName( const char* debugName ) override;

    int CreateTiled( INT2 size, ETextureFormat format, unsigned int mipCount, const std::string& name ) override;
    bool StreamInMips( unsigned int first, const TextureRowSource& rows ) override;
    void SetResidentMip( unsigned int first ) override;
    unsigned int GetResidentMip() const override;
    bool IsTiled() const override { return m_Tiled != nullptr; }
    uint64_t GetResidentBytes() const override;

private:
    struct TiledState;   // shared with deferred jobs, so it can outlive the texture by a frame
    XRESULT InitFromDDS( const uint8_t* bytes, size_t size, const std::string& name );
    bool CreateResource();                // committed resource only, no pixels, no SRV
    bool CreateAndUpload( const void* data );   // committed resource (+ synchronous upload when data != null)
    void CreateSRV();                     // (re)creates the shader-visible SRV for the current resource

    Microsoft::WRL::ComPtr<Rhi::Resource> m_Texture;
    DXGI_FORMAT  m_Format = DXGI_FORMAT_UNKNOWN;
    INT2         m_Size = {};
    unsigned int m_MipMapCount = 1;
    uint16_t     m_ID = 0;
    std::string  m_DebugName;             // source file / debug label; applied to every (re)created resource
    // (multi-mip UpdateData accumulates into a pooled per-thread scratch, not a member — see D3D12Texture.cpp)

    unsigned int m_SrvSlot = 0xFFFFFFFFu;                 // persistent slot in the engine's SRV heap (UINT_MAX = none)
    D3D12_GPU_DESCRIPTOR_HANDLE m_SrvGpu = {};            // cached GPU handle for that slot
    bool m_HasSrv = false;

    std::shared_ptr<TiledState> m_Tiled;   // reserved resource: which mips have tiles
    unsigned int m_MinLod = 0;             // SRV ResourceMinLODClamp (main thread once sampleable)
};
