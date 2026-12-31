#include "D3D11GraphicsEngine.h"
#include "D3D11DeferredRenderer.h"
#include "D3D11ShadowMap.h"

#include "AlignedAllocator.h"
#include "D3D11Effect.h"
#include "D3D11GShader.h"
#include "D3D11HDShader.h"
#include "D3D11LineRenderer.h"
#include "D3D11Ocean.h"
#include "D3D11OcclusionQuerry.h"
#include "D3D11PShader.h"
#include "D3D11PfxRenderer.h"
#include "D3D11PipelineStateCache.h"
#include "D3D11PipelineStates.h"
#include "D3D11PointLight.h"
#include "D3D11ShaderManager.h"
#include "D3D11VShader.h"
#include "D3D11IndirectBuffer.h"
#include "WindAnimation.h"
#include "GMesh.h"
#include "GSky.h"
#include "WaterProfile.h"
#include "ShoreField.h"
#include "FloatingVobs.h"
#include "GVegetationBox.h"
#include "RenderToTextureBuffer.h"
#include "zCParticleFX.h"
#include "zCDecal.h"
#include "zCMaterial.h"
#include "zCQuadMark.h"
#include "zCTexture.h"
#include "zCView.h"
#include "zCVobLight.h"
#include "zCSkyController_Outdoor.h"   // ComputeEnvMapAlpha: resultFogColor drives the env-map stage
#include "D3D7/MyDirectDrawSurface7.h" // DrawSky: zCTexture -> engine texture for the moon sprite
#include "oCGame.h"
#include "oCNPC.h"
#include <DDSTextureLoader.h>
#include <ScreenGrab.h>
#include <wincodec.h>
#include <SpriteFont.h>
#include <SpriteBatch.h>
#include <locale>
#include <codecvt>
#include <wrl\client.h>
#include "D3D11_Helpers.h"

#include "D3D11DXVK.h"
#include "D3D11NVAPI.h"
#include "D3D11IGDEXT.h"
#include "D3D11AGS.h"

#include "SteamOverlay.h"
#include <dxgi1_6.h>

#include "D3D11PFX_FSR1.h"
#include "D3D11PFX_FSR3.h"
#include "D3D11PFX_TAA.h"
#include "ImGuiShim.h"
#include "zCModel.h"
#include "zCMorphMesh.h"
#include "zCPolygon.h"
#include "zCOption.h"
#include "RenderGraph.h"
#include "D3D11Upscaling.h"
#include "oCMobInter.h"
#include "zCParser.h"
#include "ConstantBufferPool.h"
#include "GothicStateCache.h"
#include "WorldMeshSection.h"
#include "TransparencyQueue.h"
#include "TextureMipCache.h"
#include "D3D11ForwardPlusRenderer.h"
#include "D3D11SkeletalPoseCache.h"
#include "MaterialFx.h"
#include "MaterialLayers.h"
#include "ParticleWeather.h"
#include "SnowTracks.h"
#include "SnowTrackMap.h"
#include "D3D11SnowTracks.h"
#include "D3D11SnowShell.h"
#include "StaticLightFarField.h"
#include "CompiledLightmaps.h"
#include "SkeletalNodeAttachments.h"

#ifdef BUILD_SPACER
#define IS_SPACER_BUILD true
#else
#define IS_SPACER_BUILD false
#endif

namespace wrl = Microsoft::WRL;

const float DEFAULT_NOISE_NORMALMAP_STRENGTH = 0.10f;
const float DEFAULT_NOISE_SPECULAR_STRENGTH = 0.05f;
const XMFLOAT4 UNDERWATER_COLOR_MOD = XMFLOAT4( 0.5f, 0.7f, 1.0f, 1.0f );

static const GUID IID_IDXGIVkInteropAdapter = { 0x3A6D8F2C, 0xB0E8, 0x4AB4, { 0xB4, 0xDC, 0x4F, 0xD2, 0x48, 0x91, 0xBF, 0xA5 } };
static const GUID IID_IDXGIDeviceRenderDoc = { 0xa7aa6116, 0x9c8d, 0x4bba, { 0x90, 0x83, 0xb4, 0xd8, 0x16, 0xb7, 0x1b, 0x78 } };

constexpr float inv255f = (1.f / 255.f);
// vobAnimation_WindStrength now lives in WindAnimation.cpp (shared with D3D12's wind sway).

constexpr DXGI_FORMAT VERTEX_INDEX_DXGI_FORMAT = sizeof( VERTEX_INDEX ) == sizeof( unsigned short ) ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;

bool NativeSupport16BitTextures = false;
bool FeatureLevel10Compatibility = false;
bool FeatureRTArrayIndexFromAnyShader = false;

// NVIDIA's native driver breaks point-light shadows written through a multi-slice DSV at an offset into
// the shared cube arrays; DXVK/AMD/Intel are fine. Clears and draws then use single-slice views only.
bool RequiresNvidiaTiledShadowFaceFallback = false;

// Draws through one FirstArraySlice=0 view with absolute slice indices instead of per face. With the
// fallback on, clears stay per face, so this A/B-tests whether the window clear alone was broken.
bool UseAbsoluteCubeSliceIndexing = false;

VS_ExConstantBuffer_Wind g_windBuffer;

typedef void( __cdecl* PFN_DRAWMULTIINDEXEDINSTANCEDINDIRECT )(ID3D11DeviceContext* context, unsigned int drawCount,
    ID3D11Buffer* buffer, unsigned int alignedByteOffsetForArgs, unsigned int alignedByteStrideForArgs);
typedef void( __cdecl* PFN_BEGINUAVOVERLAP )(ID3D11DeviceContext* context);
typedef void( __cdecl* PFN_ENDUAVOVERLAP )(ID3D11DeviceContext* context);

PFN_DRAWMULTIINDEXEDINSTANCEDINDIRECT DrawMultiIndexedInstancedIndirect = nullptr;
PFN_DRAWMULTIINDEXEDINSTANCEDINDIRECT ResolvedDrawMultiIndexedInstancedIndirect = nullptr;
PFN_BEGINUAVOVERLAP BeginUAVOverlap = nullptr;
PFN_ENDUAVOVERLAP EndUAVOverlap = nullptr;

static std::unique_ptr<D3D11NVAPI> nvapiDevice;
static std::unique_ptr<D3D11IGDEXT> igdextDevice;
static std::unique_ptr<D3D11AGS> agsDevice;

extern bool userHaveAMDGPU;

namespace
{
    static ID3D11ShaderResourceView* s_nullSRVs[16] = { nullptr };

    bool EnsureStructuredMatrixBuffer(
        std::unique_ptr<D3D11VertexBuffer>& buffer,
        UINT matrixCount,
        const char* debugName
    ) {
        const UINT safeMatrixCount = std::max<UINT>( matrixCount, 1u );
        const UINT requiredBytes = safeMatrixCount * static_cast<UINT>(sizeof( XMFLOAT4X4 ));

        if ( !buffer || buffer->GetSizeInBytes() < requiredBytes ) {
            auto newBuffer = std::make_unique<D3D11VertexBuffer>();
            if ( XR_SUCCESS != newBuffer->Init(
                nullptr,
                requiredBytes,
                D3D11VertexBuffer::B_SHADER_RESOURCE,
                D3D11VertexBuffer::U_DYNAMIC,
                D3D11VertexBuffer::CA_WRITE,
                debugName ? debugName : "SkeletalBoneStructuredBuffer",
                sizeof( XMFLOAT4X4 ) ) ) {
                return false;
            }

            SetDebugName( newBuffer->GetVertexBuffer().Get(), debugName ? debugName : "SkeletalBoneStructuredBuffer" );
            if ( debugName ) {
                SetDebugName( newBuffer->GetShaderResourceView().Get(), std::string( debugName ) + "_SRV" );
            }

            buffer = std::move( newBuffer );
        }

        return true;
    }

    bool UploadStructuredMatrixBuffer(
        std::unique_ptr<D3D11VertexBuffer>& buffer,
        const std::vector<XMFLOAT4X4>& matrices,
        const char* debugName
    ) {
        const UINT matrixCount = static_cast<UINT>(matrices.size());
        if ( !EnsureStructuredMatrixBuffer( buffer, matrixCount, debugName ) ) {
            return false;
        }

        if ( matrices.empty() ) {
            static const XMFLOAT4X4 identity = {
                1, 0, 0, 0,
                0, 1, 0, 0,
                0, 0, 1, 0,
                0, 0, 0, 1,
            };
            return XR_SUCCESS == buffer->UpdateBuffer( const_cast<XMFLOAT4X4*>( &identity ), sizeof( identity ) );
        }

        return XR_SUCCESS == buffer->UpdateBuffer(
            const_cast<XMFLOAT4X4*>(matrices.data()),
            matrixCount * static_cast<UINT>(sizeof( XMFLOAT4X4 )) );
    }

    bool HasMatchingSkeletalVisOrder(
        const std::vector<SkeletalVobInfo*>& a,
        const std::vector<SkeletalVobInfo*>& b
    ) {
        return a.size() == b.size() && std::equal( a.begin(), a.end(), b.begin() );
    }

    void ApplyWindowMode(GothicRendererSettings& s) {
        // Only used for runtime changes, changes from/to exclusive fullscreen are not supported
        switch ( s.ChangeWindowPreset ) {
            case WINDOW_MODE_FULLSCREEN_EXCLUSIVE:
                // Fullscreen Exclusive is not supported for runtime changes!
            case WINDOW_MODE_FULLSCREEN_BORDERLESS: {
                s.DisplayFlip = true;
                s.LowLatency = false;
                s.StretchWindow = true;
                break;
            }
            case WINDOW_MODE_FULLSCREEN_LOWLATENCY: {
                s.DisplayFlip = true;
                s.LowLatency = true;
                s.StretchWindow = true;
                break;
            }
            case WINDOW_MODE_WINDOWED: {
                s.DisplayFlip = true;
                s.StretchWindow = false;
                break;
            }
        }
    }
    
    void PrintD3DFeatureLevel( D3D_FEATURE_LEVEL lvl ) {
        std::map<D3D_FEATURE_LEVEL, std::string> dxFeatureLevelsMap = {
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_12_1, "D3D_FEATURE_LEVEL_12_1"},
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_12_0, "D3D_FEATURE_LEVEL_12_0"},
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_11_1, "D3D_FEATURE_LEVEL_11_1"},
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_11_0, "D3D_FEATURE_LEVEL_11_0"},
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_10_1, "D3D_FEATURE_LEVEL_10_1"},
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_10_0, "D3D_FEATURE_LEVEL_10_0"},
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_9_3 , "D3D_FEATURE_LEVEL_9_3" },
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_9_2 , "D3D_FEATURE_LEVEL_9_2" },
            {D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_9_1 , "D3D_FEATURE_LEVEL_9_1" },
        };
        Logging::Inf( "D3D_FEATURE_LEVEL: {}", dxFeatureLevelsMap.at( lvl ) );
    }

    FORCEINLINE uint64_t BuildSortKeyBase( zCMaterial* mat ) {
        const uint64_t isAlpha = mat->GetAniTexture()->HasAlphaChannel() ? 1ULL : 0ULL;
        const uint64_t sortKeyBase = (isAlpha << 63);
        const uint64_t texPtr = reinterpret_cast<uint64_t>(mat->GetAniTexture());
        return sortKeyBase | (texPtr << 16);
    }

    float ComputeWorldMeshDistanceSqFromCamera(
        const WorldMeshSectionInfo* section,
        const WorldMeshInfo* mesh,
        FXMVECTOR cameraPosition ) {
        const zTBBox3D* sourceBounds = nullptr;
        if ( mesh && mesh->HasBoundingBox ) {
            sourceBounds = &mesh->BoundingBox;
        } else if ( section ) {
            sourceBounds = &section->BoundingBox;
        }

        if ( !sourceBounds ) {
            return 0.0f;
        }

        // Closest point on the box, not its center - a large mesh's center can be far behind the camera
        // while an edge is right in front, which would misclassify it as distant.
        const XMVECTOR boundsMin = XMLoadFloat3( &sourceBounds->Min );
        const XMVECTOR boundsMax = XMLoadFloat3( &sourceBounds->Max );
        const XMVECTOR closestPoint = XMVectorClamp( cameraPosition, boundsMin, boundsMax );

        float distanceSq = 0.0f;
        XMStoreFloat( &distanceSq, XMVector3LengthSq( closestPoint - cameraPosition ) );
        return distanceSq;
    }

    ID3D11ShaderResourceView* GetSrvFromGfx( const std::unique_ptr<D3D11Texture>& texture ) {
        if ( !texture ) { return nullptr; }
        return texture->GetShaderResourceView().Get();
    }

    ID3D11ShaderResourceView* GetSrvFromGfx( GfxTexture* texture ) {
        if ( !texture ) { return nullptr; }
        return D3D11Texture::From( texture )->GetShaderResourceView().Get();
    }
}

UINT D3D11GraphicsEngine::GetActiveMSAASampleCount() const { return MSAAColorBuffer ? MSAAColorBuffer->GetSampleCount() : 1; }

RenderToTextureBuffer* D3D11GraphicsEngine::GetDummyCubeRT() const { return ShadowMaps ? ShadowMaps->GetDummyCubeRT() : nullptr; }

D3D11GraphicsEngine::D3D11GraphicsEngine() :
    DeferredRenderer( std::make_unique<D3D11DeferredRenderer>() ),
    ForwardPlusRenderer( std::make_unique<D3D11ForwardPlusRenderer>( *DeferredRenderer ) ),
    m_SkeletalPoses( std::make_unique<D3D11SkeletalPoseCache>() ),
    DebugPointlight(nullptr),
    m_LastFrameLimit(0),
    RenderingStage(DES_MAIN),
    InverseUnitSphereMesh(nullptr),
    QuadVertexBuffer(nullptr),
    QuadIndexBuffer(nullptr),
    CachedRefreshRate{0, 0},
    frameLatencyWaitableObject(nullptr),
    SaveScreenshotNextFrame(false),
    m_flipWithTearing(false),
    m_swapchainflip(false),
    m_lowlatency(false),
    m_HDR(false),
    m_previousFpsLimit(0),
    m_FrameNeedsJitter(false)
{
    Effects = std::make_unique<D3D11Effect>();
    LineRenderer = std::make_unique<D3D11LineRenderer>();
    Occlusion = std::make_unique<D3D11OcclusionQuerry>();

    // Initialize previous view-proj matrix to identity for motion vectors
    XMStoreFloat4x4(&m_PrevViewProjMatrix, XMMatrixIdentity());

    m_RainMaterialInfo.buffer.NormalmapStrength = DEFAULT_NOISE_NORMALMAP_STRENGTH;
    m_RainMaterialInfo.buffer.SpecularIntensity = DEFAULT_NOISE_SPECULAR_STRENGTH;

    // Match the resolution with the current desktop resolution
    Resolution = m_scaledResolution =
        Engine::GAPI->GetRendererState().RendererSettings.LoadedResolution;
}

D3D11GraphicsEngine::~D3D11GraphicsEngine() {
    GothicDepthBufferStateInfo::DeleteCachedObjects();
    GothicBlendStateInfo::DeleteCachedObjects();
    GothicRasterizerStateInfo::DeleteCachedObjects();

    SAFE_DELETE( InverseUnitSphereMesh );

    QuadVertexBuffer.reset();
    QuadIndexBuffer.reset();

    ID3D11Debug* d3dDebug;
    Device->QueryInterface( __uuidof(ID3D11Debug), reinterpret_cast<void**>(&d3dDebug) );

    if ( d3dDebug ) {
        d3dDebug->ReportLiveDeviceObjects( D3D11_RLDO_DETAIL );
        d3dDebug->Release();
    }

    // Delete Vendor-Specific stuff here
    nvapiDevice.reset();
    igdextDevice.reset();
    if ( agsDevice ) {
        // Amd likes to be special :)
        agsDevice->DestroyD3D11Device( Device.Detach(), Context.Detach() );
        agsDevice.reset();
    }

    // MemTrackerFinalReport();
}

void __cdecl Stub_DrawMultiIndexedInstancedIndirect(
    ID3D11DeviceContext* context, unsigned int drawCount, ID3D11Buffer* buffer,
    unsigned int alignedByteOffsetForArgs, unsigned int alignedByteStrideForArgs ) {
    for ( unsigned int i = 0; i < drawCount; ++i ) {
        context->DrawIndexedInstancedIndirect( buffer, alignedByteOffsetForArgs );
        alignedByteOffsetForArgs += alignedByteStrideForArgs;
    }
}

void __cdecl Stub_BeginUAVOverlap( ID3D11DeviceContext* context ) {
    (void)context;
}

void __cdecl Stub_EndUAVOverlap( ID3D11DeviceContext* context ) {
    (void)context;
}

void __cdecl DXVK_DrawMultiIndexedInstancedIndirect(
    ID3D11DeviceContext* context, unsigned int drawCount, ID3D11Buffer* buffer,
    unsigned int alignedByteOffsetForArgs, unsigned int alignedByteStrideForArgs ) {
    ID3D11VkExtContext* DXVKContext;
    if ( SUCCEEDED( context->QueryInterface( __uuidof(ID3D11VkExtContext), reinterpret_cast<void**>(&DXVKContext) ) ) ) {
        DXVKContext->MultiDrawIndexedIndirect( drawCount, buffer, alignedByteOffsetForArgs, alignedByteStrideForArgs );
        DXVKContext->Release();
    }
}

void __cdecl DXVK_BeginUAVOverlap( ID3D11DeviceContext* context ) {
    ID3D11VkExtContext* DXVKContext;
    if ( SUCCEEDED( context->QueryInterface( __uuidof(ID3D11VkExtContext), reinterpret_cast<void**>(&DXVKContext) ) ) ) {
        DXVKContext->SetBarrierControl( D3D11_VK_BARRIER_CONTROL_IGNORE_WRITE_AFTER_WRITE );
        DXVKContext->Release();
    }
}

void __cdecl DXVK_EndUAVOverlap( ID3D11DeviceContext* context ) {
    ID3D11VkExtContext* DXVKContext;
    if ( SUCCEEDED( context->QueryInterface( __uuidof(ID3D11VkExtContext), reinterpret_cast<void**>(&DXVKContext) ) ) ) {
        DXVKContext->SetBarrierControl( 0u );
        DXVKContext->Release();
    }
}

void __cdecl IGDEXT_DrawMultiIndexedInstancedIndirect(
    ID3D11DeviceContext* context, unsigned int drawCount, ID3D11Buffer* buffer,
    unsigned int alignedByteOffsetForArgs, unsigned int alignedByteStrideForArgs ) {
    igdextDevice->DrawMultiIndexedInstancedIndirect( context, drawCount, buffer, alignedByteOffsetForArgs, alignedByteStrideForArgs );
}

void __cdecl IGDEXT_BeginUAVOverlap( ID3D11DeviceContext* ) {
    igdextDevice->BeginUAVOverlap();
}

void __cdecl IGDEXT_EndUAVOverlap( ID3D11DeviceContext* ) {
    igdextDevice->EndUAVOverlap();
}

void __cdecl AGS_DrawMultiIndexedInstancedIndirect(
    ID3D11DeviceContext* context, unsigned int drawCount, ID3D11Buffer* buffer,
    unsigned int alignedByteOffsetForArgs, unsigned int alignedByteStrideForArgs ) {
    agsDevice->DrawMultiIndexedInstancedIndirect( context, drawCount, buffer, alignedByteOffsetForArgs, alignedByteStrideForArgs );
}

void __cdecl AGS_BeginUAVOverlap( ID3D11DeviceContext* context ) {
    agsDevice->BeginUAVOverlap( context );
}

void __cdecl AGS_EndUAVOverlap( ID3D11DeviceContext* context ) {
    agsDevice->EndUAVOverlap( context );
}

void D3D11GraphicsEngine::CreateAndBindDefaultSampler() {   
    float scaleRatio = static_cast<float>(GetScaledResolution().x) / static_cast<float>(GetBackbufferResolution().x);
    // Calculate raw bias, but clamp it to a maximum of 0.0f to protect Supersampling
    float mipBias = std::min(0.0f, std::log2(scaleRatio));

    // AnisotropicFiltering 1 = plain trilinear.
    const UINT anisotropy = static_cast<UINT>( std::clamp( Engine::GAPI->GetRendererState().RendererSettings.AnisotropicFiltering, 1, 16 ) );

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = anisotropy > 1 ? D3D11_FILTER_ANISOTROPIC : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.MipLODBias = mipBias;
    samplerDesc.MaxAnisotropy = anisotropy;
    samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samplerDesc.BorderColor[0] = 1.0f;
    samplerDesc.BorderColor[1] = 1.0f;
    samplerDesc.BorderColor[2] = 1.0f;
    samplerDesc.BorderColor[3] = 1.0f;
    samplerDesc.MinLOD = -3.402823466e+38F;  // -FLT_MAX
    samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;   // FLT_MAX
    
    DefaultSamplerState = GetPfxRenderer()->GetSampler(samplerDesc);
    GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
    GetContext()->VSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
    GetContext()->DSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
    GetContext()->HSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
    SetDebugName( DefaultSamplerState.Get(), "DefaultSamplerState" );
}

/** Called when the game created it's window */
XRESULT D3D11GraphicsEngine::Init() {
    // Load dynamically necessary libraries
    typedef HRESULT( WINAPI* PFN_CREATE_DXGI_FACTORY )(REFIID riid, void** ppFactory);
    typedef HRESULT( WINAPI* PFN_CREATE_DXGI_FACTORY2 )(UINT flags, REFIID riid, void** ppFactory);
    typedef HRESULT( WINAPI* PFN_D3D11_CREATE_DEVICE )(IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags, CONST D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, UINT SDKVersion, ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext);

    HMODULE dxgiHandle = LoadLibraryA( "dxgi.dll" );
    HMODULE d3d11Handle = LoadLibraryA( "d3d11.dll" );
    if ( !dxgiHandle || !d3d11Handle ) {
        Logging::ErrBox( "Minimum supported Operating System by GD3D11 is Windows 7 SP1 with Platform Update." );
        exit( 2 );
    }

    PFN_CREATE_DXGI_FACTORY CreateDXGIFactoryFunc = reinterpret_cast<PFN_CREATE_DXGI_FACTORY>( GetProcAddress( dxgiHandle, "CreateDXGIFactory1" ) );
    PFN_CREATE_DXGI_FACTORY2 CreateDXGIFactory2Func = reinterpret_cast<PFN_CREATE_DXGI_FACTORY2>( GetProcAddress( dxgiHandle, "CreateDXGIFactory2") );
    PFN_D3D11_CREATE_DEVICE D3D11CreateDeviceFunc = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>( GetProcAddress( d3d11Handle, "D3D11CreateDevice" ) );
    if ( !D3D11CreateDeviceFunc || ( !CreateDXGIFactory2Func && !CreateDXGIFactoryFunc ) ) {
        Logging::ErrBox( "Minimum supported Operating System by GD3D11 is Windows 7 SP1 with Platform Update." );
        exit( 2 );
    }

    HRESULT hr;
    Logging::Inf( "Initializing Device..." );

    // Create DXGI factory
    UINT factoryFlags = 0;
#ifdef DEBUG_D3D11
    factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
#endif
    hr = (CreateDXGIFactory2Func ? CreateDXGIFactory2Func( factoryFlags, __uuidof(IDXGIFactory2), reinterpret_cast<void**>( DXGIFactory2.ReleaseAndGetAddressOf() ) )
        : CreateDXGIFactoryFunc( __uuidof(IDXGIFactory2), reinterpret_cast<void**>( DXGIFactory2.ReleaseAndGetAddressOf() ) ));
    if ( FAILED( hr ) ) {
        Logging::ErrBox( "CreateDXGIFactory failed with code: {}!\nMinimum supported Operating System by GD3D11 is Windows 7 SP1 with Platform Update.",
            hr );
        exit( 2 );
    }

    bool haveAdapter = false;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> DXGIAdapter1;
    Microsoft::WRL::ComPtr<IDXGIFactory6> DXGIFactory6;
    hr = DXGIFactory2.As( &DXGIFactory6 );
    if ( SUCCEEDED( hr ) 
        && ((factoryFlags & DXGI_CREATE_FACTORY_DEBUG) == 0) // Breaks when using Graphics debugging (e.g. from Visual Studio)
    ) {
        // Windows 10, version 1803 - only
        UINT adapterIndex = 0;
        while ( DXGIFactory6->EnumAdapterByGpuPreference( adapterIndex++, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
            IID_PPV_ARGS( DXGIAdapter1.ReleaseAndGetAddressOf() ) ) != DXGI_ERROR_NOT_FOUND ) {
            DXGI_ADAPTER_DESC1 desc;
            DXGIAdapter1->GetDesc1( &desc );

            if ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) {
                // Don't select the Basic Render Driver adapter.
                continue;
            }
            haveAdapter = true;
            break;
        }
    } else {
        // Let's rate devices by their VRAM and vendors and hope we'll get atleast discrete GPU
        std::map<uint64_t, UINT> candidates;
        for ( UINT adapterIndex = 0; DXGIFactory2->EnumAdapters1( adapterIndex, DXGIAdapter1.ReleaseAndGetAddressOf() ) != DXGI_ERROR_NOT_FOUND; ++adapterIndex ) {
            DXGI_ADAPTER_DESC1 desc;
            DXGIAdapter1->GetDesc1( &desc );

            if ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) {
                // Don't select the Basic Render Driver adapter.
                continue;
            }
            
            uint64_t deviceRating = static_cast<uint64_t>(desc.DedicatedVideoMemory);
            if ( desc.VendorId == 0x10DE ) { // Rate NVIDIA GPU's highest
                deviceRating += 0x200000000;
            } else if ( desc.VendorId == 0x1002 ) { // Rate AMD GPU's higher than Intel IGPU
                deviceRating += 0x100000000;
            }
            candidates.emplace( deviceRating, adapterIndex );
        }

        if ( !candidates.empty() ) {
            LE( DXGIFactory2->EnumAdapters1( candidates.rbegin()->second, DXGIAdapter1.ReleaseAndGetAddressOf() ) ); // Get first suitable adapter
            haveAdapter = true;
        }
    }

    if ( !haveAdapter ) {
        Logging::ErrBox( "Couldn't find any suitable GPU on your device, so it can't run GD3D11!\nIt has to be at least Featurelevel 10.0 compatible, which requires at least:\n *	Nvidia GeForce 8xxx or higher\n *	AMD Radeon HD 2xxx or higher\n\nThe game will now close." );
        exit( 2 );
    }

    DXGIAdapter1.As( &DXGIAdapter2 );
    // Find out what we are rendering on to write it into the logfile
    DXGI_ADAPTER_DESC2 adpDesc;
    DXGIAdapter2->GetDesc2( &adpDesc );
    std::wstring wDeviceDescription( adpDesc.Description );
    std::string deviceDescription( wDeviceDescription.begin(), wDeviceDescription.end() );
    DeviceDescription = deviceDescription;
    Logging::Inf( "Rendering on: {}", deviceDescription.c_str() );

    bool dxvkAvailable = false;
    IUnknown* dxgiVKInterop = nullptr;
    HRESULT result = DXGIAdapter2->QueryInterface( IID_IDXGIVkInteropAdapter, reinterpret_cast<void**>(&dxgiVKInterop) );
    if ( SUCCEEDED( result ) ) {
        dxvkAvailable = true;
        dxgiVKInterop->Release();
    }
    
    if ( !dxvkAvailable && Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.WantsDriverExtensions() ) {
        if ( adpDesc.VendorId == 0x10DE ) {
            nvapiDevice.reset( new D3D11NVAPI );
            if ( !nvapiDevice->InitNVAPI() ) {
                nvapiDevice.reset();
            } else {
                if ( void* NvAPI_D3D11_MultiDrawIndexedInstancedIndirect = nvapiDevice->GetDrawMultiIndexedInstancedIndirect() ) {
                    ResolvedDrawMultiIndexedInstancedIndirect = reinterpret_cast<PFN_DRAWMULTIINDEXEDINSTANCEDINDIRECT>(NvAPI_D3D11_MultiDrawIndexedInstancedIndirect);
                }

                void* NvAPI_D3D11_BeginUAVOverlap = nvapiDevice->GetBeginUAVOverlap();
                void* NvAPI_D3D11_EndUAVOverlap = nvapiDevice->GetEndUAVOverlap();
                if ( NvAPI_D3D11_BeginUAVOverlap && NvAPI_D3D11_EndUAVOverlap ) {
                    BeginUAVOverlap = reinterpret_cast<PFN_BEGINUAVOVERLAP>(NvAPI_D3D11_BeginUAVOverlap);
                    EndUAVOverlap = reinterpret_cast<PFN_ENDUAVOVERLAP>(NvAPI_D3D11_EndUAVOverlap);
                }
            }
        } else if ( adpDesc.VendorId == 0x1002 ) {
            agsDevice.reset( new D3D11AGS );
            if ( !agsDevice->InitAGS() ) {
                agsDevice.reset();
            }
            userHaveAMDGPU = true;
        }
    }

    D3D_FEATURE_LEVEL maxFeatureLevel = D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_9_1;
    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1
    };

    // Create D3D11-Device
    int flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef DEBUG_D3D11
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    Microsoft::WRL::ComPtr<ID3D11Device> Device11;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> Context11;

    const size_t featureLevelCount = sizeof( featureLevels ) / sizeof( &featureLevels[0] );
    if ( agsDevice ) {
        for ( size_t i = 0; i < featureLevelCount; ++i ) {
            hr = agsDevice->CreateD3D11Device( DXGIAdapter2.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, &featureLevels[i], featureLevelCount - i,
                D3D11_SDK_VERSION, Device11.GetAddressOf(), &maxFeatureLevel, Context11.GetAddressOf() );
            if ( SUCCEEDED( hr ) ) {
                break;
            }

            maxFeatureLevel = D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_9_1;
        }
    } else { 
        for ( size_t i = 0; i < featureLevelCount; ++i ) {
            hr = D3D11CreateDeviceFunc( DXGIAdapter2.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, &featureLevels[i], featureLevelCount - i,
                D3D11_SDK_VERSION, Device11.GetAddressOf(), &maxFeatureLevel, Context11.GetAddressOf() );
            if ( SUCCEEDED( hr ) ) {
                break;
            }

            maxFeatureLevel = D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_9_1;
        }
    }

    if ( FAILED( hr ) ) {
        Logging::ErrBox( "D3D11CreateDevice failed with code: {:x}!", static_cast<uint32_t>( hr ) );
        exit( 2 );
    }

    PrintD3DFeatureLevel( maxFeatureLevel );
    if ( maxFeatureLevel < D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_10_0 ) {
        Logging::ErrBox( "Your GPU ({}) does not support Direct3D 11, so it can't run GD3D11!\nIt has to be at least Featurelevel 10.0 compatible, which requires at least:\n *	Nvidia GeForce 8xxx or higher\n *	AMD Radeon HD 2xxx or higher\n\nThe game will now close.",
            deviceDescription.c_str() );
        exit( 2 );
    }

    if ( dxvkAvailable && Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.WantsDriverExtensions() ) {
        Microsoft::WRL::ComPtr<ID3D11VkExtDevice> DXVKDevice;
        if ( SUCCEEDED( Device11.As( &DXVKDevice ) ) ) {
            if ( DXVKDevice->GetExtensionSupport( D3D11_VK_EXT_MULTI_DRAW_INDIRECT ) ) {
                ResolvedDrawMultiIndexedInstancedIndirect = DXVK_DrawMultiIndexedInstancedIndirect;
            }

            if ( DXVKDevice->GetExtensionSupport( D3D11_VK_EXT_BARRIER_CONTROL ) ) {
                BeginUAVOverlap = DXVK_BeginUAVOverlap;
                EndUAVOverlap = DXVK_EndUAVOverlap;
            }
        }
    } else if ( nvapiDevice ) {
        nvapiDevice->RegisterDevice( Device11.Get() );
    } else if ( agsDevice ) {
        if ( agsDevice->IsDrawMultiIndexedInstancedIndirectAvailable() ) {
            ResolvedDrawMultiIndexedInstancedIndirect = AGS_DrawMultiIndexedInstancedIndirect;
        }

        if ( agsDevice->IsUAVOverlapAvailable() ) {
            BeginUAVOverlap = AGS_BeginUAVOverlap;
            EndUAVOverlap = AGS_EndUAVOverlap;
        }
    } else if ( adpDesc.VendorId == 0x8086 ) {
        // Intel extension is initialized late
        // because we need ID3D11Device object
        igdextDevice.reset( new D3D11IGDEXT );
        if ( !igdextDevice->InitIGDEXT( Device11.Get() ) ) {
            igdextDevice.reset();
        } else {
            if ( igdextDevice->IsDrawMultiIndexedInstancedIndirectAvailable() ) {
                ResolvedDrawMultiIndexedInstancedIndirect = IGDEXT_DrawMultiIndexedInstancedIndirect;
            }

            if ( igdextDevice->IsUAVOverlapAvailable() ) {
                BeginUAVOverlap = IGDEXT_BeginUAVOverlap;
                EndUAVOverlap = IGDEXT_EndUAVOverlap;
            }
        }
    }


    Device11.As( &Device );
    Context11.As( &Context );

#ifdef DEBUG_D3D11
    // Debug-layer messages otherwise only reach OutputDebugString; keep errors and drain them per Present.
    if ( SUCCEEDED( Device11.As( &DebugInfoQueue ) ) ) {
        D3D11_MESSAGE_SEVERITY severities[] = { D3D11_MESSAGE_SEVERITY_CORRUPTION, D3D11_MESSAGE_SEVERITY_ERROR };
        D3D11_INFO_QUEUE_FILTER filter = {};
        filter.AllowList.NumSeverities = _countof( severities );
        filter.AllowList.pSeverityList = severities;
        DebugInfoQueue->PushStorageFilter( &filter );
    }
#endif
    s_tracyD3D11Ctx = TracyD3D11Context( Device.Get(), Context.Get() );

    Context.As( &m_UserDefinedAnnotation );

    // Check for windows 10 - pretend 8 doesn't exist because I can't verify if they actually works on windows 8
    // and you can't trust Microsoft feature level documentation
    NativeSupport16BitTextures = Toolbox::IsWindowsVersionOrGreater( HIBYTE( _WIN32_WINNT_WIN10 ), LOBYTE( _WIN32_WINNT_WIN10 ), 0 );
    FeatureLevel10Compatibility = (maxFeatureLevel < D3D_FEATURE_LEVEL::D3D_FEATURE_LEVEL_11_0);
    
    if ( Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.ForceFeatureLevel10 ) {
        FeatureLevel10Compatibility = true;
    }
    FetchDisplayModeList();

    ComPtr<IUnknown> renderdoc = nullptr;
    result = Device.AsIID( IID_IDXGIDeviceRenderDoc, &renderdoc );
    if ( SUCCEEDED( result ) ) {
        // Don't use extensions if they are available
        // renderdoc doesn't like them
        ResolvedDrawMultiIndexedInstancedIndirect = Stub_DrawMultiIndexedInstancedIndirect;
        BeginUAVOverlap = Stub_BeginUAVOverlap;
        EndUAVOverlap = Stub_EndUAVOverlap;
    }

    if ( !ResolvedDrawMultiIndexedInstancedIndirect ) {
        ResolvedDrawMultiIndexedInstancedIndirect = Stub_DrawMultiIndexedInstancedIndirect;
    }

    if ( !BeginUAVOverlap || !EndUAVOverlap ) {
        BeginUAVOverlap = Stub_BeginUAVOverlap;
        EndUAVOverlap = Stub_EndUAVOverlap;
    }

    D3D11_FEATURE_DATA_D3D11_OPTIONS3 options3;
    hr = Device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &options3, sizeof( options3 ) );
    if ( SUCCEEDED( hr ) ) {
        FeatureRTArrayIndexFromAnyShader = options3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
        Logging::Inf( "D3D11_FEATURE_D3D11_OPTIONS3: VPAndRTArrayIndexFromAnyShaderFeedingRasterizer = {}", (FeatureRTArrayIndexFromAnyShader ? "Supported" : "Unsupported") );
    } else {
        Logging::Inf( "D3D11_FEATURE_D3D11_OPTIONS3: CheckFeatureSupport failed, assuming Unsupported" );
    }

    m_DeviceCapabilities.DeviceDescription = deviceDescription;
    m_DeviceCapabilities.VendorId = adpDesc.VendorId;
    m_DeviceCapabilities.FeatureLevel10Only = FeatureLevel10Compatibility;
    m_DeviceCapabilities.Native16BitTextures = NativeSupport16BitTextures;
    m_DeviceCapabilities.MultiDrawIndirect = !FeatureLevel10Compatibility
        && ResolvedDrawMultiIndexedInstancedIndirect != Stub_DrawMultiIndexedInstancedIndirect;
    m_DeviceCapabilities.UAVOverlap = BeginUAVOverlap != Stub_BeginUAVOverlap;
    // No extension interface resolved anything usable (or RenderDoc stubbed them out again).
    m_DeviceCapabilities.DriverExtensions = m_DeviceCapabilities.MultiDrawIndirect || m_DeviceCapabilities.UAVOverlap;
    m_DeviceCapabilities.LayeredRendering = FeatureRTArrayIndexFromAnyShader;
    // D3D11 has always bound a UAV to its R11G11B10 HDRBackBuffer; keep that behaviour unconditional.
    m_DeviceCapabilities.TypedUAVLoadAdditionalFormats = true;

    Engine::GAPI->GetRendererState().RendererSettings.ApplyDeviceCapabilities( m_DeviceCapabilities );
    Engine::GAPI->GetRendererState().RendererSettings.MigrateSettings( m_DeviceCapabilities, false, MENU_SETTINGS_FILE );

    DrawMultiIndexedInstancedIndirect = Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.UseMDI
        ? ResolvedDrawMultiIndexedInstancedIndirect
        : Stub_DrawMultiIndexedInstancedIndirect;

    // DXVK gets the sub-range DSV right, and the fallback costs 6 draw passes per cube.
    RequiresNvidiaTiledShadowFaceFallback = ( adpDesc.VendorId == 0x10DE ) && !dxvkAvailable;
    if ( RequiresNvidiaTiledShadowFaceFallback ) {
        UseAbsoluteCubeSliceIndexing = RequiresNvidiaTiledShadowFaceFallback;
        Logging::Inf( "NVIDIA native driver: enabling per-face point-light cube fallback for tiled shadow arrays and UseAbsoluteCubeSliceIndexing" );
    }


    Logging::Inf( "Creating ShaderManager" );
    ShaderManager = std::make_unique<D3D11ShaderManager>();
    ShaderManager->Init();
    ShaderManager->LoadShaders();
    
    PfxRenderer = std::make_unique<D3D11PfxRenderer>();

    TempVertexBuffer = std::make_unique<D3D11VertexBuffer>();
    TempVertexBuffer->Init(
        nullptr, DRAWVERTEXARRAY_BUFFER_SIZE, D3D11VertexBuffer::B_VERTEXBUFFER,
        D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
    SetDebugName( TempVertexBuffer->GetShaderResourceView().Get(), "TempVertexBuffer->ShaderResourceView" );
    SetDebugName( TempVertexBuffer->GetVertexBuffer().Get(), "TempVertexBuffer->VertexBuffer" );

    TempPolysVertexBuffer = std::make_unique<D3D11VertexBuffer>();
    TempPolysVertexBuffer->Init(
        nullptr, POLYS_BUFFER_SIZE, D3D11VertexBuffer::B_VERTEXBUFFER,
        D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
    SetDebugName( TempPolysVertexBuffer->GetShaderResourceView().Get(), "TempVertexBuffer->ShaderResourceView" );
    SetDebugName( TempPolysVertexBuffer->GetVertexBuffer().Get(), "TempVertexBuffer->VertexBuffer" );

    TempParticlesVertexBuffer = std::make_unique<D3D11VertexBuffer>();
    TempParticlesVertexBuffer->Init(
        nullptr, PARTICLES_BUFFER_SIZE, D3D11VertexBuffer::B_VERTEXBUFFER,
        D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
    SetDebugName( TempParticlesVertexBuffer->GetShaderResourceView().Get(), "TempVertexBuffer->ShaderResourceView" );
    SetDebugName( TempParticlesVertexBuffer->GetVertexBuffer().Get(), "TempVertexBuffer->VertexBuffer" );

    TempMorphedMeshSmallVertexBuffer = std::make_unique<D3D11VertexBuffer>();
    TempMorphedMeshSmallVertexBuffer->Init(
        nullptr, MORPHEDMESH_SMALL_BUFFER_SIZE, D3D11VertexBuffer::B_VERTEXBUFFER,
        D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
    SetDebugName( TempMorphedMeshSmallVertexBuffer->GetShaderResourceView().Get(), "TempVertexBuffer->ShaderResourceView" );
    SetDebugName( TempMorphedMeshSmallVertexBuffer->GetVertexBuffer().Get(), "TempVertexBuffer->VertexBuffer" );

    TempMorphedMeshBigVertexBuffer = std::make_unique<D3D11VertexBuffer>();
    TempMorphedMeshBigVertexBuffer->Init(
        nullptr, MORPHEDMESH_HIGH_BUFFER_SIZE, D3D11VertexBuffer::B_VERTEXBUFFER,
        D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
    SetDebugName( TempMorphedMeshBigVertexBuffer->GetShaderResourceView().Get(), "TempVertexBuffer->ShaderResourceView" );
    SetDebugName( TempMorphedMeshBigVertexBuffer->GetVertexBuffer().Get(), "TempVertexBuffer->VertexBuffer" );

    DynamicInstancingBuffer = std::make_unique<D3D11VertexBuffer>();
    DynamicInstancingBuffer->Init(
        nullptr, INSTANCING_BUFFER_SIZE, D3D11VertexBuffer::B_VERTEXBUFFER,
        D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
    SetDebugName( DynamicInstancingBuffer->GetShaderResourceView().Get(), "DynamicInstancingBuffer->ShaderResourceView" );
    SetDebugName( DynamicInstancingBuffer->GetVertexBuffer().Get(), "DynamicInstancingBuffer->VertexBuffer" );

    DecalInstancingBuffer = std::make_unique<D3D11VertexBuffer>();
    DecalInstancingBuffer->Init(
        nullptr, sizeof( XMFLOAT4X4 ) * 1024, D3D11VertexBuffer::B_VERTEXBUFFER,
        D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
    SetDebugName( DecalInstancingBuffer->GetVertexBuffer().Get(), "DecalInstancingBuffer" );

    CreateAndBindDefaultSampler();
    
    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_ANISOTROPIC;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.MipLODBias = 0.0f;
    samplerDesc.MaxAnisotropy = 16;
    samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samplerDesc.BorderColor[0] = 1.0f;
    samplerDesc.BorderColor[1] = 1.0f;
    samplerDesc.BorderColor[2] = 1.0f;
    samplerDesc.BorderColor[3] = 1.0f;
    samplerDesc.MinLOD = -3.402823466e+38F;  // -FLT_MAX
    samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;   // FLT_MAX

    LinearSamplerState = GetPfxRenderer()->GetSampler(samplerDesc);
    SetDebugName( LinearSamplerState.Get(), "LinearSamplerState" );

    samplerDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
    //TODO: NVidia PCSS
    // samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
    // Shadow sampler and shadowmap resources moved into D3D11ShadowMap

    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ClampSamplerState = GetPfxRenderer()->GetSampler(samplerDesc);
    SetDebugName( ClampSamplerState.Get(), "ClampSamplerState" );

    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    CubeSamplerState = GetPfxRenderer()->GetSampler(samplerDesc);
    SetDebugName( CubeSamplerState.Get(), "CubeSamplerState" );

    SetActivePixelShader( PShaderID::PS_Simple );
    SetActiveVertexShader( VShaderID::VS_Ex );

    DistortionTexture = std::make_unique<D3D11Texture>();
    DistortionTexture->Init( "system\\GD3D11\\textures\\distortion2.dds" );

    NoiseTexture = std::make_unique<D3D11Texture>();
    NoiseTexture->Init( "system\\GD3D11\\textures\\noise.dds" );

    BlueNoise512BGRA = std::make_unique<D3D11Texture>();
    BlueNoise512BGRA->Init( "system\\GD3D11\\textures\\bluenoise-rgba-512-bgra.dds" );

    WhiteTexture = std::make_unique<D3D11Texture>();
    uint32_t whitePixel = 0xFFFFFFFF;
    WhiteTexture->Init( {1,1}, D3D11Texture::ETextureFormat::TF_R8G8B8A8, 1, &whitePixel, "FULL_WHITE_ALPHA_OPAQUE.static-memory");

    BlackTexture = std::make_unique<D3D11Texture>();
    uint32_t blackPixel = 0xFF000000;
    BlackTexture->Init( { 1,1 }, D3D11Texture::ETextureFormat::TF_R8G8B8A8, 1, & blackPixel, "FULL_BLACK_ALPHA_OPAQUE.static-memory" );

    InverseUnitSphereMesh = new GMesh;
    InverseUnitSphereMesh->LoadMesh( "system\\GD3D11\\meshes\\icoSphere.obj" );

    // View-distance constant buffers are now allocated per-frame from the dynamic
    // ring pool (see OnStartWorldRendering); no dedicated ID3D11Buffers needed.
    PerObjectMaterialInfoPooledBuffer = std::make_unique<ConstantBufferPool>();
    PerObjectMaterialInfoPooledBuffer->Initialize( GetDevice().Get(), 4 * 1024 * 1024, "PerObjectMaterialInfoPooledBuffer" );

    DynamicConstantBufferPool = std::make_unique<ConstantBufferPool>();
    DynamicConstantBufferPool->Initialize( GetDevice().Get(), 4 * 1024 * 1024, "DynamicConstantBufferPool" );
    // Load reflectioncube

    if ( S_OK != CreateDDSTextureFromFile(
        GetDevice().Get(), L"system\\GD3D11\\Textures\\reflect_cube.dds",
        nullptr,
        ReflectionCube.GetAddressOf() ) )
        Logging::Wrn( "Failed to load file: system\\GD3D11\\Textures\\reflect_cube.dds" );

    // Init quad buffers
    ExVertexStruct vx[6];
    ZeroMemory( vx, sizeof( vx ) );

    const float scale = 1.0f;
    vx[0].Position = float3( -scale * 0.5f, -scale * 0.5f, 0.0f );
    vx[1].Position = float3( scale * 0.5f, -scale * 0.5f, 0.0f );
    vx[2].Position = float3( -scale * 0.5f, scale * 0.5f, 0.0f );

    vx[0].TexCoord = float2( 0, 0 );
    vx[1].TexCoord = float2( 1, 0 );
    vx[2].TexCoord = float2( 0, 1 );

    vx[0].Color = 0xFFFFFFFF;
    vx[1].Color = 0xFFFFFFFF;
    vx[2].Color = 0xFFFFFFFF;

    vx[3].Position = float3( scale * 0.5f, -scale * 0.5f, 0.0f );
    vx[4].Position = float3( scale * 0.5f, scale * 0.5f, 0.0f );
    vx[5].Position = float3( -scale * 0.5f, scale * 0.5f, 0.0f );

    vx[3].TexCoord = float2( 1, 0 );
    vx[4].TexCoord = float2( 1, 1 );
    vx[5].TexCoord = float2( 0, 1 );

    vx[3].Color = 0xFFFFFFFF;
    vx[4].Color = 0xFFFFFFFF;
    vx[5].Color = 0xFFFFFFFF;

    CreateVertexBuffer( QuadVertexBuffer );
    QuadVertexBuffer->Init( vx, 6 * sizeof( ExVertexStruct ),
        D3D11VertexBuffer::EBindFlags::B_VERTEXBUFFER,
        D3D11VertexBuffer::EUsageFlags::U_IMMUTABLE );

    VERTEX_INDEX indices[] = { 0, 1, 2, 3, 4, 5 };
    CreateVertexBuffer( QuadIndexBuffer );
    QuadIndexBuffer->Init( indices, sizeof( indices ),
        D3D11VertexBuffer::EBindFlags::B_INDEXBUFFER,
        D3D11VertexBuffer::EUsageFlags::U_IMMUTABLE );

    // Create shadow map manager
    ShadowMaps = std::make_unique<D3D11ShadowMap>();
    int initialShadowSize = Engine::GAPI->GetRendererState().RendererSettings.ShadowMapSize;
    ShadowMaps->Init( Device, Context, initialShadowSize );

    // Select active scene renderer based on setting
    SelectActiveRenderer();

    SteamOverlay::Init();

    Effects->LoadRainResources();

    return XR_SUCCESS;
}

void D3D11GraphicsEngine::SelectActiveRenderer() {
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    auto mode = settings.RendererMode;
    if ( mode == GothicRendererSettings::RM_ForwardPlus ) {
        ActiveSceneRenderer = ForwardPlusRenderer.get();
        settings.EnableTiledLighting = true;
    } else {
        ActiveSceneRenderer = DeferredRenderer.get();
    }
}

/** Called when the game created its window */
XRESULT D3D11GraphicsEngine::SetWindow( HWND hWnd ) {
    if ( !m_OutputWindow ) {
        Logging::Inf( "Creating swapchain" );
        CommonSetWindow( hWnd );

        INT2 res = Resolution;

#ifdef BUILD_SPACER
        RECT r;
        GetClientRect( hWnd, &r );

        res.x = r.right;
        res.y = r.bottom;
#else
        // The player's choice; OnResize clamps what actually gets used to the window's monitor.
        SetPreferredResolution( res );
#endif
        if ( res.x != 0 && res.y != 0 ) OnResize( res );
    }

    return XR_SUCCESS;
}

/** Reset BackBuffer */
void D3D11GraphicsEngine::OnResetBackBuffer() {
    auto res = GetResolution();
    UpscaledHDRBuffer.reset();   // same format as the scene; UpdateOptionalTargets recreates it
    const UINT bind = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE
        | (Device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ? D3D11_BIND_UNORDERED_ACCESS : 0);
    HDRBackBuffer = std::make_unique<RenderToTextureBuffer>( GetDevice().Get(), res.x, res.y, GetBackBufferFormat(), nullptr, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 1, 1, bind );
    SetDebugName( HDRBackBuffer->GetShaderResView().Get(), "Backbuffer->ShaderResourceView" );
    SetDebugName( HDRBackBuffer->GetRenderTargetView().Get(), "Backbuffer->RenderTargetView" );

    // Ping-pong partner for the HDR scene: identical desc, so SwapHDRBackBuffer() can hand either one to
    // every consumer. Lets a scene-in/scene-out pass render into the partner instead of copying aside.
    HDRBackBufferSwap = std::make_unique<RenderToTextureBuffer>( GetDevice().Get(), res.x, res.y, GetBackBufferFormat(), nullptr, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 1, 1, bind );
    if ( !HDRBackBufferSwap->GetTexture() ) {
        // Drop the half-built object rather than hand out null views; every ping-pong site then copies.
        Logging::Wrn( "Could not create the HDR ping-pong buffer - scene-in/scene-out passes will copy instead." );
        HDRBackBufferSwap.reset();
        return;
    }
    SetDebugName( HDRBackBufferSwap->GetShaderResView().Get(), "BackbufferSwap->ShaderResourceView" );
    SetDebugName( HDRBackBufferSwap->GetRenderTargetView().Get(), "BackbufferSwap->RenderTargetView" );
}

/** Makes the ping-pong partner the scene target. Consumers resolve HDRBackBuffer at call time, so only
    the render graph's imported handle needs telling. */
void D3D11GraphicsEngine::SwapHDRBackBuffer() {
    if ( !HDRBackBufferSwap ) return;

    // The OM binding has to follow the swap, or the next draw lands in the buffer nobody reads any more.
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> boundRTV;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> boundDSV;
    GetContext()->OMGetRenderTargets( 1, boundRTV.GetAddressOf(), boundDSV.GetAddressOf() );
    const bool sceneWasBound = boundRTV.Get() == HDRBackBuffer->GetRenderTargetView().Get();

    HDRBackBuffer.swap( HDRBackBufferSwap );
    if ( m_ActiveGraph ) m_ActiveGraph->UpdateImportedResource( m_BackBufferHandle, HDRBackBuffer.get() );

    if ( sceneWasBound ) {
        GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(), boundDSV.Get() );
    }
}

/** Get BackBuffer Format */
DXGI_FORMAT D3D11GraphicsEngine::GetBackBufferFormat() {
    return Engine::GAPI->GetRendererState().RendererSettings.GetUseCompressedBackBuffer() ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
}

/** Get Window Mode */
int D3D11GraphicsEngine::GetWindowMode() {
    if ( SwapChain.Get() ) {
        BOOL isFullscreen = 0;
        if ( SwapChain.Get() ) SwapChain->GetFullscreenState( &isFullscreen, nullptr );

        if ( isFullscreen ) {
            return WINDOW_MODE_FULLSCREEN_EXCLUSIVE;
        }
    }

    if ( m_swapchainflip ) {
        if ( m_lowlatency ) {
            return WINDOW_MODE_FULLSCREEN_LOWLATENCY;
        } else {
            return WINDOW_MODE_FULLSCREEN_BORDERLESS;
        }
    }
    return WINDOW_MODE_WINDOWED;
}

/** (Re-)creates MSAAColorBuffer/MSAADepthStencilBuffer for the Forward+ renderer, or releases them
    when MSAA is off / Deferred is active. Validates the requested sample count against the device's
    actual multisample support for both the depth and HDR back-buffer formats, clamping down (with a
    log warning) if unsupported. */
void D3D11GraphicsEngine::RecreateMSAABuffers( INT2 resolution ) {
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;

    int requestedSamples = settings.MSAASamples;
    bool wantMSAA = settings.RendererMode == GothicRendererSettings::E_RendererMode::RM_ForwardPlus
        && requestedSamples > 1;

    if ( !wantMSAA ) {
        MSAAColorBuffer.reset();
        MSAADepthStencilBuffer.reset();
        return;
    }

    // Pre-filter against CheckMultisampleQualityLevels (query the concrete depth view format,
    // D32_FLOAT, rather than the typeless resource format, since typeless formats can report
    // unreliable multisample support on some drivers), then fall through each candidate sample
    // count and attempt the actual allocation — some drivers report a sample count as supported
    // via the query but still reject it at texture-creation time, so the real creation result is
    // the authoritative check.
    const DXGI_FORMAT colorFormat = GetBackBufferFormat();
    const DXGI_FORMAT depthFormat = DXGI_FORMAT_R32_TYPELESS;
    const DXGI_FORMAT depthQueryFormat = DXGI_FORMAT_D32_FLOAT;

    for ( int samples = requestedSamples; samples > 1; samples /= 2 ) {
        UINT colorQualityLevels = 0;
        UINT depthQualityLevels = 0;
        GetDevice()->CheckMultisampleQualityLevels( colorFormat, samples, &colorQualityLevels );
        GetDevice()->CheckMultisampleQualityLevels( depthQueryFormat, samples, &depthQualityLevels );

        if ( colorQualityLevels == 0 || depthQualityLevels == 0 )
            continue;

        HRESULT colorResult = S_OK;
        auto colorBuffer = std::make_unique<RenderToTextureBuffer>(
            GetDevice().Get(), resolution.x, resolution.y, colorFormat, &colorResult, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN,
            1, 1, D3D11_BIND_RENDER_TARGET, static_cast<UINT>( samples ), 0 );

        HRESULT depthResult = S_OK;
        auto depthBuffer = std::make_unique<RenderToDepthStencilBuffer>(
            GetDevice().Get(), resolution.x, resolution.y, depthFormat, &depthResult,
            DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, 1, static_cast<UINT>( samples ), 0 );

        if ( FAILED( colorResult ) || !colorBuffer->GetRenderTargetView()
            || FAILED( depthResult ) || !depthBuffer->GetDepthStencilView() ) {
            continue;
        }

        if ( samples != requestedSamples ) {
            Logging::Wrn( "MSAA x{} isn't supported by this device/format combination; falling back to x{}", requestedSamples, samples );
            settings.MSAASamples = samples;
        }

        MSAAColorBuffer = std::move( colorBuffer );
        SetDebugName( MSAAColorBuffer->GetTexture().Get(), "MSAAColorBuffer->TEX" );
        SetDebugName( MSAAColorBuffer->GetRenderTargetView().Get(), "MSAAColorBuffer->RTV" );

        MSAADepthStencilBuffer = std::move( depthBuffer );
        return;
    }

    // Nothing worked, not even 2x — disable MSAA entirely.
    Logging::Wrn( "MSAA isn't supported by this device/format combination; disabling it." );
    settings.MSAASamples = 1;
    MSAAColorBuffer.reset();
    MSAADepthStencilBuffer.reset();
}

XRESULT D3D11GraphicsEngine::RecreateBuffers() {
    INT2 bbres = GetBackbufferResolution();

    static INT2 lastRoundedTextureResolution{};

    auto resolutionScalePct = Engine::GAPI->GetRendererState().RendererSettings.ResolutionScalePercent;
    if ( resolutionScalePct != 100 ) {
        resolutionScalePct = std::clamp( resolutionScalePct, 25, 200 );
        Engine::GAPI->GetRendererState().RendererSettings.ResolutionScalePercent = resolutionScalePct;

        float scale = static_cast<float>(resolutionScalePct) / 100.0f;

        m_scaledResolution = INT2{
            static_cast<INT>(static_cast<float>(bbres.x) * scale),
            static_cast<INT>(static_cast<float>(bbres.y) * scale)
        };
    } else {
        m_scaledResolution = bbres;
    }

    auto roundedTextureResolution = GetResolution( );
    if ( DepthStencilBuffer 
        && lastRoundedTextureResolution == roundedTextureResolution ) {
        // same resolution, just adjusting the viewport
        // if DepthStencilBuffer is missing, we're likely changing display mode.
        // thus continue with the work.
        return XR_SUCCESS;
    }
    lastRoundedTextureResolution = roundedTextureResolution;
    m_WorldImageReady = false;
    
    // Create PFX-Renderer
    if ( !PfxRenderer ) PfxRenderer = std::make_unique<D3D11PfxRenderer>();

    PfxRenderer->OnResize( roundedTextureResolution );
    
    // Adjust DefaultSampler with negative LOD bias for upscaling
    CreateAndBindDefaultSampler();
    
    // Recreate DepthStencilBuffer
    DepthStencilBuffer = std::make_unique<RenderToDepthStencilBuffer>(
        GetDevice().Get(), roundedTextureResolution.x, roundedTextureResolution.y, DXGI_FORMAT_R32_TYPELESS, nullptr,
        DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT );

    DepthStencilBufferCopy = std::make_unique<RenderToTextureBuffer>(
        GetDevice().Get(), roundedTextureResolution.x, roundedTextureResolution.y, DXGI_FORMAT_R32_TYPELESS, nullptr,
        DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT );

    RecreateMSAABuffers( roundedTextureResolution );

    // UpdateOptionalTargets creates them again at the new size if the settings read them.
    VelocityBuffer.reset();
    UpscaledHDRBuffer.reset();

    OnResetBackBuffer();

    // actual native-resolution backbuffer for UI and copy operations !!
    Backbuffer = std::make_unique<RenderToTextureBuffer>( GetDevice().Get(), Resolution.x, Resolution.y, DXGI_FORMAT_ENGINE_DEFAULT, nullptr, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 1, 1,
    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE );

    m_SwapchainDepthStencilBuffer = std::make_unique<RenderToDepthStencilBuffer>(
        GetDevice().Get(), Resolution.x, Resolution.y, DXGI_FORMAT_R32_TYPELESS, nullptr,
        DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT );

    SetDebugName( Backbuffer->GetTexture().Get(), "Backbuffer->TEX" );
    SetDebugName( Backbuffer->GetShaderResView().Get(), "Backbuffer->SRV" );
    SetDebugName( Backbuffer->GetRenderTargetView().Get(), "Backbuffer->RTV" );

    int s = std::min<int>( std::max<int>( Engine::GAPI->GetRendererState().RendererSettings.ShadowMapSize, 512 ), 8192 );
    if ( !ShadowMaps ) {
        ShadowMaps = std::make_unique<D3D11ShadowMap>();
        ShadowMaps->Init( Device, Context, s );
    } else {
        ShadowMaps->Resize( s );
    }
    
    return XR_SUCCESS;
}

/** Full-resolution targets that only some settings read. Called at the start of a world frame. */
void D3D11GraphicsEngine::UpdateOptionalTargets() {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    const bool temporal = settings.AntiAliasingMode == GothicRendererSettings::AA_TAA
        || settings.AntiAliasingMode == GothicRendererSettings::AA_FSR;

    if ( !temporal && !settings.DebugSettings.TAA.DisplayVelocity ) {
        VelocityBuffer.reset();
    } else if ( !VelocityBuffer ) {
        const INT2 size = GetResolution();
        VelocityBuffer = std::make_unique<RenderToTextureBuffer>( GetDevice().Get(), size.x, size.y, DXGI_FORMAT_R16G16_FLOAT );
        SetDebugName( VelocityBuffer->GetTexture().Get(), "VelocityBuffer->TEX" );
        SetDebugName( VelocityBuffer->GetShaderResView().Get(), "VelocityBuffer->SRV" );
        SetDebugName( VelocityBuffer->GetRenderTargetView().Get(), "VelocityBuffer->RTV" );
    }

    // Native-resolution HDR (pre-tonemap) buffer the upscaler writes; post-processing B (DoF, bloom, tonemap) runs on
    // it. Needs a UAV for the FSR output and the bloom/DoF compute passes on FL11+.
    if ( settings.ResolutionScalePercent == 100 && settings.AntiAliasingMode != GothicRendererSettings::AA_FSR ) {
        UpscaledHDRBuffer.reset();
        m_WorldImageUpscaled = false;
    } else if ( !UpscaledHDRBuffer ) {
        const INT2 size = GetBackbufferResolution();
        UpscaledHDRBuffer = std::make_unique<RenderToTextureBuffer>( GetDevice().Get(), size.x, size.y, GetBackBufferFormat(), nullptr, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 1, 1,
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (Device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ? D3D11_BIND_UNORDERED_ACCESS : 0) );
        SetDebugName( UpscaledHDRBuffer->GetTexture().Get(), "UpscaledHDRBuffer->TEX" );
    }
}

/** Called on window resize/resolution change */
XRESULT D3D11GraphicsEngine::OnResize( INT2 newSize ) {
    HRESULT hr;
#ifndef BUILD_SPACER
    // Never bigger than the monitor the window is on (a 4K ini on a 1080p monitor, the window moved to a
    // smaller monitor). Exclusive fullscreen picks its own display mode, so the desktop size doesn't apply.
    if ( !IsExclusiveFullscreen() ) {
        const INT2 clamped = ClampToOutputMonitor( newSize );
        if ( clamped != newSize ) {
            Logging::Wrn( "D3D11GraphicsEngine::OnResize: requested {}x{} exceeds the monitor's resolution — using {}x{}.",
                newSize.x, newSize.y, clamped.x, clamped.y );
            newSize = clamped;
        }
    }
#endif
    if ( memcmp( &Resolution, &newSize, sizeof( newSize ) ) == 0 && SwapChain.Get() )
        return XR_SUCCESS;  // Don't resize if we don't have to

    Resolution = newSize;
    m_NewResolution = newSize;

    INT2 bbres = GetBackbufferResolution();

    // TODO: Also always set/reset if player changes from Gothics UI, as settings a resolution from gothics settings breaks this.
    zCView::SetWindowMode(
        Resolution.x,
        Resolution.y,
        32 );

    zCView::SetVirtualMode(
        static_cast<int>(Resolution.x),
        static_cast<int>(Resolution.y),
        32 );

    POINT virtualSize = { 8192, 8192 };
    zCViewDraw::GetScreen().SetVirtualSize( virtualSize );

#ifndef BUILD_SPACER
    BOOL isFullscreen = 0;
    if ( SwapChain.Get() ) LE( SwapChain->GetFullscreenState( &isFullscreen, nullptr ) );

    if ( isFullscreen ) {
        DXGI_MODE_DESC newMode = {};
        newMode.Width = newSize.x;
        newMode.Height = newSize.y;
        newMode.RefreshRate.Numerator = CachedRefreshRate.Numerator;
        newMode.RefreshRate.Denominator = CachedRefreshRate.Denominator;
        newMode.Format = DXGI_FORMAT_ENGINE_SWAPCHAIN ;
        SwapChain->ResizeTarget( &newMode );

        RECT monitorRect = {};
        GetOutputMonitorRects( monitorRect );
        SetWindowPos( m_OutputWindow, nullptr, monitorRect.left, monitorRect.top,
            monitorRect.right - monitorRect.left, monitorRect.bottom - monitorRect.top,
            IsOutputWindowRevealed() ? SWP_SHOWWINDOW : SWP_NOACTIVATE );
    } else if ( Engine::GAPI->GetRendererState().RendererSettings.StretchWindow ) {
        // Fullscreen borderless: cover the window's monitor, the swapchain stretches onto it.
        PlaceOutputWindow( bbres, true );
    } else {
        // Windowed: a client area of exactly the backbuffer size (borderless when that is the whole monitor).
        const INT2 monitorSize = GetOutputMonitorSize();
        PlaceOutputWindow( bbres, bbres.x >= monitorSize.x && bbres.y >= monitorSize.y );
    }
#endif

    // Release all referenced buffer resources before we can resize the swapchain. Needed!
    BackbufferRTV.Reset();
    DepthStencilBuffer.reset();

    UINT scflags = m_flipWithTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

    static UINT lastSwapchainFlags = scflags;

    if ( !SwapChain.Get() ) {
        // Defensive: only reached on first creation in practice (SwapChain is resized in place
        // afterwards, never recreated), but guards against a future re-create path leaking the
        // previous swapchain's waitable handle. Must NOT run on the plain ResizeBuffers path below -
        // that keeps the same handle alive across resizes as long as the waitable flag doesn't change.
        if ( frameLatencyWaitableObject ) {
            CloseHandle( frameLatencyWaitableObject );
            frameLatencyWaitableObject = nullptr;
        }

        static std::map<DXGI_SWAP_EFFECT, std::string> swapEffectMap = {
            {DXGI_SWAP_EFFECT::DXGI_SWAP_EFFECT_DISCARD, "DXGI_SWAP_EFFECT_DISCARD"},
            {DXGI_SWAP_EFFECT::DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, "DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL"},
            {DXGI_SWAP_EFFECT::DXGI_SWAP_EFFECT_FLIP_DISCARD, "DXGI_SWAP_EFFECT_FLIP_DISCARD"},
        };

        m_swapchainflip = Engine::GAPI->GetRendererState().RendererSettings.DisplayFlip;
        if ( m_swapchainflip ) {
            // Re-assert borderless style bits only — keep the window's current position/size,
            // which was already established by the resize logic above in this same call.
            RECT currentRect = {};
            GetWindowRect( m_OutputWindow, &currentRect );
            ApplyWindowStyle( WindowModes::WINDOW_MODE_FULLSCREEN_BORDERLESS, currentRect );
        }

        DXGI_SWAP_CHAIN_DESC1 scd = {};
        DXGI_SWAP_EFFECT swapEffect = DXGI_SWAP_EFFECT::DXGI_SWAP_EFFECT_DISCARD;
        if ( m_swapchainflip ) {
            Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
            if ( SUCCEEDED( DXGIFactory2.As( &factory5 ) ) ) {
                BOOL allowTearing = FALSE;
                if ( factory5.Get() && SUCCEEDED( factory5->CheckFeatureSupport( DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof( allowTearing ) ) ) ) {
                    m_flipWithTearing = allowTearing != 0;
                }
            }

            Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
            if ( SUCCEEDED( DXGIFactory2.As( &factory4 ) ) ) {
                swapEffect = DXGI_SWAP_EFFECT::DXGI_SWAP_EFFECT_FLIP_DISCARD;
            } else {
                swapEffect = DXGI_SWAP_EFFECT::DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            }
        }

        Logging::Inf( "SwapChain Mode: {}", swapEffectMap.at( swapEffect ) );
        if ( m_swapchainflip ) {
            Logging::Inf( "SwapChain: DXGI_FEATURE_PRESENT_ALLOW_TEARING = {}", (m_flipWithTearing ? "Enabled" : "Disabled") );
        }

        Logging::Inf( "Creating new swapchain! (Format: {} )", static_cast<int>( DXGI_FORMAT_ENGINE_SWAPCHAIN ) );

        if ( m_swapchainflip ) {
            scd.BufferCount = 2;
            if ( m_flipWithTearing ) scflags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        } else {
            scd.BufferCount = 1;
        }

        Microsoft::WRL::ComPtr<IDXGIDevice3> pDXGIDevice3;
        m_lowlatency = Engine::GAPI->GetRendererState().RendererSettings.LowLatency;
        if ( FAILED( Device.As( &pDXGIDevice3 ) ) // DXGI 1.3 required
            || swapEffect == DXGI_SWAP_EFFECT::DXGI_SWAP_EFFECT_DISCARD ) { // Doesn't work with fullscreen exclusive on D3D11
            Logging::Wrn( "DXGI 1.3 not supported! HR: {:x}", static_cast<uint32_t>( hr ) );

            m_lowlatency = false;
        }

        if ( m_lowlatency ) {
            scflags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        }

        lastSwapchainFlags = scflags;
        scd.SwapEffect = swapEffect;
        scd.Flags = scflags;
        scd.Format = DXGI_FORMAT_ENGINE_SWAPCHAIN ;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
        scd.SampleDesc.Count = 1;
        scd.SampleDesc.Quality = 0;
        scd.Height = bbres.y;
        scd.Width = bbres.x;

        hr = DXGIFactory2->CreateSwapChainForHwnd( GetDevice().Get(), m_OutputWindow, &scd, nullptr, nullptr, SwapChain.GetAddressOf() );
        if ( FAILED( hr ) ) {
            Logging::Err( "Failed to create Swapchain! Program will now exit! HR: {:x}", static_cast<uint32_t>( hr ) );
            exit( 0 );
        }

        if ( m_swapchainflip ) {
            LE( DXGIFactory2->MakeWindowAssociation( m_OutputWindow, DXGI_MWA_NO_WINDOW_CHANGES ) );
        } else {
            // Perform fullscreen transition
            // According to microsoft guide it is the best practice
            // because the swapchain is created in accordance to desktop resolution
            // and we can have different resolution in fullscreen exclusive
            bool windowed = Engine::GAPI->HasCommandlineParameter( "ZWINDOW" ) ||
                Engine::GAPI->GetIntParamFromConfig( "zStartupWindowed" );
            if ( !windowed ) {
                DXGI_MODE_DESC newMode = {};
                newMode.Width = newSize.x;
                newMode.Height = newSize.y;
                newMode.RefreshRate.Numerator = CachedRefreshRate.Numerator;
                newMode.RefreshRate.Denominator = CachedRefreshRate.Denominator;
                newMode.Format = DXGI_FORMAT_ENGINE_SWAPCHAIN ;
                SwapChain->ResizeTarget( &newMode );
                // Exclusive fullscreen needs a visible window to take over the output.
                RevealOutputWindow();
                SwapChain->SetFullscreenState( true, nullptr );
            }
        }

        // Need to init AntTweakBar now that we have a working swapchain
        // XLE( Engine::AntTweakBar->Init() );

        Engine::ImGuiHandle->Init( m_OutputWindow, GetDevice(), GetContext() );

        wrl::ComPtr<IDXGISwapChain2> swapChain2;
        if ( m_lowlatency && SUCCEEDED( SwapChain.As( &swapChain2 ) ) ) {
            frameLatencyWaitableObject = swapChain2->GetFrameLatencyWaitableObject();
            ZoneScopedN( "OnResize::frameLatencyWaitableObject" );
            WaitForSingleObjectEx( frameLatencyWaitableObject, INFINITE, true );
        }
    } else {
        Logging::Inf( "Resizing swapchain  (Format: DXGI_FORMAT_SWAPCHAIN )" );
        hr =SwapChain->ResizeBuffers( 0, bbres.x, bbres.y, DXGI_FORMAT_ENGINE_SWAPCHAIN , lastSwapchainFlags );
        if ( FAILED( hr ) ) {
            Logging::Err( "Failed to resize swapchain! HRESULT: {:x}", static_cast<uint32_t>( hr ) );
            return XR_FAILED;
        }
    }

    // Successfully resized swapchain, re-get buffers
    wrl::ComPtr<ID3D11Texture2D> backbuffer;
    m_HDR = Engine::GAPI->GetRendererState().RendererSettings.HDR_Monitor;
    UpdateColorSpace_SwapChain();
    SwapChain->GetBuffer( 0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backbuffer.GetAddressOf()) );

    // Recreate RenderTargetView
    LE( GetDevice()->CreateRenderTargetView( backbuffer.Get(), nullptr, BackbufferRTV.GetAddressOf() ) );
    
    RecreateBuffers();

    // Bind our newly created resources
    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(),
        DepthStencilBuffer->GetDepthStencilView().Get() );

    // Set the viewport
    SetViewport( ViewportInfo( 0, 0, m_scaledResolution.x, m_scaledResolution.y ) );

    // Engine::AntTweakBar->OnResize( newSize );
    Engine::ImGuiHandle->OnResize( newSize );

    return XR_SUCCESS;
}

void D3D11GraphicsEngine::WaitForTransientPoolFence( Microsoft::WRL::ComPtr<ID3D11Query>& fence, bool& fencePending ) {
    if ( !fencePending ) {
        return; // never used yet - nothing the GPU could still be reading
    }

    BOOL signaled = FALSE;
    while ( GetContext()->GetData( fence.Get(), &signaled, sizeof( signaled ), 0 ) != S_OK ) {
        Sleep( 0 ); // yield until the GPU catches up to the frame that last used this slot
    }

    fencePending = false;
}

void D3D11GraphicsEngine::BeginFrameTransientBufferPools() {
    for ( FrameIndirectBufferPool* pool : { &m_MainWorldIndirectPool, &m_ShadowWorldIndirectPool } ) {
        pool->FrameIndex = (pool->FrameIndex + 1) % kTransientPoolFrameCount;
        auto& slot = pool->Slots[pool->FrameIndex];
        WaitForTransientPoolFence( slot.Fence, slot.FencePending );
        slot.Offset = 0;
    }

    for ( FrameInstancingBufferPool* pool : { &m_MainVobInstancingPool, &m_ShadowVobInstancingPool,
        &m_MainNodeAttachmentInstancingPool, &m_ShadowNodeAttachmentInstancingPool, &m_UIVertexPool } ) {
        pool->FrameIndex = (pool->FrameIndex + 1) % kTransientPoolFrameCount;
        auto& slot = pool->Slots[pool->FrameIndex];
        WaitForTransientPoolFence( slot.Fence, slot.FencePending );
        slot.Offset = 0;
    }

    PerObjectMaterialInfoPooledBuffer->BeginFrame();
    DynamicConstantBufferPool->BeginFrame();
}

void D3D11GraphicsEngine::EndFrameTransientBufferPools() {
    D3D11_QUERY_DESC queryDesc = {};
    queryDesc.Query = D3D11_QUERY_EVENT;

    for ( FrameIndirectBufferPool* pool : { &m_MainWorldIndirectPool, &m_ShadowWorldIndirectPool } ) {
        auto& slot = pool->Slots[pool->FrameIndex];
        if ( !slot.Buffer ) {
            continue; // this slot was never allocated from - nothing to fence
        }
        if ( !slot.Fence ) {
            GetDevice()->CreateQuery( &queryDesc, &slot.Fence );
        }
        GetContext()->End( slot.Fence.Get() );
        slot.FencePending = true;
    }

    for ( FrameInstancingBufferPool* pool : { &m_MainVobInstancingPool, &m_ShadowVobInstancingPool,
        &m_MainNodeAttachmentInstancingPool, &m_ShadowNodeAttachmentInstancingPool, &m_UIVertexPool } ) {
        auto& slot = pool->Slots[pool->FrameIndex];
        if ( !slot.Buffer ) {
            continue;
        }
        if ( !slot.Fence ) {
            GetDevice()->CreateQuery( &queryDesc, &slot.Fence );
        }
        GetContext()->End( slot.Fence.Get() );
        slot.FencePending = true;
    }
}

D3D11GraphicsEngine::FrameIndirectAllocation D3D11GraphicsEngine::AcquireFrameIndirectAllocation( FrameIndirectBufferPool& pool,
    const void* initData,
    unsigned int sizeInBytes,
    const char* debugName ) {
    if ( sizeInBytes == 0 ) {
        return {};
    }

    auto& slot = pool.Slots[pool.FrameIndex];

    // Grow with headroom (1.5x) so a one-off large frame doesn't force a resize every frame after.
    const uint32_t requiredCapacity = slot.Offset + sizeInBytes;
    if ( !slot.Buffer || slot.Capacity < requiredCapacity ) {
        const uint32_t newCapacity = std::max<uint32_t>( requiredCapacity + requiredCapacity / 2, 4 * 1024 * 1024 );
        auto newBuffer = std::make_unique<D3D11IndirectBuffer>();
        if ( newBuffer->Init( nullptr, newCapacity,
            D3D11IndirectBuffer::B_INDEXBUFFER,
            D3D11IndirectBuffer::U_DYNAMIC,
            D3D11IndirectBuffer::CA_WRITE,
            (debugName ? debugName : "") + std::to_string(pool.FrameIndex) ) != XR_SUCCESS ) {
            return {};
        }

        if ( Engine::GAPI->GetRendererState().RendererSettings.EnableDebugLog ) {
            Logging::Inf( "(Re-)created frame indirect ring buffer: {}{} ({} bytes)",
                (debugName ? debugName : "<unnamed>"), pool.FrameIndex, newCapacity );
        }

        slot.Buffer = std::move( newBuffer );
        slot.Capacity = newCapacity;
    }

    void* mappedData;
    UINT mappedSize;
    if ( slot.Buffer->Map( D3D11IndirectBuffer::M_WRITE_NO_OVERWRITE, &mappedData, &mappedSize ) != XR_SUCCESS ) {
        return {};
    }
    memcpy( static_cast<uint8_t*>(mappedData) + slot.Offset, initData, sizeInBytes );
    slot.Buffer->Unmap();

    FrameIndirectAllocation alloc;
    alloc.Buffer = slot.Buffer.get();
    alloc.OffsetInBytes = slot.Offset;

    // 4-byte alignment is enough for D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS offsets.
    slot.Offset = (slot.Offset + sizeInBytes + 3) & ~3u;

    return alloc;
}

D3D11GraphicsEngine::FrameInstancingAllocation D3D11GraphicsEngine::AcquireFrameInstancingAllocation( FrameInstancingBufferPool& pool,
    unsigned int sizeInBytes,
    const char* debugName ) {
    if ( sizeInBytes == 0 ) {
        return {};
    }

    auto& slot = pool.Slots[pool.FrameIndex];

    const uint32_t requiredCapacity = slot.Offset + sizeInBytes;
    if ( !slot.Buffer || slot.Capacity < requiredCapacity ) {
        const uint32_t newCapacity = std::max<uint32_t>( requiredCapacity + requiredCapacity / 2, 4 * 1024 * 1024 );
        auto newBuffer = std::make_unique<D3D11VertexBuffer>();
        if ( newBuffer->Init( nullptr, newCapacity,
            D3D11VertexBuffer::B_VERTEXBUFFER,
            D3D11VertexBuffer::U_DYNAMIC,
            D3D11VertexBuffer::CA_WRITE,
            (debugName ? debugName : "FrameInstancingBuffer") + std::to_string(pool.FrameIndex) ) != XR_SUCCESS ) {
            return {};
        }

        if ( Engine::GAPI->GetRendererState().RendererSettings.EnableDebugLog ) {
            Logging::Inf( "(Re-)created frame instancing ring buffer: {}{} ({} bytes)",
                (debugName ? debugName : "FrameInstancingBuffer"), pool.FrameIndex, newCapacity );
        }

        slot.Buffer = std::move( newBuffer );
        slot.Capacity = newCapacity;
    }

    FrameInstancingAllocation alloc;
    alloc.Buffer = slot.Buffer.get();
    alloc.OffsetInBytes = slot.Offset;

    // Keep sub-allocations 16-byte aligned (VobInstanceInfo is a multiple of 16 bytes).
    slot.Offset = (slot.Offset + sizeInBytes + 15) & ~15u;

    return alloc;
}
static const char* beginFrameEventName = "Frame";

/** Called when the game wants to render a new frame */
XRESULT D3D11GraphicsEngine::OnBeginFrame() {
    m_FrameOpen = true;
    ExpireWorldImage();
    auto& rendererState = Engine::GAPI->GetRendererState();
    static WindowModes lastWindowMode = ImGuiShim::InterpretWindowMode(rendererState.RendererSettings);
    WindowModes currentWindowMode = (WindowModes)rendererState.RendererSettings.ChangeWindowPreset;

    static int s_oldResolutionScalePercent = rendererState.RendererSettings.ResolutionScalePercent;
    static int s_oldMSAASamples = rendererState.RendererSettings.MSAASamples;
    static GothicRendererSettings::E_RendererMode s_oldRendererModeForMSAA = rendererState.RendererSettings.RendererMode;
    static DXGI_FORMAT s_oldBackBufferFormat = GetBackBufferFormat();
    static int s_oldAnisotropicFiltering = rendererState.RendererSettings.AnisotropicFiltering;

    rendererState.RendererInfo.RenderStage = STAGE_DRAW_UNKNOWN;
    BeginFrameTransientBufferPools();
    ResetMaterialFx();

    DrawMultiIndexedInstancedIndirect = rendererState.RendererSettings.DebugSettings.FeatureSet.UseMDI
        ? ResolvedDrawMultiIndexedInstancedIndirect
        : Stub_DrawMultiIndexedInstancedIndirect;

    // Retargets m_NewResolution when the window moved to another monitor (and re-acquires input after activation).
    UpdateOutputWindow( m_NewResolution );

    if (m_NewResolution != Resolution) {
        OnResize(m_NewResolution);
    } else if ( currentWindowMode && lastWindowMode != currentWindowMode) {
        // only allow changing to display-flip modes, prevent change from flip to exclusive and vice versa
        if ( rendererState.RendererSettings.DisplayFlip && currentWindowMode == WindowModes::WINDOW_MODE_FULLSCREEN_EXCLUSIVE ) {
            lastWindowMode = currentWindowMode;
            // do nothing, prevent change
            // user will have to restart game to switch from flip to exclusive fullscreen
        } else if ( !rendererState.RendererSettings.DisplayFlip && currentWindowMode != WindowModes::WINDOW_MODE_FULLSCREEN_EXCLUSIVE ) {
            lastWindowMode = currentWindowMode;
            // do nothing, prevent change
            // user will have to restart game to switch from exclusive to flip
        } else {
            ApplyWindowMode( rendererState.RendererSettings );

            lastWindowMode = currentWindowMode;
            auto oldResolution = Resolution;
            Resolution = INT2( 0, 0 ); // force resize
            OnResize( oldResolution );
        }
    } else if ( rendererState.RendererSettings.ResolutionScalePercent != s_oldResolutionScalePercent ) {
        RecreateBuffers();
        s_oldResolutionScalePercent = rendererState.RendererSettings.ResolutionScalePercent;
    } else if ( rendererState.RendererSettings.MSAASamples != s_oldMSAASamples
        || rendererState.RendererSettings.RendererMode != s_oldRendererModeForMSAA ) {
        // MSAA buffers depend on both the sample count and the active renderer (Deferred never gets them)
        RecreateMSAABuffers( GetResolution() );
        s_oldMSAASamples = rendererState.RendererSettings.MSAASamples;
        s_oldRendererModeForMSAA = rendererState.RendererSettings.RendererMode;
    }

    if ( rendererState.RendererSettings.AnisotropicFiltering != s_oldAnisotropicFiltering ) {
        s_oldAnisotropicFiltering = rendererState.RendererSettings.AnisotropicFiltering;
        CreateAndBindDefaultSampler();
    }

    // TAA overrides CompressBackBuffer, so an AA-mode change can switch the scene format.
    if ( GetBackBufferFormat() != s_oldBackBufferFormat ) {
        s_oldBackBufferFormat = GetBackBufferFormat();
        RecreateBuffers();
        // The gradient dither (SCENE_COLOR_R11G11B10) and the shadow tap counts follow the AA mode; the old
        // variants still draw correctly, so the frame never waits for the compiler.
        ShaderManager->ReloadShadersInBackground();
    }

    // Lets alpha-tested pixel shaders know whether to sharpen their alpha test into a per-pixel
    // coverage value (for the MSAA alpha-to-coverage blend mode) instead of a hard binary clip.
    rendererState.GraphicsState.SetGraphicsSwitch( GSWITCH_MSAA_ALPHATOCOVERAGE, MSAAColorBuffer != nullptr );

#ifdef BUILD_SPACER_NET
    rendererState.RendererSettings.EnableInactiveFpsLock = false;
#endif //  BUILD_SPACERNET

    if ( !g_MainLoopFramePacingInstalled ) {
        WaitForFrameLatencyWaitable();
        FrameLimiterBeginFrame();
        FrameMarkStart( beginFrameEventName );
    }
    PausedFrameLimiterBeginFrame();

    SteamOverlay::Update();
#ifdef BUILD_1_12F
    // Some shitty workaround for weird hidden window bug that happen on d3d11 renderer
    if ( IsOutputWindowRevealed() && !(GetWindowLongA( m_OutputWindow, GWL_STYLE ) & WS_VISIBLE) ) {
        ShowWindow( m_OutputWindow, SW_SHOW );
    }
#endif

    // Manage deferred texture loads here
    // We don't need counting loaded mip maps because
    // gothic unlocks all mip maps only when loading is successful
    // this means we can't have half-loaded textures
    Engine::GAPI->EnterResourceCriticalSection();

    auto& stagingTextures = Engine::GAPI->GetStagingTextures();
    for ( DeferredMipUpload& upload : stagingTextures ) {
        GetContext()->CopySubresourceRegion( upload.Destination.Get(), upload.Mip, 0, 0, 0, upload.Staging.Get(), 0, nullptr );
    }
        // Both resources are ref-counted by the queue itself, so clearing it releases them - including the
        // destinations of textures that got cached out again while their upload was still in flight.
    stagingTextures.clear();

    auto& mipMaps = Engine::GAPI->GetMipMapGeneration();
    for ( GfxTexture* texture : mipMaps ) {
        texture->GenerateMipMaps();
    }
    mipMaps.clear();

    Engine::GAPI->SetFrameProcessedTexturesReady();
    Engine::GAPI->LeaveResourceCriticalSection();
    TextureMipCache::OnBeginFrame();

    // Notify the shader manager
    ShaderManager->OnFrameStart();

    // The save screen's backdrop, which also covers the previous frame's 2D UI
    if ( IsWorldDrawSkipped() ) ResolveWorldImage( false );

    // Disable culling for ui rendering(Sprite from LeGo needs it since it use CCW instead of CW order)
    SetDefaultStates();
    rendererState.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    rendererState.RasterizerState.SetDirty();
    UpdateRenderStates();
    GetContext()->PSSetSamplers( 0, 1, ClampSamplerState.GetAddressOf() );

    // Bind the backbuffer, as otherwise Gothic can't render its initial menu UI

    SetViewport( ViewportInfo( 0, 0, GetBackbufferResolution() ) );
    GetContext()->OMSetRenderTargets( 1, Backbuffer->GetRenderTargetView().GetAddressOf(), nullptr);

    // Reset Render States for HUD
    Engine::GAPI->ResetRenderStates();

    SetActivePixelShader( PShaderID::PS_Simple );
    SetActiveVertexShader( VShaderID::VS_Ex );

    // PS_Simple also serves Gothic's UI/FF draws. The CB pool rotates three buffers, so a slot left
    // bound from an earlier frame still reads a valid (possibly enabled) fog mode - clear it here.
    BindTransparencyFog( ETransparencyFog::Off );

    if ( rendererState.RendererSettings.AllowNormalmaps ) {
        Resolved_DiffuseNormalmappedFxMap = PShaderID::PS_DiffuseNormalmappedFxMap;
        Resolved_DiffuseNormalmappedAlphatestFxMap = PShaderID::PS_DiffuseNormalmappedAlphaTestFxMap;
        Resolved_DiffuseNormalmapped = PShaderID::PS_DiffuseNormalmapped;
        Resolved_DiffuseNormalmappedAlphatest = PShaderID::PS_DiffuseNormalmappedAlphaTest;
    } else {
        const bool isRaining = Engine::GAPI->GetSceneWetness() > 1e-6;
        Resolved_DiffuseNormalmappedFxMap = isRaining ? PShaderID::PS_DiffuseNormalmappedFxMap : PShaderID::PS_Diffuse;
        Resolved_DiffuseNormalmappedAlphatestFxMap = isRaining ? PShaderID::PS_DiffuseNormalmappedAlphaTestFxMap : PShaderID::PS_DiffuseAlphaTest;
        Resolved_DiffuseNormalmapped = isRaining ? PShaderID::PS_DiffuseNormalmapped : PShaderID::PS_Diffuse;
        Resolved_DiffuseNormalmappedAlphatest = isRaining ? PShaderID::PS_DiffuseNormalmappedAlphaTest : PShaderID::PS_DiffuseAlphaTest;
    }

    return XR_SUCCESS;
}

/** Called when the game ended it's frame */
XRESULT D3D11GraphicsEngine::OnEndFrame() {
    auto& renderInfo = Engine::GAPI->GetRendererState().RendererInfo;
    renderInfo.RenderStage = STAGE_DRAW_PRESENT;
    FlushUI2D();
    Present();
    m_FrameOpen = false;

    RenderedVobs.clear();
    GetPfxRenderer()->OnEndFrame();
    Engine::GAPI->ResetVobFrameStats();
    EndFrameTransientBufferPools();
    PerObjectMaterialInfoPooledBuffer->EndFrame();
    DynamicConstantBufferPool->EndFrame();

    if ( !g_MainLoopFramePacingInstalled ) {
        FrameMarkEnd( beginFrameEventName );
        FrameLimiterEndFrame();
    }
    PausedFrameLimiterEndFrame();
    Engine::GAPI->OnEndFrame();
    return XR_SUCCESS;
}

/** Called when the game wants to clear the bound rendertarget */
XRESULT D3D11GraphicsEngine::Clear( const float4& color ) {
    const Microsoft::WRL::ComPtr<ID3D11DeviceContext1>& context = GetContext();
    context->ClearDepthStencilView( DepthStencilBuffer->GetDepthStencilView().Get(), D3D11_CLEAR_DEPTH, 0, 0 );
    context->ClearDepthStencilView( m_SwapchainDepthStencilBuffer->GetDepthStencilView().Get(), D3D11_CLEAR_DEPTH, 0, 0 );

    const float clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
    context->ClearRenderTargetView( HDRBackBuffer->GetRenderTargetView().Get(), clearColor );
    context->ClearRenderTargetView( Backbuffer->GetRenderTargetView().Get(), clearColor );
    
    return XR_SUCCESS;
}

/** Fetches a list of available display modes */
XRESULT D3D11GraphicsEngine::FetchDisplayModeList() {
#pragma warning(push)
#pragma warning(disable: 6320)
    // First try to get display resolutions through DXGI
    // if it for some reason fails get resolutions through WinApi
    __try {
        XRESULT result = FetchDisplayModeListDXGI();
        if ( result == XR_FAILED || m_CachedDisplayModes.size() <= 1 ) {
            m_CachedDisplayModes.clear();
            result = FetchDisplayModeListWindows();
        }
        return result;
    } __except ( EXCEPTION_EXECUTE_HANDLER ) {
        return FetchDisplayModeListWindows();
    }
#pragma warning(pop)
}

XRESULT D3D11GraphicsEngine::FetchDisplayModeListDXGI() {
    if ( !DXGIAdapter2 ) {
        m_CachedDisplayModes.emplace_back( Resolution.x, Resolution.y );
        return XR_FAILED;
    }

    Microsoft::WRL::ComPtr<IDXGIOutput> output11;
    Microsoft::WRL::ComPtr<IDXGIOutput1> output;

    DXGIAdapter2->EnumOutputs( 0, output11.GetAddressOf() );
    HRESULT hr = output11.As( &output );
    if ( !output.Get() || FAILED( hr ) ) {
        m_CachedDisplayModes.emplace_back( Resolution.x, Resolution.y );
        return XR_FAILED;
    }

    UINT numModes = 0;
    hr = output->GetDisplayModeList1( DXGI_FORMAT_ENGINE_SWAPCHAIN , 0, &numModes, nullptr );
    if ( FAILED( hr ) || numModes == 0 ) {
        m_CachedDisplayModes.emplace_back( Resolution.x, Resolution.y );
        return XR_FAILED;
    }

    std::unique_ptr<DXGI_MODE_DESC1[]> displayModes = std::make_unique<DXGI_MODE_DESC1[]>( numModes );
    hr = output->GetDisplayModeList1( DXGI_FORMAT_ENGINE_SWAPCHAIN , 0, &numModes, displayModes.get() );
    if ( FAILED( hr ) ) {
        m_CachedDisplayModes.emplace_back( Resolution.x, Resolution.y );
        return XR_FAILED;
    }

    DEVMODEA devMode = {};
    devMode.dmSize = sizeof( DEVMODEA );
    DWORD currentRefreshRate = 0;
    if ( EnumDisplaySettingsA( nullptr, ENUM_CURRENT_SETTINGS, &devMode ) ) {
        currentRefreshRate = devMode.dmDisplayFrequency;
    }

    m_CachedDisplayModes.reserve( numModes );
    for ( UINT i = 0; i < numModes; i++ ) 	{
        DXGI_MODE_DESC1& displayMode = displayModes[i];
        if ( static_cast<UINT>(Resolution.x) == displayMode.Width && static_cast<UINT>(Resolution.y) == displayMode.Height ) {
            DWORD displayRefreshRate = static_cast<DWORD>(displayMode.RefreshRate.Numerator / displayMode.RefreshRate.Denominator);
            if ( currentRefreshRate >= (displayRefreshRate - 2) && currentRefreshRate <= (displayRefreshRate + 2) ) {
                CachedRefreshRate.Numerator = displayMode.RefreshRate.Numerator;
                CachedRefreshRate.Denominator = displayMode.RefreshRate.Denominator;
            }
        }

        if ( displayMode.Width >= 800 && displayMode.Height >= 600 ) {
            DisplayModeInfo info( static_cast<int>(displayMode.Width), static_cast<int>(displayMode.Height) );
            auto it = std::find_if( m_CachedDisplayModes.begin(), m_CachedDisplayModes.end(),
                [&info]( DisplayModeInfo& a ) { return (a.Width == info.Width && a.Height == info.Height); } );
            if ( it == m_CachedDisplayModes.end() ) {
                m_CachedDisplayModes.push_back( info );
            }
        }
    }
    m_CachedDisplayModes.shrink_to_fit();
    return XR_SUCCESS;
}

XRESULT D3D11GraphicsEngine::FetchDisplayModeListWindows() {
    for ( DWORD i = 0;; ++i ) {
        DEVMODEA devmode = {};
        devmode.dmSize = sizeof( DEVMODEA );
        devmode.dmDriverExtra = 0;
        if ( !EnumDisplaySettingsA( nullptr, i, &devmode ) || (devmode.dmFields & DM_BITSPERPEL) != DM_BITSPERPEL )
            break;

        if ( devmode.dmBitsPerPel < 24 )
            continue;

        if ( devmode.dmPelsWidth >= 800 && devmode.dmPelsHeight >= 600 ) {
            DisplayModeInfo info( static_cast<int>(devmode.dmPelsWidth), static_cast<int>(devmode.dmPelsHeight) );
            auto it = std::find_if( m_CachedDisplayModes.begin(), m_CachedDisplayModes.end(),
                [&info]( DisplayModeInfo& a ) { return (a.Width == info.Width && a.Height == info.Height); } );
            if ( it == m_CachedDisplayModes.end() ) {
                m_CachedDisplayModes.push_back( info );
            }
        }
    }
    return XR_SUCCESS;
}

/** Returns a list of available display modes */
XRESULT
D3D11GraphicsEngine::GetDisplayModeList( std::vector<DisplayModeInfo>* modeList,
    bool includeSuperSampling ) {
    return AppendCachedDisplayModes( modeList, includeSuperSampling );
}

void RenderVelocity(D3D11GraphicsEngine* engine,
    const GothicRendererSettings& settings,
    const ComPtr<ID3D11RenderTargetView>& rtv)
{
    auto ps = engine->GetShaderManager().GetPShader(PShaderID::PS_PFX_VelocityDebug);
    
    VelocityDebugConstantBuffer cb = {};
    cb.Amplification = 100;

    ps->UpdateBuffer("VelocityDebugCB", &cb, sizeof(cb));
    ps->Apply();
    
    engine->GetPfxRenderer()->CopyTextureToRTV(
        !settings.DebugSettings.TAA.DepthMotionVectors
                ? engine->GetVelocityBuffer()->GetShaderResView()
                : engine->GetPfxRenderer()->GetTAAEffect() 
                    ? engine->GetPfxRenderer()->GetTAAEffect()->GetVelocityBufferSRV()
                    : nullptr, 
            rtv, 
            engine->GetBackbufferResolution(),
            /* useCustomPS: */ true);
}

/** Presents the current frame to the screen */
void D3D11GraphicsEngine::LogDebugLayerMessages() {
    if ( !DebugInfoQueue ) return;
    static std::vector<uint8_t> buffer;   // main thread only; grows to the largest message once
    const UINT64 count = DebugInfoQueue->GetNumStoredMessages();
    for ( UINT64 i = 0; i < count; ++i ) {
        SIZE_T size = 0;
        if ( FAILED( DebugInfoQueue->GetMessage( i, nullptr, &size ) ) || size == 0 ) continue;
        if ( buffer.size() < size ) buffer.resize( size );
        auto* message = reinterpret_cast<D3D11_MESSAGE*>( buffer.data() );
        if ( SUCCEEDED( DebugInfoQueue->GetMessage( i, message, &size ) ) && message->pDescription ) {
            Logging::Err( "D3D11 debug layer (#{}): {}", static_cast<int>( message->ID ), message->pDescription );
        }
    }
    DebugInfoQueue->ClearStoredMessages();
}

XRESULT D3D11GraphicsEngine::Present() {
    ZoneScoped;
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;

    SetViewport( ViewportInfo( 0, 0, GetBackbufferResolution() ) );

    SetDefaultStates();
    UpdateRenderStates();
    {
        auto _ = RecordGraphicsEvent( GE_NAME( "Blit onto Swapchain" ) );

        SetActivePixelShader( PShaderID::PS_PFX_GammaCorrectInv );

        ActivePS->Apply();

        // apply gamma and brightness at the end of processing the image
        GammaCorrectConstantBuffer gcb;
        gcb.G_Gamma = Engine::GAPI->GetGammaValue();
        gcb.G_Brightness = Engine::GAPI->GetBrightnessValue();

        ActivePS->UpdateBuffer("GammaCorrectConstantBuffer", &gcb, sizeof(gcb));

        PfxRenderer->CopyTextureToRTV( Backbuffer->GetShaderResView(), BackbufferRTV, {}, true );
        
        static int show_velocity = 0;
        if (settings.DebugSettings.TAA.DisplayVelocity && VelocityBuffer) {
            RenderVelocity(this, settings, BackbufferRTV);
        } else if (show_velocity == 2 && GetPfxRenderer()->GetTAAEffect()) {
            GetPfxRenderer()->CopyTextureToRTV(
                GetPfxRenderer()->GetTAAEffect()->GetVelocityBufferSRV(),
                BackbufferRTV, GetBackbufferResolution());
        }
        
        GetContext()->OMSetRenderTargets( 1, BackbufferRTV.GetAddressOf(), nullptr );
    }

    // Engine::AntTweakBar->Draw();

    if ( Engine::ImGuiHandle ) {
        SetDefaultStates();
        UpdateRenderStates();
        
        if ( Engine::ImGuiHandle && Engine::ImGuiHandle->Initiated ) {
            Engine::ImGuiHandle->RenderLoop();
        }
    }

    // Restore the depth buffer from the copy
    GetContext()->CopyResource( DepthStencilBuffer->GetTexture().Get(), DepthStencilBufferCopy->GetTexture().Get() );

    // Don't allow presenting from different thread than mainthread
    // shouldn't happen but who knows
    if ( Engine::GAPI->GetMainThreadID() != GetCurrentThreadId() ) {
        GetContext()->Flush();
        PresentPending = false;
        return XR_SUCCESS;
    }

    bool vsync = settings.EnableVSync;
    if ( settings.BinkVideoRunning || Engine::GAPI->IsInSavingLoadingState() ) {
        vsync = false;
    }

    HRESULT hr;
    if ( m_flipWithTearing ) {
        hr = SwapChain->Present( vsync ? 1 : 0, vsync ? 0 : DXGI_PRESENT_ALLOW_TEARING );
    } else {
        hr = SwapChain->Present( vsync ? 1 : 0, 0 );
    }

    LogDebugLayerMessages();

    if ( SUCCEEDED( hr ) ) {
        // The first presented frame shows the (until now hidden) window.
        OnOutputPresented();
    }

    if ( hr == DXGI_ERROR_DEVICE_REMOVED ) {
        switch ( GetDevice()->GetDeviceRemovedReason() ) {
        case DXGI_ERROR_DEVICE_HUNG:
            Logging::ErrBox( "Device Removed! (DXGI_ERROR_DEVICE_HUNG)" );
            exit( 0 );
            break;

        case DXGI_ERROR_DEVICE_REMOVED:
            Logging::ErrBox( "Device Removed! (DXGI_ERROR_DEVICE_REMOVED)" );
            exit( 0 );
            break;

        case DXGI_ERROR_DEVICE_RESET:
            Logging::ErrBox( "Device Removed! (DXGI_ERROR_DEVICE_RESET)" );
            exit( 0 );
            break;

        case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
            Logging::ErrBox( "Device Removed! (DXGI_ERROR_DRIVER_INTERNAL_ERROR)" );
            exit( 0 );
            break;

        case DXGI_ERROR_INVALID_CALL:
            Logging::ErrBox( "Device Removed! (DXGI_ERROR_INVALID_CALL)" );
            exit( 0 );
            break;

        case S_OK:
            Logging::Inf( "Device removed, but we're fine!" );
            break;

        default:
            Logging::WrnBox( "Device Removed! (Unknown reason)" );
        }
    }

    PresentPending = false;
    
    TracyD3D11Collect( s_tracyD3D11Ctx );

    return XR_SUCCESS;
}

/** Called to set the current viewport */
XRESULT D3D11GraphicsEngine::SetViewport( const ViewportInfo& viewportInfo ) {
    // Set the viewport
    D3D11_VIEWPORT viewport = {};

    viewport.TopLeftX = static_cast<float>(viewportInfo.TopLeftX);
    viewport.TopLeftY = static_cast<float>(viewportInfo.TopLeftY);
    viewport.Width = static_cast<float>(viewportInfo.Width);
    viewport.Height = static_cast<float>(viewportInfo.Height);
    viewport.MinDepth = viewportInfo.MinZ;
    viewport.MaxDepth = viewportInfo.MaxZ;

    GetContext()->RSSetViewports( 1, &viewport );

    return XR_SUCCESS;
}

/** Draws a vertexbuffer, non-indexed */
XRESULT D3D11GraphicsEngine::DrawVertexBuffer( GfxVertexBuffer* vbGfx, unsigned int numVertices, unsigned int stride ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
#ifdef RECORD_LAST_DRAWCALL
    g_LastDrawCall.Type = DrawcallInfo::VB;
    g_LastDrawCall.NumElements = numVertices;
    g_LastDrawCall.BaseVertexLocation = 0;
    g_LastDrawCall.BaseIndexLocation = 0;
    if ( !g_LastDrawCall.Check() ) return XR_SUCCESS;
#endif

    UINT offset = 0;
    UINT uStride = stride;
    Context->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

    // Draw the mesh
    Context->Draw( numVertices, 0 );

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
        numVertices / 3;

    return XR_SUCCESS;
}

XRESULT D3D11GraphicsEngine::DrawVertexBufferIndexed( GfxVertexBuffer* vbGfx,
    GfxVertexBuffer* ibGfx,
    unsigned int numIndices,
    unsigned int indexOffset ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
    D3D11VertexBuffer* ib = D3D11VertexBuffer::From( ibGfx );
#ifdef RECORD_LAST_DRAWCALL
    g_LastDrawCall.Type = DrawcallInfo::VB_IX;
    g_LastDrawCall.NumElements = numIndices;
    g_LastDrawCall.BaseVertexLocation = 0;
    g_LastDrawCall.BaseIndexLocation = indexOffset;
    if ( !g_LastDrawCall.Check() ) return XR_SUCCESS;
#endif

    if ( vb ) {
        UINT offset = 0;
        UINT uStride = sizeof( ExVertexStruct );
        Context->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

        Context->IASetIndexBuffer( ib->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );
    }

    if ( numIndices ) {
        // Draw the mesh
        Context->DrawIndexed( numIndices, indexOffset, 0 );

        Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
            numIndices / 3;
    }
    return XR_SUCCESS;
}

XRESULT D3D11GraphicsEngine::DrawVertexBufferIndexedUINT(
    GfxVertexBuffer* vbGfx, GfxVertexBuffer* ibGfx, unsigned int numIndices,
    unsigned int indexOffset ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
    D3D11VertexBuffer* ib = D3D11VertexBuffer::From( ibGfx );
#ifdef RECORD_LAST_DRAWCALL
    g_LastDrawCall.Type = DrawcallInfo::VB_IX_UINT;
    g_LastDrawCall.NumElements = numIndices;
    g_LastDrawCall.BaseVertexLocation = 0;
    g_LastDrawCall.BaseIndexLocation = indexOffset;
    if ( !g_LastDrawCall.Check() ) return XR_SUCCESS;
#endif

    if ( vb ) {
        UINT offset = 0;
        UINT uStride = sizeof( ExVertexStruct );
        Context->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );
        Context->IASetIndexBuffer( ib->GetVertexBuffer().Get(), DXGI_FORMAT_R32_UINT, 0 );
    }

    if ( numIndices ) {
        // Draw the mesh
        Context->DrawIndexed( numIndices, indexOffset, 0 );

        Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
            numIndices / 3;
    }

    return XR_SUCCESS;
}

void D3D11GraphicsEngine::BindWrappedWorldMeshPacked( MeshInfo* wrappedWorldMesh ) {
    UINT stride = sizeof( ExVertexStructGPU );
    UINT offset = 0;
    Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( wrappedWorldMesh->GetMeshVertexBuffer() )->GetVertexBuffer().GetAddressOf(), &stride, &offset );
    Context->IASetIndexBuffer( D3D11VertexBuffer::From( wrappedWorldMesh->GetMeshIndexBuffer() )->GetVertexBuffer().Get(), DXGI_FORMAT_R32_UINT, 0 );
}

XRESULT D3D11GraphicsEngine::DrawDynamicVertexBufferIndexed(std::vector<ExVertexStruct>& vertices,
    GfxVertexBuffer* ib, unsigned int numIndices, unsigned int indexOffset)
{
    const size_t requiredSize = std::max(vertices.size(), size_t(200)) * sizeof( ExVertexStruct );
    if ( !DynamicVertexBuffer || DynamicVertexBuffer->GetSizeInBytes() < requiredSize ) {
        DynamicVertexBuffer.reset( new D3D11VertexBuffer );
        DynamicVertexBuffer->Init(nullptr, requiredSize,
                D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_DYNAMIC,
                D3D11VertexBuffer::CA_WRITE );
    }
    DynamicVertexBuffer->UpdateBuffer( vertices.data(), vertices.size() * sizeof( ExVertexStruct ) );

    return DrawVertexBufferIndexed( DynamicVertexBuffer.get(), ib, numIndices, indexOffset );
}

/** Draws a vertexbuffer, instanced */
XRESULT D3D11GraphicsEngine::DrawVertexBufferInstanced(
    GfxVertexBuffer* vbGfx, unsigned int numVertices,
    unsigned int numInstances, unsigned int stride ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
#ifdef RECORD_LAST_DRAWCALL
    g_LastDrawCall.Type = DrawcallInfo::VB;
    g_LastDrawCall.NumElements = numVertices;
    g_LastDrawCall.BaseVertexLocation = 0;
    g_LastDrawCall.BaseIndexLocation = 0;
    if ( !g_LastDrawCall.Check() ) return XR_SUCCESS;
#endif

    UINT offset = 0;
    UINT uStride = stride;
    Context->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

    // Draw the mesh
    Context->DrawInstanced( numVertices, numInstances, 0, 0 );

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
        numVertices / 3;

    return XR_SUCCESS;
}

XRESULT D3D11GraphicsEngine::DrawVertexBufferInstancedIndexed(
    GfxVertexBuffer* vbGfx, GfxVertexBuffer* ibGfx,
    unsigned int numIndices, unsigned int numInstances,
    unsigned int indexOffset ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
    D3D11VertexBuffer* ib = D3D11VertexBuffer::From( ibGfx );
#ifdef RECORD_LAST_DRAWCALL
    g_LastDrawCall.Type = DrawcallInfo::VB_IX;
    g_LastDrawCall.NumElements = numIndices;
    g_LastDrawCall.BaseVertexLocation = 0;
    g_LastDrawCall.BaseIndexLocation = indexOffset;
    if ( !g_LastDrawCall.Check() ) return XR_SUCCESS;
#endif

    if ( vb ) {
        UINT offset = 0;
        UINT uStride = sizeof( ExVertexStruct );
        Context->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

        Context->IASetIndexBuffer( ib->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );
    }

    if ( numIndices ) {
        // Draw the mesh
        Context->DrawIndexedInstanced( numIndices, numInstances, indexOffset, 0, 0 );

        Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
            numIndices / 3;
    }
    return XR_SUCCESS;
}

XRESULT D3D11GraphicsEngine::DrawVertexBufferInstancedIndexedUINT(
    GfxVertexBuffer* vbGfx, GfxVertexBuffer* ibGfx, unsigned int numIndices,
    unsigned int numInstances, unsigned int indexOffset ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
    D3D11VertexBuffer* ib = D3D11VertexBuffer::From( ibGfx );
#ifdef RECORD_LAST_DRAWCALL
    g_LastDrawCall.Type = DrawcallInfo::VB_IX_UINT;
    g_LastDrawCall.NumElements = numIndices;
    g_LastDrawCall.BaseVertexLocation = 0;
    g_LastDrawCall.BaseIndexLocation = indexOffset;
    if ( !g_LastDrawCall.Check() ) return XR_SUCCESS;
#endif

    if ( vb ) {
        UINT offset = 0;
        UINT uStride = sizeof( ExVertexStruct );
        Context->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );
        Context->IASetIndexBuffer( ib->GetVertexBuffer().Get(), DXGI_FORMAT_R32_UINT, 0 );
    }

    if ( numIndices ) {
        // Draw the mesh
        Context->DrawIndexedInstanced( numIndices, numInstances, indexOffset, 0, 0 );

        Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
            numIndices / 3;
    }

    return XR_SUCCESS;
}

/** Binds viewport information to the given constantbuffer slot */
XRESULT D3D11GraphicsEngine::BindViewportInformation( VShaderID shader,
    int slot ) {
    D3D11_VIEWPORT vp;
    UINT num = 1;
    GetContext()->RSGetViewports( &num, &vp );

    // Update viewport information
    float scale =
        Engine::GAPI->GetRendererState().RendererSettings.GothicUIScale;
    Temp2Float2[0].x = vp.TopLeftX / scale;
    Temp2Float2[0].y = vp.TopLeftY / scale;
    Temp2Float2[1].x = vp.Width / scale;
    Temp2Float2[1].y = vp.Height / scale;

    auto vs = ShaderManager->GetVShader( shader );

    if ( vs ) {
        vs->UpdateBuffer( "Viewport", Temp2Float2, sizeof(float2) * 2 );
    }

    return XR_SUCCESS;
}

/** Draws a screen fade effects */
XRESULT D3D11GraphicsEngine::DrawScreenFade( void* c ) {
    zCCamera* camera = reinterpret_cast<zCCamera*>(c);

    bool ResetStates = false;
    if ( camera->HasCinemaScopeEnabled() ) {
        camera->ResetCinemaScopeEnabled();
        ResetStates = true;

        zColor cinemaScopeColor = camera->GetCinemaScopeColor();

        // Default states
        SetDefaultStates();
        Engine::GAPI->GetRendererState().BlendState.SetAlphaBlending();
        Engine::GAPI->GetRendererState().BlendState.SetDirty();
        Engine::GAPI->GetRendererState().DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_ALWAYS;
        Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = false;
        Engine::GAPI->GetRendererState().DepthState.SetDirty();

        SetActivePixelShader( PShaderID::PS_PFX_CinemaScope );
        ActivePS->Apply();

        SetActiveVertexShader( VShaderID::VS_CinemaScope );
        ActiveVS->Apply();

        ScreenFadeConstantBuffer colorBuffer;
        colorBuffer.GA_Alpha = cinemaScopeColor.bgra.alpha * inv255f;
        colorBuffer.GA_Pad.x = cinemaScopeColor.bgra.r * inv255f;
        colorBuffer.GA_Pad.y = cinemaScopeColor.bgra.g * inv255f;
        colorBuffer.GA_Pad.z = cinemaScopeColor.bgra.b * inv255f;
        ActivePS->UpdateBuffer("AlphaBlendInfo", &colorBuffer, sizeof(colorBuffer));

        UpdateRenderStates();
        D3D11PipelineStateCache::SetPrimitiveTopology( GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        GetContext()->Draw( 12, 0 );
    }

    if ( camera->HasScreenFadeEnabled() ) {
        camera->ResetScreenFadeEnabled();
        ResetStates = true;

        bool haveTexture = true;
        zCMaterial* material = reinterpret_cast<zCMaterial*>(camera->GetPolyMaterial());
        if ( zCTexture* texture = material->GetAniTexture() ) {
            if ( texture->CacheIn( 0.6f ) == zRES_CACHED_IN )
                texture->Bind( 0 );
            else
                goto Continue_ResetState;
        }
        else
            haveTexture = false;

        zColor screenFadeColor = camera->GetScreenFadeColor();

        // Default states
        SetDefaultStates();
        switch ( camera->GetScreenFadeBlendFunc() ) {
            case zRND_ALPHA_FUNC_BLEND:
            case zRND_ALPHA_FUNC_BLEND_TEST:
            case zRND_ALPHA_FUNC_SUB: {
                Engine::GAPI->GetRendererState().BlendState.SetAlphaBlending();
                Engine::GAPI->GetRendererState().BlendState.SetDirty();
                break;
            }
            case zRND_ALPHA_FUNC_ADD: {
                Engine::GAPI->GetRendererState().BlendState.SetAdditiveBlending();
                Engine::GAPI->GetRendererState().BlendState.SetDirty();
                break;
            }
            case zRND_ALPHA_FUNC_MUL: {
                Engine::GAPI->GetRendererState().BlendState.SetModulateBlending();
                Engine::GAPI->GetRendererState().BlendState.SetDirty();
                break;
            }
            case zRND_ALPHA_FUNC_MUL2: {
                Engine::GAPI->GetRendererState().BlendState.SetModulate2Blending();
                Engine::GAPI->GetRendererState().BlendState.SetDirty();
                break;
            }
        }
        Engine::GAPI->GetRendererState().DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_ALWAYS;
        Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = false;
        Engine::GAPI->GetRendererState().DepthState.SetDirty();

        if ( haveTexture )
            SetActivePixelShader( PShaderID::PS_PFX_Alpha_Blend );
        else
            SetActivePixelShader( PShaderID::PS_PFX_CinemaScope );

        ActivePS->Apply();

        SetActiveVertexShader( VShaderID::VS_PFX );
        ActiveVS->Apply();

        ScreenFadeConstantBuffer colorBuffer;
        colorBuffer.GA_Alpha = screenFadeColor.bgra.alpha * inv255f;
        colorBuffer.GA_Pad.x = screenFadeColor.bgra.r * inv255f;
        colorBuffer.GA_Pad.y = screenFadeColor.bgra.g * inv255f;
        colorBuffer.GA_Pad.z = screenFadeColor.bgra.b * inv255f;
        ActivePS->UpdateBuffer("AlphaBlendInfo", &colorBuffer, sizeof(colorBuffer));

        PfxRenderer->DrawFullScreenQuad();
    }

    Continue_ResetState:
    if ( ResetStates ) {
        // Disable culling for ui rendering(Sprite from LeGo needs it since it use CCW instead of CW order)
        SetDefaultStates();
        Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
        Engine::GAPI->GetRendererState().RasterizerState.SetDirty();
        UpdateRenderStates();
    }
    return XR_SUCCESS;
}

/** Draws a vertexarray, non-indexed (HUD, 2D)*/
XRESULT D3D11GraphicsEngine::DrawVertexArray( ExVertexStruct* vertices,
    unsigned int numVertices,
    unsigned int startVertex,
    unsigned int stride ) {
    UpdateRenderStates();
    auto vShader = ActiveVS;
    // ShaderManager->GetVShader("VS_TransformedEx");

    // Bind the FF-Info to the first PS slot
    ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

    SetupVS_ExMeshDrawCall();

    // Fixed-function 2D/UI quads (zCView::Blit via MyDirect3DDevice7::DrawPrimitive, glyph runs,
    // the Bink YUV quad, ...) land here once per draw, often many times a frame at small vertex
    // counts. A per-call WRITE_DISCARD forces the driver to rename the buffer's backing allocation
    // every time; sub-allocating from the fenced instancing-style ring instead lets every map after
    // the first (already fence-waited in BeginFrameTransientBufferPools) use WRITE_NO_OVERWRITE,
    // same as the VOB/node-attachment instancing pools.
    const unsigned int neededBytes = stride * numVertices;
    FrameInstancingAllocation uiAlloc = AcquireFrameInstancingAllocation( m_UIVertexPool, neededBytes, "UIVertexRing" );
    if ( !uiAlloc.Buffer ) {
        return XR_FAILED;
    }

    void* mappedData;
    UINT mappedSize;
    if ( XR_SUCCESS != uiAlloc.Buffer->Map( D3D11VertexBuffer::M_WRITE_NO_OVERWRITE, &mappedData, &mappedSize ) ) {
        return XR_FAILED;
    }
    memcpy( static_cast<byte*>(mappedData) + uiAlloc.OffsetInBytes, vertices, neededBytes );
    uiAlloc.Buffer->Unmap();

    UINT offset = uiAlloc.OffsetInBytes;
    UINT uStride = stride;
    GetContext()->IASetVertexBuffers( 0, 1, uiAlloc.Buffer->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

    // Draw the mesh
    GetContext()->Draw( numVertices, startVertex );

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
        numVertices / 3;

    return XR_SUCCESS;
}

/** Draws a vertexarray, indexed */
XRESULT D3D11GraphicsEngine::DrawIndexedVertexArray( ExVertexStruct* vertices,
    unsigned int numVertices,
    GfxVertexBuffer* ibGfx,
    unsigned int numIndices,
    unsigned int stride ) {
    D3D11VertexBuffer* ib = D3D11VertexBuffer::From( ibGfx );

    UpdateRenderStates();
    auto vShader = ActiveVS;  // ShaderManager->GetVShader("VS_TransformedEx");

    // Bind the FF-Info to the first PS slot
    ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

    SetupVS_ExMeshDrawCall();

    D3D11_BUFFER_DESC desc;
    TempVertexBuffer->GetVertexBuffer()->GetDesc( &desc );

    EnsureTempVertexBufferSize( TempVertexBuffer, stride * numVertices );
    TempVertexBuffer->UpdateBuffer( vertices, stride * numVertices );

    UINT offset = 0;
    UINT uStride = stride;
    ID3D11Buffer* buffers[2] = {
        TempVertexBuffer->GetVertexBuffer().Get(),
        ib->GetVertexBuffer().Get(),
    };
    GetContext()->IASetVertexBuffers( 0, 2, buffers, &uStride, &offset );

    // Draw the mesh
    GetContext()->DrawIndexed( numIndices, 0, 0 );

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
        numVertices / 3;

    return XR_SUCCESS;
}

/** Draws a vertexbuffer, non-indexed, binding the FF-Pipe values */
XRESULT D3D11GraphicsEngine::DrawVertexBufferFF( GfxVertexBuffer* vbGfx,
    unsigned int numVertices,
    unsigned int startVertex,
    unsigned int stride ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
    SetupVS_ExMeshDrawCall();

    // Bind the FF-Info to the first PS slot
    ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

    UINT offset = 0;
    UINT uStride = stride;
    GetContext()->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

    // Draw the mesh
    GetContext()->Draw( numVertices, startVertex );

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
        numVertices / 3;

    return XR_SUCCESS;
}

namespace {
    /** ZenGin's env texture when it is chosen and resident, else nullptr (the cube). */
    ID3D11ShaderResourceView* EnvTextureSrv( bool water ) {
        zCTexture* env = MaterialFx::GetEnvTexture( water );
        if ( !env || env->CacheIn( 0.6f ) != zRES_CACHED_IN || !env->GetSurface() ) return nullptr;
        return GetSrvFromGfx( env->GetSurface()->GetEngineTexture() );
    }

    constexpr UINT kMaterialFxSlot = 12;       // Shaders/MaterialFx.h
    constexpr UINT kDetailTextureSlot = 20;    // PS_Diffuse.hlsl
    constexpr UINT kReflectionCubeSlot = 4;    // PS_Diffuse.hlsl
    constexpr UINT kEnvTextureSlot = 29;       // PS_Diffuse.hlsl, PS_EnvMap.hlsl
    constexpr UINT kMaterialLayerSlot = 24;    // Shaders/include/MaterialLayer.h: t24 layer, t25 mask, t26 layer normal map
}

void D3D11GraphicsEngine::ResetMaterialFx() {
    if ( !m_MaterialFxZeroCB ) {
        const MaterialFxCB zero = {};
        const D3D11_BUFFER_DESC desc = { sizeof( zero ), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        const D3D11_SUBRESOURCE_DATA init = { &zero, 0, 0 };
        if ( FAILED( GetDevice()->CreateBuffer( &desc, &init, m_MaterialFxZeroCB.GetAddressOf() ) ) ) return;
    }
    GetContext()->VSSetConstantBuffers( kMaterialFxSlot, 1, m_MaterialFxZeroCB.GetAddressOf() );
    GetContext()->PSSetConstantBuffers( kMaterialFxSlot, 1, m_MaterialFxZeroCB.GetAddressOf() );
    m_MaterialFxBound = {};
    m_MaterialFxDetailBound = nullptr;
    for ( auto& srv : m_MaterialFxLayerBound ) srv = nullptr;
}

void D3D11GraphicsEngine::BindMaterialFx( zCMaterial* mat, bool objectFx ) {
    MaterialFxCB cb = {};
    float2 offset;
    if ( MaterialFx::GetOffset( mat, offset ) ) cb.TexAniOffset = XMFLOAT2( offset.x, offset.y );
    float4 wave;
    // ZenGin only waves world polygons; objects follow ObjectMaterialWaves
    if ( ( !objectFx || Engine::GAPI->GetRendererState().RendererSettings.ObjectMaterialWaves ) && MaterialFx::GetWave( mat, wave ) ) {
        cb.Wave = wave;
        MaterialFx::GetWaveTimes( cb.WaveTimeMs, cb.WavePrevTimeMs );
    } else if ( m_WaveSourceSRV && MaterialFx::IsWaveBorder( mat )
            && Engine::GAPI->GetRendererState().RendererSettings.WaterWaves != GothicRendererSettings::WATER_WAVES_OFF ) {
        cb.Wave.x = -1.0f;   // Shaders/MaterialFx.h WorldWaveOffset: the vertex's wave source decides
        MaterialFx::GetWaveTimes( cb.WaveTimeMs, cb.WavePrevTimeMs );
    }

    ID3D11ShaderResourceView* detailSrv = nullptr;
    if ( objectFx && mat ) {
        const float strength = MaterialFx::GetEnvStrength( mat );
        const float itemFactor = MaterialFx::GetItemEnvFactor( mat );
        if ( ( strength != 0.0f || itemFactor != 0.0f ) && ReflectionCube ) {
            const float envGlobal = MaterialFx::GetObjectEnvGlobal();
            const bool water = strength < 0.0f || itemFactor < 0.0f;
            cb.EnvAlpha = strength * envGlobal;
            if ( itemFactor != 0.0f ) cb.ItemEnv = XMFLOAT4( itemFactor * envGlobal, Engine::GAPI->GetRoomEnvLight(), 0.0f, 0.0f );
            if ( ID3D11ShaderResourceView* env = EnvTextureSrv( water ) ) {
                cb.EnvSphere = water ? 2.0f : 1.0f;
                GetContext()->PSSetShaderResources( kEnvTextureSlot, 1, &env );
            }
            XMFLOAT4X4 invView;
            Engine::GAPI->GetInverseViewMatrixXM( &invView );
            for ( int r = 0; r < 3; ++r ) cb.ViewToWorld[r] = XMFLOAT4( invView.m[r][0], invView.m[r][1], invView.m[r][2], 0.0f );
        }
        float scale;
        if ( zCTexture* detail = MaterialFx::GetDetailTexture( mat, scale ) ) {
            if ( detail->CacheIn( 0.6f ) == zRES_CACHED_IN && detail->GetSurface() ) {
                detailSrv = GetSrvFromGfx( detail->GetSurface()->GetEngineTexture() );
                if ( detailSrv ) cb.DetailScale = scale;
            }
        }
    }

    // Blend layer (MaterialLayers.h, system\GD3D11\Materials\<material name>.json) on world and object draws alike
    ID3D11ShaderResourceView* layerSrv[3] = {};
    if ( mat && Engine::GAPI->GetRendererState().RendererSettings.MaterialLayers && MaterialLayers::Has( mat ) ) {
        MaterialLayers::Layer layer;
        zCTexture* layerTex = nullptr;
        zCTexture* maskTex = nullptr;
        auto ready = []( zCTexture* t ) { return t && t->CacheIn( 0.6f ) == zRES_CACHED_IN && t->GetSurface(); };
        if ( MaterialLayers::Resolve( mat, layer, layerTex, maskTex ) && ready( layerTex ) && ( !maskTex || ready( maskTex ) ) ) {
            layerSrv[0] = GetSrvFromGfx( layerTex->GetSurface()->GetEngineTexture() );
            if ( maskTex ) layerSrv[1] = GetSrvFromGfx( maskTex->GetSurface()->GetEngineTexture() );
            if ( GfxTexture* nrm = layerTex->GetSurface()->GetNormalmap() ) layerSrv[2] = GetSrvFromGfx( nrm );
            if ( layerSrv[0] && ( !maskTex || layerSrv[1] ) ) {
                cb.LayerParams = XMFLOAT4( layer.UvScale, layer.MaskUvScale, layer.Contrast, static_cast<float>( layer.MaskChannel & 3u ) );
                cb.LayerFlags[0] = 1u;
                cb.LayerFlags[1] = layerSrv[1] ? 1u : 0u;
                cb.LayerFlags[2] = layerSrv[2] ? 1u : 0u;
            } else {
                layerSrv[0] = layerSrv[1] = layerSrv[2] = nullptr;
            }
        }
    }

    if ( memcmp( &cb, &m_MaterialFxBound, sizeof( cb ) ) == 0 && detailSrv == m_MaterialFxDetailBound
        && ( !layerSrv[0] || memcmp( layerSrv, m_MaterialFxLayerBound, sizeof( layerSrv ) ) == 0 ) ) return;
    m_MaterialFxBound = cb;
    m_MaterialFxDetailBound = detailSrv;
    if ( detailSrv ) GetContext()->PSSetShaderResources( kDetailTextureSlot, 1, &detailSrv );
    if ( layerSrv[0] && memcmp( layerSrv, m_MaterialFxLayerBound, sizeof( layerSrv ) ) != 0 )
        GetContext()->PSSetShaderResources( kMaterialLayerSlot, 3, layerSrv );
    if ( layerSrv[0] ) std::memcpy( m_MaterialFxLayerBound, layerSrv, sizeof( layerSrv ) );
    if ( cb.EnvAlpha != 0.0f || cb.ItemEnv.x != 0.0f ) GetContext()->PSSetShaderResources( kReflectionCubeSlot, 1, ReflectionCube.GetAddressOf() );

    const MaterialFxCB zero = {};
    if ( memcmp( &cb, &zero, sizeof( cb ) ) == 0 ) {
        GetContext()->VSSetConstantBuffers( kMaterialFxSlot, 1, m_MaterialFxZeroCB.GetAddressOf() );
        GetContext()->PSSetConstantBuffers( kMaterialFxSlot, 1, m_MaterialFxZeroCB.GetAddressOf() );
        return;
    }
    const ConstantBufferAllocation alloc = AllocateDynamicCB( &cb );
    BindDynamicCBToVertexShader( kMaterialFxSlot, alloc );
    BindDynamicCBToPixelShader( kMaterialFxSlot, alloc );
}

// Need to be able to pass in a texture, otherwise when batch-drawing node attachments, the zCMaterial* AniTexture will be wrong!
bool D3D11GraphicsEngine::BindTextureNRFX(zCMaterial* mat, zCTexture* tex, bool bindShader, bool updateMaterialInfo)
{
    BindMaterialFx( mat, true );
    // Texture still streaming in (async load)? Draw with a solid black placeholder instead of
    // skipping the mesh, so it doesn't flash the clear color while it loads. Shader selection can
    // still use zCTexture metadata (alpha channel, fx/normalmap presence), which is available
    // independent of the GPU upload having completed - only the actual SRVs are swapped out.
    const bool diffuseReady = tex->CacheIn( 0.6f ) == zRES_CACHED_IN;

    ID3D11ShaderResourceView* srvs[3] = {
        diffuseReady ? GetSrvFromGfx( tex->GetSurface()->GetEngineTexture() ) : GetSrvFromGfx( BlackTexture.get() ),
        nullptr,
        nullptr,
    };

    // Select shader
    if ( bindShader ) {
        BindShaderForTexture( tex );
    }

    MaterialInfo* info = nullptr;
    if ( updateMaterialInfo ) {
        info = Engine::GAPI->GetMaterialInfoFrom( mat );
    }

    if ( diffuseReady ) {
        // Bind a default normalmap in case the scene is wet and we currently have none
        if ( GfxTexture* nrm = tex->GetSurface()->GetNormalmap() ) {
            // Modify the strength of that default normalmap for the material info
            srvs[1] = GetSrvFromGfx( nrm );
        } else if ( Engine::GAPI->GetSceneWetness() > 1e-6 ) {
            srvs[1] = DistortionTexture->GetShaderResourceView().Get();
            info = &m_RainMaterialInfo;
        }
    }

    if ( info && GetActivePS() ) {
        if ( !info->IsSame( m_LastMaterialInfo ) ) {
            auto allocation = PerObjectMaterialInfoPooledBuffer->Allocate( &info->buffer, sizeof( info->buffer ) );
            UINT firstConstant = allocation.offsetInBytes / 16;
            UINT numConstants = allocation.sizeInBytes / 16;
            GetContext()->PSSetConstantBuffers1( 2, 1, &allocation.pBuffer, &firstConstant, &numConstants );
            m_LastMaterialInfo = info;
        }
    }

    if ( diffuseReady ) {
        if ( GfxTexture* fxmap = tex->GetSurface()->GetFxMap() ) {
            srvs[2] = GetSrvFromGfx( fxmap );
            fxmap->BindToPixelShader( 2 );
        }
    }

    GetContext()->PSSetShaderResources( 0, 3, srvs );


    return true;
}

/** Sets up texture with normalmap and fxmap for rendering */
bool D3D11GraphicsEngine::BindTextureNRFX( zCMaterial* mat, bool bindShader, bool updateMaterialInfo ) {
    auto tex = mat->GetAniTexture();
    return BindTextureNRFX(mat, tex, bindShader, updateMaterialInfo);
}

XRESULT  D3D11GraphicsEngine::DrawSkeletalVertexNormals( SkeletalVobInfo* vi,
    const XMFLOAT4X4& world,
    const std::span<XMFLOAT4X4> transforms, float4 color, float fatness ) {
    std::shared_ptr<D3D11GShader> gshader = ShaderManager->GetGShader( GShaderID::GS_VertexNormals );
    gshader->Apply();

    SetActiveVertexShader( VShaderID::VS_ExSkeletalVN );
    SetActivePixelShader( PShaderID::PS_Simple );

    BindTransparencyFog( ETransparencyFog::Off );
    BindDynamicCBToPixelShader( 3, InfiniteRangeCB );
    
    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    D3D11PipelineStateCache::SetPrimitiveTopology( GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    VS_ExConstantBuffer_PerInstanceSkeletal cb2;
    cb2.World = world;
    cb2.PI_ModelColor = color;
    cb2.PI_ModelFatness = fatness;

    auto perInstanceBuf = ActiveVS->GetInputIndex( "Matrices_PerInstances" );
    auto boneTransformsSlot = ActiveVS->GetInputIndex( "BoneTransforms" );
    BindDynamicCBToGeometryShader(perInstanceBuf, AllocateDynamicCB(&cb2));

    bool useStructuredBones = !FeatureLevel10Compatibility;
    if ( useStructuredBones ) {
        const std::vector<XMFLOAT4X4> packedCurrent( transforms.begin(), transforms.begin() + std::min<size_t>( transforms.size(), NUM_MAX_BONES ) );
        if ( !UploadStructuredMatrixBuffer( SkeletalBoneTransformsBufferTransient, packedCurrent, "SkeletalBoneTransformsBufferTransient" )
            || !SkeletalBoneTransformsBufferTransient ) {
            useStructuredBones = false;
        } else {
            ActiveVS->BindResource( "BoneTransforms", SkeletalBoneTransformsBufferTransient->GetShaderResourceView().Get() );
            VS_ExConstantBuffer_SkeletalBoneRange range = {};
            range.BoneCount = static_cast<unsigned int>(packedCurrent.size());
            range.UseStructuredBones = 1u;
            ActiveVS->UpdateBuffer("BoneTransformRange", &range, sizeof(range));
        }
    }

    if ( !useStructuredBones ) {
        // Copy bones using legacy cbuffer path.
        BindDynamicCBToGeometryShader(perInstanceBuf, AllocateDynamicCB(&cb2));
        ActiveVS->UpdateBuffer("BoneTransforms", &transforms[0], sizeof( XMFLOAT4X4 ) * std::min<UINT>( transforms.size(), NUM_MAX_BONES ));
    }

    if ( transforms.size() >= NUM_MAX_BONES ) {
        Logging::Wrn( "SkeletalMesh has more than {} bones! ({})Up this limit!", NUM_MAX_BONES, transforms.size() );
    }

    for ( auto const& itm : dynamic_cast<SkeletalMeshVisualInfo*>(vi->VisualInfo)->SkeletalMeshes ) {
        for ( auto& mesh : itm.second ) {
            WhiteTexture->BindToPixelShader( 0 );

            D3D11VertexBuffer* vb = D3D11VertexBuffer::From( mesh->MeshVertexBuffer.get() );
            D3D11VertexBuffer* ib = D3D11VertexBuffer::From( mesh->MeshIndexBuffer.get() );
            unsigned int numIndices = mesh->Indices.size();

            UINT offset = 0;
            UINT uStride = sizeof( ExSkelVertexStruct );
            GetContext()->IASetVertexBuffers( 0, 1, vb->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

            Context->IASetIndexBuffer( ib->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );

            // Draw the mesh
            GetContext()->DrawIndexed( numIndices, 0, 0 );

            Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
                numIndices / 3;
        }
    }

    GetContext()->GSSetShader( nullptr, nullptr, 0 );
    return XR_SUCCESS;
}

/** A pose's bone ranges for VS_ExSkeletal, with the snow on the character: its rest palette and its own weather */
static VS_ExConstantBuffer_SkeletalBoneRange SkeletalBoneRange( const SkeletalVobInfo* vi, const D3D11SkeletalPoseCache::Pose& pose ) {
    VS_ExConstantBuffer_SkeletalBoneRange range = {};
    range.BoneOffset = pose.Offset;
    range.PrevBoneOffset = pose.Offset;
    range.BoneCount = pose.Count;
    range.UseStructuredBones = 1u;
    range.RestOffset = pose.RestOffset;
    range.RestMinY = pose.RestMinY;
    range.RestMaxY = pose.RestMaxY;
    range.ActorWeather = SnowTracks::ActorWeather( vi->VobHandle );
    return range;
}

void D3D11GraphicsEngine::BindSnowResources( bool snowGeometry ) {
    const GothicRendererSettings& settings = Engine::GAPI->GetRendererState().RendererSettings;
    SnowConstantBuffer sn = {};
    sn.SN_Cover = SnowTracks::ShadedCover();
    // The snow is limited by the rain map (no snow under roofs), and the characters' sky exposure is read from it:
    // draw it now if the lighting has not yet
    const bool probes = settings.ActorSnow && !SnowTracks::Probes().empty() && !FeatureLevel10Compatibility;
    if ( ( sn.SN_Cover > 0.0f || probes ) && ShadowMaps && !ShadowMaps->RainShadowmapDrawnThisFrame() ) {
        ShadowMaps->DrawRainShadowmap();
        SetDefaultStates();
        SetViewport( ViewportInfo( 0, 0, GetResolution() ) );
    }
    const bool rainValid = ShadowMaps && ShadowMaps->RainShadowmapDrawnThisFrame();
    XMStoreFloat4x4( &sn.SN_InvView, XMMatrixInverse( nullptr, Engine::GAPI->GetViewMatrixXM() ) );
    const auto& rainCam = Effects->GetRainShadowmapCameraRepl();
    XMStoreFloat4x4( &sn.SN_RainViewProj, XMLoadFloat4x4( &rainCam.ProjectionReplacement ) * XMLoadFloat4x4( &rainCam.ViewReplacement ) );
    XMStoreFloat3( &sn.SN_CamPos, Engine::GAPI->GetCameraPositionXM() );
    sn.SN_RainValid = rainValid ? 1u : 0u;

    // Footprints and actor probes, once per frame before the first pass that reads them (shared planner: SnowTrackMap)
    if ( m_SnowTracksFrame != Engine::GAPI->GetFrameNumber() ) {
        m_SnowTracksFrame = Engine::GAPI->GetFrameNumber();
        const bool wanted = ( settings.GroundSnow && settings.SnowFootprints ) || settings.ActorSnow;
        if ( wanted && !m_SnowTracks ) m_SnowTracks = std::make_unique<D3D11SnowTracks>();
        if ( m_SnowTracks ) {
            m_SnowTracks->Run( *this, settings, rainValid ? Effects->GetRainShadowmap()->GetShaderResView().Get() : nullptr, sn.SN_RainViewProj );
        }
    }
    const D3D11SnowTracks::ShadeConstants prints = m_SnowTracks ? m_SnowTracks->Shading() : D3D11SnowTracks::ShadeConstants{};
    sn.SN_PrintDepth = SnowTrackMap::PrintDepth( sn.SN_Cover, settings.GroundSnowDepth );
    sn.SN_PrintValid = prints.srv && sn.SN_PrintDepth > 0.0f ? 1u : 0u;
    sn.SN_PrintFill = prints.fill;
    sn.SN_PrintOrigin[0] = prints.originTexel[0];
    sn.SN_PrintOrigin[1] = prints.originTexel[1];
    std::copy_n( SnowTracks::HeatSources(), SnowTracks::kMaxHeat, sn.SN_Heat );
    static_assert( sizeof( sn.SN_Heat ) == SnowTracks::kMaxHeat * sizeof( XMFLOAT4 ), "SN_Heat mirrors SnowTracks::kMaxHeat" );

    // Snow as geometry: the field from this frame's rain map and prints, before the G-buffer targets are bound
    if ( snowGeometry && m_SnowShellFrame != Engine::GAPI->GetFrameNumber() ) {
        m_SnowShellFrame = Engine::GAPI->GetFrameNumber();
        if ( settings.SnowGeometry && !m_SnowShell ) m_SnowShell = std::make_unique<D3D11SnowShell>();
        if ( m_SnowShell ) {
            m_SnowShell->Build( *this, settings, sn, rainValid ? Effects->GetRainShadowmap()->GetShaderResView().Get() : nullptr,
                sn.SN_PrintValid ? prints.srv : nullptr );
        }
    } else if ( !snowGeometry && m_SnowShell && m_SnowShellFrame != Engine::GAPI->GetFrameNumber() ) {
        m_SnowShell->Release();   // Forward+: not drawn there
        m_SnowShell.reset();
    }

    ConstantBufferPool* pool = GetConstantBufferPool();
    pool->BindPS( kSnowCbSlot, pool->Allocate( &sn, sizeof( sn ) ) );
    ID3D11ShaderResourceView* srvs[2] = {
        rainValid ? Effects->GetRainShadowmap()->GetShaderResView().Get() : nullptr,
        sn.SN_PrintValid ? prints.srv : nullptr,
    };
    Context->PSSetShaderResources( kSnowRainMapSlot, 2, srvs );
    if ( rainValid && ShadowMaps ) ShadowMaps->BindSampler( Context.Get(), 2 );
}

void D3D11GraphicsEngine::DrawSnowGeometry() {
    if ( m_SnowShell ) m_SnowShell->DrawGBuffer( *this );
}

void D3D11GraphicsEngine::DrawSnowGeometryCaster() {
    if ( m_SnowShell ) m_SnowShell->DrawCaster( *this );
}

void D3D11GraphicsEngine::UnbindSnowResources() {
    ID3D11ShaderResourceView* none[2] = {};
    Context->PSSetShaderResources( kSnowRainMapSlot, 2, none );
}

/** Draws a skeletal mesh */
XRESULT D3D11GraphicsEngine::DrawSkeletalMesh( SkeletalVobInfo* vi,
    const std::span<XMFLOAT4X4> transforms, float4 color, const XMFLOAT4X4& world, float fatness ) {
    if ( GetRenderingStage() == DES_SHADOWMAP_CUBE ) {
        SetActiveVertexShader( VShaderID::VS_ExSkeletalCube );
    } else {
        SetActiveVertexShader( VShaderID::VS_ExSkeletal );
    }


    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    D3D11PipelineStateCache::SetPrimitiveTopology( Context.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    VS_ExConstantBuffer_PerInstanceSkeletal cb2;
    cb2.World = world;
    cb2.PI_ModelColor = color;
    cb2.PI_ModelFatness = fatness;
    // Set PrevWorld for motion vectors (use current world if no previous is available)
    cb2.PrevWorld = vi->HasValidPrevTransforms ? vi->PrevWorldMatrix : world;

    ActiveVS->UpdateBuffer("Matrices_PerInstances", &cb2, sizeof(cb2));

    bool useStructuredBones = !FeatureLevel10Compatibility;
    if ( useStructuredBones ) {
        const D3D11SkeletalPoseCache::Pose pose = m_SkeletalPoses->Acquire( vi, static_cast<zCModel*>( vi->Vob->GetVisual() ) );
        if ( pose.Count == 0 || !m_SkeletalPoses->Flush() ) {
            useStructuredBones = false;
        } else {
            ActiveVS->BindResource( "BoneTransforms", m_SkeletalPoses->GetBonesSRV() );
            ActiveVS->BindResource( "PrevBoneTransforms", m_SkeletalPoses->GetPrevBonesSRV() );

            const VS_ExConstantBuffer_SkeletalBoneRange range = SkeletalBoneRange( vi, pose );
            ActiveVS->UpdateBuffer( "BoneTransformRange", &range, sizeof( range ) );
        }
    }

    if ( !useStructuredBones ) {
        // Copy bones
        auto boneTransformsCb = ActiveVS->GetInputIndex( "BoneTransforms" );
        auto prevBoneTransformsCb = ActiveVS->GetInputIndex( "PrevBoneTransforms" );
        auto boneTransformAllocation = AllocateDynamicCB(&transforms[0], sizeof( XMFLOAT4X4 ) * std::min<UINT>( transforms.size(), NUM_MAX_BONES ));
        BindDynamicCBToVertexShader(boneTransformsCb, boneTransformAllocation);
        
        // Copy previous frame bone transforms for motion vectors (only for main scene rendering, not shadow maps)
        if ( GetRenderingStage() == DES_SHADOWMAP_CUBE ) {
            // Don't bind previous, as we don't use them here yet.
        }
        else if ( GetRenderingStage() != DES_SHADOWMAP ) {
            if (vi->HasValidPrevTransforms && !vi->PrevBoneTransforms.empty()) {
                BindDynamicCBToVertexShader(prevBoneTransformsCb, AllocateDynamicCB(&vi->PrevBoneTransforms[0], sizeof( XMFLOAT4X4 ) * std::min<UINT>( vi->PrevBoneTransforms.size(), NUM_MAX_BONES )));
            } else {
                BindDynamicCBToVertexShader(prevBoneTransformsCb, boneTransformAllocation);
            }
        } else {
            BindDynamicCBToVertexShader(prevBoneTransformsCb, boneTransformAllocation);; // just bind the current bones again
        }
    }

    if ( transforms.size() >= NUM_MAX_BONES ) {
        Logging::Wrn( "SkeletalMesh has more than {} bones! ({})Up this limit!", NUM_MAX_BONES, transforms.size() );
    }

    ActiveVS->Apply();

    if ( RenderingStage != DES_GHOST ) {
        bool cubeShadowPass = (Engine::GAPI->GetRendererState().GraphicsState.FF_GSwitches & GSWITCH_CUBE_SHADOW) != 0;
        if ( cubeShadowPass ) {
            ActivePS = ShaderManager->GetPShader( PShaderID::PS_CubeShadow );
            ActivePS->Apply();
        } else if ( RenderingStage == DES_SHADOWMAP ) {
            // Unbind PixelShader in this case
            D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
            ActivePS = nullptr;
        } else {
            // It is only to indicate that we want pixel shader(to populate gbuffer)
            // the actual shader will be activated before drawing
            ActivePS = ShaderManager->GetPShader( PShaderID::PS_CubeShadow );
        }
    }

    if ( RenderingStage == DES_MAIN ) {
        if ( ActiveHDS ) {
            Context->DSSetShader( nullptr, nullptr, 0 );
            Context->HSSetShader( nullptr, nullptr, 0 );
            ActiveHDS = nullptr;
        }
    }

    for ( auto const& itm : dynamic_cast<SkeletalMeshVisualInfo*>(vi->VisualInfo)->SkeletalMeshes ) {
        BindMaterialFx( itm.first, true );
        if ( zCMaterial* mat = itm.first ) {
            if ( ActivePS && (mat->GetAniTexture()) != nullptr ) {
                if ( !BindTextureNRFX( mat, (RenderingStage != DES_GHOST) ) ) {
                    continue;
                }
            }
        }
        for ( auto& mesh : itm.second ) {

            auto& vb = mesh->MeshVertexBuffer;
            auto& ib = mesh->MeshIndexBuffer;
            unsigned int numIndices = mesh->Indices.size();

            UINT offset = 0;
            UINT uStride = sizeof( ExSkelVertexStruct );
            Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( vb.get() )->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

            Context->IASetIndexBuffer( D3D11VertexBuffer::From( ib.get() )->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );

            // Draw the mesh
            Context->DrawIndexed( numIndices, 0, 0 );

            Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
                numIndices / 3;
        }
    }
    BindMaterialFx( nullptr );

    return XR_SUCCESS;
}

/** Draws a batch of instanced geometry */
XRESULT D3D11GraphicsEngine::DrawInstanced(
    GfxVertexBuffer* vbGfx, GfxVertexBuffer* ibGfx, unsigned int numIndices,
    GfxVertexBuffer* instanceDataGfx, unsigned int instanceDataStride,
    unsigned int numInstances, unsigned int vertexStride,
    unsigned int startInstanceNum, unsigned int indexOffset,
    unsigned int instanceDataByteOffset ) {
    D3D11VertexBuffer* vb = D3D11VertexBuffer::From( vbGfx );
    D3D11VertexBuffer* ib = D3D11VertexBuffer::From( ibGfx );
    D3D11VertexBuffer* instanceData = D3D11VertexBuffer::From( instanceDataGfx );
    // Bind shader and pipeline flags
    UINT offset[] = { 0, instanceDataByteOffset };
    UINT uStride[] = { vertexStride, instanceDataStride };
    ID3D11Buffer* buffers[2] = {
        vb->GetVertexBuffer().Get(),
        instanceData->GetVertexBuffer().Get()
    };
    GetContext()->IASetVertexBuffers( 0, 2, buffers, uStride, offset );

    Context->IASetIndexBuffer( ib->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );

    unsigned int max =
        Engine::GAPI->GetRendererState().RendererSettings.MaxNumFaces * 3;
    numIndices = max != 0 ? (numIndices < max ? numIndices : max) : numIndices;

    // Draw the batch
    GetContext()->DrawIndexedInstanced( numIndices, numInstances, indexOffset, 0,
        startInstanceNum );

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
        (numIndices / 3) * numInstances;

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnVobs++;

    return XR_SUCCESS;
}

void D3D11GraphicsEngine::DrawSkeletalMeshVobs( 
    const std::vector<SkeletalVobInfo*>& vis,
    float distance,
    bool updateState,
    bool drawAttachments ) {
    ZoneScoped;

    // Ensure InfiniteRangeCB is bound. Otherwise AlphaText shader will screw up ;)
    BindDynamicCBToPixelShader( 3, InfiniteRangeCB );

    m_LastMaterialInfo = nullptr;

    //// Skeletal meshes use bone-driven animation that can change between passes.
    //// Skip them during the depth prepass to avoid depth mismatch in the lit pass.
    //if ( GetRenderingStage() == DES_Z_PRE_PASS )
    //    return;

    struct TempVobDrawInfo {
        SkeletalVobInfo* VobInfo;
        zCModel* Model;
        D3D11SkeletalPoseCache::Pose Pose;
        float4 ModelColor;
        float Fatness;
        XMMATRIX World;
        XMFLOAT4X4 PrevWorld;

        TempVobDrawInfo() = default;

        TempVobDrawInfo(
            SkeletalVobInfo* VobInfo,
            zCModel* Model,
            D3D11SkeletalPoseCache::Pose Pose,
            float4 ModelColor,
            float Fatness,
            XMMATRIX World,
            XMFLOAT4X4 PrevWorld
        ) : 
            VobInfo(VobInfo),
            Model( Model),
            Pose( Pose ),
            ModelColor( ModelColor),
            Fatness( Fatness),
            World( World),
            PrevWorld( PrevWorld )
        { }
    };

    static std::vector<TempVobDrawInfo> tempVobList;
    tempVobList.clear();
    
    GothicGraphicsState& graphicsState = Engine::GAPI->GetRendererState().GraphicsState;

    const bool isZPrepass = GetRenderingStage() == DES_Z_PRE_PASS;
    const bool isMainStage = GetRenderingStage() == DES_MAIN;
    const bool isMainReuseStage = isZPrepass || isMainStage;
    bool useStructuredBones = !FeatureLevel10Compatibility;

    if ( useStructuredBones ) {
        // One packed pose per vob per frame: vobs an earlier pass already skinned upload nothing here.
        for ( SkeletalVobInfo* vi : vis ) {
            if ( !vi || !vi->Vob ) {
                continue;
            }

            zCModel* model = static_cast<zCModel*>(vi->Vob->GetVisual());
            if ( !model || !vi->VisualInfo || !vi->Vob->GetShowVisual()
                || !static_cast<SkeletalMeshVisualInfo*>(vi->VisualInfo)->GetIsReady() ) {
                continue;
            }
            vi->UpdateState();
            m_SkeletalPoses->Acquire( vi, model );
        }
        useStructuredBones = m_SkeletalPoses->Flush();
    }

    
    // Setup drawing of SkeletalMeshes, attachments are deferred, to reduce api calls
    
    if ( GetRenderingStage() == DES_SHADOWMAP_CUBE ) {
        SetActiveVertexShader( VShaderID::VS_ExSkeletalCube );
    } else {
        SetActiveVertexShader( VShaderID::VS_ExSkeletal );
    }

    ActiveVS->Apply();

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    D3D11PipelineStateCache::SetPrimitiveTopology( Context.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    
    auto perInstanceCb = ActiveVS->GetInputIndex("Matrices_PerInstances");
    auto boneRangeCb = ActiveVS->GetInputIndex( "BoneTransformRange" );
    ConstantBufferSlot boneTransformsCb = INVALID_SHADER_CB_SLOT;
    ConstantBufferSlot prevBoneTransformsCb = INVALID_SHADER_CB_SLOT;

    if ( useStructuredBones ) {
        ActiveVS->BindResource( "BoneTransforms", m_SkeletalPoses->GetBonesSRV() );
        ActiveVS->BindResource( "PrevBoneTransforms", m_SkeletalPoses->GetPrevBonesSRV() );
    }

    if ( !useStructuredBones ) {
        // Copy bones using the legacy cbuffer path.
        boneTransformsCb = ActiveVS->GetInputIndex("BoneTransforms");
        prevBoneTransformsCb = ActiveVS->GetInputIndex("PrevBoneTransforms");
    }

    ConstantBufferAllocation defaultMaterialInfoAllocation = {};

    const auto now = Engine::GAPI->GetFrameNumber();

    bool wantShader = true;
    if ( RenderingStage != DES_GHOST ) {
        bool cubeShadowPass = (graphicsState.FF_GSwitches & GSWITCH_CUBE_SHADOW) != 0;
        if ( cubeShadowPass ) {
            ActivePS = ShaderManager->GetPShader( PShaderID::PS_CubeShadow );
            ActivePS->Apply();
        } else if ( RenderingStage == DES_SHADOWMAP) {
            // Unbind PixelShader in this case
            if (ActivePS) {
                D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
                ActivePS = nullptr;
            }
            wantShader = false;
        }
    }

    if ( isZPrepass ) {
        // Unbind PS for z-prepass, we need to try to ignore any textures that require alpha(testing)
        // as this otherwise slows down prepass too much.
        D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
        ActivePS = nullptr;
        wantShader = true;
    }

    // Ensure we have correct Constantbuffer for eventual Alphatest stuff.
    auto cbFFPipelineConstantBuffer = ShaderManager->GetPShader( Resolved_DiffuseNormalmappedAlphatest )->GetInputIndex( "FFPipelineConstantBuffer" );
    
    ShaderManager->GetPShader( Resolved_DiffuseNormalmappedAlphatest )
        ->UpdateBuffer("FFPipelineConstantBuffer", &graphicsState, sizeof(graphicsState));
    
    const bool enableShadows = Engine::GAPI->GetRendererState().RendererSettings.EnableShadows;
    const bool isMainPass = RenderingStage == DES_MAIN;
    zCTexture* lastTex = nullptr;
    auto bindTextureForPass = [&]( zCMaterial* mat, zCTexture* tex ) {
        tex = tex != nullptr ? tex : mat->GetAniTexture();
        if (tex == lastTex) 
            return true;

        if ( isZPrepass ) {
            if (tex->CacheIn( 0.6f ) != zRES_CACHED_IN ) {
                return false;
            }
            if (tex->HasAlphaChannel()) {
                // we need to ensure alpha tested visuals are properly alpha tested or depth go woooosh
                tex->GetSurface()->GetEngineTexture()->BindToPixelShader( 0 );
                lastTex = tex;
                if (!ActivePS) {
                    ActivePS = ShaderManager->GetPShader( PShaderID::PS_DiffuseAlphaTestShadows );
                    ActivePS->Apply();
                }
            } else if (lastTex != nullptr) {
                Context->PSSetShaderResources( 0, 1, s_nullSRVs );
                lastTex = nullptr;
                D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
                ActivePS = nullptr;
            }
            return true;
        } else {
            lastTex = tex;
            return BindTextureNRFX( mat, isMainPass );
        }
    };

    static const float focusedColorSentinel = 2.0f;
    const float interactiveFocusEnabled = oCGame::GetHighlightInteractFocus();
    const float meleeFocusEnabled = oCGame::GetHighlightMeleeFocus() >= 2 && oCGame::GetNpcFocusIsHighlightActive();
    zCVob* playerFocusVob = oCGame::GetPlayer() ? oCGame::GetPlayer()->GetFocusVob() : nullptr;
    if ( playerFocusVob ) {
        if ( auto npc = playerFocusVob->As<oCNPC>() ) {
#ifdef BUILD_GOTHIC_1_CLASSIC
            static int idxZsTalk = -2;
            if (idxZsTalk == -2) { idxZsTalk = zCParser::GetParser()->GetIndex("ZS_TALK"); }
            if ( npc->GetStates()->IsInState( idxZsTalk ) ) {
                playerFocusVob = nullptr;
            } else
#endif
            if ( !meleeFocusEnabled ) {
                playerFocusVob = nullptr;
            }
        } 
        else if ( !interactiveFocusEnabled ) {
            playerFocusVob = nullptr;
        } else {
            if ( oCMobInter* mobInter = playerFocusVob->As<oCMobInter>() ) {
                if ( mobInter->IsInteractingWith( oCGame::GetPlayer() ) || !mobInter->HasName() ) {
                    // disable focus if player is interacting with the mob.
                    playerFocusVob = nullptr;
                }
            } else if ( oCMob* mob = playerFocusVob->As<oCMob>() ) {
                if ( !mob->HasName() ) {
                    playerFocusVob = nullptr; // disable highlight for unnamed MOBs
                }
            }
        }
    }

    static auto getFocusColor = []( zCVob* vob, const zCVob* playerFocusVob ) -> float {
        if ( vob == playerFocusVob ) {
            return focusedColorSentinel;
        }
        return 0.0f;
    };

    {
        auto _scopeBaseMeshes = RecordGraphicsEvent( GE_NAME( "DrawSkeletalMeshVobs::BaseMeshes" ) );
        TracyD3D11ZoneCGX( "DrawSkeletalMeshVobs::BaseMeshes" );
        for ( SkeletalVobInfo* vi : vis ) {
            zCModel* model = static_cast<zCModel*>(vi->Vob->GetVisual());
            if ( !model ) {
                continue;
            }

            model->SetIsVisible( true );
            if ( !vi->VisualInfo )
                continue; // Gothic fortunately sets this to 0 when it throws the model out of the cache
            if ( !static_cast<SkeletalMeshVisualInfo*>(vi->VisualInfo)->GetIsReady() )
                continue; // Still being built on a worker thread - don't touch its mesh data yet
            if ( !vi->Vob->GetShowVisual() )
                continue;

            float4 modelColor;
            if ( GetStaticLightFarField().UsesEngineLight() ) {
                const XMFLOAT4 c = StaticLightFarField::MoverLight( vi->Vob );
                modelColor = float4( c.x, c.y, c.z, 2.0f + c.w );   // w: VS_ExSkeletal takes it as all the static light
            } else if ( enableShadows ) {
                // Let shadows do the work
                modelColor = 0xFFFFFFFF;
            } else {
                if ( vi->Vob->IsIndoorVob() ) {
                    // All lightmapped polys have this color, so just use it
                    modelColor = DEFAULT_LIGHTMAP_POLY_COLOR;
                } else {
                    // Get the color from vob position of the ground poly
                    if ( zCPolygon* polygon = vi->Vob->GetGroundPoly() ) {
                        float3 vobPos = vi->Vob->GetPositionWorld();
                        float3 polyLightStat = polygon->GetLightStatAtPos( vobPos );
                        modelColor.x = polyLightStat.z * inv255f;
                        modelColor.y = polyLightStat.y * inv255f;
                        modelColor.z = polyLightStat.x * inv255f;
                        modelColor.w = 1.f;
                    } else {
                        modelColor = 0xFFFFFFFF;
                    }
                }
            }

            if ( updateState ) {
                if ( vi->LastAniUpdateFrame != now ) {
                    vi->LastAniUpdateFrame = now;
                    // Update attachments
                    model->UpdateAttachedVobs();
                }
                model->UpdateMeshLibTexAniState();
            }

            XMMATRIX xmWorld = SnowTracks::SkeletalWorld( vi, model );   // sunk into deep ground snow
            XMFLOAT4X4 world; XMStoreFloat4x4( &world, xmWorld );
            float fatness = model->GetModelFatness();

            const D3D11SkeletalPoseCache::Pose pose = m_SkeletalPoses->Acquire( vi, model );
            if ( pose.Count == 0 ) {
                continue; // no nodes to skin with
            }


            if ( !static_cast<SkeletalMeshVisualInfo*>(vi->VisualInfo)->SkeletalMeshes.empty() ) {
#ifdef BUILD_GOTHIC_2_6_fix
                if ( !model->GetDrawHandVisualsOnly() || *reinterpret_cast<BYTE*>(0x57A694) == 0x90 ) {
#else
                if ( !model->GetDrawHandVisualsOnly() ) {
#endif
                    const auto transforms = m_SkeletalPoses->Bones( pose );
                    auto color = modelColor;
                    if ( !GetStaticLightFarField().UsesEngineLight() ) color.x = Engine::GAPI->GetVobEnvLight( vi->Vob );   // PS_Diffuse's env overlay reads .x

                    VS_ExConstantBuffer_PerInstanceSkeletal cb2;
                    cb2.World = world;
                    cb2.PI_ModelColor = color;
                    cb2.PI_ModelFatness = fatness;
                    // Set PrevWorld for motion vectors (use current world if no previous is available)
                    cb2.PrevWorld = vi->HasValidPrevTransforms ? vi->PrevWorldMatrix : world;
                    cb2.PI_Pad1.x = getFocusColor(vi->Vob, playerFocusVob);

                    BindDynamicCBToVertexShader(perInstanceCb, AllocateDynamicCB(&cb2));

                    if ( useStructuredBones ) {
                        const VS_ExConstantBuffer_SkeletalBoneRange range = SkeletalBoneRange( vi, pose );
                        BindDynamicCBToVertexShader(boneRangeCb, AllocateDynamicCB(&range));
                    } else {
                        // Copy bones
                        auto boneTransformAllocation = AllocateDynamicCB(&transforms[0], sizeof( XMFLOAT4X4 ) * std::min<UINT>( transforms.size(), NUM_MAX_BONES ));
                        BindDynamicCBToVertexShader(boneTransformsCb, boneTransformAllocation);

                        // Copy previous frame bone transforms for motion vectors (only for main scene rendering, not shadow maps)
                        if ( GetRenderingStage() == DES_SHADOWMAP_CUBE ) {
                            // Don't bind previous, as we don't use them here yet.
                        } else if ( GetRenderingStage() != DES_SHADOWMAP ) {
                            if (vi->HasValidPrevTransforms && !vi->PrevBoneTransforms.empty())
                            {
                                BindDynamicCBToVertexShader(prevBoneTransformsCb, AllocateDynamicCB(&vi->PrevBoneTransforms[0], sizeof( XMFLOAT4X4 ) * std::min<UINT>( vi->PrevBoneTransforms.size(), NUM_MAX_BONES )));
                            } else {
                                BindDynamicCBToVertexShader(prevBoneTransformsCb, boneTransformAllocation);
                            }
                        }
                    }

                    if ( transforms.size() >= NUM_MAX_BONES ) {
                        Logging::Wrn( "SkeletalMesh has more than {} bones! ({})Up this limit!",
                            NUM_MAX_BONES, transforms.size() );
                    }

                    if ( RenderingStage == DES_MAIN ) {
                        if ( ActiveHDS ) {
                            Context->DSSetShader( nullptr, nullptr, 0 );
                            Context->HSSetShader( nullptr, nullptr, 0 );
                            ActiveHDS = nullptr;
                        }
                    }

                    for ( auto const& itm : dynamic_cast<SkeletalMeshVisualInfo*>(vi->VisualInfo)->SkeletalMeshes ) {
                        BindMaterialFx( itm.first, true );
                        if ( zCMaterial* mat = itm.first ) {
                            if ( wantShader ) {
                                if ( (mat->GetAniTexture()) != nullptr ) {
                                    if ( !bindTextureForPass( mat, mat->GetAniTexture() ) ) {
                                        continue;
                                    }
                                } else {
                                    // Workaround missing textures, like for example Gregs hat in original G2 not having a texture assigned.
                                    ID3D11ShaderResourceView* srvs[3] = {
                                        GetSrvFromGfx(BlackTexture),
                                        GetSrvFromGfx(DistortionTexture),
                                        nullptr,
                                    };
                                    Context->PSSetShaderResources(0, std::size(srvs), srvs);
                                    
                                    if ( !defaultMaterialInfoAllocation.pBuffer ) {
                                        MaterialInfo::Buffer d;
                                        d.SetDefault();
                                        d.NormalmapStrength = 0.05f;
                                        d.SpecularIntensity = 0.10f;

                                        defaultMaterialInfoAllocation = PerObjectMaterialInfoPooledBuffer->Allocate( &d, sizeof( d ) );
                                    }
                                    UINT firstConstant = defaultMaterialInfoAllocation.offsetInBytes / 16;
                                    UINT numConstants = defaultMaterialInfoAllocation.sizeInBytes / 16;
                                    GetContext()->PSSetConstantBuffers1( 2, 1, &defaultMaterialInfoAllocation.pBuffer, &firstConstant, &numConstants );
                                }
                            }
                        } else {
                            continue;
                        }
                        for ( auto& mesh : itm.second ) {

                            auto& vb = mesh->MeshVertexBuffer;
                            auto& ib = mesh->MeshIndexBuffer;
                            unsigned int numIndices = mesh->Indices.size();

                            UINT offset = 0;
                            UINT uStride = sizeof( ExSkelVertexStruct );
                            Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( vb.get() )->GetVertexBuffer().GetAddressOf(), &uStride, &offset );

                            Context->IASetIndexBuffer( D3D11VertexBuffer::From( ib.get() )->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );

                            // Draw the mesh
                            Context->DrawIndexed( numIndices, 0, 0 );

                            Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
                                numIndices / 3;
                        }
                    }
                }
            } else {
                if ( model->GetMeshSoftSkinList()->NumInArray > 0 ) {
                    // Just in case somehow we end up without skeletal meshes and they are available
                    WorldConverter::ExtractSkeletalMeshFromVob( model, static_cast<SkeletalMeshVisualInfo*>(vi->VisualInfo) );
                }
            }

            if ( drawAttachments ) {
                tempVobList.emplace_back( vi, model, pose, modelColor, fatness, xmWorld, vi->HasValidPrevTransforms ? vi->PrevWorldMatrix : world );
            }

            Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnVobs++;
        }
    }
    BindMaterialFx( nullptr );

    if ( !drawAttachments || tempVobList.empty() ) {
        return;
    }

    {
        ZoneScopedN( "DrawSkeletalMeshVobs::Attachments" );
        auto _scopeNodeAttachments = RecordGraphicsEvent( GE_NAME( "DrawSkeletalMeshVobs::Attachments" ) );

        // For DES_SHADOWMAP_CUBE we need the existing per-draw path (SV_InstanceID used for cubemap faces)
        const bool useCubePath = (GetRenderingStage() == DES_SHADOWMAP_CUBE);
        const bool isShadowPass = (GetRenderingStage() == DES_SHADOWMAP || GetRenderingStage() == DES_SHADOWMAP_CUBE);
        const bool isMainOrGhost = (GetRenderingStage() == DES_MAIN || GetRenderingStage() == DES_GHOST);
        const bool requiresMorphMeshSameAsMain = (GetRenderingStage() == DES_MAIN || GetRenderingStage() == DES_GHOST || GetRenderingStage() == DES_Z_PRE_PASS);

        // The Z-prepass and the main pass see the exact same set of vobs/attachments in the
        // same frame, so let the main pass reuse the Z-prepass' instance buffer + batch list
        // instead of rebuilding and re-uploading it a second time (mirrors the skeletal bone
        // buffer reuse above).
        const bool reuseNodeAttachments = isMainStage
            && m_FrameGeometryCache.nodeAttachmentInstancesUploaded
            && HasMatchingSkeletalVisOrder( vis, m_FrameGeometryCache.nodeAttachmentVisOrder );

        // Collect all non-MorphMesh draws and handle MorphMesh/Cube per-draw

        struct NodeAttachmentDrawItem {
            uint64_t sortKey;
            MeshInfo* mesh;
            zCTexture* texture;    // null for shadow passes
            zCMaterial* material;
            NodeAttachmentInstanceData instanceData;
            bool needAlpha;
        };

        static std::vector<NodeAttachmentDrawItem> instancedDrawItems;
        instancedDrawItems.clear();

        // For the cube shadow path and MorphMesh, we need the old per-draw setup

        auto ensurePerDrawShaderSetup = [&]() {
            if ( useCubePath )
                SetActiveVertexShader( VShaderID::VS_ExNodeCube );
            else
                SetActiveVertexShader( VShaderID::VS_ExNode );

            SetupVS_ExMeshDrawCall();
            SetupVS_ExConstantBuffer();
            };

        // For MorphMesh per-draw calls, lazily initialized
        bool perDrawSetupDone = false;
        ConstantBufferSlot perDrawMPI = INVALID_SHADER_CB_SLOT;

        auto ensurePerDrawReady = [&]() {
            if ( !perDrawSetupDone ) {
                ensurePerDrawShaderSetup();
                perDrawMPI = GetActiveVS()->GetInputIndex( "Matrices_PerInstances" );

                if ( isMainOrGhost ) {
                    SetActivePixelShader( PShaderID::PS_DiffuseAlphaTest );
                    BindActivePixelShader();
                }
                perDrawSetupDone = true;
            }
        };

        // If cube path, set up per-draw immediately since everything goes through it
        if ( useCubePath ) {
            ensurePerDrawReady();
        }

        for ( auto& data : tempVobList ) {
            auto vi = data.VobInfo;
            auto model = data.Model;
            auto modelColor = data.ModelColor;
            auto transforms = m_SkeletalPoses->Bones( data.Pose );
            auto fatness = data.Fatness;
            auto& world = data.World;
            auto& prevWorld = data.PrevWorld;
            const auto handsOnly = model->GetDrawHandVisualsOnly();

            auto& nodeAttachments = *vi->NodeAttachments;
            for ( unsigned int i = 0; i < transforms.size(); i++ ) {
                // Check for new visual
                zCModel* mvis = static_cast<zCModel*>( vi->Vob->GetVisual() );
                zCModelNodeInst* node = mvis->GetNodeList()->Array[i];

                if ( !node->NodeVisual )
                    continue; // Happens when you pull your sword for example

                if ( handsOnly ) {
                    std::string_view NodeName = node->ProtoNode->NodeName.ToView();
#ifdef BUILD_GOTHIC_2_6_fix
                    if ( !NodeName.contains( "HAND" ) && (*reinterpret_cast<BYTE*>(0x57A694) != 0x90 || !NodeName.contains( "ARM" ) ) ) {
#else
                    if ( !NodeName.contains( "HAND" ) ) {
#endif
                        continue;
                    }
                }

                // Check if this is loaded
                if ( node->NodeVisual && nodeAttachments.find( i ) == nodeAttachments.end() ) {
                    WorldConverter::ExtractNodeVisualAsync( i, node, nodeAttachments );
                }

                // Check for changed visual. Gated on GetIsReady(): the worker thread writes Visual as
                // it finishes extracting, so comparing against it any earlier races the extraction job
                // (mirrors the D3D12 attachment path).
                if ( nodeAttachments[i].size() && nodeAttachments[i][0]->GetIsReady()
                    && node->NodeVisual != nodeAttachments[i][0]->Visual ) {
                    // Check for deleted attachment
                    if ( !node->NodeVisual ) {
                        // Remove attachment. Shared, so it goes back to the registry, not deleted here.
                        WorldConverter::ReleaseNodeAttachments( nodeAttachments, i );

                        Logging::Inf( "Removed attachment from model {}", vi->VisualInfo->VisualName );

                        continue; // Go to next attachment
                    }
                    WorldConverter::ExtractNodeVisualAsync( i, node, nodeAttachments );
                }

                auto nodeAttachment = nodeAttachments.find( i );
                if ( nodeAttachment == nodeAttachments.end() ) {
                    continue;
                }

                const XMMATRIX curTransform = XMLoadFloat4x4( &transforms[i] );
                XMFLOAT4X4 finalWorld; XMStoreFloat4x4( &finalWorld, world * curTransform );

                // Motion vectors: the node's own bone transform animates as well (a head shaking,
                // a weapon swinging), so the previous world matrix has to be paired with the
                // *previous* bone transform. Using curTransform here cancels out all node-local
                // motion and leaves attachments with only the vob's root velocity.
                const XMMATRIX prevWorldXm = XMLoadFloat4x4( &prevWorld );
                const XMMATRIX prevTransform = ( vi->HasValidPrevTransforms && i < vi->PrevBoneTransforms.size() )
                    ? XMLoadFloat4x4( &vi->PrevBoneTransforms[i] )
                    : curTransform;
                XMFLOAT4X4 finalPrevWorld; XMStoreFloat4x4( &finalPrevWorld, prevWorldXm * prevTransform );

                for ( MeshVisualInfo* mvi : nodeAttachment->second ) {

                    // Still being extracted on a worker thread — Meshes is being written to right now,
                    // so skip this attachment entirely for this frame rather than race it (mirrors D3D12).
                    if ( !mvi->GetIsReady() || !mvi->Visual ) {
                        continue;
                    }

                    bool isMMS = strcmp( mvi->Visual->GetFileExtension( 0 ), ".MMS" ) == 0;
                    if ( updateState ) {
                        node->TexAniState.UpdateTexList();
                        if ( isMMS ) {
                            zCMorphMesh* mm = reinterpret_cast<zCMorphMesh*>(mvi->Visual);
                            mm->GetTexAniState()->UpdateTexList();
                        }
                    }

                    // MorphMesh: always per-draw
                    if ( isMMS && distance < 1000 ) {
                        // Only 0.35f of the fatness wanted by gothic.
                        // They seem to compensate for that with the scaling.

                        ensurePerDrawReady();

                        VS_ExConstantBuffer_PerInstanceNode instanceInfo;
                        instanceInfo.Color = modelColor;
                        instanceInfo.Color.w = getFocusColor( vi->Vob, playerFocusVob ) + ( GetStaticLightFarField().UsesEngineLight() ? 2.0f + modelColor.w : 0.0f );   // VS_ExNode
                        instanceInfo.Fatness = std::max<float>( 0.f, fatness * 0.35f );
                        instanceInfo.Scaling = fatness * 0.02f + 1.f;
                        instanceInfo.World = finalWorld;
                        instanceInfo.PrevWorld = finalPrevWorld;
                        
                        BindDynamicCBToVertexShader(perDrawMPI, AllocateDynamicCB(&instanceInfo));

                        if ( distance < 1000 ) {
                            if ( requiresMorphMeshSameAsMain ) {
                                zCMorphMesh* mm = reinterpret_cast<zCMorphMesh*>( mvi->Visual );
                                WorldConverter::UpdateMorphMeshVisual( mm, mvi );
                                Engine::GAPI->DrawMorphMesh( mm, mvi->Meshes );
                                continue;
                            }
                        }

                        if ( isShadowPass ) {
                            for ( auto const& itm : mvi->Meshes ) {
                                for ( unsigned int m = 0; m < itm.second.size(); m++ ) {
                                    Engine::GAPI->DrawMeshInfo( itm.first, itm.second[m].get() );
                                }
                            }
                        } else {
                            for ( auto const& itm : mvi->Meshes ) {
                                zCTexture* aniTex;
                                if ( itm.first && (aniTex = itm.first->GetAniTexture()) != nullptr ) {
                                    if ( !bindTextureForPass( itm.first, aniTex ) )
                                        continue;
                                }
                                BindMaterialFx( itm.first, true );
                                for ( unsigned int m = 0; m < itm.second.size(); m++ ) {
                                    Engine::GAPI->DrawMeshInfo( itm.first, itm.second[m].get() );
                                }
                            }
                        }
                        continue;
                    }

                    // DES_SHADOWMAP_CUBE: per-draw path (SV_InstanceID conflict with instancing)
                    if ( useCubePath ) {
                        VS_ExConstantBuffer_PerInstanceNode instanceInfo;
                        instanceInfo.Color = modelColor;
                        instanceInfo.Fatness = 0.f;
                        instanceInfo.Scaling = 1.f;
                        instanceInfo.World = finalWorld;
                        instanceInfo.PrevWorld = finalPrevWorld;
                        BindDynamicCBToVertexShader(perDrawMPI, AllocateDynamicCB(&instanceInfo));

                        for ( auto const& itm : mvi->Meshes ) {
                            BindMaterialFx( itm.first, true );
                            for ( unsigned int m = 0; m < itm.second.size(); m++ ) {
                                Engine::GAPI->DrawMeshInfo( itm.first, itm.second[m].get() );
                            }
                        }
                        continue;
                    }

                    // Non-MMS, non-cube: collect for instanced drawing.
                    // Skipped entirely when reusing the Z-prepass' already-built batch list below.
                    if ( !reuseNodeAttachments ) {
                        NodeAttachmentInstanceData instData;
                        PackAffine3x4( instData.World, finalWorld );
                        PackAffine3x4( instData.PrevWorld, finalPrevWorld );
                        instData.ColorFlags = PackNodeAttachColorFlags( modelColor, vi->Vob == playerFocusVob );
                        if ( GetStaticLightFarField().UsesEngineLight() )
                            instData.ColorFlags = PackNodeAttachFarField( instData.ColorFlags, vi->FarFieldColor ? vi->FarFieldColor : StaticLightFarField::MoverFarField( vi->Vob ) );
                        else if ( vi->FarFieldColor && IsFarFieldActive() )
                            instData.ColorFlags = PackNodeAttachFarField( instData.ColorFlags, vi->FarFieldColor );

                        // Any .MMS reaching here is out of morph range (the branch above took the rest),
                        // so it draws the shared rest mesh - its own copy still holds the deformation from
                        // when it was last in range. Falls back to that copy until the rest mesh is built.
                        MeshVisualInfo* drawVis = mvi;
                        if ( isMMS && mvi->RestVisual
                            && mvi->RestVisual->GetIsReady() ) {
                            drawVis = mvi->RestVisual;
                        }

                        for ( auto const& itm : drawVis->Meshes ) {
                            zCTexture* texture = nullptr;
                            FrameGeometryCache::SortKeyBuilder sortKeyBase = { 0 };
                            if ( itm.first ) {
                                texture = itm.first->GetAniTexture();
                                if ( !texture
                                    // don't draw certain textures in the shadow pass, like human teeth, those will never be visible anyway.
                                    || (isShadowPass && (strncmp(texture->__GetName().ToChar(), "HUM_TEETH_V0.TGA", std::size("HUM_TEETH_V0.TGA") - 1) == 0))
                                    || (isShadowPass ? texture->GetCacheState() : texture->CacheIn( 0.6f )) != zRES_CACHED_IN ) {
                                    // need to cache in in order to know its alpha/material state
                                    continue;
                                }
                                if ( texture->HasAlphaChannel() ) {
                                    sortKeyBase.withAlphaType( 1 );
                                }
                                sortKeyBase.withTexture(reinterpret_cast<size_t>(texture));
                            }

                            for ( unsigned int m = 0; m < itm.second.size(); m++ ) {
                                // No mesh component in the key - the sort below tie-breaks on the
                                // MeshInfo pointer, the geometry identity now that the registry dedupes.
                                instancedDrawItems.emplace_back( sortKeyBase.sortKey, itm.second[m].get(), texture, itm.first, instData,
                                    (texture && texture->HasAlphaChannel()) || (itm.first && itm.first->HasAlphaTest())
                                );
                            }
                        }
                    }
                }
            }
        }

        BindMaterialFx( nullptr );
        D3D11VertexBuffer* nodeAttachmentBuffer = nullptr;
        uint32_t nodeAttachmentBufferOffset = 0;
        static std::vector<FrameGeometryCache::CachedNodeAttachmentBatch> batches;
        const std::vector<FrameGeometryCache::CachedNodeAttachmentBatch>* drawBatches = nullptr;

        if ( reuseNodeAttachments ) {
            if ( m_FrameGeometryCache.nodeAttachmentBatches.empty() )
                return;

            nodeAttachmentBuffer = m_FrameGeometryCache.NodeAttachmentInstancingBuffer;
            nodeAttachmentBufferOffset = m_FrameGeometryCache.NodeAttachmentInstancingBufferOffset;
            drawBatches = &m_FrameGeometryCache.nodeAttachmentBatches;
        } else {
            if ( instancedDrawItems.empty() )
                return;

            std::sort( instancedDrawItems.begin(), instancedDrawItems.end(),
                []( const NodeAttachmentDrawItem& a, const NodeAttachmentDrawItem& b ) {
                        // Tie-break on the MeshInfo pointer so identical geometry is contiguous for the
                        // batch loop. Order between distinct meshes is irrelevant (all opaque, depth-tested).
                        if ( a.sortKey != b.sortKey ) return a.sortKey < b.sortKey;
                        return a.mesh < b.mesh;
                } );

            const unsigned int nodeInstStride = NodeAttachmentUploadStride();
            const unsigned int neededBytes = static_cast<unsigned int>(instancedDrawItems.size() * nodeInstStride);
            FrameInstancingBufferPool& nodeAttachmentPool = isShadowPass
                ? m_ShadowNodeAttachmentInstancingPool
                : m_MainNodeAttachmentInstancingPool;
            FrameInstancingAllocation nodeAttachmentAlloc = AcquireFrameInstancingAllocation( nodeAttachmentPool, neededBytes,
                isShadowPass ? "ShadowNodeAttachmentInstancingBuffer" : "MainNodeAttachmentInstancingBuffer" );
            nodeAttachmentBuffer = nodeAttachmentAlloc.Buffer;
            if ( !nodeAttachmentBuffer ) {
                Logging::Err( "Failed to acquire node attachment instancing buffer." );
                return;
            }
            nodeAttachmentBufferOffset = nodeAttachmentAlloc.OffsetInBytes;

            // Build batch list and upload instance data
            batches.clear();

            void* mappedData;
            UINT mappedSize;
            if ( XR_SUCCESS != nodeAttachmentBuffer->Map( D3D11VertexBuffer::M_WRITE_NO_OVERWRITE,
                &mappedData, &mappedSize ) ) {
                Logging::Err( "Failed to map instance buffer for node attachments!" );
                return;
            }

            auto* destData = static_cast<byte*>(mappedData) + nodeAttachmentBufferOffset;
            unsigned int currentIdx = 0;

            for ( size_t i = 0; i < instancedDrawItems.size(); ) {
                // Find the end of this batch (same mesh + texture). Keyed on the MeshInfo POINTER, not
                // meshId: the draw binds batchMesh's buffers for every member, so the key must mean "same
                // buffers", while meshId only means "same source zCSubMesh" (see MeshInfo::meshId). The
                // pointer works as a key because the registry dedupes conversions.
                size_t batchStart = i;
                auto batchMesh = instancedDrawItems[i].mesh;
                zCTexture* batchTex = instancedDrawItems[i].texture;
                zCMaterial* batchMat = instancedDrawItems[i].material;

                bool needAlpha = false;
                while ( i < instancedDrawItems.size()
                        && instancedDrawItems[i].mesh == batchMesh
                        && instancedDrawItems[i].texture == batchTex ) {
                    // Some of them have needAlpha false, even though they share the same texture!
                    // thus we now just walk all batch items and assume if one needs alpha, all do.
                    needAlpha |= instancedDrawItems[i].needAlpha;
                    // Strided: with TAA off the copy stops before PrevWorld.
                    memcpy( destData + currentIdx * nodeInstStride, &instancedDrawItems[i].instanceData, nodeInstStride );
                    ++currentIdx;
                    ++i;
                }

                batches.push_back( { batchMesh, batchTex, batchMat,
                    static_cast<unsigned int>(batchStart),
                    static_cast<unsigned int>(i - batchStart),
                    needAlpha } );
            }

            nodeAttachmentBuffer->Unmap();
            drawBatches = &batches;

            if ( isMainReuseStage ) {
                m_FrameGeometryCache.nodeAttachmentInstancesUploaded = true;
                m_FrameGeometryCache.nodeAttachmentVisOrder = vis;
                m_FrameGeometryCache.nodeAttachmentBatches = batches;
                m_FrameGeometryCache.NodeAttachmentInstancingBuffer = nodeAttachmentBuffer;
                m_FrameGeometryCache.NodeAttachmentInstancingBufferOffset = nodeAttachmentBufferOffset;
            }
        }

        if ( !nodeAttachmentBuffer ) {
            Logging::Err( "Missing node attachment instancing buffer." );
            return;
        }

        // Draw calls

        SetActiveVertexShader( VShaderID::VS_ExNodeInstanced );
        ActiveVS->Apply();
        SetupVS_ExMeshDrawCall();
        SetupVS_ExConstantBuffer();

        if ( isMainOrGhost ) {
            SetActivePixelShader( PShaderID::PS_DiffuseAlphaTest );
            BindActivePixelShader();
        }

        D3D11PipelineStateCache::SetPrimitiveTopology( Context.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

        // Bind instance buffer to slot 1 (persists across batches)
        UINT instOffset = nodeAttachmentBufferOffset;
        UINT instStride = NodeAttachmentUploadStride();
        Context->IASetVertexBuffers( 1, 1, nodeAttachmentBuffer->GetVertexBuffer().GetAddressOf(), &instStride, &instOffset );

        wantShader = true;

        if ( !isMainOrGhost && !isShadowPass ) {
            // ghost or other: keep the pixel shader whatever was set
        } else if ( isShadowPass ) {
            bool cubeShadowPass = (graphicsState.FF_GSwitches & GSWITCH_CUBE_SHADOW) != 0;
            if ( cubeShadowPass ) {
                ActivePS = ShaderManager->GetPShader( PShaderID::PS_CubeShadow );
                ActivePS->Apply();
            } else {
                D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
                ActivePS = nullptr;
            }
            wantShader = false;
        }

        GfxVertexBuffer* lastVB = nullptr;
        GfxVertexBuffer* lastIB = nullptr;

        void* lastBatchTex = nullptr;
        auto lastSwitches = graphicsState.FF_GSwitches;
        void* lastPs = nullptr;

        // otherwise shadows of streetlamps are not accurate
        const bool needsAlphaTesting = isShadowPass || isZPrepass;

        for ( const auto& batch : *drawBatches ) {
            MeshInfo* mi = batch.Mesh;

            MaterialInfo* info = nullptr;
            if ( batch.Material ) {
                info = Engine::GAPI->GetMaterialInfoFrom( batch.Material );
                if ( needsAlphaTesting && info->MaterialType == MaterialInfo::MT_FullAlpha ) {
                    continue;
                }
            }

            // Bind texture for non-shadow passes
            if ( needsAlphaTesting ) {
                if ( batch.NeedAlpha ) {
                    if ( !batch.Texture || batch.Texture->CacheIn( 0.6f ) != zRES_CACHED_IN ) {
                        // can't do alpha without a texture
                        continue;
                    }
                    if ( lastBatchTex != batch.Texture ) {
                        batch.Texture->GetSurface()->GetEngineTexture()->BindToPixelShader( 0 );
                        lastBatchTex = batch.Texture;
                    }
                    SetActivePixelShader( PShaderID::PS_DiffuseAlphaTestShadows );
                    if ( ActivePS.get() != lastPs ) {
                        ActivePS->Apply();
                        lastPs = ActivePS.get();
                    }
                } else if ( lastPs != nullptr ) {
                    ActivePS = nullptr;
                    lastPs = nullptr;
                    D3D11PipelineStateCache::SetPixelShader( GetContext().Get(), nullptr );
                }
            } else if ( wantShader && batch.Texture && batch.Texture != lastBatchTex ) {
                if ( !BindTextureNRFX( batch.Material, batch.Texture, isMainOrGhost, true ) ) {
                    continue;
                }
                lastBatchTex = batch.Texture;
            }

            BindMaterialFx( batch.Material, true );

            // Set up alpha test state from material
            if ( batch.Material ) {
                if ( batch.Material->GetAlphaFunc() == zRND_ALPHA_FUNC_TEST )
                    graphicsState.FF_GSwitches |= GSWITCH_ALPHAREF;
                else
                    graphicsState.FF_GSwitches &= ~GSWITCH_ALPHAREF;

                if ( lastSwitches != graphicsState.FF_GSwitches ) {
                    lastSwitches = graphicsState.FF_GSwitches;
                    BindDynamicCBToPixelShader(cbFFPipelineConstantBuffer, AllocateDynamicCB(&graphicsState, sizeof(graphicsState)));
                    UpdateRenderStates();
                }
            }

            // Bind mesh VB to slot 0 (only when changed)
            if ( mi->GetMeshVertexBuffer() != lastVB ) {
                UINT vbOffset = 0;
                UINT vbStride = sizeof( ExVertexStruct );
                Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( mi->GetMeshVertexBuffer())->GetVertexBuffer().GetAddressOf(), &vbStride, &vbOffset );
                lastVB = mi->GetMeshVertexBuffer();
            }

            // Bind IB (only when changed)
            if ( auto idxBuffer = mi->GetMeshIndexBuffer(); idxBuffer && idxBuffer != lastIB ) {
                Context->IASetIndexBuffer( D3D11VertexBuffer::From( idxBuffer )->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );
                lastIB = idxBuffer;
            }

            // Draw instanced
            if ( mi->MeshIndexBuffer ) {
                const unsigned int numIndices = static_cast<unsigned int>(mi->Indices.size());
                Context->DrawIndexedInstanced( numIndices, batch.InstanceCount, 0, 0, batch.StartInstance );

                Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
                    (numIndices / 3) * batch.InstanceCount;
            } else {
                const unsigned int numVertices = static_cast<unsigned int>(mi->Vertices.size());
                Context->DrawInstanced( numVertices, batch.InstanceCount, 0, batch.StartInstance );

                Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles +=
                    (numVertices / 3) * batch.InstanceCount;
            }
        }

        // Unbind instance buffer from slot 1
        ID3D11Buffer* nullBuf = nullptr;
        UINT nullStride = 0;
        UINT nullOffset = 0;
        Context->IASetVertexBuffers( 1, 1, &nullBuf, &nullStride, &nullOffset );
        BindMaterialFx( nullptr );
    }
}

/** Binds the active PixelShader */
XRESULT D3D11GraphicsEngine::BindActivePixelShader() {
    if ( ActivePS ) ActivePS->Apply();
    return XR_SUCCESS;
}

XRESULT D3D11GraphicsEngine::BindActiveVertexShader() {
    if ( ActiveVS ) ActiveVS->Apply();
    return XR_SUCCESS;
}

/** Unbinds the texture at the given slot */
XRESULT D3D11GraphicsEngine::UnbindTexture( int slot ) {
    GetContext()->PSSetShaderResources( slot, 1, s_nullSRVs );
    GetContext()->VSSetShaderResources( slot, 1, s_nullSRVs );

    return XR_SUCCESS;
}

/** Recreates the renderstates */
XRESULT D3D11GraphicsEngine::UpdateRenderStates() {

    auto& states = Engine::GAPI->GetRendererState();
    auto& blendState = states.BlendState;
    auto& rasterState = states.RasterizerState;
    auto& depthState = states.DepthState;

    /*
    blendState.HashThis( reinterpret_cast<char*>(&blendState), blendState.StructSize );
    rasterState.HashThis( reinterpret_cast<char*>(&rasterState), rasterState.StructSize );
    depthState.HashThis( reinterpret_cast<char*>(&depthState), depthState.StructSize );
    */

    if ( blendState.StateDirty &&
        blendState.Hash != FFBlendStateHash ) {
        D3D11BlendStateInfo* state = static_cast<D3D11BlendStateInfo*>
            (GothicStateCache::s_BlendStateMap[blendState]);

        if ( !state ) {
            // Create new state
            state =
                new D3D11BlendStateInfo( blendState );

            GothicStateCache::s_BlendStateMap[blendState] = state;
        }

        FFBlendState = state->State.Get();
        FFBlendStateHash = blendState.Hash;

        blendState.StateDirty = false;
        const FLOAT blendFactor[4] = {0,0,0,0};
        GetContext()->OMSetBlendState( FFBlendState.Get(), blendFactor,
            0xFFFFFFFF );
    }

    if ( rasterState.StateDirty &&
        rasterState.Hash !=
        FFRasterizerStateHash ) {
        D3D11RasterizerStateInfo* state = static_cast<D3D11RasterizerStateInfo*>
            (GothicStateCache::s_RasterizerStateMap[rasterState]);

        if ( !state ) {
            // Create new state
            state = new D3D11RasterizerStateInfo(
                rasterState );

            GothicStateCache::s_RasterizerStateMap[rasterState] = state;
        }

        FFRasterizerState = state->State.Get();
        FFRasterizerStateHash = rasterState.Hash;

        rasterState.StateDirty = false;
        GetContext()->RSSetState( FFRasterizerState.Get() );
    }

    if ( depthState.StateDirty &&
        depthState.Hash !=
        FFDepthStencilStateHash ) {

        D3D11DepthBufferState* state = static_cast<D3D11DepthBufferState*>
            (GothicStateCache::s_DepthBufferMap[depthState]);

        if ( !state ) {
            // Create new state
            state = new D3D11DepthBufferState(
                depthState );

            GothicStateCache::s_DepthBufferMap[depthState] = state;
#ifdef DEBUG_D3D11
            std::stringstream ss;
            ss << (state->Values.DepthBufferEnabled ? "E1" : "E0") << "|";
            ss << (state->Values.DepthWriteEnabled ? "W1" : "W0") << "|";

            static const char* strs[9]{
                "NONE",
                "NEVER",
                "LESS",
                "EQUAL",
                "LESS_EQUAL",
                "GREATER",
                "NOT_EQUAL",
                "GREATER_EQUAL",
                "ALWAYS",
            };
            ss << strs[state->Values.DepthBufferCompareFunc];

            SetDebugName( state->State.Get(), ss.str() );
#endif
        }

        FFDepthStencilState = state->State.Get();
        FFDepthStencilStateHash = depthState.Hash;

        depthState.StateDirty = false;
        GetContext()->OMSetDepthStencilState( FFDepthStencilState.Get(), 0 );
    }

    return XR_SUCCESS;
}

namespace {
    // Used to notify the zEngine that we changed the viewport
    // used at the start of world rendering and when transitioning to HUD rendering to update the viewport of the zEngine's camera
    void UpdateZEngineViewport() {
        if ( zCCamera* camera = Engine::GAPI->GetWorldCamera() ) {
            camera->UpdateViewport();
        }
    }

    // The position-welded shadow index buffer may not be used where the pixel shader alpha-tests:
    // welding merges wedges that share a position but not a UV. cascadeIndex -1 = not a cascade render.
    //
    // The cascade parameters are vestigial: they used to pick MeshInfo::LodIndices for the distant cascades,
    // but that reduced level is built for D3D12 only (see WorldObjects.h). Kept so the call sites need not
    // change if it comes back.
    constexpr int FIRST_LOD_SHADOW_CASCADE = 1;

    GfxVertexBuffer* GetShadowAwareIndexBuffer( MeshInfo* mesh, bool isAlpha, int cascadeIndex = -1, int lodCascadeIndex = FIRST_LOD_SHADOW_CASCADE ) {
        UNREFERENCED_PARAMETER( cascadeIndex );
        UNREFERENCED_PARAMETER( lodCascadeIndex );
        if ( !mesh ) {
            return nullptr;
        }

        if ( isAlpha ) {
            return mesh->GetMeshIndexBuffer();
        }

        if ( mesh->MeshShadowIndexBuffer && !mesh->ShadowIndices.empty() ) {
            return mesh->GetMeshShadowIndexBuffer();
        }
        return mesh->GetMeshIndexBuffer();
    }

    unsigned int GetShadowAwareIndexCount( const MeshInfo* mesh, bool isAlpha, int cascadeIndex = -1, int lodCascadeIndex = FIRST_LOD_SHADOW_CASCADE ) {
        UNREFERENCED_PARAMETER( cascadeIndex );
        UNREFERENCED_PARAMETER( lodCascadeIndex );
        if ( !mesh ) {
            return 0;
        }

        if ( isAlpha ) {
            return mesh->Indices.size();
        }
        return static_cast<unsigned int>(mesh->ShadowIndices.empty() ? mesh->Indices.size() : mesh->ShadowIndices.size() );
    }
}

/** Called when we started to render the world */
XRESULT D3D11GraphicsEngine::OnStartWorldRendering() {
    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::OnStartWorldRendering");

    SetDefaultStates();
    m_FrameNeedsJitter = false;

    auto& rendererState = Engine::GAPI->GetRendererState();

    if ( rendererState.RendererSettings.DisableRendering )
        return XR_SUCCESS;

    // return XR_SUCCESS;
    if ( PresentPending ) return XR_SUCCESS;

    UpdateOptionalTargets();
    RenderGraph graph( GetPfxRenderer()->GetTexturePool() );

    // TODO: Replace global Resources with RenderGraph resource
    RGResourceHandle backBufferHandle = graph.ImportResource( L"BackBuffer", HDRBackBuffer.get() );
    // Published so SwapHDRBackBuffer() can repoint the import; scoped so no path leaves a dangling
    // pointer to the stack-local graph behind.
    struct ActiveGraphScope {
        D3D11GraphicsEngine* Engine;
        ~ActiveGraphScope() { Engine->m_ActiveGraph = nullptr; }
    } activeGraphScope{ this };
    m_ActiveGraph = &graph;
    m_BackBufferHandle = backBufferHandle;
    RGResourceHandle velocityBufferHandle = graph.ImportResource( L"VelocityBuffer", VelocityBuffer.get() );

    rendererState.RendererInfo.RenderStage = STAGE_DRAW_WORLD;

    SetViewport( ViewportInfo( 0, 0, GetResolution() ) );

    UpdateZEngineViewport();

    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(), nullptr );

    D3D11Upscaling u;
    u.UpdateUpscaling( *this );

    bool requireJitter = m_FrameNeedsJitter
        || rendererState.RendererSettings.AntiAliasingMode == GothicRendererSettings::AA_TAA;

    if ( requireJitter ) {
        if ( PfxRenderer && PfxRenderer->GetTAAEffect() ) {
            // If enabled, advance jitter and apply to projection
            PfxRenderer->GetTAAEffect()->AdvanceJitter();
        }
    } else {
        if ( PfxRenderer && PfxRenderer->GetTAAEffect() ) {
            PfxRenderer->GetTAAEffect()->OnDisabled();
        }
    }

    if ( !Engine::GAPI->IsGamePaused() ) {
        ApplyWindProps( g_windBuffer );
    }

    if ( FeatureLevel10Compatibility ) {
        // Disable here what we can't draw in feature level 10 compatibility
        rendererState.RendererSettings.HbaoSettings.Enabled = false;
        rendererState.RendererSettings.AoMode = AOMode::AO_NONE;
        rendererState.RendererSettings.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_NONE;
    }

    Engine::GAPI->SetFarPlane( rendererState.RendererSettings.SectionDrawRadius * WORLD_SECTION_SIZE );
    
    // Clear textures from the last frame
    RenderedVobs.clear();
    FrameWaterSurfaces[0].clear();
    FrameWaterSurfaces[1].clear();
    m_FrameGeometryCache.Reset();
    m_SkeletalPoses->BeginFrame();
    // Footprints and actor snow (SnowTracks.h): before the skeletal draws take the actor values and sink
    SnowTracks::Update();

    // Producers push all through the frame; the transparency pass drains it.
    Engine::GAPI->GetTransparencyQueue().BeginFrame();
    Engine::GAPI->GetTransparencyVobs().clear();

    // TODO: TODO: Hack for texture caching!
    zCTextureCacheHack::NumNotCachedTexturesInFrame = 0;

    // Re-Bind the default sampler-state in case it was overwritten
    GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
    GetContext()->CSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );

    // Update view distances (allocate fresh dynamic-ring slots for this frame;
    // the handles are stored and re-bound at the many later draw sites)
    static const float4 defaultInfiniteRange = float4( FLT_MAX, 0, 0, 0 );
    InfiniteRangeCB = AllocateDynamicCB( &defaultInfiniteRange, sizeof( defaultInfiniteRange ) );

    BindDynamicCBToPixelShader( 3, InfiniteRangeCB );

    const float4 outdoorSmallRange( rendererState.RendererSettings.OutdoorSmallVobDrawRadius, 0, 0, 0 );
    OutdoorSmallVobsCB = AllocateDynamicCB( &outdoorSmallRange, sizeof( outdoorSmallRange ) );

    const float4 outdoorRange( rendererState.RendererSettings.OutdoorVobDrawRadius, 0, 0, 0 );
    OutdoorVobsCB = AllocateDynamicCB( &outdoorRange, sizeof( outdoorRange ) );

    rendererState.RasterizerState.FrontCounterClockwise = false;
    rendererState.RasterizerState.SetDirty();

    if ( rendererState.RendererSettings.EnableShadows ) {
        ShadowMaps->PrepareRender();
    }

    // Indoor levels (mines, dungeons, ...) have no sky and no fog at all - ZenGin runs them with a
    // zCSkyControler_Indoor, which renders nothing, and oCGame::EnvironmentInit never sets up the
    // outdoor fog/farclip there. Tinting the background with the outdoor fog color would light up
    // every gap in the geometry with daylight, so those worlds get a plain black background instead.
    const bool isIndoorWorld = Engine::GAPI->IsIndoorWorld();

    RGResourceHandle colorResource = backBufferHandle;
    graph.AddPass( RG_PASS_NAME("Initialize Buffers"), [&]( RGBuilder& builder, RenderPass& pass ) {
        auto size = GetResolution();
        if ( rendererState.RendererSettings.RendererMode == GothicRendererSettings::E_RendererMode::RM_Deferred ) { 
            colorResource = builder.CreateTexture( { static_cast<uint32_t>(size.x), static_cast<uint32_t>(size.y), DXGI_FORMAT_ENGINE_DEFAULT, L"GBufferAlbedo" } );
        }

        builder.Write( colorResource );
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this, &rendererState, colorResource, isIndoorWorld](const RenderGraph& graph)->void {
            const Microsoft::WRL::ComPtr<ID3D11DeviceContext1>& context = GetContext();
            context->ClearDepthStencilView( DepthStencilBuffer->GetDepthStencilView().Get(), D3D11_CLEAR_DEPTH, 0, 0 );
            context->ClearDepthStencilView( m_SwapchainDepthStencilBuffer->GetDepthStencilView().Get(), D3D11_CLEAR_DEPTH, 0, 0 );

            const float clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
            context->ClearRenderTargetView( HDRBackBuffer->GetRenderTargetView().Get(), clearColor );
            context->ClearRenderTargetView( Backbuffer->GetRenderTargetView().Get(), clearColor );

            // MSAA buffers (Forward+ only) aren't part of the RenderGraph and so aren't covered by
            // the clears above; without this, subsamples never touched by opaque geometry this frame
            // (i.e. every edge/silhouette pixel) would keep resolving in stale data from past frames.
            if ( MSAADepthStencilBuffer ) {
                context->ClearDepthStencilView( MSAADepthStencilBuffer->GetDepthStencilView().Get(), D3D11_CLEAR_DEPTH, 0, 0 );
            }
            if ( MSAAColorBuffer ) {
                context->ClearRenderTargetView( MSAAColorBuffer->GetRenderTargetView().Get(), clearColor );
            }

            // Indoor worlds get a black background instead of the sky/fog tint (see isIndoorWorld above)
            float4 fogColor = isIndoorWorld
                ? float4( 0.0f, 0.0f, 0.0f, 0.0f )
                : float4( rendererState.RendererSettings.AtmosphericScattering
                    ? Engine::GAPI->GetSky()->GetWeatherFogColorMod( rendererState.RendererSettings.FogColorMod )
                    : rendererState.GraphicsState.FF_FogColor, 0.0f );
            GetContext()->ClearRenderTargetView( graph.GetPhysicalTexture( colorResource )->GetRenderTargetView().Get(), reinterpret_cast<const float*>(&fogColor) );
        };
    });

    RGResourceHandle normalsResource;
    RGResourceHandle specularResource;
    RGResourceHandle reactiveMaskResource;
    UpdateFarFieldBuffer();
    UpdateWorldWaveSources();
    // Re-evaluate active renderer each frame (allows runtime switching)
    SelectActiveRenderer();
    ActiveSceneRenderer->AddGeometryPasses( graph, *this,
        colorResource, velocityBufferHandle, backBufferHandle,
        normalsResource, specularResource, reactiveMaskResource );
    
    graph.AddPass( RG_PASS_NAME("Draw ParticleFX #1"), [&]( RGBuilder& builder, RenderPass& pass ) {
        // Setup / Declare
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this](const RenderGraph&)-> void {
            if ( !Engine::GAPI->GetRendererState().RendererSettings.DrawParticleEffects ) {
                return;
            }
            TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw ParticleFX #1" );
            std::vector<zCVob*> decals;
            zCCamera::GetCamera()->Activate();
            // Camera->Activate breaks viewport
            SetViewport( ViewportInfo( 0, 0, GetResolution() ) );

            Engine::GAPI->GetVisibleDecalList( decals );

            Engine::GAPI->ResetRenderStates();

            // Lit (alpha-tested, never blended) decals only; the rest is transparency-queue content.
            DrawDecalList( decals, true );
        };
    });    
    
    // Screen-space AO producer (fills an R8 mask sampled by the lighting pass, applied to
    // indirect light only). Deferred builds it here from GBuffer normals; Forward+ builds it
    // inside AddGeometryPasses and returns RG_INVALID_HANDLE.
    RGResourceHandle aoMaskResource = ActiveSceneRenderer->AddAmbientOcclusionPass(
        graph, *this, normalsResource );

    ActiveSceneRenderer->AddLightingPasses( graph, *this,
        colorResource, normalsResource, specularResource,
        backBufferHandle, aoMaskResource, m_FrameLights );

    // Ambient occlusion is now produced before lighting (AddAmbientOcclusionPass) and applied
    // to indirect light inside the lighting shaders — no post-lighting darkening pass here.
    // Shared state for PostFX composition pass
    ID3D11ShaderResourceView* compositionGodRaysSRV = nullptr;
    bool isOutdoor = Engine::GAPI->GetLoadedWorldInfo()->BspTree->GetBspTreeMode() == zBSP_MODE_OUTDOOR;
    bool compositionGodRays = (rendererState.RendererSettings.EnableGodRays && isOutdoor);
    bool compositionHeightFog = (rendererState.RendererSettings.DrawFog && isOutdoor);
    bool compositionActive = compositionGodRays || compositionHeightFog;

    // Note: the pass still runs for indoor worlds - DrawSky() has to call GSky::RenderSky() there to
    // keep the atmosphere constants (sun direction, wetness, ...) other passes read up to date, and
    // bails out before drawing anything.
    if ( rendererState.RendererSettings.DrawSky ) {
        graph.AddPass( RG_PASS_NAME( "Draw Sky" ), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Write( backBufferHandle );
            builder.Write( velocityBufferHandle );

            pass.m_executeCallback = [this, backBufferHandle, velocityBufferHandle]( const RenderGraph& graph )->void {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw Sky" );
                // Draw back of the sky if outdoor

                auto velocityBuffer = graph.GetPhysicalTexture( velocityBufferHandle );
                ID3D11RenderTargetView* rtvs[] = {
                    graph.GetPhysicalTexture(backBufferHandle)->GetRenderTargetView().Get(),
                    velocityBuffer ? velocityBuffer->GetRenderTargetView().Get() : nullptr,
                };
                GetContext()->OMSetRenderTargets(std::size(rtvs), rtvs, GetDepthBuffer()->GetDepthStencilView().Get());

                SetupVS_ExConstantBuffer(); // required for motion vectors
                DrawSky();
            };
        } );
    }

    // Sky motion vectors. Has to come after Draw Sky (it keys off the finished depth buffer) but before
    // anything that would rasterize over the sky, and only when the velocity buffer has a consumer at all.
    if ( IsVelocityBufferInUse() ) {
        graph.AddPass( RG_PASS_NAME( "Sky Velocity" ), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Write( velocityBufferHandle );

            pass.m_executeCallback = [this, velocityBufferHandle]( const RenderGraph& graph )->void {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Sky Velocity" );
                RenderSkyVelocity( graph.GetPhysicalTexture( velocityBufferHandle ) );
            };
        } );
    }

    // Before water, fog and mist, so those cover a multiply decal exactly like the surface it lies on
    if ( rendererState.RendererSettings.DrawParticleEffects ) {
        graph.AddPass( RG_PASS_NAME( "Draw Multiply Decals" ), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this, backBufferHandle]( const RenderGraph& graph ) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw Multiply Decals" );
                GetContext()->PSSetShaderResources( 0, 4, s_nullSRVs ); // depth may still be bound as SRV
                GetContext()->OMSetRenderTargets( 1, graph.GetPhysicalTexture( backBufferHandle )->GetRenderTargetView().GetAddressOf(),
                    DepthStencilBuffer->GetDepthStencilView().Get() );
                zCCamera::GetCamera()->Activate();
                SetViewport( ViewportInfo( 0, 0, GetResolution() ) );
                DrawMultiplyDecals();
                SetDefaultStates();
            };
        } );
    }

    // Water has to draw (and depth-write its z-prepass) before the particle pass below: particles
    // never write depth, so if they drew first the water blend pass would have no depth info about
    // them and would always composite over them, even when a particle (e.g. a held fireball) is
    // actually closer to the camera than the water surface and should occlude it instead.
    // Low clouds: the half-resolution layer is marched before water, which reflects it, and blended in after the fog
    const bool lowClouds = !FeatureLevel10Compatibility && Engine::GAPI->GetSky()->AreLowCloudsVisible();
    RGResourceHandle lowCloudLayerHandle = RG_INVALID_HANDLE;
    RGResourceHandle lowCloudDepthHandle = RG_INVALID_HANDLE;
    RGResourceHandle skyLowCloudHandle = RG_INVALID_HANDLE;
    if ( lowClouds ) {
        const INT2 layerSize( std::max( 1, ( GetResolution().x + 1 ) / 2 ), std::max( 1, ( GetResolution().y + 1 ) / 2 ) );
        graph.AddPass( RG_PASS_NAME("Generate Low Clouds"), [&]( RGBuilder& builder, RenderPass& pass ) {
            const uint32_t w = static_cast<uint32_t>( layerSize.x );
            const uint32_t h = static_cast<uint32_t>( layerSize.y );
            lowCloudLayerHandle = builder.CreateTexture( { w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, L"LowCloudLayer" } );
            lowCloudDepthHandle = builder.CreateTexture( { w, h, DXGI_FORMAT_R32_FLOAT, L"LowCloudDepth" } );
            skyLowCloudHandle = builder.CreateTexture( { w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, L"SkyLowCloudLayer" } );
            builder.Write( lowCloudLayerHandle );
            builder.Write( lowCloudDepthHandle );
            builder.Write( skyLowCloudHandle );

            pass.m_executeCallback = [this, layerSize, lowCloudLayerHandle, lowCloudDepthHandle, skyLowCloudHandle]( const RenderGraph& graph ) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Generate Low Clouds" );
                auto* layer = graph.GetPhysicalTexture( lowCloudLayerHandle );
                auto* depth = graph.GetPhysicalTexture( lowCloudDepthHandle );
                auto* sky = graph.GetPhysicalTexture( skyLowCloudHandle );
                if ( !layer || !depth || !sky ) return;
                PfxRenderer->RenderLowCloudLayer( layer->GetRenderTargetView().Get(), depth->GetRenderTargetView().Get(),
                    sky->GetRenderTargetView().Get(), layerSize, GetDepthBuffer()->GetShaderResView().Get() );
            };
        } );
    }

    // Fog zone volumes (FogZones.h): the same half-resolution scheme, blended in after the low clouds
    const bool fogZones = !FeatureLevel10Compatibility && PfxRenderer->PrepareFogZones() > 0;
    // Inside a _SUB zone the composite also dims the sky and the view out of it, mist or not
    const bool fogZoneComposite = fogZones || ( !FeatureLevel10Compatibility && PfxRenderer->FogZoneSubView() );
    RGResourceHandle fogZoneLayerHandle = RG_INVALID_HANDLE;
    RGResourceHandle fogZoneDepthHandle = RG_INVALID_HANDLE;
    if ( fogZones ) {
        const INT2 layerSize( std::max( 1, ( GetResolution().x + 1 ) / 2 ), std::max( 1, ( GetResolution().y + 1 ) / 2 ) );
        graph.AddPass( RG_PASS_NAME("Generate Fog Zones"), [&]( RGBuilder& builder, RenderPass& pass ) {
            const uint32_t w = static_cast<uint32_t>( layerSize.x );
            const uint32_t h = static_cast<uint32_t>( layerSize.y );
            fogZoneLayerHandle = builder.CreateTexture( { w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, L"FogZoneLayer" } );
            fogZoneDepthHandle = builder.CreateTexture( { w, h, DXGI_FORMAT_R32_FLOAT, L"FogZoneDepth" } );
            builder.Write( fogZoneLayerHandle );
            builder.Write( fogZoneDepthHandle );

            pass.m_executeCallback = [this, layerSize, fogZoneLayerHandle, fogZoneDepthHandle]( const RenderGraph& graph ) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Generate Fog Zones" );
                auto* layer = graph.GetPhysicalTexture( fogZoneLayerHandle );
                auto* depth = graph.GetPhysicalTexture( fogZoneDepthHandle );
                if ( !layer || !depth ) return;
                PfxRenderer->RenderFogZoneLayer( layer->GetRenderTargetView().Get(), depth->GetRenderTargetView().Get(),
                    layerSize, GetDepthBuffer()->GetShaderResView().Get() );
            };
        } );
    }

    graph.AddPass( RG_PASS_NAME("DrawWaterSurfaces"), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Read( backBufferHandle );
        builder.Write( backBufferHandle );
        if ( lowClouds ) builder.Read( lowCloudLayerHandle );

        pass.m_executeCallback = [this, lowClouds, lowCloudLayerHandle](const RenderGraph& graph) {
            auto* cloudLayer = lowClouds ? graph.GetPhysicalTexture( lowCloudLayerHandle ) : nullptr;
            WaterLowCloudSRV = cloudLayer ? cloudLayer->GetShaderResView().Get() : nullptr;
            SetViewport( ViewportInfo( 0, 0, GetResolution() ) );
            DrawWaterSurfaces();
            WaterLowCloudSRV = nullptr;
        };
    });

    // Fog and god rays run BEFORE anything transparent. The fullscreen pass fogs by the depth of the
    // opaque surface behind a pixel, which for a flame or a decal against the sky is the far plane -
    // it dimmed them to ~15% and left a hard edge along every silhouette. Everything drawn from here
    // on fogs itself from its own depth instead (BindTransparencyFog / Shaders/TransparencyFog.h).
    if (rendererState.RendererSettings.DrawFog &&
                Engine::GAPI->GetLoadedWorldInfo()->BspTree->GetBspTreeMode() ==
                zBSP_MODE_OUTDOOR && !compositionActive) {
        // Standalone heightfog pass — only used when composition is not active (shouldn't happen
        // when DrawFog is on, but kept as fallback for FL10 or edge cases)
        graph.AddPass( RG_PASS_NAME("Draw Heightfog"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this](const RenderGraph&) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw Heightfog" );
                PfxRenderer->RenderHeightfog();
            };
        });
    }
    
    if (rendererState.RendererSettings.EnableGodRays &&
        Engine::GAPI->GetLoadedWorldInfo()->BspTree->GetBspTreeMode() ==
        zBSP_MODE_OUTDOOR) {
        if ( compositionActive ) {
            // GodRays compute-only pass — writes to pool texture, skips the final additive blit
            graph.AddPass( RG_PASS_NAME("GodRays Compute"), [&]( RGBuilder& builder, RenderPass& pass ) {
                builder.Read( backBufferHandle );

                pass.m_executeCallback = [this, backBufferHandle, &compositionGodRaysSRV](const RenderGraph& graph) {
                    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw GodRays (Compute)" );

                    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
                    GetContext()->PSSetShaderResources( 5, 1, srv.GetAddressOf() );

                    auto backbufferResource = graph.GetPhysicalTexture(backBufferHandle);
                    PfxRenderer->RenderGodRaysToTexture(
                        backbufferResource->GetShaderResView().Get(),
                        GetDepthBuffer()->GetShaderResView().Get(),
                        &compositionGodRaysSRV);
                    GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
                };
            });
        } else {
            // Standalone GodRays pass (fallback when composition is not active)
            graph.AddPass( RG_PASS_NAME("Draw Godrays"), [&]( RGBuilder& builder, RenderPass& pass ) {
                builder.Read( normalsResource );
                builder.Read( backBufferHandle );
                builder.Write( backBufferHandle );

                pass.m_executeCallback = [this, backBufferHandle, normalsResource](const RenderGraph& graph) {
                    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw GodRays" );
                    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
                    GetContext()->PSSetShaderResources( 5, 1, srv.GetAddressOf() );

                    auto backbufferResource = graph.GetPhysicalTexture(backBufferHandle);
                    auto normalsTexture = graph.GetPhysicalTexture(normalsResource);

                    PfxRenderer->RenderGodRays(backbufferResource->GetShaderResView().Get(), normalsTexture->GetShaderResView().Get());
                    GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
                };
            });
        }
    }

    // PostFX Composition pass — merges HeightFog and GodRays in a single full-screen blit
    if ( compositionActive ) {
        graph.AddPass( RG_PASS_NAME("PostFX Composition"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this, backBufferHandle, compositionHeightFog,
                                      &compositionGodRaysSRV](const RenderGraph& graph) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::PostFX Composition" );

                auto backBuffer = graph.GetPhysicalTexture(backBufferHandle);

                // Blended in place - no scene copy. (AO is applied in the lighting pass now.)
                ID3D11ShaderResourceView* depthSRV = compositionHeightFog ? GetDepthBuffer()->GetShaderResView().Get() : nullptr;

                PfxRenderer->RenderPostFXComposition(
                    backBuffer->GetRenderTargetView().Get(),
                    nullptr,
                    compositionGodRaysSRV,
                    depthSRV );

                GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
            };
        });
    }
    
    if ( lowClouds ) {
        graph.AddPass( RG_PASS_NAME("Composite Low Clouds"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( lowCloudLayerHandle );
            builder.Read( lowCloudDepthHandle );
            builder.Read( skyLowCloudHandle );
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this, backBufferHandle, lowCloudLayerHandle, lowCloudDepthHandle, skyLowCloudHandle]( const RenderGraph& graph ) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Composite Low Clouds" );
                auto* backBuffer = graph.GetPhysicalTexture( backBufferHandle );
                auto* layer = graph.GetPhysicalTexture( lowCloudLayerHandle );
                auto* depth = graph.GetPhysicalTexture( lowCloudDepthHandle );
                auto* sky = graph.GetPhysicalTexture( skyLowCloudHandle );
                if ( !backBuffer || !layer || !depth || !sky ) return;
                PfxRenderer->CompositeLowClouds( backBuffer->GetRenderTargetView().Get(), layer->GetShaderResView().Get(),
                    depth->GetShaderResView().Get(), sky->GetShaderResView().Get(), GetDepthBuffer()->GetShaderResView().Get() );
            };
        } );
    }

    if ( fogZoneComposite ) {
        graph.AddPass( RG_PASS_NAME("Composite Fog Zones"), [&]( RGBuilder& builder, RenderPass& pass ) {
            if ( fogZones ) {
                builder.Read( fogZoneLayerHandle );
                builder.Read( fogZoneDepthHandle );
            }
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this, backBufferHandle, fogZoneLayerHandle, fogZoneDepthHandle]( const RenderGraph& graph ) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Composite Fog Zones" );
                auto* backBuffer = graph.GetPhysicalTexture( backBufferHandle );
                auto* layer = fogZoneLayerHandle != RG_INVALID_HANDLE ? graph.GetPhysicalTexture( fogZoneLayerHandle ) : nullptr;
                auto* depth = fogZoneDepthHandle != RG_INVALID_HANDLE ? graph.GetPhysicalTexture( fogZoneDepthHandle ) : nullptr;
                if ( !backBuffer ) return;
                PfxRenderer->CompositeFogZones( backBuffer->GetRenderTargetView().Get(), layer ? layer->GetShaderResView().Get() : nullptr,
                    depth ? depth->GetShaderResView().Get() : nullptr, GetDepthBuffer()->GetShaderResView().Get() );
            };
        } );
    }

    graph.AddPass( RG_PASS_NAME("Reset RenderTargets (Fog)"), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Write( backBufferHandle );
        pass.m_executeCallback = [this, backBufferHandle](const RenderGraph& graph) {
            auto backBuffer = graph.GetPhysicalTexture(backBufferHandle);
            GetContext()->OMSetRenderTargets( 1, backBuffer->GetRenderTargetView().GetAddressOf(),
                DepthStencilBuffer->GetDepthStencilView().Get() );
            SetViewport( ViewportInfo( 0, 0, GetResolution() ) );
        };
    });

    if ( rendererState.RendererSettings.SoftAlphaEdges && !MSAADepthStencilBuffer ) {   // MSAA covers the edges itself
        graph.AddPass( RG_PASS_NAME("Alpha Rims"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );
            pass.m_executeCallback = [this]( const RenderGraph& ) { DrawAlphaRims(); };
        });
    }

    graph.AddPass( RG_PASS_NAME("Draw ParticlesSimple"), [&]( RGBuilder& builder, RenderPass& pass ) {
        auto size = GetResolution();

        auto particleColorHandle = builder.CreateTexture( { static_cast<uint32_t>(size.x), static_cast<uint32_t>(size.y), DXGI_FORMAT_ENGINE_DEFAULT, L"PfxColor" } );
        auto particleDistortionHandle = builder.CreateTexture({ static_cast<uint32_t>(size.x), static_cast<uint32_t>(size.y), DXGI_FORMAT_R8G8B8A8_SNORM, L"PfxDistortion" });

        builder.Write( particleColorHandle );
        builder.Write( particleDistortionHandle );
        builder.Read( particleColorHandle );
        builder.Read( particleDistortionHandle );
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this, particleColorHandle, particleDistortionHandle](const RenderGraph& graph) {
            TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw ParticlesSimple" );

            Engine::GAPI->ResetRenderStates();
            Engine::GAPI->DrawParticlesSimple();

            // The two refraction targets are engine-owned (render-graph physical textures); draw the
            // collected particle instances into them directly instead of routing them through GothicAPI.
            DrawFrameParticles(
                Engine::GAPI->GetFrameParticles(),
                Engine::GAPI->GetFrameParticleInfo(),
                graph.GetPhysicalTexture( particleColorHandle ),
                graph.GetPhysicalTexture( particleDistortionHandle ) );
        };
    });
    
    graph.AddPass( RG_PASS_NAME("Draw SkeletalVN"), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Read( backBufferHandle );
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this](const RenderGraph&) {
            TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw SkeletalVN" );

            Engine::GAPI->DrawSkeletalVN();   // ghosts themselves are transparency-queue content

            // for Post-Processing FX we use the full viewport for now
            // TODO: introduce UV-scaling to PostFX
            SetViewport( ViewportInfo( 0, 0, GetResolution() ) );
        };
    });

    // Everything alpha-blended in one back-to-front pass: after the opaque scene, sky, water and the fog
    // pass. Each run binds its own fog mode (BindTransparencyFog) so the surfaces fog by their own depth.
    graph.AddPass( RG_PASS_NAME( "Draw Transparency" ), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Read( backBufferHandle );
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this, backBufferHandle]( const RenderGraph& graph ) {
            // Bind depth explicitly: passes inherit OM state, and a preceding PfxRenderer blit can
            // leave an RTV with no DSV, silently killing depth testing here.
            auto backBuffer = graph.GetPhysicalTexture( backBufferHandle );
            GetContext()->PSSetShaderResources( 0, 4, s_nullSRVs ); // depth may still be bound as SRV
            GetContext()->OMSetRenderTargets( 1, backBuffer->GetRenderTargetView().GetAddressOf(),
                DepthStencilBuffer->GetDepthStencilView().Get() );

            zCCamera::GetCamera()->Activate();
            // Camera->Activate breaks the viewport
            SetViewport( ViewportInfo( 0, 0, GetResolution() ) );

            CollectTransparencyQueue();
            DrawTransparencyQueue();
        };
    } );

    if (Engine::GAPI->GetRainFXWeight() > 0.0f) {
        if ( FeatureLevel10Compatibility || Engine::GAPI->GetRendererState().RendererSettings.DrawRainThroughTransformFeedback ) {
            graph.AddPass( RG_PASS_NAME("Draw Rain"), [&]( RGBuilder& builder, RenderPass& pass ) {
                builder.Read( backBufferHandle );
                builder.Write( reactiveMaskResource );
                builder.Write( backBufferHandle );

                pass.m_executeCallback = [this, backBufferHandle, reactiveMaskResource](const RenderGraph& g) {
                    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw Rain" );
                    
                    auto reactiveMask = g.GetPhysicalTexture(reactiveMaskResource);
                    ID3D11RenderTargetView* rtvs[] = {
                        g.GetPhysicalTexture(backBufferHandle)->GetRenderTargetView().Get(),
                        reactiveMask ? reactiveMask->GetRenderTargetView().Get() : nullptr,
                    };
                    Context->OMSetRenderTargets(std::size(rtvs), rtvs, DepthStencilBuffer->GetDepthStencilView().Get() );

                    Effects->DrawRain();
                };
            });
        } else {
            graph.AddPass( RG_PASS_NAME("Draw Rain CS"), [&]( RGBuilder& builder, RenderPass& pass ) {
                builder.Read( backBufferHandle );
                builder.Write( reactiveMaskResource );
                builder.Write( backBufferHandle );

                pass.m_executeCallback = [this, backBufferHandle, reactiveMaskResource](const RenderGraph& g) {
                    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw Rain (CS)" );
                    auto reactiveMask = g.GetPhysicalTexture( reactiveMaskResource );
                    ID3D11RenderTargetView* rtvs[] = {
                        g.GetPhysicalTexture(backBufferHandle)->GetRenderTargetView().Get(),
                        reactiveMask ? reactiveMask->GetRenderTargetView().Get() : nullptr,
                    };
                    Context->OMSetRenderTargets(std::size(rtvs), rtvs, DepthStencilBuffer->GetDepthStencilView().Get() );
                    Effects->DrawRain_CS();
                };
            });
        }
    }
    
    graph.AddPass( RG_PASS_NAME("Reset RenderTargets"), [&]( RGBuilder& builder, RenderPass& pass )
    {
        builder.Write( backBufferHandle );
        pass.m_executeCallback = [this, backBufferHandle](const RenderGraph& graph) {
            BindTransparencyFog( ETransparencyFog::Off );
            // Transparency leaves blending on; the blits below (scale, HDR-off copy) must not inherit it.
            SetDefaultStates();
            auto backBuffer = graph.GetPhysicalTexture(backBufferHandle);
            GetContext()->OMSetRenderTargets( 1, backBuffer->GetRenderTargetView().GetAddressOf(),
                DepthStencilBuffer->GetDepthStencilView().Get() );

            // Set viewport for gothics rendering
            SetViewport( ViewportInfo( 0, 0, GetResolution() ) );
        };
    });
    
    
    // NOTE: Depth of Field, Bloom and HDR/Tonemapping are Post-processing "B" effects and now run
    // AFTER upscaling (at presentation resolution) — see the relocated passes near the end of this
    // function, after the upscaling pass.

    // Draw debug lines
    graph.AddPass( RG_PASS_NAME("Draw Debug Lines"), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this](const RenderGraph&) {
            TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw Debug Lines" );
            LineRenderer->Flush();
            LineRenderer->FlushScreenSpace();
        };
    } );

    // Draw debug lines
    graph.AddPass( RG_PASS_NAME("PostFX Viewport"), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this](const RenderGraph&) {
            // Set viewport for gothics rendering
            SetViewport( ViewportInfo( 0, 0, GetResolution() ) );
        };
    } );

    if ( rendererState.RendererSettings.AntiAliasingMode 
        == GothicRendererSettings::AA_TAA ) {
        // TAA before any HDR stuff
        graph.AddPass( RG_PASS_NAME("Render TAA"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( velocityBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this, &rendererState, velocityBufferHandle](const RenderGraph& graph) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Render TAA" );

                auto velocityBufferTex = graph.GetPhysicalTexture( velocityBufferHandle );
                // The resolve can't write the scene it gathers from, so it writes the partner, which then
                // becomes the scene. Without a partner it copies back instead.
                RenderToTextureBuffer* swapTarget = GetHDRBackBufferSwap();
                ID3D11UnorderedAccessView* sceneOutUAV = swapTarget ? swapTarget->GetUnorderedAccessView().Get() : nullptr;
                const bool resolved = XR_SUCCESS == PfxRenderer->RenderTAA(
                    rendererState.RendererSettings.DebugSettings.TAA.DepthMotionVectors
                        ? nullptr
                        : velocityBufferTex->GetShaderResView(), sceneOutUAV );
                // Only swap when the dispatch actually wrote the partner.
                if ( sceneOutUAV && resolved ) SwapHDRBackBuffer();
                GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
            };
        } );
    }

    // Bloom and HDR/Tonemapping relocated to after upscaling (Post-processing B) — see below.

    if ( rendererState.RendererSettings.AntiAliasingMode
        == GothicRendererSettings::AA_SMAA ) {
        // SMAA should be applied before any sharpening
        graph.AddPass( RG_PASS_NAME("Render SMAA"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this, backBufferHandle](const RenderGraph& graph) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Render SMAA" );
                auto backbufferTex = graph.GetPhysicalTexture( backBufferHandle );
                // Resolve into the ping-pong partner and make it the scene; without one SMAA copies back.
                RenderToTextureBuffer* swapTarget = GetHDRBackBufferSwap();
                const bool resolved = XR_SUCCESS == PfxRenderer->RenderSMAA(
                    backbufferTex->GetShaderResView().Get(),
                    swapTarget ? swapTarget->GetRenderTargetView().Get() : nullptr );
                if ( swapTarget && resolved ) SwapHDRBackBuffer();
                GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
            };
        } );
    }
    
    graph.AddPass( RG_PASS_NAME("Reset Viewport"), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this](const RenderGraph&) {
            GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );

            PresentPending = true;
        };
    } );

    // If we currently are underwater, then draw underwater effects
    if ( Engine::GAPI->IsUnderWater() ) {
        graph.AddPass( RG_PASS_NAME("Draw UnderwaterFX"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this](const RenderGraph&) {
                TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw UnderwaterFX" );
                DrawUnderwaterEffects();
            };
        } );
    }

    graph.AddPass( RG_PASS_NAME("Prepare finalize frame"), [&]( RGBuilder& builder, RenderPass& pass ) {
        builder.Write( backBufferHandle );

        pass.m_executeCallback = [this](const RenderGraph&) {
            // Clear here to get a working depthbuffer but no interferences with world
            // geometry for gothic UI-Rendering
            GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(), nullptr );

            // Store the current depth state to the copy buffer before clear
            CopyDepthStencil();
        };
    } );

    // Upscaling writes the (native-resolution) pre-tonemap HDR scene into UpscaledHDRBuffer.
    const bool isUpscaling = u.AddUpscalingPass( graph,
        *this,
        UpscaledHDRBuffer ? UpscaledHDRBuffer->GetRenderTargetView().Get() : nullptr,
        backBufferHandle,
        DepthStencilBufferCopy->GetShaderResView().Get(),
        velocityBufferHandle,
        reactiveMaskResource );

    // Before returning to gothics UI, set render target to backbuffer
    {
        // Determine the native-resolution HDR buffer that Post-processing B (DoF, Bloom, HDR tonemap)
        // runs on, per AMD's FSR frame-placement guidance:
        //   - upscaling active            -> FSR already wrote UpscaledHDRBuffer
        //   - scaled but no FSR upscaler  -> bilinear (re)scale HDRBackBuffer into UpscaledHDRBuffer
        //   - 100% and no upscaling       -> operate directly on the render-res HDRBackBuffer
        const bool scaled = rendererState.RendererSettings.ResolutionScalePercent != 100;
        // Resolved per pass at EXECUTE time, not captured here: TAA/SMAA/particles can swap the HDR scene
        // target after this line runs but before any of the passes below do.
        const bool sceneIsUpscaled = isUpscaling || scaled;
        auto sceneHDRAt = [this, sceneIsUpscaled]() {
            return sceneIsUpscaled ? UpscaledHDRBuffer.get() : HDRBackBuffer.get();
        };

        if ( !isUpscaling && scaled ) {
            graph.AddPass( RG_PASS_NAME("Scale into HDR buffer"), [&]( RGBuilder& builder, RenderPass& pass ) {
                builder.Read( backBufferHandle );
                builder.Write( backBufferHandle );

                pass.m_executeCallback = [this, backBufferHandle](const RenderGraph& graph) {
                    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Scale into HDR buffer" );
                    auto backbufferTex = graph.GetPhysicalTexture( backBufferHandle );
                    GetContext()->PSSetSamplers( 0, 1, LinearSamplerState.GetAddressOf() );
                    PfxRenderer->CopyTextureToRTV( backbufferTex->GetShaderResView(), UpscaledHDRBuffer->GetRenderTargetView(), GetBackbufferResolution() );
                };
            } );
        }

        // --- Post-processing B: runs at presentation resolution, in pre-tonemap HDR space ---
        if ( rendererState.RendererSettings.EnableDoF ) {
            graph.AddPass( RG_PASS_NAME("Draw DepthOfField"), [&]( RGBuilder& builder, RenderPass& pass ) {
                builder.Read( backBufferHandle );
                builder.Write( backBufferHandle );

                pass.m_executeCallback = [this, sceneHDRAt](const RenderGraph&) {
                    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Draw DepthOfField" );
                    RenderToTextureBuffer* sceneHDR = sceneHDRAt();
                    // Depth is render-resolution; DoF samples it with normalized UVs.
                    PfxRenderer->RenderDepthOfField(
                        sceneHDR->GetRenderTargetView().Get(),
                        sceneHDR->GetShaderResView().Get(),
                        DepthStencilBufferCopy->GetShaderResView().Get(),
                        GetBackbufferResolution() );
                };
            } );
        }

        if ( rendererState.RendererSettings.EnableBloom && !FeatureLevel10Compatibility ) {
            graph.AddPass( RG_PASS_NAME("Render Bloom"), [&]( RGBuilder& builder, RenderPass& pass ) {
                builder.Read( backBufferHandle );
                builder.Write( backBufferHandle );

                pass.m_executeCallback = [this, sceneHDRAt](const RenderGraph&) {
                    RenderToTextureBuffer* sceneHDR = sceneHDRAt();
                    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Render Bloom" );
                    PfxRenderer->RenderBloom( sceneHDR->GetRenderTargetView().Get(), sceneHDR->GetShaderResView().Get(), GetBackbufferResolution() );
                };
            } );
        }

        m_WorldImageUpscaled = sceneIsUpscaled;
        m_WorldImageSharpened = isUpscaling;   // the upscaler ran its own RCAS
        graph.AddPass( RG_PASS_NAME("Resolve to backbuffer"), [&]( RGBuilder& builder, RenderPass& pass ) {
            builder.Read( backBufferHandle );
            builder.Write( backBufferHandle );

            pass.m_executeCallback = [this](const RenderGraph&) { ResolveWorldImage( true ); };
        } );

        graph.Compile();
        graph.Execute();

        // Store view-projection matrix only after the rendergraph, or else parts after geometry have wrong motion vectors
        StorePrevViewProjMatrix();
        m_WorldImageReady = true;
        ++m_WorldDraws;
        
        GetContext()->ClearDepthStencilView( DepthStencilBuffer->GetDepthStencilView().Get(), D3D11_CLEAR_DEPTH, 0, 0 );
        GetContext()->ClearDepthStencilView( m_SwapchainDepthStencilBuffer->GetDepthStencilView().Get(), D3D11_CLEAR_DEPTH, 0, 0 );
        SetDefaultStates();

        // Below this, we assume UI/HUD rendering
        rendererState.RendererInfo.RenderStage = STAGE_DRAW_HUD;

        SetViewport( ViewportInfo( 0, 0, GetBackbufferResolution() ) );
        UpdateZEngineViewport();

        GetContext()->OMSetRenderTargets( 1, Backbuffer->GetRenderTargetView().GetAddressOf(), nullptr );
    }

    // Disable culling for ui rendering(Sprite from LeGo needs it since it use CCW instead of CW order)
    SetDefaultStates();
    rendererState.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    rendererState.RasterizerState.SetDirty();
    UpdateRenderStates();
    GetContext()->PSSetSamplers( 0, 1, ClampSamplerState.GetAddressOf() );

    // Save screenshot if wanted
    if ( SaveScreenshotNextFrame ) {
        SaveScreenshot();
        SaveScreenshotNextFrame = false;
    }

    // Reset Render States for HUD
    Engine::GAPI->ResetRenderStates();
    return XR_SUCCESS;
}

void D3D11GraphicsEngine::SetupVS_ExMeshDrawCall() {
    UpdateRenderStates();

    if ( ActiveVS ) {
        ActiveVS->Apply();
    }
    if ( ActivePS ) {
        ActivePS->Apply();
    }

    D3D11PipelineStateCache::SetPrimitiveTopology( GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
}

void D3D11GraphicsEngine::PreparePerFrameConstantBuffer(VS_ExConstantBuffer_PerFrame& cb)
{
    if ( auto replacement = Engine::GAPI->GetCameraReplacementPtr() ) {
        const auto& view = replacement->ViewReplacement;
        const auto& proj = replacement->ProjectionReplacement;

        cb.View = view;
        cb.Projection = proj;
        XMStoreFloat4x4( &cb.ViewProj, XMMatrixMultiply( XMLoadFloat4x4( &proj ), XMLoadFloat4x4( &view ) ) );
        cb.PrevViewProj 
            = cb.UnjitteredViewProj 
            = cb.ViewProj;
        return;
    }
    const auto& view = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const auto& proj = Engine::GAPI->GetProjectionMatrix();

    cb.View = view;
    cb.Projection = proj;
    XMStoreFloat4x4( &cb.ViewProj, XMMatrixMultiply( XMLoadFloat4x4( &proj ), XMLoadFloat4x4( &view ) ) );
    cb.PrevViewProj = m_PrevViewProjMatrix;
    
    // Get unjittered ViewProj for velocity calculation
    if ( PfxRenderer && PfxRenderer->GetTAAEffect() ) {
        cb.UnjitteredViewProj = PfxRenderer->GetTAAEffect()->GetUnjitteredViewProj();
    } else {
        // If TAA not active, ViewProj is already unjittered
        cb.UnjitteredViewProj = cb.ViewProj;
    }
}

void D3D11GraphicsEngine::SetupVS_ExConstantBuffer() {
    VS_ExConstantBuffer_PerFrame cb;
    PreparePerFrameConstantBuffer(cb);
    ActiveVS->UpdateBuffer(0, &cb, sizeof(cb));
}

void D3D11GraphicsEngine::SetupVS_ExPerInstanceConstantBuffer() {
    auto world = Engine::GAPI->GetRendererState().TransformState.TransformWorld;

    VS_ExConstantBuffer_PerInstance cb = {};
    cb.World = world;

    ActiveVS->UpdateBuffer(1, &cb, sizeof(cb));
}

bool SectionRenderlistSortCmp( std::pair<float, WorldMeshSectionInfo*>& a,
    std::pair<float, WorldMeshSectionInfo*>& b ) {
    return a.first < b.first;
}

// Sets the color space for the swap chain in order to handle HDR output.
void D3D11GraphicsEngine::UpdateColorSpace_SwapChain()
{
    Microsoft::WRL::ComPtr<IDXGISwapChain3> SwapChain3;
    if ( FAILED( SwapChain.As( &SwapChain3 ) ) ) {
        return;
    }

    bool isDisplayHDR10 = false;
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if ( m_HDR ) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        if ( SUCCEEDED( SwapChain3->GetContainingOutput( output.GetAddressOf() ) ) ) {
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            if ( SUCCEEDED( output.As( &output6 ) ) ) {
                DXGI_OUTPUT_DESC1 desc;
                output6->GetDesc1( &desc );
                if ( desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ) {
                    // Display output is HDR10.
                    isDisplayHDR10 = true;
                }
            }
        }
    }

    if ( isDisplayHDR10 ) {
        switch ( GetBackBufferFormat() ) {
        case DXGI_FORMAT_R11G11B10_FLOAT: //origial DXGI_FORMAT_R10G10B10A2_UNORM
            // The application creates the HDR10 signal.
            colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            break;

        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            // The system creates the HDR10 signal; application uses linear values.
            colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
            break;

        default:
            break;
        }
    }

    UINT colorSpaceSupport = 0;
    if ( SUCCEEDED( SwapChain3->CheckColorSpaceSupport( colorSpace, &colorSpaceSupport ) )
        && (colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ) {
        SwapChain3->SetColorSpace1( colorSpace );
        Logging::Inf( "Using HDR Monitor ColorSpace" );
    }
}

/** One run of alpha-blended world mesh sections, in queue order. All three variants share this body;
    BindShaderForTexture picks the pixel shader from MaterialInfo::MaterialType. */
void D3D11GraphicsEngine::DrawWorldTransparencyRun( std::span<const TransparentItem> items,
    EWorldTransparencyVariant variant ) {
    if ( items.empty() ) {
        return;
    }

    if ( variant == EWorldTransparencyVariant::Portal &&
        !Engine::GAPI->GetRendererState().RendererSettings.DrawG1ForestPortals ) {
        return;
    }

    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::DrawWorldTransparencyRun" );

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    SetDefaultStates();
    Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_BACK;
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();

    SetActivePixelShader( PShaderID::PS_Diffuse );
    // Wrapped world mesh is packed (36 B) — decode with VS_ExPacked.
    SetActiveVertexShader( VShaderID::VS_ExPacked );

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    // Set constant buffer
    ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

    GSky* sky = Engine::GAPI->GetSky();
    ActivePS->UpdateBuffer("Atmosphere", &sky->GetAtmosphereCB(), sizeof(sky->GetAtmosphereCB()));

    const XMMATRIX identityMatrix = XMMatrixIdentity();
    ActiveVS->UpdateBuffer("Matrices_PerInstances", &identityMatrix, sizeof(identityMatrix));

    BindDynamicCBToPixelShader( 3, InfiniteRangeCB );

    // Bind wrapped mesh vertex buffers (packed 36-byte stream + 32-bit indices)
    BindWrappedWorldMeshPacked( Engine::GAPI->GetWrappedWorldMesh() );

    int lastAlphaFunc = 0;

    // Draw the list
    PsSimpleFFdata ffdata = { };
    ffdata.textureFactor = float4( 1.0f, 1.0f, 1.0f, 1.0f );

    // Stand-in for the lighting these unlit surfaces never get; 1.0 in daylight. See GetSkyDayFactor.
    const float skyLight = Engine::GAPI->GetSkyDayFactor();
    const bool ignoreSunWorld = !Engine::GAPI->IsIndoorWorld();   // ignoreSunLight only counts outdoors

    // Env-map overlay stage. Simple variant only - portals/foam are their own effects.
    const bool envMapEnabled = variant == EWorldTransparencyVariant::Normal;
    PsEnvMapData envData = { };
    if ( envMapEnabled ) {
        Engine::GAPI->GetInverseViewMatrixXM( &envData.InvView );
    }
    bool envCubeBound = false;

    void* lastTex = nullptr;
    void* lastMat = nullptr;
    for ( auto const& item : items ) {
        auto const& [meshKey, meshInfo] = queue.GetWorldMesh( item );
        zCMaterial* const mat = meshKey.Material;
        if ( !mat ) {
            continue;
        }
        if ( zCTexture* texture = mat->GetAniTexture() ) {
            if ( texture->CacheIn( 0.6f ) != zRES_CACHED_IN ) {
                // Draw what? black? :)
                continue;
            }

            MyDirectDrawSurface7* surface = texture->GetSurface();
            ID3D11ShaderResourceView* srv[3];

            // Get diffuse and normalmap
            srv[0] = GetSrvFromGfx( surface->GetEngineTexture() )
                ;
            srv[1] = GetSrvFromGfx( surface->GetNormalmap() );
            srv[2] = GetSrvFromGfx( surface->GetFxMap() );

            int alphaFunc = mat->GetAlphaFunc();

            if ( alphaFunc == 0 ) {
                alphaFunc = zColor( mat->GetColor() ).bgra.alpha < 255
                    ? zMAT_ALPHA_FUNC_BLEND
                    : zMAT_ALPHA_FUNC_MAT_DEFAULT;
            }

            if ( lastTex != texture ) {
                GetContext()->PSSetShaderResources( 0, 3, srv );
                lastTex = texture;
            }

            if ( lastMat != mat ) {
                //Get the right shader for it
                BindShaderForTexture( texture, false, alphaFunc, meshKey.Info->MaterialType );
                lastMat = mat;
            }

            // Check for alphablending on world mesh
            if ( lastAlphaFunc != alphaFunc ) {
                switch ( alphaFunc ) {
                case zMAT_ALPHA_FUNC_BLEND:
                case zMAT_ALPHA_FUNC_BLEND_TEST:
                    Engine::GAPI->GetRendererState().BlendState.SetAlphaBlending();
                    break;

                case zMAT_ALPHA_FUNC_ADD:
                    Engine::GAPI->GetRendererState().BlendState.SetAdditiveBlending();
                    break;

                case zMAT_ALPHA_FUNC_MUL:
                    Engine::GAPI->GetRendererState().BlendState.SetModulateBlending();
                    break;

                case zMAT_ALPHA_FUNC_MUL2:
                    Engine::GAPI->GetRendererState().BlendState.SetModulate2Blending();
                    break;

                default:
                    auto _wtf = 1;
                    break;
                    // continue;
                }

                Engine::GAPI->GetRendererState().BlendState.SetDirty();

                Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = false;
                Engine::GAPI->GetRendererState().DepthState.SetDirty();

                BindTransparencyFog( TransparencyFogModeForAlphaFunc( alphaFunc ) );
                UpdateRenderStates();
                lastAlphaFunc = alphaFunc;
            }

            // Material color contributes ALPHA only: ZenGin's base stage is rgbGen=VERTEX / alphaGen=FACTOR
            // (zRenderManager.cpp:601-610), and its RGB is for untextured polys, which cannot reach this
            // loop. Multiplying the RGB in made dark-tinted additive surfaces (the magic barrier) vanish.
            const float light = ignoreSunWorld && mat->GetIgnoreSunLight() ? 1.0f : skyLight;
            ffdata.textureFactor = float4( light, light, light,
                zColor( mat->GetColor() ).bgra.alpha * (1.0f / 255.0f) );

            ActivePS->UpdateBuffer("cbFFData", &ffdata, sizeof(ffdata));

            // TODO: Do we even need/use material-info for transparent meshes?

            // Draw the section-part
            BindMaterialFx( mat );
            DrawVertexBufferIndexedUINT( nullptr, nullptr, meshInfo->Indices.size(),
                meshInfo->BaseIndexLocation );

            // ZenGin draws the env-map stage immediately after the base stage of the same shader
            // (zRenderManager.cpp:671), so it goes inline here rather than as a second sweep of the run,
            // which keeps the painter's order of the surrounding blended surfaces intact.
            if ( envMapEnabled && mat->GetEnvMapEnabled() && Engine::GAPI->GetEnvMapStageAlpha( mat ) > 0.0f ) {
                if ( !envCubeBound ) {
                    GetContext()->PSSetShaderResources( 4, 1, ReflectionCube.GetAddressOf() );
                    envCubeBound = true;
                }

                SetActivePixelShader( PShaderID::PS_EnvMap );
                ActivePS->Apply();

                // Water gets an additive stage in ZenGin (zRenderManager.cpp:709); everything else
                // blends. Depth state is left as the base pass set it (test on, write off).
                const bool envAdditive = mat->GetMatGroup() == zMAT_GROUP_WATER;
                if ( envAdditive ) {
                    Engine::GAPI->GetRendererState().BlendState.SetAdditiveBlending();
                } else {
                    Engine::GAPI->GetRendererState().BlendState.SetAlphaBlending();
                }
                Engine::GAPI->GetRendererState().BlendState.SetDirty();
                BindTransparencyFog( envAdditive ? ETransparencyFog::Add : ETransparencyFog::Blend );
                UpdateRenderStates();

                ID3D11ShaderResourceView* envSrv = EnvTextureSrv( envAdditive );
                if ( envSrv ) GetContext()->PSSetShaderResources( kEnvTextureSlot, 1, &envSrv );
                envData.Params = float4( Engine::GAPI->GetEnvMapStageAlpha( mat ), envSrv ? ( envAdditive ? 2.0f : 1.0f ) : 0.0f, 0.0f, 0.0f );
                ActivePS->UpdateBuffer( "cbEnvMap", &envData, sizeof( envData ) );

                DrawVertexBufferIndexedUINT( nullptr, nullptr, meshInfo->Indices.size(),
                    meshInfo->BaseIndexLocation );

                // The overlay clobbered the shader, its texture bindings and the blend state, so the
                // next item has to re-establish all three instead of hitting these caches.
                lastTex = nullptr;
                lastMat = nullptr;
                lastAlphaFunc = -1;
            }
        }
    }
    BindMaterialFx( nullptr );
}

/** Depth of this frame's world transparency meshes, color writes off. Must run ONCE after the whole
    replay, not per run, or a nearer mesh would depth-reject a farther one drawn later. The fog/god-ray
    passes right after reconstruct world positions from this, so without it they would fog what stands
    behind the glass. Portals excluded - a fade-in curtain must not push fog depth to itself. */
void D3D11GraphicsEngine::DrawWorldTransparencyDepthOnly() {
    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    bool anyDrawn = false;
    for ( auto const& item : queue.GetItems() ) {
        if ( item.Kind != ETransparentKind::WorldMesh ||
            static_cast<EWorldTransparencyVariant>(item.SubKind) == EWorldTransparencyVariant::Portal ) {
            continue;
        }

        auto const& [meshKey, meshInfo] = queue.GetWorldMesh( item );
        if ( !meshKey.Material || !meshKey.Material->GetAniTexture() ) {
            continue;
        }

        if ( !anyDrawn ) {
            // Same pipeline as the color pass, just depth-only
            SetActivePixelShader( PShaderID::PS_Diffuse );
            SetActiveVertexShader( VShaderID::VS_ExPacked );
            SetupVS_ExMeshDrawCall();
            SetupVS_ExConstantBuffer();
            BindWrappedWorldMeshPacked( Engine::GAPI->GetWrappedWorldMesh() );

            Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = true;
            Engine::GAPI->GetRendererState().DepthState.SetDirty();
            Engine::GAPI->GetRendererState().BlendState.ColorWritesEnabled = false;
            Engine::GAPI->GetRendererState().BlendState.SetDirty();
            UpdateRenderStates();
            anyDrawn = true;
        }

        BindMaterialFx( meshKey.Material );
        DrawVertexBufferIndexedUINT( nullptr, nullptr, meshInfo->Indices.size(),
            meshInfo->BaseIndexLocation );
    }

    if ( anyDrawn ) {
        BindMaterialFx( nullptr );
        Engine::GAPI->GetRendererState().BlendState.ColorWritesEnabled = true;
        Engine::GAPI->GetRendererState().BlendState.SetDirty();
        UpdateRenderStates();
    }
}

/** One run of ghost vobs (invisible-potion / fade-out items and NPCs). */
void D3D11GraphicsEngine::DrawGhostRun( std::span<const TransparentItem> items ) {
    if ( items.empty() ) return;

    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::DrawGhostRun" );

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();
    auto& transparencyVobs = Engine::GAPI->GetTransparencyVobs();

    D3D11ENGINE_RENDER_STAGE oldStage = RenderingStage;
    SetRenderingStage( DES_GHOST );
    BindTransparencyFog( ETransparencyFog::Blend );

    Engine::GAPI->BeginTransparencyVobRun();
    for ( auto const& item : items ) {
        const uint32_t index = queue.GetGhostIndex( item );
        if ( index < transparencyVobs.size() ) {
            Engine::GAPI->DrawTransparencyVob( transparencyVobs[index] );
        }
    }
    // Static ghosts may have bound the clustered light data
    UnbindClusteredLightingFromPixelShader();

    SetRenderingStage( oldStage );
}

/** One run of blended decals; DrawDecalList already batches same-material runs without reordering. */
void D3D11GraphicsEngine::DrawDecalRun( std::span<const TransparentItem> items ) {
    if ( items.empty() ) return;

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    static std::vector<zCVob*> decalRun; // static to get around reallocations
    decalRun.clear();
    decalRun.reserve( items.size() );
    for ( auto const& item : items ) {
        decalRun.push_back( queue.GetDecal( item ) );
    }

    DrawDecalList( decalRun, false );
}

/** Fills the queue with the kinds not pushed at production time and sorts it. World meshes
    (DrawWorldMesh) and alpha VOB instances (DrawVOBsInstanced) are already in. */
void D3D11GraphicsEngine::CollectTransparencyQueue() {
    ZoneScopedN( "CollectTransparencyQueue" );

    TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();
    auto& renderSettings = Engine::GAPI->GetRendererState().RendererSettings;
    const XMVECTOR camPos = Engine::GAPI->GetCameraPositionXM();

    // TransparencyVobInfo::distance is linear (DrawSkeletalMeshVob needs it that way).
    auto& transparencyVobs = Engine::GAPI->GetTransparencyVobs();
    for ( size_t i = 0; i < transparencyVobs.size(); ++i ) {
        const float distance = transparencyVobs[i].distance;
        queue.AddGhost( distance * distance, static_cast<uint32_t>(i) );
    }

    if ( renderSettings.DrawParticleEffects ) {
        // Blended decals only; the lit/alpha-tested ones draw opaque before lighting.
        static std::vector<zCVob*> decals; // static to get around reallocations
        decals.clear();
        Engine::GAPI->GetVisibleDecalList( decals );
        for ( zCVob* decal : decals ) {
            if ( static_cast<zCDecal*>( decal->GetVisual() )->IsMultiply() ) continue;   // DrawMultiplyDecals had them
            float distanceSq;
            XMStoreFloat( &distanceSq, XMVector3LengthSq( decal->GetPositionWorldXM() - camPos ) );
            queue.AddDecal( distanceSq, decal );
        }

        // Quad marks (blood, spell ground marks)
        const float vfxRadiusSq = renderSettings.VisualFXDrawRadius * renderSettings.VisualFXDrawRadius;
        for ( auto const& it : Engine::GAPI->GetQuadMarks() ) {
            if ( !it.first->GetConnectedVob() ) continue;

            float distanceSq;
            XMStoreFloat( &distanceSq, XMVector3LengthSq( camPos - XMLoadFloat3( &it.second.Position ) ) );
            if ( distanceSq > vfxRadiusSq ) continue;

            queue.AddQuadMark( distanceSq, it.first, &it.second );
        }
    }

#if (defined BUILD_GOTHIC_2_6_fix || defined BUILD_GOTHIC_1_08k)
    // Mesh data has to exist before we can take a depth for it.
    Engine::GAPI->CalcPolyStripMeshes();
    Engine::GAPI->CalcFlashMeshes();

    for ( auto const& it : Engine::GAPI->GetPolyStripInfos() ) {
        const std::vector<ExVertexStruct>& vertices = it.second.vertices;
        if ( vertices.empty() || !it.second.material || !it.first ) continue;

        // One group per texture -> centroid depth
        XMVECTOR center = XMVectorZero();
        for ( auto const& vertex : vertices ) {
            center = XMVectorAdd( center, XMLoadFloat3( &vertex.Position ) );
        }
        center = XMVectorScale( center, 1.0f / static_cast<float>(vertices.size()) );

        float distanceSq;
        XMStoreFloat( &distanceSq, XMVector3LengthSq( center - camPos ) );
        queue.AddPolyStrip( distanceSq, it.first, &it.second );
    }
#endif

    // categoryMajor reproduces the old per-category pass order without a second set of emitters
    queue.Sort( !renderSettings.SortedTransparency );
}

/** Replays the sorted queue, one call per maximal same-kind run. */
void D3D11GraphicsEngine::DrawTransparencyQueue() {
    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::DrawTransparencyQueue" );
    auto _scopeTransparency = RecordGraphicsEvent( GE_NAME( "DrawTransparencyQueue" ) );

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    // One buffer for all alpha VOB batches, so it cannot live in a per-run emitter
    PrepareAlphaMeshWindMetadata();
    m_AlphaVobDrawsThisFrame = 0;

    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(),
        DepthStencilBuffer->GetDepthStencilView().Get() );
    SetViewport( ViewportInfo( 0, 0, GetResolution() ) );

    const size_t runs = queue.ForEachRun( [&]( ETransparentKind kind, uint8_t subKind,
        std::span<const TransparentItem> items ) {
            switch ( kind ) {
            case ETransparentKind::WorldMesh:
                DrawWorldTransparencyRun( items, static_cast<EWorldTransparencyVariant>(subKind) );
                break;
            case ETransparentKind::AlphaVob:
                DrawAlphaVobRun( items );
                break;
            case ETransparentKind::Ghost:
                DrawGhostRun( items );
                break;
            case ETransparentKind::Decal:
                DrawDecalRun( items );
                break;
            case ETransparentKind::QuadMark:
                DrawQuadMarkRun( items );
                break;
            case ETransparentKind::PolyStrip:
                DrawPolyStripRun( items );
                break;
            default:
                break;
            }
        } );

    DrawWorldTransparencyDepthOnly();

    BindTransparencyFog( ETransparencyFog::Off );

    // Not resettable inside the emitter: one batch's instances can span several runs.
    for ( auto const& alphaMesh : m_AlphaMeshes ) {
        if ( alphaMesh.vi ) alphaMesh.vi->StartNewFrame();
    }
    m_AlphaMeshes.clear();
    Engine::GAPI->GetTransparencyVobs().clear();

    // Run count close to the item count means batching collapsed.
    static unsigned int transparencyLogCounter = 0;
    if ( !queue.Empty() && (transparencyLogCounter++ % 1800) == 0 ) {
        Logging::Inf( "Transparency queue: {} items in {} runs, {} alpha VOB draws",
            queue.Size(), runs, m_AlphaVobDrawsThisFrame );
    }
}


XRESULT D3D11GraphicsEngine::DrawWorldMesh( bool noTextures ) {
    if ( !Engine::GAPI->GetRendererState().RendererSettings.DrawWorldMesh )
        return XR_SUCCESS;

    ZoneScopedN( "DrawWorldMesh" );
    auto _scopeDrawWorldMesh = RecordGraphicsEvent( GE_NAME( "DrawWorldMesh" ) );

    m_LastMaterialInfo = nullptr;

    const bool isZPrepass = RenderingStage == DES_Z_PRE_PASS;
    if ( isZPrepass ) {
        noTextures = true;
    }
    
    // Setup default renderstates
    SetDefaultStates(); 

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();

    SetActivePixelShader( PShaderID::PS_Diffuse );
    // The wrapped world mesh is stored in the packed 36-byte format (ExVertexStructGPU);
    // VS_ExPacked decodes it. Opaque depth/shadow sub-passes below swap to VS_ExDepth + the
    // position-only stream and restore VS_ExPacked for the alpha/color submissions.
    SetActiveVertexShader( VShaderID::VS_ExPacked );

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    // Bind reflection-cube to slot 4
    GetContext()->PSSetShaderResources( 4, 1, ReflectionCube.GetAddressOf() );

    // Set constant buffer
    const XMMATRIX identityMatrix = XMMatrixIdentity();
    ActiveVS->UpdateBuffer("Matrices_PerInstances", &identityMatrix, sizeof(identityMatrix));
    
    auto updatePSBuffers = [this] {
        ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

        GSky* sky = Engine::GAPI->GetSky();
        ActivePS->UpdateBuffer("Atmosphere", &sky->GetAtmosphereCB(), sizeof(sky->GetAtmosphereCB()));

        BindDynamicCBToPixelShader( ActivePS->GetInputIndex( "DIST_Distance" ), InfiniteRangeCB );

        PsSimpleFFdata ffdata = { };
        ffdata.textureFactor = float4( 1.0f, 1.0f, 1.0f, 1.0f );
        ActivePS->UpdateBuffer("cbFFData", &ffdata, sizeof(ffdata));
    };
    updatePSBuffers();

    if ( !m_FrameGeometryCache.worldMeshBuilt ) {
        // CollectVisibleMeshRanges has no "current camera" fallback, so build the frustum explicitly.
        Frustum mainFrustum = Frustum::AlwaysContainingFrustum();
        if ( auto cam = Engine::GAPI->GetWorldCamera() ) {
            const auto& camView = cam->trafoView; // Column-Major, needs Transpose for DxMath
            const auto& camProj = cam->trafoProjection; // Row-Major, does not need transpose.
            mainFrustum.BuildPerspective(
                XMMatrixTranspose( XMLoadFloat4x4( &camView ) ),
                XMLoadFloat4x4( &camProj ) );
        }
        Engine::GAPI->CollectVisibleMeshRanges( mainFrustum, true, m_FrameGeometryCache.visibleMeshRanges );

        m_FrameGeometryCache.worldMeshBuilt = true;
    }
    const std::vector<MeshDrawRange>& visibleMeshRanges = m_FrameGeometryCache.visibleMeshRanges;

    MeshInfo* meshInfo = Engine::GAPI->GetWrappedWorldMesh();
    BindWrappedWorldMeshPacked( meshInfo );

    // Water/portal/waterfall/alpha-blended meshes are peeled off into their own systems (whole
    // WorldMeshInfo*, not a sub-range) - see handledWholeMeshes below.
    struct WorldMeshDrawEntry {
        MeshDrawRange Range;
        int AlphaLevel; // 0 = opaque, 1 = alpha test, 2 = alpha texture
        float DistanceSq;
    };

    static std::vector<WorldMeshDrawEntry> meshList;
    meshList.clear();
    if ( meshList.capacity() == 0 ) meshList.reserve( 4096 );

    // Sorted later, against every other blended drawable, by the transparency queue.
    TransparencyQueue& transparencyQueue = Engine::GAPI->GetTransparencyQueue();

    D3D11PipelineStateCache::SetPrimitiveTopology( GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    GetContext()->DSSetShader( nullptr, nullptr, 0 );
    GetContext()->HSSetShader( nullptr, nullptr, 0 );

    {
        ZoneScopedN( "DrawWorldMesh::BuildMeshList" );
        auto _scopeBuildMeshList = RecordGraphicsEvent( GE_NAME( "DrawWorldMesh::BuildMeshList" ) );
        const XMVECTOR cameraPosition = Engine::GAPI->GetCameraPositionXM();

        // A big whole-mesh entry can surface as several disjoint ranges here; guard against queuing
        // the same MeshInfo* twice, which would double-blend it.
        static std::unordered_set<MeshInfo*> handledWholeMeshes;
        handledWholeMeshes.clear();

        for ( const MeshDrawRange& range : visibleMeshRanges ) {
            if ( !range.Key.Material ) continue;
            zCTexture* matTex = range.Key.Material->GetAniTexture();
            if ( !matTex ) continue;

            const MaterialInfo::EMaterialType matType = range.Key.Info->MaterialType;
            if ( range.Key.Info->IsWater() ) {
                if ( !isZPrepass && handledWholeMeshes.insert( range.Mesh ).second ) {
                    FrameWaterSurfaces[matType == MaterialInfo::MT_Ocean][matTex].push_back( range.Mesh );
                }
                continue;
            }

            const float distanceSq = ComputeWorldMeshDistanceSqFromCamera(
                nullptr, static_cast<const WorldMeshInfo*>( range.Mesh ), cameraPosition );

            if ( matType == MaterialInfo::MT_Portal ) {
                if ( !isZPrepass && handledWholeMeshes.insert( range.Mesh ).second ) {
                    transparencyQueue.AddWorldMesh( distanceSq, EWorldTransparencyVariant::Portal,
                        range.Key, range.Mesh );
                }
                continue;
            } else if ( matType == MaterialInfo::MT_WaterfallFoam ) {
                if ( !isZPrepass && handledWholeMeshes.insert( range.Mesh ).second ) {
                    transparencyQueue.AddWorldMesh( distanceSq, EWorldTransparencyVariant::Waterfall,
                        range.Key, range.Mesh );
                }
                continue;
            }

            if ( (range.Key.Material->GetAlphaFunc() > zMAT_ALPHA_FUNC_NONE &&
                range.Key.Material->GetAlphaFunc() != zMAT_ALPHA_FUNC_TEST)
                // || (range.Key.Material->GetEnvMapEnabled())
                ) {
                if ( !isZPrepass && handledWholeMeshes.insert( range.Mesh ).second ) {
                    transparencyQueue.AddWorldMesh( distanceSq, EWorldTransparencyVariant::Normal,
                        range.Key, range.Mesh );
                }
                continue;
            }

            // HasAlphaChannel() reads texture header metadata regardless of GPU upload state, so a
            // still-streaming texture is still classified here (drawn as a black placeholder below).
            int alphaLevel = 0;
            if ( matTex->HasAlphaChannel() ) {
                alphaLevel = 2;
            } else if ( range.Key.Material->HasAlphaTest() ) {
                alphaLevel = 1;
            }

            MeshKey key = range.Key;
            key.Texture = matTex;

            meshList.push_back( { { range.Mesh, key, range.IndexOffset, range.IndexCount }, alphaLevel, distanceSq } );
        }
    }
    constexpr float closeDistanceSq = 10000.0f * 10000.0f;
    const auto CompareMesh = []( const WorldMeshDrawEntry& a, const WorldMeshDrawEntry& b ) -> bool {
        if ( a.AlphaLevel != b.AlphaLevel )
            return a.AlphaLevel < b.AlphaLevel;
        
        const bool aIsClose = a.DistanceSq <= closeDistanceSq;
        const bool bIsClose = b.DistanceSq <= closeDistanceSq;

        if (aIsClose != bIsClose)
            return aIsClose;
        
        if (aIsClose) {
            if (a.DistanceSq != b.DistanceSq)
                return a.DistanceSq < b.DistanceSq;
        }

        if ( a.Range.Key.Texture != b.Range.Key.Texture )
            return a.Range.Key.Texture < b.Range.Key.Texture;
        
        if (a.DistanceSq != b.DistanceSq)
            return a.DistanceSq < b.DistanceSq;

        const auto aOffset = a.Range.Mesh->BaseIndexLocation + a.Range.IndexOffset;
        const auto bOffset = b.Range.Mesh->BaseIndexLocation + b.Range.IndexOffset;
        return aOffset < bOffset;
    };
    std::ranges::sort(meshList, CompareMesh );

    // Draw depth only
    if ( (Engine::GAPI->GetRendererState().RendererSettings.DoZPrepass && Engine::GAPI->GetRendererState().RendererSettings.RendererMode == GothicRendererSettings::RM_Deferred )
        || isZPrepass) {
        ZoneScopedN( "DrawWorldMesh::DepthPrepass" );
        auto _scopeDepthPrepass = RecordGraphicsEvent( GE_NAME( "DrawWorldMesh::DepthPrepass" ) );
        D3D11PipelineStateCache::SetPixelShader( GetContext().Get(), nullptr );

        // Waving materials join the per-material run: the position-only VS has no MaterialFx
        auto isAlphaMesh = []( const auto& mesh ) {
            zCTexture* texture = mesh.Range.Key.Texture;
            return texture->HasAlphaChannel() || (mesh.Range.Key.Material && mesh.Range.Key.Material->HasAlphaTest())
                || MaterialFx::HasVertexMotion( mesh.Range.Key.Material );
        };
        auto isSkipped = []( const auto& mesh ) {
            const auto alphaFunc = mesh.Range.Key.Material->GetAlphaFunc();
            const auto isBlend = alphaFunc > zRND_ALPHA_FUNC_NONE && alphaFunc != zRND_ALPHA_FUNC_TEST;
            // Skip blended meshes (rendered in the main pass) and water (not pre-rendered).
            return isBlend || zColor( mesh.Range.Key.Material->GetColor() ).bgra.alpha < 255
                || mesh.Range.Key.Info->IsWater();
        };

        // Opaque geometry is depth-only (null PS) and needs only Position, so feed the slim
        // 12-byte position-only stream + position-only VS. Alpha-tested geometry still needs
        // TexCoord and is drawn below from the full 44-byte stream with VS_Ex.
        const bool usePositionStream = meshInfo->MeshPositionBuffer != nullptr;
        UINT vbOffset = 0;
        if ( usePositionStream ) {
            SetActiveVertexShader( VShaderID::VS_ExDepth );
            ActiveVS->Apply();
            UINT posStride = sizeof( float3 );
            GetContext()->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( meshInfo->MeshPositionBuffer.get() )->GetVertexBuffer().GetAddressOf(), &posStride, &vbOffset );
        }

        for ( auto const& mesh : meshList ) {
            if ( mesh.Range.Key.Texture == nullptr ) continue;
            if ( isSkipped( mesh ) || isAlphaMesh( mesh ) ) continue;

            DrawVertexBufferIndexedUINT( nullptr, nullptr, mesh.Range.IndexCount,
                mesh.Range.Mesh->BaseIndexLocation + mesh.Range.IndexOffset );
        }

        // Alpha-tested geometry: restore the packed full stream + VS_ExPacked (also restores state
        // for the color pass / the forward+ prepass early-return below).
        if ( usePositionStream ) {
            SetActiveVertexShader( VShaderID::VS_ExPacked );
            ActiveVS->Apply();
            BindWrappedWorldMeshPacked( meshInfo );
        }

        for ( auto const& mesh : meshList ) {
            zCTexture* texture;
            if ( ( texture = mesh.Range.Key.Texture ) == nullptr ) continue;
            if ( isSkipped( mesh ) || !isAlphaMesh( mesh ) ) continue;

            if ( texture->CacheIn( 0.6f ) == zRES_CACHED_IN ) {
                texture->GetSurface()->GetEngineTexture()->BindToPixelShader( 0 );
            } else {
                // Still streaming in (async load) - draw depth as if fully opaque (the black
                // placeholder has no alpha cutout) instead of skipping, matching what the color
                // pass above now does for the same mesh.
                BlackTexture->BindToPixelShader( 0 );
            }

            // Get the right shader for it
            if ( BindShaderForTexture( mesh.Range.Key.Texture, false,
                zMAT_ALPHA_FUNC_MAT_DEFAULT ) ) { // default alpha stuff, we defer blend/add
                // shader changed? update buffers.
                updatePSBuffers();
            }

            BindMaterialFx( mesh.Range.Key.Material );
            DrawVertexBufferIndexedUINT( nullptr, nullptr, mesh.Range.IndexCount,
                mesh.Range.Mesh->BaseIndexLocation + mesh.Range.IndexOffset );
        }
        BindMaterialFx( nullptr );
        if ( isZPrepass ) {
            return XR_SUCCESS;
        }
    }

    const PShaderID defaultShader = 
        Engine::GAPI->GetSceneWetness() > 1e-6
        ? Resolved_DiffuseNormalmapped
        : PShaderID::PS_Diffuse;

    SetActivePixelShader( defaultShader );
    ActivePS->Apply();

    MaterialInfo defInfo = {};
    auto materialInfoBuffer = ActivePS->GetInputIndex("MI_MaterialInfo");
    ActivePS->UpdateBuffer(materialInfoBuffer, &defInfo.buffer, sizeof(defInfo.buffer));

    m_FrameGeometryCache.alphaTestedWorldRanges.clear();
    if ( Engine::GAPI->GetRendererState().RendererSettings.SoftAlphaEdges ) {
        for ( const WorldMeshDrawEntry& mesh : meshList ) {
            if ( mesh.AlphaLevel > 0 ) m_FrameGeometryCache.alphaTestedWorldRanges.push_back( mesh.Range );
        }
    }

    // Now draw the actual pixels
    zCTexture* bound = nullptr;
    if ( !meshList.empty() ) {
        ZoneScopedN( "DrawWorldMesh::OpaqueSubmission" );
        auto _scopeOpaqueSubmission = RecordGraphicsEvent( GE_NAME( "DrawWorldMesh::OpaqueSubmission" ) );

        const size_t numMeshes = meshList.size();

        ConstantBufferAllocation INVALID_MATERIAL = PerObjectMaterialInfoPooledBuffer->Allocate( &defInfo.buffer, sizeof( defInfo.buffer ) );
        ConstantBufferAllocation lastMatCbAllocation = INVALID_MATERIAL;

        const auto sceneIsWet = Engine::GAPI->GetSceneWetness() > 1e-6;
        
        for ( size_t i = 0; i < numMeshes; i++ ) {
            auto const& mesh = meshList[i];
            const auto tex = mesh.Range.Key.Material->GetAniTexture();

            if ( tex != bound &&
                Engine::GAPI->GetRendererState().RendererSettings.DrawWorldMesh > 1 ) {
                MyDirectDrawSurface7* surface = tex->GetSurface();
                ID3D11ShaderResourceView* srv[3];
                MaterialInfo* info = mesh.Range.Key.Info;

                // Get diffuse and normalmap. If the texture is still streaming in (async load),
                // draw with a black placeholder instead of whatever happens to be bound in slot 0,
                // so it doesn't flash the clear-color background.
                const bool diffuseReady = tex->CacheIn( 0.6f ) == zRES_CACHED_IN && surface;
                srv[0] = diffuseReady ? GetSrvFromGfx( surface->GetEngineTexture() ) : GetSrvFromGfx( BlackTexture.get() );
                srv[1] = diffuseReady ? GetSrvFromGfx( surface->GetNormalmap() ) : nullptr;
                srv[2] = diffuseReady ? GetSrvFromGfx( surface->GetFxMap() ) : nullptr;

                auto needDefaultNormalsStrength = !srv[1] && sceneIsWet;
                // Bind a default normalmap in case the scene is wet and we currently have
                // none
                if ( needDefaultNormalsStrength ) {
                    srv[1] = GetSrvFromGfx(DistortionTexture);
                }

                // Bind both
                GetContext()->PSSetShaderResources( 0, 3, srv );

                // Get the right shader for it
                if ( BindShaderForTexture( tex, false,
                    zMAT_ALPHA_FUNC_MAT_DEFAULT ) ) { // default alpha stuff, we defer blend/add
                    // shader changed? update buffers.
                    updatePSBuffers();
                }

                if ( needDefaultNormalsStrength ) {
                    info = &m_RainMaterialInfo;
                }

                auto materialInfoBufferAllocation = lastMatCbAllocation;
                if ( info ) {
                    if ( info->IsSame( m_LastMaterialInfo ) ) {
                        materialInfoBufferAllocation = lastMatCbAllocation;
                    } else {
                        materialInfoBufferAllocation = PerObjectMaterialInfoPooledBuffer->Allocate( &info->buffer, sizeof( info->buffer ) );
                    }
                }
                m_LastMaterialInfo = info;

                if ( lastMatCbAllocation != materialInfoBufferAllocation ) {
                    DynamicConstantBufferPool->BindPS(materialInfoBuffer, materialInfoBufferAllocation);
                    lastMatCbAllocation = materialInfoBufferAllocation;
                }
                bound = tex;
            }

            if ( Engine::GAPI->GetRendererState().RendererSettings.DrawWorldMesh > 2 ) {
                BindMaterialFx( mesh.Range.Key.Material );
                DrawVertexBufferIndexedUINT( nullptr, nullptr, mesh.Range.IndexCount,
                    mesh.Range.Mesh->BaseIndexLocation + mesh.Range.IndexOffset );
            }
        }
        BindMaterialFx( nullptr );
    }

    DrawVegetationGeometryPass(Engine::GAPI->GetVegetationBoxes());
    UpdateOcclusion();
    return XR_SUCCESS;
}

/** Draws the given mesh infos as water */
void D3D11GraphicsEngine::DrawWaterSurfaces() {
    if ( FrameWaterSurfaces[0].empty() && FrameWaterSurfaces[1].empty() ) {
        return;
    }

    ZoneScopedN( "DrawWaterSurfaces" );
    auto _scopeDrawWaterSurfaces = RecordGraphicsEvent( GE_NAME( "DrawWaterSurfaces" ) );

    SetDefaultStates();

    // Refraction reads the scene while the water blends onto it, so a copy is unavoidable; the ping-pong
    // partner is idle scratch here. Same desc, so a straight CopyResource - the RTV has to come down first.
    TextureHandle pooledScene;
    RenderToTextureBuffer* sceneCopy = GetHDRBackBufferSwap();
    if ( !sceneCopy ) {
        pooledScene = PfxRenderer->GetTempBuffer();
        sceneCopy = pooledScene.get();
    }
    GetContext()->OMSetRenderTargets( 0, nullptr, nullptr );
    GetContext()->CopyResource( sceneCopy->GetTexture().Get(), HDRBackBuffer->GetTexture().Get() );
    CopyDepthStencil();
    const bool skyAverageReady = UpdateWaterSkyAverage( sceneCopy->GetShaderResView().Get() );

    // Optional FFT ocean: simulated while the sea is drawn, tessellated through VS_OceanTess + OceanTess.hlsl
    bool oceanSim = false;
    {
        const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
        if ( !FrameWaterSurfaces[1].empty() && rs.WaterSimulation != GothicRendererSettings::WATER_SIM_OFF && !FeatureLevel10Compatibility
            && GetShaderManager().GetHDShader( HDShaderID::HD_OceanTess ) && GetShaderManager().GetVShader( VShaderID::VS_OceanTess ) ) {
            if ( !Ocean ) Ocean = std::make_unique<D3D11Ocean>();
            oceanSim = Ocean->Update( *this, rs );
        }
    }

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );  // Update view transform

    // Bind vertex water shader
    ActivePS = nullptr;
    SetActiveVertexShader( VShaderID::VS_ExWater );
    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    float totalTime = Engine::GAPI->GetTotalTime();
    ActiveVS->UpdateBuffer("Matrices_PerInstances", &totalTime, sizeof(totalTime));

    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(),
        DepthStencilBuffer->GetDepthStencilView().Get() );

    // Bind wrapped mesh vertex buffers (packed 36-byte stream; VS_ExWater decodes it)
    BindWrappedWorldMeshPacked( Engine::GAPI->GetWrappedWorldMesh() );

    // Build per-texture batch descriptors and flat indirect draw args
    struct WaterTextureBatch {
        zCTexture* texture;
        bool ocean;
        unsigned int argsOffset; // index into waterDrawArgs
        unsigned int drawCount;
    };

    static std::vector<D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS> waterDrawArgs;
    static std::vector<WaterTextureBatch> waterBatches;
    waterDrawArgs.clear();
    waterBatches.clear();

    {
        ZoneScopedN( "DrawWaterSurfaces::BuildBatches" );
        auto _scopeBuildBatches = RecordGraphicsEvent( GE_NAME( "DrawWaterSurfaces::BuildBatches" ) );
        for ( int ocean = 0; ocean < 2; ++ocean ) {
            for ( const auto& [texture, meshes] : FrameWaterSurfaces[ocean] ) {
                WaterTextureBatch batch;
                batch.texture = texture;
                batch.ocean = ocean != 0;
                batch.argsOffset = static_cast<unsigned int>( waterDrawArgs.size() );
                batch.drawCount = 0;

                for ( const auto& mesh : meshes ) {
                    D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS args;
                    args.IndexCountPerInstance = static_cast<UINT>( mesh->Indices.size() );
                    args.InstanceCount = 1;
                    args.StartIndexLocation = mesh->BaseIndexLocation;
                    args.BaseVertexLocation = 0;
                    args.StartInstanceLocation = 0;
                    waterDrawArgs.push_back( args );
                    batch.drawCount++;
                }

                waterBatches.push_back( batch );
            }
        }
    }

    constexpr unsigned int argStride = sizeof( D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS );

    // The ocean batches come last (batches are built non-ocean first); their args start here
    unsigned int oceanArgStart = static_cast<unsigned int>( waterDrawArgs.size() );
    for ( const auto& batch : waterBatches ) {
        if ( batch.ocean ) { oceanArgStart = batch.argsOffset; break; }
    }

    // Simulated ocean: VS_OceanTess + hull/domain as 3-point patches. The constants ride one ring allocation (HS/DS b0, PS b4).
    ConstantBufferAllocation oceanCbAlloc = {};
    ID3D11ShaderResourceView* oceanShoreSrv = nullptr;
    if ( oceanSim ) {
        VS_ExConstantBuffer_PerFrame frameCb;
        PreparePerFrameConstantBuffer( frameCb );
        OceanTessConstants oc = {};
        oc.ViewProj = frameCb.ViewProj;
        oc.View = frameCb.View;
        const XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
        oc.Camera[0] = camPos.x; oc.Camera[1] = camPos.y; oc.Camera[2] = camPos.z;
        const OceanFFT::Cascades& cascades = Ocean->Cascades();
        for ( int c = 0; c < cascades.count; ++c ) oc.Tile[c] = cascades.c[c].length;
        oc.Params[0] = static_cast<float>( cascades.size );
        oc.Params[1] = OceanFFT::UnitsPerMetre;
        oc.Params[3] = Engine::GAPI->GetTimeSeconds();   // PS_Water's RI_Time: the shore swell must match its normals
        oc.Direction[0] = OceanFFT::GetSurface().WindDrift();
        oc.Direction[1] = OceanFFT::GetSurface().SwellHeight();
        oc.Direction[2] = OceanFFT::GetSurface().SwellPhase();   // the swell's clock: time / period jumps when the height changes
        if ( ShoreField* shoreField = Engine::GAPI->GetShoreField() ) {
            oceanShoreSrv = D3D11Texture::From( shoreField->GetTexture() )->GetShaderResourceView().Get();
            const XMFLOAT4 map = shoreField->GetMapping();
            oc.Params[2] = oceanShoreSrv ? 1.0f : 0.0f;
            oc.ShoreMap[0] = map.x; oc.ShoreMap[1] = map.y; oc.ShoreMap[2] = map.z; oc.ShoreMap[3] = map.w;
        }
        oceanCbAlloc = AllocateDynamicCB( &oc );
    }
    auto bindOceanTess = [&]() {
        SetActiveVertexShader( VShaderID::VS_OceanTess );
        ActiveVS->Apply();
        ActiveVS->UpdateBuffer( "Matrices_PerInstances", &totalTime, sizeof( totalTime ) );
        SetActiveHDShader( HDShaderID::HD_OceanTess );
        ActiveHDS->Apply();
        GetConstantBufferPool()->BindHS( 0, oceanCbAlloc );
        GetConstantBufferPool()->BindDS( 0, oceanCbAlloc );
        ID3D11ShaderResourceView* dsSrvs[3] = { Ocean->DispSRV(), Ocean->DerivSRV(), oceanShoreSrv };
        GetContext()->DSSetShaderResources( 0, 3, dsSrvs );
        GetContext()->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST );
    };
    auto unbindOceanTess = [&]() {
        D3D11HDShader::Unbind();
        ID3D11ShaderResourceView* nullDs[3] = {};
        GetContext()->DSSetShaderResources( 0, 3, nullDs );
        GetContext()->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        SetActiveVertexShader( VShaderID::VS_ExWater );
        ActiveVS->Apply();
        ActiveVS->UpdateBuffer( "Matrices_PerInstances", &totalTime, sizeof( totalTime ) );
    };

    // === Z-Prepass ===
    {
        ZoneScopedN( "DrawWaterSurfaces::ZPrepass" );
        auto _scopeWaterZPrepass = RecordGraphicsEvent( GE_NAME( "DrawWaterSurfaces::ZPrepass" ) );
        // Disable color writes for depth-only rendering
        Engine::GAPI->GetRendererState().BlendState.ColorWritesEnabled = false;
        Engine::GAPI->GetRendererState().BlendState.SetDirty();
        UpdateRenderStates();

        D3D11PipelineStateCache::SetPixelShader( GetContext().Get(), nullptr );

        if ( !FeatureLevel10Compatibility ) {
            // MDI path: upload all draw args and dispatch in one call
            const size_t requiredSize = waterDrawArgs.size() * argStride;

            if ( !WaterIndirectBuffer || WaterIndirectBuffer->GetSizeInBytes() < requiredSize ) {
                WaterIndirectBuffer = std::make_unique<D3D11IndirectBuffer>();
                WaterIndirectBuffer->Init(
                    waterDrawArgs.data(), static_cast<unsigned int>( requiredSize ),
                    D3D11IndirectBuffer::B_INDEXBUFFER, D3D11IndirectBuffer::U_DYNAMIC,
                    D3D11IndirectBuffer::CA_WRITE );
            } else {
                WaterIndirectBuffer->UpdateBuffer( waterDrawArgs.data(), static_cast<unsigned int>( requiredSize ) );
            }

            const unsigned int totalArgs = static_cast<unsigned int>( waterDrawArgs.size() );
            const unsigned int plainArgs = oceanSim ? oceanArgStart : totalArgs;
            if ( plainArgs > 0 ) {
                DrawMultiIndexedInstancedIndirect( Context.Get(), plainArgs, WaterIndirectBuffer->GetIndirectBuffer().Get(), 0, argStride );
            }
            if ( oceanSim && totalArgs > oceanArgStart ) {
                bindOceanTess();
                DrawMultiIndexedInstancedIndirect( Context.Get(), totalArgs - oceanArgStart, WaterIndirectBuffer->GetIndirectBuffer().Get(),
                    oceanArgStart * argStride, argStride );
                unbindOceanTess();
            }
        } else {
            // FL10 fallback: direct DrawIndexed per mesh
            for ( const auto& args : waterDrawArgs ) {
                DrawVertexBufferIndexedUINT( nullptr, nullptr,
                    args.IndexCountPerInstance, args.StartIndexLocation );
            }
        }
    }

    // === Refraction Pass ===
    {
        ZoneScopedN( "DrawWaterSurfaces::Refraction" );
        auto _scopeWaterRefraction = RecordGraphicsEvent( GE_NAME( "DrawWaterSurfaces::Refraction" ) );
        // Enable color writes, disable depth writes
        Engine::GAPI->GetRendererState().BlendState.ColorWritesEnabled = true;
        Engine::GAPI->GetRendererState().BlendState.SetDirty();
        Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = false;
        Engine::GAPI->GetRendererState().DepthState.SetDirty();
        UpdateRenderStates();

        // Bind pixel water shader
        SetActivePixelShader( PShaderID::PS_Water );
        if ( ActivePS ) {
            ActivePS->Apply();
        }

        // Bind distortion texture
        DistortionTexture->BindToPixelShader( 4 );

        // Bind copied backbuffer
        GetContext()->PSSetShaderResources(
            5, 1, sceneCopy->GetShaderResView().GetAddressOf() );

        // Bind depth to the shader
        DepthStencilBufferCopy->BindToPixelShader( GetContext().Get(), 2 );

        auto Resolution = GetResolution();

        // Fill refraction info CB and bind it
        RefractionInfoConstantBuffer ricb;
        ricb.RI_Projection = Engine::GAPI->GetProjectionMatrix();
        ricb.RI_ViewportSize = float2( Resolution.x, Resolution.y );
        ricb.RI_Time = Engine::GAPI->GetTimeSeconds();
        ricb.RI_CameraPosition = float3( Engine::GAPI->GetCameraPosition() );
        // Kill SSR while the camera is underwater: the trace assumes the eye is above the
        // surface, so from below it reflects the shoreline over the underwater view.
        ricb.RI_SSREnabled = Engine::GAPI->IsUnderWater() ? 0.0f : 1.0f;
        ricb.RI_CameraUnderwater = Engine::GAPI->IsUnderWater() ? 1.0f : 0.0f;
        ricb.RI_View = Engine::GAPI->GetRendererState().TransformState.TransformView; // not transposed, PS takes care of proper mul-order

        ActivePS->UpdateBuffer("RefractionInfo", &ricb, sizeof(ricb));

        // Bind reflection cube
        GetContext()->PSSetShaderResources( 3, 1, ReflectionCube.GetAddressOf() );

        // Low cloud layer for the reflected sky (unbound = no clouds)
        GetContext()->PSSetShaderResources( 7, 1, &WaterLowCloudSRV );
        if ( skyAverageReady ) {
            GetContext()->PSSetShaderResources( 8, 1, WaterSkyAverageSRV.GetAddressOf() );
        }

        // Depth with the water surfaces in it, for the shore probes' coverage test; needs the read-only DSV.
        if ( ID3D11DepthStencilView* readOnlyDsv = DepthStencilBuffer->GetDepthStencilViewReadOnly().Get() ) {
            GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(), readOnlyDsv );
            GetContext()->PSSetShaderResources( 6, 1, DepthStencilBuffer->GetShaderResView().GetAddressOf() );
        }

        WaterParamsConstantBuffer waterParams = {};
        if ( ShoreField* shoreField = Engine::GAPI->GetShoreField() ) {
            shoreField->GetTexture()->BindToPixelShader( 9 );
            waterParams.WP_ShoreFieldMapping = shoreField->GetMapping();
            waterParams.WP_ShoreFieldState = WaterShoreFieldState( true );
        }
        const MoonLightInfo moon = Engine::GAPI->GetSky()->GetMoonLight();
        waterParams.WP_MoonDir = moon.Direction;
        waterParams.WP_MoonGlint = moon.GlintVisibility;
        waterParams.WP_MoonDisc = moon.DiscVisibility;
        const OceanProfile ocean = GetOceanProfile();
        waterParams.WP_OceanTint = ocean.Tint;
        waterParams.WP_OceanTintStrength = ocean.TintStrength;
        waterParams.WP_OceanClimate = ocean.Climate;
        waterParams.WP_OceanTexture = ocean.TextureStrength;
        waterParams.WP_SkyReflection = WaterSkyReflectionEnabled();
        waterParams.WP_ShoreFoam = WaterShoreFoamMode();
        auto bindWaterParams = [&]( bool ocean ) {
            waterParams.WP_IsOcean = ocean ? 1.0f : 0.0f;
            waterParams.WP_OceanFFT = ( ocean && oceanSim ) ? 1.0f : 0.0f;
            BindDynamicCBToPixelShader( 3, AllocateDynamicCB( &waterParams ) );
        };

        if ( !FeatureLevel10Compatibility ) {
            // MDI path: one MDI call per texture batch
            bool tessBound = false;
            for ( const auto& batch : waterBatches ) {
                batch.texture->CacheIn( -1 );
                batch.texture->Bind( 0 );
                bindWaterParams( batch.ocean );
                if ( batch.ocean && oceanSim && !tessBound ) {
                    bindOceanTess();
                    BindDynamicCBToPixelShader( 4, oceanCbAlloc );
                    ID3D11ShaderResourceView* psSrvs[2] = { Ocean->DispSRV(), Ocean->DerivSRV() };
                    GetContext()->PSSetShaderResources( 10, 2, psSrvs );
                    tessBound = true;
                }

                DrawMultiIndexedInstancedIndirect( Context.Get(),
                    batch.drawCount,
                    WaterIndirectBuffer->GetIndirectBuffer().Get(),
                    batch.argsOffset * argStride, argStride );
            }
            if ( tessBound ) unbindOceanTess();
        } else {
            // FL10 fallback: per-texture loop with direct DrawIndexed
            for ( const auto& batch : waterBatches ) {
                batch.texture->CacheIn( -1 );
                batch.texture->Bind( 0 );
                bindWaterParams( batch.ocean );

                for ( unsigned int i = 0; i < batch.drawCount; i++ ) {
                    const auto& args = waterDrawArgs[batch.argsOffset + i];
                    DrawVertexBufferIndexedUINT( nullptr, nullptr,
                        args.IndexCountPerInstance, args.StartIndexLocation );
                }
            }
        }
    }

    GetContext()->PSSetShaderResources( 0, 12, s_nullSRVs );

    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(),
        DepthStencilBuffer->GetDepthStencilView().Get() );
}

/** Folds this frame's on-screen sky into the water's sky-fill history; false when PS_Water should not read it. */
bool D3D11GraphicsEngine::UpdateWaterSkyAverage( ID3D11ShaderResourceView* sceneCopy ) {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( FeatureLevel10Compatibility || settings.WaterSSRQuality == GothicRendererSettings::WATER_SSR_DISABLED
        || settings.WaterReflectionMode != GothicRendererSettings::WATER_REFLECTION_GEOMETRY_SKY ) {
        return false;
    }
    auto& cs = GetShaderManager().GetCShader( CShaderID::CS_WaterSkyAverage );
    if ( !cs ) return false;

    if ( !WaterSkyAverageTex ) {
        static bool failed = false;
        if ( failed ) return false;

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = 4;
        desc.Height = 1;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32_FLOAT;   // typed UAV loads of R32 work on every FL11 device
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        const float zeros[4] = {};
        const D3D11_SUBRESOURCE_DATA init = { zeros, sizeof( zeros ), 0 };
        if ( FAILED( GetDevice()->CreateTexture2D( &desc, &init, WaterSkyAverageTex.ReleaseAndGetAddressOf() ) )
            || FAILED( GetDevice()->CreateShaderResourceView( WaterSkyAverageTex.Get(), nullptr, WaterSkyAverageSRV.ReleaseAndGetAddressOf() ) )
            || FAILED( GetDevice()->CreateUnorderedAccessView( WaterSkyAverageTex.Get(), nullptr, WaterSkyAverageUAV.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D11: failed to create the water sky-average texture; water falls back to the reflection cube." );
            WaterSkyAverageTex.Reset();
            WaterSkyAverageSRV.Reset();
            WaterSkyAverageUAV.Reset();
            failed = true;
            return false;
        }
        SetDebugName( WaterSkyAverageTex.Get(), "WaterSkyAverage" );
    }

    auto _scope = RecordGraphicsEvent( GE_NAME( "DrawWaterSurfaces::SkyAverage" ) );
    constexpr float kHistorySeconds = 1.0f;
    const INT2 res = GetResolution();
    struct { UINT Size[2]; float Blend; UINT Reset; } cb = {
        { static_cast<UINT>( res.x ), static_cast<UINT>( res.y ) },
        1.0f - std::exp( -Engine::GAPI->GetDeltaTime() / kHistorySeconds ), 0u };

    cs->Apply();
    cs->UpdateBuffer( "WaterSkyAverageCB", &cb, sizeof( cb ) );
    ID3D11ShaderResourceView* srvs[2] = { sceneCopy, DepthStencilBufferCopy->GetShaderResView().Get() };
    GetContext()->CSSetShaderResources( 0, 2, srvs );
    GetContext()->CSSetUnorderedAccessViews( 0, 1, WaterSkyAverageUAV.GetAddressOf(), nullptr );
    GetContext()->Dispatch( 1, 1, 1 );

    ID3D11UnorderedAccessView* nullUAV = nullptr;
    GetContext()->CSSetUnorderedAccessViews( 0, 1, &nullUAV, nullptr );
    GetContext()->CSSetShaderResources( 0, 2, s_nullSRVs );
    GetContext()->CSSetShader( nullptr, nullptr, 0 );
    return true;
}

namespace {
    /** True if this vob rides an NPC's transform. It moves every frame, so it must never enter a point
        light's cached caster set (D3D11PointLight::VobCache) - the animated pass draws it instead. */
    bool IsAttachedToNpc( const zCVob* vob ) {
        for ( const zCVob* v = vob; v; v = v->GetVobParent() ) {
            if ( v->GetVobType() == zVOB_TYPE_NSC ) return true;
        }
        return false;
    }

    /** Same idea for MOB casters: anything ZenGin promoted to the animated list moves, and the animated
        pass redraws it anyway. */
    bool IsAnimatedShadowCaster( const SkeletalVobInfo* vob ) {
        if ( IsAttachedToNpc( vob->Vob ) ) return true;
        return std::ranges::contains( Engine::GAPI->GetAnimatedSkeletalMeshVobs(), vob );
    }

    /** True while this .MMS visual has a live morph channel, i.e. its vertex buffer is re-deformed every
        frame. Idle .MMS decoration answers false. */
    bool IsMorphAnimating( MeshVisualInfo* visual ) {
        if ( !visual->MorphMeshVisual ) return false;
        return reinterpret_cast<zCMorphMesh*>(visual->MorphMeshVisual)->GetNumAniChannels() > 0;
    }
}

namespace ShadowCasting {
    GfxVertexBuffer* ShadowAwareIndexBuffer( MeshInfo* mesh, bool isAlpha ) {
        return GetShadowAwareIndexBuffer( mesh, isAlpha );
    }

    unsigned int ShadowAwareIndexCount( const MeshInfo* mesh, bool isAlpha ) {
        return GetShadowAwareIndexCount( mesh, isAlpha );
    }

    bool IsAttachedToNpc( const zCVob* vob ) {
        return ::IsAttachedToNpc( vob );
    }

    bool IsAnimatedShadowCaster( const SkeletalVobInfo* vob ) {
        return ::IsAnimatedShadowCaster( vob );
    }
}

/** SUN_BLOCKER shells (MaterialInfo::MT_SunBlocker) cast from both sides. The world casters cull front faces, so a
    single-layer shell whose faces point at the sun drew nothing and the sun went straight through it. Depth only,
    no pixel shader; leaves VS_ExPacked bound and the caller's cull mode restored. True when anything was drawn. */
bool D3D11GraphicsEngine::ShadowPass_DrawSunBlockers( const std::vector<WorldMeshInfo*>& sunBlockers )
{
    if ( sunBlockers.empty() ) return false;
    MeshInfo* wrappedWorldMesh = Engine::GAPI->GetWrappedWorldMesh();
    if ( !wrappedWorldMesh ) return false;

    TracyD3D11ZoneCGX( "ShadowPass_DrawSunBlockers" );
    auto& rasterizerState = Engine::GAPI->GetRendererState().RasterizerState;
    const auto previousCull = rasterizerState.CullMode;
    rasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    rasterizerState.SetDirty();
    UpdateRenderStates();

    D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
    SetActiveVertexShader( VShaderID::VS_ExPacked );
    ActiveVS->Apply();
    BindMaterialFx( nullptr );
    BindWrappedWorldMeshPacked( wrappedWorldMesh );   // packed VB + 32-bit MeshIndexBuffer
    for ( WorldMeshInfo* mesh : sunBlockers ) {
        DrawVertexBufferIndexedUINT( nullptr, nullptr, static_cast<unsigned int>( mesh->Indices.size() ), mesh->BaseIndexLocation );
    }

    rasterizerState.CullMode = previousCull;
    rasterizerState.SetDirty();
    UpdateRenderStates();
    return true;
}

void D3D11GraphicsEngine::ShadowPass_DrawWorldMesh_Indirect( const std::vector<WorldMeshSectionInfo*>& visibleSections, const Frustum* cullingFrustum )
{
    TracyD3D11ZoneCGX( "ShadowPass_DrawWorldMesh_Indirect" );
    auto _scopeShadowPassIndirect = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh_Indirect" ) );

    float alphaRef = Engine::GAPI->GetRendererState().GraphicsState.FF_AlphaRef;

    if ( Engine::GAPI->GetRendererState().RendererSettings.FastShadows && !cullingFrustum ) {
        D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );

        for ( const WorldMeshSectionInfo* section : visibleSections ) {
            if ( section->FullStaticMesh ) {
                Engine::GAPI->DrawMeshInfo( nullptr, section->FullStaticMesh );
            }
        }
        return;
    }

    // Collect all meshes first, then batch by alpha requirement.
    static thread_local std::vector<D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS> opaqueDrawArgs;
    static thread_local std::vector<std::tuple<zCTexture*, MeshInfo*, zCMaterial*>> alphaMeshes;
    static thread_local std::vector<WorldMeshInfo*> sunBlockers;
    opaqueDrawArgs.clear();
    alphaMeshes.clear();
    sunBlockers.clear();
    if ( opaqueDrawArgs.capacity() == 0 ) {
        opaqueDrawArgs.reserve( 4096 );
        alphaMeshes.reserve( 512 );
    }

    {
        TracyD3D11ZoneCGX( "ShadowPass_DrawWorldMesh_Indirect::Classify" );
        auto _scopeClassify = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh_Indirect::Classify" ) );
        for ( const WorldMeshSectionInfo* section : visibleSections ) {
            for ( const auto& meshPair : section->WorldMeshes ) {
                const auto materialType = meshPair.first.Info->MaterialType;
                if ( materialType != MaterialInfo::MT_None && materialType != MaterialInfo::MT_SunBlocker )
                    continue;

                WorldMeshInfo* mesh = meshPair.second;
                if ( cullingFrustum && !Engine::GAPI->IsWorldMeshVisibleInFrustum( mesh, *cullingFrustum ) ) {
                    continue;
                }

                // we don't draw alpha stuff into shadowmaps.
                if ( (meshPair.first.Material->GetAlphaFunc() > zMAT_ALPHA_FUNC_NONE &&
                    meshPair.first.Material->GetAlphaFunc() != zMAT_ALPHA_FUNC_TEST)
                        || (meshPair.first.Material->GetAlphaFunc() == 0 && zColor( meshPair.first.Material->GetColor() ).bgra.alpha < 255) ) {
                    continue;
                }

                if ( materialType == MaterialInfo::MT_SunBlocker ) {
                    sunBlockers.push_back( mesh );
                    continue;
                }

                zCTexture* texSingle = meshPair.first.Material ? meshPair.first.Material->GetTextureSingle() : nullptr;
                unsigned int indexCount = 0;

                // Waving casters draw per material like alpha-tested ones, so BindMaterialFx reaches the VS
                if ( ( texSingle && texSingle->HasAlphaChannel() && alphaRef > 0.0f ) || MaterialFx::HasVertexMotion( meshPair.first.Material ) ) {
                    zCTexture* tex = meshPair.first.Material->GetAniTexture();
                    if ( tex && tex->GetCacheState() == zRES_CACHED_IN ) {
                        alphaMeshes.emplace_back( tex, mesh, meshPair.first.Material );
                    }
                    indexCount = GetShadowAwareIndexCount( mesh, true );
                } else {
                    indexCount = GetShadowAwareIndexCount( mesh, false );
                    D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS args;
                    args.IndexCountPerInstance = indexCount;
                    args.InstanceCount = 1;
                    args.StartIndexLocation = mesh->BaseShadowIndexLocation;
                    args.BaseVertexLocation = 0;
                    args.StartInstanceLocation = 0;
                    opaqueDrawArgs.push_back( args );
                }

                Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += indexCount / 3;
            }
        }
    }

    MeshInfo* wrappedWorldMesh = Engine::GAPI->GetWrappedWorldMesh();

    if ( opaqueDrawArgs.empty() && alphaMeshes.empty() && sunBlockers.empty() ) {
        return;
    }

    UINT offset = 0;
    bool swappedToDepthVS = false;

    if ( !opaqueDrawArgs.empty() ) {
        TracyD3D11ZoneCGX( "ShadowPass_DrawWorldMesh_Indirect::OpaqueSubmission" );
        auto _scopeOpaqueSubmission = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh_Indirect::OpaqueSubmission" ) );
        D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );

        // Depth-only opaque geometry needs only Position: feed the slim 12-byte stream + VS_ExDepth.
        const bool usePositionStream = wrappedWorldMesh->MeshPositionBuffer != nullptr;
        if ( usePositionStream ) {
            SetActiveVertexShader( VShaderID::VS_ExDepth );
            ActiveVS->Apply();
            swappedToDepthVS = true;
            UINT posStride = sizeof( float3 );
            Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( wrappedWorldMesh->MeshPositionBuffer.get() )->GetVertexBuffer().GetAddressOf(), &posStride, &offset );
        } else {
            // No position-only stream available: the wrapped buffer is packed, so decode it with
            // VS_ExPacked (stride 36).
            SetActiveVertexShader( VShaderID::VS_ExPacked );
            ActiveVS->Apply();
            swappedToDepthVS = true;
            UINT uStride = sizeof( ExVertexStructGPU );
            Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( wrappedWorldMesh->MeshVertexBuffer.get() )->GetVertexBuffer().GetAddressOf(), &uStride, &offset );
        }

        const size_t requiredSize = opaqueDrawArgs.size() * sizeof( D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS );
        FrameIndirectAllocation shadowIndirectAlloc = AcquireFrameIndirectAllocation( m_ShadowWorldIndirectPool,
            opaqueDrawArgs.data(),
            static_cast<unsigned int>(requiredSize),
            "ShadowWorldMeshIndirectArgs" );

        if ( shadowIndirectAlloc.Buffer ) {
            Context->IASetIndexBuffer( D3D11VertexBuffer::From( wrappedWorldMesh->MeshShadowIndexBuffer.get() )->GetVertexBuffer().Get(), DXGI_FORMAT_R32_UINT, 0 );

            DrawMultiIndexedInstancedIndirect( Context.Get(),
                static_cast<unsigned int>(opaqueDrawArgs.size()),
                shadowIndirectAlloc.Buffer->GetIndirectBuffer().Get(),
                shadowIndirectAlloc.OffsetInBytes,
                sizeof( D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS ) );
        }
    }

    if ( ShadowPass_DrawSunBlockers( sunBlockers ) ) swappedToDepthVS = true;

    if ( !alphaMeshes.empty() ) {
        TracyD3D11ZoneCGX( "ShadowPass_DrawWorldMesh_Indirect::AlphaSubmission" );
        auto _scopeAlphaSubmission = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh_Indirect::AlphaSubmission" ) );
        std::sort( alphaMeshes.begin(), alphaMeshes.end(),
            []( const auto& a, const auto& b ) { return std::get<0>( a ) < std::get<0>( b ); } );

        // Alpha-test needs TexCoord: use the packed full stream + VS_ExPacked (the opaque pass above
        // may have swapped in the position-only shader).
        SetActiveVertexShader( VShaderID::VS_ExPacked );
        ActiveVS->Apply();
        swappedToDepthVS = true;
        BindWrappedWorldMeshPacked( wrappedWorldMesh );  // packed VB + 32-bit MeshIndexBuffer

        ActivePS->Apply();
        zCTexture* lastTex = nullptr;
        Context->PSSetShaderResources( 0, 3, s_nullSRVs );

        for ( const auto& [tex, mesh, mat] : alphaMeshes ) {
            if ( tex != lastTex ) {
                if ( tex->GetCacheState() == zRES_CACHED_IN ) {
                    auto t = GetSrvFromGfx( tex->GetSurface()->GetEngineTexture() );
                    Context->PSSetShaderResources( 0, 1, &t );
                    lastTex = tex;
                }
            }

            BindMaterialFx( mat );
            DrawVertexBufferIndexedUINT( nullptr, nullptr,
                GetShadowAwareIndexCount( mesh, true ),
                mesh->BaseIndexLocation );
        }
        BindMaterialFx( nullptr );
    }

    // Restore the neutral VS_Ex for whatever the caller draws next (e.g. VOBs); the world-mesh
    // submissions may have left VS_ExDepth or VS_ExPacked active.
    if ( swappedToDepthVS ) {
        SetActiveVertexShader( VShaderID::VS_Ex );
        ActiveVS->Apply();
    }
}

void D3D11GraphicsEngine::ShadowPass_DrawWorldMesh( const std::vector<WorldMeshSectionInfo*>& visibleSections, const Frustum* cullingFrustum )
{
    TracyD3D11ZoneCGX( "ShadowPass_DrawWorldMesh" );
    auto _scopeShadowPass = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh" ) );

    float alphaRef = Engine::GAPI->GetRendererState().GraphicsState.FF_AlphaRef;

    static thread_local std::vector<WorldMeshInfo*> opaqueMeshes;
    static thread_local std::vector<std::tuple<zCTexture*, MeshInfo*, zCMaterial*>> alphaMeshes;
    static thread_local std::vector<WorldMeshInfo*> sunBlockers;
    opaqueMeshes.clear();
    alphaMeshes.clear();
    sunBlockers.clear();

    {
        ZoneScopedN( "ShadowPass_DrawWorldMesh::Classify" );
        auto _scopeClassify = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh::Classify" ) );
        for ( const WorldMeshSectionInfo* section : visibleSections ) {
            for ( const auto& meshPair : section->WorldMeshes ) {
                // Skip non-standard materials (water, portals, etc.)
                const auto materialType = meshPair.first.Info->MaterialType;
                if ( materialType != MaterialInfo::MT_None && materialType != MaterialInfo::MT_SunBlocker )
                    continue;

                if ( cullingFrustum && !Engine::GAPI->IsWorldMeshVisibleInFrustum( meshPair.second, *cullingFrustum ) ) {
                    continue;
                }

                // we don't draw alpha stuff into shadowmaps.
                if ( (meshPair.first.Material->GetAlphaFunc() > zMAT_ALPHA_FUNC_NONE &&
                    meshPair.first.Material->GetAlphaFunc() != zMAT_ALPHA_FUNC_TEST)
                        || (meshPair.first.Material->GetAlphaFunc() == 0 && zColor( meshPair.first.Material->GetColor() ).bgra.alpha < 255) ) {
                    continue;
                }

                if ( materialType == MaterialInfo::MT_SunBlocker ) {
                    sunBlockers.push_back( meshPair.second );
                    continue;
                }

                zCTexture* texSingle = meshPair.first.Material ? meshPair.first.Material->GetTextureSingle() : nullptr;

                // Waving casters draw per material like alpha-tested ones, so BindMaterialFx reaches the VS
                if ( ( texSingle && texSingle->HasAlphaChannel() && alphaRef > 0.0f ) || MaterialFx::HasVertexMotion( meshPair.first.Material ) ) {
                    // Need alpha testing - cache texture
                    zCTexture* tex = meshPair.first.Material->GetAniTexture();
                    if ( tex && tex->GetCacheState() == zRES_CACHED_IN ) {
                        alphaMeshes.emplace_back( tex, meshPair.second, meshPair.first.Material );
                    }
                } else {
                    opaqueMeshes.push_back( meshPair.second );
                }
            }
        }
    }

    if ( opaqueMeshes.empty() && alphaMeshes.empty() && sunBlockers.empty() ) {
        return;
    }

    MeshInfo* wrappedWorldMesh = Engine::GAPI->GetWrappedWorldMesh();
    UINT offset = 0;
    bool swappedToDepthVS = false;

    // Draw all opaque meshes without pixel shader (depth only)
    if ( !opaqueMeshes.empty() ) {
        TracyD3D11ZoneCGX( "ShadowPass_DrawWorldMesh::OpaqueSubmission" );
        auto _scopeOpaqueSubmission = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh::OpaqueSubmission" ) );
        // Unbind PS
        D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );

        // For pure depth output (null PS) the transform only needs Position, so feed the slim
        // 12-byte position-only stream + a position-only vertex shader.
        const bool usePositionStream = wrappedWorldMesh->MeshPositionBuffer != nullptr;
        if ( usePositionStream ) {
            SetActiveVertexShader( VShaderID::VS_ExDepth );
            ActiveVS->Apply();
            swappedToDepthVS = true;
            UINT posStride = sizeof( float3 );
            Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( wrappedWorldMesh->MeshPositionBuffer.get() )->GetVertexBuffer().GetAddressOf(), &posStride, &offset );
        } else {
            // No position-only stream available: the wrapped buffer is packed, so decode it with
            // VS_ExPacked (stride 36).
            SetActiveVertexShader( VShaderID::VS_ExPacked );
            ActiveVS->Apply();
            swappedToDepthVS = true;
            UINT uStride = sizeof( ExVertexStructGPU );
            Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( wrappedWorldMesh->MeshVertexBuffer.get() )->GetVertexBuffer().GetAddressOf(), &uStride, &offset );
        }

        Context->IASetIndexBuffer( D3D11VertexBuffer::From( wrappedWorldMesh->MeshShadowIndexBuffer.get() )->GetVertexBuffer().Get(), DXGI_FORMAT_R32_UINT, 0 );

        for ( auto mesh : opaqueMeshes ) {
            DrawVertexBufferIndexedUINT( nullptr, nullptr,
                GetShadowAwareIndexCount( mesh, false ),
                mesh->BaseShadowIndexLocation );
        }
    }

    if ( ShadowPass_DrawSunBlockers( sunBlockers ) ) swappedToDepthVS = true;

    // Draw alpha-tested meshes with texture binding
    if ( !alphaMeshes.empty() ) {
        TracyD3D11ZoneCGX( "ShadowPass_DrawWorldMesh::AlphaSubmission" );
        auto _scopeAlphaSubmission = RecordGraphicsEvent( GE_NAME( "ShadowPass_DrawWorldMesh::AlphaSubmission" ) );
        // Sort by texture to minimize binding changes
        std::sort( alphaMeshes.begin(), alphaMeshes.end(),
            []( const auto& a, const auto& b ) { return std::get<0>( a ) < std::get<0>( b ); } );

        // Alpha-test needs TexCoord, so use the packed full stream + VS_ExPacked (the opaque pass
        // above may have swapped in the position-only shader).
        SetActiveVertexShader( VShaderID::VS_ExPacked );
        ActiveVS->Apply();
        swappedToDepthVS = true;
        BindWrappedWorldMeshPacked( wrappedWorldMesh );  // packed VB + 32-bit MeshIndexBuffer

        ActivePS->Apply();
        zCTexture* lastTex = nullptr;

        Context->PSSetShaderResources( 0, 3, s_nullSRVs );

        for ( const auto& [tex, mesh, mat] : alphaMeshes ) {
            if ( tex != lastTex ) {
                if ( tex->GetCacheState() == zRES_CACHED_IN ) {
                    auto t = GetSrvFromGfx(tex->GetSurface()->GetEngineTexture());
                    Context->PSSetShaderResources( 0, 1, &t );
                    lastTex = tex;
                }
            }
            BindMaterialFx( mat );
            DrawVertexBufferIndexed( nullptr, nullptr,
                GetShadowAwareIndexCount( mesh, true ),
                mesh->BaseIndexLocation );
        }
        BindMaterialFx( nullptr );
    }

    // Restore the full-attribute shader for the rest of the shadow pass (the opaque-only path may
    // have left the position-only shader active).
    if ( swappedToDepthVS ) {
        SetActiveVertexShader( VShaderID::VS_Ex );
        ActiveVS->Apply();
    }
}

/** Draws everything around the given position */
void XM_CALLCONV D3D11GraphicsEngine::DrawWorldAroundForWorldShadow( FXMVECTOR position,
    float sectionRange,
    const RenderShadowmapsParams& params ) {

    auto& renderState = Engine::GAPI->GetRendererState();
    // Setup renderstates
    renderState.RasterizerState.SetDefault();
    renderState.RasterizerState.CullMode =
        params.CullFront ? GothicRasterizerStateInfo::CM_CULL_FRONT
        : GothicRasterizerStateInfo::CM_CULL_BACK;
    if ( params.DontCull )
        renderState.RasterizerState.CullMode =
        GothicRasterizerStateInfo::CM_CULL_NONE;

    renderState.RasterizerState.DepthClipEnable = true;
    // Slope-scaled depth bias pushes caster depth away from the light along sloped
    // surfaces, removing shadow acne/stepping on thin geometry and in crevices.
    renderState.RasterizerState.SlopeScaledDepthBias =
        renderState.RendererSettings.DebugSettings.ShadowCascades.ShadowDepthSlopeBias;
    // renderState.RasterizerState.ZBias = 0.12;
    renderState.RasterizerState.SetDirty();

    renderState.DepthState.SetDefault();
    renderState.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::ECompareFunc::CF_COMPARISON_LESS_EQUAL;
    renderState.DepthState.SetDirty();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();

    Engine::GAPI->ResetWorldTransform();
    Engine::GAPI->SetViewTransformXM( view );

    // Set shader
    SetActivePixelShader( PShaderID::PS_DiffuseAlphaTestShadows );
    auto defaultPS = ActivePS;
    SetActiveVertexShader( VShaderID::VS_Ex );

    // Set constant buffer
    renderState.GraphicsState.FF_AlphaRef = 170.0f / 255.0f; // zRnd_D3D uses 0xb0 = 170 as default alpha ref
    ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &renderState.GraphicsState, sizeof(renderState.GraphicsState));

    GSky* sky = Engine::GAPI->GetSky();
    ActivePS->UpdateBuffer("Atmosphere", &sky->GetAtmosphereCB(), sizeof(sky->GetAtmosphereCB()));

    // Init drawcalls
    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    const XMMATRIX identityMatrix = XMMatrixIdentity();
    ActiveVS->UpdateBuffer("Matrices_PerInstances", &identityMatrix, sizeof(identityMatrix));

    float3 fPosition; XMStoreFloat3( &fPosition, position );
    DistortionTexture->BindToPixelShader( 0 );

    BindDynamicCBToPixelShader( ActivePS->GetInputIndex( "DIST_Distance" ), InfiniteRangeCB );

    UpdateRenderStates();

    auto enableCulling = renderState.RendererSettings.IsShadowFrustumCullingEnabled();

    bool colorWritesEnabled =
        renderState.BlendState.ColorWritesEnabled;
    float alphaRef = renderState.GraphicsState.FF_AlphaRef;
    const Frustum* currentFrustum = nullptr;
    Frustum alwaysContainingFrustum;

    if ( params.CascadeIndex != -1 && params.CascadeCameraReplacements ) {
        currentFrustum = &params.CascadeCameraReplacements->at( params.CascadeIndex ).frustum;
    } else if ( Engine::GAPI->GetCameraReplacementPtr() != nullptr ) {
        currentFrustum = &Engine::GAPI->GetCameraReplacementPtr()->frustum;
    }

    if ( !currentFrustum || !currentFrustum->IsValid() ) {
        alwaysContainingFrustum = Frustum::AlwaysContainingFrustum();
        currentFrustum = &alwaysContainingFrustum;
    }

    if ( renderState.RendererSettings.DrawWorldMesh ) {
        TracyD3D11ZoneCGX( "Shadows::DrawWorldMesh" );
        auto _1 = RecordGraphicsEvent( GE_NAME( "Shadows::DrawWorldMesh" ) );

        static thread_local std::vector<WorldMeshSectionInfo*> visibleSections;
        visibleSections.clear();
        Engine::GAPI->CollectVisibleSections( visibleSections, currentFrustum, false );

        if ( renderState.RendererSettings.DebugSettings.FeatureSet.UseMDI ) {
            MeshInfo* wrappedWorldMesh = Engine::GAPI->GetWrappedWorldMesh();
            if ( wrappedWorldMesh
                && wrappedWorldMesh->MeshVertexBuffer
                && wrappedWorldMesh->MeshIndexBuffer
                && wrappedWorldMesh->MeshShadowIndexBuffer
                ) {
                ShadowPass_DrawWorldMesh_Indirect( visibleSections, currentFrustum );
            } else {
                ShadowPass_DrawWorldMesh( visibleSections, currentFrustum );
            }
        } else {
            ShadowPass_DrawWorldMesh( visibleSections, currentFrustum );
        }
        // Snow as geometry casts into the sun cascades (D3D11SnowShell)
        if ( params.CascadeIndex != -1 ) DrawSnowGeometryCaster();
    }

    const bool isCloseCascade = params.CascadeIndex < std::clamp(renderState.RendererSettings.NumShadowCascades, 1, 3);
    if ( renderState.RendererSettings.DrawVOBs ) {
        ZoneScopedN( "Shadows::DrawVOBs" );

        static std::vector<VobInfo*> potentialCasters;
        std::vector<VobInfo*>& vobs = potentialCasters;
        if ( params.CascadeIndex != -1 ) {
            auto renderQueue = ShadowMaps->GetRenderQueue( params.CascadeIndex );
            renderQueue->ProcessQueue();

            vobs = renderQueue->GetVobs();
        } else {
            static std::vector<VobLightInfo*> _1;
            static std::vector<SkeletalVobInfo*> _2;
            potentialCasters.reserve( 1024 );
            potentialCasters.clear();
            // Static only for their capacity: never cleared, they grew by every visible light and skeletal vob
            // every frame it rained (out of memory in a long session) and kept pointers to freed infos.
            _1.clear();
            _2.clear();

            LegacyRenderQueueProxy q( potentialCasters, _1, _2 );
            RndCullContext ctx;
            ctx.queue = &q;
            ctx.cameraPosition = Engine::GAPI->GetCameraPosition();
            ctx.stage = RenderStage::STAGE_DRAW_WORLD;
            ctx.frustum = *currentFrustum;
            const auto& rs = renderState.RendererSettings;
            ctx.drawDistances.OutdoorVobs = rs.OutdoorVobDrawRadius;
            ctx.drawDistances.OutdoorVobsSmall = rs.OutdoorSmallVobDrawRadius;
            ctx.drawDistances.IndoorVobs = rs.IndoorVobDrawRadius;
            ctx.drawDistances.VisualFX = rs.VisualFXDrawRadius;
            ctx.drawDistancesSq.OutdoorVobs = ctx.drawDistances.OutdoorVobs * ctx.drawDistances.OutdoorVobs;
            ctx.drawDistancesSq.OutdoorVobsSmall = ctx.drawDistances.OutdoorVobsSmall * ctx.drawDistances.OutdoorVobsSmall;
            ctx.drawDistancesSq.IndoorVobs = ctx.drawDistances.IndoorVobs * ctx.drawDistances.IndoorVobs;
            ctx.drawDistancesSq.VisualFX = ctx.drawDistances.VisualFX * ctx.drawDistances.VisualFX;
            ctx.drawFlags.DrawVOBs = rs.DrawVOBs;
            ctx.drawFlags.DrawMobs = rs.DrawMobs;
            ctx.drawFlags.EnableDynamicLighting = rs.EnableDynamicLighting;
            ctx.drawFlags.EnableOcclusionCulling = false; // shadows do not use the players view frustum for culling, so occlusion culling would be inaccurate and cause popping.
            ctx.drawFlags.CullVobs = rs.DebugSettings.Culling.CullVobs;
            ctx.drawFlags.CollectIndoorVobs = true;
            ctx.drawFlags.CollectMobs = true;
            // The rain map needs no lights, and only the main camera pass may create light infos and shadow
            // cubes (GothicAPI::CollectVisibleVobs).
            ctx.drawFlags.CollectLights = false;
            Engine::GAPI->CollectVisibleVobs( ctx );
        }

        // clear any residue of main render pass
        for ( auto const& staticMeshVisual : Engine::GAPI->GetStaticMeshVisuals() ) {
            staticMeshVisual.second->StartNewFrame();
        }

        for ( auto& it : vobs ) {
            // Still being filled in on a worker thread (GothicAPI::OnAddVob's async
            // Extract3DSMeshFromVisual2Async) - don't add an instance for it yet, same as the main pass.
            if ( !it->VisualInfo->GetIsReady() ) continue;

            // process any vobs only visible in this cascade
            VobInstanceInfo vii = {};
            PackAffine3x4( vii.world, it->WorldMatrix );
            PackAffine3x4( vii.prevWorld, it->HasValidPrevMatrix ? it->PrevWorldMatrix : it->WorldMatrix );
            ApplyWaterBob( vii, *it );
            vii.color = it->GroundColor;
            vii.windStrenth = 0.0f;
            vii.canBeAffectedByPlayer = 0;

            zTAnimationMode aniMode = it->Vob->GetVisualAniMode();
            if ( aniMode != zVISUAL_ANIMODE_NONE ) {
                vii.canBeAffectedByPlayer = (!it->Vob->GetDynColl() ? 1.0f : 0.0f);
                GothicAPI::ProcessVobAnimation( it->Vob, aniMode, vii );
            }

            MeshVisualInfo* mvi = reinterpret_cast<MeshVisualInfo*>(it->VisualInfo);
            mvi->Instances.push_back( vii );
            mvi->InstanceVobs.push_back( it->Vob );
        }

        TracyD3D11ZoneNX( "Shadows::DrawVOBs" );
        auto _1 = RecordGraphicsEvent( GE_NAME( "Shadows::DrawVOBs" ) );

        const size_t shadowInstanceCount = vobs.empty() ? 1 : vobs.size();
        const unsigned int vobInstStride = VobInstanceUploadStride();
        const unsigned int shadowInstancingBytes = static_cast<unsigned int>(
            shadowInstanceCount * vobInstStride );
        FrameInstancingAllocation shadowInstancingAlloc = AcquireFrameInstancingAllocation(
            m_ShadowVobInstancingPool, shadowInstancingBytes, "ShadowVobInstancingBuffer" );
        D3D11VertexBuffer* shadowInstancingBuffer = shadowInstancingAlloc.Buffer;
        int shadowInstancingMapFlag = D3D11VertexBuffer::M_WRITE_NO_OVERWRITE;
        if ( !shadowInstancingBuffer ) {
            Logging::Err( "Failed to acquire shadow vob instancing buffer." );
            shadowInstancingBuffer = DynamicInstancingBuffer.get();
            shadowInstancingAlloc.OffsetInBytes = 0;
            shadowInstancingMapFlag = D3D11VertexBuffer::M_WRITE_DISCARD;
            if ( shadowInstancingBuffer && shadowInstancingBuffer->GetSizeInBytes() < shadowInstancingBytes ) {
                shadowInstancingBuffer->Init( nullptr, shadowInstancingBytes,
                    D3D11VertexBuffer::B_VERTEXBUFFER,
                    D3D11VertexBuffer::U_DYNAMIC,
                    D3D11VertexBuffer::CA_WRITE,
                    "ShadowVobInstancingBufferFallback" );
            }
        }

        std::vector<MeshVisualInfo*> activeVisuals;
        activeVisuals.reserve( 256 ); // Reserve enough memory to avoid allocations
        for ( auto const& pair : Engine::GAPI->GetStaticMeshVisuals() ) {
            if ( !pair.second->Instances.empty() ) {
                activeVisuals.push_back( pair.second );
            }
        }

        // Morph-mesh casters are deformed per frame, so a cascade holding one can't be frozen by
        // LazyCascadeUpdate. UpdateMorphMeshVisual is frame-idempotent, so running it here too is free.
        bool hasAnimatedCaster = false;
        if ( renderState.RendererSettings.AnimateStaticVobs ) {
            for ( MeshVisualInfo* visual : activeVisuals ) {
                if ( !IsMorphAnimating( visual ) ) continue;
                hasAnimatedCaster = true;
                WorldConverter::UpdateMorphMeshVisual( visual->MorphMeshVisual, visual );
            }
        }
        if ( ShadowMaps ) ShadowMaps->NoteCascadeAnimatedCasters( params.CascadeIndex, hasAnimatedCaster );

        // Apply instancing shader early so metadata indexing can be prepared before instance upload.
        SetActiveVertexShader( VShaderID::VS_ExInstancedObj );
        ActiveVS->Apply();
        const bool useWindMetadata = PrepareAndBindWindMetadata( activeVisuals );

        byte* data;
        UINT size;
        if ( shadowInstancingBuffer && SUCCEEDED( shadowInstancingBuffer->Map( shadowInstancingMapFlag,
            reinterpret_cast<void**>(&data), &size ) ) ) {
            UINT loc = 0;
            for ( auto const& staticMeshVisual : activeVisuals ) {
                staticMeshVisual->StartInstanceNum = loc;
                CopyVobInstances( data + shadowInstancingAlloc.OffsetInBytes + loc * vobInstStride,
                    staticMeshVisual->Instances.data(), staticMeshVisual->Instances.size(), vobInstStride );
                loc += staticMeshVisual->Instances.size();
            }
            shadowInstancingBuffer->Unmap();
        } else {
            Logging::Err( "Failed to map dynamic instancing buffer for vobs." );
        }

        // Unbind PS
        D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );

        ConstantBufferSlot windBuffer = INVALID_SHADER_CB_SLOT;
        if ( ActiveVS &&
            (renderState.RendererSettings.WindQuality > 0 || renderState.RendererSettings.HeroAffectsObjects) ) {
            windBuffer = ActiveVS->GetInputIndex( "WindParams" );
        }

        XMFLOAT3 vPlayerPosition = Engine::GAPI->GetPlayerVob() ? Engine::GAPI->GetPlayerVob()->GetPositionWorld() : XMFLOAT3( 0, 0, 0 );
        g_windBuffer.playerPos = float3( vPlayerPosition.x, vPlayerPosition.y, vPlayerPosition.z );
        if ( windBuffer != INVALID_SHADER_CB_SLOT ) {
            BindDynamicCBToVertexShader(windBuffer, AllocateDynamicCB(&g_windBuffer));
        }

        UINT dynOffset[] = { shadowInstancingAlloc.OffsetInBytes };
        UINT dynuStride[] = { vobInstStride };

        ID3D11Buffer* buffers[1] = {
            shadowInstancingBuffer->GetVertexBuffer().Get()
        };

        GetContext()->IASetVertexBuffers( 1, 1, buffers, dynuStride, dynOffset );

        // Draw all vobs the player currently sees
        D3D11PShader* currPs = nullptr;

        size_t numMeshesToDraw = 0;
        for ( auto const& staticMeshVisual : activeVisuals ) {
            if ( staticMeshVisual->Instances.empty() ) continue;
            for ( auto const& itt : staticMeshVisual->MeshesByTexture ) {
                std::vector<MeshInfo*>& mlist = staticMeshVisual->MeshesByTexture[itt.first];
                if ( mlist.empty() ) continue;
                for ( unsigned int i = 0; i < mlist.size(); i++ ) {
                    ++numMeshesToDraw;
                }
            }
        }
        std::vector<std::tuple<MeshVisualInfo*, MeshKey, MeshInfo*, uint64_t>> instancedMeshesToDraw;
        instancedMeshesToDraw.reserve( numMeshesToDraw );

        for ( auto const& staticMeshVisual : activeVisuals ) {
            if ( staticMeshVisual->Instances.empty() ) continue;
            for ( auto const& itt : staticMeshVisual->MeshesByTexture ) {
                const std::vector<MeshInfo*>& mlist = itt.second;

                uint64_t sortKeyBase = 0;
                if ( itt.first.Material && itt.first.Material->GetAniTexture() ) {
                    if ( itt.first.Material->GetAniTexture()->GetCacheState() != zRES_CACHED_IN ) {
                        continue; // cant draw if no texture
                    }
                    sortKeyBase = BuildSortKeyBase( itt.first.Material );
                }

                if ( mlist.empty() ) continue;
                for ( unsigned int i = 0; i < mlist.size(); i++ ) {
                    MeshInfo* mi = mlist[i];

                    instancedMeshesToDraw.emplace_back( staticMeshVisual, itt.first, mi, sortKeyBase + mi->meshId );
                }
            }
        }

        std::sort( instancedMeshesToDraw.begin(), instancedMeshesToDraw.end(), []( const std::tuple<MeshVisualInfo*, MeshKey, MeshInfo*, uint64_t>& a, const std::tuple<MeshVisualInfo*, MeshKey, MeshInfo*, uint64_t>& b ) {
            return std::get<3>( a ) < std::get<3>( b );
        } );

        zCTexture* previousTx = nullptr;
        MeshVisualInfo* lastWindVisual = nullptr;

        // use LOD shadows only for last cascade for now, as it looks uuuugly in gothic 1 due to mesh trees becoming large blobs.
        // TODO: Maybe we need more LOD levels for large geometry?
        // DebugSettings.ShadowCascades.FirstLodCascade overrides that: -1 keeps the automatic rule, any other
        // value is the first cascade allowed to take the LOD buffer (>= NumShadowCascades disables it).
        const int lastCascade = std::max( renderState.RendererSettings.NumShadowCascades - 1, 0 );
        const int firstLodCascadeSetting = renderState.RendererSettings.DebugSettings.ShadowCascades.FirstLodCascade;
        const int lodCascadeStart = firstLodCascadeSetting < 0
            ? std::max( lastCascade, FIRST_LOD_SHADOW_CASCADE )
            : firstLodCascadeSetting;

        for ( auto const& [staticMeshVisual, meshKey, meshInfo, _] : instancedMeshesToDraw ) {
            if ( !useWindMetadata && windBuffer != INVALID_SHADER_CB_SLOT && lastWindVisual != staticMeshVisual ) {
                lastWindVisual = staticMeshVisual;
                g_windBuffer.minHeight = staticMeshVisual->BBox.Min.y;
                g_windBuffer.maxHeight = staticMeshVisual->BBox.Max.y; 
                BindDynamicCBToVertexShader(windBuffer, AllocateDynamicCB(&g_windBuffer));
            }

            zCTexture* tx = meshKey.Material->GetAniTexture();

            bool bindTexture = tx
                && ((tx->GetCacheState() == zRES_CACHED_IN && tx->HasAlphaChannel()) 
                    || colorWritesEnabled
                    || meshKey.Material->GetAlphaFunc() != zRND_ALPHA_FUNC_NONE);

            // also ignore the fact that something is alpha-tested if its the last cascade
            // will cause some pop-in, but allows us to render much less expensive verticies
            const bool isAlpha = bindTexture && (params.CascadeIndex < lodCascadeStart);

            if ( bindTexture ) {
                if ( previousTx != tx ) {
                    if ( tx->GetCacheState() == zRES_CACHED_IN ) {
                        auto t = GetSrvFromGfx(tx->GetSurface()->GetEngineTexture());
                        Context->PSSetShaderResources( 0, 1, &t );
                        auto nextPs = defaultPS.get();
                        if ( currPs != nextPs ) {
                            currPs = nextPs;
                            currPs->Apply();
                        }
                        previousTx = tx;
                    } else
                        continue;
                }

            } else {
                // Unbind PS
                if ( currPs != nullptr ) {
                    D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
                    currPs = nullptr;
                }
            }

            MeshInfo* mi = meshInfo;

            // Draw batch

            /* Dont re-bind buffer all the time*/
            const auto vb = D3D11VertexBuffer::From( mi->GetMeshVertexBuffer() );
            const auto ib = D3D11VertexBuffer::From( GetShadowAwareIndexBuffer( mi, isAlpha, params.CascadeIndex, lodCascadeStart ) );

            UINT offset[] = { 0 };
            UINT uStride[] = { sizeof( ExVertexStruct ) };
            ID3D11Buffer* buffers[1] = {
                vb->GetVertexBuffer().Get()
            };

            auto numIndices = static_cast<size_t>(GetShadowAwareIndexCount( mi, isAlpha, params.CascadeIndex, lodCascadeStart ));
            const auto numInstances = staticMeshVisual->Instances.size();
            const auto startInstanceNum = staticMeshVisual->StartInstanceNum;
            const auto indexOffset = 0;

            GetContext()->IASetVertexBuffers( 0, 1, buffers, uStride, offset );

            Context->IASetIndexBuffer( ib->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );

            unsigned int max =
                renderState.RendererSettings.MaxNumFaces * 3;
            numIndices = max != 0 ? (numIndices < max ? numIndices : max) : numIndices;

            // Draw the batch
            BindMaterialFx( meshKey.Material );
            GetContext()->DrawIndexedInstanced( numIndices, numInstances, indexOffset, 0,
                startInstanceNum );

            renderState.RendererInfo.FrameDrawnTriangles +=
                (numIndices / 3) * numInstances;

            renderState.RendererInfo.FrameDrawnVobs++;
        }
        BindMaterialFx( nullptr );

        if ( useWindMetadata ) {
            UnbindWindMetadata();
        }

        for ( auto [_, sm] : Engine::GAPI->GetStaticMeshVisuals() ) {
            sm->StartNewFrame();
        }
    }

    if ( renderState.RendererSettings.DrawSkeletalMeshes
        && (isCloseCascade || renderState.RendererSettings.ShadowFrustumCullingMode == GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_DISABLED) ) {
        ZoneScopedN( "Shadows::DrawSkeletalMeshes" );
        auto _1 = RecordGraphicsEvent( GE_NAME( "Shadows::DrawSkeletalMeshes" ) );

        auto skeletalRadiusSq = renderState.RendererSettings.SkeletalMeshDrawRadius
            * renderState.RendererSettings.SkeletalMeshDrawRadius;
        XMVECTOR vSkeletalRadiusSq = XMVectorReplicate( skeletalRadiusSq );

        // Draw skeletal meshes

        static std::vector<SkeletalVobInfo*> animatedSkeletalMeshVobs;
        animatedSkeletalMeshVobs.clear();

        for ( auto const& skeletalMeshVob : Engine::GAPI->GetSkeletalMeshVobs() ) {
            if ( !skeletalMeshVob->VisualInfo ) continue;

            // Ghosts shouldn't have shadows
            if ( skeletalMeshVob->Vob->GetVisualAlpha() && skeletalMeshVob->Vob->GetVobTransparency() < 0.7f ) {
                continue;
            }

            if ( XMVector3Greater( XMVector3LengthSq( skeletalMeshVob->Vob->GetPositionWorldXM() - position ), vSkeletalRadiusSq ) ) {
                continue;  // Skip out of range
            }

            if ( enableCulling ) {
                if ( !currentFrustum->Intersects( skeletalMeshVob->Vob->GetBBox() ) ) {
                    // Not hitting our frustum and not the active view.
                    continue;
                }
            }

            animatedSkeletalMeshVobs.push_back( skeletalMeshVob );
        }
        bool drawAttachments = true;
        if ( renderState.RendererSettings.ShadowFrustumCullingMode
            == GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_AGGRESSIVE ) {
            drawAttachments = params.CascadeIndex <= 1; // skip attachments on higher cascades, player won't notice, hopefully
        }
        // we should not need to update the skeletal meshes again, as they were updated before drawing the main scene
        DrawSkeletalMeshVobs( animatedSkeletalMeshVobs, FLT_MAX, false, drawAttachments );
    }

    if ( renderState.RendererSettings.DrawVOBs
        && isCloseCascade && params.DrawVegetation ) {
        ZoneScopedN( "Shadows::DrawVegetation" );
        auto _1 = RecordGraphicsEvent( GE_NAME( "Shadows::DrawVegetation" ) );

        if ( !Engine::GAPI->GetVegetationBoxes().empty()) {
            const float drawRadius = Engine::GAPI->GetRendererState().RendererSettings.OutdoorSmallVobDrawRadius;
            const float drawRadiusSq = drawRadius * drawRadius;
            const XMFLOAT3 camPos = fPosition;

            bool inView = false;

            XMFLOAT3 bbMin, bbMax;
            DirectX::BoundingBox aabb;
            GrassConstantBuffer gcb;

            for ( auto const& vegetationBox : Engine::GAPI->GetVegetationBoxes() ) {
                vegetationBox->GetBoundingBox( &bbMin, &bbMax );

                const float distSq = Toolbox::ComputePointAABBDistanceSq( camPos, bbMin, bbMax );
                if ( distSq > drawRadiusSq )
                    continue;

                if ( enableCulling ) {
                    aabb.Center = XMFLOAT3( (bbMin.x + bbMax.x) * 0.5f, (bbMin.y + bbMax.y) * 0.5f, (bbMin.z + bbMax.z) * 0.5f );
                    aabb.Extents = XMFLOAT3( (bbMax.x - bbMin.x) * 0.5f, (bbMax.y - bbMin.y) * 0.5f, (bbMax.z - bbMin.z) * 0.5f );
                    if ( !currentFrustum->Intersects( aabb ) ) {
                        // Not hitting our frustum and not the active view.
                        continue;
                    }
                }
                
                if (!inView) {
                    inView = true;
                    GVegetationBox::PrepareRenderShadowPipeline();

                    GVegetationBox::PopulateConstantBuffer(view, gcb);
                    auto cbAllocation = PerObjectMaterialInfoPooledBuffer->Allocate(&gcb, sizeof(gcb));
                
                    UINT firstConstant = cbAllocation.offsetInBytes / 16;
                    UINT numConstants = cbAllocation.sizeInBytes / 16;
                    GetContext()->VSSetConstantBuffers1( 1, 1, &cbAllocation.pBuffer, &firstConstant, &numConstants );
                }
                
                vegetationBox->RenderVegetationShadow( );
            }
        }
    }

    renderState.BlendState.ColorWritesEnabled = true;
    renderState.BlendState.SetDirty();
}

void D3D11GraphicsEngine::DrawVegetationGeometryPass(const std::list<GVegetationBox*>& vegetationBoxes)
{
    if (!vegetationBoxes.empty()) {
        ZoneScopedN( "Additonal Vegetation" );
        auto _1 = Engine::GraphicsEngine->RecordGraphicsEvent( GE_NAME( "Additonal Vegetation" ) );
        
        const auto& camPos = Engine::GAPI->GetCameraPosition();
        const float drawRadius = Engine::GAPI->GetRendererState().RendererSettings.OutdoorSmallVobDrawRadius;
        const float drawRadiusSq = drawRadius * drawRadius;

        bool inView = false;
        XMFLOAT3 bbMin, bbMax;
        const XMMATRIX view = XMMatrixTranspose( Engine::GAPI->GetViewMatrixXM() );
        GrassConstantBuffer gcb;
        for ( auto const& vegetationBox : vegetationBoxes ) {
            vegetationBox->GetBoundingBox( &bbMin, &bbMax );

            float distSq = Toolbox::ComputePointAABBDistanceSq( camPos, bbMin, bbMax );
            if ( distSq > drawRadiusSq )
                continue;
            
            zTBBox3D box{ bbMin, bbMax };
            if ( Engine::GAPI->GetCameraBBox3DInFrustum( box, EGothicCullFlags::CullSidesNear ) == ZTCAM_CLIPTYPE_OUT )
                continue;
            
            if (!inView) {
                inView = true;
                GVegetationBox::PrepareRenderGeometryPipeline();

                GVegetationBox::PopulateConstantBuffer(view, gcb);
                auto cbAllocation = PerObjectMaterialInfoPooledBuffer->Allocate(&gcb, sizeof(gcb));
                
                UINT firstConstant = cbAllocation.offsetInBytes / 16;
                UINT numConstants = cbAllocation.sizeInBytes / 16;
                GetContext()->VSSetConstantBuffers1( 1, 1, &cbAllocation.pBuffer, &firstConstant, &numConstants );
                GetContext()->PSSetConstantBuffers1( 1, 1, &cbAllocation.pBuffer, &firstConstant, &numConstants );
            }

            vegetationBox->RenderVegetation( );
        }
        if (inView) {
            GVegetationBox::ResetRenderGeometryPipeline();
        }
    }
}

/** Update morph mesh visual */
void D3D11GraphicsEngine::UpdateMorphMeshVisual() {
    const auto& staticMeshVisuals = Engine::GAPI->GetStaticMeshVisuals();

    for ( auto const& staticMeshVisual : staticMeshVisuals ) {
        if ( !staticMeshVisual.second->MorphMeshVisual ) continue;
        if ( staticMeshVisual.second->Instances.empty() ) continue;
        WorldConverter::UpdateMorphMeshVisual( staticMeshVisual.second->MorphMeshVisual, staticMeshVisual.second );
    }
}
namespace {
    void UpdateMorphMeshVisuals( std::vector<MeshVisualInfo*>& staticMeshVisuals ) {
        for ( auto const& staticMeshVisual : staticMeshVisuals ) {
            if ( !staticMeshVisual->MorphMeshVisual ) continue;
            if ( staticMeshVisual->Instances.empty() ) continue;
            WorldConverter::UpdateMorphMeshVisual( staticMeshVisual->MorphMeshVisual, staticMeshVisual );
        }
    }
}

bool D3D11GraphicsEngine::PrepareAndBindWindMetadata( const std::vector<MeshVisualInfo*>& activeVisuals ) {
    if ( !ActiveVS || activeVisuals.empty() ) {
        return false;
    }

    if ( ActiveVS->GetInputIndex( "WindMetaData" ) == -1 ) {
        return false;
    }

    m_WindMetadataStaging.clear();
    m_WindMetadataStaging.reserve( activeVisuals.size() );

    for ( MeshVisualInfo* visual : activeVisuals ) {
        if ( !visual ) {
            continue;
        }

        const DWORD metadataIndex = static_cast<DWORD>(m_WindMetadataStaging.size());
        VobWindMetadata metadata = {};
        metadata.MinHeight = visual->BBox.Min.y;
        metadata.MaxHeight = visual->BBox.Max.y;
        m_WindMetadataStaging.push_back( metadata );

        for ( auto& instance : visual->Instances ) {
            // Keep the flag bits above the index (focus, engine light); VS_ExInstancedObj masks the index the same way.
            instance.GP_Slot = ( instance.GP_Slot & ~kGpSlotWindIndexMask ) | ( metadataIndex & kGpSlotWindIndexMask );
        }
    }

    if ( m_WindMetadataStaging.empty() ) {
        return false;
    }

    const UINT requiredSize = static_cast<UINT>(m_WindMetadataStaging.size() * sizeof( VobWindMetadata ));

    if ( !WindMetadataBuffer || WindMetadataBuffer->GetSizeInBytes() < requiredSize ) {
        WindMetadataBuffer = std::make_unique<D3D11VertexBuffer>();
        if ( XR_SUCCESS != WindMetadataBuffer->Init(
            nullptr,
            requiredSize,
            D3D11VertexBuffer::B_SHADER_RESOURCE,
            D3D11VertexBuffer::U_DYNAMIC,
            D3D11VertexBuffer::CA_WRITE,
            "WindMetadataBuffer",
            sizeof( VobWindMetadata ) ) ) {
            WindMetadataBuffer.reset();
            return false;
        }

        SetDebugName( WindMetadataBuffer->GetShaderResourceView().Get(), "WindMetadataBuffer->ShaderResourceView");
        SetDebugName( WindMetadataBuffer->GetVertexBuffer().Get(), "WindMetadataBuffer->Buffer" );
    }

    if ( XR_SUCCESS != WindMetadataBuffer->UpdateBuffer( m_WindMetadataStaging.data(), requiredSize ) ) {
        return false;
    }

    ActiveVS->BindResource( "WindMetaData", WindMetadataBuffer->GetShaderResourceView().Get() );
    return true;
}

void D3D11GraphicsEngine::UnbindWindMetadata() {
    if ( ActiveVS ) {
        ActiveVS->BindResource( "WindMetaData", nullptr );
    }
}

/** Updates wind direction and set time for shader. Body lives in WindAnimation.cpp now, shared with D3D12. */
void D3D11GraphicsEngine::ApplyWindProps( VS_ExConstantBuffer_Wind& windBuff ) {
    UpdateWindAnimation( windBuff );
}

/** Draws the static vobs instanced */
XRESULT D3D11GraphicsEngine::DrawVOBsInstanced() {
    static std::vector<VobInfo*> vobs;
    static std::vector<SkeletalVobInfo*> mobs;

    const auto& renderSettings = Engine::GAPI->GetRendererState().RendererSettings;

    {
        TracyD3D11ZoneCGX( "DrawVOBsInstanced" );
        auto _scopeDrawVOBsInstanced = RecordGraphicsEvent( GE_NAME( "DrawVOBsInstanced" ) );
        m_LastMaterialInfo = nullptr;
        SetDefaultStates();

        SetActivePixelShader( PShaderID::PS_Diffuse );
        SetActiveVertexShader( VShaderID::VS_ExInstancedObj );

        // Set constant buffer
        ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

        if ( GSky* sky = Engine::GAPI->GetSky() ) {
            ActivePS->UpdateBuffer("Atmosphere", &sky->GetAtmosphereCB(), sizeof(sky->GetAtmosphereCB()));
        }

        // Use default material info for now
        MaterialInfo defInfo = {};
        UINT materialInfoSlot = ActivePS->GetInputIndex( "MI_MaterialInfo" );
        auto defaultMaterialAllocation = PerObjectMaterialInfoPooledBuffer->Allocate( &defInfo.buffer, sizeof( defInfo.buffer ) );
        UINT firstConstant = defaultMaterialAllocation.offsetInBytes / 16;
        UINT numConstants = defaultMaterialAllocation.sizeInBytes / 16;
        GetContext()->PSSetConstantBuffers1( materialInfoSlot, 1, &defaultMaterialAllocation.pBuffer, &firstConstant, &numConstants );

        XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
        Engine::GAPI->SetViewTransformXM( view );

        if ( renderSettings.WireframeVobs ) {
            Engine::GAPI->GetRendererState().RasterizerState.Wireframe = true;
        }

        // Init drawcalls
        SetupVS_ExMeshDrawCall();
        SetupVS_ExConstantBuffer();

        ConstantBufferSlot windBuffer = INVALID_SHADER_CB_SLOT;
        if ( ActiveVS &&
            (Engine::GAPI->GetRendererState().RendererSettings.WindQuality > 0 || Engine::GAPI->GetRendererState().RendererSettings.HeroAffectsObjects) ) {
            windBuffer = ActiveVS->GetInputIndex( "WindParams" );
        }

        if ( windBuffer != INVALID_SHADER_CB_SLOT ) {
            ActiveVS->UpdateBuffer( windBuffer, &g_windBuffer, sizeof( g_windBuffer ) );
        }

        auto DIST_DistanceSlot = ActivePS->GetInputIndex( "DIST_Distance" );

        bool isZPrepass = RenderingStage == D3D11ENGINE_RENDER_STAGE::DES_Z_PRE_PASS;

        if ( !isZPrepass ) {
            m_AlphaMeshes.clear();
            m_AlphaMeshes.reserve( 64 );
        }

        if ( isZPrepass ) {
            D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
        }

        if ( renderSettings.DrawVOBs ||
            renderSettings.EnableDynamicLighting ) {
            if ( !m_FrameGeometryCache.vobInstancesUploaded ) {
                if ( !renderSettings.FixViewFrustum ||
                    (renderSettings.FixViewFrustum &&
                        vobs.empty()) ) {
                    m_FrameLights.clear();

                    UINT collect = EBspTreeCollectFlags::COLLECT_ALL_MUTATE;
                    if ( isZPrepass ) {
                        // collect &= ~(EBspTreeCollectFlags::COLLECT_LIGHTS);
                    }

                    ZoneScopedN( "DrawVOBsInstanced::CollectVisibleVobs" );
                    auto _scopeCollectVisibleVobs = RecordGraphicsEvent( GE_NAME( "DrawVOBsInstanced::CollectVisibleVobs" ) );
                    Engine::GAPI->CollectVisibleVobs( vobs, m_FrameLights, mobs, EGothicCullFlags::CullAll, (EBspTreeCollectFlags)collect );
                }
                // Snapshot mobs into cache — the static 'mobs' vector is cleared at
                // end of this function, so the lit pass would find it empty otherwise.
                m_FrameGeometryCache.cachedMobs = mobs;
            }
        }

        if ( renderSettings.DrawVOBs ) {
            auto _1 = Engine::GraphicsEngine->RecordGraphicsEvent( GE_NAME( "DrawVOBsInstanced->DrawVOBs" ) );
            TracyD3D11ZoneCGX( "DrawVOBsInstanced->VOBs" );

            auto& cache = m_FrameGeometryCache;
            D3D11VertexBuffer* instancingBuffer = cache.MainVobInstancingBuffer;

            if ( !cache.vobInstancesUploaded ) {
                ZoneScopedN( "DrawVOBsInstanced::BuildInstanceCache" );
                auto _scopeBuildInstanceCache = RecordGraphicsEvent( GE_NAME( "DrawVOBsInstanced::BuildInstanceCache" ) );
                // Build active visuals from Instances populated by CollectVisibleVobs above
                std::vector<MeshVisualInfo*> activeVisuals;
                activeVisuals.reserve( 256 );
                for ( auto const& pair : Engine::GAPI->GetStaticMeshVisuals() ) {
                    if ( !pair.second->Instances.empty() ) {
                        activeVisuals.push_back( pair.second );
                    }
                }

                if ( renderSettings.AnimateStaticVobs ) {
                    UpdateMorphMeshVisuals( activeVisuals );
                }

                cache.vobWindMetadataPrepared = PrepareAndBindWindMetadata( activeVisuals );
                cache.vobWindMetadata.clear();
                if ( cache.vobWindMetadataPrepared ) {
                    cache.vobWindMetadata = m_WindMetadataStaging;
                }

                // Snapshot visuals + instance data into cache so subsequent passes
                // don't rely on MeshVisualInfo::Instances, which may be mutated by shadow passes
                cache.vobVisuals.clear();
                cache.vobVisuals.reserve( activeVisuals.size() );
                {
                    UINT loc = 0;
                    for ( auto smv : activeVisuals ) {
                        FrameGeometryCache::CachedVobVisual cv;
                        cv.Visual = smv;
                        cv.Instances = smv->Instances;
                        cv.StartInstanceNum = loc;
                        loc += static_cast<UINT>(smv->Instances.size());
                        cache.vobVisuals.push_back( std::move( cv ) );
                    }
                }

                unsigned int totalInstances = 0;
                for ( const auto& cv : cache.vobVisuals ) {
                    totalInstances += static_cast<unsigned int>(cv.Instances.size());
                }

                const unsigned int vobInstStride = VobInstanceUploadStride();
                const unsigned int requiredBytes = (totalInstances > 0 ? totalInstances : 1u) * vobInstStride;
                FrameInstancingAllocation mainInstancingAlloc = AcquireFrameInstancingAllocation( m_MainVobInstancingPool,
                    requiredBytes, "MainVobInstancingBuffer" );
                instancingBuffer = mainInstancingAlloc.Buffer;
                if ( !instancingBuffer ) {
                    Logging::Err( "Failed to acquire main vob instancing buffer." );
                    return XR_FAILED;
                }

                byte* data;
                UINT size;

                if ( SUCCEEDED( instancingBuffer->Map( D3D11VertexBuffer::M_WRITE_NO_OVERWRITE,
                    reinterpret_cast<void**>(&data), &size ) ) ) {
                    for ( auto const& cv : cache.vobVisuals ) {
                        CopyVobInstances( data + mainInstancingAlloc.OffsetInBytes + cv.StartInstanceNum * vobInstStride,
                            cv.Instances.data(), cv.Instances.size(), vobInstStride );
                    }
                    instancingBuffer->Unmap();
                } else {
                    Logging::Err( "Failed to map dynamic instancing buffer for vobs." );
                }

                cache.MainVobInstancingBuffer = instancingBuffer;
                cache.MainVobInstancingBufferOffset = mainInstancingAlloc.OffsetInBytes;

                size_t numMeshesToDraw = 0;
                for ( auto const& cv : cache.vobVisuals ) {
                    for ( auto const& itt : cv.Visual->MeshesByTexture ) {
                        numMeshesToDraw += itt.second.size();
                    }
                }

                cache.sortedInstancedMeshes.clear();
                cache.sortedInstancedMeshes.reserve( numMeshesToDraw );

                for ( unsigned int visualIndex = 0; visualIndex < cache.vobVisuals.size(); ++visualIndex ) {
                    const auto& cv = cache.vobVisuals[visualIndex];
                    for ( auto const& itt : cv.Visual->MeshesByTexture ) {
                        const std::vector<MeshInfo*>& mlist = itt.second;
                        if ( mlist.empty() ) continue;

                        FrameGeometryCache::SortKeyBuilder sortKeyBase{ 0 };
                        if ( itt.first.Material ) {
                            const auto alphaFunc = itt.first.Material->GetAlphaFunc();
                            if ( alphaFunc > zMAT_ALPHA_FUNC_NONE && alphaFunc != zMAT_ALPHA_FUNC_TEST ) {
                                sortKeyBase.withAlphaType(2);
                            } else if ( alphaFunc == zMAT_ALPHA_FUNC_TEST ) {
                                sortKeyBase.withAlphaType(1);
                            }
                        }
                        if ( itt.first.Texture ) {
                            if ( itt.first.Texture->HasAlphaChannel() && sortKeyBase.GetAlphaType() == 0 ) {
                                sortKeyBase.withAlphaType(1);
                            }
                            sortKeyBase.withTexture(reinterpret_cast<size_t>(itt.first.Texture));
                        }

                        for ( MeshInfo* mi : mlist ) {
                            if ( !mi ) continue;

                            FrameGeometryCache::SortKeyBuilder meshSortKey = sortKeyBase; // copy current base key
                            meshSortKey.withMesh(mi->meshId);

                            FrameGeometryCache::CachedInstancedMeshDraw drawItem;
                            drawItem.VisualIndex = visualIndex;
                            drawItem.Mesh = itt.first;
                            drawItem.MeshEntry = mi;
                            drawItem.sortKey = meshSortKey;

                            cache.sortedInstancedMeshes.push_back( drawItem );
                        }
                    }
                }

                std::sort( cache.sortedInstancedMeshes.begin(), cache.sortedInstancedMeshes.end(),
                    []( const FrameGeometryCache::CachedInstancedMeshDraw& a, const FrameGeometryCache::CachedInstancedMeshDraw& b ) {
                        return a.sortKey < b.sortKey;
                    } );

                if ( !vobs.empty() ) {
                    RenderedVobs.insert( RenderedVobs.end(), vobs.begin(), vobs.end() );
                }

                cache.vobInstancesUploaded = true;
            } else {
                instancingBuffer = cache.MainVobInstancingBuffer;
            }

            if ( !instancingBuffer ) {
                Logging::Err( "Missing main vob instancing buffer in cache." );
                return XR_FAILED;
            }

            bool useWindMetadata = false;
            if ( cache.vobWindMetadataPrepared
                && ActiveVS
                && ActiveVS->GetInputIndex( "WindMetaData" ) != -1
                && !cache.vobWindMetadata.empty() ) {
                const UINT requiredSize = static_cast<UINT>(cache.vobWindMetadata.size() * sizeof( VobWindMetadata ));

                if ( !WindMetadataBuffer || WindMetadataBuffer->GetSizeInBytes() < requiredSize ) {
                    WindMetadataBuffer = std::make_unique<D3D11VertexBuffer>();
                    if ( XR_SUCCESS != WindMetadataBuffer->Init(
                        nullptr,
                        requiredSize,
                        D3D11VertexBuffer::B_SHADER_RESOURCE,
                        D3D11VertexBuffer::U_DYNAMIC,
                        D3D11VertexBuffer::CA_WRITE,
                        "WindMetadataBuffer",
                        sizeof( VobWindMetadata ) ) ) {
                        WindMetadataBuffer.reset();
                    } else {
                        SetDebugName( WindMetadataBuffer->GetShaderResourceView().Get(), "WindMetadataBuffer->ShaderResourceView" );
                        SetDebugName( WindMetadataBuffer->GetVertexBuffer().Get(), "WindMetadataBuffer->Buffer" );
                    }
                }

                if ( WindMetadataBuffer
                    && XR_SUCCESS == WindMetadataBuffer->UpdateBuffer( cache.vobWindMetadata.data(), requiredSize )
                    && WindMetadataBuffer ) {
                    ActiveVS->BindResource( "WindMetaData", WindMetadataBuffer->GetShaderResourceView().Get() );
                    useWindMetadata = true;
                } else {
                    UnbindWindMetadata();
                }
            } else {
                UnbindWindMetadata();
            }

            XMFLOAT3 vPlayerPosition = Engine::GAPI->GetPlayerVob() ? Engine::GAPI->GetPlayerVob()->GetPositionWorld() : XMFLOAT3( 0, 0, 0 );
            g_windBuffer.playerPos = float3( vPlayerPosition.x, vPlayerPosition.y, vPlayerPosition.z );
            if ( windBuffer != INVALID_SHADER_CB_SLOT ) {
                BindDynamicCBToVertexShader(windBuffer, AllocateDynamicCB(&g_windBuffer));
            }

            float cachedSmallVobRadius = -1.0f;
            float cachedVobRadius = -1.0f;
            // Ensure we have correct Constantbuffer for eventual Alphatest stuff.
            
            ShaderManager->GetPShader( Resolved_DiffuseNormalmappedAlphatest )
                ->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

            if ( isZPrepass ) {
                // force alpha testing for vobs in prepass.
                ActivePS = nullptr;
                D3D11PipelineStateCache::SetPixelShader( Context.Get(), nullptr );
            }

            zCTexture* lastTex = nullptr;
            ID3D11ShaderResourceView* lastNrmTex = nullptr;
            ID3D11ShaderResourceView* lastFxTex = nullptr;
            MeshVisualInfo* lastWindVisual = nullptr;

            const auto sceneIsWet = Engine::GAPI->GetSceneWetness() > 1e-6;
            
            if ( !cache.sortedInstancedMeshes.empty() ) {
                TracyD3D11ZoneCGX( "DrawVOBsInstanced::OpaqueSubmission" );
                auto _scopeOpaqueSubmission = RecordGraphicsEvent( GE_NAME( "DrawVOBsInstanced::OpaqueSubmission" ) );
                for ( auto const& drawItem : cache.sortedInstancedMeshes ) {
                    if ( drawItem.VisualIndex >= cache.vobVisuals.size() || !drawItem.MeshEntry ) {
                        continue;
                    }

                    const auto* cachedVisual = &cache.vobVisuals[drawItem.VisualIndex];
                    const MeshKey& meshKey = drawItem.Mesh;
                    MeshInfo* meshInfo = drawItem.MeshEntry;
                    const bool isAlphaBlendMesh = meshKey.Material &&
                        (meshKey.Material->GetAlphaFunc() == zMAT_ALPHA_FUNC_BLEND ||
                         meshKey.Material->GetAlphaFunc() == zMAT_ALPHA_FUNC_ADD);

                    if ( isAlphaBlendMesh ) {
                        if ( !isZPrepass ) {
                            const uint32_t batchIndex = static_cast<uint32_t>(m_AlphaMeshes.size());

                            AlphaMeshData alphaMesh;
                            alphaMesh.mk = meshKey;
                            alphaMesh.mi = meshInfo;
                            alphaMesh.vi = cachedVisual->Visual;
                            alphaMesh.StartInstanceNum = cachedVisual->StartInstanceNum;
                            alphaMesh.instances = cachedVisual->Instances;

                            // Per instance, not per batch: a batch's instances are scattered across the
                            // world, so one depth for the whole batch would sort nothing.
                            TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();
                            const uint32_t batchKey = TransparencyQueue::MakeBatchKey( meshKey.Material );
                            for ( size_t i = 0; i < alphaMesh.instances.size(); ++i ) {
                                const Affine3x4& world = alphaMesh.instances[i].world;
                                const XMFLOAT3 position( world._14, world._24, world._34 );
                                queue.AddAlphaVob( TransparencyQueue::DistanceSqFromCamera( position ),
                                    batchIndex, static_cast<uint32_t>(i), batchKey );
                            }

                            m_AlphaMeshes.push_back( std::move( alphaMesh ) );
                        }
                        continue;
                    }

                    float expectedSmallRadius = renderSettings.OutdoorSmallVobDrawRadius - cachedVisual->Visual->MeshSize;
                    float expectedVobRadius = renderSettings.OutdoorVobDrawRadius - cachedVisual->Visual->MeshSize;

                    if ( DIST_DistanceSlot != -1 ) {
                        if ( cachedVisual->Visual->MeshSize < renderSettings.SmallVobSize ) {
                            // Only update if it changed
                            if ( std::abs( cachedSmallVobRadius - expectedSmallRadius ) > 0.1f ) {
                                const float4 smallRange( expectedSmallRadius, 0, 0, 0 );
                                OutdoorSmallVobsCB = AllocateDynamicCB( &smallRange, sizeof( smallRange ) );
                                BindDynamicCBToPixelShader( DIST_DistanceSlot, OutdoorSmallVobsCB );
                                cachedSmallVobRadius = expectedSmallRadius;
                            }
                        } else {
                            // Only update if it changed
                            if ( std::abs( cachedVobRadius - expectedVobRadius ) > 0.1f ) {
                                const float4 vobRange( expectedVobRadius, 0, 0, 0 );
                                OutdoorVobsCB = AllocateDynamicCB( &vobRange, sizeof( vobRange ) );
                                BindDynamicCBToPixelShader( DIST_DistanceSlot, OutdoorVobsCB );
                                cachedVobRadius = expectedVobRadius;
                            }
                        }
                    }

                    if ( !useWindMetadata && windBuffer != INVALID_SHADER_CB_SLOT && lastWindVisual != cachedVisual->Visual ) {
                        lastWindVisual = cachedVisual->Visual;
                        g_windBuffer.minHeight = cachedVisual->Visual->BBox.Min.y;
                        g_windBuffer.maxHeight = cachedVisual->Visual->BBox.Max.y;
                        BindDynamicCBToVertexShader(windBuffer, AllocateDynamicCB(&g_windBuffer));
                    }

                    zCTexture* tx = meshKey.Material ? meshKey.Material->GetAniTexture() : nullptr;

                    if ( !tx ) {
#ifndef BUILD_SPACER_NET
#ifndef BUILD_SPACER
                        continue;  // Don't render meshes without texture if not in spacer
#else
                        // This is most likely some spacer helper-vob
                        WhiteTexture->BindToPixelShader( 0 );
                        ShaderManager->GetPShader( PShaderID::PS_Diffuse )->Apply();

                        /*// Apply colors for these meshes
                        MaterialInfo::Buffer b;
                        ZeroMemory(&b, sizeof(b));
                        b.Color = itt->first.Material->GetColor();
                        PS_Diffuse->GetConstantBuffer()[2]->UpdateBuffer(&b);
                        PS_Diffuse->GetConstantBuffer()[2]->BindToPixelShader(2);*/
#endif
#else
                        if ( !renderSettings.RunInSpacerNet ) {
                            continue;
                        }
                        bool showHelpers = *reinterpret_cast<int*>(GothicMemoryLocations::zCVob::s_ShowHelperVisuals) != 0;

                        if ( showHelpers ) {
                            WhiteTexture->BindToPixelShader( 0 );
                            ShaderManager->GetPShader( PShaderID::PS_DiffuseAlphaTest )->Apply();

                            MaterialInfo::Buffer b = {};

                            b.Color = meshKey.Material->GetColor();
                            ShaderManager->GetPShader( PShaderID::PS_DiffuseAlphaTest )->UpdateBuffer("MI_MaterialInfo", &b, offsetof(MaterialInfo::Buffer, Roughness));

                        } else {
                            continue;
                        }

#endif
                    }
                    else {
                        // Previously this forced alpha testing, now we need to check material flags as well for that and only enable the shader if absolutely necessery
                        const bool wantShader = !isZPrepass || (tx->HasAlphaChannel() || meshKey.Material->HasAlphaTest());

                        // Texture still streaming in (async load)? Draw with a black placeholder
                        // instead of skipping the whole instanced batch, so it doesn't flash the
                        // clear-color background - especially costly here since one skip drops
                        // every instance of this mesh/texture.
                        const bool diffuseReady = tx->CacheIn( 0.6f ) == zRES_CACHED_IN;

                        MyDirectDrawSurface7* surface = tx->GetSurface();
                        ID3D11ShaderResourceView* srv[3];
                        MaterialInfo* info = meshKey.Info;

                        // Get diffuse and normalmap
                        srv[0] = diffuseReady ? GetSrvFromGfx( surface->GetEngineTexture() ) : GetSrvFromGfx( BlackTexture.get() );
                        srv[1] = diffuseReady ? GetSrvFromGfx( surface->GetNormalmap() ) : nullptr;
                        srv[2] = diffuseReady ? GetSrvFromGfx( surface->GetFxMap() ) : nullptr;

                        // Bind a default normalmap in case the scene is wet and we
                        // currently have none
                        if ( !srv[1] && (wantShader && !isZPrepass) && sceneIsWet) {
                            info = &m_RainMaterialInfo;
                            srv[1] = GetSrvFromGfx(DistortionTexture);
                        }
                        if ( lastTex != tx
                            || lastNrmTex != srv[1]
                            || lastFxTex != srv[2] ) {

                            lastTex = tx;
                            lastNrmTex = srv[1];
                            lastFxTex = srv[2];

                            if ( wantShader ) {
                                GetContext()->PSSetShaderResources( 0, isZPrepass ? 1 : 3, srv );

                                if ( BindShaderForTexture( tx,
                                    tx->HasAlphaChannel()
                                    || meshKey.Material->HasAlphaTest()
                                    , meshKey.Material->GetAlphaFunc(),
                                    meshKey.Info->MaterialType ) ) {
                                    
                                    PsSimpleFFdata ffdata = { };
                                    ffdata.textureFactor = float4( 1.0f, 1.0f, 1.0f, 1.0f );
                                    ActivePS->UpdateBuffer("cbFFData", &ffdata, sizeof(ffdata));
                                }
                            }
                        }
                        if ( info && !info->IsSame( m_LastMaterialInfo ) ) {
                            auto matAllocation = PerObjectMaterialInfoPooledBuffer->Allocate( &info->buffer, sizeof( info->buffer ) );
                            UINT firstConstant = matAllocation.offsetInBytes / 16;
                            UINT numConstants = matAllocation.sizeInBytes / 16;
                            GetContext()->PSSetConstantBuffers1( materialInfoSlot, 1, &matAllocation.pBuffer, &firstConstant, &numConstants );
                            m_LastMaterialInfo = info;
                        }
                    }

                    // Draw batch
                    BindMaterialFx( meshKey.Material, true );
                    DrawInstanced( meshInfo->GetMeshVertexBuffer(), meshInfo->GetMeshIndexBuffer(),
                        meshInfo->Indices.size(), instancingBuffer,
                        VobInstanceUploadStride(), cachedVisual->Instances.size(),
                        sizeof( ExVertexStruct ), cachedVisual->StartInstanceNum, 0,
                        cache.MainVobInstancingBufferOffset );
                }
                BindMaterialFx( nullptr );
            }
            if ( !isZPrepass ) {
                for ( auto const& cv : cache.vobVisuals ) {
                    bool clear = true;
                    for ( auto& [meshKey, _] : cv.Visual->MeshesByTexture ) {
                        if ( meshKey.Material &&
                            (meshKey.Material->GetAlphaFunc() == zMAT_ALPHA_FUNC_BLEND ||
                                meshKey.Material->GetAlphaFunc() == zMAT_ALPHA_FUNC_ADD) ) {
                            clear = false;
                            break;
                        }
                    }
                    if ( clear ) {
                        cv.Visual->StartNewFrame();
                    }
                }
            }
            if ( useWindMetadata ) {
                UnbindWindMetadata();
            }
        }

        // Draw mobs
        if ( renderSettings.DrawMobs ) {
            TracyD3D11ZoneCGX( "DrawVOBsInstanced->MOBs" );
            auto _1 = Engine::GraphicsEngine->RecordGraphicsEvent( GE_NAME( "DrawVOBsInstanced->DrawMobs" ) );

            // Mobs use zengine functions for binding textures so let's reset zengine texture state
            Engine::GAPI->ResetRenderStates();

            static std::vector<XMFLOAT4X4> bones = {};

            DrawSkeletalMeshVobs( m_FrameGeometryCache.cachedMobs, FLT_MAX, true, true );
            for ( SkeletalVobInfo* mob : m_FrameGeometryCache.cachedMobs ) {
                zCModel* model = static_cast<zCModel*>(mob->Vob->GetVisual());
                XMStoreFloat4x4( &mob->PrevWorldMatrix, SnowTracks::SkeletalWorld( mob, model ) );

                model->GetBoneTransforms( &bones );
                mob->StorePreviousTransforms( bones );
                bones.clear();
            }
        }

        D3D11PipelineStateCache::SetPrimitiveTopology( GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
        GetContext()->DSSetShader( nullptr, nullptr, 0 );
        GetContext()->HSSetShader( nullptr, nullptr, 0 );
        ActiveHDS = nullptr;

        if ( renderSettings.WireframeVobs ) {
            Engine::GAPI->GetRendererState().RasterizerState.Wireframe = false;
        }
    }

    if ( !renderSettings.FixViewFrustum ) {
        vobs.clear();
        mobs.clear();
    }
    return XR_SUCCESS;
}

/** Draws the static VOBs */
/** Per-visual wind metadata for this frame's alpha VOB batches. One buffer covers all of them, so it
    cannot live in a per-run emitter, and it stamps the metadata index into the instance data - both
    have to happen before the first alpha VOB draw. */
void D3D11GraphicsEngine::PrepareAlphaMeshWindMetadata()
{
    m_AlphaMeshWindMetadataValid = false;
    if ( m_AlphaMeshes.empty() ) {
        return;
    }

    TracyD3D11ZoneCGX("PrepareAlphaMeshWindMetadata");

    // The metadata SRV is bound by name on VS_ExInstancedObj, the shader the alpha VOB run uses.
    SetActiveVertexShader( VShaderID::VS_ExInstancedObj );

    bool useWindMetadata = false;
    if ( ActiveVS && ActiveVS->GetInputIndex( "WindMetaData" ) != -1 ) {
        std::unordered_map<MeshVisualInfo*, DWORD> metadataByVisual;
        metadataByVisual.reserve( m_AlphaMeshes.size() );

        m_WindMetadataStaging.clear();
        m_WindMetadataStaging.reserve( m_AlphaMeshes.size() );

        for ( auto& alphaData : m_AlphaMeshes ) {
            MeshVisualInfo* visual = alphaData.vi;
            if ( !visual ) {
                continue;
            }

            auto [it, inserted] = metadataByVisual.try_emplace( visual, static_cast<DWORD>(m_WindMetadataStaging.size()) );
            if ( inserted ) {
                VobWindMetadata metadata = {};
                metadata.MinHeight = visual->BBox.Min.y;
                metadata.MaxHeight = visual->BBox.Max.y;
                m_WindMetadataStaging.push_back( metadata );
            }

            for ( auto& instance : alphaData.instances ) {
                instance.GP_Slot = ( instance.GP_Slot & ~kGpSlotWindIndexMask ) | ( it->second & kGpSlotWindIndexMask );
            }
        }

        if ( !m_WindMetadataStaging.empty() ) {
            const UINT requiredSize = static_cast<UINT>(m_WindMetadataStaging.size() * sizeof( VobWindMetadata ));

            if ( !WindMetadataBuffer || WindMetadataBuffer->GetSizeInBytes() < requiredSize ) {
                WindMetadataBuffer = std::make_unique<D3D11VertexBuffer>();
                if ( XR_SUCCESS == WindMetadataBuffer->Init(
                    nullptr,
                    requiredSize,
                    D3D11VertexBuffer::B_SHADER_RESOURCE,
                    D3D11VertexBuffer::U_DYNAMIC,
                    D3D11VertexBuffer::CA_WRITE,
                    "WindMetadataBuffer",
                    sizeof( VobWindMetadata ) ) ) {
                    SetDebugName( WindMetadataBuffer->GetShaderResourceView().Get(), "WindMetadataBuffer->ShaderResourceView" );
                    SetDebugName( WindMetadataBuffer->GetVertexBuffer().Get(), "WindMetadataBuffer->Buffer" );
                } else {
                    WindMetadataBuffer.reset();
                }
            }

            if ( WindMetadataBuffer
                && XR_SUCCESS == WindMetadataBuffer->UpdateBuffer( m_WindMetadataStaging.data(), requiredSize ) ) {
                useWindMetadata = true;
            }
        }
    }

    m_AlphaMeshWindMetadataValid = useWindMetadata;
}

void D3D11GraphicsEngine::DrawAlphaRims() {
    const FrameGeometryCache& cache = m_FrameGeometryCache;
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    const bool drawWorld = settings.DrawWorldMesh > 2 && !cache.alphaTestedWorldRanges.empty();
    const bool drawVobs = settings.DrawVOBs && cache.vobInstancesUploaded && cache.MainVobInstancingBuffer && !cache.sortedInstancedMeshes.empty();
    if ( !drawWorld && !drawVobs ) return;

    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Alpha Rims" );
    auto _scope = RecordGraphicsEvent( GE_NAME( "Alpha Rims" ) );

    SetDefaultStates();

    // The rims take the finished colour of the solid pixel next to them: scratch copy as in DrawWaterSurfaces
    TextureHandle pooledScene;
    RenderToTextureBuffer* sceneCopy = GetHDRBackBufferSwap();
    if ( !sceneCopy ) {
        pooledScene = PfxRenderer->GetTempBuffer();
        sceneCopy = pooledScene.get();
    }
    GetContext()->OMSetRenderTargets( 0, nullptr, nullptr );
    GetContext()->CopyResource( sceneCopy->GetTexture().Get(), HDRBackBuffer->GetTexture().Get() );
    ID3D11ShaderResourceView* const sceneAndDepth[2] = { sceneCopy->GetShaderResView().Get(), AcquireDepthReadSRV() };
    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(), GetDepthReadOnlyDSV() );
    SetViewport( ViewportInfo( 0, 0, GetResolution() ) );

    auto& state = Engine::GAPI->GetRendererState();
    state.BlendState.SetAlphaBlending();
    state.BlendState.SetDirty();
    state.DepthState.DepthWriteEnabled = false;
    state.DepthState.SetDirty();
    UpdateRenderStates();

    Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );
    Engine::GAPI->ResetWorldTransform();
    D3D11PipelineStateCache::SetPrimitiveTopology( GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    SetActivePixelShader( PShaderID::PS_AlphaRim );
    ActivePS->UpdateBuffer( "FFPipelineConstantBuffer", &state.GraphicsState, sizeof( state.GraphicsState ) );
    GetContext()->PSSetShaderResources( 1, 2, sceneAndDepth );

    zCTexture* bound = nullptr;
    auto bindTexture = [&]( zCTexture* tex ) {
        if ( tex == bound ) return true;
        if ( !tex || tex->CacheIn( 0.6f ) != zRES_CACHED_IN || !tex->GetSurface() ) return false;   // drawn solid black meanwhile
        tex->GetSurface()->GetEngineTexture()->BindToPixelShader( 0 );
        bound = tex;
        return true;
    };

    if ( drawWorld ) {
        SetActiveVertexShader( VShaderID::VS_ExPacked );
        SetupVS_ExMeshDrawCall();
        SetupVS_ExConstantBuffer();
        const XMMATRIX identityMatrix = XMMatrixIdentity();
        ActiveVS->UpdateBuffer( "Matrices_PerInstances", &identityMatrix, sizeof( identityMatrix ) );
        BindWrappedWorldMeshPacked( Engine::GAPI->GetWrappedWorldMesh() );
        for ( const MeshDrawRange& range : cache.alphaTestedWorldRanges ) {
            if ( !bindTexture( range.Key.Material->GetAniTexture() ) ) continue;
            BindMaterialFx( range.Key.Material );
            DrawVertexBufferIndexedUINT( nullptr, nullptr, range.IndexCount, range.Mesh->BaseIndexLocation + range.IndexOffset );
        }
        BindMaterialFx( nullptr );
    }

    if ( drawVobs ) {
        SetActiveVertexShader( VShaderID::VS_ExInstancedObj );
        SetupVS_ExMeshDrawCall();
        SetupVS_ExConstantBuffer();

        // The opaque pass' wind, still in WindMetadataBuffer: the rims must land on the same swayed positions
        const bool useWindMetadata = cache.vobWindMetadataPrepared && !cache.vobWindMetadata.empty() && WindMetadataBuffer
            && ActiveVS->GetInputIndex( "WindMetaData" ) != -1;
        if ( useWindMetadata ) {
            ActiveVS->BindResource( "WindMetaData", WindMetadataBuffer->GetShaderResourceView().Get() );
        }
        ConstantBufferSlot windBuffer = INVALID_SHADER_CB_SLOT;
        if ( settings.WindQuality > 0 || settings.HeroAffectsObjects ) {
            windBuffer = ActiveVS->GetInputIndex( "WindParams" );
        }
        if ( windBuffer != INVALID_SHADER_CB_SLOT ) {
            BindDynamicCBToVertexShader( windBuffer, AllocateDynamicCB( &g_windBuffer ) );
        }

        const MeshVisualInfo* lastWindVisual = nullptr;
        for ( const auto& item : cache.sortedInstancedMeshes ) {
            zCMaterial* const material = item.Mesh.Material;
            if ( !material || !item.MeshEntry || item.VisualIndex >= cache.vobVisuals.size() ) continue;
            const int alphaFunc = material->GetAlphaFunc();
            if ( alphaFunc == zMAT_ALPHA_FUNC_BLEND || alphaFunc == zMAT_ALPHA_FUNC_ADD ) continue;
            zCTexture* const tex = material->GetAniTexture();
            if ( !tex || !( tex->HasAlphaChannel() || material->HasAlphaTest() ) || !bindTexture( tex ) ) continue;

            const auto& visual = cache.vobVisuals[item.VisualIndex];
            if ( !useWindMetadata && windBuffer != INVALID_SHADER_CB_SLOT && lastWindVisual != visual.Visual ) {
                lastWindVisual = visual.Visual;
                g_windBuffer.minHeight = visual.Visual->BBox.Min.y;
                g_windBuffer.maxHeight = visual.Visual->BBox.Max.y;
                BindDynamicCBToVertexShader( windBuffer, AllocateDynamicCB( &g_windBuffer ) );
            }
            BindMaterialFx( material, true );
            DrawInstanced( item.MeshEntry->GetMeshVertexBuffer(), item.MeshEntry->GetMeshIndexBuffer(), item.MeshEntry->Indices.size(),
                cache.MainVobInstancingBuffer, VobInstanceUploadStride(), visual.Instances.size(), sizeof( ExVertexStruct ),
                visual.StartInstanceNum, 0, cache.MainVobInstancingBufferOffset );
        }
        BindMaterialFx( nullptr );
        if ( useWindMetadata ) UnbindWindMetadata();
    }

    // The next passes expect the writable depth buffer
    GetContext()->PSSetShaderResources( 0, 4, s_nullSRVs );
    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(), DepthStencilBuffer->GetDepthStencilView().Get() );
    SetDefaultStates();
}

/** One run of alpha-blended VOB instances. Items are per instance; consecutive items of the same
    batch re-merge into one instanced draw, a scattered run degrades to single-instance draws. */
void D3D11GraphicsEngine::DrawAlphaVobRun( std::span<const TransparentItem> items )
{
    if ( items.empty() ) {
        return;
    }

    TracyD3D11ZoneCGX("DrawAlphaVobRun");
    auto _scopeDrawAlphaVobs = RecordGraphicsEvent( GE_NAME( "DrawAlphaVobRun" ) );

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    D3D11VertexBuffer* instancingBuffer = m_FrameGeometryCache.MainVobInstancingBuffer;
    if ( !instancingBuffer ) {
        Logging::Err( "Missing main vob instancing buffer for alpha mesh rendering." );
        return;
    }

    // Make sure lighting doesn't mess up our state
    SetDefaultStates();

    SetActivePixelShader( PShaderID::PS_Simple_FF );
    SetActiveVertexShader( VShaderID::VS_ExInstancedObj );

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();
    BindTransparencyFog( ETransparencyFog::Blend );

    GetContext()->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(),
        DepthStencilBuffer->GetDepthStencilView().Get() );

    const bool useWindMetadata = m_AlphaMeshWindMetadataValid && ActiveVS && WindMetadataBuffer;
    if ( useWindMetadata ) {
        ActiveVS->BindResource( "WindMetaData", WindMetadataBuffer->GetShaderResourceView().Get() );
    }

    ConstantBufferSlot windBuffer = INVALID_SHADER_CB_SLOT;
    if ( ActiveVS &&
        (Engine::GAPI->GetRendererState().RendererSettings.WindQuality > 0 || Engine::GAPI->GetRendererState().RendererSettings.HeroAffectsObjects) ) {
        windBuffer = ActiveVS->GetInputIndex( "WindParams" );
        ActiveVS->UpdateBuffer(windBuffer, &g_windBuffer, sizeof(g_windBuffer));
    }

    {
        zCMaterial* lastMaterial = nullptr;
        for ( size_t i = 0; i < items.size(); ) {
            const TransparentAlphaVob& first = queue.GetAlphaVob( items[i] );

            // Merge the consecutive same-batch instances of this run into one draw
            size_t end = i + 1;
            while ( end < items.size() ) {
                const TransparentAlphaVob& next = queue.GetAlphaVob( items[end] );
                if ( next.BatchIndex != first.BatchIndex ||
                    next.InstanceIndex != queue.GetAlphaVob( items[end - 1] ).InstanceIndex + 1 ) {
                    break;
                }
                ++end;
            }
            const unsigned int instanceCount = static_cast<unsigned int>(end - i);
            i = end;

            if ( first.BatchIndex >= m_AlphaMeshes.size() ) continue;
            const AlphaMeshData& alphaMesh = m_AlphaMeshes[first.BatchIndex];

            const MeshKey& mk = alphaMesh.mk;
            if ( !mk.Material ) continue;
            zCTexture* tx = mk.Material->GetAniTexture();
            if ( !tx ) continue;

            // Check for alphablending on world mesh
            bool blendAdd = mk.Material->GetAlphaFunc() == zMAT_ALPHA_FUNC_ADD;
            bool blendBlend = mk.Material->GetAlphaFunc() == zMAT_ALPHA_FUNC_BLEND;

            MeshInfo* mi = alphaMesh.mi;
            MeshVisualInfo* vi = alphaMesh.vi;

            if ( tx->CacheIn( 0.6f ) != zRES_CACHED_IN ) {
                continue;
            }

            MyDirectDrawSurface7* surface = tx->GetSurface();
            ID3D11ShaderResourceView* srv[3];

            // Get diffuse and normalmap
            srv[0] = GetSrvFromGfx( surface->GetEngineTexture() );
            srv[1] = GetSrvFromGfx( surface->GetNormalmap() );
            srv[2] = GetSrvFromGfx( surface->GetFxMap() );

            // Bind both
            GetContext()->PSSetShaderResources( 0, 3, srv );

            if ( (blendAdd || blendBlend) &&
                !Engine::GAPI->GetRendererState().BlendState.BlendEnabled ) {
                if ( blendAdd )
                    Engine::GAPI->GetRendererState().BlendState.SetAdditiveBlending();
                else if ( blendBlend )
                    Engine::GAPI->GetRendererState().BlendState.SetAlphaBlending();

                Engine::GAPI->GetRendererState().BlendState.SetDirty();

                Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = false;
                Engine::GAPI->GetRendererState().DepthState.SetDirty();

                UpdateRenderStates();
            }

            // ZenGin's blend alpha is the material color alpha (times texture alpha), never the vertex color.
            if ( mk.Material != lastMaterial ) {
                PsSimpleFFdata ffdata = {};
                ffdata.textureFactor = float4( 1.0f, 1.0f, 1.0f,
                    zColor( mk.Material->GetColor() ).bgra.alpha * (1.0f / 255.0f) );
                ActivePS->UpdateBuffer( "cbFFData", &ffdata, sizeof( ffdata ) );
                lastMaterial = mk.Material;
            }

            // TODO: apply MaterialInfoBuffer.Update(&mk.Info->buffer) ?

            g_windBuffer.minHeight = vi->BBox.Min.y;
            g_windBuffer.maxHeight = vi->BBox.Max.y;

            if ( !useWindMetadata && windBuffer != INVALID_SHADER_CB_SLOT ) {
                BindDynamicCBToVertexShader(windBuffer, AllocateDynamicCB(&g_windBuffer));
            }

            // StartInstanceLocation is absolute in the shared instancing buffer
            BindMaterialFx( mk.Material );
            DrawInstanced( mi->GetMeshVertexBuffer(), mi->GetMeshIndexBuffer(), mi->Indices.size(),
                instancingBuffer, VobInstanceUploadStride(),
                instanceCount, sizeof( ExVertexStruct ),
                alphaMesh.StartInstanceNum + first.InstanceIndex, 0,
                m_FrameGeometryCache.MainVobInstancingBufferOffset );

            m_AlphaVobDrawsThisFrame++;
        }
    }
    BindMaterialFx( nullptr );

    if ( useWindMetadata ) {
        UnbindWindMetadata();
    }
}

XRESULT D3D11GraphicsEngine::DrawVOBs( bool noTextures ) {
    return DrawVOBsInstanced();
}

/** One run of poly strips. CalcPolyStripMeshes accumulates per texture, so one item is one texture's
    worth of strips, sorted on its vertex centroid. */
void D3D11GraphicsEngine::DrawPolyStripRun( std::span<const TransparentItem> items ) {
    if ( items.empty() ) {
        return;
    }

    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::DrawPolyStripRun" );

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    SetDefaultStates();

    auto& polyStripState = Engine::GAPI->GetRendererState();

    // Setup renderstates
    polyStripState.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;

    // The barrier's bolts sit on the "magicfrontier" sky sphere, way past our far plane - oCBarrier::Render
    // raises the far clip to 2,000,000 for them. We keep our projection so the depth values stay comparable
    // to the scene's, and let depth clipping stay off so a bolt crossing the far plane is clamped, not sliced.
    polyStripState.RasterizerState.DepthClipEnable = false;
    polyStripState.RasterizerState.SetDirty();

    // Depth-tested, never depth-writing (oCBarrier::Render does SetZBufferWriteEnabled(FALSE)).
    polyStripState.DepthState.DepthBufferEnabled = true;
    polyStripState.DepthState.DepthWriteEnabled = false;
    polyStripState.DepthState.SetDirty();

    // DrawVertexBuffer does not resolve pipeline state, and only the blend branch below calls this.
    UpdateRenderStates();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );

    SetActivePixelShader( PShaderID::PS_Diffuse );//seems like "PS_Simple" is used anyway thanks to BindShaderForTexture function used below
    SetActiveVertexShader( VShaderID::VS_Ex );

    //No idea what these do
    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    // Set constant buffer
    ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));

    GSky* sky = Engine::GAPI->GetSky();
    ActivePS->UpdateBuffer("Atmosphere", &sky->GetAtmosphereCB(), sizeof(sky->GetAtmosphereCB()));

    // Use default material info for now
    MaterialInfo defInfo{};
    auto materialInfoBuffer = ActivePS->GetInputIndex("MI_MaterialInfo");
    ActivePS->UpdateBuffer(materialInfoBuffer, &defInfo.buffer, sizeof(defInfo.buffer));

    auto vsBufMPI = ActiveVS->GetInputIndex( "Matrices_PerInstances" );
    const XMMATRIX identityMatrix = XMMatrixIdentity();
    ActiveVS->UpdateBuffer(vsBufMPI, &identityMatrix, sizeof(identityMatrix) );

    zCMaterial* lastMat = nullptr;
    for ( auto const& item : items ) {
        const TransparentPolyStrip& strip = queue.GetPolyStrip( item );
        zCMaterial* mat = strip.Info->material;
        zCTexture* tx = strip.Texture;

        const std::vector<ExVertexStruct>& vertices = strip.Info->vertices;

        if ( !mat || !tx || vertices.empty() ) continue;

        //Setting world transform matrix/////////////

        //vob->GetWorldMatrix(&id);

        // Check for alphablending on world mesh
        bool blendAdd = mat->GetAlphaFunc() == zMAT_ALPHA_FUNC_ADD;
        bool blendBlend = mat->GetAlphaFunc() == zMAT_ALPHA_FUNC_BLEND;


        if ( tx->CacheIn( 0.6f ) == zRES_CACHED_IN ) {
            MyDirectDrawSurface7* surface = tx->GetSurface();
            ID3D11ShaderResourceView* srv[3];

            if ( BindShaderForTexture( tx, false, mat->GetAlphaFunc() ) ) {
                PsSimpleFFdata ffdata = { };
                ffdata.textureFactor = float4( 1.0f, 1.0f, 1.0f, 1.0f );
                ActivePS->UpdateBuffer("cbFFData", &ffdata, sizeof(ffdata));
            }

            BindTransparencyFog( TransparencyFogModeForAlphaFunc( mat->GetAlphaFunc() ) );

            // Get diffuse and normalmap
            srv[0] = GetSrvFromGfx( surface->GetEngineTexture() );
            srv[1] = GetSrvFromGfx( surface->GetNormalmap() );
            srv[2] = GetSrvFromGfx( surface->GetFxMap() );

            // Bind both
            Context->PSSetShaderResources( 0, 3, srv );

            // Per material, not latched on the first blended one - an ADD strip after a BLEND one
            // (or the reverse) used to get the wrong mode.
            if ( blendAdd || blendBlend ) {
                if ( blendAdd )
                    polyStripState.BlendState.SetAdditiveBlending();
                else
                    polyStripState.BlendState.SetAlphaBlending();

                polyStripState.BlendState.SetDirty();
                UpdateRenderStates();
            } else if ( polyStripState.BlendState.BlendEnabled ) {
                polyStripState.BlendState.SetDefault();
                polyStripState.BlendState.SetDirty();
                UpdateRenderStates();
            }

            if (lastMat != mat) {
                MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom( mat );
                ActivePS->UpdateBuffer(materialInfoBuffer, &info->buffer, sizeof( info->buffer ));
                lastMat = mat;
            }

        } else {
            //Don't draw if texture is not yet cached (I have no idea how can I preload it in advance)
            continue;
        }

        //Populate TempVertexBuffer and draw it
        EnsureTempVertexBufferSize( TempPolysVertexBuffer, sizeof( ExVertexStruct ) * vertices.size() );
        TempPolysVertexBuffer->UpdateBuffer( const_cast<ExVertexStruct*>(&vertices[0]), sizeof( ExVertexStruct ) * vertices.size() );
        BindMaterialFx( mat );
        DrawVertexBuffer( TempPolysVertexBuffer.get(), vertices.size(), sizeof( ExVertexStruct ) );
    }
    BindMaterialFx( nullptr );

    SetDefaultStates();
}

/** Sets up the default rendering state */
void D3D11GraphicsEngine::SetDefaultStates( bool force ) {
    Engine::GAPI->GetRendererState().RasterizerState.SetDefault();
    Engine::GAPI->GetRendererState().BlendState.SetDefault();
    Engine::GAPI->GetRendererState().DepthState.SetDefault();

    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();
    Engine::GAPI->GetRendererState().BlendState.SetDirty();
    Engine::GAPI->GetRendererState().DepthState.SetDirty();

    if ( force ) {
        FFRasterizerStateHash = 0;
        FFBlendStateHash = 0;
        FFDepthStencilStateHash = 0;
        UpdateRenderStates();
    }
}

/** Draws the sky using the GSky-Object */
XRESULT D3D11GraphicsEngine::DrawSky() {
    GSky* sky = Engine::GAPI->GetSky();
    sky->RenderSky();

    // Indoor levels (mines, dungeons, ...) have no sky: ZenGin runs them with a zCSkyControler_Indoor,
    // which draws nothing at all. Rendering the outdoor sky dome (or handing off to the outdoor
    // controller's RenderSkyPre) would paint a lit sky over the black background wherever the geometry
    // has a gap. RenderSky() above already ran, so the atmosphere constants stay current.
    if ( Engine::GAPI->IsIndoorWorld() )
        return XR_SUCCESS;

    auto& rendererState = Engine::GAPI->GetRendererState();
    if ( !rendererState.RendererSettings.AtmosphericScattering ) {
        // for engine sky to work with z-buffer after Geometry, we need to override Z-buffer usage and set custom TransformXYZRHW to always set max Z
        auto oldStage = rendererState.RendererInfo.RenderStage;
        rendererState.RendererInfo.RenderStage = STAGE_DRAW_SKY;

        rendererState.DepthState.DepthBufferEnabled = true;

        // Disable depth-writes so the sky always stays at max distance in the
        rendererState.DepthState.DepthWriteEnabled = false;
        rendererState.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_GREATER_EQUAL;
        rendererState.DepthState.SetDirty();


        rendererState.RasterizerState.SetDefault();
        rendererState.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_BACK;
        rendererState.RasterizerState.SetDirty();
        UpdateRenderStates();

        // Gothic 1's and 2's barrier controllers both draw the stock sky first, then the barrier
        Engine::GAPI->GetLoadedWorldInfo()
            ->MainWorld->GetSkyControllerOutdoor()
            ->RenderSkyPre();
        Engine::GAPI->SetFarPlane(
            rendererState.RendererSettings.SectionDrawRadius *
            WORLD_SECTION_SIZE );

        rendererState.RendererInfo.RenderStage = oldStage;
        return XR_SUCCESS;
    }
    // Create a rotaion only view-matrix
    XMMATRIX scale = XMMatrixScaling(
        sky->GetAtmoshpereSettings().OuterRadius,
        sky->GetAtmoshpereSettings().OuterRadius,
        sky->GetAtmoshpereSettings().OuterRadius );  // Upscale it a huge amount. Gothics world is big.

    XMMATRIX world = XMMatrixTranslation(
        Engine::GAPI->GetCameraPosition().x,
        Engine::GAPI->GetCameraPosition().y +
        sky->GetAtmoshpereSettings().SphereOffsetY,
        Engine::GAPI->GetCameraPosition().z );

    world = XMMatrixTranspose( scale * world );

    // Apply world matrix
    Engine::GAPI->SetWorldTransformXM( world );
    Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );

    if ( sky->GetAtmosphereCB().AC_CameraHeight > sky->GetAtmosphereCB().AC_OuterRadius ) {
        SetActivePixelShader( PShaderID::PS_AtmosphereOuter );
    } else {
        SetActivePixelShader( PShaderID::PS_Atmosphere );
    }

    SetActiveVertexShader( VShaderID::VS_ExWS );

    ActivePS->UpdateBuffer("Atmosphere", &sky->GetAtmosphereCB(), sizeof(sky->GetAtmosphereCB()));

    VS_ExConstantBuffer_PerInstance cbi;
    XMStoreFloat4x4( &cbi.World, world );
    ActiveVS->UpdateBuffer("Matrices_PerInstances", &cbi, sizeof(cbi));

    // Blending OFF. The dome is opaque (PS_Atmosphere returns alpha 1, so SRC_ALPHA/INV_SRC_ALPHA was already
    // a no-op for the colour target), but the velocity buffer is bound as RTV1 here and D3D11 applies the same
    // blend to every target: PS_Atmosphere's SV_TARGET1 is a float2, its alpha is undefined, and the motion
    // vectors were being blended against that garbage instead of written. The Sky Velocity pass rewrites these
    // pixels regardless, so this is belt-and-braces - but a signed velocity must never be blended.
    rendererState.BlendState.SetDefault();

    rendererState.DepthState.SetDefault();

    // Allow z-testing
    rendererState.DepthState.DepthBufferEnabled = true;

    // Disable depth-writes so the sky always stays at max distance in the
    // DepthBuffer
    rendererState.DepthState.DepthWriteEnabled = false;
    rendererState.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_GREATER_EQUAL;

    rendererState.RasterizerState.SetDefault();
    rendererState.DepthState.SetDirty();
    rendererState.BlendState.SetDirty();

    rendererState.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_BACK;
    rendererState.RasterizerState.SetDirty();

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();
    // PS_Atmosphere uses the same VS_ExConstantBuffer_PerFrame for motion vectors
    VS_ExConstantBuffer_PerFrame cb;
    PreparePerFrameConstantBuffer(cb);
    ActivePS->UpdateBuffer(0, &cb, sizeof(cb));

    ID3D11ShaderResourceView* srvs[3]{};
    // Apply sky texture
    D3D11Texture* cloudsTex = Engine::GAPI->GetSky()->GetCloudTexture();
    if ( cloudsTex ) {
        srvs[0] = GetSrvFromGfx( cloudsTex);
    }

    D3D11Texture* nightTex = Engine::GAPI->GetSky()->GetNightTexture();
    if ( nightTex ) {
        srvs[1] = GetSrvFromGfx(nightTex);
    }

    // The moon (planets[1]) - the one thing the fixed-function sky drew that the bare scattering dome does
    // not, so without it the atmospheric-scattering nights have no moon at all. GSky resolves the screen-space
    // placement (shared with the D3D12 sky dome); PS_Atmosphere composites it, so it costs no extra draw call.
    // Pixels, so they must be in the space SV_POSITION lives in - the scaled (render) resolution, not the
    // backbuffer one.
    MoonCB moonCb = {};

    if ( rendererState.RendererSettings.AtmosphericScattering ) {
        if ( auto loadedWorld = Engine::GAPI->GetLoadedWorldInfo(); loadedWorld && loadedWorld->MainWorld ) {
            if ( auto skyCtrl = loadedWorld->MainWorld->GetSkyControllerOutdoor(); skyCtrl ) {
                skyCtrl->EnsureInit();
            }
        }
    }

    if ( MoonSpriteInfo moon = sky->ResolveMoonSprite( GetResolution() ); moon.Texture ) {
        if ( MyDirectDrawSurface7* surface = moon.Texture->GetSurface() ) {
            if ( ID3D11ShaderResourceView* moonSrv = GetSrvFromGfx( surface->GetEngineTexture() ) ) {
                srvs[2] = moonSrv;
                moonCb.Moon_CenterPx = XMFLOAT2( moon.CenterPx[0], moon.CenterPx[1] );
                moonCb.Moon_HalfSizePx = XMFLOAT2( moon.HalfSizePx[0], moon.HalfSizePx[1] );
                moonCb.Moon_Color = XMFLOAT4( moon.Color[0], moon.Color[1], moon.Color[2], moon.Color[3] );
                moonCb.Moon_RotationAngle = moon.RotationAngle;
            }
        }
    }
    // Moon_Color.a stays 0 when the moon isn't visible, which is what the shader branches on - so an unbound
    // t2 is never sampled.
    ActivePS->UpdateBuffer( "MoonCB", &moonCb, sizeof( moonCb ) );

    GetContext()->PSSetShaderResources( 0, std::size( srvs ), srvs);
    // s1 is CLAMP for the moon sprite; the cloud/star layers keep the wrapping sampler at s0.
    GetContext()->PSSetSamplers( 1, 1, ClampSamplerState.GetAddressOf() );

    if ( sky->GetSkyDome() ) sky->GetSkyDome()->DrawMesh();

    // The magic barrier (dome + lightning) is drawn by a derived sky controller's RenderSkyPre override -
    // vanilla oCWorld installs an oCSkyControler_Barrier in every world of both games. Called through the
    // vtable so a mod's own controller gets its override, instead of one hardcoded address per version.
    if ( zCSkyController_Outdoor* skyCtrl = Engine::GAPI->GetLoadedWorldInfo()->MainWorld->GetSkyControllerOutdoor();
        skyCtrl && skyCtrl->HasDerivedRenderSkyPre() && skyCtrl->WantsBarrierRender() ) {
        // Required: STAGE_DRAW_SKY picks the FORCE_MAX_Z vertex shaders for Gothic's XYZRHW sky draws and
        // ignores its D3DRENDERSTATE_ZENABLE writes. Without it the sky keeps its screen-space Z, which
        // under reversed-Z lands in front of the whole scene.
        const auto oldBarrierStage = rendererState.RendererInfo.RenderStage;
        rendererState.RendererInfo.RenderStage = STAGE_DRAW_SKY;

        SetDefaultStates();
        rendererState.DepthState.DepthBufferEnabled = true;
        rendererState.DepthState.DepthWriteEnabled = false;
        rendererState.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_GREATER_EQUAL;
        rendererState.DepthState.SetDirty();
        rendererState.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_BACK;
        rendererState.RasterizerState.SetDirty();
        UpdateRenderStates();

        // The override renders the stock sky before the barrier; drop that half so it doesn't paint over
        // the dome we just rendered. The barrier's own draws still go through.
        {
            zCSkyController_Outdoor::ScopedBarrierRender barrierScope;
            skyCtrl->RenderSkyPre();
        }
        rendererState.RendererInfo.RenderStage = oldBarrierStage;

        // The engine breaks the far plane on its way through; restore it.
        Engine::GAPI->SetFarPlane(
            rendererState.RendererSettings.SectionDrawRadius *
            WORLD_SECTION_SIZE );
    }

    return XR_SUCCESS;
}

void D3D11GraphicsEngine::UpdateWorldWaveSources() {
    if ( MaterialFx::GetWorldWaveSourcesVersion() != m_WaveSourceVersion ) {
        m_WaveSourceVersion = MaterialFx::GetWorldWaveSourcesVersion();
        m_WaveSourceSRV.Reset();
        const std::vector<uint32_t>& data = MaterialFx::GetWorldWaveSources();
        if ( !data.empty() ) {
            D3D11_BUFFER_DESC desc = {};
            desc.ByteWidth = static_cast<UINT>( data.size() * sizeof( uint32_t ) );
            desc.Usage = D3D11_USAGE_IMMUTABLE;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            desc.StructureByteStride = sizeof( uint32_t );
            const D3D11_SUBRESOURCE_DATA init = { data.data(), 0, 0 };
            Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
            D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            srv.Buffer.NumElements = static_cast<UINT>( data.size() );
            if ( FAILED( GetDevice()->CreateBuffer( &desc, &init, buffer.GetAddressOf() ) )
                || FAILED( GetDevice()->CreateShaderResourceView( buffer.Get(), &srv, m_WaveSourceSRV.GetAddressOf() ) ) ) {
                m_WaveSourceSRV.Reset();
                Logging::Err( "D3D11: wave-source buffer could not be created; material borders won't follow waves." );
            }
        }
        if ( m_WaveSourceSRV && !m_WaveTableSRV ) {
            D3D11_BUFFER_DESC desc = {};
            desc.ByteWidth = static_cast<UINT>( MaterialFx::kMaxSlots * sizeof( MaterialFx::Entry ) );
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            desc.StructureByteStride = sizeof( MaterialFx::Entry );
            m_WaveTableScratch.assign( MaterialFx::kMaxSlots, MaterialFx::Entry{} );
            const D3D11_SUBRESOURCE_DATA init = { m_WaveTableScratch.data(), 0, 0 };
            D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            srv.Buffer.NumElements = MaterialFx::kMaxSlots;
            if ( FAILED( GetDevice()->CreateBuffer( &desc, &init, m_WaveTableBuffer.ReleaseAndGetAddressOf() ) )
                || FAILED( GetDevice()->CreateShaderResourceView( m_WaveTableBuffer.Get(), &srv, m_WaveTableSRV.ReleaseAndGetAddressOf() ) ) ) {
                m_WaveTableBuffer.Reset();
                m_WaveTableSRV.Reset();
                m_WaveSourceSRV.Reset();
                Logging::Err( "D3D11: MaterialFx wave table could not be created; material borders won't follow waves." );
            }
        }
    }
    if ( m_WaveSourceSRV && m_WaveTableBuffer ) {
        // Only .Wave of the sources' entries is read; FillTable reports whether anything changed since last frame
        uint32_t count = 0;
        if ( MaterialFx::FillTable( m_WaveTableScratch.data(), count, 0xFFFFFFFFu, []( zCTexture* ) { return MaterialFx::TextureSlots{}; } ) && count > 0 ) {
            const D3D11_BOX box = { 0, 0, 0, static_cast<UINT>( count * sizeof( MaterialFx::Entry ) ), 1, 1 };
            GetContext()->UpdateSubresource( m_WaveTableBuffer.Get(), 0, &box, m_WaveTableScratch.data(), 0, 0 );
        }
    }
    ID3D11ShaderResourceView* srvs[2] = { m_WaveSourceSRV.Get(), m_WaveSourceSRV ? m_WaveTableSRV.Get() : nullptr };
    GetContext()->VSSetShaderResources( kWaveSourceSlot, 2, srvs );
}

/** True when something downstream actually consumes the main velocity buffer this frame. Mirrors the gate the
    geometry passes use when deciding whether to bind its RTV at all (D3D11ForwardPlusRenderer /
    D3D11DeferredRenderer) - if they didn't write it, nothing should be filling holes in it either. */
bool D3D11GraphicsEngine::HasEngineLitMovers() const {
    return VobInfo::s_EngineLightStats.Limited > 0;   // reset per world in BuildBspVobMapCache
}

bool D3D11GraphicsEngine::UpdateFarFieldBuffer() {
    const StaticLightFarField& farField = GetStaticLightFarField();
    if ( farField.GetVersion() != m_FarFieldVersion ) {
        m_FarFieldVersion = farField.GetVersion();
        m_FarFieldVertexSRV.Reset();
        const std::vector<uint32_t>& data = farField.GetVertexIrradiance();
        if ( farField.IsActive() && data.size() > 1 ) {
            D3D11_BUFFER_DESC desc = {};
            desc.ByteWidth = static_cast<UINT>( data.size() * sizeof( uint32_t ) );
            desc.Usage = D3D11_USAGE_IMMUTABLE;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            desc.StructureByteStride = sizeof( uint32_t );
            const D3D11_SUBRESOURCE_DATA init = { data.data(), 0, 0 };
            Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
            D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.Format = DXGI_FORMAT_UNKNOWN;
            srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            srv.Buffer.NumElements = static_cast<UINT>( data.size() );
            if ( FAILED( GetDevice()->CreateBuffer( &desc, &init, buffer.GetAddressOf() ) )
                || FAILED( GetDevice()->CreateShaderResourceView( buffer.Get(), &srv, m_FarFieldVertexSRV.GetAddressOf() ) ) ) {
                m_FarFieldVertexSRV.Reset();
                Logging::Err( "D3D11: far-field vertex buffer ({} vertices) could not be created; far field off.", data.size() );
            }
        }
    }
    if ( CompiledLightmaps::GetGeneration() != m_LightmapGeneration ) {
        m_LightmapGeneration = CompiledLightmaps::GetGeneration();
        m_LightmapSRV.Reset();
        const std::vector<uint16_t> texels = CompiledLightmaps::TakeTexels();
        if ( !texels.empty() ) {
            constexpr UINT size = CompiledLightmaps::kLayerSize;
            const CD3D11_TEXTURE2D_DESC desc( DXGI_FORMAT_B5G6R5_UNORM, size, size, CompiledLightmaps::GetNumLayers(), 1,
                D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE );
            std::vector<D3D11_SUBRESOURCE_DATA> init( desc.ArraySize );
            for ( UINT i = 0; i < desc.ArraySize; ++i ) init[i] = { texels.data() + static_cast<size_t>( i ) * size * size, size * 2, 0 };
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            const CD3D11_SHADER_RESOURCE_VIEW_DESC srv( D3D11_SRV_DIMENSION_TEXTURE2DARRAY, desc.Format, 0, 1, 0, desc.ArraySize );
            if ( FAILED( GetDevice()->CreateTexture2D( &desc, init.data(), texture.GetAddressOf() ) )
                || FAILED( GetDevice()->CreateShaderResourceView( texture.Get(), &srv, m_LightmapSRV.ReleaseAndGetAddressOf() ) ) ) {
                m_LightmapSRV.Reset();
                Logging::Err( "D3D11: compiled lightmaps ({} layers) could not be created.", desc.ArraySize );
            }
        }
    }
    m_FarFieldActive = farField.IsActive() && m_FarFieldVertexSRV;
    GetContext()->PSSetShaderResources( kLightmapSlot, 1, m_LightmapSRV.GetAddressOf() );
    ID3D11ShaderResourceView* srv = m_FarFieldActive ? m_FarFieldVertexSRV.Get() : nullptr;
    GetContext()->VSSetShaderResources( kFarFieldSlot, 1, &srv );
    return m_FarFieldActive;
}

bool D3D11GraphicsEngine::IsVelocityBufferInUse() const {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( settings.AntiAliasingMode != GothicRendererSettings::AA_TAA
        && settings.AntiAliasingMode != GothicRendererSettings::AA_FSR )
        return false;

    // MSAA: the lit-geometry pass can't bind a single-sample velocity RTV alongside its MSAA color/depth, so
    // that path never produces velocity in the first place.
    if ( MSAADepthStencilBuffer ) return false;

    return VelocityBuffer != nullptr;
}

/** Rotation-only motion vectors for every pixel still sitting at the reversed-Z far plane - the sky, plus any
    hole the scene left behind it. See Shaders/SkyMotionVectors.h for why zero is the wrong answer there.

    Run as a full-screen pass right after DrawSky rather than as an extra output of the sky shaders, because the
    sky reaches the frame through three separate paths - the scattering dome (PS_Atmosphere), PS_AtmosphereOuter
    when the camera is above the atmosphere, and ZenGin's own fixed-function RenderSkyPre when
    AtmosphericScattering is off - and only the first ever wrote velocity. None of them writes DEPTH, so one
    test against the depth buffer covers all three, plus the magic-barrier draws. Same design as the D3D12
    backend's CameraVelocity.hlsl far-plane branch. */
void D3D11GraphicsEngine::RenderSkyVelocity( RenderToTextureBuffer* velocityBuffer ) {
    if ( !velocityBuffer ) return;

    auto vs = GetShaderManager().GetVShader( VShaderID::VS_PFX );
    auto ps = GetShaderManager().GetPShader( PShaderID::PS_PFX_SkyVelocity );
    if ( !vs || !ps ) return;

    const auto& context = GetContext();
    const INT2 res = GetResolution();

    // Save/restore the OM state: render-graph passes inherit it, and DrawWaterSurfaces (the next pass) relies
    // on whatever is still bound here.
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> oldRTVs[2];
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> oldDSV;
    context->OMGetRenderTargets( std::size( oldRTVs ), oldRTVs[0].GetAddressOf(), oldDSV.GetAddressOf() );

    SetDefaultStates();
    // Blending off is load-bearing, not cosmetic: this writes a signed motion vector, so any blend would mix
    // it with whatever the geometry pass left in the target.
    auto& rendererState = Engine::GAPI->GetRendererState();
    rendererState.BlendState.SetDefault();
    rendererState.BlendState.SetDirty();
    rendererState.DepthState.SetDefault();
    rendererState.DepthState.DepthBufferEnabled = false;
    rendererState.DepthState.DepthWriteEnabled = false;
    rendererState.DepthState.SetDirty();
    UpdateRenderStates();

    VS_ExConstantBuffer_PerFrame frame;
    PreparePerFrameConstantBuffer( frame );

    SkyVelocityConstantBuffer cb = {};
    XMStoreFloat4x4( &cb.SkyV_InvUnjitteredViewProj,
        XMMatrixInverse( nullptr, XMLoadFloat4x4( &frame.UnjitteredViewProj ) ) );
    cb.SkyV_UnjitteredViewProj = frame.UnjitteredViewProj;
    cb.SkyV_PrevViewProj = frame.PrevViewProj;
    const float3 eye = Engine::GAPI->GetCameraPosition();
    cb.SkyV_CameraPosition = float4( eye.x, eye.y, eye.z, 0.0f );
    cb.SkyV_Resolution = float2( static_cast<float>(res.x), static_cast<float>(res.y) );

    // Velocity alone, no DSV - the depth buffer has to leave its DSV slot before it can be read as an SRV.
    context->OMSetRenderTargets( 1, velocityBuffer->GetRenderTargetView().GetAddressOf(), nullptr );
    SetViewport( ViewportInfo( 0, 0, res ) );

    vs->Apply();
    ps->Apply();
    ps->UpdateBuffer( "SkyVelocityCB", &cb, sizeof( cb ) );

    ID3D11ShaderResourceView* depthSRV = GetDepthBuffer()->GetShaderResView().Get();
    context->PSSetShaderResources( 0, 1, &depthSRV );

    PfxRenderer->DrawFullScreenQuad();

    context->PSSetShaderResources( 0, 1, s_nullSRVs );
    context->OMSetRenderTargets( std::size( oldRTVs ),
        oldRTVs[0].GetAddressOf(), oldDSV.Get() );
}

/** Called when a key got pressed */
XRESULT D3D11GraphicsEngine::OnKeyDown( unsigned int key ) {
    switch ( key ) {
#ifndef PUBLIC_RELEASE
    case VK_NUMPAD0:
        Engine::GAPI->PrintMessageTimed( INT2( 30, 30 ), "Reloading shaders..." );
        ReloadShaders();
        break;
#endif

    case VK_NUMPAD7:
        if ( Engine::GAPI->GetRendererState().RendererSettings.AllowNumpadKeys ) {
            SaveScreenshotNextFrame = true;
        }
        break;
    default:
        break;
    }

    return XR_SUCCESS;
}

/** Reloads shaders */
XRESULT D3D11GraphicsEngine::ReloadShaders( ShaderCategory categories ) {
    XRESULT xr = ShaderManager->ReloadShaders( categories );

    return xr;
}

/** Returns the line renderer object */
BaseLineRenderer* D3D11GraphicsEngine::GetLineRenderer() {
    return LineRenderer.get();
}

/** Renders the shadowmaps for the sun */
void XM_CALLCONV D3D11GraphicsEngine::RenderShadowmaps( FXMVECTOR cameraPosition,
    RenderToDepthStencilBuffer* target,
    bool cullFront, bool dontCull,
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsvOverwrite,
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> debugRTV,
    bool drawVegetation ) {

    RenderShadowmapsParams renderParams = {};
    renderParams.DrawVegetation = drawVegetation;
    XMStoreFloat3( &renderParams.CameraPosition, cameraPosition );
    renderParams.Target = target;
    renderParams.CullFront = cullFront;
    renderParams.DontCull = dontCull;
    renderParams.DSVOverwrite = dsvOverwrite;
    renderParams.DebugRTV = debugRTV;
    renderParams.CascadeIndex = -1;
    renderParams.CascadeSplits = std::vector<float>();
    renderParams.CascadeCameraReplacements = nullptr;

    ShadowMaps->RenderShadowmaps( renderParams );
}

/** Draws a fullscreenquad, copying the given texture to the viewport */
void D3D11GraphicsEngine::DrawQuad( INT2 position, INT2 size ) {
    wrl::ComPtr<ID3D11ShaderResourceView> srv;
    Context->PSGetShaderResources( 0, 1, srv.GetAddressOf() );

    wrl::ComPtr<ID3D11RenderTargetView> rtv;
    Context->OMGetRenderTargets( 1, rtv.GetAddressOf(), nullptr );

    if ( srv.Get() ) {
        if ( rtv.Get() ) {
            PfxRenderer->CopyTextureToRTV( srv, rtv, size, false, position );
        }
    }
}

/** Sets the current rendering stage */
void D3D11GraphicsEngine::SetRenderingStage( D3D11ENGINE_RENDER_STAGE stage ) {
    RenderingStage = stage;
}

/** Returns the current rendering stage */
D3D11ENGINE_RENDER_STAGE D3D11GraphicsEngine::GetRenderingStage() {
    return RenderingStage;
}

/** Draws a VOB (used for inventory) */
void D3D11GraphicsEngine::DrawVobSingle( VobInfo* vob, zCCamera& camera ) {
    // Still being filled in on a worker thread (GothicAPI::OnAddVob's async Extract3DSMeshFromVisual2Async)
    // - skip until Meshes is safe to iterate. The item pops in a frame or two later instead.
    if ( !vob->VisualInfo || !vob->VisualInfo->GetIsReady() ) return;

    Engine::GAPI->SetViewTransformXM( XMLoadFloat4x4( &camera.GetTransformDX( zCCamera::ETransformType::TT_VIEW ) ) );

    // Important: We NEED a swapchain-sized depth stencil buffer here, otherwise Advanced Inventory VOBs will be rendered without depth testing and thus look very bad.
    GetContext()->OMSetRenderTargets( 1, Backbuffer->GetRenderTargetView().GetAddressOf(), m_SwapchainDepthStencilBuffer->GetDepthStencilView().Get() );

    Engine::GAPI->GetRendererState().DepthState.SetDefault(); // defaul depth: buffer + write on.
    Engine::GAPI->GetRendererState().DepthState.SetDirty();

    // Set backface culling
    Engine::GAPI->GetRendererState().RasterizerState.SetDefault(); // CULL_BACK is default.
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();
    GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
    UpdateRenderStates();

    SetActivePixelShader( PShaderID::PS_Preview_Textured );
    SetActiveVertexShader( VShaderID::VS_Ex );

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    ActiveVS->UpdateBuffer( "Matrices_PerInstances", vob->Vob->GetWorldMatrixPtr(), sizeof(XMFLOAT4X4));
        
    for ( auto const& itm : vob->VisualInfo->Meshes ) {
        // Cache & bind texture
        zCTexture* texture;
        if ( itm.first && ( texture = itm.first->GetAniTexture() ) != nullptr ) {
            if ( texture->CacheIn( 0.6f ) == zRES_CACHED_IN ) {
                texture->Bind( 0 );
            } else {
                continue;
            }
        } else {
            continue;
        }
        BindMaterialFx( itm.first );
        for ( auto const& itm2nd : itm.second ) {
            // Draw instances
            DrawVertexBufferIndexed(
                itm2nd->GetMeshVertexBuffer(), itm2nd->GetMeshIndexBuffer(),
                itm2nd->Indices.size() );
        }
    }
    BindMaterialFx( nullptr );

    GetContext()->OMSetRenderTargets( 1, Backbuffer->GetRenderTargetView().GetAddressOf(), nullptr );

    // Disable culling again
    Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();
    GetContext()->PSSetSamplers( 0, 1, ClampSamplerState.GetAddressOf() );
}

void D3D11GraphicsEngine::BindPreviewBoneTransforms( const std::vector<XMFLOAT4X4>& transforms ) {
    const UINT boneCount = std::min<UINT>( static_cast<UINT>(transforms.size()), NUM_MAX_BONES );

    if ( !FeatureLevel10Compatibility
        && UploadStructuredMatrixBuffer( SkeletalBoneTransformsBufferTransient, transforms, "SkeletalBoneTransformsBufferTransient" )
        && SkeletalBoneTransformsBufferTransient ) {
        // Same buffer for both poses - the preview never moves, so a velocity of zero is correct.
        ActiveVS->BindResource( "BoneTransforms", SkeletalBoneTransformsBufferTransient->GetShaderResourceView().Get() );
        ActiveVS->BindResource( "PrevBoneTransforms", SkeletalBoneTransformsBufferTransient->GetShaderResourceView().Get() );

        VS_ExConstantBuffer_SkeletalBoneRange range = {};
        range.BoneCount = boneCount;
        range.UseStructuredBones = 1u;
        ActiveVS->UpdateBuffer( "BoneTransformRange", &range, sizeof( range ) );
        return;
    }

    auto allocation = AllocateDynamicCB( transforms.data(), sizeof( XMFLOAT4X4 ) * boneCount );
    BindDynamicCBToVertexShader( ActiveVS->GetInputIndex( "BoneTransforms" ), allocation );
    BindDynamicCBToVertexShader( ActiveVS->GetInputIndex( "PrevBoneTransforms" ), allocation );
}

/** Draws a skeletal VOB (used for inventory) */
void D3D11GraphicsEngine::DrawVobSingle( SkeletalVobInfo* vob, zCCamera& camera ) {
    if ( !vob || !vob->Vob || !vob->VisualInfo ) return;

    // Still being filled in on a worker thread (GothicAPI::LoadzCModelData) - skip until the meshes are
    // safe to iterate. The item pops in a frame or two later instead.
    SkeletalMeshVisualInfo* visualInfo = static_cast<SkeletalMeshVisualInfo*>(vob->VisualInfo);
    if ( !visualInfo->GetIsReady() ) return;

    zCModel* model = static_cast<zCModel*>(vob->Vob->GetVisual());
    if ( !model ) return;

    Engine::GAPI->SetViewTransformXM( XMLoadFloat4x4( &camera.GetTransformDX( zCCamera::ETransformType::TT_VIEW ) ) );

    // Important: We NEED a swapchain-sized depth stencil buffer here, otherwise Advanced Inventory VOBs will be rendered without depth testing and thus look very bad.
    GetContext()->OMSetRenderTargets( 1, Backbuffer->GetRenderTargetView().GetAddressOf(), m_SwapchainDepthStencilBuffer->GetDepthStencilView().Get() );

    Engine::GAPI->GetRendererState().DepthState.SetDefault(); // defaul depth: buffer + write on.
    Engine::GAPI->GetRendererState().DepthState.SetDirty();

    // Set backface culling
    Engine::GAPI->GetRendererState().RasterizerState.SetDefault(); // CULL_BACK is default.
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();
    GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
    UpdateRenderStates();

    // Into our own buffer, not GetBoneTransforms(): we are inside one of ZenGin's own render callbacks
    // here, and that overload writes its result into zCModelNodeInst::TrafoObjToCam, which ZenGin keeps
    // as the *world*-space node cache.
    static std::vector<XMFLOAT4X4> boneTransforms; // Main thread only, keeps its capacity
    boneTransforms.clear();
    model->GetBoneTransformsTo( boneTransforms );
    if ( boneTransforms.size() > NUM_MAX_BONES )
        boneTransforms.resize( NUM_MAX_BONES );

    const XMFLOAT4X4 world = *vob->Vob->GetWorldMatrixPtr();
    const XMMATRIX worldXm = XMLoadFloat4x4( &world );

    // Skinned base meshes - the part the static flatten used to drop entirely.
    if ( !visualInfo->SkeletalMeshes.empty() && !boneTransforms.empty() ) {
        SetActivePixelShader( PShaderID::PS_Preview_Textured );
        SetActiveVertexShader( VShaderID::VS_ExSkeletal );

        SetupVS_ExMeshDrawCall();
        SetupVS_ExConstantBuffer();

        VS_ExConstantBuffer_PerInstanceSkeletal cb = {};
        cb.World = world;
        cb.PrevWorld = world;
        cb.PI_ModelColor = float4( 1.f, 1.f, 1.f, 1.f );
        cb.PI_ModelFatness = 0.f;
        ActiveVS->UpdateBuffer( "Matrices_PerInstances", &cb, sizeof( cb ) );

        BindPreviewBoneTransforms( boneTransforms );
        ActiveVS->Apply();

        for ( auto const& itm : visualInfo->SkeletalMeshes ) {
            zCTexture* texture;
            if ( !itm.first || (texture = itm.first->GetAniTexture()) == nullptr ) continue;
            if ( texture->CacheIn( 0.6f ) != zRES_CACHED_IN ) continue;
            texture->Bind( 0 );
            BindMaterialFx( itm.first );

            for ( auto const& mesh : itm.second ) {
                UINT offset = 0;
                UINT uStride = sizeof( ExSkelVertexStruct );
                Context->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( mesh->MeshVertexBuffer.get() )->GetVertexBuffer().GetAddressOf(), &uStride, &offset );
                Context->IASetIndexBuffer( D3D11VertexBuffer::From( mesh->MeshIndexBuffer.get() )->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );
                Context->DrawIndexed( static_cast<UINT>(mesh->Indices.size()), 0, 0 );

                Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += mesh->Indices.size() / 3;
            }
        }
    }

    // Node attachments (a weapon in a hand, the lid of a chest, ...) - the same visuals the world path
    // draws through VS_ExNode, just without the instancing.
    zCArray<zCModelNodeInst*>* nodeList = model->GetNodeList();
    const int numNodes = nodeList ? std::min<int>( nodeList->NumInArray, static_cast<int>(boneTransforms.size()) ) : 0;
    if ( numNodes > 0 ) {
        SetActivePixelShader( PShaderID::PS_Preview_Textured );
        SetActiveVertexShader( VShaderID::VS_ExNode );

        SetupVS_ExMeshDrawCall();
        SetupVS_ExConstantBuffer();

        auto& attachments = *vob->NodeAttachments;
        for ( int i = 0; i < numNodes; i++ ) {
            zCModelNodeInst* node = nodeList->Array[i];
            if ( !node->NodeVisual ) continue;

            auto attachment = attachments.find( i );
            // Extract on first sight, and re-extract when the node's visual changed. Gated on
            // GetIsReady(): the worker writes Visual as it finishes, so comparing any earlier races it.
            if ( attachment == attachments.end()
                || (!attachment->second.empty() && attachment->second[0]->GetIsReady()
                    && node->NodeVisual != attachment->second[0]->Visual) ) {
                WorldConverter::ExtractNodeVisualAsync( i, node, attachments );
                attachment = attachments.find( i );
            }
            if ( attachment == attachments.end() ) continue;

            VS_ExConstantBuffer_PerInstanceNode cb = {};
            XMStoreFloat4x4( &cb.World, worldXm * XMLoadFloat4x4( &boneTransforms[i] ) );
            cb.PrevWorld = cb.World;
            cb.Color = float4( 1.f, 1.f, 1.f, 1.f );
            cb.Fatness = 0.f;
            cb.Scaling = 1.f;

            for ( MeshVisualInfo* mvi : attachment->second ) {
                // Still being extracted on a worker thread - skip it for this frame rather than race it.
                if ( !mvi->GetIsReady() || !mvi->Visual ) continue;

                ActiveVS->UpdateBuffer( "Matrices_PerInstances", &cb, sizeof( cb ) );
                ActiveVS->Apply();

                for ( auto const& itm : mvi->Meshes ) {
                    zCTexture* texture;
                    if ( !itm.first || (texture = itm.first->GetAniTexture()) == nullptr ) continue;
                    if ( texture->CacheIn( 0.6f ) != zRES_CACHED_IN ) continue;
                    texture->Bind( 0 );
                    BindMaterialFx( itm.first );

                    for ( auto const& mesh : itm.second ) {
                        DrawVertexBufferIndexed( mesh->GetMeshVertexBuffer(), mesh->GetMeshIndexBuffer(), mesh->Indices.size() );
                    }
                }
            }
        }
    }
    BindMaterialFx( nullptr );

    GetContext()->OMSetRenderTargets( 1, Backbuffer->GetRenderTargetView().GetAddressOf(), nullptr );

    // Disable culling again
    Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();
    GetContext()->PSSetSamplers( 0, 1, ClampSamplerState.GetAddressOf() );
}

/** Resolves the finished HDR scene into the native-size backbuffer: tonemap (a plain copy with HDR disabled), then
    sharpening. adaptLuminance = false repeats it for an image that already went through here. */
void D3D11GraphicsEngine::ResolveWorldImage( bool adaptLuminance ) {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    RenderToTextureBuffer* scene = m_WorldImageUpscaled && UpscaledHDRBuffer ? UpscaledHDRBuffer.get() : HDRBackBuffer.get();

    // Sharpening can't read and write the same texture, so the resolve renders into a temp the sharpen reads.
    TextureHandle sharpenSrc;
    if ( !m_WorldImageSharpened && settings.SharpenFactor > 0.0f
        && ( settings.SharpeningMode == GothicRendererSettings::SHARPEN_SIMPLE
            || ( settings.SharpeningMode == GothicRendererSettings::SHARPEN_CAS && !FeatureLevel10Compatibility ) ) ) {
        sharpenSrc = PfxRenderer->GetBackbufferTempBuffer();
    }
    // No temp means no chain: resolve straight into the backbuffer and skip sharpening.
    RenderToTextureBuffer* ldrTarget = sharpenSrc ? sharpenSrc.get() : Backbuffer.get();

    if ( settings.EnableHDR && !GetStaticLightFarField().UsesEngineLight() ) {   // compiled light is display-ready
        TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Render HDR" );
        auto _ = RecordGraphicsEvent( GE_NAME( "Render HDR" ) );
        PfxRenderer->RenderHDR( ldrTarget->GetRenderTargetView().Get(), scene->GetShaderResView().Get(), GetBackbufferResolution(), adaptLuminance );
    } else {
        // Opaque copy like RenderHDR: the sharpen temp is never cleared, so a leaked blend state smears frames.
        SetDefaultStates();
        PfxRenderer->CopyTextureToRTV( scene->GetShaderResView(), ldrTarget->GetRenderTargetView(), GetBackbufferResolution() );
    }
    if ( !sharpenSrc ) return;

    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::Sharpen" );
    GetContext()->PSSetSamplers( 0, 1, LinearSamplerState.GetAddressOf() );
    if ( settings.SharpeningMode == GothicRendererSettings::SHARPEN_SIMPLE ) {
        // Backbuffer is the destination because it owns the UAV this writes through.
        auto _ = RecordGraphicsEvent( GE_NAME( "ApplySimpleSharpen" ) );
        PfxRenderer->RenderSimpleSharpen( ldrTarget->GetShaderResView(), GetBackbufferResolution(), Backbuffer.get(), GetBackbufferResolution() );
    } else {
        auto _ = RecordGraphicsEvent( GE_NAME( "ApplyCAS" ) );
        PfxRenderer->RenderCAS( ldrTarget->GetShaderResView(), GetBackbufferResolution(), Backbuffer->GetRenderTargetView(), GetBackbufferResolution() );
    }
}

void D3D11GraphicsEngine::BeginOffFrameRender() {
    m_OffFrame = !m_FrameOpen;
}

void D3D11GraphicsEngine::EndOffFrameRender() {
    // Nothing presents this render, so the next frame must still draw its own world.
    if ( m_OffFrame ) PresentPending = false;
    m_OffFrame = false;
}

/** Resolves the frame's HDR scene (never touched by the 2D UI) into a CPU image. May run in the middle of Gothic's
    2D phase, so everything it binds or changes is put back. */
void D3D11GraphicsEngine::GetBackbufferData( bool thumbnail, byte** data, INT2& buffersize, int& pixelsize ) {
    if ( thumbnail ) {
        buffersize = INT2( 256, 256 );
    } else {
        buffersize = Resolution;
    }
    byte* d = new byte[buffersize.x * buffersize.y * 4];

    GothicRendererState& rs = Engine::GAPI->GetRendererState();
    const GothicBlendStateInfo savedBlend = rs.BlendState;
    const GothicDepthBufferStateInfo savedDepth = rs.DepthState;
    const GothicRasterizerStateInfo savedRaster = rs.RasterizerState;
    const auto savedVS = ActiveVS;
    const auto savedPS = ActivePS;
    wrl::ComPtr<ID3D11SamplerState> savedSampler;
    GetContext()->PSGetSamplers( 0, 1, savedSampler.GetAddressOf() );
    ID3D11ShaderResourceView* savedSrvs[3] = {};
    GetContext()->PSGetShaderResources( 0, 3, savedSrvs );

    RenderToTextureBuffer* scene = m_WorldImageUpscaled && UpscaledHDRBuffer ? UpscaledHDRBuffer.get() : HDRBackBuffer.get();
    GetContext()->PSSetSamplers( 0, 1, LinearSamplerState.GetAddressOf() );

    // The same tonemap the frame went through, with the exposure it already settled on
    TextureHandle tonemapped;
    if ( rs.RendererSettings.EnableHDR && !GetStaticLightFarField().UsesEngineLight() ) {
        tonemapped = PfxRenderer->GetBackbufferTempBuffer();
        if ( tonemapped ) {
            PfxRenderer->RenderHDR( tonemapped->GetRenderTargetView().Get(), scene->GetShaderResView().Get(), GetBackbufferResolution(), false );
            scene = tonemapped.get();
        }
    }

    SetDefaultStates();
    UpdateRenderStates();

    SetActivePixelShader( PShaderID::PS_PFX_GammaCorrectInv );
    ActivePS->Apply();

    GammaCorrectConstantBuffer gcb;
    gcb.G_Gamma = Engine::GAPI->GetGammaValue();
    gcb.G_Brightness = Engine::GAPI->GetBrightnessValue();

    ActivePS->UpdateBuffer("GammaCorrectConstantBuffer", &gcb, sizeof(gcb));

    HRESULT hr;
    auto rt = std::make_unique<RenderToTextureBuffer>(
        GetDevice().Get(), buffersize.x, buffersize.y, DXGI_FORMAT_ENGINE_SWAPCHAIN  );
    PfxRenderer->CopyTextureToRTV( scene->GetShaderResView(), rt->GetRenderTargetView(), buffersize, true );

    rs.BlendState = savedBlend;
    rs.BlendState.SetDirty();
    rs.DepthState = savedDepth;
    rs.DepthState.SetDirty();
    rs.RasterizerState = savedRaster;
    rs.RasterizerState.SetDirty();
    UpdateRenderStates();
    ActiveVS = savedVS;
    ActivePS = savedPS;
    if ( ActiveVS ) ActiveVS->Apply();
    if ( ActivePS ) ActivePS->Apply();
    GetContext()->PSSetSamplers( 0, 1, savedSampler.GetAddressOf() );
    GetContext()->PSSetShaderResources( 0, 3, savedSrvs );
    for ( ID3D11ShaderResourceView* srv : savedSrvs ) {
        if ( srv ) srv->Release();
    }

    GetContext()->Flush();

    D3D11_TEXTURE2D_DESC texDesc;
    texDesc.ArraySize = 1;
    texDesc.BindFlags = 0;
    texDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    texDesc.Format = DXGI_FORMAT_ENGINE_SWAPCHAIN ;
    texDesc.Width = buffersize.x;
    texDesc.Height = buffersize.y;
    texDesc.MipLevels = 1;
    texDesc.MiscFlags = 0;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Usage = D3D11_USAGE_STAGING;

    wrl::ComPtr<ID3D11Texture2D> texture;
    LE( GetDevice()->CreateTexture2D( &texDesc, 0, texture.GetAddressOf() ) );
    if ( !texture.Get() ) {
        if ( thumbnail ) {
            Logging::Inf( "Thumbnail failed. Texture could not be created" );
        } else {
            Logging::Inf( "GetBackbufferData failed. Texture could not be created" );
        }
        delete[] d;
        *data = nullptr;
        pixelsize = 4;
        return;
    }
    GetContext()->CopyResource( texture.Get(), rt->GetTexture().Get() );
    GetContext()->Flush();

    // Get data
    D3D11_MAPPED_SUBRESOURCE res;
    if ( SUCCEEDED( GetContext()->Map( texture.Get(), 0, D3D11_MAP_READ, 0, &res ) ) ) {
        unsigned char* dstData = reinterpret_cast<unsigned char*>(res.pData);
        unsigned char* srcData = reinterpret_cast<unsigned char*>(d);
        UINT length = buffersize.x * 4;
        if ( length == res.RowPitch ) {
            memcpy( srcData, dstData, length * buffersize.y );
        } else {
            if ( length > res.RowPitch ) {
                length = res.RowPitch;
            }

            for ( int row = 0; row < buffersize.y; ++row ) {
                memcpy( srcData, dstData, length );
                srcData += length;
                dstData += res.RowPitch;
            }
        }
        GetContext()->Unmap( texture.Get(), 0 );
    } else {
        if ( thumbnail ) {
            Logging::Inf( "Thumbnail failed" );
        } else {
            Logging::Inf( "GetBackbufferData failed" );
        }
    }
    
    pixelsize = 4;
    *data = d;
}

/* Binds the right shader for the given texture */ 
bool D3D11GraphicsEngine::BindShaderForTexture( zCTexture* texture,
    bool forceAlphaTest,
    int zMatAlphaFunc,
    MaterialInfo::EMaterialType materialInfo ) {
    
    if (GetRenderingStage() == DES_Z_PRE_PASS) {
        const auto& active = ActivePS;
        // in Z_PRE_PASS the only way time someone wants a PS is when alpha testing is needed.
        auto& newShader = GetShaderManager().GetPShader( PShaderID::PS_DiffuseAlphaTestShadows );
        
        if (active != newShader) {
            SetActivePS(newShader)->Apply();
            return true;
        }
        return false;
    }
    
    return ActiveSceneRenderer->BindShaderForTexture( GetShaderManager(), ActivePS,
        texture, forceAlphaTest, zMatAlphaFunc, materialInfo,
        Resolved_DiffuseNormalmapped,
        Resolved_DiffuseNormalmappedFxMap,
        Resolved_DiffuseNormalmappedAlphatest,
        Resolved_DiffuseNormalmappedAlphatestFxMap );
}

void D3D11GraphicsEngine::DrawMultiplyDecals() {
    static std::vector<zCVob*> decals; // static to get around reallocations
    decals.clear();
    Engine::GAPI->GetVisibleDecalList( decals );
    std::erase_if( decals, []( zCVob* vob ) { return !static_cast<zCDecal*>( vob->GetVisual() )->IsMultiply(); } );
    if ( !decals.empty() ) DrawDecalList( decals, false );
}

/** Draws the given list of decals */
void D3D11GraphicsEngine::DrawDecalList( const std::vector<zCVob*>& decals,
    bool lighting ) {
    SetDefaultStates();
    TracyD3D11ZoneCGX( "DrawDecalList" );
    auto _ = RecordGraphicsEvent( GE_NAME( "DrawDecalList" ) );

    Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );  // Update view transform

    // Set up alpha
    if ( !lighting ) {
        SetActivePixelShader( PShaderID::PS_Transparency );   // fog is bound per blend mode below
        Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = false;
        Engine::GAPI->GetRendererState().DepthState.SetDirty();
    } else {
        SetActivePixelShader( PShaderID::PS_World_NoMV );
    }

    SetActiveVertexShader( VShaderID::VS_DecalInstanced );
    GetActivePS()->Apply();
    GetActiveVS()->Apply();

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();
    XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();

    struct DecalInstance {
        zCMaterial* material;
        XMFLOAT4X4 worldView;
    };
    static std::vector<DecalInstance> instances;
    instances.clear();
    instances.reserve( decals.size() );

    for ( unsigned int i = 0; i < decals.size(); i++ ) {
        zCDecal* d = static_cast<zCDecal*>(decals[i]->GetVisual());
        if ( !d ) {
            continue;
        }

        zCMaterial* material = d->GetDecalSettings()->DecalMaterial;
        if ( !material ) {
            continue;
        }

        zCTexture* texture = material->GetTextureSingle();
        if ( !texture ) {
            continue;
        }

        int alphaFunc = material->GetAlphaFunc();
        if ( alphaFunc == zMAT_ALPHA_FUNC_MAT_DEFAULT ) {
            alphaFunc = zMAT_ALPHA_FUNC_BLEND;
            if ( !texture->HasAlphaChannel() ) {
                alphaFunc = zMAT_ALPHA_FUNC_NONE;
            }
        }

        if ( lighting && !(alphaFunc == zMAT_ALPHA_FUNC_NONE || alphaFunc == zMAT_ALPHA_FUNC_TEST) )
            continue;  // Only allow no alpha or alpha test

        if ( !lighting ) {
            // Only keep decals with a supported blend mode (matches the draw-time switch below)
            switch ( alphaFunc ) {
            case zMAT_ALPHA_FUNC_BLEND:
            case zMAT_ALPHA_FUNC_BLEND_TEST:
            case zMAT_ALPHA_FUNC_ADD:
            case zMAT_ALPHA_FUNC_MUL:
            case zMAT_ALPHA_FUNC_MUL2:
                break;
            default:
                continue;
            }
        }

        int alignment = decals[i]->GetAlignment();
        XMMATRIX world = decals[i]->GetWorldMatrixXM();
        XMMATRIX offset =
            XMMatrixTranslation( d->GetDecalSettings()->DecalOffset.x, -d->GetDecalSettings()->DecalOffset.y, 0 );
        XMMATRIX scale =
            XMMatrixTranspose( XMMatrixScaling( d->GetDecalSettings()->DecalSize.x * 2,
                -d->GetDecalSettings()->DecalSize.y * 2, 1 ) );

        if ( alignment == zVISUAL_CAM_ALIGN_YAW ) {
            XMFLOAT3 decalPos = decals[i]->GetPositionWorld();
            XMVECTOR at = XMVectorSet( decalPos.x - camPos.x, 0.0f, decalPos.z - camPos.z, 0.0f );
            XMFLOAT4 atLengthSq = {};
            XMStoreFloat4( &atLengthSq, XMVector3LengthSq( at ) );

            // Match original Gothic cam-align yaw: SetAt/SetUp/MakeOrthonormal on object transform.
            if ( atLengthSq.x > 1e-6f ) {
                XMMATRIX worldObj = XMMatrixTranspose( world );
                XMVECTOR translation = worldObj.r[3];

                at = XMVector3Normalize( at );
                XMVECTOR up = XMVectorSet( 0.0f, 1.0f, 0.0f, 0.0f );
                XMVECTOR right = XMVector3Normalize( XMVector3Cross( up, at ) );
                up = XMVector3Normalize( XMVector3Cross( at, right ) );

                XMFLOAT3 right3 = {};
                XMFLOAT3 up3 = {};
                XMFLOAT3 at3 = {};
                XMFLOAT3 translation3 = {};
                XMStoreFloat3( &right3, right );
                XMStoreFloat3( &up3, up );
                XMStoreFloat3( &at3, at );
                XMStoreFloat3( &translation3, translation );

                worldObj.r[0] = XMVectorSet( right3.x, right3.y, right3.z, 0.0f );
                worldObj.r[1] = XMVectorSet( up3.x, up3.y, up3.z, 0.0f );
                worldObj.r[2] = XMVectorSet( at3.x, at3.y, at3.z, 0.0f );
                worldObj.r[3] = XMVectorSet( translation3.x, translation3.y, translation3.z, 1.0f );

                world = XMMatrixTranspose( worldObj );
            }
        } else if ( alignment == zVISUAL_CAM_ALIGN_FULL ) {
            XMFLOAT3 decalPos = decals[i]->GetPositionWorld();
            XMVECTOR at = XMVectorSet( decalPos.x - camPos.x, decalPos.y - camPos.y, decalPos.z - camPos.z, 0.0f );
            XMFLOAT4 atLengthSq = {};
            XMStoreFloat4( &atLengthSq, XMVector3LengthSq( at ) );

            if ( atLengthSq.x > 1e-6f ) {
                at = XMVector3Normalize( at );

                XMVECTOR upRef = XMVectorSet( 0.0f, 1.0f, 0.0f, 0.0f );
                XMFLOAT4 upDot = {};
                XMStoreFloat4( &upDot, XMVector3Dot( at, upRef ) );

                if ( fabsf( upDot.x ) > 0.999f ) {
                    upRef = XMVectorSet( 0.0f, 0.0f, 1.0f, 0.0f );
                }

                XMVECTOR right = XMVector3Normalize( XMVector3Cross( upRef, at ) );
                XMVECTOR up = XMVector3Normalize( XMVector3Cross( at, right ) );

                XMFLOAT3 right3 = {};
                XMFLOAT3 up3 = {};
                XMFLOAT3 at3 = {};
                XMStoreFloat3( &right3, right );
                XMStoreFloat3( &up3, up );
                XMStoreFloat3( &at3, at );

                XMMATRIX worldObj;
                worldObj.r[0] = XMVectorSet( right3.x, right3.y, right3.z, 0.0f );
                worldObj.r[1] = XMVectorSet( up3.x, up3.y, up3.z, 0.0f );
                worldObj.r[2] = XMVectorSet( at3.x, at3.y, at3.z, 0.0f );
                worldObj.r[3] = XMVectorSet( decalPos.x, decalPos.y, decalPos.z, 1.0f );

                world = XMMatrixTranspose( worldObj );
            } else {
                world = XMMatrixTranspose( XMMatrixTranslation( decalPos.x, decalPos.y, decalPos.z ) );
            }
        }

        DecalInstance inst;
        inst.material = material;
        XMStoreFloat4x4( &inst.worldView, view * world * offset * scale );
        instances.push_back( inst );
    }

    if ( instances.empty() ) {
        return;
    }

    // upload instance data
    const size_t neededBytes = instances.size() * sizeof( XMFLOAT4X4 );
    if ( DecalInstancingBuffer->GetSizeInBytes() < neededBytes ) {
        if ( XR_FAILED == DecalInstancingBuffer->Init( nullptr, neededBytes,
            D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE ) ) {
            Logging::Err( "Failed to (re)create decal instance buffer!" );
            return;
        }
        SetDebugName( DecalInstancingBuffer->GetVertexBuffer().Get(), "DecalInstancingBuffer" );
    }

    void* mappedData;
    UINT mappedSize;
    if ( XR_SUCCESS != DecalInstancingBuffer->Map( D3D11VertexBuffer::M_WRITE_DISCARD, &mappedData, &mappedSize ) ) {
        Logging::Err( "Failed to map decal instance buffer!" );
        return;
    }
    auto* destData = static_cast<XMFLOAT4X4*>(mappedData);
    for ( size_t i = 0; i < instances.size(); ++i ) {
        destData[i] = instances[i].worldView;
    }
    DecalInstancingBuffer->Unmap();

    // draw per consecutive same-material
    UINT strides[2] = { sizeof( ExVertexStruct ), sizeof( XMFLOAT4X4 ) };
    UINT offsets[2] = { 0, 0 };
    ID3D11Buffer* vbs[2] = {
        D3D11VertexBuffer::From( QuadVertexBuffer.get() )->GetVertexBuffer().Get(),
        DecalInstancingBuffer->GetVertexBuffer().Get()
    };
    Context->IASetVertexBuffers( 0, 2, vbs, strides, offsets );
    Context->IASetIndexBuffer( D3D11VertexBuffer::From( QuadIndexBuffer.get() )->GetVertexBuffer().Get(), VERTEX_INDEX_DXGI_FORMAT, 0 );

    GhostAlphaConstantBuffer gacb = {};
    gacb.GA_ViewportSize = float2( Engine::GraphicsEngine->GetResolution().x, Engine::GraphicsEngine->GetResolution().y );
    int lastAlphaFunc = -1;
    zCTexture* lastTex = nullptr;
    float lastGhostAlpha = gacb.GA_Alpha;
    auto psBufGAI = GetActivePS()->GetInputIndex("GhostAlphaInfo");
    GetActivePS()->UpdateBuffer(psBufGAI, &gacb, sizeof(gacb));

    for ( size_t i = 0; i < instances.size(); ) {
        auto material = instances[i].material;

        if ( !lighting ) {
            const auto alphaPart = (material->GetColor() >> 24);
            if ( alphaPart == 0 ) {
                i++;
                continue;  // Don't render fully transparent decals
            }
        }

        const auto& firstMatName = material->__GetName();
        std::string_view firstMaterialName = { firstMatName.ToChar(), firstMatName.Length() };
        const size_t start = i;
        while ( i < instances.size() ) {
            const auto& matName = instances[i].material->__GetName();
            std::string_view materialName = { matName.ToChar(), matName.Length() };
            if ( materialName != firstMaterialName ) {
                break;
            }
            // Some materials have identical properties, but are "unique" as in they have no name
            // we should still be able to batch them if texture, flags and color match - i hope?
            if ( material->GetColor() != instances[i].material->GetColor()
                || material->GetAniTexture() != instances[i].material->GetAniTexture()
                || material->GetFlags() != instances[i].material->GetFlags()) {
                break;
            }
            ++i;
        }
        const unsigned int count = static_cast<unsigned int>(i - start);

        zCTexture* texture = material->GetAniTexture();
        int alphaFunc = material->GetAlphaFunc();
        if ( alphaFunc == zMAT_ALPHA_FUNC_MAT_DEFAULT ) {
            alphaFunc = zMAT_ALPHA_FUNC_BLEND;
            if ( !texture->HasAlphaChannel() ) {
                alphaFunc = zMAT_ALPHA_FUNC_NONE;
            }
        }

        if ( !lighting ) {
            switch ( alphaFunc ) {
            case zMAT_ALPHA_FUNC_BLEND:
            case zMAT_ALPHA_FUNC_BLEND_TEST:
                Engine::GAPI->GetRendererState().BlendState.SetAlphaBlending();
                break;

            case zMAT_ALPHA_FUNC_ADD:
                Engine::GAPI->GetRendererState().BlendState.SetAdditiveBlending();
                break;

            case zMAT_ALPHA_FUNC_MUL:
                Engine::GAPI->GetRendererState().BlendState.SetModulateBlending();
                break;

            case zMAT_ALPHA_FUNC_MUL2:
                Engine::GAPI->GetRendererState().BlendState.SetModulate2Blending();
                break;

            default:
                continue;
            }

            if ( lastAlphaFunc != alphaFunc ) {
                Engine::GAPI->GetRendererState().BlendState.SetDirty();
                // Multiply decals draw before the fog pass, which then covers them with their surface
                const bool multiply = alphaFunc == zMAT_ALPHA_FUNC_MUL || alphaFunc == zMAT_ALPHA_FUNC_MUL2;
                BindTransparencyFog( multiply ? ETransparencyFog::Off : TransparencyFogModeForAlphaFunc( alphaFunc ) );
                UpdateRenderStates();
                lastAlphaFunc = alphaFunc;
            }
        }

        if ( texture != lastTex ) {
            if ( texture->CacheIn( 0.6f ) != zRES_CACHED_IN ) {
                continue;  // Don't render not cached surfaces
            }
            auto t = GetSrvFromGfx( texture->GetSurface()->GetEngineTexture() );
            Context->PSSetShaderResources( 0, 1, &t );
            lastTex = texture;
        }

        if ( !lighting ) {
            const auto ghostAlpha = (material->GetColor() >> 24) * inv255f;
            if ( lastGhostAlpha != ghostAlpha ) {
                gacb.GA_Alpha = ghostAlpha;
                ActivePS->UpdateBuffer(psBufGAI, &gacb, sizeof(gacb));
                lastGhostAlpha = gacb.GA_Alpha;
            }
        }

        GetContext()->DrawIndexedInstanced( 6, count, 0, 0, static_cast<unsigned int>(start) );
        Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += 2 * count;
    }

    // Unbind the instance buffer from slot 1 again
    ID3D11Buffer* nullBuf = nullptr;
    UINT nullStride = 0;
    UINT nullOffset = 0;
    Context->IASetVertexBuffers( 1, 1, &nullBuf, &nullStride, &nullOffset );
}

/** Binds sun, CSM and clustered point-light data for the Forward+ transparent shaders
    (PS_QuadMarkLitFP, PS_TransparencyLitFP). False when tiled lighting isn't active. */
bool D3D11GraphicsEngine::BindClusteredLightingToPixelShader() {
    const bool useTiledLighting = !FeatureLevel10Compatibility &&
        Engine::GAPI->GetRendererState().RendererSettings.EnableTiledLighting;
    D3D11TiledDeferredShading* tiledDeferred = useTiledLighting ? ShadowMaps->GetTiledDeferred() : nullptr;
    if ( !tiledDeferred ) return false;

    GSky* sky = Engine::GAPI->GetSky();
    auto atmoCB = sky->GetAtmosphereCB();
    BindDynamicCBToPixelShader( 1, AllocateDynamicCB( &atmoCB, sizeof( atmoCB ) ) );

    DS_ScreenQuadConstantBuffer scb = ShadowMaps->FillSunCSMConstantBuffer();
    BindDynamicCBToPixelShader( 4, AllocateDynamicCB( &scb, sizeof( scb ) ) );

    auto res = GetResolution();
    ForwardPlusTileConstantBuffer tileCB = {};
    tileCB.ViewportSize = float2( static_cast<float>( res.x ), static_cast<float>( res.y ) );
    tileCB.NumTilesX = ( static_cast<uint32_t>( res.x ) + 15 ) / 16;
    tileCB.LimitLightIntensity = Engine::GAPI->GetRendererState().RendererSettings.LimitLightIntesity ? 1u : 0u;
    tileCB.ClusterNearZ = Engine::GAPI->GetNearPlane();
    tileCB.ClusterFarZ = std::max( CLUSTER_MIN_FAR_Z, Engine::GAPI->GetRendererState().RendererSettings.VisualFXDrawRadius );
    StaticLightFarField::Crossfade( IsFarFieldActive(), tileCB.FarFieldNear, tileCB.FarFieldInvFade );
    BindDynamicCBToPixelShader( 5, AllocateDynamicCB( &tileCB, sizeof( tileCB ) ) );

    ShadowMaps->BindToPixelShader( GetContext().Get(), 3 );
    ShadowMaps->BindSampler( GetContext().Get(), 2 );
    GetBlueNoiseTexture()->BindToPixelShader( 6 );

    ID3D11ShaderResourceView* lightSRVs[4] = {
        tiledDeferred->GetLightBufferSRV(),
        tiledDeferred->GetLightGridSRV(),
        nullptr,
        nullptr,
    };
    GetContext()->PSSetShaderResources( 8, 4, lightSRVs );
    // Overlay tier at t14, core tier at t15; either may be null - a light only ever carries the half of
    // its ShadowCubeIndex whose array exists.
    ID3D11ShaderResourceView* dynCubeSRV = tiledDeferred->IsDynShadowArrayCreated()
        ? tiledDeferred->GetShadowDynCubeArraySRV() : nullptr;
    GetContext()->PSSetShaderResources( 14, 1, &dynCubeSRV );
    ID3D11ShaderResourceView* staticCubeSRV = tiledDeferred->IsStaticShadowArrayCreated()
        ? tiledDeferred->GetShadowStaticCubeArraySRV() : nullptr;
    GetContext()->PSSetShaderResources( 15, 1, &staticCubeSRV );
    return true;
}

void D3D11GraphicsEngine::UnbindClusteredLightingFromPixelShader() {
    GetContext()->PSSetShaderResources( 3, 1, s_nullSRVs );
    GetContext()->PSSetShaderResources( 6, 1, s_nullSRVs );
    GetContext()->PSSetShaderResources( 8, 4, s_nullSRVs );
    GetContext()->PSSetShaderResources( 14, 2, s_nullSRVs ); // dynamic + static-only shadow cubes
}

/** One run of quad marks (blood, spell ground marks). Replaces the old DrawQuadMarks/DrawMQuadMarks
    split - MUL/MUL2 are no longer deferred to a later pass, every blend mode is handled per item. */
void D3D11GraphicsEngine::DrawQuadMarkRun( std::span<const TransparentItem> items ) {
    if ( items.empty() ) return;

    auto _ = RecordGraphicsEvent( GE_NAME( "DrawQuadMarkRun" ) );
    TracyD3D11ZoneCGX( "DrawQuadMarkRun" );

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    SetActiveVertexShader( VShaderID::VS_Ex );
    SetDefaultStates();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );  // Update view transform

    Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    // Flat day-factor shader when the clustered light data isn't there.
    const bool tiledLit = BindClusteredLightingToPixelShader();
    const PShaderID litShader = tiledLit ? PShaderID::PS_QuadMarkLitFP : PShaderID::PS_QuadMarkLit;

    int lastAlphaFunc = -1;
    for ( auto const& item : items ) {
        const TransparentQuadMark& quadMark = queue.GetQuadMark( item );
        if ( !quadMark.Mark->GetConnectedVob() ) continue;

        zCMesh* mesh = quadMark.Mark->GetQuadMesh();
        int numPolys = mesh->GetNumPolygons();
        zCPolygon** polys = mesh->GetPolygons();
        zCMaterial* mat = (numPolys > 0 ? polys[0]->GetMaterial() : quadMark.Mark->GetMaterial());
        if ( !mat ) continue;
        zCTexture* texture = mat->GetAniTexture();
        if ( !texture || texture->CacheIn( 0.6f ) != zRES_CACHED_IN ) continue;

        texture->GetSurface()->GetEngineTexture()->BindToPixelShader( 0 );

        const int alphaFunc = mat->GetAlphaFunc();
        if ( lastAlphaFunc != alphaFunc ) {
            auto& state = Engine::GAPI->GetRendererState();

            // MUL/MUL2 are unlit (PS_Simple), everything else lit (litShader)
            const bool modulate = (alphaFunc == zMAT_ALPHA_FUNC_MUL || alphaFunc == zMAT_ALPHA_FUNC_MUL2);
            SetActivePixelShader( modulate ? PShaderID::PS_Simple : litShader );
            BindActivePixelShader();
            BindTransparencyFog( TransparencyFogModeForAlphaFunc( alphaFunc ) );

            if ( !modulate ) {
                ActivePS->UpdateBuffer( "FFPipelineConstantBuffer", &state.GraphicsState, sizeof( state.GraphicsState ) );

                if ( !tiledLit ) {
                    const float skyLight = Engine::GAPI->GetSkyDayFactor();
                    const float4 quadMarkLight( skyLight, skyLight, skyLight, 0.0f );
                    ActivePS->UpdateBuffer( "QuadMarkLightCB", &quadMarkLight, sizeof( quadMarkLight ) );
                }
            }

            switch ( alphaFunc ) {
            case zMAT_ALPHA_FUNC_ADD:
                state.BlendState.SetAdditiveBlending();
                break;

            case zMAT_ALPHA_FUNC_BLEND:
                state.BlendState.SetAlphaBlending();
                break;

            case zMAT_ALPHA_FUNC_NONE:
            case zMAT_ALPHA_FUNC_TEST:
                state.BlendState.SetDefault();
                break;

            case zMAT_ALPHA_FUNC_MUL:
                state.BlendState.SetModulateBlending();
                break;

            case zMAT_ALPHA_FUNC_MUL2:
                state.BlendState.SetModulate2Blending();
                break;

            default:
                continue;
            }

            // Opaque marks keep writing depth; blended ones must not, or they would depth-reject
            // the transparent geometry drawn after them.
            state.DepthState.DepthWriteEnabled =
                (alphaFunc == zMAT_ALPHA_FUNC_NONE || alphaFunc == zMAT_ALPHA_FUNC_TEST);
            state.DepthState.SetDirty();

            state.BlendState.SetDirty();
            UpdateRenderStates();
            lastAlphaFunc = alphaFunc;
        }

        Engine::GAPI->SetWorldTransformXM( quadMark.Mark->GetConnectedVob()->GetWorldMatrixXM() );
        SetupVS_ExPerInstanceConstantBuffer();

        BindMaterialFx( mat );
        DrawVertexBuffer( quadMark.Info->Mesh.get(), quadMark.Info->NumVertices );
    }
    BindMaterialFx( nullptr );

    if ( tiledLit ) {
        UnbindClusteredLightingFromPixelShader();
    }
}

/** Copies the depth stencil buffer to DepthStencilBufferCopy */
void D3D11GraphicsEngine::CopyDepthStencil() {
    GetContext()->CopyResource( DepthStencilBufferCopy->GetTexture().Get(), DepthStencilBuffer->GetTexture().Get() );
}

ID3D11ShaderResourceView* D3D11GraphicsEngine::AcquireDepthReadSRV() {
    if ( DepthStencilBuffer && DepthStencilBuffer->GetDepthStencilViewReadOnly() ) {
        return DepthStencilBuffer->GetShaderResView().Get();
    }
    CopyDepthStencil();
    return DepthStencilBufferCopy->GetShaderResView().Get();
}

ID3D11DepthStencilView* D3D11GraphicsEngine::GetDepthReadOnlyDSV() const {
    if ( !DepthStencilBuffer ) return nullptr;
    const auto& ro = DepthStencilBuffer->GetDepthStencilViewReadOnly();
    return ro ? ro.Get() : DepthStencilBuffer->GetDepthStencilView().Get();
}

/** Resolves MSAADepthStencilBuffer (sample 0) into the single-sample DepthStencilBuffer via a
    fullscreen pixel shader writing SV_Depth. No-op when MSAA isn't active. */
void D3D11GraphicsEngine::ResolveMSAADepth() {
    if ( !MSAADepthStencilBuffer )
        return;

    auto& context = GetContext();

    ID3D11ShaderResourceView* nullSRV = nullptr;
    context->PSSetShaderResources( 0, 1, &nullSRV );

    ID3D11RenderTargetView* nullRTV = nullptr;
    context->OMSetRenderTargets( 1, &nullRTV, DepthStencilBuffer->GetDepthStencilView().Get() );

    auto& depthState = Engine::GAPI->GetRendererState().DepthState;
    depthState.DepthWriteEnabled = true;
    depthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_ALWAYS;
    depthState.SetDirty();

    SetActiveVertexShader( VShaderID::VS_PFX );
    BindActiveVertexShader();

    SetActivePixelShader( PShaderID::PS_ResolveDepthMSAA );
    BindActivePixelShader();

    UpdateRenderStates();

    context->PSSetShaderResources( 0, 1, MSAADepthStencilBuffer->GetShaderResView().GetAddressOf() );

    PfxRenderer->DrawFullScreenQuad();

    context->PSSetShaderResources( 0, 1, &nullSRV );
    context->OMSetRenderTargets( 1, &nullRTV, nullptr );

    depthState.SetDefault();
    depthState.SetDirty();
}

RGResourceHandle D3D11GraphicsEngine::AddAONormalsFromDepthPass( RenderGraph& graph ) {
    RGResourceHandle normalsHandle = RG_INVALID_HANDLE;
    graph.AddPass( RG_PASS_NAME( "AO Normals From Depth" ), [&]( RGBuilder& builder, RenderPass& pass ) {
        auto size = GetResolution();
        normalsHandle = builder.CreateTexture( {
            static_cast<uint32_t>( size.x ), static_cast<uint32_t>( size.y ),
            DXGI_FORMAT_R16G16_FLOAT, L"AONormals",
            D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE } );
        builder.Write( normalsHandle );

        pass.m_executeCallback = [this, normalsHandle]( const RenderGraph& graph ) -> void {
            TracyD3D11ZoneCGX( "D3D11GraphicsEngine::AO Normals From Depth" );
            const auto& context = GetContext();
            auto res = GetResolution();

            // Depth is read as an SRV below, so it must not still be bound as the OM depth target.
            context->OMSetRenderTargets( 0, nullptr, nullptr );

            auto* normalsTex = graph.GetPhysicalTexture( normalsHandle );

            auto& proj = Engine::GAPI->GetProjectionMatrix();
            AONormalsConstantBuffer cb = {};
            cb.AON_ProjParams = float4( 1.0f / proj._11, 1.0f / proj._22, proj._34, proj._33 );
            cb.AON_InvResolution = float2( 1.0f / res.x, 1.0f / res.y );

            auto cs = GetShaderManager().GetCShader( CShaderID::CS_GenerateNormalsFromDepth );
            cs->Apply();
            cs->UpdateBuffer("AONormalsConstantBuffer", &cb, sizeof(cb));

            context->CSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
            ID3D11ShaderResourceView* depthSRV = AcquireDepthReadSRV();
            context->CSSetShaderResources( 0, 1, &depthSRV );
            context->CSSetUnorderedAccessViews( 0, 1, normalsTex->GetUnorderedAccessView().GetAddressOf(), nullptr );

            context->Dispatch( (res.x + 7) / 8, (res.y + 7) / 8, 1 );

            ID3D11UnorderedAccessView* nullUAV = nullptr;
            ID3D11ShaderResourceView* nullSRV = nullptr;
            context->CSSetUnorderedAccessViews( 0, 1, &nullUAV, nullptr );
            context->CSSetShaderResources( 0, 1, &nullSRV );
            context->CSSetShader( nullptr, nullptr, 0 );
        };
    } );
    return normalsHandle;
}

RGResourceHandle D3D11GraphicsEngine::AddAOMaskPass( RenderGraph& graph, RGResourceHandle normalsResource, bool depthOnlyNormals ) {
    const AOMode aoMode = Engine::GAPI->GetRendererState().RendererSettings.AoMode;
    RGResourceHandle aoMask = RG_INVALID_HANDLE;
    graph.AddPass( RG_PASS_NAME( "AO Mask" ), [&]( RGBuilder& builder, RenderPass& pass ) {
        auto size = GetResolution();
        aoMask = builder.CreateTexture( {
            static_cast<uint32_t>( size.x ), static_cast<uint32_t>( size.y ),
            DXGI_FORMAT_R8_UNORM, L"AOMask",
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS } );
        if ( normalsResource != RG_INVALID_HANDLE ) builder.Read( normalsResource );
        builder.Write( aoMask );

        pass.m_executeCallback = [this, aoMask, normalsResource, aoMode, depthOnlyNormals]( const RenderGraph& graph ) -> void {
            TracyD3D11ZoneCGX( "D3D11GraphicsEngine::AO Mask" );
            auto* aoTex = graph.GetPhysicalTexture( aoMask );

            // Depth is read as an SRV below, so it must not still be bound as the OM depth target.
            GetContext()->OMSetRenderTargets( 0, nullptr, nullptr );

            // White-clear: "no occlusion" default. HBAO+/ASSAO modulate into this, and when
            // AO is disabled the mask stays white so the lighting multiply is a no-op.
            const float white[4] = { 1.f, 1.f, 1.f, 1.f };
            GetContext()->ClearRenderTargetView( aoTex->GetRenderTargetView().Get(), white );

            ID3D11ShaderResourceView* normalsSRV = nullptr;
            if ( normalsResource != RG_INVALID_HANDLE ) {
                auto* n = graph.GetPhysicalTexture( normalsResource );
                normalsSRV = n ? n->GetShaderResView().Get() : nullptr;
            }
            ID3D11ShaderResourceView* depthSRV = AcquireDepthReadSRV();

            switch ( aoMode ) {
            case AOMode::AO_HBAO: {
                // HBAO+ always reconstructs normals from depth internally; normals unused.
                Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> unusedNormals;
                PfxRenderer->DrawHBAO( aoTex->GetRenderTargetView(), depthSRV, unusedNormals );
                break;
            }
            case AOMode::AO_ASSAO:
                // Null normals => ASSAO generates them from depth (depth-only fallback).
                PfxRenderer->RenderASSAO( aoTex->GetRenderTargetView().Get(),
                    depthSRV, depthOnlyNormals ? nullptr : normalsSRV );
                break;
            case AOMode::AO_SAO:
                PfxRenderer->RenderSAOCompute( depthSRV, normalsSRV,
                    aoTex->GetUnorderedAccessView().Get(), depthOnlyNormals );
                break;
            default:
                // AO_NONE: mask stays white.
                break;
            }

            // Unbind the mask as RTV before the lighting pass binds it as an SRV.
            ID3D11RenderTargetView* nullRTV = nullptr;
            GetContext()->OMSetRenderTargets( 1, &nullRTV, nullptr );
            GetContext()->PSSetSamplers( 0, 1, DefaultSamplerState.GetAddressOf() );
        };
    } );
    return aoMask;
}

/** Draws underwater effects */
void D3D11GraphicsEngine::DrawUnderwaterEffects() {
    SetDefaultStates();
    UpdateRenderStates();

    auto Resolution = GetResolution();
    RefractionInfoConstantBuffer ricb;
    ricb.RI_Projection = Engine::GAPI->GetProjectionMatrix();
    ricb.RI_ViewportSize = float2( Resolution.x, Resolution.y );
    ricb.RI_Time = Engine::GAPI->GetTimeSeconds();
    ricb.RI_CameraPosition = Engine::GAPI->GetCameraPosition();

    // Set up water final copy
    SetActivePixelShader( PShaderID::PS_PFX_UnderwaterFinal );
    ActivePS->UpdateBuffer("RefractionInfo", &ricb, sizeof(ricb));

    DistortionTexture->BindToPixelShader( 2 );
    DepthStencilBufferCopy->BindToPixelShader( GetContext().Get(), 3 );

    PfxRenderer->BlurTexture( HDRBackBuffer.get(), false, 0.10f, UNDERWATER_COLOR_MOD,
        PShaderID::PS_PFX_UnderwaterFinal );
}

void D3D11GraphicsEngine::EnsureTempVertexBufferSize( std::unique_ptr<D3D11VertexBuffer>& buffer, UINT size ) {
    D3D11_BUFFER_DESC desc;
    buffer->GetVertexBuffer()->GetDesc( &desc );
    if ( desc.ByteWidth < size ) {
        if ( Engine::GAPI->GetRendererState().RendererSettings.EnableDebugLog )
            Logging::Inf( "(EnsureTempVertexBufferSize) TempVertexBuffer too small ({}), need {} bytes. Recreating buffer.", desc.ByteWidth, size );

        // Buffer too small, recreate it
        buffer.reset( new D3D11VertexBuffer() );
        // Reinit with a bit of a margin, so it will not be reinit each time new vertex is added
        buffer->Init( NULL, size * 2, D3D11VertexBuffer::B_VERTEXBUFFER, D3D11VertexBuffer::U_DYNAMIC, D3D11VertexBuffer::CA_WRITE );
        SetDebugName( buffer->GetShaderResourceView().Get(), "TempVertexBuffer->ShaderResourceView" );
        SetDebugName( buffer->GetVertexBuffer().Get(), "TempVertexBuffer->VertexBuffer" );
    }
}

/** Draws particle meshes */
void D3D11GraphicsEngine::DrawFrameParticleMeshes( std::unordered_map<zCVob*, std::unique_ptr<MeshVisualInfo>>& progMeshes ) {
    if ( progMeshes.empty() ) return;
    SetDefaultStates();

    SetActivePixelShader( PShaderID::PS_Simple );
    SetActiveVertexShader( VShaderID::VS_Ex );

    GothicRendererState& state = Engine::GAPI->GetRendererState();
    state.DepthState.DepthWriteEnabled = false;
    state.DepthState.SetDirty();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );

    SetupVS_ExMeshDrawCall();
    SetupVS_ExConstantBuffer();

    XMVECTOR camPos = Engine::GAPI->GetCameraPositionXM();
    int lastBlend = zRND_ALPHA_FUNC_NONE;
    auto vfxRadiusSq = state.RendererSettings.VisualFXDrawRadius * state.RendererSettings.VisualFXDrawRadius;
    auto vVfxRadiusSq = XMVectorReplicate(vfxRadiusSq);
    auto vsBufMPI = ActiveVS->GetInputIndex( "Matrices_PerInstances" );

    for ( auto const& it : progMeshes ) {
        if ( XMVector3Greater(XMVector3LengthSq( it.first->GetPositionWorldXM() - camPos ), vVfxRadiusSq) ) {
            continue;
        }

        if ( zCParticleFX* particle = reinterpret_cast<zCParticleFX*>(it.first->GetVisual()) ) {
            if ( zCParticleEmitter* emitter = particle->GetEmitter() ) {
                int renderType = emitter->GetVisShpRender();
                if ( !renderType || emitter->GetVisShpType() != 5 )
                    continue;

                int currentBlend = zRND_ALPHA_FUNC_NONE;
                if ( renderType == 2 ) {
                    currentBlend = zRND_ALPHA_FUNC_ADD;
                } else if ( renderType == 3 ) {
                    currentBlend = zRND_ALPHA_FUNC_MUL;
                } else if ( renderType == 4 ) {
                    currentBlend = zRND_ALPHA_FUNC_BLEND;
                }

                if ( lastBlend != currentBlend ) {
                    switch ( currentBlend ) {
                        case zRND_ALPHA_FUNC_ADD: {
                            state.BlendState.SetAdditiveBlending();
                            state.BlendState.SetDirty();
                        } break;
                        case zRND_ALPHA_FUNC_MUL: {
                            state.BlendState.SetModulateBlending();
                            state.BlendState.SetDirty();
                        } break;
                        case zRND_ALPHA_FUNC_BLEND: {
                            state.BlendState.SetAlphaBlending();
                            state.BlendState.SetDirty();
                        } break;
                        default: {
                            state.BlendState.SetDefault();
                            state.BlendState.SetDirty();
                        } break;
                    }

                    lastBlend = currentBlend;
                    BindTransparencyFog( TransparencyFogModeForAlphaFunc( currentBlend ) );
                    UpdateRenderStates();
                }
            } else {
                continue;
            }
        } else {
            continue;
        }

        BindDynamicCBToVertexShader(vsBufMPI, AllocateDynamicCB(it.first->GetWorldMatrixPtr()));

        void* lastMeshBuffer = nullptr;
        void* lastIndexBuffer = nullptr;
        for ( auto const& itm : it.second->Meshes ) {
            // Cache & bind texture
            zCTexture* texture;
            if ( itm.first && (texture = itm.first->GetAniTexture()) != nullptr ) {
                if ( texture->CacheIn( 0.6f ) == zRES_CACHED_IN ) {
                    texture->Bind( 0 );
                } else {
                    continue;
                }
            } else {
                continue;
            }
            BindMaterialFx( itm.first );
            for ( auto const& itm2nd : itm.second ) {
                if (itm2nd->GetMeshVertexBuffer() != lastMeshBuffer
                    || itm2nd->GetMeshIndexBuffer() != lastIndexBuffer) {
                    // Bind them 
                    DrawVertexBufferIndexed(
                        itm2nd->GetMeshVertexBuffer(), itm2nd->GetMeshIndexBuffer(),
                        0 );
                    lastMeshBuffer = itm2nd->GetMeshVertexBuffer();
                    lastIndexBuffer = itm2nd->GetMeshIndexBuffer();
                }
                
                // Draw instances
                DrawVertexBufferIndexed(
                    nullptr, nullptr,
                    itm2nd->Indices.size() );
            }
        }
    }
    BindMaterialFx( nullptr );
}

/** Maps a Gothic alpha func onto the fog target a surface of that blend mode has to fade into */
D3D11GraphicsEngine::ETransparencyFog D3D11GraphicsEngine::TransparencyFogModeForAlphaFunc( int alphaFunc ) {
    switch ( alphaFunc ) {
    case zRND_ALPHA_FUNC_ADD:  return ETransparencyFog::Add;
    case zRND_ALPHA_FUNC_MUL:  return ETransparencyFog::Modulate;
    case zRND_ALPHA_FUNC_MUL2: return ETransparencyFog::Modulate2;
    default:                   return ETransparencyFog::Blend;
    }
}

/** Binds the self-fog constants for transparent surfaces */
void D3D11GraphicsEngine::BindTransparencyFog( ETransparencyFog mode ) {
    // Only the fullscreen pass' own conditions; anywhere it doesn't run, nothing fogs itself either.
    const bool fogActive = mode != ETransparencyFog::Off
        && Engine::GAPI->GetRendererState().RendererSettings.DrawFog
        && Engine::GAPI->GetLoadedWorldInfo()->BspTree->GetBspTreeMode() == zBSP_MODE_OUTDOOR;

    // Called per blend-mode switch, so the (matrix-inverting) constant build is cached per frame.
    const unsigned int frame = Engine::GAPI->GetFrameNumber();
    if ( fogActive && m_TransparencyFogFrame != frame ) {
        HeightfogConstantBuffer hf;
        D3D11PfxRenderer::BuildHeightfogCB( hf );

        XMStoreFloat4x4( &m_TransparencyFogCB.TF_InvView, XMMatrixInverse( nullptr, Engine::GAPI->GetViewMatrixXM() ) );
        m_TransparencyFogCB.TF_CameraPosition = hf.CameraPosition;
        m_TransparencyFogCB.TF_FogHeight = hf.HF_FogHeight;
        m_TransparencyFogCB.TF_HeightFalloff = hf.HF_HeightFalloff;
        m_TransparencyFogCB.TF_GlobalDensity = hf.HF_GlobalDensity;
        m_TransparencyFogCB.TF_WeightZNear = hf.HF_WeightZNear;
        m_TransparencyFogCB.TF_WeightZFar = hf.HF_WeightZFar;
        m_TransparencyFogCB.TF_FogColorMod = hf.HF_FogColorMod;
        m_TransparencyFogFrame = frame;
    }

    TransparencyFogConstantBuffer cb = fogActive ? m_TransparencyFogCB : TransparencyFogConstantBuffer{};
    cb.TF_Mode = fogActive ? static_cast<int>(mode) : 0;

    ConstantBufferPool* pool = GetConstantBufferPool();
    pool->BindPS( 7, pool->Allocate( &cb, sizeof( cb ) ) );

    if ( fogActive ) {
        // b1 in every shader that includes TransparencyFog.h; bound by slot so a shader switch
        // inside the pass keeps it.
        GSky* sky = Engine::GAPI->GetSky();
        pool->BindPS( 1, pool->Allocate( &sky->GetAtmosphereCB(), sizeof( sky->GetAtmosphereCB() ) ) );
    }
}

/** Draws particle effects */
void D3D11GraphicsEngine::DrawFrameParticles(
    std::map<zCTexture*, std::vector<ParticleInstanceInfo>>& particles,
    std::map<zCTexture*, ParticleRenderInfo>& info,
    RenderToTextureBuffer* bufferParticleColor,
    RenderToTextureBuffer* bufferParticleDistortion ) {
    if ( particles.empty() ) return;
    SetDefaultStates();

    auto Resolution = GetResolution();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );  // Update view transform

    // TODO: Maybe make particles draw at a lower res and bilinear upsample the result.

    // Clear GBuffer0 to hold the refraction vectors since it's not needed anymore
    const float clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
    Context->ClearRenderTargetView( bufferParticleColor->GetRenderTargetView().Get(), clearColor );
    Context->ClearRenderTargetView( bufferParticleDistortion->GetRenderTargetView().Get(), clearColor );

    RefractionInfoConstantBuffer ricb = {};
    ricb.RI_Projection = Engine::GAPI->GetProjectionMatrix();
    ricb.RI_ViewportSize = float2( Resolution.x, Resolution.y );
    ricb.RI_Time = Engine::GAPI->GetTimeSeconds();
    ricb.RI_CameraPosition = Engine::GAPI->GetCameraPosition();
    ricb.RI_Far = Engine::GAPI->GetFarPlane();

    SetActivePixelShader( PShaderID::PS_ParticleDistortion );
    ActivePS->Apply();
    ActivePS->UpdateBuffer("RefractionInfo", &ricb, sizeof(ricb));

    GothicRendererState& state = Engine::GAPI->GetRendererState();

    state.BlendState.SetAdditiveBlending();
    state.BlendState.SetDirty();

    state.DepthState.DepthWriteEnabled = false;
    state.DepthState.SetDirty();

    state.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    state.RasterizerState.SetDirty();

    std::vector<std::tuple<zCTexture*, ParticleRenderInfo*, std::vector<ParticleInstanceInfo>*>> pvecAdd;
    std::vector<std::tuple<zCTexture*, ParticleRenderInfo*, std::vector<ParticleInstanceInfo>*>> pvecRest;
    for ( auto& textureParticle : particles ) {
        if ( textureParticle.second.empty() ) continue;

        ParticleRenderInfo* ri = &info[textureParticle.first];
        if ( ri->BlendMode == zRND_ALPHA_FUNC_ADD )
            pvecAdd.emplace_back( textureParticle.first, ri, &textureParticle.second);
        else
            pvecRest.emplace_back( textureParticle.first, ri, &textureParticle.second);
    }

    ID3D11RenderTargetView* rtv[] = {
        bufferParticleColor->GetRenderTargetView().Get(),
        bufferParticleDistortion->GetRenderTargetView().Get() };
    Context->OMSetRenderTargets( 2, rtv, DepthStencilBuffer->GetDepthStencilView().Get() );

    // Bind view/proj
    SetupVS_ExConstantBuffer();

    // Setup GS
    SetActiveVertexShader( VShaderID::VS_ParticlePoint );
    ActiveVS->Apply();

    ParticleGSInfoConstantBuffer gcb = {};
    gcb.CameraPosition = Engine::GAPI->GetCameraPosition();
    ActiveVS->UpdateBuffer("ParticleGSInfo", &gcb, sizeof(gcb));

    // Rendering points only
    D3D11PipelineStateCache::SetPrimitiveTopology( Context.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP );
    UpdateRenderStates();

    BindTransparencyFog( ETransparencyFog::Add );

    for ( auto const& textureParticleRenderInfo : pvecAdd ) {
        zCTexture* tx = std::get<0>( textureParticleRenderInfo );
        std::vector<ParticleInstanceInfo>& instances = *std::get<2>( textureParticleRenderInfo );

        if ( instances.empty() ) continue;

        if ( tx ) {
            // Bind it
            if ( tx->CacheIn( 0.6f ) == zRES_CACHED_IN )
                tx->Bind( 0 );
            else
                continue;
        }

        // Push data for the particles to the GPU
        EnsureTempVertexBufferSize( TempParticlesVertexBuffer, sizeof( ParticleInstanceInfo ) * instances.size() );
        TempParticlesVertexBuffer->UpdateBuffer( &instances[0], sizeof( ParticleInstanceInfo ) * instances.size() );
        DrawVertexBufferInstanced( TempParticlesVertexBuffer.get(), 4, instances.size(), sizeof( ParticleInstanceInfo ) );
    }

    // Set usual rendering for everything else. Alphablending mostly.
    SetActivePixelShader( PShaderID::PS_Simple );
    ShaderManager->GetPShader( PShaderID::PS_Simple )->Apply();

    // Alpha-blended particles (smoke, mist) follow the weather and the time of day (PS_ParticleBlend). Bound by
    // slot, so the shader switches below keep it: b3 weather, t4 the rain map for the sky exposure, s2 its sampler.
    const bool rainMapValid = ShadowMaps && ShadowMaps->RainShadowmapDrawnThisFrame();
    {
        ParticleWeatherConstantBuffer pw = {};
        const auto& rainCam = Effects->GetRainShadowmapCameraRepl();
        XMStoreFloat4x4( &pw.PW_RainViewProj, XMLoadFloat4x4( &rainCam.ProjectionReplacement ) * XMLoadFloat4x4( &rainCam.ViewReplacement ) );
        pw.PW_RainMapValid = rainMapValid ? 1u : 0u;
        const ParticleWeather::State weather = ParticleWeather::Gather();   // shared with D3D12Fog.cpp
        pw.PW_RainFx = weather.RainFx;
        pw.PW_Overcast = weather.Overcast;
        pw.PW_SunHeight = weather.SunHeight;
        pw.PW_WeatherTint = float3( weather.Tint.x, weather.Tint.y, weather.Tint.z );
        pw.PW_WeatherActive = weather.Active ? 1u : 0u;
        ConstantBufferPool* pool = GetConstantBufferPool();
        pool->BindPS( 3, pool->Allocate( &pw, sizeof( pw ) ) );
        if ( rainMapValid ) {
            Effects->GetRainShadowmap()->BindToPixelShader( Context, 4 );
            if ( ShadowMaps ) ShadowMaps->BindSampler( Context.Get(), 2 );
        }
    }

    Context->OMSetRenderTargets( 1, HDRBackBuffer->GetRenderTargetView().GetAddressOf(),
        DepthStencilBuffer->GetDepthStencilView().Get() );

    int lastBlendMode = -1;
    for ( auto const& textureParticleRenderInfo : pvecRest ) {
        zCTexture* tx = std::get<0>( textureParticleRenderInfo );
        ParticleRenderInfo& partInfo = *std::get<1>( textureParticleRenderInfo );
        std::vector<ParticleInstanceInfo>& instances = *std::get<2>( textureParticleRenderInfo );

        if ( instances.empty() ) continue;

        if ( tx ) {
            // Bind it
            if ( tx->CacheIn( 0.6f ) == zRES_CACHED_IN )
                tx->Bind( 0 );
            else
                continue;
        }

        GothicBlendStateInfo& blendState = partInfo.BlendState;

        // This only happens once or twice, since the input list is sorted
        if ( partInfo.BlendMode != lastBlendMode ) {
            // Setup blend state
            state.BlendState = blendState;
            state.BlendState.SetDirty();

            lastBlendMode = partInfo.BlendMode;
            const ETransparencyFog fogMode = TransparencyFogModeForAlphaFunc( partInfo.BlendMode );
            BindTransparencyFog( fogMode );
            const PShaderID ps = fogMode == ETransparencyFog::Blend ? PShaderID::PS_ParticleBlend : PShaderID::PS_Simple;
            SetActivePixelShader( ps );
            ActivePS->Apply();
            UpdateRenderStates();
        }

        // Push data for the particles to the GPU
        EnsureTempVertexBufferSize( TempParticlesVertexBuffer, sizeof( ParticleInstanceInfo ) * instances.size() );
        TempParticlesVertexBuffer->UpdateBuffer( &instances[0], sizeof( ParticleInstanceInfo ) * instances.size() );
        DrawVertexBufferInstanced( TempParticlesVertexBuffer.get(), 4, instances.size(), sizeof( ParticleInstanceInfo ) );
    }

    D3D11PipelineStateCache::SetPrimitiveTopology( Context.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    state.BlendState.SetDefault();
    state.BlendState.SetDirty();
    BindTransparencyFog( ETransparencyFog::Off );
    if ( rainMapValid ) GetContext()->PSSetShaderResources( 4, 1, s_nullSRVs );

    bufferParticleColor->BindToPixelShader( Context.Get(), 1 );
    bufferParticleDistortion->BindToPixelShader( Context.Get(), 2 );

    SetActivePixelShader( PShaderID::PS_PFX_ApplyParticleDistortion );
    ActivePS->Apply();

    // The distortion samples the scene through a UV offset, so read and write can't be the same texture.
    // Render into the ping-pong partner and make it the scene; without one, copy.
    if ( RenderToTextureBuffer* swapTarget = GetHDRBackBufferSwap() ) {
        PfxRenderer->CopyTextureToRTV(
            HDRBackBuffer->GetShaderResView(),
            swapTarget->GetRenderTargetView(),
            GetResolution(), true );
        SwapHDRBackBuffer();
    } else {
        auto tempBuffer = PfxRenderer->GetTempBuffer();
        Context->OMSetRenderTargets( 0, nullptr, nullptr );
        Context->CopyResource( tempBuffer->GetTexture().Get(), HDRBackBuffer->GetTexture().Get() );
        PfxRenderer->CopyTextureToRTV(
            tempBuffer->GetShaderResView(),
            HDRBackBuffer->GetRenderTargetView(),
            GetResolution(), true );
    }

    GetContext()->PSSetShaderResources( 1, 2, s_nullSRVs );
}

void D3D11GraphicsEngine::OnVobsReset() {
    // Every light is deleted with the vobs, so no cube is worth keeping, and the removals and additions of a
    // savegame load needn't be matched against the bakes.
    if ( ShadowMaps ) ShadowMaps->GetPointSlots().ReleaseAllSlots();
}

/** Called when a vob was removed from the world */
XRESULT D3D11GraphicsEngine::OnVobRemovedFromWorld( zCVob* vob ) {
    if ( Engine::ImGuiHandle ) Engine::ImGuiHandle->OnVobRemovedFromWorld( vob );

    if ( ShadowMaps ) {
        // Both are matched by POINTER: the object is on its way out, so nothing about it can be read here.
        ShadowMaps->GetPointSlots().InvalidateStaticForVobRemoved( vob );
        ShadowMaps->ReleasePointLightSlotFor( vob );
    }

    // Spacer can delete/undo a light vob mid-frame.
    // TODO(diagnostic, remove once root-caused): log whenever this actually removes something, so a
    // crash log tells us whether this scrub path is even reached before the D3D11ShadowMap dynamic_cast
    // crash, or whether the removal is happening through a path that never calls OnVobRemovedFromWorld.
    if ( size_t removed = std::erase_if( m_FrameLights, [vob]( VobLightInfo* li ) { return li->Vob == vob; } ) ) {
        Logging::Wrn( "D3D11GraphicsEngine::OnVobRemovedFromWorld: scrubbed {} stale light(s) from m_FrameLights mid-frame (vob={})",
            removed, static_cast<const void*>( vob ) );
    }

    DebugPointlight = nullptr;

    return XR_SUCCESS;
}

void D3D11GraphicsEngine::WaitForVobReaders() {
    // ThreadedShadowCulling: the cascade cull jobs walk the leaf lists until DrawWorldShadow joins them.
    if ( ShadowMaps ) ShadowMaps->WaitShadowCullingComplete();
}

void D3D11GraphicsEngine::OnVobBecameDynamic( zCVob* vob ) {
    // It started moving (a door swinging open, a chest lid), so anything that baked it into a static cube
    // has to let go - the animated pass draws it from now on.
    if ( ShadowMaps ) {
        ShadowMaps->GetPointSlots().InvalidateStaticForVobRemoved( vob );
    }
}


void D3D11GraphicsEngine::OnVobMoved( zCVob* vob ) {
    // GothicAPI::OnVobMoved has already made it dynamic, so static cubes only need to drop an old bake of it;
    // the overlay draws it wherever it is now. Vobs added after load are dynamic too, hence no OnAddVob.
    if ( ShadowMaps && !IsAttachedToNpc( vob ) ) {
        ShadowMaps->GetPointSlots().InvalidateStaticForVobRemoved( vob );
    }
}


/** Updates the occlusion for the bsp-tree */
void D3D11GraphicsEngine::UpdateOcclusion() {
    if ( !Engine::GAPI->GetRendererState().RendererSettings.EnableOcclusionCulling )
        return;
    auto _ = RecordGraphicsEvent( GE_NAME( "D3D11GraphicsEngine::UpdateOcclusion" ) );
    TracyD3D11ZoneCGX( "D3D11GraphicsEngine::UpdateOcclusion" );

    // Set up states
    Engine::GAPI->GetRendererState().RasterizerState.SetDefault();
    Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();

    Engine::GAPI->GetRendererState().BlendState.SetDefault();
    Engine::GAPI->GetRendererState().BlendState.ColorWritesEnabled =
        false;  // Rasterization is faster without writes
    Engine::GAPI->GetRendererState().BlendState.SetDirty();

    Engine::GAPI->GetRendererState().DepthState.SetDefault();
    Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled =
        false;  // Don't write the bsp-nodes to the depth buffer, also quicker
    Engine::GAPI->GetRendererState().DepthState.SetDirty();

    UpdateRenderStates();

    // Set up occlusion pass
    Occlusion->AdvanceFrameCounter();
    Occlusion->BeginOcclusionPass();

    // Do occlusiontests for the BSP-Tree
    Occlusion->DoOcclusionForBSP( Engine::GAPI->GetNewRootNode() );
    
    Occlusion->EndOcclusionPass();

    // Setup default renderstates
    SetDefaultStates();
}

/** Saves a screenshot */
void D3D11GraphicsEngine::SaveScreenshot() {
    HRESULT hr;

    // Create new folder if needed
    if ( !Toolbox::FolderExists( "system\\Screenshots" ) ) {
        if ( !Toolbox::CreateDirectoryRecursive( "system\\Screenshots" ) )
            return;
    }
    auto Resolution = GetResolution();
    // Buffer for scaling down the image
    auto rt = std::make_unique<RenderToTextureBuffer>(
        GetDevice().Get(), Resolution.x, Resolution.y, DXGI_FORMAT_ENGINE_DEFAULT  );

    // Downscale to 256x256
    PfxRenderer->CopyTextureToRTV( HDRBackBuffer->GetShaderResView(), rt->GetRenderTargetView() );

    D3D11_TEXTURE2D_DESC texDesc;
    texDesc.ArraySize = 1;
    texDesc.BindFlags = 0;
    texDesc.CPUAccessFlags = 0;
    texDesc.Format = DXGI_FORMAT_ENGINE_DEFAULT;
    texDesc.Width = Resolution.x;   // must be same as backbuffer
    texDesc.Height = Resolution.y;  // must be same as backbuffer
    texDesc.MipLevels = 1;
    texDesc.MiscFlags = 0;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Usage = D3D11_USAGE_DEFAULT; // IMMUTABLE needs initial data and can't be a CopyResource target

    wrl::ComPtr<ID3D11Texture2D> texture;
    LE( GetDevice()->CreateTexture2D( &texDesc, 0, texture.GetAddressOf() ) );
    if ( !texture.Get() ) {
        Logging::Err( "Could not create texture for screenshot!" );
        return;
    }
    GetContext()->CopyResource( texture.Get(), rt->GetTexture().Get() );

    char date[50];
    char time[50];

    // Format the filename
    GetDateFormat( LOCALE_SYSTEM_DEFAULT, 0, nullptr, "yyyy-MM-dd", date, 50 );
    GetTimeFormat( LOCALE_SYSTEM_DEFAULT, 0, nullptr, "hh-mm-ss", time, 50 );

    std::string name = "system\\screenshots\\GD3D11_" + std::string( date ) +
        "__" + std::string( time ) + ".jpg";

    Logging::Inf( "Saving screenshot to: {}", name );

    // Save the Texture as jpeg using Windows Imaging Component (WIC) with 95% quality.

    LE( SaveWICTextureToFile( GetContext().Get(), texture.Get(), GUID_ContainerFormatJpeg, Toolbox::ToWideChar( name ).c_str(), nullptr, []( IPropertyBag2* props ) {
        PROPBAG2 options[1] = { 0 };
        options[0].pstrName = const_cast<wchar_t*>(L"ImageQuality");

        VARIANT varValues[1];
        varValues[0].vt = VT_R4;
        varValues[0].fltVal = 0.95f;

        props->Write( 1, options, varValues );
        }, false ) );

    // Inform the user that a screenshot has been taken
    Engine::GAPI->PrintMessageTimed( INT2( 30, 30 ), "Screenshot taken: " + name );
}

namespace UI::zFont {
    void AppendGlyphs(
        std::vector<ExVertexStruct>& vertices,
        std::string_view str,
        float x, float y,
        const ::zFont* font,
        zColor fontColor, float scale = 1.0f, zCCamera* camera = nullptr ) {

        const float SpaceBetweenChars = 1.0f * scale;

        float xpos = x, ypos = y;

        float farZ;
        if ( camera ) farZ = camera->GetNearPlane() + 1.0f;
        else                       farZ = 1.0f;

        // Append (don't overwrite what the caller already has) and only emit quads for visible glyphs:
        // spaces and newlines used to leave six zeroed/stale vertices behind, and '\n' even drew its glyph.
        vertices.reserve( vertices.size() + str.size() * 6 );
        for ( size_t i = 0; i < str.size(); ++i ) {
            const unsigned char& c = str[i];

            auto topLeft = font->fontuv1[c];
            auto botRight = font->fontuv2[c];
            auto widthPx = static_cast<float>( font->width[c] ) * scale;

            const float widthf = static_cast<float>( widthPx );
            const float heightf = static_cast<float>( font->height ) * scale;

            const float minx = static_cast<float>( xpos );
            const float miny = static_cast<float>( ypos );

            // prepare for next glyph
            if ( c == '\n' ) { ypos += heightf; xpos = x; continue; } else if ( c == ' ' ) { xpos += widthPx; continue; } else { xpos += widthPx + SpaceBetweenChars; }

            const size_t baseIdx = vertices.size();
            vertices.resize( baseIdx + 6 );
            ExVertexStruct* vertex = &vertices[baseIdx];

            const float maxx = (minx + widthf);
            const float maxy = (miny + heightf);

            const float minu = topLeft.pos.x;
            const float maxu = botRight.pos.x;
            const float minv = topLeft.pos.y;
            const float maxv = botRight.pos.y;

            for ( size_t j = 0; j < 6; j++ ) {
                vertex[j].Normal = { 1, 0, 0 };
                vertex[j].TexCoord2 = { 0, 1 };
                vertex[j].Position.z = farZ;
                vertex[j].Color = fontColor.dword;
            }

            vertex[0].Position.x = minx;
            vertex[0].Position.y = miny;
            vertex[0].TexCoord.x = minu;
            vertex[0].TexCoord.y = minv;

            vertex[1].Position.x = maxx;
            vertex[1].Position.y = miny;
            vertex[1].TexCoord.x = maxu;
            vertex[1].TexCoord.y = minv;

            vertex[2].Position.x = maxx;
            vertex[2].Position.y = maxy;
            vertex[2].TexCoord.x = maxu;
            vertex[2].TexCoord.y = maxv;

            vertex[3].Position.x = maxx;
            vertex[3].Position.y = maxy;
            vertex[3].TexCoord.x = maxu;
            vertex[3].TexCoord.y = maxv;

            vertex[4].Position.x = minx;
            vertex[4].Position.y = maxy;
            vertex[4].TexCoord.x = minu;
            vertex[4].TexCoord.y = maxv;

            vertex[5].Position.x = minx;
            vertex[5].Position.y = miny;
            vertex[5].TexCoord.x = minu;
            vertex[5].TexCoord.y = minv;
        }
    }
}


void D3D11GraphicsEngine::DrawString( std::string_view str, float x, float y, const zFont* font, zColor& fontColor ) {
    if ( !font ) return;
    if ( !font->tex ) return;

    //
    // Glyphen anordnen und in den vertices Vector packen
    // Ggf. Sonderzeichen am Ende entfernen.
    // 
    size_t maxLen = str.size();
    while ( maxLen > 0 && str[maxLen - 1] == '/' ) {
        --maxLen;
    }
    if ( !maxLen ) return;
    str = str.substr(0, maxLen);

    float UIScale = UIRenderer2D::ComputeFontScale( *this );

    constexpr float FONT_CACHE_PRIO = -1;
    zCTexture* tx = font->tex;

    if ( tx->CacheIn( FONT_CACHE_PRIO ) != zRES_CACHED_IN ) {
        return;
    }
    

    //
    // Set alpha blending
    //
    DWORD_PTR zrenderer = *reinterpret_cast<DWORD_PTR*>(GothicMemoryLocations::GlobalObjects::zRenderer);
    reinterpret_cast<void( __thiscall* )(DWORD_PTR, int, int)>(GothicMemoryLocations::zCRndD3D::XD3D_SetRenderState)(zrenderer, 27, 1); // D3DRENDERSTATE_ALPHABLENDENABLE
    reinterpret_cast<void( __thiscall* )(DWORD_PTR, int, int)>(GothicMemoryLocations::zCRndD3D::XD3D_SetRenderState)(zrenderer, 15, 0); // D3DRENDERSTATE_ALPHATESTENABLE
    reinterpret_cast<void( __thiscall* )(DWORD_PTR, int, int)>(GothicMemoryLocations::zCRndD3D::XD3D_SetRenderState)(zrenderer, 19, 5); // D3DRENDERSTATE_SRCBLEND
    reinterpret_cast<void( __thiscall* )(DWORD_PTR, int, int)>(GothicMemoryLocations::zCRndD3D::XD3D_SetRenderState)(zrenderer, 20, 6); // D3DRENDERSTATE_DESTBLEND

    Engine::GAPI->GetRendererState().DepthState.DepthWriteEnabled = false;
    Engine::GAPI->GetRendererState().DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_ALWAYS;
    Engine::GAPI->GetRendererState().DepthState.SetDirty();

    UpdateRenderStates();

    //
    // Setup Shaders
    //

    SetActiveVertexShader( VShaderID::VS_TransformedEx );
    SetActivePixelShader( PShaderID::PS_FixedFunctionPipe );

    GothicGraphicsState& graphicState = Engine::GAPI->GetRendererState().GraphicsState;
    FixedFunctionStage::EColorOp copyColorOp = graphicState.FF_Stages[0].ColorOp;
    FixedFunctionStage::EColorOp copyColorOp2 = graphicState.FF_Stages[1].ColorOp;
    FixedFunctionStage::ETextureArg copyColorArg1 = graphicState.FF_Stages[0].ColorArg1;
    FixedFunctionStage::ETextureArg copyColorArg2 = graphicState.FF_Stages[0].ColorArg2;
    graphicState.FF_Stages[0].ColorOp = FixedFunctionStage::EColorOp::CO_MODULATE;
    graphicState.FF_Stages[1].ColorOp = FixedFunctionStage::EColorOp::CO_DISABLE;
    graphicState.FF_Stages[0].ColorArg1 = FixedFunctionStage::ETextureArg::TA_TEXTURE;
    graphicState.FF_Stages[0].ColorArg2 = FixedFunctionStage::ETextureArg::TA_DIFFUSE;

    // Bind the FF-Info to the first PS slot
    ActivePS->UpdateBuffer("FFPipelineConstantBuffer", &graphicState, sizeof(graphicState));

    BindActiveVertexShader();
    BindActivePixelShader();

    // Set vertex type
    D3D11PipelineStateCache::SetPrimitiveTopology( GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    BindViewportInformation( VShaderID::VS_TransformedEx, 0 );

    //
    // Convert the characters to verticies which mask the Font-Texture alias
    //

    static std::vector<ExVertexStruct> vertices;
    vertices.clear();

    UI::zFont::AppendGlyphs( vertices, str, x, y, font, fontColor, UIScale, zCCamera::GetCamera() );

    // Bind the texture.
    tx->Bind( 0 );

    //
    // Populate TempVertexBuffer
    //
    EnsureTempVertexBufferSize( TempVertexBuffer, sizeof( ExVertexStruct ) * vertices.size() );
    TempVertexBuffer->UpdateBuffer(vertices.data(), sizeof( ExVertexStruct ) * vertices.size() );

    //
    // Draw the verticies
    //
    DrawVertexBuffer( TempVertexBuffer.get(), vertices.size(), sizeof( ExVertexStruct ) );

    graphicState.FF_Stages[0].ColorOp = copyColorOp;
    graphicState.FF_Stages[1].ColorOp = copyColorOp2;
    graphicState.FF_Stages[0].ColorArg1 = copyColorArg1;
    graphicState.FF_Stages[0].ColorArg2 = copyColorArg2;
}

void D3D11GraphicsEngine::StorePrevViewProjMatrix() {
    // Store UNJITTERED view-projection matrix for motion vectors
    // This is crucial: both current and previous ViewProj must be unjittered
    // for correct velocity calculation
    if ( PfxRenderer && PfxRenderer->GetTAAEffect() ) {
        m_PrevViewProjMatrix = PfxRenderer->GetTAAEffect()->GetUnjitteredViewProj();
    } else {
        // Fallback if TAA is not active
        XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
        auto projF = Engine::GAPI->GetProjectionMatrix();
        // Remove any jitter that might be in the projection
        projF._13 = 0;
        projF._23 = 0;
        XMMATRIX viewProj = XMMatrixMultiply( XMLoadFloat4x4( &projF ), view );
        XMStoreFloat4x4( &m_PrevViewProjMatrix, viewProj );
    }
}

void D3D11GraphicsEngine::StoreVobPreviousTransforms() {
    if ( !zCCamera::GetCamera() ) {
        return; // only do this if we actually are in-game
    }

    // Store transforms for static vobs
    for ( VobInfo* vob : RenderedVobs ) {
        vob->StorePreviousTransform();
    }

    // Store transforms for skeletal meshes
    static std::vector<XMFLOAT4X4> transforms;
    for ( SkeletalVobInfo* skelVob : Engine::GAPI->GetAnimatedSkeletalMeshVobs() ) {
        zCModel* model = static_cast<zCModel*>(skelVob->Vob->GetVisual());
        if ( model ) {
            // Store world matrix with scale (same as in DrawSkeletalMeshVob)
            XMStoreFloat4x4( &skelVob->PrevWorldMatrix, SnowTracks::SkeletalWorld( skelVob, model ) );

            transforms.clear();
            model->GetBoneTransforms( &transforms );
            skelVob->StorePreviousTransforms( transforms );
        }
    }
    
    for (auto dynVob : Engine::GAPI->GetDynamicallyAddedVobs()) {
        dynVob->StorePreviousTransform();
    }
    
}

