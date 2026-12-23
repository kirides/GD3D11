#include "GSky.h"

#include "BaseGraphicsEngine.h"
#include "D3D11Texture.h"
#include "Engine.h"
#include "GMesh.h"
#include "oCGame.h"
#include "zCMaterial.h"
#include "zCMesh.h"
#include "zCPolygon.h"
#include "zCTimer.h"
#include "zCTexture.h"
#include "zCSkyController_Outdoor.h"
#include "zCWorld.h"
#include "zCBspTree.h"
#include "corecrt_io.h"
#include "SkyWeather.h"
#include "Toolbox.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <chrono>

GSky::GSky() {
    Atmosphere.Kr = 0.0075f;
    Atmosphere.Km = 0.0010f;
    Atmosphere.ESun = 20.0f;
    Atmosphere.InnerRadius = 800000;
    Atmosphere.OuterRadius = 900000;
    Atmosphere.Samples = 3;
    Atmosphere.RayleightScaleDepth = 0.18f;
    Atmosphere.G = -0.995f;
    //Atmosphere.WaveLengths = float3(0.65f, 0.57f, 0.475f);
    Atmosphere.WaveLengths = float3( 0.63f, 0.57f, 0.50f );
    Atmosphere.SpherePosition = XMFLOAT3( 0, 0, 0 );
    Atmosphere.SphereOffsetY = -820000;
    Atmosphere.SkyTimeScale = 1.0f;
    XMStoreFloat3( &Atmosphere.LightDirection, XMVector3Normalize( XMVectorSplatOne() ) );

    ZeroMemory( &AtmosphereCB, sizeof( AtmosphereCB ) );
}

GSky::~GSky() {
    for ( unsigned int i = 0; i < SkyTextures.size(); i++ ) {
        SAFE_DELETE( SkyTextures[i] );
    }
}

/** Creates needed resources by the sky */
XRESULT GSky::InitSky() {
    const float sizeX = 500000;
    const float sizeY = 10000;

    SkyPlaneVertices[0].Position = float3( -sizeX, sizeY, -sizeX ); // 0
    SkyPlaneVertices[1].Position = float3( +sizeX, sizeY, -sizeX ); // 1
    SkyPlaneVertices[2].Position = float3( -sizeX, sizeY, +sizeX ); // 2

    SkyPlaneVertices[3].Position = float3( +sizeX, sizeY, -sizeX ); // 1
    SkyPlaneVertices[4].Position = float3( +sizeX, sizeY, +sizeX ); // 3
    SkyPlaneVertices[5].Position = float3( -sizeX, sizeY, +sizeX ); // 2

    const float scale = 20.0f;
    XMFLOAT2 displacement;
    float4 color = float4( 1, 1, 1, 1 );

    // Construct vertices
    // 0
    SkyPlaneVertices[0].TexCoord = float2( displacement );
    SkyPlaneVertices[0].Color = color.ToDWORD();

    // 1
    XMVECTOR xm_displacement = XMLoadFloat2( &displacement );
    XMFLOAT2 SkyPlaneVertices1;
    XMStoreFloat2( &SkyPlaneVertices1, (XMVectorSet( scale, 0, 0, 0 ) + xm_displacement) );
    SkyPlaneVertices[1].TexCoord = SkyPlaneVertices1;
    SkyPlaneVertices[1].Color = color.ToDWORD();

    // 2
    XMFLOAT2 SkyPlaneVertices2;
    XMStoreFloat2( &SkyPlaneVertices2, (XMVectorSet( 0, scale, 0, 0 ) + xm_displacement) );
    SkyPlaneVertices[2].TexCoord = SkyPlaneVertices2;
    SkyPlaneVertices[2].Color = color.ToDWORD();

    // ---

    // 1
    SkyPlaneVertices[3].TexCoord = SkyPlaneVertices1;
    SkyPlaneVertices[3].Color = color.ToDWORD();

    // 3
    XMFLOAT2 SkyPlaneVertices4;
    XMStoreFloat2( &SkyPlaneVertices4, (XMVectorSet( scale, scale, 0, 0 ) + xm_displacement) );
    SkyPlaneVertices[4].TexCoord = SkyPlaneVertices4;
    SkyPlaneVertices[4].Color = color.ToDWORD();

    // 2
    SkyPlaneVertices[5].TexCoord = SkyPlaneVertices2;
    SkyPlaneVertices[5].Color = color.ToDWORD();

    return XR_SUCCESS;
}

/** Returns the skyplane */
MeshInfo* GSky::GetSkyPlane() {
    return SkyPlane.get();
}

/** Adds a sky texture. Sky textures must be in order to make the daytime work */
XRESULT GSky::AddSkyTexture( const std::string& file ) {
    GfxTexture* t;
    XLE( Engine::GraphicsEngine->CreateTexture( &t ) );
    XLE( t->Init( file ) );

    SkyTextures.push_back( t );

    return XR_SUCCESS;
}

/** Loads the sky resources */
XRESULT GSky::LoadSkyResources() {
    SkyDome = std::make_unique<GMesh>();
    SkyDome->LoadMesh( "system\\GD3D11\\meshes\\unitSphere.obj" );

    Logging::Inf( "Loading sky textures..." );

    XLE( Engine::GraphicsEngine->CreateTexture( CloudTexture ) );

#ifdef BUILD_GOTHIC_1_08k
    XLE( CloudTexture->Init( "system\\GD3D11\\Textures\\SkyDay_G1.dds" ) );
#else
    XLE( CloudTexture->Init( "system\\GD3D11\\Textures\\SkyDay.dds" ) );
#endif

    XLE( Engine::GraphicsEngine->CreateTexture( NightTexture ) );

    XLE( NightTexture->Init( "system\\GD3D11\\Textures\\starsh.dds" ) );

    VERTEX_INDEX indices[] = { 0, 1, 2, 3, 4, 5 };
    SkyPlane = std::make_unique<MeshInfo>();
    SkyPlane->Create( SkyPlaneVertices, 6, indices, 6 );

    return XR_SUCCESS;
}

/** Sets the current sky texture */
void GSky::SetSkyTexture( ESkyTexture texture ) {
    XLE( Engine::GraphicsEngine->CreateTexture( CloudTexture ) );

    // Load the specific new texture
    switch ( texture ) {
    case ESkyTexture::ST_NewWorld:
        XLE( CloudTexture->Init( "system\\GD3D11\\Textures\\SkyDay.dds" ) );
        Atmosphere.WaveLengths = float3( 0.63f, 0.57f, 0.50f );
        break;

    case ESkyTexture::ST_OldWorld:
        XLE( CloudTexture->Init( "system\\GD3D11\\Textures\\SkyDay_G1.dds" ) );
        Atmosphere.WaveLengths = float3( 0.54f, 0.56f, 0.60f );
        break;
    }
}

/** Sets the custom cloud sky texture */
void GSky::SetCustomCloudAndNightTexture( int idx, bool isNightTexture, bool isOldWorld ) {
    if ( idx == -1 ) {
        if ( isNightTexture) {
            XLE( Engine::GraphicsEngine->CreateTexture( NightTexture ) );
            XLE( NightTexture->Init( "system\\GD3D11\\Textures\\starsh.dds" ) );
        } else {
            SetSkyTexture( isOldWorld ? ESkyTexture::ST_OldWorld : ESkyTexture::ST_NewWorld );
        }
    } else {
        std::string textureFile; 
        textureFile.append( "system\\GD3D11\\Textures\\CustomSky\\" )
            .append( isNightTexture ? "SkyNight_G" : "SkyDay_G" )
            .append( std::to_string( isOldWorld ? 1 : 2 ) )
            .append( "_" )
            .append( std::to_string( idx ) )
            .append( ".dds" );

        if ( _access( textureFile.c_str(), 0 ) != -1 ) {
            if ( isNightTexture ) {
                XLE( Engine::GraphicsEngine->CreateTexture( NightTexture ) );
                XLE( NightTexture->Init( textureFile ) );
            } else {
                XLE( Engine::GraphicsEngine->CreateTexture( CloudTexture ) );
                XLE( CloudTexture->Init( textureFile ) );
                Atmosphere.WaveLengths = isOldWorld ? float3( 0.54f, 0.56f, 0.60f ) : float3( 0.63f, 0.57f, 0.50f );
            }
        }
    }
}

void GSky::HoldZenTexture( zCTexture*& slot, zCTexture* texture ) {
    if ( slot == texture ) return;
    if ( texture ) zCObject_AddRef( texture );
    zCTexture* old = std::exchange( slot, texture );
    if ( old ) zCObject_Release( old );
}

/** Sets the custom sky texture */
void GSky::SetCustomSkyTexture_ZenGin( bool isNightTexture, zCTexture* texture, bool isOldWorld ) {
    if ( !texture ) {
        if ( isNightTexture ) {
            XLE( Engine::GraphicsEngine->CreateTexture( NightTexture ) );
            XLE( NightTexture->Init( "system\\GD3D11\\Textures\\starsh.dds" ) );
            HoldZenTexture( NightTexture_Zen, nullptr );
        } else {
            SetSkyTexture( isOldWorld ? ESkyTexture::ST_OldWorld : ESkyTexture::ST_NewWorld );
            HoldZenTexture( CloudTexture_Zen, nullptr );
        }
    } else {
        // Drawn every frame from now on, so it needs a reference of its own: the script's may be dropped.
        HoldZenTexture( isNightTexture ? NightTexture_Zen : CloudTexture_Zen, texture );
        if ( !isNightTexture ) {
            Atmosphere.WaveLengths = isOldWorld ? float3( 0.54f, 0.56f, 0.60f ) : float3( 0.63f, 0.57f, 0.50f );
        }
    }
}

void GSky::SetCustomSkyWavelengths( float X, float Y, float Z ) {
    Atmosphere.WaveLengths = float3( X, Y, Z );
}

/** Returns the sky-texture for the passed daytime (0..1) */
void GSky::GetTextureOfDaytime( float time, D3D11Texture** t1, D3D11Texture** t2, float* factor ) {
    if ( !SkyTextures.size() )
        return;

    time -= floor( time ); // Fractionalize, put into 0..1 range

    // Get the index of the current texture
    float index = time * (SkyTextures.size() - 0.5f);

    // Get indices of the current and the next texture
    int i0 = static_cast<int>(index);
    int i1 = static_cast<unsigned int>(index + 1) < SkyTextures.size() ? static_cast<int>(index) + 1 : 0;

    // Calculate weight
    float weight = index - i0;

    *t1 = D3D11Texture::From( SkyTextures[i0] );
    *t2 = D3D11Texture::From( SkyTextures[i1] );
    *factor = weight;
}

/** Renders the sky */
XRESULT GSky::RenderSky() {
    if ( !SkyDome ) {
        XLE( LoadSkyResources() );
    }

    UpdateWeather();

    XMFLOAT3 camPos = Engine::GAPI->GetCameraPosition();
    // Default to the last known-good direction rather than zero: a zero light direction
    // normalizes to the zero vector, which later blows up XMMatrixLookToLH in the shadow
    // cascade code (EyeDirection == 0 assert) when no outdoor sky controller is available.
    XMFLOAT3 LightDir = Atmosphere.LightDirection;

    if ( Engine::GAPI->GetRendererState().RendererSettings.ReplaceSunDirection ) {
        LightDir = Atmosphere.LightDirection;
    } else {
        zCSkyController_Outdoor* sc = oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor();
        if ( sc ) {
            LightDir = sc->GetSunWorldPosition( Atmosphere.SkyTimeScale );
            Atmosphere.LightDirection = LightDir;
        }
    }
    if ( LightDir.x == 0.0f && LightDir.y == 0.0f && LightDir.z == 0.0f ) {
        // Still degenerate (e.g. very first frame, before any valid direction was ever seen).
        // Fall back to a fixed, arbitrary-but-non-zero direction instead of crashing downstream.
        LightDir = XMFLOAT3( 0.0f, -1.0f, 0.0f );
    }
    XMStoreFloat3( &LightDir, XMVector3Normalize( XMLoadFloat3( &LightDir ) ) );
    //Atmosphere.SpherePosition.y = -Atmosphere.InnerRadius;

    Atmosphere.SpherePosition.x = 0;//Engine::GAPI->GetLoadedWorldInfo()->MidPoint.x;
    Atmosphere.SpherePosition.z = 0;//Engine::GAPI->GetLoadedWorldInfo()->MidPoint.y;
    Atmosphere.SpherePosition.y = 0;//Engine::GAPI->GetLoadedWorldInfo()->LowestVertex - Atmosphere.InnerRadius;

    XMFLOAT3 sp = camPos;
    sp.y += Atmosphere.SphereOffsetY;

    // Fill atmosphere buffer for this frame
    AtmosphereCB.AC_CameraPos = XMFLOAT3( 0, -Atmosphere.SphereOffsetY, 0 );
    AtmosphereCB.AC_Time = Engine::GAPI->GetTimeSeconds();
    AtmosphereCB.AC_LightPos = LightDir;
    AtmosphereCB.AC_CameraHeight = -Atmosphere.SphereOffsetY;
    AtmosphereCB.AC_InnerRadius = Atmosphere.InnerRadius;
    AtmosphereCB.AC_OuterRadius = Atmosphere.OuterRadius;
    AtmosphereCB.AC_nSamples = Atmosphere.Samples;
    AtmosphereCB.AC_fSamples = static_cast<float>(AtmosphereCB.AC_nSamples);

    // Overcast thickens the haze (Km) and dims the sun (ESun); the persistent settings stay untouched
    const float overcast = GetOvercast();
    const float km = Atmosphere.Km * ( 1.0f + 2.0f * overcast );
    const float eSun = Atmosphere.ESun * ( 1.0f - 0.4f * overcast );
    AtmosphereCB.AC_Kr4PI = Atmosphere.Kr * 4 * XM_PI;
    AtmosphereCB.AC_Km4PI = km * 4 * XM_PI;
    AtmosphereCB.AC_KrESun = Atmosphere.Kr * eSun;
    AtmosphereCB.AC_KmESun = km * eSun;
    // Indoor levels have no atmosphere: without this the ground scattering adds blue daylight haze to distant walls.
    if ( Engine::GAPI->IsIndoorWorld() ) {
        AtmosphereCB.AC_Kr4PI = AtmosphereCB.AC_Km4PI = 0.0f;
        AtmosphereCB.AC_KrESun = AtmosphereCB.AC_KmESun = 0.0f;
    }
    AtmosphereCB.AC_Weather = float4( overcast, GetWeatherTint().x, GetWeatherTint().y, GetWeatherTint().z );

    AtmosphereCB.AC_Scale = 1.0f / (AtmosphereCB.AC_OuterRadius - AtmosphereCB.AC_InnerRadius);
    AtmosphereCB.AC_RayleighScaleDepth = Atmosphere.RayleightScaleDepth;
    AtmosphereCB.AC_RayleighOverScaleDepth = AtmosphereCB.AC_Scale / AtmosphereCB.AC_RayleighScaleDepth;
    AtmosphereCB.AC_g = Atmosphere.G;
    AtmosphereCB.AC_Wavelength = Atmosphere.WaveLengths;
    AtmosphereCB.AC_SpherePosition = sp;
    if ( !Engine::GAPI->GetRendererState().RendererSettings.EnableRainEffects ) {
        AtmosphereCB.AC_SceneWettness = 0.f;
    } else {
        AtmosphereCB.AC_SceneWettness = Engine::GAPI->GetSceneWetness();
    }
    AtmosphereCB.AC_RainFXWeight = Engine::GAPI->GetRainFXWeight();

    UpdateTimeOfDayGrade();

    //Engine::GraphicsEngine->DrawSky();

    // Extract fog settings
    /*zCSkyController_Outdoor* sky = oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor();
    Engine::GAPI->GetRendererState().GraphicsState.FF_FogColor = float3(sky->GetMasterState()->FogColor / 255.0f);
    Engine::GAPI->GetRendererState().GraphicsState.FF_FogNear = 0.3f * sky->GetMasterState()->FogDist; // That 0.3f is hardcoded in gothic
    Engine::GAPI->GetRendererState().GraphicsState.FF_FogFar = sky->GetMasterState()->FogDist;
    */
    return XR_SUCCESS;
}

/** Returns the loaded sky-Dome */
GMesh* GSky::GetSkyDome() {
    return SkyDome.get();
}

/** Returns the current sky-light color */
float4 GSky::GetSkylightColor() {
    zCSkyController_Outdoor* sc = oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor();
    return float4( 1, 1, 1, 1 );
}

/** Returns the cloud texture */
GfxTexture* GSky::GetCloudTextureGfx() {
    if ( CloudTexture_Zen ) {
        if ( CloudTexture_Zen->CacheIn( -1 ) == zRES_CACHED_IN ) {
            if ( MyDirectDrawSurface7* dds7 = CloudTexture_Zen->GetSurface() ) {
                return dds7->GetEngineTexture();
            }
        }
    }
    return CloudTexture.get();
}

/** Returns the night texture */
GfxTexture* GSky::GetNightTextureGfx() {
    if ( NightTexture_Zen ) {
        if ( NightTexture_Zen->CacheIn( -1 ) == zRES_CACHED_IN ) {
            if ( MyDirectDrawSurface7* dds7 = NightTexture_Zen->GetSurface() ) {
                return dds7->GetEngineTexture();
            }
        }
    }
    return NightTexture.get();
}

/** Returns the cloud texture */
D3D11Texture* GSky::GetCloudTexture() {
    return D3D11Texture::From( GetCloudTextureGfx() );
}

/** Returns the cloud texture */
D3D11Texture* GSky::GetNightTexture() {
    return D3D11Texture::From( GetNightTextureGfx() );
}

// The scale equation calculated by Vernier's Graphical Analysis
float AC_Escale( float fCos, float rayleighScaleDepth ) {
    float x = 1.0f - fCos;
    return rayleighScaleDepth * exp( -0.00287f + x * (0.459f + x * (3.83f + x * (-6.80f + x * 5.25f))) );
}

// Calculates the Mie phase function
float AC_getMiePhase( float fCos, float fCos2, float g, float g2 ) {
    return 1.5f * ((1.0f - g2) / (2.0f + g2)) * (1.0f + fCos2) / pow( abs( 1.0f + g2 - 2.0f * g * fCos ), 1.5f );
}

// Calculates the Rayleigh phase function
float AC_getRayleighPhase( float fCos2 ) {
    //return 1.0;
    return 0.75f + 0.75f * fCos2;
}
// Returns the near intersection point of a line and a sphere
float AC_getNearIntersection( FXMVECTOR v3Pos, FXMVECTOR v3Ray, float fDistance2, float fRadius2 ) {
    float B;
    XMStoreFloat( &B, XMVector3Dot( v3Pos, v3Ray ) * 2.0f );
    float C = fDistance2 - fRadius2;
    float fDet = std::max( 0.0f, B * B - 4.0f * C );
    return 0.5f * (-B - sqrt( fDet ));
}
// Returns the far intersection point of a line and a sphere
float AC_getFarIntersection( FXMVECTOR v3Pos, FXMVECTOR v3Ray, float fDistance2, float fRadius2 ) {
    float B;
    XMStoreFloat( &B, XMVector3Dot( v3Pos, v3Ray ) * 2.0f );
    float C = fDistance2 - fRadius2;
    float fDet = std::max( 0.0f, B * B - 4.0f * C );
    return 0.5f * (-B + sqrt( fDet ));
}

/** Returns the current sun color */
float3 GSky::GetSunColor() {
    XMVECTOR LightPos = XMVectorSet( AtmosphereCB.AC_LightPos.x, AtmosphereCB.AC_LightPos.y, AtmosphereCB.AC_LightPos.z, 0.0f );
    XMVECTOR camPos = XMVectorSet( AtmosphereCB.AC_CameraPos.x, AtmosphereCB.AC_CameraPos.y, AtmosphereCB.AC_CameraPos.z, 0.0f );

    XMVECTOR wPos = (LightPos * AtmosphereCB.AC_OuterRadius) + XMLoadFloat3( &Atmosphere.SpherePosition );
    XMVECTOR vPos = wPos - XMVectorSet( AtmosphereCB.AC_SpherePosition.x, AtmosphereCB.AC_SpherePosition.y, AtmosphereCB.AC_SpherePosition.z, 0 );
    XMVECTOR vRay = vPos - camPos;

    float fFar;
    XMStoreFloat( &fFar, XMVector3Length( vRay ) );
    vRay /= fFar;

    // Calculate the ray's starting position, then calculate its scattering offset
    float fDepth = exp( AtmosphereCB.AC_RayleighOverScaleDepth * (AtmosphereCB.AC_InnerRadius - AtmosphereCB.AC_CameraHeight) );
    float fStartAngle;
    XMStoreFloat( &fStartAngle, XMVector3Dot( vRay, camPos ) / XMVector3Length( camPos ) );
    float fStartOffset = fDepth * AC_Escale( fStartAngle, AtmosphereCB.AC_RayleighScaleDepth );

    // Initialize the scattering loop variables
    float fSampleLength = fFar / AtmosphereCB.AC_fSamples;
    float fScaledLength = fSampleLength * AtmosphereCB.AC_Scale;
    XMVECTOR vSampleRay = vRay * fSampleLength;
    XMVECTOR vSamplePoint = camPos + vSampleRay * 0.5f;

    constexpr XMVECTORF32 Four_XMV = { 4, 4, 4, 0 };
    XMVECTOR vInvWavelength = XMQuaternionInverse( XMVectorPow( XMVectorSet( AtmosphereCB.AC_Wavelength.x, AtmosphereCB.AC_Wavelength.y, AtmosphereCB.AC_Wavelength.z, 0 ), Four_XMV ) );

    // Now loop through the sample rays
    XMVECTOR vFrontColor = XMVectorZero();
    float fHeight_float;
    float fLightAngle;
    float fCameraAngle;
    for ( int i = 0; i < AtmosphereCB.AC_nSamples; i++ ) {
        XMVECTOR fHeight = XMVector3Length( vSamplePoint );
        XMStoreFloat( &fHeight_float, fHeight );
        float fDepth = exp( AtmosphereCB.AC_RayleighOverScaleDepth * (AtmosphereCB.AC_InnerRadius - fHeight_float) );
        XMStoreFloat( &fLightAngle, XMVector3Dot( LightPos, vSamplePoint ) / fHeight );
        XMStoreFloat( &fCameraAngle, XMVector3Dot( vRay, vSamplePoint ) / fHeight );
        float fScatter = (fStartOffset + fDepth * (AC_Escale( fLightAngle, AtmosphereCB.AC_RayleighScaleDepth ) - AC_Escale( fCameraAngle, AtmosphereCB.AC_RayleighScaleDepth )));

        XMVECTOR vAttenuate = XMVectorExp( -fScatter * vInvWavelength * AtmosphereCB.AC_Kr4PI + XMVectorSet( AtmosphereCB.AC_Km4PI, AtmosphereCB.AC_Km4PI, AtmosphereCB.AC_Km4PI, 0 ) );
        vFrontColor += vAttenuate * fDepth * fScaledLength * 2;
        vSamplePoint += vSampleRay;
    }

    // Finally, scale the Mie and Rayleigh colors and set up the varying variables for the pixel shader
    XMVECTOR c0 = vFrontColor * vInvWavelength * AtmosphereCB.AC_KrESun;
    XMVECTOR c1 = vFrontColor * AtmosphereCB.AC_KmESun;
    XMVECTOR vDirection = camPos - vPos;

    float fCos;
    XMStoreFloat( &fCos, XMVector3Dot( LightPos, vDirection ) / XMVector3Length( vDirection ) );

    XMFLOAT3 suncolor_convert;
    float fCos2 = fCos * fCos;
    XMStoreFloat3( &suncolor_convert, AC_getRayleighPhase( fCos2 ) * c0 + AC_getMiePhase( fCos, fCos2, AtmosphereCB.AC_g, AtmosphereCB.AC_g * AtmosphereCB.AC_g ) * c1 );

    float3 suncolor_return;
    suncolor_return = suncolor_convert;
    return suncolor_return;
}

/** Port of the planets[1] half of zCSkyControler_Outdoor::RenderPlanets (ZenGin/_dieter/zSky_Outdoor.cpp
    :1724). The fixed-function sky draws each planet as a camera-facing 100x100-unit quad
    (zCMesh::CreateQuadMesh), screen-projected from the planet's DIRECTION and back-projected onto that ray at
    view depth `planet.size` (zCMesh::RenderDecal) - so `size` is a depth, and a bigger `size` means a SMALLER
    moon. Resolved here to a screen-space rect the atmospheric-scattering sky's pixel shader can composite,
    which costs no extra draw at all. Every "moon not visible" branch RenderPlanets takes (below the horizon,
    behind the camera, faded to nothing) returns the default, i.e. Texture == nullptr => skip.

    Deliberately moon-only: the scattering dome already renders the sun as the Mie forward-scattering lobe, so
    also stamping the fixed-function sun sprite on top would double it. */
MoonLightInfo GSky::GetMoonLight() {
    // Direct moonlight stays small next to the night base; the fill keeps unlit faces off pure black.
    constexpr float kMoonLightStrength = 0.14f;
    constexpr XMFLOAT3 kNightFillColor = { 0.34f * 0.035f, 0.40f * 0.035f, 0.52f * 0.035f };

    MoonLightInfo out;
    zCSkyController_Outdoor* sc = ( oCGame::GetGame() && oCGame::GetGame()->_zCSession_world )
        ? oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor() : nullptr;
    if ( !sc ) return out;

    const XMFLOAT3 moonWS = sc->GetMoonWorldPosition( Atmosphere.SkyTimeScale );
    XMStoreFloat3( &out.Direction, XMVector3Normalize( XMLoadFloat3( &moonWS ) ) );
    out.AboveHorizonFade = std::clamp( out.Direction.y * 4.0f, 0.0f, 1.0f );

    auto* worldInfo = Engine::GAPI->GetLoadedWorldInfo();
    if ( worldInfo && worldInfo->BspTree && worldInfo->BspTree->GetBspTreeMode() == zBSP_MODE_INDOOR )
        return out;

    const float sunHeight = AtmosphereCB.AC_LightPos.y;
    const float night = std::clamp( -sunHeight * 4.0f, 0.0f, 1.0f );
    const float fog = std::clamp( 1.0f - ( 1.0f - out.Direction.y ) * sc->GetResultFogScale(), 0.0f, 1.0f );
    const float rain = std::clamp( sc->GetRainFXWeight(), 0.0f, 1.0f );
    auto smoothFade = []( float v ) { v = std::clamp( v, 0.0f, 1.0f ); return v * v * ( 3.0f - 2.0f * v ); };

    // The moon takes over from 19:30 and hands back at 04:30 (15-minute fades), after the sun has set.
    const float hour = fmodf( sc->GetMasterTime() * 24.0f + 12.0f, 24.0f );
    constexpr float kFadeHours = 0.25f;
    float moonTime = 0.0f;
    if ( hour >= 19.5f ) moonTime = smoothFade( ( hour - 19.5f ) / kFadeHours );
    else if ( hour < 4.5f ) moonTime = 1.0f - smoothFade( ( hour - 4.25f ) / kFadeHours );
    const float moonVisibility = moonTime * smoothFade( out.Direction.y / 0.12f ) * smoothFade( -sunHeight / 0.05f )
        * ( 1.0f - std::clamp( rain * 2.0f, 0.0f, 1.0f ) );

    out.IsMainLight = moonVisibility > 0.001f;
    out.Intensity = kMoonLightStrength * moonVisibility;
    out.Tint = GradeNightColor( out.Tint );   // a configured day kind's night window colours the moonlight
    out.LightColor = XMFLOAT3( out.Tint.x * out.Intensity, out.Tint.y * out.Intensity, out.Tint.z * out.Intensity );
    const XMFLOAT3 nightFill = GradeNightColor( kNightFillColor );
    out.NightFill = XMFLOAT3( nightFill.x * night, nightFill.y * night, nightFill.z * night );
    // ZenGin's lightning flash (ADDSMOOTH on outdoor polys) rides the same outdoor fill, so every backend gets it
    if ( sc->IsLightningFlashing() ) {
        constexpr XMFLOAT3 kLightningFlash = { 0.55f, 0.60f, 0.70f };
        out.NightFill = XMFLOAT3( out.NightFill.x + kLightningFlash.x, out.NightFill.y + kLightningFlash.y, out.NightFill.z + kLightningFlash.z );
    }
    out.GlintVisibility = out.AboveHorizonFade * night * fog * ( 1.0f - rain );
    out.DiscVisibility = out.AboveHorizonFade * fog * ( 1.0f - rain );
    return out;
}

XMFLOAT3 GSky::GetMainLightDirection() {
    const MoonLightInfo moon = GetMoonLight();
    if ( moon.IsMainLight ) return moon.Direction;
    const auto& sun = AtmosphereCB.AC_LightPos;
    return XMFLOAT3( sun.x, sun.y, sun.z );
}

bool GSky::IsMainLightUp() {
    return AtmosphereCB.AC_LightPos.y > 0.0f || GetMoonLight().IsMainLight;
}

bool GSky::AreLowCloudsVisible() {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( !settings.EnableLowClouds || !settings.DrawFog ) return false;
    auto* worldInfo = Engine::GAPI->GetLoadedWorldInfo();
    if ( !worldInfo || !worldInfo->BspTree || worldInfo->BspTree->GetBspTreeMode() != zBSP_MODE_OUTDOOR ) return false;
    if ( worldInfo->WorldName == "DRAGONISLAND" ) return false;   // Irdorath's sky has no room for valley clouds
    // The shader has faded them out completely by here
    return Engine::GAPI->GetRainFXWeight() < 0.90f && Engine::GAPI->GetFogOverride() < 0.55f;
}

void GSky::FillLowCloudConstants( LowCloudConstantBuffer& cb ) {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    cb = {};

    const XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    XMStoreFloat4x4( &cb.LC_InvView, XMMatrixInverse( nullptr, view ) );
    const XMFLOAT4X4& proj = Engine::GAPI->GetProjectionMatrix();
    cb.LC_InvProj = XMFLOAT2( 1.0f / proj._11, 1.0f / proj._22 );
    cb.LC_Time = Engine::GAPI->GetTimeSeconds();
    // A temporal resolve averages the changing jitter away; without one it stays fixed so it doesn't crawl
    cb.LC_Frame = settings.GetIsTAAEnabled() ? static_cast<float>( Engine::GAPI->GetFrameNumber() % 64 ) : 0.0f;
    cb.LC_CameraPos = Engine::GAPI->GetCameraPosition();

    // Clouds rest on the fog height and take the fog's color, a fog zone's own color while one is active
    const float fogOverride = std::clamp( Engine::GAPI->GetFogOverride(), 0.0f, 1.0f );
    cb.LC_FogHeight = settings.FogHeight;
    cb.LC_FogOverride = fogOverride;
    const XMFLOAT3 weatherFog = GetGradedFogColorMod( settings.FogColorMod );
    XMStoreFloat3( &cb.LC_FogColor, fogOverride > 0.0f ? Engine::GAPI->GetFogColor() : XMLoadFloat3( &weatherFog ) );

    // Only the direct sun light takes the time-of-day sun hue. The cloud bodies are lit by the sky and the haze (the
    // graded fog colour above), so grading their base colour too turned whole banks tan and brown in the afternoon, and
    // the built-in sunset ramp on top of the graded hue warmed the sun twice.
    cb.LC_DayColor = settings.LowCloudDayColor;
    cb.LC_SunDayColor = GradeSunColor( settings.LowCloudDayColor );
    cb.LC_SunGraded = ToDGrade.Active ? 1.0f : 0.0f;
    cb.LC_RainColor = XMFLOAT3( 0.70f, 0.70f, 0.70f );
    cb.LC_NightColor = GradeNightColor( XMFLOAT3( 0.50f, 0.55f, 0.55f ) );
    // Clear days thin the clouds only while the weather model runs; otherwise density is the user's
    cb.LC_Density = settings.LowCloudDensity * ( IsWeatherActive() ? 0.6f + 1.6f * GetOvercast() : 1.0f );
    cb.LC_Overcast = GetOvercast();
    cb.LC_Scale = settings.LowCloudScale;
    cb.LC_HeightScale = settings.LowCloudHeight;
    cb.LC_DistanceScale = settings.LowCloudDistance;
    cb.LC_Speed = settings.LowCloudSpeed;
    cb.LC_SunLight = settings.LowCloudSunLight;

    // Our height fog doesn't darken its night color per world (MarcoMarwin's does), so the veil matches it as is
    cb.LC_NightFogBrightness = 1.0f;

    // Sun and moon take turns by game hour (sun 04:30-19:30), each fading over 15 minutes
    zCSkyController_Outdoor* sc = ( oCGame::GetGame() && oCGame::GetGame()->_zCSession_world )
        ? oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor() : nullptr;
    float sunTime = AtmosphereCB.AC_LightPos.y > 0.0f ? 1.0f : 0.0f;
    float moonTime = 1.0f - sunTime;
    if ( sc ) {
        auto fade = []( float v ) { v = std::clamp( v, 0.0f, 1.0f ); return v * v * ( 3.0f - 2.0f * v ); };
        const float hour = fmodf( sc->GetMasterTime() * 24.0f + 12.0f, 24.0f );
        sunTime = 0.0f;
        moonTime = 0.0f;
        if ( hour >= 4.5f && hour < 19.5f ) {
            sunTime = hour < 4.75f ? fade( ( hour - 4.5f ) / 0.25f ) : ( hour >= 19.25f ? 1.0f - fade( ( hour - 19.25f ) / 0.25f ) : 1.0f );
        } else if ( hour >= 19.5f ) {
            moonTime = fade( ( hour - 19.5f ) / 0.25f );
        } else {
            moonTime = hour >= 4.25f ? 1.0f - fade( ( hour - 4.25f ) / 0.25f ) : 1.0f;
        }
    }
    const float rainFade = 1.0f - std::clamp( Engine::GAPI->GetRainFXWeight() * 2.0f, 0.0f, 1.0f );
    cb.LC_SunVisibility = sunTime * rainFade;
    cb.LC_MoonVisibility = moonTime * rainFade;
    const MoonLightInfo moon = GetMoonLight();
    cb.LC_MoonDir = moon.Direction;

    // Screen positions keep the discs visible through thin cloud
    const XMMATRIX viewT = XMMatrixTranspose( view );
    const XMMATRIX projT = XMMatrixTranspose( XMLoadFloat4x4( &proj ) );
    const XMVECTOR camPos = Engine::GAPI->GetCameraPositionXM();
    auto project = [&]( const XMFLOAT3& dir, float visibility ) {
        const XMVECTOR world = camPos + XMVector3Normalize( XMLoadFloat3( &dir ) ) * AtmosphereCB.AC_OuterRadius;
        XMFLOAT3 viewPos, clip;
        XMStoreFloat3( &viewPos, XMVector3TransformCoord( world, viewT ) );
        XMStoreFloat3( &clip, XMVector3TransformCoord( XMVector3TransformCoord( world, viewT ), projT ) );
        if ( viewPos.z <= 0.0f ) return XMFLOAT4( -10.0f, -10.0f, 0.0f, 0.0f );
        return XMFLOAT4( clip.x * 0.5f + 0.5f, clip.y * -0.5f + 0.5f, visibility, 0.0f );
    };
    const auto& sunDir = AtmosphereCB.AC_LightPos;
    cb.LC_SunScreen = project( XMFLOAT3( sunDir.x, sunDir.y, sunDir.z ), cb.LC_SunVisibility );
    cb.LC_MoonScreen = project( moon.Direction, cb.LC_MoonVisibility );
}

MoonSpriteInfo GSky::ResolveMoonSprite( const INT2& resolution ) {
    MoonSpriteInfo out;

    auto* worldInfo = Engine::GAPI->GetLoadedWorldInfo();
    if ( !worldInfo || !worldInfo->MainWorld ) return out;
    zCSkyController_Outdoor* sc = worldInfo->MainWorld->GetSkyControllerOutdoor();
    if ( !sc ) return out;

    zCSkyPlanet* moon = sc->GetPlanet( 1 );
    if ( !moon || !moon->mesh || moon->size <= 0.0f ) return out;

    // Direction: same time remap + rotation the FF sky uses, via this mod's own patched angle math
    // (GetMoonWorldPosition mirrors GetSunWorldPosition / FixMoonWorldPosition), so the moon stays in step
    // with the sun and with our SkyTimeScale setting.
    XMFLOAT3 dirWS = sc->GetMoonWorldPosition( Atmosphere.SkyTimeScale );
    const float dot = dirWS.y;      // RenderPlanets' `dot`: the planet's height over the horizon

    // RenderPlanets: `if (dot < -0.5) { if (i==1) continue; ... }` - the moon is simply not drawn.
    if ( dot < -0.5f ) return out;

    // Tint: color0 near the horizon -> color1 high up, both RGBA in 0..255. RenderPlanets' d0/d1 window.
    constexpr float d1 = 0.2f;
    constexpr float d0 = -0.3f;
    XMFLOAT4 res;
    if ( dot < d0 ) {
        return out;                 // `else continue;` for the moon
    } else if ( dot > d1 ) {
        res = moon->color1;
    } else {
        const float t = 1.0f - ( ( d1 - dot ) / ( d1 - d0 ) );
        res.x = moon->color0.x + t * ( moon->color1.x - moon->color0.x );
        res.y = moon->color0.y + t * ( moon->color1.y - moon->color0.y );
        res.z = moon->color0.z + t * ( moon->color1.z - moon->color0.z );
        res.w = moon->color0.w + t * ( moon->color1.w - moon->color0.w );
    }

    // Foggy days fade the planets out, and rain hides them entirely. Both verbatim from RenderPlanets.
    res.w -= ( 1.0f - dot ) * sc->GetResultFogScale() * 255.0f;
    res.w *= 1.0f - sc->GetRainFXWeight();
    if ( res.w <= 0.0f ) return out;

    // Texture: whatever frame the material currently holds (GetAniTexture, so a texture-animated moon varies
    // night to night on its own). Poly 0 carries the material - CreateQuadMesh builds exactly one.
    zCMesh* mesh = moon->mesh;
    if ( mesh->GetNumPolygons() <= 0 ) return out;
    zCPolygon** polys = mesh->GetPolygons();
    if ( !polys || !polys[0] ) return out;
    zCMaterial* mat = polys[0]->GetMaterial();
    if ( !mat ) return out;
    zCTexture* tex = mat->GetAniTexture();
    if ( !tex || tex->CacheIn( -1 ) != zRES_CACHED_IN ) return out;

    // Placement. Uses the same transform convention as the god-ray sun projection (transpose, then
    // XMVector3TransformCoord) - that one is GPU-verified, so don't re-derive it. The sprite's screen rect is
    // computed by projecting the quad's CENTRE and its two EDGE midpoints rather than by deriving a focal
    // length from the projection matrix: convention-agnostic, and it reproduces RenderDecal's geometry
    // (half-extent 50 at view depth `size`) exactly.
    XMMATRIX view = XMMatrixTranspose( Engine::GAPI->GetViewMatrixXM() );
    XMMATRIX proj = XMMatrixTranspose( XMLoadFloat4x4( &Engine::GAPI->GetProjectionMatrix() ) );

    XMVECTOR worldPos = XMLoadFloat3( &dirWS ) * AtmosphereCB.AC_OuterRadius;
    worldPos += Engine::GAPI->GetCameraPositionXM();

    XMFLOAT3 viewPos;
    XMStoreFloat3( &viewPos, XMVector3TransformCoord( worldPos, view ) );
    if ( viewPos.z <= 0.0f ) return out;      // RenderPlanets' `if (posCS[VZ] > 0)` guard

    // Put the quad where RenderDecal puts it: on the same view ray, at view depth `size`.
    const float scale = moon->size / viewPos.z;
    const XMVECTOR centreView = XMVectorSet( viewPos.x * scale, viewPos.y * scale, moon->size, 1.0f );
    constexpr float kQuadHalfExtent = 50.0f;   // CreateQuadMesh spans -50..+50 on both axes
    const XMVECTOR edgeYView = XMVectorAdd( centreView, XMVectorSet( 0.0f, kQuadHalfExtent, 0.0f, 0.0f ) );

    XMFLOAT3 c, ey;
    XMStoreFloat3( &c, XMVector3TransformCoord( centreView, proj ) );
    XMStoreFloat3( &ey, XMVector3TransformCoord( edgeYView, proj ) );

    const float w = static_cast<float>( resolution.x );
    const float h = static_cast<float>( resolution.y );
    out.CenterPx[0] = ( c.x * 0.5f + 0.5f ) * w;
    out.CenterPx[1] = ( c.y * -0.5f + 0.5f ) * h;

    // Derived from the Y edge only and reused for both axes: zCCamera's fovV = fovH*(ydim/xdim) (a
    // degree-linear, not tan-linear, approximation) makes proj._11 and proj._22 disagree off 4:3, so
    // per-axis half-sizes stretched the sprite with screen aspect. This keeps it a uniform square.
    const float halfSizePx = std::abs( ey.y - c.y ) * 0.5f * h;
    out.HalfSizePx[0] = halfSizePx;
    out.HalfSizePx[1] = halfSizePx;
    if ( halfSizePx < 0.5f ) return out;   // sub-pixel: nothing to draw

    // Parallactic tilt: RenderDecal is screen-locked (never rotates), but a real moon's "up" tracks world-up
    // projected onto the sky at its position. Build that tangent-space up axis and measure its on-screen tilt.
    constexpr XMVECTORF32 kWorldUp = { 0.0f, 1.0f, 0.0f, 0.0f };
    const XMVECTOR dirV = XMLoadFloat3( &dirWS );
    XMVECTOR rightAxisWorld = XMVector3Cross( kWorldUp, dirV );
    if ( XMVectorGetX( XMVector3LengthSq( rightAxisWorld ) ) > 1e-6f ) {   // else: moon at the zenith, singular
        rightAxisWorld = XMVector3Normalize( rightAxisWorld );
        const XMVECTOR upAxisWorld = XMVector3Cross( dirV, rightAxisWorld );
        const XMVECTOR upAxisView = XMVector3TransformNormal( upAxisWorld, view );

        const XMVECTOR tiltPointView = XMVectorAdd( centreView, XMVectorScale( upAxisView, kQuadHalfExtent ) );
        XMFLOAT3 tiltNdc;
        XMStoreFloat3( &tiltNdc, XMVector3TransformCoord( tiltPointView, proj ) );

        const float dx = ( tiltNdc.x - c.x ) * w;
        const float dy = ( tiltNdc.y - c.y ) * -h;
        if ( dx != 0.0f || dy != 0.0f )
            out.RotationAngle = atan2f( dx, -dy );
    }

    out.Texture = tex;
    out.Color[0] = res.x / 255.0f;
    out.Color[1] = res.y / 255.0f;
    out.Color[2] = res.z / 255.0f;
    out.Color[3] = std::min( res.w / 255.0f, 1.0f );
    return out;
}

namespace {
    float Saturate( float v ) { return std::clamp( v, 0.0f, 1.0f ); }
    float Smoothstep( float a, float b, float x ) {
        float t = Saturate( ( x - a ) / ( b - a ) );
        return t * t * ( 3.0f - 2.0f * t );
    }

    /** 0 or 1 for the layer a sky texture name belongs to ("LAYER0"/"LAYER1"), -1 if unknown. */
    int SkyLayerOfName( std::string_view name ) {
        std::string up( name );
        for ( char& c : up ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
        if ( up.find( "LAYER1" ) != std::string::npos ) return 1;
        if ( up.find( "LAYER0" ) != std::string::npos ) return 0;
        return -1;
    }
}

float GSky::GetSunDimWeight( float rainWeight ) const {
    return std::max( std::min( 1.0f, rainWeight * 2.0f ), 0.7f * Overcast );
}

XMFLOAT3 GSky::GetWeatherFogColorMod( const XMFLOAT3& fogColorMod ) const {
    const float lum = 0.2126f * fogColorMod.x + 0.7152f * fogColorMod.y + 0.0722f * fogColorMod.z;
    const float desat = 0.6f * Overcast, dim = 1.0f - 0.35f * Overcast;
    return XMFLOAT3( ( fogColorMod.x + ( lum - fogColorMod.x ) * desat ) * dim,
        ( fogColorMod.y + ( lum - fogColorMod.y ) * desat ) * dim,
        ( fogColorMod.z + ( lum - fogColorMod.z ) * desat ) * dim );
}

namespace {
    // Blackbody colours in sRGB (D65 white), 0..255: Mitchell Charity's table, 2-degree observer.
    struct KelvinRow { float K, R, G, B; };
    constexpr KelvinRow kKelvinTable[] = {
        { 1000.0f, 255, 56, 0 },    { 1500.0f, 255, 109, 0 },   { 2000.0f, 255, 137, 18 },  { 2500.0f, 255, 161, 72 },
        { 3000.0f, 255, 180, 107 }, { 3500.0f, 255, 196, 137 }, { 4000.0f, 255, 209, 163 }, { 4500.0f, 255, 219, 186 },
        { 5000.0f, 255, 228, 206 }, { 5500.0f, 255, 236, 224 }, { 6000.0f, 255, 243, 239 }, { 6500.0f, 255, 249, 253 },
        { 7000.0f, 245, 243, 255 }, { 8000.0f, 227, 233, 255 }, { 10000.0f, 204, 219, 255 },
    };

    // Unclamped sRGB transfer: LowCloudDayColor and friends go above 1.
    float ToLinear( float c ) { c = std::max( c, 0.0f ); return c <= 0.04045f ? c / 12.92f : std::pow( ( c + 0.055f ) / 1.055f, 2.4f ); }
    float ToSrgb( float c ) { c = std::max( c, 0.0f ); return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow( c, 1.0f / 2.4f ) - 0.055f; }
    float Luma( const XMFLOAT3& c ) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }
    XMFLOAT3 Scaled( const XMFLOAT3& c, float s ) { return XMFLOAT3( c.x * s, c.y * s, c.z * s ); }
    XMFLOAT3 MaxNormalized( const XMFLOAT3& c ) { return Scaled( c, 1.0f / std::max( { c.x, c.y, c.z, 1e-4f } ) ); }
    float Mean( const XMFLOAT3& c ) { return ( c.x + c.y + c.z ) * ( 1.0f / 3.0f ); }
    XMFLOAT3 MeanNormalized( const XMFLOAT3& c ) { return Scaled( c, 1.0f / std::max( Mean( c ), 1e-4f ) ); }
    XMFLOAT3 ToSrgb3( const XMFLOAT3& c ) { return XMFLOAT3( ToSrgb( c.x ), ToSrgb( c.y ), ToSrgb( c.z ) ); }

    /** Linear RGB of a blackbody at kelvin, relative to 6500 K (= white), brightest channel 1. */
    XMFLOAT3 KelvinLinear( float kelvin ) {
        constexpr size_t n = std::size( kKelvinTable );
        kelvin = std::clamp( kelvin, kKelvinTable[0].K, kKelvinTable[n - 1].K );
        size_t i = 0;
        while ( i + 2 < n && kelvin > kKelvinTable[i + 1].K ) i++;
        const KelvinRow& a = kKelvinTable[i];
        const KelvinRow& b = kKelvinTable[i + 1];
        const float t = Saturate( ( kelvin - a.K ) / ( b.K - a.K ) );
        const KelvinRow& w = kKelvinTable[11];   // 6500 K
        const XMFLOAT3 lin(
            ToLinear( std::lerp( a.R, b.R, t ) / 255.0f ) / ToLinear( w.R / 255.0f ),
            ToLinear( std::lerp( a.G, b.G, t ) / 255.0f ) / ToLinear( w.G / 255.0f ),
            ToLinear( std::lerp( a.B, b.B, t ) / 255.0f ) / ToLinear( w.B / 255.0f ) );
        return MaxNormalized( lin );
    }

    /** Sun colour temperature by the sine of its elevation. Gothic's sun rises at 05:00 and sets at 19:00
        and climbs fast (h = 0.19 at 06:00, 0.37 at 07:00, 0.54 at 08:00), so the warm part is stretched
        over the first and last two hours; from about 09:00 to 15:00 it stays neutral white. */
    float SunKelvinAt( float h ) {
        struct Key { float H, K; };
        constexpr Key keys[] = {
            { -0.05f, 1700.0f }, { 0.00f, 1900.0f }, { 0.05f, 2350.0f }, { 0.10f, 2850.0f }, { 0.20f, 3650.0f },
            { 0.30f, 4500.0f }, { 0.45f, 5400.0f }, { 0.60f, 6050.0f }, { 0.75f, 6500.0f },
        };
        if ( h <= keys[0].H ) return keys[0].K;
        for ( size_t i = 0; i + 1 < std::size( keys ); i++ ) {
            if ( h <= keys[i + 1].H )
                return std::lerp( keys[i].K, keys[i + 1].K, ( h - keys[i].H ) / ( keys[i + 1].H - keys[i].H ) );
        }
        return 6500.0f;
    }
}

void GSky::UpdateTimeOfDayGrade() {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    TimeOfDayGrade g;
    const float h = AtmosphereCB.AC_LightPos.y;
    g.SunHeight = h;

    zCSkyController_Outdoor* sc = ( oCGame::GetGame() && oCGame::GetGame()->_zCSession_world )
        ? oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor() : nullptr;
    // The scattering sky drives the rest of the scene only where it is the sky actually drawn.
    SkyCouplingWeight = ( Engine::IsModernBackend() && sc && !Engine::GAPI->IsIndoorWorld() && settings.AtmosphericScattering )
        ? std::clamp( settings.SkyCoupling, 0.0f, 1.0f ) : 0.0f;
    SkyHorizonLuma = 0.0f;
    SkyHorizonColor = XMFLOAT3( 0.0f, 0.0f, 0.0f );
    if ( SkyCouplingWeight > 0.0f ) {
        const float mieG = std::copysign( std::min( std::fabs( AtmosphereCB.AC_g ), kHazeMieG ), AtmosphereCB.AC_g );
        constexpr int kDirs = 8;
        for ( int i = 0; i < kDirs; i++ ) {
            const float az = i * ( XM_2PI / kDirs );
            const XMFLOAT3 c = EvaluateSkyRadiance( XMFLOAT3( std::cos( az ), 0.04f, std::sin( az ) ), mieG );
            SkyHorizonColor = XMFLOAT3( SkyHorizonColor.x + c.x / kDirs, SkyHorizonColor.y + c.y / kDirs, SkyHorizonColor.z + c.z / kDirs );
        }
        SkyHorizonLuma = Luma( SkyHorizonColor );
    }
    // D3D11 keeps its look; interiors never follow the clock.
    if ( !Engine::IsModernBackend() || !sc || Engine::GAPI->IsIndoorWorld() || settings.TimeOfDayColor <= 0.0f ) {
        ToDGrade = g;
        return;
    }

    const float hour = fmodf( sc->GetMasterTime() * 24.0f + 12.0f, 24.0f );
    const bool evening = hour >= 12.0f;
    // Overcast skies scatter the low sun into grey, and rain washes it out completely.
    const float rain = Saturate( Engine::GAPI->GetRainFXWeight() * 2.0f );
    const float s = std::clamp( settings.TimeOfDayColor, 0.0f, 2.0f ) * ( 1.0f - 0.75f * Overcast ) * ( 1.0f - rain );
    g.Strength = s;
    g.Active = s > 0.0f;

    // --- Sun -------------------------------------------------------------------------------------------
    // Sunset runs a little deeper red than sunrise; sunrise gets a touch of rose instead.
    const float low = 1.0f - Smoothstep( 0.05f, 0.35f, h );
    const float kelvin = SunKelvinAt( h ) - ( evening ? 250.0f * low : 0.0f );
    g.Kelvin = kelvin;

    // Configured day kinds (TimeOfDay.ini) replace the built-in hue inside their windows.
    {
        const float master = sc->GetMasterTime();
        if ( DayKindLastMaster - master > 0.95f ) DayKindLocalDays++;
        DayKindLastMaster = master;
        const float dayCounter = GothicMemoryLocations::zCSkyController_Outdoor::Offset_DayCounter != 0
            ? sc->GetDayCounter() : static_cast<float>( DayKindLocalDays );
        // masterTime 0 is noon, so the calendar day (dayCounter + master rounded) turns over at midnight
        const int day = static_cast<int>( std::floor( dayCounter + master + 0.5f ) );
        g.CustomWeight = EvaluateDayKindTint( hour, day, g.CustomColor, g.CustomStrength, g.DayKind );
    }
    const float cw = g.CustomWeight;
    const float cs = g.CustomStrength;
    // Night has no sun or golden haze to recolour: the moonlight, night fog and night clouds take the window's
    // colour instead (GradeNightColor). Strength 1 moves them about 60% of the way.
    g.NightTintWeight = std::min( 1.0f, 0.6f * s * cw * cs );
    const XMFLOAT3 customSrgb = MaxNormalized( g.CustomColor );
    const XMFLOAT3 customLin = MaxNormalized( XMFLOAT3( ToLinear( customSrgb.x ), ToLinear( customSrgb.y ), ToLinear( customSrgb.z ) ) );
    auto blend = [cw]( const XMFLOAT3& a, const XMFLOAT3& b ) {
        return XMFLOAT3( std::lerp( a.x, b.x, cw ), std::lerp( a.y, b.y, cw ), std::lerp( a.z, b.z, cw ) );
    };

    // Sky coupling: the light the scattering sky lets through toward the sun (the same optical depth that
    // reddens the dome's in-scatter around it) filters the colour temperature on top, so a low sun deepens with
    // the air it crosses and the world's own atmosphere shows in its light. Multiplied rather than blended: the
    // plain dome is far less warm than the tuned Kelvin curve and replacing it made dawn and dusk grey. Only for
    // skies that scatter blue the most: a world whose wavelengths make the sky red (the Valley of Mines) would
    // turn its sun cyan, so there the colour temperature stays alone.
    const XMFLOAT3 kelvinLin = KelvinLinear( kelvin );
    XMFLOAT3 skyHue = kelvinLin;
    {
        const float ext = std::clamp( settings.SunExtinction, 0.5f, 8.0f );
        g.SkyTransmittance = ComputeSunTransmittance( h, ext );
        const float3 wl = AtmosphereCB.AC_Wavelength;
        g.SkyHueWeight = SkyCouplingWeight * Smoothstep( 0.0f, 0.06f, wl.x - wl.z );
        const XMFLOAT3 t = MaxNormalized( g.SkyTransmittance );
        const float w = g.SkyHueWeight;
        skyHue = MaxNormalized( XMFLOAT3( kelvinLin.x * std::pow( std::max( t.x, 1e-3f ), w ),
            kelvinLin.y * std::pow( std::max( t.y, 1e-3f ), w ), kelvinLin.z * std::pow( std::max( t.z, 1e-3f ), w ) ) );
        // No extra dimming from the extinction: the warmer tint already costs luminance (partly given back
        // below), and dimming on top made every dusk shot duller in testing.
        g.SkyDim = 1.0f;
    }
    const XMFLOAT3 bb = MaxNormalized( blend( skyHue, customLin ) );
    // A window's strength pushes the sun's hue harder, but only up to 1.6x: past that the weak channels hit
    // the floor and small bright sunlit surfaces clipped to pure red. Higher strengths still drive the haze
    // and the night colours.
    const float sunS = s * std::lerp( 1.0f, std::min( cs, 1.6f ), cw );
    XMFLOAT3 tint( 1.0f + ( bb.x - 1.0f ) * sunS, 1.0f + ( bb.y - 1.0f ) * sunS, 1.0f + ( bb.z - 1.0f ) * sunS );
    if ( !evening ) tint.y *= 1.0f - 0.08f * std::min( s, 1.0f ) * low * ( 1.0f - cw );
    // Keep every channel at least ~10% of the brightest so a lit surface never collapses to one primary.
    const float floorC = std::lerp( 0.02f, 0.10f, cw );
    tint = MaxNormalized( XMFLOAT3( std::max( tint.x, floorC ), std::max( tint.y, floorC ), std::max( tint.z, floorC ) ) );
    g.SunTint = tint;
    // A deep orange tint keeps well under half the luminance of white. Give most of it back: the sun also
    // feeds the bounce light (sky-IBL ground, SSGI, DDGI), and without this the shadowed side went murky.
    g.SunIntensityScale = std::min( 2.0f, std::lerp( 1.0f, 1.0f / std::max( Luma( tint ), 0.05f ), 0.85f ) ) * g.SkyDim;

    // --- Haze --------------------------------------------------------------------------------------------
    // Golden haze while the sun is low, then a cool blue hour that hands over to the height fog's own night
    // colour. The two barely overlap: blending them gave a mauve dusk instead of a blue one. The sun-side
    // afterglow stays with SunGlow below.
    const float golden = Smoothstep( 0.45f, 0.05f, h ) * Smoothstep( -0.035f, 0.005f, h );
    const float blue = Smoothstep( 0.0f, -0.05f, h );
    // Hues are matched by channel mean, not luma: the haze is a veil over the scene, and a luma match turned
    // the bright lavender haze into a much darker brown one. The golden hue is also kept creamy (30% white);
    // the saturated colour belongs to the sun-side glow.
    const XMFLOAT3 warm = MaxNormalized( blend( ToSrgb3( KelvinLinear( kelvin - 500.0f ) ), customSrgb ) );
    const XMFLOAT3 goldHue = MeanNormalized( XMFLOAT3( std::lerp( warm.x, 1.0f, 0.3f ), std::lerp( warm.y, 1.0f, 0.3f ),
        std::lerp( warm.z, 1.0f, 0.3f ) ) );
    const XMFLOAT3 blueHue = MeanNormalized( XMFLOAT3( 0.50f, 0.68f, 1.0f ) );
    const float wGold = 0.65f * golden, wBlue = 0.55f * blue;
    if ( wGold + wBlue > 0.0f ) {
        const float t = wBlue / ( wGold + wBlue );
        g.FogChroma = MeanNormalized( XMFLOAT3( std::lerp( goldHue.x, blueHue.x, t ), std::lerp( goldHue.y, blueHue.y, t ),
            std::lerp( goldHue.z, blueHue.z, t ) ) );
        g.FogWeight = std::min( 0.85f, s * std::max( wGold, wBlue ) );
    }
    // A configured window tints the haze at any hour, not only while the sun is low.
    // Strength above 1 also keeps more of the window's saturation in the haze.
    if ( cw > 0.0f ) {
        const float cream = 0.3f / std::max( cs, 1.0f );
        const XMFLOAT3 customHue = MeanNormalized( XMFLOAT3( std::lerp( customSrgb.x, 1.0f, cream ),
            std::lerp( customSrgb.y, 1.0f, cream ), std::lerp( customSrgb.z, 1.0f, cream ) ) );
        g.FogChroma = MeanNormalized( blend( g.FogChroma, customHue ) );
        g.FogWeight = std::max( g.FogWeight, std::min( 0.9f, 0.5f * s * cw * cs ) );
    }

    // Haze toward a low sun glows in its colour (forward scattering), lingering a little after sunset.
    // Sky coupling turns it into a golden glaze: it reaches higher into the golden hour, is stronger, and takes
    // the colour of the sunlight that made it through the air (the same transmittance that deepens the sun).
    const float c = SkyCouplingWeight;
    const float glow = 0.5f * s * ( 1.0f + 1.0f * c ) * Smoothstep( std::lerp( 0.40f, 0.70f, c ), 0.02f, h )
        * Smoothstep( -0.14f, -0.01f, h );
    // Amber, not red: after sunset the colour temperature drops below 1500 K and the glow went rose-magenta, so
    // with coupling it stays at least ~1900 K and the transmittance is taken at the horizon at the lowest.
    // It also stays gold once the sun is higher (07:00): capped at ~2700 K. At 3400 K it was a pale peach that
    // read as a grey-white haze over the bright morning sky.
    XMFLOAT3 glowLin = KelvinLinear( std::clamp( kelvin - 700.0f, std::lerp( 0.0f, 1900.0f, c ), std::lerp( 20000.0f, 2700.0f, c ) ) );
    if ( g.SkyHueWeight > 0.0f ) {
        const XMFLOAT3 t = MaxNormalized( ComputeSunTransmittance( std::max( h, 0.02f ), std::clamp( settings.SunExtinction, 0.5f, 8.0f ) ) );
        const float w = g.SkyHueWeight;
        glowLin = MaxNormalized( XMFLOAT3( glowLin.x * std::pow( std::max( t.x, 1e-3f ), w ),
            glowLin.y * std::pow( std::max( t.y, 1e-3f ), w ), glowLin.z * std::pow( std::max( t.z, 1e-3f ), w ) ) );
    }
    g.SunGlow = Scaled( MaxNormalized( blend( ToSrgb3( glowLin ), customSrgb ) ), glow );
    // Once the sun has climbed (07:00) the glow lobe around it passes over the horizon, so the glaze faded although
    // the haze band under the sun still forward-scatters its light along the long, flat path. The glaze lobe then
    // follows the sun's azimuth instead of its direction, in the haze band along the horizon. Morning air also holds
    // more mist and dew than the dry evening air, so the morning glaze is stronger and starts nearer: the evening
    // keeps the farther floor that stopped mid-distance trees under a low sun turning into a flat amber column.
    const float morning = evening ? 0.0f : c;
    g.GlazeLift = c * Smoothstep( 0.12f, 0.40f, h );
    g.GlazeGain = std::lerp( 1.0f, 1.375f, morning );
    g.GlazeFloorStart = std::lerp( 2500.0f, 1000.0f, morning );
    g.GlazeFloor = std::lerp( 0.30f, 0.35f, morning );

    ToDGrade = g;
}

XMFLOAT3 GSky::EvaluateSkyRadiance( const XMFLOAT3& dirIn, float mieG ) const {
    const AtmosphereConstantBuffer& a = AtmosphereCB;
    if ( a.AC_nSamples <= 0 || a.AC_Wavelength.x <= 0.0f || a.AC_CameraHeight >= a.AC_OuterRadius ) return XMFLOAT3( 0.0f, 0.0f, 0.0f );
    const XMVECTOR cam = XMVectorSet( a.AC_CameraPos.x, a.AC_CameraPos.y, a.AC_CameraPos.z, 0.0f );
    const XMVECTOR light = XMVectorSet( a.AC_LightPos.x, a.AC_LightPos.y, a.AC_LightPos.z, 0.0f );
    const XMVECTOR dir = XMVector3Normalize( XMLoadFloat3( &dirIn ) );
    if ( XMVectorGetY( dir ) < -0.26f ) return XMFLOAT3( 0.0f, 0.0f, 0.0f );

    // Far hit of the view ray with the outer shell
    const float b = XMVectorGetX( XMVector3Dot( cam, dir ) );
    const float c = XMVectorGetX( XMVector3Dot( cam, cam ) ) - a.AC_OuterRadius * a.AC_OuterRadius;
    const float farDist = -b + std::sqrt( std::max( b * b - c, 0.0f ) );
    const XMVECTOR vPos = cam + dir * farDist;

    const float startHeight = XMVectorGetX( XMVector3Length( cam ) );
    const float startDepth = std::exp( a.AC_RayleighOverScaleDepth * ( a.AC_InnerRadius - a.AC_CameraHeight ) );
    const float startOffset = startDepth * AC_Escale( XMVectorGetX( XMVector3Dot( dir, cam ) ) / startHeight, a.AC_RayleighScaleDepth );

    const float sampleLength = farDist / a.AC_fSamples;
    const float scaledLength = sampleLength * a.AC_Scale;
    const XMVECTOR sampleRay = dir * sampleLength;
    XMVECTOR samplePoint = cam + sampleRay * 0.5f;
    const float3 wl = a.AC_Wavelength;
    const float invWl[3] = { 1.0f / ( wl.x * wl.x * wl.x * wl.x ), 1.0f / ( wl.y * wl.y * wl.y * wl.y ), 1.0f / ( wl.z * wl.z * wl.z * wl.z ) };

    float front[3] = { 0.0f, 0.0f, 0.0f };
    for ( int i = 0; i < a.AC_nSamples; i++ ) {
        const float height = XMVectorGetX( XMVector3Length( samplePoint ) );
        const float depth = std::exp( a.AC_RayleighOverScaleDepth * ( a.AC_InnerRadius - height ) );
        const float lightAngle = XMVectorGetX( XMVector3Dot( light, samplePoint ) ) / height;
        const float cameraAngle = XMVectorGetX( XMVector3Dot( dir, samplePoint ) ) / height;
        const float scatter = startOffset + depth * ( AC_Escale( lightAngle, a.AC_RayleighScaleDepth ) - AC_Escale( cameraAngle, a.AC_RayleighScaleDepth ) );
        for ( int ch = 0; ch < 3; ch++ )
            front[ch] += std::exp( -scatter * ( invWl[ch] * a.AC_Kr4PI + a.AC_Km4PI ) ) * depth * scaledLength;
        samplePoint += sampleRay;
    }

    const XMVECTOR toCam = cam - vPos;
    const float fCos = XMVectorGetX( XMVector3Dot( light, toCam ) / XMVector3Length( toCam ) );
    const float fCos2 = fCos * fCos;
    const float rayleighPhase = AC_getRayleighPhase( fCos2 );
    const float miePhase = AC_getMiePhase( fCos, fCos2, mieG, mieG * mieG );
    XMFLOAT3 out;
    float* o = &out.x;
    for ( int ch = 0; ch < 3; ch++ )
        o[ch] = 2.0f * ( rayleighPhase * front[ch] * invWl[ch] * a.AC_KrESun + miePhase * front[ch] * a.AC_KmESun * 2.0f );
    return out;
}

XMFLOAT3 GSky::ComputeSunTransmittance( float sunHeight, float extinction ) const {
    // O'Neil's out-scattering toward the light from the camera (AtmosphericScattering.hlsl's fLightAngle term):
    // optical depth = density at the camera * Escale(cos of the sun's zenith angle), times the 4 pi K terms.
    // Escale is a fit that only holds to a little below the horizon, so the angle is clamped there.
    const AtmosphereConstantBuffer& a = AtmosphereCB;
    if ( a.AC_RayleighScaleDepth <= 0.0f || a.AC_Wavelength.x <= 0.0f ) return XMFLOAT3( 1.0f, 1.0f, 1.0f );
    const float depth = std::exp( a.AC_RayleighOverScaleDepth * ( a.AC_InnerRadius - a.AC_CameraHeight ) );
    const float3 wl = a.AC_Wavelength;
    const float kmClear = Atmosphere.Km * 4.0f * XM_PI;   // RenderSky raises Km with the overcast
    const float odSun = depth * AC_Escale( std::clamp( sunHeight, -0.05f, 1.0f ), a.AC_RayleighScaleDepth ) * extinction;
    const float odZenith = depth * AC_Escale( 1.0f, a.AC_RayleighScaleDepth ) * extinction;
    // Relative to a zenith sun in a CLEAR sky, so overcast haze still dims the sun at midday
    auto channel = [&]( float w ) {
        const float rayleigh = a.AC_Kr4PI / ( w * w * w * w );
        return std::exp( -odSun * ( rayleigh + a.AC_Km4PI ) + odZenith * ( rayleigh + kmClear ) );
    };
    return XMFLOAT3( std::min( channel( wl.x ), 1.0f ), std::min( channel( wl.y ), 1.0f ), std::min( channel( wl.z ), 1.0f ) );
}

/*  Moddable day kinds: System\GD3D11\ZENResources\<game>\TimeOfDay.ini (mods) or System\GD3D11\TimeOfDay.ini.
    The section is the world name ([NEWWORLD], [OLDWORLD], [ADDONWORLD], ...) or [DEFAULT] for all others:

        [NEWWORLD]
        FadeMinutes=30            ; each window fades in and out over this long (default 30)
        0.Weight=3                ; day kind 0 has no windows: a plain day with the built-in colours
        1.Weight=1                ; day kind 1: "fiery" days
        1.0430-0730=255,120,80    ; HHMM-HHMM=R,G,B[,strength] (0..255, or RRGGBB hex)
        1.1700-2000=255,90,60,1.5
        2.1100-1500=200,215,255,2 ; day kind 2: a cold, steel-blue midday
        2.2130-0300=120,140,255   ; windows may run past midnight

    One kind is drawn per in-game day, weighted (Weight defaults to 1; 0 = only via GDX_SetTimeOfDayKind). Inside
    a window its colour replaces the built-in hue of the sun, haze and glow, and at night it colours the moonlight,
    the open-sky night haze and the night clouds. Only the hue counts, so 255,255,255 gives a neutral, colourless
    stretch. The optional strength (0..4, default 1) pushes it harder: sun hue, haze weight and saturation, and how
    far the night colours move. The Time of Day Color strength, overcast and rain still apply. */
namespace {
    bool ParseHHMM( std::string_view s, float& hours ) {
        if ( s.size() != 4 ) return false;
        for ( char c : s ) if ( c < '0' || c > '9' ) return false;
        const int hh = ( s[0] - '0' ) * 10 + ( s[1] - '0' ), mm = ( s[2] - '0' ) * 10 + ( s[3] - '0' );
        if ( hh > 24 || mm > 59 || ( hh == 24 && mm != 0 ) ) return false;
        hours = static_cast<float>( hh ) + static_cast<float>( mm ) / 60.0f;
        return true;
    }

    std::string_view Trim( std::string_view s ) {
        while ( !s.empty() && ( s.front() == ' ' || s.front() == '\t' ) ) s.remove_prefix( 1 );
        while ( !s.empty() && ( s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ) ) s.remove_suffix( 1 );
        return s;
    }

    /** "R,G,B[,S]" or "RRGGBB[,S]" / "#RRGGBB[,S]"; S = strength, default 1. */
    bool ParseColor( std::string_view s, XMFLOAT3& out, float& strength ) {
        s = Trim( s );
        strength = 1.0f;
        if ( const size_t semi = s.find( ';' ); semi != std::string_view::npos ) s = Trim( s.substr( 0, semi ) );
        if ( !s.empty() && s.front() == '#' ) s.remove_prefix( 1 );
        auto parseStrength = [&]( std::string_view rest ) {
            rest = Trim( rest );
            if ( rest.empty() ) return true;
            if ( rest.front() != ',' ) return false;
            rest = Trim( rest.substr( 1 ) );
            float v = 1.0f;
            const auto r = std::from_chars( rest.data(), rest.data() + rest.size(), v );
            if ( r.ec != std::errc() || !Trim( std::string_view( r.ptr, rest.data() + rest.size() - r.ptr ) ).empty() ) return false;
            strength = std::clamp( v, 0.0f, 4.0f );
            return true;
        };
        const size_t comma = s.find( ',' );
        const std::string_view head = Trim( s.substr( 0, comma ) );
        if ( head.size() == 6 && ( comma == std::string_view::npos || s.find( ',', comma + 1 ) == std::string_view::npos ) ) {
            unsigned v = 0;
            const auto r = std::from_chars( head.data(), head.data() + head.size(), v, 16 );
            if ( r.ec == std::errc() && r.ptr == head.data() + head.size() ) {
                out = XMFLOAT3( ( ( v >> 16 ) & 0xFF ) / 255.0f, ( ( v >> 8 ) & 0xFF ) / 255.0f, ( v & 0xFF ) / 255.0f );
                return comma == std::string_view::npos || parseStrength( s.substr( comma ) );
            }
        }
        int c[3] = {};
        for ( int i = 0; i < 3; i++ ) {
            s = Trim( s );
            const char* end = s.data() + s.size();
            const auto r = std::from_chars( s.data(), end, c[i] );
            if ( r.ec != std::errc() ) return false;
            s.remove_prefix( r.ptr - s.data() );
            s = Trim( s );
            if ( i < 2 ) {
                if ( s.empty() || s.front() != ',' ) return false;
                s.remove_prefix( 1 );
            }
        }
        out = XMFLOAT3( std::clamp( c[0], 0, 255 ) / 255.0f, std::clamp( c[1], 0, 255 ) / 255.0f, std::clamp( c[2], 0, 255 ) / 255.0f );
        return parseStrength( s );
    }

    uint32_t HashDay( uint32_t x ) {
        x ^= x >> 16; x *= 0x7FEB352DU; x ^= x >> 15; x *= 0x846CA68BU; x ^= x >> 16;
        return x;
    }

    std::string UpperAscii( std::string s ) {
        for ( char& c : s ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
        return s;
    }
}

void GSky::LoadTimeOfDayTints( const std::string& worldName, const std::vector<std::string>& iniPaths ) {
    DayKinds.clear();
    DayKindSource.clear();
    DayKindFadeHours = 0.5f;
    const std::string world = UpperAscii( worldName );
    DayKindSeed = HashDay( static_cast<uint32_t>( std::hash<std::string>{}( world ) ) );

    std::vector<char> buf( 32768 );
    for ( const std::string& path : iniPaths ) {
        if ( !Toolbox::FileExists( path ) ) continue;
        std::string section;
        DWORD len = 0;
        for ( const std::string& candidate : { world, std::string( "DEFAULT" ) } ) {
            if ( candidate.empty() ) continue;
            len = GetPrivateProfileSectionA( candidate.c_str(), buf.data(), static_cast<DWORD>( buf.size() ), path.c_str() );
            if ( len > 0 ) { section = candidate; break; }
        }
        if ( len == 0 ) continue;

        std::map<int, TimeOfDayDayKind> kinds;
        for ( const char* p = buf.data(); *p; p += strlen( p ) + 1 ) {
            const std::string_view line = Trim( p );
            if ( line.empty() || line.front() == ';' || line.front() == '#' ) continue;
            const size_t eq = line.find( '=' );
            if ( eq == std::string_view::npos ) continue;
            const std::string_view key = Trim( line.substr( 0, eq ) ), value = Trim( line.substr( eq + 1 ) );

            if ( _strnicmp( key.data(), "FadeMinutes", key.size() ) == 0 && key.size() == 11 ) {
                float minutes = 30.0f;
                if ( std::from_chars( value.data(), value.data() + value.size(), minutes ).ec == std::errc() )
                    DayKindFadeHours = std::clamp( minutes, 0.0f, 240.0f ) / 60.0f;
                continue;
            }

            const size_t dot = key.find( '.' );
            int id = 0;
            if ( dot == std::string_view::npos || std::from_chars( key.data(), key.data() + dot, id ).ec != std::errc() || id < 0 ) {
                Logging::Wrn( "TimeOfDay.ini [{}]: ignoring '{}'", section, std::string( line ) );
                continue;
            }
            TimeOfDayDayKind& kind = kinds[id];
            kind.Id = id;
            const std::string_view rest = key.substr( dot + 1 );
            if ( rest.size() == 6 && _strnicmp( rest.data(), "Weight", 6 ) == 0 ) {
                float w = 1.0f;
                if ( std::from_chars( value.data(), value.data() + value.size(), w ).ec == std::errc() ) kind.Weight = std::max( w, 0.0f );
                continue;
            }
            TimeOfDayTintWindow win;
            const size_t dash = rest.find( '-' );
            if ( dash == std::string_view::npos || !ParseHHMM( Trim( rest.substr( 0, dash ) ), win.StartHour )
                || !ParseHHMM( Trim( rest.substr( dash + 1 ) ), win.EndHour ) || !ParseColor( value, win.Color, win.Strength ) ) {
                Logging::Wrn( "TimeOfDay.ini [{}]: ignoring '{}' (expected N.HHMM-HHMM=R,G,B[,strength])", section, std::string( line ) );
                continue;
            }
            kind.Windows.push_back( win );
        }
        for ( auto& [id, kind] : kinds ) DayKinds.push_back( std::move( kind ) );
        DayKindSource = path + " [" + section + "]";
        Logging::Inf( "Time of day: {} day kind(s) from {}", DayKinds.size(), DayKindSource );
        return;
    }
}

const TimeOfDayDayKind* GSky::GetDayKindForDay( int day ) const {
    if ( DayKinds.empty() ) return nullptr;
    if ( DayKindOverride >= 0 ) {
        for ( const TimeOfDayDayKind& k : DayKinds ) if ( k.Id == DayKindOverride ) return &k;
        return nullptr;
    }
    float total = 0.0f;
    for ( const TimeOfDayDayKind& k : DayKinds ) total += k.Weight;
    if ( total <= 0.0f ) return nullptr;
    const float u = ( HashDay( static_cast<uint32_t>( day ) ^ DayKindSeed ) & 0xFFFFFF ) / 16777216.0f * total;
    float acc = 0.0f;
    for ( const TimeOfDayDayKind& k : DayKinds ) {
        acc += k.Weight;
        if ( u < acc && k.Weight > 0.0f ) return &k;
    }
    return nullptr;
}

float GSky::EvaluateDayKindTint( float hour, int day, XMFLOAT3& color, float& strength, int& kindId ) const {
    color = XMFLOAT3( 1.0f, 1.0f, 1.0f );
    strength = 1.0f;
    kindId = -1;
    const TimeOfDayDayKind* today = GetDayKindForDay( day );
    if ( today ) kindId = today->Id;
    if ( DayKinds.empty() ) return 0.0f;

    float weightSum = 0.0f, weightMax = 0.0f, strengthAcc = 0.0f;
    XMFLOAT3 acc( 0.0f, 0.0f, 0.0f );
    // A window that runs past midnight belongs to the day it started on.
    auto add = [&]( const TimeOfDayDayKind* kind, bool afterMidnight ) {
        if ( !kind ) return;
        for ( const TimeOfDayTintWindow& w : kind->Windows ) {
            float len = w.EndHour - w.StartHour;
            const bool wraps = len <= 0.0f;
            if ( wraps ) len += 24.0f;
            if ( afterMidnight && !wraps ) continue;
            float into = afterMidnight ? hour + 24.0f - w.StartHour : hour - w.StartHour;
            if ( !afterMidnight && wraps && hour < w.StartHour ) continue;   // that part is yesterday's
            if ( into < 0.0f || into >= len ) continue;
            const float fade = std::min( DayKindFadeHours, len * 0.5f );
            const float k = fade > 0.0f ? Smoothstep( 0.0f, fade, into ) * Smoothstep( 0.0f, fade, len - into ) : 1.0f;
            if ( k <= 0.0f ) continue;
            acc = XMFLOAT3( acc.x + w.Color.x * k, acc.y + w.Color.y * k, acc.z + w.Color.z * k );
            strengthAcc += w.Strength * k;
            weightSum += k;
            weightMax = std::max( weightMax, k );
        }
    };
    add( today, false );
    add( GetDayKindForDay( day - 1 ), true );
    if ( weightSum <= 0.0f ) return 0.0f;
    color = Scaled( acc, 1.0f / weightSum );
    strength = strengthAcc / weightSum;
    return weightMax;
}

XMFLOAT3 GSky::GetGradedFogColorMod( const XMFLOAT3& fogColorMod ) const {
    const XMFLOAT3 w = GetWeatherFogColorMod( fogColorMod );
    if ( !ToDGrade.Active || ToDGrade.FogWeight <= 0.0f ) return w;
    const float lum = Mean( w );   // FogChroma has a channel mean of 1
    const float k = ToDGrade.FogWeight;
    return XMFLOAT3( Saturate( std::lerp( w.x, ToDGrade.FogChroma.x * lum, k ) ),
        Saturate( std::lerp( w.y, ToDGrade.FogChroma.y * lum, k ) ),
        Saturate( std::lerp( w.z, ToDGrade.FogChroma.z * lum, k ) ) );
}

XMFLOAT3 GSky::GradeNightColor( const XMFLOAT3& c ) const {
    const float k = ToDGrade.Active ? ToDGrade.NightTintWeight : 0.0f;
    if ( k <= 0.0f ) return c;
    const XMFLOAT3 target = Scaled( MeanNormalized( MaxNormalized( ToDGrade.CustomColor ) ), Mean( c ) );
    return XMFLOAT3( std::max( 0.0f, std::lerp( c.x, target.x, k ) ), std::max( 0.0f, std::lerp( c.y, target.y, k ) ),
        std::max( 0.0f, std::lerp( c.z, target.z, k ) ) );
}

XMFLOAT3 GSky::GradeSunColor( const XMFLOAT3& c ) const {
    if ( !ToDGrade.Active ) return c;
    return XMFLOAT3( ToSrgb( ToLinear( c.x ) * ToDGrade.SunTint.x ), ToSrgb( ToLinear( c.y ) * ToDGrade.SunTint.y ),
        ToSrgb( ToLinear( c.z ) * ToDGrade.SunTint.z ) );
}

/** Overcast model: day-seed target blended overnight, biased by the sky textures, raised by rain, smoothed. */
void GSky::UpdateWeather() {
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    // Overrides set through SetWeatherOverride are not touched here.
    SetWeatherEnabled( settings.DynamicWeather );
    SetWeatherVariety( settings.WeatherVariety );
    SetWeatherBias( settings.WeatherBias );
    zCSkyController_Outdoor* sc = ( oCGame::GetGame() && oCGame::GetGame()->_zCSession_world )
        ? oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor() : nullptr;
    auto* worldInfo = Engine::GAPI->GetLoadedWorldInfo();
    const bool outdoor = worldInfo && worldInfo->BspTree && worldInfo->BspTree->GetBspTreeMode() == zBSP_MODE_OUTDOOR;

    if ( !WeatherEnabled || !settings.AtmosphericScattering || !sc || !outdoor ) {
        Overcast = 0.0f;
        WeatherTint = XMFLOAT3( 1, 1, 1 );
        WeatherSmoothingValid = false;
        WeatherDebug = {};
        return;
    }

    const float master = sc->GetMasterTime();
    if ( WeatherLastMaster - master > 0.95f ) WeatherLocalDays++;
    WeatherLastMaster = master;
    const float dayCounter = GothicMemoryLocations::zCSkyController_Outdoor::Offset_DayCounter != 0
        ? sc->GetDayCounter() : static_cast<float>( WeatherLocalDays );

    // Seed: calendar day d is stable around its noon, then blends to d+1 over masterTime 0.30..0.70.
    const float t = dayCounter + master;
    const int d = static_cast<int>( std::floor( t ) );
    const float variety = Saturate( WeatherVariety );
    auto seedOf = [variety]( int day ) { return std::lerp( 0.2f, SkyWeather::DaySeedTarget( day ), variety ); };
    const float seed = std::lerp( seedOf( d ), seedOf( d + 1 ), Smoothstep( 0.30f, 0.70f, t - float( d ) ) );

    // Bias from the active sky textures (Layer1 over Layer0), recomputed only when they or the alpha change.
    // masterState carries no textures: sky layer c draws skyLayerState[c]->Layer[c]. tex[0] = LAYER0 file, tex[1] = LAYER1.
    zCTexture* tex[2] = {};
    float alpha[2] = {};
    for ( int c = 0; c < 2; c++ ) {
        if ( zCSkyState* st = sc->GetSkyLayerState( c ) ) {
            tex[c] = st->Layer[c].Tex;
            alpha[c] = st->Layer[c].TexAlpha;
        }
    }
    for ( zCTexture*& tx : tex ) {
        if ( tx ) tx = tx->GetAniTexture();
    }
    if ( tex[0] && tex[1] && SkyLayerOfName( tex[0]->GetNameView() ) == 1 && SkyLayerOfName( tex[1]->GetNameView() ) == 0 ) {
        std::swap( tex[0], tex[1] );
        std::swap( alpha[0], alpha[1] );
    }
    const float layer1Alpha = Saturate( alpha[1] > 1.5f ? alpha[1] / 255.0f : alpha[1] );

    const int alphaKey = static_cast<int>( layer1Alpha * 255.0f + 0.5f );
    if ( WeatherRetryFrames > 0 ) WeatherRetryFrames--;
    if ( ( tex[0] != WeatherKeyTex[0] || tex[1] != WeatherKeyTex[1] || alphaKey != WeatherKeyAlpha ) && WeatherRetryFrames == 0 ) {
        bool supported = true, ready = true;
        SkyWeather::SkyTexStats stats[2];
        for ( int c = 0; c < 2; c++ ) {
            if ( !tex[c] ) continue;
            if ( !SkyWeather::IsSkyDayTexture( tex[c]->GetNameWithoutExtView() ) ) { supported = false; break; }
            if ( SkyWeather::GetSkyTexStats( tex[c]->GetNameWithoutExtView(), stats[c] ) ) continue;
            ready = false;
            // Scattering never binds the sky layers, so they may not be loaded: queue each once.
            if ( tex[c]->GetCacheState() != zRES_CACHED_IN ) {
                bool tried = false;
                for ( const zCTexture* p : WeatherCacheInTried ) tried |= p == tex[c];
                if ( !tried ) {
                    static int slot = 0;
                    WeatherCacheInTried[slot++ & 3] = tex[c];
                    tex[c]->CacheIn( -1 );
                }
            }
        }
        if ( !supported ) {
            WeatherKeyTex[0] = tex[0]; WeatherKeyTex[1] = tex[1]; WeatherKeyAlpha = alphaKey;   // keep the last bias
        } else if ( ready ) {
            const SkyWeather::SkyComposite comp = SkyWeather::CompositeSky( stats[0], stats[1], layer1Alpha );
            WeatherTexBias = comp.Bias;
            WeatherTexTint = XMFLOAT3( comp.Tint[0], comp.Tint[1], comp.Tint[2] );
            WeatherKeyTex[0] = tex[0]; WeatherKeyTex[1] = tex[1]; WeatherKeyAlpha = alphaKey;
        } else {
            WeatherRetryFrames = 30;
        }
    }

    const float bias = std::clamp( WeatherTexBias + WeatherBias, -1.0f, 1.0f );
    float o = WeatherOverride >= 0.0f ? Saturate( WeatherOverride )
        : Saturate( std::lerp( seed, 1.0f, std::max( bias, 0.0f ) ) + std::min( bias, 0.0f ) );

    // Clouds build ~1.5 h before rain and break ~1 h after.
    float ramp = Engine::GAPI->GetRainFXWeight();
    if ( settings.EnableRain ) {
        const float start = sc->GetTimeStartRain(), stop = sc->GetTimeStopRain();
        ramp = std::max( ramp, std::min( Saturate( ( master - ( start - 0.06f ) ) / 0.06f ), Saturate( 1.0f - ( master - stop ) / 0.04f ) ) );
    }
    o = std::max( o, Saturate( ramp ) );

    // Low-pass over real time (~3 s) so teleports and world changes fade instead of popping.
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now().time_since_epoch() ).count();
    if ( !WeatherSmoothingValid ) {
        Overcast = o;
        WeatherSmoothingValid = true;
    } else {
        const float dt = std::clamp( float( now - WeatherLastTickNs ) * 1e-9f, 0.0f, 0.25f );
        Overcast += ( o - Overcast ) * ( 1.0f - std::exp( -dt / 3.0f ) );
    }
    WeatherLastTickNs = now;

    auto subtle = []( float v ) { return std::clamp( v - 1.0f, -0.1f, 0.1f ); };
    WeatherTint = XMFLOAT3( 1.0f + subtle( WeatherTexTint.x ) * Overcast, 1.0f + subtle( WeatherTexTint.y ) * Overcast,
        1.0f + subtle( WeatherTexTint.z ) * Overcast );

    WeatherDebug.Active = true;
    WeatherDebug.DayCounter = dayCounter;
    WeatherDebug.K = static_cast<int>( std::floor( t + 0.5f ) );
    WeatherDebug.SeedTarget = seed;
    WeatherDebug.TextureBias = bias;
    WeatherDebug.RainRamp = Saturate( ramp );
    WeatherDebug.Raw = o;
    WeatherDebug.Overcast = Overcast;
}
