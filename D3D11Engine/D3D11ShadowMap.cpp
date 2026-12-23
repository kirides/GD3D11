#include "D3D11ShadowMap.h"
#include "EngineLifetime.h"
#include "PointShadow/LegacyCubeTechnique.h"
#include "PointShadow/PointShadowCasters.h"
#include "PointShadow/PointShadowBatch.h"
#include "PointShadow/TiledCubeArrayTechnique.h"
#include <algorithm>
#include <cmath>
#include <DirectXMath.h>

// TODO: Remove circular dependencies
#include "D3D11Effect.h"
#include "D3D11GShader.h"
#include "D3D11PfxRenderer.h"
#include "D3D11ShaderManager.h"
#include "D3D11GraphicsEngine.h"
#include "LightingResourceLog.h"
#include "D3D11PipelineStateCache.h"
#include "zCCamera.h"
#include "zCVob.h"
#include "oCGame.h"
#include "GMesh.h"
#include "zCVobLight.h"
#include "zCBspTree.h"
#include "StaticLightFarField.h"
#include "SnowTracks.h"
#include "FogZones.h"
// ^---------------------------------

using namespace DirectX;

extern bool FeatureLevel10Compatibility;

const float NUM_FRAME_SHADOW_UPDATES = 2;  // Fraction of lights to update per frame
const int NUM_MIN_FRAME_SHADOW_UPDATES = 4;  // Minimum lights to update per frame
const int MAX_IMPORTANT_LIGHT_UPDATES = 1;

void CalculateTemporalInterpolatedPosition(
    const XMVECTOR currentDir,
    XMVECTOR& previousDir,
    XMVECTOR& outDir,
    float frequency ) {
    // Calculate interpolation factor based on SmoothShadowFrequency
        // Higher frequency = faster updates = less smoothing
        // Lower frequency = slower updates = more smoothing (less flickering)
        // The frequency is inverted to get a blend factor: lower frequency = more blending

    // Blend factor: at frequency 500 (default), we want moderate smoothing
    // At frequency 100, we want heavy smoothing (slow updates)
    // At frequency 2000+, we want minimal smoothing (fast updates)
    // Using an exponential-ish curve for better control
    const float blendFactor = std::clamp( frequency / 10000.0f, 0.001f, 0.5f );

    // Smoothly interpolate from previous direction to current direction
    // This creates gradual shadow movement instead of discrete jumps
    XMVECTOR dir = XMVectorLerp( previousDir, currentDir, blendFactor );
    dir = XMVector3Normalize( dir );

    // Update the stored previous direction for next frame
    previousDir = dir;

    // Additionally apply quantization for sub-texel stability
    // This snaps the direction to discrete steps to prevent micro-flickering
    XMVECTOR scale = XMVectorReplicate( frequency );
    dir = XMVectorMultiply( dir, scale );
    dir = XMVectorRound( dir );
    dir = XMVectorDivide( dir, scale );
    outDir = XMVector3Normalize( dir );
}

/// <summary>
/// Aligned to Bounding Sphere
/// </summary>
static void CalculateCascadeMatrices(
    CameraReplacement& outCR,
    const Frustum& playerFrustum,
    const std::vector<float>& splits,
    size_t cascadeIdx,
    size_t numCascades,
    float farPlane,
    FXMVECTOR lightPosOrig,
    FXMVECTOR lookAtOrig,
    FXMVECTOR upDirOrig,
    GXMVECTOR shadowCameraPosFallback,
    UINT shadowMapSize )
{
    XMVECTOR lightDir = XMVector3Normalize( XMVectorSubtract( lookAtOrig, lightPosOrig ) );

    XMVECTOR upDir = upDirOrig;
    if ( std::abs( XMVectorGetX( XMVector3Dot( lightDir, upDir ) ) ) > 0.999f ) {
        upDir = XMVectorSet( 0.0f, 0.0f, 1.0f, 0.0f );
    }

    XMVECTOR frustumCenter;

    float splitNear = splits[cascadeIdx];
    float splitFar = splits[cascadeIdx + 1];

    if ( !playerFrustum.IsValid() || !playerFrustum.SupportsCulling() ) {
        Logging::Err( "ShadowMap: Invalid Player Frustum!" );
    }

    auto corners = playerFrustum.GetSliceCorners( splitNear, splitFar );

    // Calculate the OPTIMAL center of the frustum slice for a minimal bounding sphere
    XMVECTOR nearCenter = XMVectorZero();
    for ( int i = 0; i < 4; ++i ) nearCenter = XMVectorAdd( nearCenter, XMLoadFloat3( &corners[i] ) );
    nearCenter = XMVectorScale( nearCenter, 0.25f );

    XMVECTOR farCenter = XMVectorZero();
    for ( int i = 4; i < 8; ++i ) farCenter = XMVectorAdd( farCenter, XMLoadFloat3( &corners[i] ) );
    farCenter = XMVectorScale( farCenter, 0.25f );

    XMVECTOR viewDir = XMVector3Normalize( XMVectorSubtract( farCenter, nearCenter ) );
    float L = XMVectorGetX( XMVector3Length( XMVectorSubtract( farCenter, nearCenter ) ) );

    float nearRadiusSq = XMVectorGetX( XMVector3LengthSq( XMVectorSubtract( XMLoadFloat3( &corners[0] ), nearCenter ) ) );
    float farRadiusSq = XMVectorGetX( XMVector3LengthSq( XMVectorSubtract( XMLoadFloat3( &corners[4] ), farCenter ) ) );

    // Slide the center along the view axis to the exact point where Near and Far distances equal out
    float optimalX = (L * L + farRadiusSq - nearRadiusSq) / (2.0f * L);
    optimalX = std::clamp( optimalX, 0.0f, L );

    frustumCenter = XMVectorAdd( nearCenter, XMVectorScale( viewDir, optimalX ) );

    // Calculate the true bounding sphere radius covering all corners
    float invariantRadius = 0.0f;
    for ( int i = 0; i < 8; ++i ) {
        XMVECTOR corner = XMLoadFloat3( &corners[i] );
        XMVECTOR distVec = XMVector3Length( XMVectorSubtract( corner, frustumCenter ) );
        invariantRadius = std::max( invariantRadius, XMVectorGetX( distVec ) );
    }

    // Round the radius to fixed increments to prevent floating-point micro-scaling
    // which can happen due to slight FOV/Aspect ratio rounding.
    invariantRadius = std::ceil( invariantRadius * 16.0f ) / 16.0f;
    float radius = invariantRadius;

    float cascadeSize = invariantRadius * 2.0f;

    float texelSize = cascadeSize / static_cast<float>(shadowMapSize);

    // Establish a GLOBAL, unmoving light-space grid by using the World Origin (0,0,0)
    // By anchoring to XMVectorZero(), the grid never shifts as the player moves.
    XMMATRIX tempLightView = XMMatrixLookToLH( XMVectorZero(), lightDir, upDir );

    // Transform the moving frustum center into this global light-space grid
    XMVECTOR centerLS = XMVector3TransformCoord( frustumCenter, tempLightView );

    // Snap the X and Y coordinates to the exact size of a shadow texel.
    float snappedX = std::floor( XMVectorGetX( centerLS ) / texelSize ) * texelSize;
    float snappedY = std::floor( XMVectorGetY( centerLS ) / texelSize ) * texelSize;
    float centerZ = XMVectorGetZ( centerLS );

    XMVECTOR snappedCenterLS = XMVectorSet( snappedX, snappedY, centerZ, 1.0f );

    // Transform the snapped center back into world-space
    XMMATRIX tempLightViewInv = XMMatrixInverse( nullptr, tempLightView );
    XMVECTOR snappedCenterWorld = XMVector3TransformCoord( snappedCenterLS, tempLightViewInv );

    // -----------------------------------------------------------

    // Build the final light view matrix looking at the snapped center
    float pullBackDistance = std::max( 10000.0f, radius * 2.0f );
    XMVECTOR lightPos = XMVectorSubtract( snappedCenterWorld, XMVectorScale( lightDir, pullBackDistance ) );
    XMMATRIX lightView = XMMatrixLookToLH( lightPos, lightDir, upDir );

    // Z-Bounds (Clipping against Scene to prevent overdraw)

    // Find the exact Light-Space Z-bounds of the frustum slice
    float minLightZ = FLT_MAX;
    float maxLightZ = -FLT_MAX;
    for ( const auto& corner : corners ) {
        XMVECTOR vLS = XMVector3TransformCoord( XMLoadFloat3( &corner ), lightView );
        float z = XMVectorGetZ( vLS );
        minLightZ = std::min( minLightZ, z );
        maxLightZ = std::max( maxLightZ, z );
    }

    // --- Dynamic Pullback Calculation ---
    // Calculate how directly overhead the light is. 
    // 1.0 = straight down (noon), 0.0 = completely horizontal (horizon)
    float lightDotUp = std::abs( XMVectorGetX( XMVector3Dot( lightDir, upDirOrig ) ) );
    lightDotUp = std::max( lightDotUp, 0.05f ); // Prevent division by zero near the horizon

    // Assuming a max shadow caster height of ~6000 units (60 meters) above the frustum.
    // The shallower the angle, the longer the shadow, so we increase the pullback.
    float dynamicPullback = 4000.0f / lightDotUp;

    // Clamp to sensible extremes:
    // Min ~2000 units (high noon, just enough for tall objects directly overhead)
    // Max ~15000 units (sunset, catching long shadows from distant mountains)
    dynamicPullback = std::clamp( dynamicPullback, 2000.0f, 15000.0f );

    float orthoNear = std::max( 1.0f, minLightZ - dynamicPullback );
    float orthoFar = maxLightZ + 5000.0f;

    // --- Scene Bounds Optimization ---
    if ( auto worldInfo = Engine::GAPI->GetLoadedWorldInfo() ) {
        if ( auto bspTree = worldInfo->BspTree ) {
            zTBBox3D sceneBox = bspTree->GetRootNode()->BBox3D;
            std::array<XMFLOAT3, 8> sceneCorners = {
                XMFLOAT3( sceneBox.Min.x, sceneBox.Min.y, sceneBox.Min.z ), XMFLOAT3( sceneBox.Max.x, sceneBox.Min.y, sceneBox.Min.z ),
                XMFLOAT3( sceneBox.Min.x, sceneBox.Max.y, sceneBox.Min.z ), XMFLOAT3( sceneBox.Max.x, sceneBox.Max.y, sceneBox.Min.z ),
                XMFLOAT3( sceneBox.Min.x, sceneBox.Min.y, sceneBox.Max.z ), XMFLOAT3( sceneBox.Max.x, sceneBox.Min.y, sceneBox.Max.z ),
                XMFLOAT3( sceneBox.Min.x, sceneBox.Max.y, sceneBox.Max.z ), XMFLOAT3( sceneBox.Max.x, sceneBox.Max.y, sceneBox.Max.z )
            };

            float sceneMinZ = FLT_MAX;
            float sceneMaxZ = -FLT_MAX;
            for ( const auto& corner : sceneCorners ) {
                XMVECTOR vLS = XMVector3TransformCoord( XMLoadFloat3( &corner ), lightView );
                float z = XMVectorGetZ( vLS );
                sceneMinZ = std::min( sceneMinZ, z );
                sceneMaxZ = std::max( sceneMaxZ, z );
            }

            // Pushes the near plane further back if the scene geometry requires it
            orthoNear = std::min( orthoNear, sceneMinZ - 100.0f );

            // Tighten Far Plane so we don't shoot miles past the level boundaries when looking down
            orthoFar = std::min( orthoFar, sceneMaxZ + 500.0f );
        }
    }

    const XMMATRIX crProjRepl = XMMatrixTranspose( XMMatrixOrthographicLH( 
        cascadeSize, cascadeSize, orthoNear, orthoFar ) );

    XMStoreFloat4x4( &outCR.ViewReplacement, XMMatrixTranspose( lightView ) );
    XMStoreFloat4x4( &outCR.ProjectionReplacement, crProjRepl );
    XMStoreFloat3( &outCR.PositionReplacement, lightPos );

    XMVECTOR lookAt = XMVectorAdd( lightPos, lightDir );
    XMStoreFloat3( &outCR.LookAtReplacement, lookAt );

    float cullingMargin = texelSize * 2.0f;
    outCR.frustum.BuildOrthographic( lightView,
        cascadeSize + cullingMargin,
        cascadeSize + cullingMargin,
        orthoNear,
        orthoFar,
        Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.ShadowCascades.ExtendBack,
        Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.ShadowCascades.ExtendFront,
        Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.ShadowCascades.ExtendSide );
}

D3D11ShadowMap::D3D11ShadowMap() {
    
}

D3D11ShadowMap::~D3D11ShadowMap() {}

bool D3D11ShadowMap::ShouldUseAtlas() const {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    // FL10 always needs atlas fallback. On FL11+, this can be toggled at runtime.
    return FeatureLevel10Compatibility || settings.DebugSettings.FeatureSet.UseShadowAtlas;
}

void D3D11ShadowMap::RecreateShadowSampler() {
    if ( !m_device ) return;

    // Create sampler
    D3D11_SAMPLER_DESC samplerDesc = {};
    samplerDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
    // Atlas path uses CLAMP to prevent seam bleeding at cascade boundaries (it also
    // insets sampling by half a texel per sub-rect).
    // Texture array path uses BORDER with a white (1.0 = far) border: each cascade is its
    // own slice with its own [0,1], so PCF/PCSS taps that spill past a cascade edge read
    // the border depth of 1.0 and compare as "lit" instead of WRAPping to the opposite
    // side of the slice (which fabricated shadow and produced dark bars between cascades).
    auto addressMode = m_useAtlas ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_BORDER;
    samplerDesc.AddressU = addressMode;
    samplerDesc.AddressV = addressMode;
    samplerDesc.AddressW = addressMode;
    samplerDesc.MipLODBias = 0;
    samplerDesc.MaxAnisotropy = 1;
    samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
    samplerDesc.BorderColor[0] = 1.0f;
    samplerDesc.BorderColor[1] = 1.0f;
    samplerDesc.BorderColor[2] = 1.0f;
    samplerDesc.BorderColor[3] = 1.0f;
    samplerDesc.MinLOD = -FLT_MAX;
    samplerDesc.MaxLOD = FLT_MAX;

    m_shadowmapSampler.Reset();
    HRESULT hr = m_device->CreateSamplerState( &samplerDesc, m_shadowmapSampler.GetAddressOf() );
    // Without it every SampleCmp in the lit passes falls back to sampler 0 - or nothing at all.
    LightingLog::Check( hr, m_shadowmapSampler.Get(), std::format(
        "Shadow comparison sampler ({} addressing)", m_useAtlas ? "CLAMP" : "BORDER" ) );
    SetDebugName( m_shadowmapSampler.Get(), "ShadowmapSamplerState" );
}

int D3D11ShadowMap::AtlasCascade0Size( int requestedSize, UINT numCascades ) {
    // Multi-cascade atlases pack every cascade into ONE texture of (2*S) x (1.5*S), so an
    // "8192" setting would mean a 16384x12288 surface. Cap the per-cascade size instead.
    const int cap = ( numCascades <= 1 ) ? ( FeatureLevel10Compatibility ? 8192 : 16384 ) : MAX_ATLAS_CASCADE_SIZE;
    return std::min<int>( std::max<int>( requestedSize, 512 ), cap );
}

void D3D11ShadowMap::EnsureShadowMapBackend( int size ) {
    if ( !m_device ) return;

    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    const UINT numCascades = static_cast<UINT>( std::clamp<int>( settings.NumShadowCascades, 1, std::min(4, MAX_CSM_CASCADES) ) );

    bool desiredUseAtlas = ShouldUseAtlas();
    int clampedSize = std::min<int>( std::max<int>( size, 512 ), (FeatureLevel10Compatibility ? 8192 : 16384) );

    if ( desiredUseAtlas != m_useAtlas ) {
        // Switch backend at runtime.
        m_useAtlas = desiredUseAtlas;
        if ( m_useAtlas ) {
            m_cascadedShadowMap.reset();
        } else {
            m_shadowAtlas.reset();
        }

        // Sampler addressing depends on atlas/array path.
        RecreateShadowSampler();

        // SHADOW_ATLAS is a compile-time shader macro; reload relevant shaders when mode flips.
        auto* graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>( Engine::GraphicsEngine );
        if ( graphicsEngine ) {
            graphicsEngine->ReloadShaders( ShaderCategory::LightsAndShadows );
        }
    }

    // Both backends no-op when size and cascade count already match, so this is safe to poll.
    if ( m_useAtlas ) {
        const int atlasCascade0Size = AtlasCascade0Size( clampedSize, numCascades );
        if ( atlasCascade0Size < clampedSize && m_lastLoggedAtlasCap != clampedSize ) {
            m_lastLoggedAtlasCap = clampedSize;
            Logging::Inf( "ShadowAtlas: requested {} capped to {} per cascade ({} cascades share one texture)",
                clampedSize, atlasCascade0Size, numCascades );
        }
        if ( !m_shadowAtlas ) {
            m_shadowAtlas = std::make_unique<D3D11ShadowAtlas>();
        }
        // Kept on failure rather than dropped: this is polled every frame, and re-attempting a
        // multi-megabyte allocation per frame is worse than going without. The parts that failed
        // already named themselves - this only says what the frame loses.
        const HRESULT atlasHr = m_shadowAtlas->Init( m_device, atlasCascade0Size, numCascades );
        static bool s_atlasReported = false;
        if ( FAILED( atlasHr ) ) {
            if ( !s_atlasReported ) {
                s_atlasReported = true;
                LightingLog::Degraded( "shadow atlas", "the sun casts no shadows" );
            }
        } else {
            s_atlasReported = false;
        }
    } else {
        if ( !m_cascadedShadowMap ) {
            m_cascadedShadowMap = std::make_unique<D3D11CascadedShadowMapBuffer>();
        }
        const HRESULT csmHr = m_cascadedShadowMap->Init( m_device, clampedSize, numCascades );
        static bool s_csmReported = false;
        if ( FAILED( csmHr ) ) {
            if ( !s_csmReported ) {
                s_csmReported = true;
                LightingLog::Degraded( "cascaded shadow map array", "the sun casts no shadows" );
            }
        } else {
            s_csmReported = false;
        }
    }
}

void D3D11ShadowMap::WaitShadowCullingComplete()
{
    ZoneScopedN( "WaitShadowCullingComplete" );
    std::lock_guard<LockableBase( std::mutex )> lock( m_CullingJobsMutex );
    for ( auto& job : m_ShadowCullingJobs ) {
        if ( job.valid() ) {
            job.wait();
        }
    }
    // Nothing reads our vob containers any more (see EngineLifetime's reader gate).
    EngineLifetime::CloseReaders();
}

void D3D11ShadowMap::Init( Microsoft::WRL::ComPtr<ID3D11Device1>& device, Microsoft::WRL::ComPtr<ID3D11DeviceContext1>& context, int size ) {
    m_device = device;
    m_context = context;

    int s = std::min<int>( std::max<int>( size, 512 ), (FeatureLevel10Compatibility ? 8192 : 16384) );

    m_useAtlas = ShouldUseAtlas();
    RecreateShadowSampler();

    // Dummy cube RT used for fallback to satisfy pixel shader runs that expect a RTV bound
    HRESULT dummyHr = S_OK;
    m_dummyCubeRT = std::make_unique<RenderToTextureBuffer>( m_device.Get(), 16, 16, DXGI_FORMAT_ENGINE_DEFAULT, &dummyHr, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 1, 6 );
    LightingLog::Check( dummyHr, m_dummyCubeRT->GetRenderTargetView().Get(), "Point-light dummy cube RTV (16^2 x6)" );

    EnsureShadowMapBackend( s );

    for ( int i = 0; i < MAX_CSM_CASCADES; ++i ) {
        m_RenderQueues[i] = std::make_unique<D3D11RenderQueue>( device.Get(), context.Get() );
    }

    Resize( s );

    if ( !FeatureLevel10Compatibility ) {
        m_TiledDeferred = std::make_unique<D3D11TiledDeferredShading>();
        m_TiledDeferred->Init( device, context );
    } else {
        LightingLog::Degraded( "tiled/clustered lighting (feature level 10)",
            "point lights go through the legacy per-light deferred path" );
    }
}

void D3D11ShadowMap::Resize( int size ) {

    if ( !m_device ) return;

    const int maxSize = (FeatureLevel10Compatibility ? 8192 : 16384);
    const int s = std::min<int>( std::max<int>( size, 512 ), maxSize );
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    const UINT numCascades = static_cast<UINT>( std::clamp<int>( settings.NumShadowCascades, 1, std::min( 4, MAX_CSM_CASCADES ) ) );

    EnsureShadowMapBackend( s );

    m_lastNumCascades = static_cast<int>( numCascades );
    // Fresh depth surfaces hold garbage; the next frame has to fill every cascade before
    // lazy updates may start freezing any of them.
    m_ForceFullCascadeUpdate = true;
}

void D3D11ShadowMap::BindToPixelShader( ID3D11DeviceContext1* context, UINT slot ) {
    if ( m_useAtlas ) {
        if ( m_shadowAtlas ) m_shadowAtlas->BindToPixelShader( context, slot );
    } else {
        if ( m_cascadedShadowMap ) m_cascadedShadowMap->BindToPixelShader( context, slot );
    }
}

void D3D11ShadowMap::BindSampler( ID3D11DeviceContext1* context, UINT slot ) {
    if ( m_shadowmapSampler ) context->PSSetSamplers( slot, 1, m_shadowmapSampler.GetAddressOf() );
}

void D3D11ShadowMap::BindSamplerToCS( ID3D11DeviceContext1* context, UINT slot ) {
    if ( m_shadowmapSampler ) context->CSSetSamplers( slot, 1, m_shadowmapSampler.GetAddressOf() );
}

XRESULT D3D11ShadowMap::PrepareRender()
{
    ZoneScopedN("D3D11ShadowMap::PrepareRender");
    // Check if shadowmap resources need to be recreated due to setting changes
    {
        auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
        // Resolutions are restricted to {512,1024,2048,4096,8192} (see the ImGui combos in ImGuiShim.cpp) — 8192
        // is the hard ceiling for both feature levels now, so there's no FeatureLevel10Compatibility distinction.
        const int desiredSize = std::min<int>( std::max<int>( settings.ShadowMapSize, 512 ), 8192 );
        const int desiredCascades = std::clamp( settings.NumShadowCascades, 1, MAX_CSM_CASCADES );
        // In atlas mode the per-cascade size is capped below ShadowMapSize, so compare against
        // what the atlas would actually allocate - comparing to desiredSize never matched and
        // re-created the whole atlas every frame.
        const int effectiveSize = ShouldUseAtlas()
            ? AtlasCascade0Size( desiredSize, static_cast<UINT>( desiredCascades ) )
            : desiredSize;

        if ( GetSizeX() != effectiveSize
            || m_useAtlas != ShouldUseAtlas()
            || m_lastNumCascades != desiredCascades ) {
            Logging::Inf( "Shadowmap config changed, resizing to {}x{}", desiredSize, desiredSize );
            Resize( desiredSize );
            settings.ShadowMapSize = desiredSize;
        }
    }

    zCCamera* camera = (zCCamera*)oCGame::GetGame()->_zCSession_camera;
    if ( !camera ) {
        return XR_SUCCESS;
    }
    camera->Activate();
    const XMVECTOR cameraPositionXm = Engine::GAPI->GetCameraPositionXM();
    XMFLOAT3 cameraPosition;
    XMStoreFloat3( &cameraPosition, cameraPositionXm );

    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;

    // ********************************
    // Cascade Shadow Map Rendering (Simple Sequential Version)
    // ********************************

    const float nearPlane = std::max( 1.0f, camera->GetNearPlane() );
    // Clamp far plane to avoid extreme shadow distances
    const float baseFarPlane = std::min( camera->GetFarPlane(), 12000.0f ); // ~120 meters, fine with Fog enabled.

    // WorldShadowRangeScale als Multiplikator für die Schattenreichweite
    const float shadowRangeScale = settings.WorldShadowRangeScale;
    const float farPlane = baseFarPlane * std::max( 0.1f, shadowRangeScale );
    int numCascades = settings.NumShadowCascades;
    if ( numCascades > MAX_CSM_CASCADES || numCascades < 1 ) {
        numCascades = std::clamp( numCascades, 1, MAX_CSM_CASCADES );
        settings.NumShadowCascades = numCascades;
    }

    std::vector<float> splits;
    if ( settings.DebugSettings.ShadowCascades.Lambda > 0.0001f
        || settings.DebugSettings.ShadowCascades.Bias > 0.0001f ) {

        splits = ComputeCascadeSplits( nearPlane, farPlane, numCascades,
                                                         settings.DebugSettings.ShadowCascades.Lambda,
                                                         settings.DebugSettings.ShadowCascades.Bias );
    } else {
        splits = ComputeCascadeSplits( nearPlane, farPlane, numCascades, lambdaBiasTable[numCascades].lambda, lambdaBiasTable[numCascades].bias );
    }

    splits[numCascades] = farPlane; // Let the last cascade reach the full far plane

    m_CascadeSplits.clear();
    m_CascadeSplits.insert( m_CascadeSplits.begin(), splits.begin(), splits.end() );

    // Get current light direction from atmosphere.
    // PrepareRender() runs before DrawSky() this frame, so GetAtmosphereCB() would otherwise still hold
    // last frame's values; force a refresh here so AC_LightPos is never stale/zero (matches the D3D12
    // path, see D3D12ShadowMap::ComputeCascadeMatrices). Does not render, just computes atmosphere data.
    Engine::GAPI->GetSky()->RenderSky();

    // The sun by day, the moon at night
    const XMFLOAT3 mainLightDir = Engine::GAPI->GetSky()->GetMainLightDirection();
    XMVECTOR currentDir = XMVector3Normalize( XMLoadFloat3( &mainLightDir ) );

    // *** TEMPORAL SMOOTHING FOR LIGHT DIRECTION ***
    // Use static variables to maintain state across frames for smooth shadow transitions

    static struct alignas(16) {
        XMVECTOR PreviousLightDir;
        XMVECTOR OldPosition;
        XMVECTOR LightDir;
        XMVECTOR Position;
        bool initialized;
    } lastCascadeData = {};

    static struct {
        size_t frameCount;
        std::array<CameraReplacement, MAX_CSM_CASCADES> PreviousCascadeCRs;
    } perFrameCascadeData = {};

    static XMVECTOR s_previousLightDir = currentDir;
    static bool s_lightDirInitialized = false;

    // The sun/moon hand-over and savegame loads jump the direction: snap rather than sweep the shadows across
    if ( s_lightDirInitialized && XMVectorGetX( XMVector3Dot( s_previousLightDir, currentDir ) ) < 0.9995f ) {
        s_previousLightDir = currentDir;
        lastCascadeData.PreviousLightDir = currentDir;
    }

    XMVECTOR dir;

    if ( settings.SmoothShadowCameraUpdate ) {
        // Initialize on first frame
        if ( !s_lightDirInitialized ) {
            s_previousLightDir = currentDir;
            s_lightDirInitialized = true;
        }

        CalculateTemporalInterpolatedPosition(
            currentDir,
            s_previousLightDir,
            dir,
            std::max( 1.0f, settings.SmoothShadowFrequency ) );
    } else {
        dir = currentDir;
        s_previousLightDir = currentDir;
        s_lightDirInitialized = true;
    }

    if ( !lastCascadeData.initialized ) {
        lastCascadeData.PreviousLightDir = currentDir;
        lastCascadeData.initialized = true;
    }

    CalculateTemporalInterpolatedPosition(
        currentDir,
        lastCascadeData.PreviousLightDir,
        lastCascadeData.LightDir,
        500.0f );

    static XMVECTOR oldP = XMVectorZero();
    XMVECTOR WorldShadowCP;
    // Update position
    // Try to update only if the camera went 200 units away from the last position
    // This prevents "shaking" when the player is strafing or moving just a tiny bit
    float len;
    XMStoreFloat( &len, XMVector3LengthSq( oldP - cameraPositionXm ) );
    constexpr float distSq = 64.f * 64.f;
    if ( (len < distSq) ) {
        WorldShadowCP = oldP;
    } else {
        oldP = cameraPositionXm;
        WorldShadowCP = oldP;
    }
    XMStoreFloat3( &m_WorldShadowPos, WorldShadowCP );

    XMStoreFloat( &len, XMVector3LengthSq( lastCascadeData.OldPosition - cameraPositionXm ) );
    // for the last cascade, we snap greater distances to avoid shimmering when moving
    if ( (len < (160.f * 160.f)) ) {
        lastCascadeData.Position = lastCascadeData.OldPosition;
    } else {
        lastCascadeData.OldPosition = cameraPositionXm;
        lastCascadeData.Position = cameraPositionXm;
    }

    // Indoor check
    static zTBspMode lastBspMode = zBSP_MODE_OUTDOOR;

    // Array für alle Cascade-Matrizen
    bool isOutdoor = Engine::GAPI->GetLoadedWorldInfo()->BspTree->GetBspTreeMode() == zBSP_MODE_OUTDOOR;

    const XMVECTOR p = WorldShadowCP + dir * 10000.0f;
    const XMVECTOR lookAt = WorldShadowCP;

    const XMVECTOR lastCascadeP = lastCascadeData.Position + lastCascadeData.LightDir * 10000.0f;
    const XMVECTOR lastCascadeLookAt = lastCascadeData.Position;

    static const XMVECTORF32 c_XM_Up = { { { 0, 1, 0, 0 } } };

    if ( !isOutdoor ) {
        if ( settings.EnableShadows && lastBspMode == zBSP_MODE_OUTDOOR ) {
            // Clear all cascade DSVs
            if ( m_useAtlas && m_shadowAtlas ) {
                // Atlas: single DSV, clear once
                if ( auto dsv = m_shadowAtlas->GetDepthStencilView() ) {
                    m_context->ClearDepthStencilView( dsv, D3D11_CLEAR_DEPTH, 0.0f, 0 );
                }
            } else {
                for ( size_t cascadeIdx = 0; cascadeIdx < MAX_CSM_CASCADES; ++cascadeIdx ) {
                    if ( auto dsv = GetCascadeDSV( static_cast<UINT>( cascadeIdx ) ) ) {
                        m_context->ClearDepthStencilView( dsv, D3D11_CLEAR_DEPTH, 0.0f, 0 );
                    }
                }
            }
            lastBspMode = zBSP_MODE_INDOOR;
        }

        // Setze Default für Indoor
        for ( int i = 0; i < numCascades; ++i ) {
            if ( numCascades > 1 && i == numCascades - 1 ) {
                const auto p = lastCascadeP;
                const auto lookAt = lastCascadeLookAt;

                XMStoreFloat4x4( &m_CascadeCRs[i].ViewReplacement, XMMatrixTranspose( XMMatrixLookAtLH( p, lookAt, c_XM_Up ) ) );
                XMStoreFloat4x4( &m_CascadeCRs[i].ProjectionReplacement, XMMatrixTranspose( XMMatrixOrthographicLH(
                    farPlane, farPlane, 1.0f, 20000.f ) ) );
                XMStoreFloat3( &m_CascadeCRs[i].PositionReplacement, p );
                XMStoreFloat3( &m_CascadeCRs[i].LookAtReplacement, lookAt );
            } else {
                XMStoreFloat4x4( &m_CascadeCRs[i].ViewReplacement, XMMatrixTranspose( XMMatrixLookAtLH( p, lookAt, c_XM_Up ) ) );
                XMStoreFloat4x4( &m_CascadeCRs[i].ProjectionReplacement, XMMatrixTranspose( XMMatrixOrthographicLH(
                    farPlane, farPlane, 1.0f, 20000.f ) ) );
                XMStoreFloat3( &m_CascadeCRs[i].PositionReplacement, p );
                XMStoreFloat3( &m_CascadeCRs[i].LookAtReplacement, lookAt );
            }
        }
    } else {
        lastBspMode = zBSP_MODE_OUTDOOR;

        // Increment frame counter for temporal cascade updates
        perFrameCascadeData.frameCount++;
        // Works on both paths: DrawWorldShadow only clears the rects it is about to redraw, so a
        // frozen cascade keeps the depth it already holds.
        bool lazyCascadeUpdate = settings.DebugSettings.ShadowCascades.LazyCascadeUpdate;

        Frustum playerFrustum = Frustum::AlwaysContainingFrustum();
        if ( auto cam = (zCCamera*)oCGame::GetGame()->_zCSession_camera ) {
            const auto& view = cam->trafoView; // Column-Major, needs Transpose for DxMath
            const auto& proj = cam->trafoProjection; // Row-Major, does not need transpose.
            playerFrustum.BuildPerspective(
                XMMatrixTranspose( XMLoadFloat4x4( &view ) ),
                XMLoadFloat4x4( &proj )
            );
        }

        for ( int cascadeIdx = 0; cascadeIdx < numCascades; ++cascadeIdx ) {
            // pre-calculate all cascade matrices, to be able to frustum-cull anything that is not in this or the next cascade.

            bool isLastCascade = (numCascades > 1 && cascadeIdx == numCascades - 1);

            bool shouldUpdateCascade = true;
            // A cascade holding a per-frame-deformed caster (spinning windmill sails and friends) must never
            // be frozen - see NoteCascadeAnimatedCasters.
            if ( lazyCascadeUpdate && !m_ForceFullCascadeUpdate && !m_CascadeHasAnimatedCaster[cascadeIdx] ) {
                if ( cascadeIdx == 2 ) {
                    // pre-last cascade updates every 2nd frame which is 30 FPS = 15 updates per second
                    shouldUpdateCascade = (perFrameCascadeData.frameCount % 5) == 0;
                } else if ( cascadeIdx == MAX_CSM_CASCADES-1 ) {
                    // final cascade updates every 3rd frame which is 30 FPS = 10 updates per second
                    // it covers the whole world, so this can help improve avg fps.
                    shouldUpdateCascade = (perFrameCascadeData.frameCount % 10) == 0;
                }
            } 
            m_ShouldUpdateCascade[cascadeIdx] = shouldUpdateCascade;

            if ( shouldUpdateCascade || !m_CascadeCRs[cascadeIdx].frustum.IsValid()) {
                CalculateCascadeMatrices(
                    m_CascadeCRs[cascadeIdx],
                    playerFrustum,
                    splits,
                    cascadeIdx,
                    numCascades,
                    farPlane,
                    isLastCascade ? lastCascadeP : p,
                    isLastCascade ? lastCascadeLookAt : lookAt,
                    c_XM_Up,
                    isLastCascade ? lastCascadeData.Position : WorldShadowCP,
                    GetCascadePixelSize( cascadeIdx ) );
            }
        }
        m_ForceFullCascadeUpdate = false;
    }

    if ( settings.ThreadedShadowCulling ) {
        std::lock_guard<LockableBase( std::mutex )> lock( m_CullingJobsMutex );
        m_ShadowCullingJobs.clear();

        for ( size_t i = 0; i < static_cast<size_t>(numCascades); i++ ) {
            m_RenderQueues[i]->Reset();
            if ( !m_ShouldUpdateCascade[i] ) {
                continue; // Skip culling for this cascade if we're not updating it this frame
            }

            m_ShadowCullingJobs.push_back( Engine::WorkerThreadPool->enqueue( []( const std::stop_token& token, D3D11ShadowMap* _this, size_t idx ) {
                if ( token.stop_requested() ) {
                    return;
                }
                ZoneScoped;
                ZoneNameF( "Shadow Cascade %zu", idx );
                const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
                
                const float shadowDistance = 8000 + (12000.0f * std::max( 0.1f, rs.WorldShadowRangeScale ));
                
                RndCullContext ctx;
                ctx.queue = _this->m_RenderQueues[idx].get();
                ctx.frustum = _this->m_CascadeCRs[idx].frustum;
                ctx.cameraPosition = _this->m_WorldShadowPos;
                ctx.stage = RenderStage::STAGE_DRAW_SHADOWS;
                ctx.drawDistances.OutdoorVobs = std::max(20000.0f, shadowDistance);
                ctx.drawDistances.OutdoorVobsSmall = std::max(20000.0f, shadowDistance);
                ctx.drawDistances.IndoorVobs = std::max(20000.0f, shadowDistance);
                ctx.drawDistances.VisualFX = 0.0f;
                ctx.drawDistancesSq.OutdoorVobs = ctx.drawDistances.OutdoorVobs * ctx.drawDistances.OutdoorVobs;
                ctx.drawDistancesSq.OutdoorVobsSmall = ctx.drawDistances.OutdoorVobsSmall * ctx.drawDistances.OutdoorVobsSmall;
                ctx.drawDistancesSq.IndoorVobs = ctx.drawDistances.IndoorVobs * ctx.drawDistances.IndoorVobs;
                ctx.drawDistancesSq.VisualFX = 0.0f;

                ctx.drawFlags.DrawVOBs = rs.DrawVOBs;
                ctx.drawFlags.DrawMobs = rs.DrawMobs;
                ctx.drawFlags.EnableDynamicLighting = rs.EnableDynamicLighting;
                ctx.drawFlags.EnableOcclusionCulling = false; // shadows do not use the players view frustum for culling, so occlusion culling would be inaccurate and cause popping.
                ctx.drawFlags.CullVobs = rs.DebugSettings.Culling.CullVobs;
                ctx.drawFlags.CollectIndoorVobs = false;
                ctx.drawFlags.CollectMobs = false;
                ctx.drawFlags.CollectLights = false;

                Engine::GAPI->CollectVisibleVobs( ctx );

            }, this, i ).future );
        }
        // The jobs walk the BSP leaf lists and the wrappers on them until WaitShadowCullingComplete: every
        // engine death and container change waits for them from here on (EngineLifetime's reader gate).
        if ( !m_ShadowCullingJobs.empty() ) EngineLifetime::OpenReaders();
        
        return XR_SUCCESS;
    }

    // Build a conservative culling volume that covers all cascades rendered this frame.
    Frustum frustum = Frustum::AlwaysContainingFrustum();
    if ( isOutdoor && numCascades > 0 ) {
        int lastUpdatedCascade = 0;
        for ( int cascadeIdx = 0; cascadeIdx < numCascades; ++cascadeIdx ) {
            if ( m_ShouldUpdateCascade[cascadeIdx] ) {
                lastUpdatedCascade = cascadeIdx;
            }
        }

        std::array<XMFLOAT3, MAX_CSM_CASCADES * 8> combinedCorners = {};
        size_t combinedCornerCount = 0;

        static constexpr XMFLOAT3 ndcCorners[8] = {
            XMFLOAT3( -1.0f, -1.0f, 0.0f ), XMFLOAT3( 1.0f, -1.0f, 0.0f ),
            XMFLOAT3( -1.0f, 1.0f, 0.0f ),  XMFLOAT3( 1.0f, 1.0f, 0.0f ),
            XMFLOAT3( -1.0f, -1.0f, 1.0f ), XMFLOAT3( 1.0f, -1.0f, 1.0f ),
            XMFLOAT3( -1.0f, 1.0f, 1.0f ),  XMFLOAT3( 1.0f, 1.0f, 1.0f )
        };

        for ( int cascadeIdx = 0; cascadeIdx <= lastUpdatedCascade; ++cascadeIdx ) {
            if ( !m_CascadeCRs[cascadeIdx].frustum.IsValid() ) {
                continue;
            }

            const XMMATRIX view = XMMatrixTranspose( XMLoadFloat4x4( &m_CascadeCRs[cascadeIdx].ViewReplacement ) );
            const XMMATRIX proj = XMMatrixTranspose( XMLoadFloat4x4( &m_CascadeCRs[cascadeIdx].ProjectionReplacement ) );
            const XMMATRIX invViewProj = XMMatrixInverse( nullptr, XMMatrixMultiply( view, proj ) );

            for ( const XMFLOAT3& ndcCorner : ndcCorners ) {
                XMVECTOR worldCorner = XMVector3TransformCoord( XMLoadFloat3( &ndcCorner ), invViewProj );
                XMStoreFloat3( &combinedCorners[combinedCornerCount++], worldCorner );
            }
        }

        if ( combinedCornerCount > 0 ) {
            BoundingSphere combinedSphere;
            BoundingSphere::CreateFromPoints(
                combinedSphere,
                combinedCornerCount,
                combinedCorners.data(),
                sizeof( XMFLOAT3 ) );
            // Keep this conservative because shadow caster expansion can exceed strict cascade bounds.
            combinedSphere.Radius *= 1.2f;
            frustum.BuildCubemapFace( XMLoadFloat3( &combinedSphere.Center ), combinedSphere.Radius, 0 );
        }
    }

    static std::vector<VobInfo*> potentialCasters;
    static std::vector<VobLightInfo*> _1;
    static std::vector<SkeletalVobInfo*> _2;
    potentialCasters.reserve(1024);
    potentialCasters.clear();

    {
        RndCullContext ctx;
        LegacyRenderQueueProxy q(potentialCasters, _1, _2);

        const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
        const float shadowDistance = 8000 + (12000.0f * std::max( 0.1f, rs.WorldShadowRangeScale ));

        ctx.queue = &q;
        ctx.frustum = frustum;
        ctx.cameraPosition = m_WorldShadowPos;
        ctx.stage = RenderStage::STAGE_DRAW_SHADOWS;
        ctx.drawDistances.OutdoorVobs = std::max(20000.0f, shadowDistance);
        ctx.drawDistances.OutdoorVobsSmall = std::max(20000.0f, shadowDistance);
        ctx.drawDistances.IndoorVobs = std::max(20000.0f, shadowDistance);
        ctx.drawDistances.VisualFX = 0.0f;
        ctx.drawDistancesSq.OutdoorVobs = ctx.drawDistances.OutdoorVobs * ctx.drawDistances.OutdoorVobs;
        ctx.drawDistancesSq.OutdoorVobsSmall = ctx.drawDistances.OutdoorVobsSmall * ctx.drawDistances.OutdoorVobsSmall;
        ctx.drawDistancesSq.IndoorVobs = ctx.drawDistances.IndoorVobs * ctx.drawDistances.IndoorVobs;
        ctx.drawDistancesSq.VisualFX = 0.0f;

        ctx.drawFlags.DrawVOBs = rs.DrawVOBs;
        ctx.drawFlags.DrawMobs = rs.DrawMobs;
        ctx.drawFlags.EnableDynamicLighting = rs.EnableDynamicLighting;
        ctx.drawFlags.EnableOcclusionCulling = false; // shadows do not use the players view frustum for culling, so occlusion culling would be inaccurate and cause popping.
        ctx.drawFlags.CullVobs = rs.DebugSettings.Culling.CullVobs;
        ctx.drawFlags.CollectIndoorVobs = false;
        ctx.drawFlags.CollectMobs = false;
        ctx.drawFlags.CollectLights = false;
        
        Engine::GAPI->CollectVisibleVobs( ctx );
    }
    
    {
        ZoneScopedN("CascadeFrustumCulling");

        for ( int i = 0; i < numCascades; ++i ) {
            m_RenderQueues[i]->Reset();
        }

        if ( numCascades > 3 ) {
            for ( auto vob : potentialCasters ) {

                auto boundingSphere = Frustum::BSphereFromzTBBox3D( vob->Vob->GetBBox() );
                if ( m_CascadeCRs[0].frustum.Intersects( boundingSphere ) ) {
                    m_RenderQueues[0]->GetVobs().push_back( vob );
                    m_RenderQueues[1]->GetVobs().push_back( vob );
                    m_RenderQueues[2]->GetVobs().push_back( vob );
                    m_RenderQueues[3]->GetVobs().push_back( vob );
                    continue;
                }

                if ( /*m_ShouldUpdateCascade[1] && */m_CascadeCRs[1].frustum.Intersects( boundingSphere ) ) {
                    m_RenderQueues[1]->GetVobs().push_back( vob );
                    m_RenderQueues[2]->GetVobs().push_back( vob );
                    m_RenderQueues[3]->GetVobs().push_back( vob );
                    continue;
                }

                if ( m_ShouldUpdateCascade[2] && m_CascadeCRs[2].frustum.Intersects( boundingSphere ) ) {
                    m_RenderQueues[2]->GetVobs().push_back( vob );
                    m_RenderQueues[3]->GetVobs().push_back( vob );
                    continue;
                }

                if ( m_ShouldUpdateCascade[3] && m_CascadeCRs[3].frustum.Intersects( boundingSphere ) )
                    m_RenderQueues[3]->GetVobs().push_back( vob );
            }
        } else if ( numCascades > 2 ) {
            for ( auto vob : potentialCasters ) {
                auto boundingSphere = Frustum::BSphereFromzTBBox3D( vob->Vob->GetBBox() );
                if ( m_CascadeCRs[0].frustum.Intersects( boundingSphere ) ) {
                    m_RenderQueues[0]->GetVobs().push_back( vob );
                    m_RenderQueues[1]->GetVobs().push_back( vob );
                    m_RenderQueues[2]->GetVobs().push_back( vob );
                    continue;
                }

                if ( /*m_ShouldUpdateCascade[1] && */m_CascadeCRs[1].frustum.Intersects( boundingSphere ) ) {
                    m_RenderQueues[1]->GetVobs().push_back( vob );
                    m_RenderQueues[2]->GetVobs().push_back( vob );
                    continue;
                }
                if ( m_ShouldUpdateCascade[2] && m_CascadeCRs[2].frustum.Intersects( boundingSphere ) )
                    m_RenderQueues[2]->GetVobs().push_back( vob );
            }
        } else if ( numCascades > 1 ) {
            for ( auto vob : potentialCasters ) {
                auto boundingSphere = Frustum::BSphereFromzTBBox3D( vob->Vob->GetBBox() );
                if ( m_CascadeCRs[0].frustum.Intersects( boundingSphere ) )                     {
                    m_RenderQueues[0]->GetVobs().push_back( vob );
                    m_RenderQueues[1]->GetVobs().push_back( vob );
                    continue;
                }

                if ( /*m_ShouldUpdateCascade[1] && */m_CascadeCRs[1].frustum.Intersects( boundingSphere ) )
                    m_RenderQueues[1]->GetVobs().push_back( vob );
            }
        } else if ( numCascades > 0 ) {
            for ( auto vob : potentialCasters ) {
                auto boundingSphere = Frustum::BSphereFromzTBBox3D( vob->Vob->GetBBox() );
                if ( m_CascadeCRs[0].frustum.Intersects( boundingSphere ) )
                    m_RenderQueues[0]->GetVobs().push_back( vob );
            }
        }
    }

    return XR_SUCCESS;
}

// Computes cascade splits using a interpolation between uniform and logarithmic splits, additionally modified by a bias factor.
// Returns vector with (numCascades + 1) entries: [nearPlane, split1, split2, ..., farPlane]
std::vector<float> D3D11ShadowMap::ComputeCascadeSplits( float nearPlane, float farPlane, size_t numCascades, float lambda, float bias ) {
    if ( numCascades == 0 ) return { nearPlane, farPlane };

    lambda = std::clamp( lambda, 0.0f, 1.0f );

    std::vector<float> splits;
    splits.reserve( numCascades + 1 );
    splits.push_back( nearPlane );

    for ( size_t i = 1; i <= numCascades; ++i ) {
        // Calculate the linear fraction (0.0 to 1.0)
        float linearFraction = static_cast<float>(i) / static_cast<float>(numCascades);

        // Apply the BIAS (Power Function).
        // If bias > 1 (e.g., 2.0), this pushes values closer to 0, making near cascades smaller.
        float si = std::pow( linearFraction, bias );

        // apply logarithmic and uniform split calculations
        float logSplit = nearPlane * std::pow( farPlane / nearPlane, si );
        float uniformSplit = nearPlane + (farPlane - nearPlane) * si;

        // Interpolate
        float d = lambda * logSplit + (1.0f - lambda) * uniformSplit;

        splits.push_back( d );
    }

    return splits;
}

void D3D11ShadowMap::SelectPointShadowTechnique( EPointShadowTechnique want ) {
    if ( m_PointTechnique && m_PointTechnique->Id() == want ) return;

    const bool hadPrevious = m_PointTechnique != nullptr;
    auto graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);

    if ( hadPrevious ) {
        // Raw pointer into a light the wipe below destroys.
        graphicsEngine->DebugPointlight = nullptr;
        m_PointTechnique->OnDeactivate();
        m_PointTechnique.reset();

        // Every light's shadow state belongs to the technique that made it. Destroying the light objects
        // is what makes "nothing of the old technique survives a switch" provable rather than a checklist;
        // they are re-created lazily under the new one.
        for ( auto& it : Engine::GAPI->GetVobLightMap() ) {
            VobLightInfo* light = it.second;
            if ( !light ) continue;
            light->LightShadowBuffers.reset();
            light->UpdateShadows = true;
        }

        m_PointSlots.ReleaseAllSlots();

        auto& info = Engine::GAPI->GetRendererState().RendererInfo;
        info.PointLightSlotsMax = 0;
        info.PointLightStaticSlotsMax = 0;
        info.PointLightSlotsStarved = 0;
    }

    if ( want == EPointShadowTechnique::TiledCubeArray && m_TiledDeferred ) {
        m_PointTechnique = std::make_unique<TiledCubeArrayTechnique>( *m_TiledDeferred, m_PointSlots );
    } else {
        m_PointTechnique = std::make_unique<LegacyCubeTechnique>();
    }
    m_PointTechnique->OnActivate();

    if ( hadPrevious ) {
        Logging::Inf( "Point-light shadow technique switched to: {}", m_PointTechnique->Name() );
    }
}


void D3D11ShadowMap::ReleasePointLightSlotFor( const zCVob* lightVob ) {
    if ( m_PointTechnique ) {
        m_PointTechnique->OnLightVobRemoved( lightVob );
    } else {
        m_PointSlots.ReleaseFor( reinterpret_cast<uint64_t>( lightVob ) );
    }
}


XRESULT D3D11ShadowMap::DrawPointlightShadows( std::vector<VobLightInfo*>& lights ) {
    ZoneScopedN( "DrawPointlightShadows" );

    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    // The technique rides on tiled lighting: the shared cube arrays only exist there.
    SelectPointShadowTechnique( ( m_TiledDeferred && settings.EnableTiledLighting )
        ? EPointShadowTechnique::TiledCubeArray
        : EPointShadowTechnique::LegacyPerLightCube );

    PointShadowBatch::Begin();
    const XRESULT result = m_PointTechnique->DrawShadows( lights );
    PointShadowBatch::Flush();
    return result;
}


void D3D11ShadowMap::ClearAtlasCascade( UINT cascadeIndex, float depth ) {
    if ( !m_shadowAtlas ) return;
    auto dsv = m_shadowAtlas->GetDepthStencilView();
    if ( !dsv ) return;

    auto graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);
    auto _ = graphicsEngine->RecordGraphicsEvent( GE_NAME( "ClearAtlasCascade" ) );

    // The viewport both scissors the triangle to this cascade's rect and, by collapsing its
    // depth range onto a single value, turns VS_PFX's z=0 output into the clear depth.
    D3D11_VIEWPORT vp = m_shadowAtlas->GetCascadeViewport( cascadeIndex );
    vp.MinDepth = depth;
    vp.MaxDepth = depth;

    D3D11_VIEWPORT oldVP; UINT n = 1;
    m_context->RSGetViewports( &n, &oldVP );
    m_context->RSSetViewports( 1, &vp );
    m_context->OMSetRenderTargets( 0, nullptr, dsv );

    auto& renderState = Engine::GAPI->GetRendererState();
    renderState.BlendState.SetDefault();
    renderState.BlendState.ColorWritesEnabled = false;
    renderState.BlendState.SetDirty();
    renderState.RasterizerState.SetDefault();
    renderState.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    renderState.RasterizerState.SetDirty();
    renderState.DepthState.SetDefault();
    renderState.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_ALWAYS;
    renderState.DepthState.SetDirty();

    graphicsEngine->SetActiveVertexShader( VShaderID::VS_PFX );
    graphicsEngine->GetActiveVS()->Apply();
    D3D11PipelineStateCache::SetPixelShader( m_context.Get(), nullptr );

    graphicsEngine->GetPfxRenderer()->DrawFullScreenQuad();

    m_context->RSSetViewports( 1, &oldVP );
}

XRESULT D3D11ShadowMap::DrawWorldShadow( )
{
    auto graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);
    auto _ = graphicsEngine->RecordGraphicsEvent( GE_NAME( "DrawWorldShadow" ) );
    ZoneScopedN( "DrawWorldShadow" );

    WaitShadowCullingComplete();

    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    
    int numCascades = settings.NumShadowCascades;
    bool isOutdoor = Engine::GAPI->GetLoadedWorldInfo()->BspTree->GetBspTreeMode() == zBSP_MODE_OUTDOOR;

    // Fully enclosed view (portal culling): nothing the sun lights is on screen, so clear every
    // cascade to 0.0 = fully shadowed and cast nothing - the same result the room's own shell would
    // have produced, for three clears. Only the DRAWS are skipped here; the culls were launched back
    // in OnStartWorldRendering, before this frame's portal solve existed, and WaitShadowCullingComplete
    // above already joined them. D3D12 evaluates this early enough to skip the culls too.
    const bool sunFullyOccluded = isOutdoor && Engine::GAPI->AreSunShadowsFullyOccluded();
    if ( sunFullyOccluded ) {
        if ( m_useAtlas && m_shadowAtlas ) {
            if ( auto dsv = m_shadowAtlas->GetDepthStencilView() ) {
                m_context->ClearDepthStencilView( dsv, D3D11_CLEAR_DEPTH, 0.0f, 0 );
            }
        } else {
            for ( int cascadeIdx = 0; cascadeIdx < numCascades; ++cascadeIdx ) {
                if ( auto dsv = GetCascadeDSV( static_cast<UINT>( cascadeIdx ) ) ) {
                    m_context->ClearDepthStencilView( dsv, D3D11_CLEAR_DEPTH, 0.0f, 0 );
                }
            }
        }
        for ( int cascadeIdx = 0; cascadeIdx < numCascades; ++cascadeIdx ) {
            m_RenderQueues[cascadeIdx]->Reset();
        }
        Engine::GAPI->SetCameraReplacementPtr( nullptr );
        return XR_SUCCESS;
    }

    if ( isOutdoor ) {
        // Atlas path: one DSV covers every cascade, so nothing may be cleared wholesale while
        // lazy updates leave some cascades frozen. Only the rects redrawn below get cleared.
        float atlasClearValue = 1.0f;
        if ( m_useAtlas && m_shadowAtlas ) {
            const bool shouldRenderShadows =
                Engine::GAPI->GetSky()->IsMainLightUp() &&
                settings.DrawShadowGeometry &&
                settings.EnableShadows;
            if ( !shouldRenderShadows ) {
                // No caster is drawn at all this frame; the whole atlas becomes one constant.
                atlasClearValue = !Engine::GAPI->GetSky()->IsMainLightUp() ? 0.0f : 1.0f;
                if ( auto dsv = m_shadowAtlas->GetDepthStencilView() ) {
                    m_context->ClearDepthStencilView( dsv, D3D11_CLEAR_DEPTH, atlasClearValue, 0 );
                }
                for ( int cascadeIdx = 0; cascadeIdx < numCascades; ++cascadeIdx ) {
                    m_RenderQueues[cascadeIdx]->Reset();
                }
                Engine::GAPI->SetCameraReplacementPtr( nullptr );
                return XR_SUCCESS;
            }
        }

        for ( int cascadeIdx = 0; cascadeIdx < numCascades; ++cascadeIdx ) {
            // only update every Nth frame for higher cascades to save performance
            bool shouldUpdateCascade = m_ShouldUpdateCascade[cascadeIdx];

            if ( !shouldUpdateCascade ) continue;

            // Render diese Cascade using the new CascadedShadowMap
            Engine::GAPI->SetCameraReplacementPtr( &m_CascadeCRs[cascadeIdx] );

            // Build render params
            RenderShadowmapsParams renderParams = {};
            renderParams.CameraPosition = m_WorldShadowPos;
            renderParams.Target = nullptr;
            renderParams.CullFront = true;
            renderParams.DontCull = false;
            renderParams.DSVOverwrite = GetCascadeDSV( static_cast<UINT>(cascadeIdx) );
            renderParams.DebugRTV = nullptr;
            renderParams.CascadeIndex = static_cast<int>(cascadeIdx);
            renderParams.CascadeSplits = m_CascadeSplits;
            renderParams.CascadeCameraReplacements = &m_CascadeCRs;

            // Atlas path: clear only this cascade's rect, then render into it.
            if ( m_useAtlas && m_shadowAtlas ) {
                ClearAtlasCascade( static_cast<UINT>(cascadeIdx), atlasClearValue );
                renderParams.ViewportOverride = m_shadowAtlas->GetCascadeViewport( static_cast<UINT>(cascadeIdx) );
                renderParams.UseViewportOverride = true;
                renderParams.SkipClear = true;
            }

            RenderShadowmaps( renderParams );

            Engine::GAPI->SetCameraReplacementPtr( nullptr );
            m_RenderQueues[cascadeIdx]->Reset();
        }
    }

    // Restore gothics camera
    Engine::GAPI->SetCameraReplacementPtr( nullptr );
    
    return XR_SUCCESS;
}

XRESULT D3D11ShadowMap::DrawRainShadowmap() {
    // Draw rainmap, if raining or snow lies; once per frame
    const size_t frame = Engine::GAPI->GetFrameNumber();
    if ( m_RainMapFrame == frame ) return XR_SUCCESS;
    if ( Engine::GAPI->GetRainFXWeight() > 0.00001f || SnowTracks::ShadedCover() > 0.0f ) {
        m_RainMapFrame = frame;
        auto graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);
        auto _ = graphicsEngine->RecordGraphicsEvent( GE_NAME( "DrawRainShadowmap" ) );
        ZoneScopedN( "DrawRainShadowmap" );

        graphicsEngine->Effects->DrawRainShadowmap();
    }
    return XR_SUCCESS;
}

bool D3D11ShadowMap::RainShadowmapDrawnThisFrame() const {
    auto graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>( Engine::GraphicsEngine );
    return m_RainMapFrame == Engine::GAPI->GetFrameNumber() && graphicsEngine->Effects->GetRainShadowmap();
}

XRESULT D3D11ShadowMap::DrawPointlightLights(
    std::vector<VobLightInfo*>& lights,
    RenderToTextureBuffer& color,
    RenderToTextureBuffer& normals,
    RenderToTextureBuffer& specular,
    ID3D11ShaderResourceView* depthSRV
    ) {
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;

    if ( m_TiledDeferred && settings.EnableTiledLighting ) {
        return m_TiledDeferred->DrawPointlightLights( lights, color, normals, specular, depthSRV );
    }

    return m_LegacyDeferred.DrawPointlightLights( lights, color, normals, specular, depthSRV );
}

XRESULT D3D11ShadowMap::DrawLighting(
    std::vector<VobLightInfo*>& lights,
    RenderToTextureBuffer& color,
    RenderToTextureBuffer& normals,
    RenderToTextureBuffer& specular,
    ID3D11ShaderResourceView* depthSRV,
    ID3D11ShaderResourceView* aoMaskSRV,
    ID3D11ShaderResourceView* farFieldSRV ) {
    auto graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;

    graphicsEngine->SetDefaultStates();

    // Draw pointlight shadows
    DrawPointlightShadows(lights);

    if ( settings.EnableShadows ) {
        DrawWorldShadow();
    }

    graphicsEngine->SetDefaultStates();

    DrawRainShadowmap();

    Engine::GAPI->SetFarPlane(static_cast<float>(settings.SectionDrawRadius) * WORLD_SECTION_SIZE );

    // Static-light far field G-buffer: the light passes fade baked lights out, the sun pass adds the bake
    m_context->PSSetShaderResources( D3D11GraphicsEngine::kFarFieldSlot, 1, &farFieldSRV );
    m_context->CSSetShaderResources( D3D11GraphicsEngine::kFarFieldSlot, 1, &farFieldSRV );

    DrawPointlightLights(lights, color, normals, specular, depthSRV);

    m_context->OMSetRenderTargets( 1, graphicsEngine->GetHDRBackBuffer().GetRenderTargetView().GetAddressOf(),
        nullptr );

    ID3D11ShaderResourceView* srvs[3] = {
        color.GetShaderResView().Get(),
        normals.GetShaderResView().Get(),
        depthSRV,
    };
    m_context->PSSetShaderResources( 0, 3, srvs );

    srvs[0] = specular.GetShaderResView().Get();
    m_context->PSSetShaderResources( 7, 1, srvs );

    DrawWorldLights( aoMaskSRV );

    // depthSRV may be the live depth buffer, so it has to go before the writable DSV comes back.
    ID3D11ShaderResourceView* nullSRVs[3] = {};
    m_context->PSSetShaderResources( 0, 3, nullSRVs );
    m_context->PSSetShaderResources( D3D11GraphicsEngine::kFarFieldSlot, 1, nullSRVs );
    m_context->CSSetShaderResources( D3D11GraphicsEngine::kFarFieldSlot, 1, nullSRVs );

    m_context->OMSetRenderTargets( 1, graphicsEngine->GetHDRBackBuffer().GetRenderTargetView().GetAddressOf(),
        graphicsEngine->GetDepthBuffer()->GetDepthStencilView().Get() );

    return XR_SUCCESS;
}



/** Renders the shadowmaps for the sun */
void D3D11ShadowMap::RenderShadowmaps( const RenderShadowmapsParams& params ) {

    // We now assume that "target" always is something else than the world shadowmap
    UINT targetSize;
    if ( params.UseViewportOverride ) {
        targetSize = static_cast<UINT>( params.ViewportOverride.Width );
    } else if ( params.Target ) {
        targetSize = params.Target->GetSizeX();
    } else if ( m_useAtlas && m_shadowAtlas ) {
        targetSize = m_shadowAtlas->GetCascade0Size();
    } else {
        targetSize = m_cascadedShadowMap ? m_cascadedShadowMap->GetSize() : 0;
    }

    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsvOverwrite = params.DSVOverwrite;
    if ( params.Target && !dsvOverwrite.Get() ) dsvOverwrite = params.Target->GetDepthStencilView().Get();
    const bool isNotWorldShadowMap = params.Target != nullptr;

    // todo: remove this dependency at some point
    auto graphicsEngine = (D3D11GraphicsEngine*)Engine::GraphicsEngine;
    auto _ = graphicsEngine->RecordGraphicsEvent( GE_NAME( "RenderShadowmaps" ) );

    D3D11_VIEWPORT oldVP;
    UINT n = 1;
    m_context->RSGetViewports( &n, &oldVP );

    // Apply new viewport
    if ( params.UseViewportOverride ) {
        m_context->RSSetViewports( 1, &params.ViewportOverride );
    } else {
        D3D11_VIEWPORT vp;
        vp.TopLeftX = 0;
        vp.TopLeftY = 0;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        vp.Width = static_cast<float>(targetSize);
        vp.Height = vp.Width;
        m_context->RSSetViewports( 1, &vp );
    }

    // Set the rendering stage
    D3D11ENGINE_RENDER_STAGE oldStage = graphicsEngine->GetRenderingStage();
    graphicsEngine->SetRenderingStage( DES_SHADOWMAP );

    // Clear and Bind the shadowmap

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    m_context->PSSetShaderResources( 3, 1, srv.GetAddressOf() );

    if ( !params.DebugRTV.Get() ) {
        m_context->OMSetRenderTargets( 0, nullptr, dsvOverwrite.Get() );
        Engine::GAPI->GetRendererState().BlendState.ColorWritesEnabled = false;
    } else {
        m_context->OMSetRenderTargets( 1, params.DebugRTV.GetAddressOf(), dsvOverwrite.Get() );
        Engine::GAPI->GetRendererState().BlendState.ColorWritesEnabled = true;
    }
    Engine::GAPI->GetRendererState().BlendState.SetDirty();

    // Dont render shadows from the sun when it isn't on the sky
    if ( isNotWorldShadowMap ||
        (Engine::GAPI->GetSky()->IsMainLightUp() &&  // Only stop rendering if neither sun nor moon lights the world
            // TODO: Take this out of here!
            Engine::GAPI->GetRendererState().RendererSettings.DrawShadowGeometry &&
            Engine::GAPI->GetRendererState().RendererSettings.EnableShadows) ) {
        if ( !params.SkipClear ) {
            m_context->ClearDepthStencilView( dsvOverwrite.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0 );
        }

        // Draw the world mesh without textures        

        XMVECTOR cameraPosition = XMLoadFloat3( &params.CameraPosition );
        int timerLabelIndex = std::clamp(params.CascadeIndex, 0, MAX_CSM_CASCADES-1);

        ZoneScopedN( "Shadows::DrawCascade" );
        graphicsEngine->DrawWorldAroundForWorldShadow( cameraPosition, 2, params );

    } else {
        if ( !params.SkipClear ) {
            if ( !Engine::GAPI->GetSky()->IsMainLightUp() ) {
                m_context->ClearDepthStencilView( dsvOverwrite.Get(), D3D11_CLEAR_DEPTH, 0.0f,
                    0 );  // Always shadow in the night
            } else {
                m_context->ClearDepthStencilView(
                    dsvOverwrite.Get(), D3D11_CLEAR_DEPTH, 1.0f,
                    0 );  // Clear shadowmap when shadows not enabled
            }
        }
    }

    // Restore state
    graphicsEngine->SetRenderingStage( oldStage );
    m_context->RSSetViewports( 1, &oldVP );

    Engine::GAPI->SetFarPlane(
        Engine::GAPI->GetRendererState().RendererSettings.SectionDrawRadius *
        WORLD_SECTION_SIZE );
}

namespace {
    /** Moon direction (view space), moonlight and the night fill for the sun pass. */
    void FillMoonConstants( DS_ScreenQuadConstantBuffer& scb, GSky* sky, FXMMATRIX view ) {
        const MoonLightInfo moon = sky->GetMoonLight();
        XMFLOAT3 moonVS;
        XMStoreFloat3( &moonVS, XMVector3TransformNormal( XMLoadFloat3( &moon.Direction ), view ) );
        scb.SQ_MoonDir = float4( moonVS.x, moonVS.y, moonVS.z, moon.AboveHorizonFade );
        scb.SQ_MoonLight = float4( moon.LightColor.x, moon.LightColor.y, moon.LightColor.z, moon.IsMainLight ? 1.0f : 0.0f );
        scb.SQ_NightFill = float4( moon.NightFill.x, moon.NightFill.y, moon.NightFill.z, 0.0f );
    }

    /** Static-light far field crossfade for the sun pass, which adds the bake. w: the far-field G-buffer also
        carries the indoor movers' DX7 ambient level (FF_EncodeEngineLight). */
    void FillFarFieldConstants( DS_ScreenQuadConstantBuffer& scb ) {
        const auto* engine = static_cast<D3D11GraphicsEngine*>( Engine::GraphicsEngine );
        const bool active = engine->IsFarFieldActive();
        float nearRadius, invFade;
        StaticLightFarField::Crossfade( active, nearRadius, invFade );
        // z = 2: LimitLightIntensity, the lamps' own passes blend with MAX, so the bake must not add up either; 3: UsesEngineLight, no ambient below it
        const float mode = !active ? 0.0f : GetStaticLightFarField().UsesEngineLight() ? 3.0f
            : Engine::GAPI->GetRendererState().RendererSettings.LimitLightIntesity ? 2.0f : 1.0f;
        scb.SQ_FarField = float4( nearRadius, invFade, mode, engine->HasEngineLitMovers() ? 1.0f : 0.0f );
    }

    /** _SUB fog zones near the camera: the sun pass and Forward+ take sun, sky and night light away in them. */
    void FillFogSubConstants( DS_ScreenQuadConstantBuffer& scb ) {
        FogZones::FillSubSlots( Engine::GAPI->GetCameraPosition(), scb.SQ_FogSubCenterAmount, scb.SQ_FogSubInvRadiusInner );
    }
}

DS_ScreenQuadConstantBuffer D3D11ShadowMap::FillSunCSMConstantBuffer() const {
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    float rain = Engine::GAPI->GetRainFXWeight();

    XMMATRIX viewRaw = Engine::GAPI->GetViewMatrixXM();
    XMMATRIX view = XMMatrixTranspose( viewRaw );

    GSky* sky = Engine::GAPI->GetSky();
    auto& proj = Engine::GAPI->GetProjectionMatrix();

    DS_ScreenQuadConstantBuffer scb = {};
    scb.SQ_ProjParams = float4( 1.0f / proj._11, 1.0f / proj._22, proj._43, proj._33 );
    XMStoreFloat4x4( &scb.SQ_InvView, XMMatrixInverse( nullptr, viewRaw ) );
    XMStoreFloat4x4( &scb.SQ_View, viewRaw );

    static uint32_t frameCounter = 0;
    if ( proj._13 != 0 || proj._23 != 0 ) {
        scb.SQ_FrameIndex = frameCounter++;
    }

    // Camera jitter (TAA/FSR) baked into the projection, in UV space. Subtracted in the
    // shader before depth->world reconstruction so shadows don't crawl/flicker each frame.
    scb.SQ_JitterOffset = float2( proj._13 * 0.5f, -proj._23 * 0.5f );

    const XMFLOAT3 mainLightDir = sky->GetMainLightDirection();
    XMVECTOR lightDirWorld = XMLoadFloat3( &mainLightDir );
    XMStoreFloat3( &scb.SQ_LightDirectionWS, lightDirWorld );
    XMStoreFloat3( &scb.SQ_LightDirectionVS,
        XMVector3TransformNormal( lightDirWorld, view ) );

    float3 sunColor = settings.SunLightColor;
    float sunStrength = Toolbox::lerp(
        settings.SunLightStrength,
        settings.RainSunLightStrength,
        sky->GetSunDimWeight( rain ) );
    scb.SQ_LightColor = float4( sunColor.x, sunColor.y, sunColor.z, sunStrength );
    scb.SQ_SunSpecularEnabled = ( settings.SpecularHighlightsFlags & GothicRendererSettings::SH_SUN ) ? 1.0f : 0.0f;

    for ( size_t cascadeIdx = 0; cascadeIdx < MAX_CSM_CASCADES; ++cascadeIdx ) {
        XMStoreFloat4x4( &scb.SQ_ShadowViewProj[cascadeIdx],
            XMLoadFloat4x4( &m_CascadeCRs[cascadeIdx].ProjectionReplacement ) *
                XMLoadFloat4x4( &m_CascadeCRs[cascadeIdx].ViewReplacement ) );
    }

    scb.SQ_ShadowmapSize = static_cast<float>( this->GetSizeX() );

    if ( m_useAtlas && m_shadowAtlas ) {
        for ( size_t i = 0; i < MAX_CSM_CASCADES; ++i ) {
            scb.SQ_CascadeAtlasRect[i] = m_shadowAtlas->GetCascadeUVRect( static_cast<UINT>( i ) );
        }
    }

    // Precompute world-space units-per-texel for each cascade so shaders can read
    // SQ_CascadeTexelSize[i] instead of running per-fragment matrix math.
    {
        const float mapSize = static_cast<float>( this->GetSizeX() );
        float* ts = scb.SQ_CascadeTexelSize.toPtr();
        for ( size_t i = 0; i < MAX_CSM_CASCADES; ++i ) {
            const XMFLOAT4X4& m = scb.SQ_ShadowViewProj[i];
            const float sx = sqrtf( m._11 * m._11 + m._21 * m._21 + m._31 * m._31 );
            const float sy = sqrtf( m._12 * m._12 + m._22 * m._22 + m._32 * m._32 );
            const float wx = ( sx > 1e-6f ) ? ( 2.0f / sx ) : 0.0f;
            const float wy = ( sy > 1e-6f ) ? ( 2.0f / sy ) : 0.0f;
            // Cascade resolution in pixels - in atlas mode this is the sub-rect's own size, not
            // the atlas-relative UV scale (which is half of it and doubled the normal offset).
            const float res = m_useAtlas
                ? static_cast<float>( GetCascadePixelSize( static_cast<UINT>( i ) ) )
                : mapSize;
            ts[i] = 0.5f * ( wx + wy ) / std::max( res, 1.0f );
        }
    }

    XMStoreFloat4x4( &scb.SQ_RainViewProj,
        XMLoadFloat4x4( &reinterpret_cast<D3D11GraphicsEngine*>( Engine::GraphicsEngine )->Effects->GetRainShadowmapCameraRepl().ProjectionReplacement ) *
        XMLoadFloat4x4( &reinterpret_cast<D3D11GraphicsEngine*>( Engine::GraphicsEngine )->Effects->GetRainShadowmapCameraRepl().ViewReplacement ) );

    scb.SQ_ShadowStrength = settings.ShadowStrength;
    scb.SQ_ShadowAOStrength = settings.ShadowAOStrength;
    scb.SQ_WorldAOStrength = settings.WorldAOStrength;
    scb.SQ_ShadowSoftness = settings.ShadowSoftness;
    scb.SQ_LightSize = std::clamp( settings.PCSSLightSize, 0.005f, 0.5f );

    if ( auto bspTree = Engine::GAPI->GetLoadedWorldInfo()->BspTree )
        if ( bspTree->GetBspTreeMode() == zBSP_MODE_INDOOR ) {
#if BUILD_GOTHIC_1_08k
            if ( Engine::GAPI->GetLoadedWorldInfo()->WorldName == "ORCTEMPEL" )
                scb.SQ_ShadowStrength = 0.15f;
            else
                scb.SQ_ShadowStrength = 0.3f;
#else
            scb.SQ_ShadowStrength = 0.0f;
#endif
            scb.SQ_WorldAOStrength = 1.0f;
            // ...and no shadow AO on top of it. Both terms multiply the same baked vertLighting into the
            // result, so keeping them both on darkens interiors twice over.
            scb.SQ_ShadowAOStrength = 0.0f;
            scb.SQ_LightColor = float4( 1, 1, 1, DEFAULT_INDOOR_VOB_AMBIENT.x );
            if ( GetStaticLightFarField().UsesEngineLight() ) {   // vertLighting is the compiled light on the ground below
                scb.SQ_ShadowStrength = StaticLightFarField::EngineAmbient();
                scb.SQ_ShadowAOStrength = 1.0f;
            }
        }

    FillMoonConstants( scb, sky, view );
    FillFarFieldConstants( scb );
    FillFogSubConstants( scb );
    return scb;
}

XRESULT D3D11ShadowMap::DrawWorldLights( ID3D11ShaderResourceView* aoMaskSRV )
{
    auto graphicsEngine = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);
    auto _ = graphicsEngine->RecordGraphicsEvent( GE_NAME( "DrawWorldLights" ) );
    TracyD3D11ZoneCGX( "D3D11ShadowMap::DrawWorldLights");
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;

    Engine::GAPI->GetRendererState().BlendState.SetAdditiveBlending();
    Engine::GAPI->GetRendererState().BlendState.SetDirty();

    Engine::GAPI->GetRendererState().DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_ALWAYS;
    Engine::GAPI->GetRendererState().DepthState.SetDirty();

    Engine::GAPI->GetRendererState().RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    Engine::GAPI->GetRendererState().RasterizerState.SetDirty();

    // Modify light when raining
    float rain = Engine::GAPI->GetRainFXWeight();
    float wetness = Engine::GAPI->GetSceneWetness();

    XMMATRIX viewRaw = Engine::GAPI->GetViewMatrixXM();
    XMMATRIX view = XMMatrixTranspose( viewRaw );

    bool isSnow = oCGame::GetGame()
        && oCGame::GetGame()->_zCSession_world
        && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()
        && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()->GetWeatherType() == zTWEATHER_SNOW;

    // Switch global light shader when raining
    if ( wetness > 0.0f && !isSnow ) {
        // Same shader, just has a DEFINE set to enable rain-related effects
        graphicsEngine->SetActivePixelShader( PShaderID::PS_DS_AtmosphericScattering_Rain );
    } else {
        graphicsEngine->SetActivePixelShader( PShaderID::PS_DS_AtmosphericScattering );
    }

    graphicsEngine->SetActiveVertexShader( VShaderID::VS_PFX );

    auto psAtmo = graphicsEngine->GetActivePS();
    auto vsPfx = graphicsEngine->GetActiveVS();

    graphicsEngine->SetupVS_ExMeshDrawCall();

    GSky* sky = Engine::GAPI->GetSky();
    psAtmo->UpdateBuffer("Atmosphere", &sky->GetAtmosphereCB(), sizeof(sky->GetAtmosphereCB()));

    auto& proj = Engine::GAPI->GetProjectionMatrix();
    DS_ScreenQuadConstantBuffer scb = {};
    scb.SQ_ProjParams = float4( 1.0f / proj._11, 1.0f / proj._22, proj._43, proj._33 );
    XMStoreFloat4x4( &scb.SQ_InvView, XMMatrixInverse( nullptr, viewRaw ) );
    XMStoreFloat4x4( &scb.SQ_View, viewRaw );

    static uint32_t frameCounter = 0;
    if ( proj._13 != 0 || proj._23 != 0) {
        // only when we have jitter in the frame
        scb.SQ_FrameIndex = frameCounter++;
    }

    // Camera jitter (TAA/FSR) baked into the projection, in UV space. Subtracted in the
    // shader before depth->world reconstruction so shadows don't crawl/flicker each frame.
    scb.SQ_JitterOffset = float2( proj._13 * 0.5f, -proj._23 * 0.5f );

    const XMFLOAT3 mainLightDir = sky->GetMainLightDirection();
    XMVECTOR lightDirWorld = XMLoadFloat3( &mainLightDir );
    XMStoreFloat3( &scb.SQ_LightDirectionWS, lightDirWorld );
    XMStoreFloat3( &scb.SQ_LightDirectionVS,
        XMVector3TransformNormal( lightDirWorld, view ) );

    float3 sunColor =
        settings.SunLightColor;

    float sunStrength = Toolbox::lerp(
        settings.SunLightStrength,
        settings.RainSunLightStrength,
        sky->GetSunDimWeight( rain ) );// Scale the darkening-factor faster here, so it
    // matches more with the increasing fog-density

    scb.SQ_LightColor = float4( sunColor.x, sunColor.y, sunColor.z, sunStrength );
    scb.SQ_SunSpecularEnabled = ( settings.SpecularHighlightsFlags & GothicRendererSettings::SH_SUN ) ? 1.0f : 0.0f;

    // CSM: Alle Cascade-Matrizen setzen

    for ( size_t cascadeIdx = 0; cascadeIdx < MAX_CSM_CASCADES; ++cascadeIdx ) {
        XMStoreFloat4x4( &scb.SQ_ShadowViewProj[cascadeIdx],
            XMLoadFloat4x4( &m_CascadeCRs[cascadeIdx].ProjectionReplacement ) *
                XMLoadFloat4x4( &m_CascadeCRs[cascadeIdx].ViewReplacement )
        );
    }

    scb.SQ_ShadowmapSize = static_cast<float>( this->GetSizeX() );

    // Atlas path: fill per-cascade UV rects for shader atlas sampling
    if ( m_useAtlas && m_shadowAtlas ) {
        for ( size_t i = 0; i < MAX_CSM_CASCADES; ++i ) {
            scb.SQ_CascadeAtlasRect[i] = m_shadowAtlas->GetCascadeUVRect( static_cast<UINT>( i ) );
        }
    }

    // Precompute world-space units-per-texel for each cascade so shaders can read
    // SQ_CascadeTexelSize[i] instead of running per-fragment matrix math.
    {
        const float mapSize = static_cast<float>( this->GetSizeX() );
        float* ts = scb.SQ_CascadeTexelSize.toPtr();
        for ( size_t i = 0; i < MAX_CSM_CASCADES; ++i ) {
            const XMFLOAT4X4& m = scb.SQ_ShadowViewProj[i];
            const float sx = sqrtf( m._11 * m._11 + m._21 * m._21 + m._31 * m._31 );
            const float sy = sqrtf( m._12 * m._12 + m._22 * m._22 + m._32 * m._32 );
            const float wx = ( sx > 1e-6f ) ? ( 2.0f / sx ) : 0.0f;
            const float wy = ( sy > 1e-6f ) ? ( 2.0f / sy ) : 0.0f;
            // Cascade resolution in pixels - in atlas mode this is the sub-rect's own size, not
            // the atlas-relative UV scale (which is half of it and doubled the normal offset).
            const float res = m_useAtlas
                ? static_cast<float>( GetCascadePixelSize( static_cast<UINT>( i ) ) )
                : mapSize;
            ts[i] = 0.5f * ( wx + wy ) / std::max( res, 1.0f );
        }
    }

    // Get rain matrix
    
    XMStoreFloat4x4( &scb.SQ_RainViewProj,
        XMLoadFloat4x4( &graphicsEngine->Effects->GetRainShadowmapCameraRepl().ProjectionReplacement ) *
        XMLoadFloat4x4( &graphicsEngine->Effects->GetRainShadowmapCameraRepl().ViewReplacement )
    );

    scb.SQ_ShadowStrength = settings.ShadowStrength;
    scb.SQ_ShadowAOStrength = settings.ShadowAOStrength;
    scb.SQ_WorldAOStrength = settings.WorldAOStrength;
    scb.SQ_ShadowSoftness = settings.ShadowSoftness;
    scb.SQ_LightSize = std::clamp( settings.PCSSLightSize, 0.005f, 0.5f );

    // Modify lightsettings when indoor
    if ( auto bspTree = Engine::GAPI->GetLoadedWorldInfo()->BspTree )
        if ( bspTree->GetBspTreeMode() == zBSP_MODE_INDOOR ) {
            // TODO: fix caves in Gothic 1 being way too dark. Remove this workaround.
#if BUILD_GOTHIC_1_08k
            // Kirides: Nah, just make it dark enough.
            if ( Engine::GAPI->GetLoadedWorldInfo()->WorldName == "ORCTEMPEL" )
                scb.SQ_ShadowStrength = 0.15f;
            else
                scb.SQ_ShadowStrength = 0.3f;
#else
            // Turn off shadows
            scb.SQ_ShadowStrength = 0.0f;
#endif

            // Only use world AO - shadow AO would multiply the same baked vertLighting in a second
            // time and over-darken the interior.
            scb.SQ_WorldAOStrength = 1.0f;
            scb.SQ_ShadowAOStrength = 0.0f;
            // Darken the lights
            scb.SQ_LightColor = float4( 1, 1, 1, DEFAULT_INDOOR_VOB_AMBIENT.x );
            if ( GetStaticLightFarField().UsesEngineLight() ) {   // vertLighting is the compiled light on the ground below
                scb.SQ_ShadowStrength = StaticLightFarField::EngineAmbient();
                scb.SQ_ShadowAOStrength = 1.0f;
            }
        }

    // Wet ground reflects the color the height fog fades distant geometry into (same formula as D3D11PfxRenderer).
    {
        const XMFLOAT3 weatherFog = sky->GetWeatherFogColorMod( settings.FogColorMod );
        XMVECTOR skyColor = XMLoadFloat3( &weatherFog );
        if ( Engine::GAPI->GetFogOverride() > 0.0f )
            skyColor = Engine::GAPI->GetFogColor();
        skyColor = XMVectorLerp( skyColor, XMLoadFloat3( &settings.RainFogColor ), std::min( 1.0f, rain * 2.0f ) );
        XMFLOAT3 skyRgb;
        XMStoreFloat3( &skyRgb, skyColor );
        scb.SQ_WetSky = float4( skyRgb.x, skyRgb.y, skyRgb.z, std::max( 0.0f, settings.RainWetLightReflections ) );

        FillMoonConstants( scb, sky, view );
    }
    FillFarFieldConstants( scb );
    FillFogSubConstants( scb );

    psAtmo->UpdateBuffer("DS_ScreenQuadConstantBuffer", &scb, sizeof(scb));

    // CSM: Bind the cascade array to a single slot (Texture2DArray)
    BindToPixelShader( m_context.Get(), TX_ShadowmapArray );

    if ( graphicsEngine->Effects->GetRainShadowmap() )
        graphicsEngine->Effects->GetRainShadowmap()->BindToPixelShader( m_context.Get(), TX_RainShadowmap );

    this->BindSampler( m_context.Get(), 2 );

    graphicsEngine->GetDistortionTexture()->BindToPixelShader( TX_Distortion );
    graphicsEngine->GetBlueNoiseTexture()->BindToPixelShader( TX_BlueNoise512 );

    // Screen-space AO mask (applied to indirect light only). White fallback when disabled.
    ID3D11ShaderResourceView* aoSRV = aoMaskSRV ? aoMaskSRV
        : graphicsEngine->GetWhiteTexture()->GetShaderResourceView().Get();
    m_context->PSSetShaderResources( TX_AOMask, 1, &aoSRV );

    // CSM: Nur 1x rendern!
    graphicsEngine->GetPfxRenderer()->DrawFullScreenQuad();

    // Reset state
    static ID3D11ShaderResourceView* nullSrv[] = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
    m_context->PSSetShaderResources( 3, std::size( nullSrv ), nullSrv );

    return XR_SUCCESS;
}


