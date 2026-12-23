#include "pch.h"
#include "D3D11Effect.h"
#include "LightingResourceLog.h"
#include "D3D11GraphicsEngineBase.h"
#include "Engine.h"
#include "D3D11ShaderManager.h"
#include "GothicAPI.h"
#include "D3D11VertexBuffer.h"
#include "D3D11VShader.h"
#include "D3D11GShader.h"
#include "D3D11PShader.h"
#include "D3D11PipelineStateCache.h"
#include "GSky.h"
#include <DDSTextureLoader.h>
#include "RenderToTextureBuffer.h"
#include "D3D11_Helpers.h"

// TODO: Remove this!
#include "D3D11GraphicsEngine.h"
#include "oCGame.h"
#include "DDSArrayLoader.h"
#include "ThreadPool.h"

constexpr float snowSpeedFactor = 0.15f;

namespace {
    const float2 snowScale( 3.0f, 3.0f );
    const float2 rainScale( 30.0f / 10.0f, 30.0f / 2.0f );

    ID3D11ShaderResourceView* GetSrvFromGfx( GfxTexture* texture ) {
        if ( !texture ) { return nullptr; }
        return D3D11Texture::From( texture )->GetShaderResourceView().Get();
    }

    ID3D11ShaderResourceView* GetSrvFromGfx( GfxVertexBuffer* buffer ) {
        if ( !buffer ) { return nullptr; }
        return D3D11VertexBuffer::From( buffer )->GetShaderResourceView().Get();
    }
}

D3D11Effect::D3D11Effect() {
    RainBufferStatic = nullptr;
    RainBufferDrawFrom = nullptr;
    RainBufferStreamTo = nullptr;
    RainBufferInitial = nullptr;
}

D3D11Effect::~D3D11Effect() {
    RainBufferStatic.reset();
    RainBufferInitial.reset();
    RainBufferDrawFrom.reset();
    RainBufferStreamTo.reset();
}

/** Fills vectors of random raindrop data, split into mutable and immutable parts */
void D3D11Effect::FillRandomRaindropData( std::vector<RainParticleDynamic>& dynamicData, std::vector<RainParticleStatic>& staticData ) {
    /** Base taken from Nvidias Rain-Sample **/

    float radius = Engine::GAPI->GetRendererState().RendererSettings.RainRadiusRange;
    float height = Engine::GAPI->GetRendererState().RendererSettings.RainHeightRange;

    for ( size_t i = 0; i < dynamicData.size(); i++ ) {
        //use rejection sampling to generate random points inside a circle of radius 1 centered at 0, 0
        float SeedX;
        float SeedZ;
        bool pointIsInside = false;
        while ( !pointIsInside ) {
            SeedX = Toolbox::frand() - 0.5f;
            SeedZ = Toolbox::frand() - 0.5f;
            if ( sqrt( SeedX * SeedX + SeedZ * SeedZ ) <= 0.5f )
                pointIsInside = true;
        }
        //save these random locations for reinitializing rain particles that have fallen out of bounds
        SeedX *= radius;
        SeedZ *= radius;
        float SeedY = Toolbox::frand() * height;

        //add some random speed to the particles, to prevent all the particles from following exactly the same trajectory
        //additionally, random speeds in the vertical direction ensure that temporal aliasing is minimized
        float SpeedX = 40.0f * (Toolbox::frand() / 20.0f);
        float SpeedZ = 40.0f * (Toolbox::frand() / 20.0f);
        float SpeedY = 40.0f * (Toolbox::frand() / 10.0f);

        // Mutable data
        RainParticleDynamic& dynamic = dynamicData[i];
        dynamic.position = float3( SeedX + Engine::GAPI->GetCameraPosition().x, SeedY + Engine::GAPI->GetCameraPosition().y, SeedZ + Engine::GAPI->GetCameraPosition().z );
        dynamic.velocity = XMFLOAT3( SpeedX, SpeedY, SpeedZ );

        // Immutable data
        RainParticleStatic& immutable = staticData[i];
        immutable.seed = float3( SeedX, SeedY, SeedZ );
        immutable.randomBrightness = Toolbox::frand();

        //get an integer between 1 and 8 inclusive to decide which of the 8 types of rain textures the particle will use
        short* s = reinterpret_cast<short*>(&immutable.drawMode);
        s[0] = static_cast<short>( floor( Toolbox::frand() * 8 + 1 ) );
        s[1] = static_cast<short>( floor( Toolbox::frand() * 0xFFFF ) ); // Just a random number
    }
}

/** Draws GPU-Based rain */
XRESULT D3D11Effect::DrawRain() {
    D3D11GraphicsEngineBase* e = reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine);
    GothicRendererState& state = Engine::GAPI->GetRendererState();

    // Get shaders
    auto streamOutGS = e->GetShaderManager().GetGShader( GShaderID::GS_ParticleStreamOut );
    auto particleAdvanceVS = e->GetShaderManager().GetVShader( VShaderID::VS_AdvanceRain );
    auto particleVS = e->GetShaderManager().GetVShader( VShaderID::VS_ParticlePointShaded );
    
    bool isSnow = oCGame::GetGame()
        && oCGame::GetGame()->_zCSession_world
        && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()
        && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()->GetWeatherType() == zTWEATHER_SNOW;

    // The weight ramps up from 0, so the async texture load hides behind the fade-in.
    if ( !EnsureRainTextures( isSnow ) ) return XR_SUCCESS;

    auto rainPS = e->GetShaderManager().GetPShader( isSnow ? PShaderID::PS_Rain_Snow : PShaderID::PS_Rain );

    // artificially increase the number of particles for snow, to make it look better.
    // Snowflakes are bigger and slower than raindrops, so we can get away with less particles for rain, but for snow we need more to make it look good.
    UINT numParticles = state.RendererSettings.RainNumParticles;

    static float lastRadius = state.RendererSettings.RainRadiusRange;
    static float lastHeight = state.RendererSettings.RainHeightRange;
    static UINT lastNumParticles = numParticles;
    static bool firstFrame = true;

    // Create resources if not already done
    if ( !RainBufferDrawFrom || lastHeight != state.RendererSettings.RainHeightRange
        || lastRadius != state.RendererSettings.RainRadiusRange ||
        lastNumParticles != numParticles ) {
        RainBufferStatic.reset();
        RainBufferDrawFrom.reset();
        RainBufferStreamTo.reset();
        RainBufferInitial.reset();

        e->CreateVertexBuffer( RainBufferStatic );
        e->CreateVertexBuffer( RainBufferDrawFrom );
        e->CreateVertexBuffer( RainBufferStreamTo );
        e->CreateVertexBuffer( RainBufferInitial );

        // Fill the vectors with random raindrop data
        std::vector<RainParticleDynamic> dynamicParticles( numParticles );
        std::vector<RainParticleStatic> staticParticles( numParticles );
        FillRandomRaindropData( dynamicParticles, staticParticles );

        // Create immutable structured buffer (SRV only, for StructuredBuffer<> access in shaders)
        RainBufferStatic->Init( &staticParticles[0], staticParticles.size() * sizeof( RainParticleStatic ), D3D11VertexBuffer::B_SHADER_RESOURCE, D3D11VertexBuffer::U_IMMUTABLE, D3D11VertexBuffer::CA_NONE, "D3D11Effect::DrawRain::RainBufferStatic", sizeof( RainParticleStatic ) );

        // Create mutable vertexbuffers (position + velocity only)
        RainBufferInitial->Init( &dynamicParticles[0], dynamicParticles.size() * sizeof( RainParticleDynamic ), (D3D11VertexBuffer::EBindFlags)(D3D11VertexBuffer::B_VERTEXBUFFER), D3D11VertexBuffer::U_DEFAULT, D3D11VertexBuffer::CA_NONE, "D3D11Effect::DrawRain::RainBufferInitial" );
        RainBufferDrawFrom->Init( &dynamicParticles[0], dynamicParticles.size() * sizeof( RainParticleDynamic ), (D3D11VertexBuffer::EBindFlags)(D3D11VertexBuffer::B_VERTEXBUFFER | D3D11VertexBuffer::B_STREAM_OUT), D3D11VertexBuffer::U_DEFAULT, D3D11VertexBuffer::CA_NONE, "D3D11Effect::DrawRain::RainBufferDrawFrom" );
        RainBufferStreamTo->Init( &dynamicParticles[0], dynamicParticles.size() * sizeof( RainParticleDynamic ), (D3D11VertexBuffer::EBindFlags)(D3D11VertexBuffer::B_VERTEXBUFFER | D3D11VertexBuffer::B_STREAM_OUT), D3D11VertexBuffer::U_DEFAULT, D3D11VertexBuffer::CA_NONE, "D3D11Effect::DrawRain::RainBufferStreamTo" );

        firstFrame = true;

        LoadRainResources();
    }

    lastHeight = state.RendererSettings.RainHeightRange;
    lastRadius = state.RendererSettings.RainRadiusRange;
    lastNumParticles = numParticles;

    auto velocity = state.RendererSettings.RainGlobalVelocity;
    if ( isSnow ) {
        // make snow a lot slower
        velocity = XMFLOAT3( velocity.x * snowSpeedFactor, velocity.y * snowSpeedFactor, velocity.z * snowSpeedFactor );
    }

    // Update constantbuffer for the advance-VS
    AdvanceRainConstantBuffer acb;
    XMFLOAT3 LightPosition_XMFloat3;
    XMStoreFloat3( &LightPosition_XMFloat3, XMLoadFloat3( &Engine::GAPI->GetSky()->GetAtmoshpereSettings().LightDirection ) * Engine::GAPI->GetSky()->GetAtmoshpereSettings().OuterRadius + Engine::GAPI->GetCameraPositionXM() );
    acb.AR_LightPosition = LightPosition_XMFloat3;
    acb.AR_FPS = state.RendererInfo.FPS;
    acb.AR_Radius = state.RendererSettings.RainRadiusRange;
    acb.AR_Height = state.RendererSettings.RainHeightRange;
    acb.AR_CameraPosition = Engine::GAPI->GetCameraPosition();
    acb.AR_GlobalVelocity = velocity;
    acb.AR_MoveRainParticles = state.RendererSettings.RainMoveParticles ? 1 : 0;
    auto advRainBuf = particleAdvanceVS->GetInputIndex( "AdvanceRainConstantBuffer" );
    auto rainBufAllocation = e->GetConstantBufferPool()->Allocate(&acb, sizeof(acb));
    e->GetConstantBufferPool()->BindVS(advRainBuf, rainBufAllocation);
    e->GetConstantBufferPool()->BindPS(1, rainBufAllocation);

    if ( firstFrame || (state.RendererSettings.RainMoveParticles && !Engine::GAPI->IsGamePaused() && Engine::GAPI->GetDeltaTime() > 0.0f) ) {

        // Use initial-data if we don't have something in the stream-buffers yet
        D3D11VertexBuffer* b = D3D11VertexBuffer::From(firstFrame
            ? RainBufferInitial.get()
            : RainBufferDrawFrom.get());

        firstFrame = false;

        UINT stride = sizeof( RainParticleDynamic );
        UINT offset = 0;

        // Bind buffer to draw from last frame
        e->GetContext()->IASetVertexBuffers( 0, 1, b->GetVertexBuffer().GetAddressOf(), &stride, &offset );

        // Bind immutable particle data as StructuredBuffer SRV for the advance VS
        e->GetContext()->VSSetShaderResources( 1, 1, D3D11VertexBuffer::From( RainBufferStatic.get() )->GetShaderResourceView().GetAddressOf() );

        // Set stream target
        e->GetContext()->SOSetTargets( 1, D3D11VertexBuffer::From( RainBufferStreamTo.get() )->GetVertexBuffer().GetAddressOf(), &offset );

        // Apply shaders
        D3D11PipelineStateCache::SetPixelShader( e->GetContext().Get(), nullptr );
        particleAdvanceVS->Apply();
        streamOutGS->Apply();

        // Rendering points only
        D3D11PipelineStateCache::SetPrimitiveTopology( e->GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_POINTLIST );
        e->SetDefaultStates();
        e->UpdateRenderStates();

        // Advance particle system in VS and stream out the data
        e->GetContext()->DrawInstanced( 1, numParticles, 0, 0 );

        // Unset streamout target
        Microsoft::WRL::ComPtr<ID3D11Buffer> bobjStream;
        e->GetContext()->SOSetTargets( 1, bobjStream.ReleaseAndGetAddressOf(), 0 );

        // Swap buffers
        std::swap( RainBufferDrawFrom, RainBufferStreamTo );
    }

    // ---- Draw the rain ----
    // Set alphablending

    state.BlendState.SetAlphaBlending();
    state.BlendState.SetDirty();

    // Disable depth-write
    state.DepthState.DepthWriteEnabled = false;
    state.DepthState.SetDirty();

    // Disable culling
    state.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    state.RasterizerState.SetDirty();

    // Rendering instances only
    D3D11PipelineStateCache::SetPrimitiveTopology( e->GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP );
    e->UpdateRenderStates();

    // Apply particle shaders
    e->GetContext()->GSSetShader( nullptr, 0, 0 );
    particleVS->Apply();
    rainPS->Apply();

    // Setup constantbuffers
    ParticleGSInfoConstantBuffer gcb = {};
    gcb.CameraPosition = Engine::GAPI->GetCameraPosition();
    gcb.PGS_RainFxWeight = Engine::GAPI->GetRainFXWeight();
    gcb.PGS_RainHeight = state.RendererSettings.RainHeightRange;
    gcb.PGS_RainScale = isSnow ? snowScale : rainScale;

    particleVS->UpdateBuffer("ParticleGSInfo", &gcb, sizeof(gcb));

    ParticlePointShadingConstantBuffer scb = {};
    scb.View = GetRainShadowmapCameraRepl().ViewReplacement;
    scb.Projection = GetRainShadowmapCameraRepl().ProjectionReplacement;
    particleVS->UpdateBuffer("ParticlePointShadingConstantBuffer", &scb, sizeof(scb));

    RainShadowmap->BindToVertexShader( e->GetContext().Get(), 0 );

    // Bind immutable particle data as StructuredBuffer SRV
    e->GetContext()->VSSetShaderResources( 1, 1, D3D11VertexBuffer::From( RainBufferStatic.get() )->GetShaderResourceView().GetAddressOf() );

    // Bind the shadow comparison sampler to the vertex shader at slot 2 (SS_Comp in shader)
    e->GetContext()->VSSetSamplers( 2, 1, m_RainDropShadowSamplerState.GetAddressOf() );

    // Bind view/proj
    e->SetupVS_ExConstantBuffer();

    // Bind droplets
    e->GetContext()->PSSetShaderResources( 0, 1, isSnow
        ? SnowTextureArraySRV.GetAddressOf()
        : RainTextureArraySRV.GetAddressOf() );

    // Draw the vertexbuffer
    {
        UINT stride = sizeof( RainParticleDynamic );
        UINT offset = 0;
        e->GetContext()->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( RainBufferDrawFrom.get() )->GetVertexBuffer().GetAddressOf(), &stride, &offset );
        e->GetContext()->DrawInstanced( 4, numParticles, 0, 0 );
    }

    // Reset this
    D3D11PipelineStateCache::SetPrimitiveTopology( e->GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    e->GetContext()->GSSetShader( nullptr, 0, 0 );
    return XR_SUCCESS;
}

XRESULT D3D11Effect::DrawRain_CS() {
    D3D11GraphicsEngineBase* e = reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine);
    GothicRendererState& state = Engine::GAPI->GetRendererState();

    // Get shaders
    auto advanceRainCS = e->GetShaderManager().GetCShader( CShaderID::CS_AdvanceRain );
    auto particleVS = e->GetShaderManager().GetVShader( VShaderID::VS_ParticlePointShaded );

    bool isSnow = oCGame::GetGame()
        && oCGame::GetGame()->_zCSession_world
        && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()
        && oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()->GetWeatherType() == zTWEATHER_SNOW;
    
    if ( !EnsureRainTextures( isSnow ) ) return XR_SUCCESS;

    auto rainPS = e->GetShaderManager().GetPShader( isSnow ? PShaderID::PS_Rain_Snow : PShaderID::PS_Rain );

    // artificially increase the number of particles for snow, to make it look better.
    // Snowflakes are bigger and slower than raindrops, so we can get away with less particles for rain, but for snow we need more to make it look good.
    UINT numParticles = state.RendererSettings.RainNumParticles;

    static float lastRadius = state.RendererSettings.RainRadiusRange;
    static float lastHeight = state.RendererSettings.RainHeightRange;
    static UINT lastNumParticles = numParticles;

    if ( !RainBufferDrawFrom || lastHeight != state.RendererSettings.RainHeightRange
        || lastRadius != state.RendererSettings.RainRadiusRange ||
        (lastNumParticles + 127) / 128 != (numParticles + 127) / 128 ) {
        RainBufferStatic.reset();
        RainBufferDrawFrom.reset();

        e->CreateVertexBuffer( RainBufferStatic );
        e->CreateVertexBuffer( RainBufferDrawFrom );

        UINT alignedCount = ((numParticles + 127) / 128) * 128;

        // Fill the vectors with random raindrop data
        std::vector<RainParticleDynamic> dynamicParticles( alignedCount );
        std::vector<RainParticleStatic> staticParticles( alignedCount );
        FillRandomRaindropData( dynamicParticles, staticParticles );

        // Create immutable structured buffer (SRV only, for StructuredBuffer<> access in shaders)
        RainBufferStatic->Init( &staticParticles[0], staticParticles.size() * sizeof( RainParticleStatic ), D3D11VertexBuffer::B_SHADER_RESOURCE, D3D11VertexBuffer::U_DEFAULT, D3D11VertexBuffer::CA_NONE, "D3D11Effect::DrawRain_CS::RainBufferStatic", sizeof( RainParticleStatic ) );

        // Create mutable vertexbuffer (position + velocity, with UAV for compute shader access)
        RainBufferDrawFrom->Init( &dynamicParticles[0], dynamicParticles.size() * sizeof( RainParticleDynamic ), (D3D11VertexBuffer::EBindFlags)(D3D11VertexBuffer::B_VERTEXBUFFER | D3D11VertexBuffer::B_UNORDERED_ACCESS), D3D11VertexBuffer::U_DEFAULT, D3D11VertexBuffer::CA_NONE, "D3D11Effect::DrawRain_CS::RainBufferDrawFrom", sizeof( float ) );

        LoadRainResources();
    }

    lastHeight = state.RendererSettings.RainHeightRange;
    lastRadius = state.RendererSettings.RainRadiusRange;
    lastNumParticles = numParticles;

    auto velocity = state.RendererSettings.RainGlobalVelocity;
    if ( isSnow ) {
        // make snow a lot slower
        velocity = XMFLOAT3(velocity.x * snowSpeedFactor, velocity.y * snowSpeedFactor, velocity.z * snowSpeedFactor );
    }

    // Update constantbuffer for the advance-CS
    AdvanceRainConstantBuffer acb;
    XMFLOAT3 LightPosition_XMFloat3;
    XMStoreFloat3( &LightPosition_XMFloat3, XMLoadFloat3( &Engine::GAPI->GetSky()->GetAtmoshpereSettings().LightDirection ) * Engine::GAPI->GetSky()->GetAtmoshpereSettings().OuterRadius + Engine::GAPI->GetCameraPositionXM() );
    acb.AR_LightPosition = LightPosition_XMFloat3;
    acb.AR_FPS = state.RendererInfo.FPS;
    acb.AR_Radius = state.RendererSettings.RainRadiusRange;
    acb.AR_Height = state.RendererSettings.RainHeightRange;
    acb.AR_CameraPosition = Engine::GAPI->GetCameraPosition();
    acb.AR_GlobalVelocity = velocity;
    acb.AR_MoveRainParticles = numParticles;

    auto advRainBuf = advanceRainCS->GetInputIndex( "AdvanceRainConstantBuffer" );
    auto rainBufAllocation = e->GetConstantBufferPool()->Allocate(&acb, sizeof(acb));
    e->GetConstantBufferPool()->BindCS(advRainBuf, rainBufAllocation);
    e->GetConstantBufferPool()->BindPS(1, rainBufAllocation);

    if ( state.RendererSettings.RainMoveParticles && !Engine::GAPI->IsGamePaused() && Engine::GAPI->GetDeltaTime() > 0.0f ) {
        advanceRainCS->Apply();

        e->GetContext()->CSSetShaderResources( 0, 1, D3D11VertexBuffer::From( RainBufferStatic.get() )->GetShaderResourceView().GetAddressOf() );
        e->GetContext()->CSSetUnorderedAccessViews( 0, 1, D3D11VertexBuffer::From( RainBufferDrawFrom.get() )->GetUnorderedAccessView().GetAddressOf(), nullptr );
        e->GetContext()->Dispatch( (numParticles + 127) / 128, 1, 1 );

        // Unbind compute shader elements
        Microsoft::WRL::ComPtr<ID3D11Buffer> emptyBuf;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> emptyUAV;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> emptySRV;
        e->GetContext()->CSSetConstantBuffers( 0, 1, emptyBuf.GetAddressOf() );
        e->GetContext()->CSSetShaderResources( 0, 1, emptySRV.GetAddressOf() );
        e->GetContext()->CSSetUnorderedAccessViews( 0, 1, emptyUAV.GetAddressOf(), nullptr );
        e->GetContext()->CSSetShader( nullptr, nullptr, 0 );
    }

    // ---- Draw the rain ----
    // Set alphablending

    state.BlendState.SetAlphaBlending();
    state.BlendState.SetDirty();

    // Disable depth-write
    state.DepthState.DepthWriteEnabled = false;
    state.DepthState.SetDirty();

    // Disable culling
    state.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    state.RasterizerState.SetDirty();

    // Rendering instances only
    D3D11PipelineStateCache::SetPrimitiveTopology( e->GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP );
    e->UpdateRenderStates();

    // Apply particle shaders
    particleVS->Apply();
    rainPS->Apply();

    // Setup constantbuffers
    ParticleGSInfoConstantBuffer gcb = {};
    gcb.CameraPosition = Engine::GAPI->GetCameraPosition();
    gcb.PGS_RainFxWeight = Engine::GAPI->GetRainFXWeight();
    gcb.PGS_RainHeight = state.RendererSettings.RainHeightRange;
    gcb.PGS_RainScale = isSnow ? snowScale : rainScale;

    particleVS->UpdateBuffer("ParticleGSInfo", &gcb, sizeof(gcb));

    ParticlePointShadingConstantBuffer scb = {};
    scb.View = GetRainShadowmapCameraRepl().ViewReplacement;
    scb.Projection = GetRainShadowmapCameraRepl().ProjectionReplacement;
    particleVS->UpdateBuffer("ParticlePointShadingConstantBuffer", &scb, sizeof(scb));

    RainShadowmap->BindToVertexShader( e->GetContext().Get(), 0 );

    // Bind immutable particle data as StructuredBuffer SRV
    e->GetContext()->VSSetShaderResources( 1, 1, D3D11VertexBuffer::From( RainBufferStatic.get() )->GetShaderResourceView().GetAddressOf() );

    // Bind the shadow comparison sampler to the vertex shader at slot 2 (SS_Comp in shader)
    e->GetContext()->VSSetSamplers( 2, 1, m_RainDropShadowSamplerState.GetAddressOf() );

    // Bind view/proj
    e->SetupVS_ExConstantBuffer();

    // Bind droplets
    e->GetContext()->PSSetShaderResources( 0, 1, isSnow
        ? SnowTextureArraySRV.GetAddressOf()
        : RainTextureArraySRV.GetAddressOf() );

    // Draw the vertexbuffer
    {
        UINT stride = sizeof( RainParticleDynamic );
        UINT offset = 0;
        e->GetContext()->IASetVertexBuffers( 0, 1, D3D11VertexBuffer::From( RainBufferDrawFrom.get() )->GetVertexBuffer().GetAddressOf(), &stride, &offset );
        e->GetContext()->DrawInstanced( 4, numParticles, 0, 0 );
    }

    // Reset primitive topology
    D3D11PipelineStateCache::SetPrimitiveTopology( e->GetContext().Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    return XR_SUCCESS;
}

// Worker-side result; the render thread adopts the array once State leaves Running.
struct D3D11RainTextureJob {
    enum : int { Running, Done, Failed, Cancelled };
    std::atomic<int> State{ Running };
    Microsoft::WRL::ComPtr<ID3D11Texture2D> Tex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> Srv;
};

bool D3D11Effect::EnsureRainTextures( bool snow ) {
    auto& tex = snow ? SnowTextureArray : RainTextureArray;
    auto& srv = snow ? SnowTextureArraySRV : RainTextureArraySRV;
    auto& pending = snow ? SnowTextureJob : RainTextureJob;
    if ( srv ) return true;

    if ( !pending ) {
        if ( !Engine::WorkerThreadPool ) return false;
        auto job = std::make_shared<D3D11RainTextureJob>();
        pending = job;
        // ID3D11Device creation calls are free-threaded; nothing here touches the immediate context.
        Microsoft::WRL::ComPtr<ID3D11Device> device = reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine)->GetDevice();
        Engine::WorkerThreadPool->enqueue( [job, device, snow]( const std::stop_token& token ) {
            if ( token.stop_requested() ) { job->State.store( D3D11RainTextureJob::Cancelled, std::memory_order_release ); return; }
            ZoneScopedN( "LoadRainSnowTextures" );
            Logging::Inf( "Loading {} textures (async)", snow ? "snow-flake" : "rain-drop" );
            const HRESULT hr = snow
                ? LoadTextureArray( device.Get(), R"(\System\GD3D11\Textures\Snowflakes\Snow_)", 256, job->Tex.GetAddressOf(), job->Srv.GetAddressOf() )
                : LoadTextureArray( device.Get(), R"(\System\GD3D11\Textures\Raindrops\cv0_vPositive_)", 370, job->Tex.GetAddressOf(), job->Srv.GetAddressOf() );
            if ( FAILED( hr ) ) Logging::Wrn( "Failed to load the {} texture array", snow ? "snow-flake" : "rain-drop" );
            job->State.store( SUCCEEDED( hr ) ? D3D11RainTextureJob::Done : D3D11RainTextureJob::Failed, std::memory_order_release );
        } );
        return false;
    }

    switch ( pending->State.load( std::memory_order_acquire ) ) {
    case D3D11RainTextureJob::Done:
        tex = std::move( pending->Tex );
        srv = std::move( pending->Srv );
        pending.reset();
        return true;
    case D3D11RainTextureJob::Cancelled:
        pending.reset();   // pool flushed (world change) before it ran: retry next frame
        return false;
    default:
        return false;   // Running, or Failed (logged; kept so it is not retried every frame)
    }
}

XRESULT D3D11Effect::LoadRainResources()
{
    D3D11GraphicsEngineBase* e = reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine);

    if ( !RainShadowmap.get() ) {
        const int s = 2048;
        HRESULT rainHr = S_OK;
        RainShadowmap = std::make_unique<RenderToDepthStencilBuffer>( e->GetDevice().Get(), s, s, DXGI_FORMAT_R16_TYPELESS, &rainHr, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM );
        // Sampled by both lit paths for wetness; a null SRV there reads as fully wet-shadowed.
        // Retried every frame while it is missing, so the failure reports once rather than per frame.
        static bool s_rainReported = false;
        if ( !LightingLog::CheckOnce( rainHr, RainShadowmap->GetShaderResView().Get(), s_rainReported,
            std::format( "Rain shadowmap {}x{} D16_UNORM", s, s ) ) ) {
            RainShadowmap.reset();
        } else {
            SetDebugName( RainShadowmap->GetDepthStencilView().Get(), "RainShadowmap->DepthStencilView" );
            SetDebugName( RainShadowmap->GetShaderResView().Get(), "RainShadowmap->ShaderResView" );
            SetDebugName( RainShadowmap->GetTexture().Get(), "RainShadowmap->Texture" );
        }
    }

    if ( !m_RainDropShadowSamplerState ) {
        // same as in D3D11ShadowMap.cpp
        D3D11_SAMPLER_DESC samplerDesc = {};
        samplerDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
        samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
        samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
        samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        samplerDesc.MipLODBias = 0;
        samplerDesc.MaxAnisotropy = 1;
        samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
        samplerDesc.MinLOD = -FLT_MAX;
        samplerDesc.MaxLOD = FLT_MAX;

        HRESULT hr = e->GetDevice()->CreateSamplerState( &samplerDesc, m_RainDropShadowSamplerState.GetAddressOf() );
        LightingLog::Check( hr, m_RainDropShadowSamplerState.Get(), "Rain-drop shadow comparison sampler" );
        SetDebugName( m_RainDropShadowSamplerState.Get(), "RainDropSamplerState" );
    }

    return XR_SUCCESS;
}

/** Renders the rain-shadowmap */
XRESULT D3D11Effect::DrawRainShadowmap() {
    D3D11GraphicsEngine* e = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine); // TODO: This has to be a cast to D3D11GraphicsEngineBase!
    //D3D11GraphicsEngineBase* e = (D3D11GraphicsEngineBase*)Engine::GraphicsEngine; //RenderShadowmaps to be moved then to D3D11GraphicsEngineBase

    if ( !RainShadowmap ) {
        const int s = 2048;
        HRESULT rainHr = S_OK;
        RainShadowmap = std::make_unique<RenderToDepthStencilBuffer>( e->GetDevice().Get(), s, s,
            DXGI_FORMAT_R16_TYPELESS, &rainHr, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM );
        // Retried every frame while it is missing, so the failure reports once rather than per frame.
        static bool s_rainReported = false;
        if ( !LightingLog::CheckOnce( rainHr, RainShadowmap->GetShaderResView().Get(), s_rainReported,
            std::format( "Rain shadowmap {}x{} D16_UNORM", s, s ) ) ) {
            RainShadowmap.reset();
        } else {
            SetDebugName( RainShadowmap->GetDepthStencilView().Get(), "RainShadowmap->DepthStencilView" );
            SetDebugName( RainShadowmap->GetShaderResView().Get(), "RainShadowmap->ShaderResView" );
            SetDebugName( RainShadowmap->GetTexture().Get(), "RainShadowmap->Texture" );
        }
    }

    if ( !RainShadowmap ) {
        return XR_SUCCESS;
    }

    CameraReplacement& cr = RainShadowmapCameraRepl;

    // Get the section we are currently in
    XMVECTOR p = Engine::GAPI->GetCameraPositionXM();
    XMVECTOR rainVelocity = XMLoadFloat3( &Engine::GAPI->GetRendererState().RendererSettings.RainGlobalVelocity );
    if ( XMVectorGetX( XMVector3LengthSq( rainVelocity ) ) < 0.0001f ) {
        rainVelocity = XMVectorSet( 0, -1, 0, 0 );
    }
    XMVECTOR dir = XMVector3Normalize( rainVelocity * -1.0f );

    // Set the camera height to the highest point in this section
    p += dir * 6000.0f;

    XMVECTOR lookAt = p - dir;

    XMVECTOR forward = XMVector3Normalize( lookAt - p );
    XMVECTOR up = XMVectorSet( 0, 1, 0, 0 );
    if ( fabsf( XMVectorGetX( XMVector3Dot( forward, up ) ) ) > 0.95f ) {
        up = XMVectorSet( 0, 0, 1, 0 );
    }

    // Create shadowmap view-matrix
    XMMATRIX crViewReplacement = XMMatrixLookAtLH( p, lookAt, up );

    const auto size = RainShadowmap->GetSizeX();
    const auto legacySingleShadowMapScaleFactor = Toolbox::GetRecommendedWorldShadowRangeScaleForSize( size );

    XMMATRIX crProjectionReplacement = XMMatrixOrthographicLH(
        size * legacySingleShadowMapScaleFactor,
        size * legacySingleShadowMapScaleFactor,
        1,
        20000.0f
    );

    XMStoreFloat4x4( &cr.ViewReplacement, XMMatrixTranspose( crViewReplacement ) );
    XMStoreFloat4x4( &cr.ProjectionReplacement, XMMatrixTranspose( crProjectionReplacement ) );
    XMStoreFloat3( &cr.PositionReplacement, p );
    XMStoreFloat3( &cr.LookAtReplacement, lookAt );
    
    cr.frustum.BuildOrthographic( crViewReplacement,
        size * legacySingleShadowMapScaleFactor,
        size * legacySingleShadowMapScaleFactor,
        1.0f,
        20000.f );

    if ( !cr.frustum.IsValid() ) {
        // Keep rain occlusion alive even if a custom rain direction produced a degenerate camera basis.
        XMVECTOR fallbackUp = XMVectorSet( 1, 0, 0, 0 );
        crViewReplacement = XMMatrixLookAtLH( p, lookAt, fallbackUp );
        XMStoreFloat4x4( &cr.ViewReplacement, XMMatrixTranspose( crViewReplacement ) );
        cr.frustum.BuildOrthographic( crViewReplacement,
            size * legacySingleShadowMapScaleFactor,
            size * legacySingleShadowMapScaleFactor,
            1.0f,
            20000.f );
    }

    if ( !cr.frustum.IsValid() ) {
        return XR_SUCCESS;
    }

    // Replace gothics camera
    Engine::GAPI->SetCameraReplacementPtr( &cr );

    // Make alpharef a bit more aggressive, to make trees less rain-proof

    float oldAlphaRef = Engine::GAPI->GetRendererState().GraphicsState.FF_AlphaRef;

    Engine::GAPI->GetRendererState().GraphicsState.FF_AlphaRef = -1.0f;

    // Bind the FF-Info to the first PS slot
    auto& PS_Diffuse = e->GetShaderManager().GetPShader( PShaderID::PS_Diffuse );
    if ( PS_Diffuse ) {
        PS_Diffuse->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));
    }

    // Disable stuff like NPCs and usable things as they don't need to cast rain-shadows
    bool oldDrawSkel = Engine::GAPI->GetRendererState().RendererSettings.DrawSkeletalMeshes;
    Engine::GAPI->GetRendererState().RendererSettings.DrawSkeletalMeshes = false;

    // Draw rain-shadowmap

    // Save old rendertargets
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> oldRTV;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> oldDSV;
    e->GetContext()->OMGetRenderTargets( 1, oldRTV.GetAddressOf(), oldDSV.GetAddressOf() );

    // No vegetation: grass would cover the ground in the rain map and kill both the raindrops and the
    // wetness on it (see VS_ParticlePointShaded's IsWet).
    e->RenderShadowmaps( p, RainShadowmap.get(), true, false, nullptr, nullptr, false );

    // Restore old settings
    e->GetContext()->OMSetRenderTargets( 1, oldRTV.GetAddressOf(), oldDSV.Get() );
    Engine::GAPI->GetRendererState().RendererSettings.DrawSkeletalMeshes = oldDrawSkel;
    Engine::GAPI->GetRendererState().GraphicsState.FF_AlphaRef = oldAlphaRef;
    if ( PS_Diffuse ) {
        PS_Diffuse->UpdateBuffer("FFPipelineConstantBuffer", &Engine::GAPI->GetRendererState().GraphicsState, sizeof(Engine::GAPI->GetRendererState().GraphicsState));
    }

    e->SetDefaultStates();

    // Restore gothics camera
    Engine::GAPI->SetCameraReplacementPtr( nullptr );

    return XR_SUCCESS;
}
