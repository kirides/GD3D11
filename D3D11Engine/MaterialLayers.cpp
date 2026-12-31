#include "pch.h"
#include "MaterialLayers.h"
#include "GothicAPI.h"
#include "zCMaterial.h"
#include "zCTexture.h"
#include "zSTRING.h"
// rapidjson returns infinity for out-of-range numbers, which clang flags under -ffast-math. Material files hold
// ordinary numbers (NaN/Inf parsing is off by default), so the vendored header stays as it is.
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnan-infinity-disabled"
#endif
#include "include/contrib/rapidjson/include/rapidjson/document.h"
#include "include/contrib/rapidjson/include/rapidjson/error/en.h"
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace {
    constexpr const char* kDir = "system\\GD3D11\\Materials";   // relative to the game's cwd, like the other GD3D11 data

    std::mutex g_Mutex;
    std::unordered_map<std::string, MaterialLayers::Layer> g_Layers;   // file stem -> layer
    std::unordered_map<zCMaterial*, bool> g_HasCache;                  // per material: has a layer file (cleared by Reload)
    bool g_Loaded = false;
    std::atomic<bool> g_NoLayers = false;   // lock-free "no" for the per-draw checks of a game without layer files

    // Layer textures by upper-case name. Each holds the reference zCTexture::Load returned for the whole session (also
    // across Reload): the table may name their slots until the next FillTable, and a handful of textures is cheap.
    std::unordered_map<std::string, zCTexture*> g_Textures;

    std::string Upper( std::string_view s ) {
        std::string r( s );
        for ( char& c : r ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
        return r;
    }

    bool ParseLayer( const std::string& file, const std::string& text, MaterialLayers::Layer& out ) {
        rapidjson::Document doc;
        doc.Parse( text.c_str() );
        if ( doc.HasParseError() ) {
            Logging::Wrn( "MaterialLayers: {}: JSON error at offset {}: {}", file, doc.GetErrorOffset(),
                rapidjson::GetParseError_En( doc.GetParseError() ) );
            return false;
        }
        if ( !doc.IsObject() || !doc.HasMember( "layer" ) || !doc["layer"].IsObject() ) {
            Logging::Wrn( "MaterialLayers: {}: no \"layer\" object", file );
            return false;
        }
        const auto& l = doc["layer"];
        auto str = [&]( const char* key ) -> std::string {
            return l.HasMember( key ) && l[key].IsString() ? Upper( l[key].GetString() ) : std::string();
        };
        auto num = [&]( const char* key, float def, float lo, float hi ) {
            if ( !l.HasMember( key ) || !l[key].IsNumber() ) return def;
            const float v = static_cast<float>( l[key].GetDouble() );
            return std::isfinite( v ) ? std::clamp( v, lo, hi ) : def;
        };
        out = {};
        out.Texture = str( "texture" );
        out.Mask = str( "mask" );
        if ( out.Texture.empty() ) {
            Logging::Wrn( "MaterialLayers: {}: \"layer.texture\" missing", file );
            return false;
        }
        const std::string ch = str( "maskChannel" );
        out.MaskChannel = ch == "G" ? 1u : ch == "B" ? 2u : ch == "A" ? 3u : 0u;
        out.UvScale = num( "uvScale", 1.0f, 1.0f / 64.0f, 64.0f );
        out.MaskUvScale = num( "maskUvScale", 1.0f, 1.0f / 64.0f, 64.0f );
        out.Contrast = num( "contrast", 1.0f, 0.0f, 64.0f );
        return true;
    }

    int LoadLocked() {
        g_NoLayers.store( false, std::memory_order_release );
        g_Layers.clear();
        g_HasCache.clear();
        g_Loaded = true;
        std::error_code ec;
        if ( !std::filesystem::is_directory( kDir, ec ) ) return 0;
        for ( const auto& e : std::filesystem::directory_iterator( kDir, ec ) ) {
            if ( !e.is_regular_file( ec ) ) continue;
            const std::filesystem::path& p = e.path();
            if ( Upper( p.extension().string() ) != ".JSON" ) continue;
            std::ifstream in( p, std::ios::binary );
            std::stringstream ss;
            ss << in.rdbuf();
            MaterialLayers::Layer layer;
            if ( ParseLayer( p.filename().string(), ss.str(), layer ) )
                g_Layers[Upper( p.stem().string() )] = std::move( layer );
        }
        return static_cast<int>( g_Layers.size() );
    }

    const MaterialLayers::Layer* FindLocked( zCMaterial* mat ) {
        if ( !g_Loaded ) LoadLocked();   // first use before Reload ran: plain file reads, no engine calls
        g_NoLayers.store( g_Layers.empty(), std::memory_order_release );
        if ( g_Layers.empty() ) return nullptr;
        const std::string stem = MaterialLayers::FileStem( mat->GetNameView() );
        if ( stem.empty() ) return nullptr;
        auto it = g_Layers.find( stem );
        return it != g_Layers.end() ? &it->second : nullptr;
    }

    zCTexture* LoadTexture( const std::string& name ) {
        if ( name.empty() ) return nullptr;
        if ( auto it = g_Textures.find( name ); it != g_Textures.end() ) return it->second;
        zSTRING file( name.c_str() );
        // The static multi-channel zCTexture::Load (__cdecl; G2 0x005F36A0, G1 0x005C8AF0): ZenGin's own lookup, VDFs and
        // _compiled included
        zCTexture* tex = reinterpret_cast<zCTexture*( __cdecl* )( zSTRING&, int )>( GothicMemoryLocations::zCTexture::Load )( file, 0 );
        if ( !tex ) Logging::Wrn( "MaterialLayers: zCTexture::Load failed for {}", name );
        g_Textures.emplace( name, tex );
        return tex;
    }
}

std::string MaterialLayers::FileStem( std::string_view materialName ) {
    std::string r = Upper( materialName );
    for ( char& c : r )
        if ( c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' || c == ' '
            || static_cast<unsigned char>( c ) < 32 ) c = '_';
    return r;
}

int MaterialLayers::Reload() {
    int n;
    {
        std::lock_guard lock( g_Mutex );
        n = LoadLocked();
    }
    // Every GPU world material and VOB template re-resolves: one that gains a layer needs its MaterialFx slot packed
    g_MaterialInfoEpoch.fetch_add( 1, std::memory_order_relaxed );
    Logging::Inf( "MaterialLayers: {} material layer file(s) in {}", n, kDir );
    return n;
}

bool MaterialLayers::Has( zCMaterial* mat ) {
    if ( !mat || g_NoLayers.load( std::memory_order_acquire ) ) return false;
    std::lock_guard lock( g_Mutex );
    if ( auto it = g_HasCache.find( mat ); it != g_HasCache.end() ) return it->second;
    const bool has = FindLocked( mat ) != nullptr;
    g_HasCache.emplace( mat, has );
    return has;
}

bool MaterialLayers::Resolve( zCMaterial* mat, Layer& layer, zCTexture*& texture, zCTexture*& mask ) {
    texture = mask = nullptr;
    if ( !Has( mat ) ) return false;
    {
        std::lock_guard lock( g_Mutex );
        const Layer* l = FindLocked( mat );
        if ( !l ) return false;
        layer = *l;
    }
    texture = LoadTexture( layer.Texture );   // main thread only: ZenGin's resource lookup
    mask = layer.Mask.empty() ? nullptr : LoadTexture( layer.Mask );
    return texture && ( layer.Mask.empty() || mask );
}

void MaterialLayers::OnMaterialDeleted( zCMaterial* mat ) {
    std::lock_guard lock( g_Mutex );
    g_HasCache.erase( mat );
}
