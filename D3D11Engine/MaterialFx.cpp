#include "pch.h"
#include "MaterialFx.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "zCMaterial.h"
#include "zCOption.h"
#include "zCTexture.h"
#include "MaterialLayers.h"
#include <atomic>

namespace {
    std::mutex g_Mutex;
    std::array<zCMaterial*, MaterialFx::kMaxSlots> g_SlotMaterial = {};   // slot 0 = "none", never handed out
    std::unordered_map<zCMaterial*, uint32_t> g_MaterialSlot;
    std::array<MaterialFx::Entry, MaterialFx::kMaxSlots> g_Uploaded = {};   // what the GPU table holds
    uint32_t g_UploadedCount = 0;
    uint32_t g_HighestSlot = 0;
    bool g_OverflowLogged = false;
    bool g_HasEnvObjects = false;
    std::unordered_set<zCMaterial*> g_ItemMaterials;   // AddItemMaterial

    // Lock order: g_Mutex before g_BorderMutex
    std::mutex g_BorderMutex;
    std::unordered_set<zCMaterial*> g_WaveBorder;
    std::atomic<bool> g_AnyWaveBorder = false;   // lock-free "no" for the per-draw checks of the usual world without borders
    std::vector<uint32_t> g_WorldWaveSources;
    uint32_t g_WorldWaveSourcesVersion = 0;

    bool IsItemMaterial( zCMaterial* mat ) {
        std::lock_guard lock( g_Mutex );
        return g_ItemMaterials.contains( mat );
    }

    float ItemEnvFactor( zCMaterial* mat ) {
        if ( !Engine::GAPI->GetRendererState().RendererSettings.EnvMapping ) return 0.0f;
        switch ( mat->GetMatGroup() ) {
        case zMAT_GROUP_WOOD:  return 0.2f;
        case zMAT_GROUP_EARTH: return 0.5f;
        case zMAT_GROUP_STONE: return 0.6f;
        case zMAT_GROUP_WATER: return -1.0f;
        default:               return 1.0f;
        }
    }

    bool HasStage( zCMaterial* mat ) {
        return mat->HasTexAniMap() || ( mat->GetEnvMapEnabled() && mat->GetEnvMapStrength() > 0.0f ) || mat->GetDetailTexture()
            || MaterialFx::HasVertexMotion( mat ) || MaterialLayers::Has( mat ) || IsItemMaterial( mat );
    }

    size_t g_WaveFrame = SIZE_MAX;
    float g_WaveNowMs = 0.0f;
    float g_WavePrevMs = 0.0f;

    uint32_t AcquireSlot( zCMaterial* mat ) {
        std::lock_guard lock( g_Mutex );
        if ( auto it = g_MaterialSlot.find( mat ); it != g_MaterialSlot.end() ) return it->second;
        for ( uint32_t s = 1; s < MaterialFx::kMaxSlots; ++s ) {
            if ( g_SlotMaterial[s] ) continue;
            g_SlotMaterial[s] = mat;
            g_MaterialSlot.emplace( mat, s );
            g_HighestSlot = std::max( g_HighestSlot, s );
            return s;
        }
        if ( !g_OverflowLogged ) {
            g_OverflowLogged = true;
            Logging::Wrn( "MaterialFx: more than {} materials with scroll, env map or detail texture; the rest lose them on D3D12",
                MaterialFx::kMaxSlots - 1 );
        }
        return 0;
    }
}

bool MaterialFx::GetOffset( zCMaterial* mat, float2& offset ) {
    if ( !mat || !mat->HasTexAniMap() ) return false;
    const XMFLOAT2 delta = mat->GetTexAniMapDelta();
    const double time = Engine::GAPI->GetTotalTime();
    const double u = delta.x * time;
    const double v = delta.y * time;
    offset = float2( static_cast<float>( u - std::floor( u ) ), static_cast<float>( v - std::floor( v ) ) );
    return true;
}

float MaterialFx::GetEnvStrength( zCMaterial* mat ) {
    if ( !mat || !Engine::GAPI->GetRendererState().RendererSettings.EnvMapping || !mat->GetEnvMapEnabled() ) return 0.0f;
    const float strength = std::max( mat->GetEnvMapStrength(), 0.0f );
    return mat->GetMatGroup() == zMAT_GROUP_WATER ? -strength : strength;   // ZenGin adds the water env stage
}

void MaterialFx::AddItemMaterial( zCMaterial* mat ) {
    if ( !mat ) return;
    std::lock_guard lock( g_Mutex );
    g_ItemMaterials.insert( mat );
}

float MaterialFx::GetItemEnvFactor( zCMaterial* mat ) {
    return mat && IsItemMaterial( mat ) ? ItemEnvFactor( mat ) : 0.0f;
}

float MaterialFx::GetEnvGlobal() {
    const auto& s = Engine::GAPI->GetRendererState().RendererSettings;
    return s.EnvMapping ? Engine::GAPI->GetSkyLightIntensity() * s.EnvMappingStrength : 0.0f;
}

float MaterialFx::GetObjectEnvGlobal() {
    const auto& s = Engine::GAPI->GetRendererState().RendererSettings;
    return s.EnvMapping ? Engine::GAPI->GetSkyLightIntensity( false ) * Engine::GAPI->GetSkyPolyLight() * s.EnvMappingStrength : 0.0f;
}

zCTexture* MaterialFx::GetEnvTexture( bool water ) {
#ifdef BUILD_GOTHIC_2_6_fix
    if ( Engine::GAPI->GetRendererState().RendererSettings.MetalReflections == GothicRendererSettings::METAL_REFLECTIONS_SKY_PICTURE ) return nullptr;
    static zCTexture* textures[2] = {};
    static bool loaded = false;
    if ( !loaded ) {
        // The first frames come before ZenGin can load textures: it aborts there (Archolos: "DEFAULT.TGA not found")
        const auto* world = Engine::GAPI->GetLoadedWorldInfo();
        if ( !world || !world->BspTree ) return nullptr;
        loaded = true;
        const char* const keys[2][2] = { { "zEnvMapTextureName", "zFlare1.tga" }, { "zWaterEnvMapTextureName", "CloudEnv_Bright.tga" } };
        for ( int i = 0; i < 2; ++i ) {
            const zSTRING section( "ENGINE" );
            zSTRING name;
            {
                // Returns by value: the callee constructs the string in `raw`
                alignas( zSTRING ) std::byte raw[sizeof( zSTRING )];
                zSTRING* read = reinterpret_cast<zSTRING*( __fastcall* )( void*, int, void*, const zSTRING&, const char*, const char* )>(
                    GothicMemoryLocations::zCOption::ReadString )( zCOption::GetOptions(), 0, raw, section, keys[i][0], keys[i][1] );
                name = read->ToChar();
                read->~zSTRING();
            }
            textures[i] = reinterpret_cast<zCTexture*( __cdecl* )( zSTRING&, int )>( GothicMemoryLocations::zCTexture::Load )( name, 0 );
            if ( !textures[i] ) Logging::Wrn( "MaterialFx: env texture {} ({}) not found; using the sky picture", name.ToChar(), keys[i][0] );
        }
    }
    return textures[water ? 1 : 0];
#else
    return nullptr;   // G1 has no env mapping; the Spacer keeps the sky picture
#endif
}

bool MaterialFx::HasEnvObjects() { return g_HasEnvObjects; }

bool MaterialFx::HasWaves( zCMaterial* mat ) {
#ifdef BUILD_GOTHIC_2_6_fix
    return mat && mat->GetWaveMode() != zTMode_NONE && mat->GetWaveMaxAmplitude() > 0.0f;
#else
    return false;   // G1 materials have no wave fields
#endif
}

bool MaterialFx::IsWaveBorder( zCMaterial* mat ) {
    if ( !mat || !g_AnyWaveBorder.load( std::memory_order_acquire ) ) return false;
    std::lock_guard lock( g_BorderMutex );
    return mat && g_WaveBorder.contains( mat );
}

bool MaterialFx::HasVertexMotion( zCMaterial* mat ) {
    return HasWaves( mat ) || IsWaveBorder( mat );
}

const std::vector<uint32_t>& MaterialFx::GetWorldWaveSources() {
    return g_WorldWaveSources;
}

uint32_t MaterialFx::GetWorldWaveSourcesVersion() {
    return g_WorldWaveSourcesVersion;
}

void MaterialFx::SetWorldWaveSources( const std::vector<zCMaterial*>& sources, const std::vector<zCMaterial*>& border ) {
    std::vector<uint32_t> packed;
    if ( !border.empty() ) {
        // Slots first (g_Mutex), then the border set (g_BorderMutex): never both at once in the other order
        std::unordered_map<zCMaterial*, uint32_t> slotOf;
        packed.assign( ( sources.size() + 1 ) / 2, 0u );
        for ( size_t v = 0; v < sources.size(); ++v ) {
            zCMaterial* src = sources[v];
            if ( !src ) continue;
            auto [it, inserted] = slotOf.try_emplace( src, 0u );
            if ( inserted ) it->second = AcquireSlot( src );
            packed[v >> 1] |= ( it->second & 0xFFFFu ) << ( ( v & 1 ) * 16 );
        }
    }
    {
        std::lock_guard lock( g_BorderMutex );
        g_WaveBorder.clear();
        g_WaveBorder.insert( border.begin(), border.end() );
        g_AnyWaveBorder.store( !g_WaveBorder.empty(), std::memory_order_release );
    }
    g_WorldWaveSources = std::move( packed );
    ++g_WorldWaveSourcesVersion;
}

bool MaterialFx::GetWave( zCMaterial* mat, float4& wave ) {
    if ( !HasWaves( mat ) || Engine::GAPI->GetRendererState().RendererSettings.WaterWaves == GothicRendererSettings::WATER_WAVES_OFF )
        return false;
    const float amplitude = mat->GetWaveMaxAmplitude();
    const float grid = mat->GetWaveGridSize();
    if ( !std::isfinite( amplitude ) || !std::isfinite( grid ) ) return false;
    // zTFFT_SLOW/NORMAL/FAST animate at 0.2/0.5/2.0, half of GetWaveSpeed's 0.4/1/4
    wave = float4( amplitude, std::max( grid, 1.0f ), mat->GetWaveSpeed() * 0.5f, mat->GetWaveMode() >= zTMode_AMBIENT_WALL ? 1.0f : 0.0f );
    return true;
}

void MaterialFx::GetWaveTimes( float& nowMs, float& prevMs ) {
    const size_t frame = Engine::GAPI->GetFrameNumber();
    if ( frame != g_WaveFrame ) {
        const float now = Engine::GAPI->GetTotalTime();
        g_WavePrevMs = g_WaveFrame == SIZE_MAX ? now : g_WaveNowMs;
        g_WaveNowMs = now;
        g_WaveFrame = frame;
    }
    nowMs = g_WaveNowMs;
    prevMs = g_WavePrevMs;
}

zCTexture* MaterialFx::GetDetailTexture( zCMaterial* mat, float& scale ) {
    if ( !mat || !Engine::GAPI->GetRendererState().RendererSettings.DetailTextures ) return nullptr;
    zCTexture* tex = mat->GetDetailTexture();
    scale = mat->GetDetailTextureScale();
    return tex && std::isfinite( scale ) && scale > 0.0f ? tex : nullptr;
}

uint32_t MaterialFx::PackDiffuseIndex( uint32_t diffuseSlot, zCMaterial* mat ) {
    if ( !mat || diffuseSlot > kDiffuseSlotMask || !HasStage( mat ) ) return diffuseSlot;
    return diffuseSlot | ( AcquireSlot( mat ) << kSlotShift );
}

bool MaterialFx::FillTable( Entry* table, uint32_t& count, uint32_t envCubeSlot, const std::function<TextureSlots( zCTexture* )>& resolveTexture ) {
    std::lock_guard lock( g_Mutex );
    count = g_MaterialSlot.empty() ? 1u : g_HighestSlot + 1u;
    const float envGlobal = GetObjectEnvGlobal();
    table[0] = {};
    table[0].EnvCubeSlot = envGlobal > 0.0f ? envCubeSlot : 0xFFFFFFFFu;
    table[0].EnvGlobal = envGlobal;
    table[0].EnvStrength = envGlobal > 0.0f ? Engine::GAPI->GetRoomEnvLight() : 0.0f;
    table[0].LayerDiffuse = table[0].LayerMask = 0xFFFFFFFFu;
    if ( envGlobal > 0.0f ) {
        if ( zCTexture* env = GetEnvTexture( false ) ) table[0].LayerDiffuse = resolveTexture( env ).Diffuse;
        if ( zCTexture* env = GetEnvTexture( true ) ) table[0].LayerMask = resolveTexture( env ).Diffuse;
    }
    bool anyWave = false;
    g_HasEnvObjects = false;
    const bool wavesOn = Engine::GAPI->GetRendererState().RendererSettings.WaterWaves != GothicRendererSettings::WATER_WAVES_OFF;
    const bool layersOn = Engine::GAPI->GetRendererState().RendererSettings.MaterialLayers;
    std::lock_guard borderLock( g_BorderMutex );
    for ( uint32_t s = 1; s < count; ++s ) {
        Entry& e = table[s];
        e = {};
        zCMaterial* mat = g_SlotMaterial[s];
        if ( !mat ) continue;
        float2 offset;
        if ( GetOffset( mat, offset ) ) { e.ScrollU = offset.x; e.ScrollV = offset.y; }
        e.EnvStrength = GetEnvStrength( mat );
        if ( g_ItemMaterials.contains( mat ) ) e.EnvGlobal = ItemEnvFactor( mat );
        g_HasEnvObjects |= e.EnvStrength > 0.0f || e.EnvGlobal > 0.0f;
        float scale;
        if ( zCTexture* detail = GetDetailTexture( mat, scale ) ) {
            e.DetailSlot = resolveTexture( detail ).Diffuse;
            e.DetailScale = e.DetailSlot != UINT32_MAX ? scale : 0.0f;
        }
        MaterialLayers::Layer layer;
        zCTexture* blend;
        zCTexture* mask;
        if ( layersOn && MaterialLayers::Resolve( mat, layer, blend, mask ) ) {
            // Both maps resident (or no mask) before the layer shows; slot 0 stays "no layer"
            const TextureSlots b = resolveTexture( blend );
            const TextureSlots m = mask ? resolveTexture( mask ) : TextureSlots{};
            if ( b.Diffuse != 0 && b.Diffuse <= kDiffuseSlotMask && ( !mask || m.Diffuse <= kDiffuseSlotMask ) ) {
                e.LayerDiffuse = b.Diffuse;
                e.LayerMask = mask ? m.Diffuse : 0xFFFFFFFFu;
                e.LayerNormal = b.Normal;
                e.LayerOrm = b.Orm;
                e.LayerUvScale = layer.UvScale;
                e.LayerMaskUvScale = layer.MaskUvScale;
                e.LayerContrast = layer.Contrast;
                e.LayerMaskChannel = layer.MaskChannel;
            }
        }
        float4 wave;
        if ( GetWave( mat, wave ) ) {
            e.Wave[0] = wave.x; e.Wave[1] = wave.y; e.Wave[2] = wave.z; e.Wave[3] = wave.w;
            anyWave = true;
        } else if ( wavesOn && !g_WaveBorder.empty() && g_WaveBorder.contains( mat ) ) {
            e.Wave[0] = -1.0f;   // MaterialFx.hlsl WorldWaveOffset: the vertex's wave source decides
        }
    }
    // The clock only ticks while something waves, so a still table isn't re-uploaded every frame
    if ( anyWave ) {
        GetWaveTimes( table[0].WaveTimeMs, table[0].Wave[0] );
        table[0].Wave[1] = Engine::GAPI->GetRendererState().RendererSettings.ObjectMaterialWaves ? 1.0f : 0.0f;
    }
    if ( count == g_UploadedCount && memcmp( table, g_Uploaded.data(), count * sizeof( Entry ) ) == 0 ) return false;
    memcpy( g_Uploaded.data(), table, count * sizeof( Entry ) );
    g_UploadedCount = count;
    return true;
}

void MaterialFx::OnMaterialDeleted( zCMaterial* mat ) {
    MaterialLayers::OnMaterialDeleted( mat );
    std::lock_guard lock( g_Mutex );
    g_ItemMaterials.erase( mat );
    if ( auto it = g_MaterialSlot.find( mat ); it != g_MaterialSlot.end() ) {
        g_SlotMaterial[it->second] = nullptr;
        g_MaterialSlot.erase( it );
    }
    std::lock_guard borderLock( g_BorderMutex );
    g_WaveBorder.erase( mat );
    g_AnyWaveBorder.store( !g_WaveBorder.empty(), std::memory_order_release );
}
