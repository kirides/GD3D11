#pragma once
#include "pch.h"
#include "ShaderIDs.h"
#include "TexturePool.h"

class D3D11PFX_FSR3;
class D3D11PFX_FSR2;
class D3D11PFX_FSR1;
class D3D11PFX_CAS;
class D3D11PFX_TAA;
struct RenderToTextureBuffer;
class D3D11PFX_Blur;
class D3D11PFX_HeightFog;
class D3D11PFX_DistanceBlur;
class D3D11PFX_HDR;
class D3D11PFX_SMAA;
class D3D11PFX_GodRays;
class D3D11PFX_DepthOfField;
class D3D11PFX_Bloom;
class D3D11NVHBAO;
class D3D11PFX_SAO;
class D3D11PFX_SimpleSharpen;
class D3D11PFX_ASSAO;

struct HeightfogConstantBuffer;
struct FogZoneConstantBuffer;

// Downsampled/blur intermediates stay FP16 even when CompressBackBuffer makes the scene R11G11B10.
constexpr DXGI_FORMAT DXGI_FORMAT_PFX_DOWNSAMPLED = DXGI_FORMAT_R16G16B16A16_FLOAT;

class D3D11PfxRenderer {
public:
    D3D11PfxRenderer();
    ~D3D11PfxRenderer();

    /** Called on resize */
    XRESULT OnResize( const INT2& newResolution );

    /** Blurs the given texture */
    XRESULT BlurTexture( RenderToTextureBuffer* texture, bool leaveResultInD4_2 = false, float scale = 1.0f, const XMFLOAT4& colorMod = XMFLOAT4( 1, 1, 1, 1 ), PShaderID finalCopyShader = PShaderID::PS_PFX_Simple );

    /** Renders the heightfog */
    XRESULT RenderHeightfog();

    /** Fills the heightfog constants for the current frame. Also used by transparent passes that
        have to fog themselves instead of relying on the fullscreen pass. */
    static void BuildHeightfogCB( HeightfogConstantBuffer& cb );

    /** Renders the distance blur effect */
    XRESULT RenderDistanceBlur(ID3D11ShaderResourceView* diffuse );

    /** Renders the HDR-Effect (tonemaps the HDR scene SRV into the LDR output RTV) */
    XRESULT RenderHDR(ID3D11RenderTargetView* output, ID3D11ShaderResourceView* backbuffer, INT2 resolution, bool adaptLuminance = true);

    /** Renders the SMAA-Effect */
    XRESULT RenderSMAA(ID3D11ShaderResourceView* backbuffer, ID3D11RenderTargetView* output = nullptr);

    XRESULT RenderTAA(const ComPtr<ID3D11ShaderResourceView>& velocityBuffer,
                      ID3D11UnorderedAccessView* sceneOutUAV = nullptr);
    // input and output must be different resources; CAS renders straight into output.
    XRESULT RenderCAS( const Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& input, INT2 inputSize, const Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& output, INT2 outputSize );
    XRESULT RenderSimpleSharpen( const Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& source, INT2 sourceSize, RenderToTextureBuffer* dest, INT2 destSize );

    /** Renders the godrays-Effect */
    XRESULT RenderGodRays(ID3D11ShaderResourceView* backbuffer, ID3D11ShaderResourceView* depth);

    /** Ray-marches the half-resolution low cloud layer (clouds, footprint depth, clouds against the sky). */
    XRESULT RenderLowCloudLayer( ID3D11RenderTargetView* cloudRTV, ID3D11RenderTargetView* depthRTV,
        ID3D11RenderTargetView* skyRTV, INT2 layerSize, ID3D11ShaderResourceView* sceneDepth );

    /** Blends the low cloud layer onto outputRTV (premultiplied, no scene copy). */
    XRESULT CompositeLowClouds( ID3D11RenderTargetView* outputRTV, ID3D11ShaderResourceView* cloudSRV,
        ID3D11ShaderResourceView* cloudDepthSRV, ID3D11ShaderResourceView* skySRV, ID3D11ShaderResourceView* sceneDepth );

    /** Fills this frame's fog zone constants (FogZones::FillConstants); returns the mist zone count. */
    uint32_t PrepareFogZones();
    /** The camera is inside a _SUB zone this frame: the composite runs even without mist. */
    bool FogZoneSubView() const;

    /** Marches the half-resolution fog zone layer (premultiplied mist, footprint depth). */
    XRESULT RenderFogZoneLayer( ID3D11RenderTargetView* layerRTV, ID3D11RenderTargetView* depthRTV, INT2 layerSize,
        ID3D11ShaderResourceView* sceneDepth );

    /** Blends the fog zone layer onto outputRTV (premultiplied, no scene copy) and dims the view in _SUB zones.
        layerSRV/layerDepthSRV may be null when no mist was marched. */
    XRESULT CompositeFogZones( ID3D11RenderTargetView* outputRTV, ID3D11ShaderResourceView* layerSRV,
        ID3D11ShaderResourceView* layerDepthSRV, ID3D11ShaderResourceView* sceneDepth );

    /** Renders the depth-of-field effect. backbuffer = scene SRV, depthSrv sampled with normalized
        UVs, output = result RTV, resolution = working (output) resolution. */
    XRESULT RenderDepthOfField(ID3D11RenderTargetView* output, ID3D11ShaderResourceView* backbuffer, ID3D11ShaderResourceView* depthSrv, INT2 resolution);

    /** Renders the standalone bloom effect (compute, FL11+) */
    XRESULT RenderBloom(ID3D11RenderTargetView* output, ID3D11ShaderResourceView* sceneSrv, INT2 resolution);

    /** Copies the given texture to the given RTV */
    XRESULT CopyTextureToRTV( const Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& texture, const Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& rtv, INT2 targetResolution = INT2( 0, 0 ), bool useCustomPS = false, INT2 offset = INT2( 0, 0 ) );

    /** Unbinds texturesamplers from the pixel-shader */
    XRESULT UnbindPSResources( int num );

    /** Draws a fullscreenquad */
    XRESULT DrawFullScreenQuad();

    /** Draws the HBAO-Effect to the given buffer */
    XRESULT DrawHBAO(const ComPtr<ID3D11RenderTargetView>& rtv, ID3D11ShaderResourceView* pFullResDepthTexSRV,
                     const ComPtr<ID3D11ShaderResourceView>& pFullResNormalTexSRV);

    /** Renders the SAO effect */
    XRESULT RenderSAO( ID3D11ShaderResourceView* depthSRV,
                       ID3D11ShaderResourceView* normalsSRV,
                       ID3D11RenderTargetView* outputRTV );

    /** Computes SAO and writes the final R8_UNORM AO mask into outputUAV, skipping the
        modulate blit. reconstructNormals derives view normals from depth (Forward+). */
    XRESULT RenderSAOCompute( ID3D11ShaderResourceView* depthSRV,
                              ID3D11ShaderResourceView* normalsSRV,
                              ID3D11UnorderedAccessView* outputUAV,
                              bool reconstructNormals = false );

    /** Returns the SRV of the last computed SAO result (R8_UNORM) */
    ID3D11ShaderResourceView* GetSAOResultSRV() const;

    /** Renders godrays mask+zoom to a pool texture, skipping the final additive blit */
    XRESULT RenderGodRaysToTexture( ID3D11ShaderResourceView* backbuffer,
                                    ID3D11ShaderResourceView* normals,
                                    ID3D11ShaderResourceView** outGodRaysSRV );

    /** Renders the PostFX composition uber pass (SAO + HeightFog + GodRays) */
    XRESULT RenderPostFXComposition( ID3D11RenderTargetView* outputRTV,
                                     ID3D11ShaderResourceView* saoSRV,
                                     ID3D11ShaderResourceView* godraysSRV,
                                     ID3D11ShaderResourceView* depthSRV );

    XRESULT RenderASSAO( ID3D11RenderTargetView* outputRTV,
                            ID3D11ShaderResourceView* depthCopy,
                            ID3D11ShaderResourceView* normals );

    /** Accessors */
    TextureHandle GetTempBuffer();
    TextureHandle GetBackbufferTempBuffer();
    TextureHandle GetTempBufferDS4();
    Microsoft::WRL::ComPtr<ID3D11SamplerState>& GetSampler(const D3D11_SAMPLER_DESC& desc);

    D3D11PFX_TAA* GetTAAEffect() { return FX_TAA.get(); }
    D3D11PFX_CAS* GetCAS() { return PFX_CAS.get(); }
    D3D11PFX_FSR1* GetFSR1() { return PFX_FSR1.get(); }
    D3D11PFX_FSR3* GetFSR3() { return PFX_FSR3.get(); }

    void OnEndFrame() {
        m_texturePool->GiveTick();
        m_depthStencilPool->GiveTick();
        FreeResources();
    }

    // Free any unused resources, like SMAA buffers if the player doesnt use it.
    void FreeResources();

    TexturePool* GetTexturePool() { return m_texturePool.get(); }
    DepthStencilPool* GetDepthStencilPool() { return m_depthStencilPool.get(); }
private:
    /** Blur effect referenced here because it's often needed by PFX */
    std::unique_ptr<D3D11PFX_Blur> FX_Blur;
    std::unique_ptr<D3D11PFX_HeightFog> FX_HeightFog;
    std::unique_ptr<D3D11PFX_DistanceBlur> FX_DistanceBlur;
    std::unique_ptr<D3D11PFX_HDR> FX_HDR;
    std::unique_ptr<D3D11PFX_SMAA> FX_SMAA;
    std::unique_ptr<D3D11PFX_GodRays> FX_GodRays;
    std::unique_ptr<D3D11PFX_DepthOfField> FX_DepthOfField;

    /** Standalone bloom effect (FL11+ only) */
    std::unique_ptr<D3D11PFX_Bloom> FX_Bloom;

    /** SAO effect (FL11+ only) */
    std::unique_ptr<D3D11PFX_SAO> FX_SAO;

    /** Nivida HBAO+ */
    std::unique_ptr<D3D11NVHBAO> NvHBAO;

    std::unique_ptr<D3D11PFX_TAA> FX_TAA;

    std::unique_ptr<D3D11PFX_CAS> PFX_CAS;
    std::unique_ptr<D3D11PFX_SimpleSharpen> PFX_SimpleSharpen;
    std::unique_ptr<D3D11PFX_FSR1> PFX_FSR1;
    std::unique_ptr<D3D11PFX_FSR3> PFX_FSR3;
    std::unique_ptr<D3D11PFX_ASSAO> PFX_ASSAO;
    std::unique_ptr<TexturePool> m_texturePool;
    std::unique_ptr<DepthStencilPool> m_depthStencilPool;

    /** Binds the low cloud noise (t4) and its wrap sampler (s3), generating the noise on first use */
    bool BindLowCloudNoise();
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> LowCloudNoiseSRV;   // 64^3 RGBA8, filled once
    bool LowCloudNoiseFailed = false;
    std::unique_ptr<FogZoneConstantBuffer> FogZoneCB;   // this frame's, from PrepareFogZones

    std::unordered_map<size_t, Microsoft::WRL::ComPtr<ID3D11SamplerState>> m_Samplers;
};

