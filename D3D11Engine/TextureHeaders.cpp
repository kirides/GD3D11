#include "pch.h"
#include "TextureHeaders.h"
#include "ZTexFile.h"
#include "zCTexture.h"
#include "zFILE_VDFS.h"

#include <shared_mutex>
#include <thread>

namespace TextureHeaders {
namespace {
    constexpr char kCompiledDir[] = R"(\_WORK\DATA\TEXTURES\_COMPILED\)";

    struct NameHash {
        using is_transparent = void;
        size_t operator()( std::string_view s ) const { return std::hash<std::string_view>{}( s ); }
    };

    std::shared_mutex s_Mutex;
    std::unordered_map<std::string, Info, NameHash, std::equal_to<>> s_Cache;

    bool Lookup( std::string_view key, Info& out ) {
        std::shared_lock lock( s_Mutex );
        auto it = s_Cache.find( key );
        if ( it == s_Cache.end() ) return false;
        out = it->second;
        return true;
    }

    Info ReadHeader( std::string_view key ) {
        Info info;
        const std::string path = std::string( kCompiledDir ) + std::string( key ) + "-C.TEX";
        zFILE_VDFS::Ptr file = zFILE_VDFS::Create( path );
        if ( !file || !file->Exists() || file->Open( false ) != zERROR_NONE ) return info;

        ZTex::Header h{};
        ZTex::Layout layout{};
        const long fileSize = file->Size();
        const bool ok = file->Read( &h, sizeof( h ) ) == sizeof( h );
        if ( ok && ZTex::IsValid( h ) && h.Format == TextureZstd::kZTexFormat ) {
            std::vector<uint8_t> tables;
            TextureZstd::View view;
            info.Valid = ZTex::ReadGztx( *file, fileSize, tables, view );
            file->Close();
            if ( info.Valid ) {
                info.Format = h.Format;
                info.Width = view.Header->Width;
                info.Height = view.Header->Height;
                info.MipCount = view.Header->MipCount;
                info.HasAlpha = ( view.Header->Flags & TextureZstd::FlagHasAlpha ) != 0;
            }
            return info;
        }
        file->Close();
        if ( !ok || !ZTex::IsValid( h ) ) return info;

        info.Format = h.Format;
        info.Width = h.Width;
        info.Height = h.Height;
        info.MipCount = h.MipCount;
        if ( ZTex::Describe( h.Format, layout ) ) {
            info.HasAlpha = layout.HasAlpha;
            info.Valid = static_cast<size_t>( fileSize ) == sizeof( h ) + ZTex::SrcTailBytes( h, layout, 0 );
        }   // PAL8: no alpha in texFormatInfoList, and we leave loading it to ZENGIN (Valid stays false)
        return info;
    }

    void Store( std::string_view key, const Info& info ) {
        std::unique_lock lock( s_Mutex );
        s_Cache.try_emplace( std::string( key ), info );
    }
}

std::string_view KeyOf( zCTexture* tex ) {
    if ( !tex ) return {};
    const std::string_view name = tex->GetNameView();
    // LoadResourceData only loads names with a 3-letter extension.
    if ( name.size() < 5 || name[name.size() - 4] != '.' ) return {};
    std::string_view key = name.substr( 0, name.size() - 4 );
    if ( const size_t slash = key.find_last_of( "\\/" ); slash != std::string_view::npos ) key.remove_prefix( slash + 1 );
    return key;
}

Info Get( std::string_view key ) {
    Info info;
    if ( key.empty() || Lookup( key, info ) ) return info;
    info = ReadHeader( key );
    Store( key, info );
    return info;
}

bool HasAlpha( zCTexture* tex ) {
    if ( !tex ) return false;
    if ( tex->HasAlphaChannel() || tex->GetCacheState() == zRES_CACHED_IN ) return tex->HasAlphaChannel();
    return Get( KeyOf( tex ) ).HasAlpha;
}

bool KnownAlpha( zCTexture* tex, bool& alpha ) {
    alpha = false;
    if ( !tex ) return false;
    if ( tex->HasAlphaChannel() || tex->GetCacheState() == zRES_CACHED_IN ) {
        alpha = tex->HasAlphaChannel();
        return true;
    }
    const Info info = Get( KeyOf( tex ) );
    alpha = info.HasAlpha;
    return info.Valid;
}

size_t Prefetch( std::vector<std::string> keys ) {
    ZoneScopedN( "TextureHeaders::Prefetch" );
    {
        std::shared_lock lock( s_Mutex );
        std::erase_if( keys, []( const std::string& k ) { return k.empty() || s_Cache.contains( k ); } );
    }
    std::sort( keys.begin(), keys.end() );
    keys.erase( std::unique( keys.begin(), keys.end() ), keys.end() );
    if ( keys.empty() ) return 0;

    const auto start = std::chrono::steady_clock::now();
    std::vector<Info> infos( keys.size() );
    std::atomic<size_t> next{ 0 };
    auto work = [&] {
        for ( size_t i; ( i = next.fetch_add( 1 ) ) < keys.size(); ) infos[i] = ReadHeader( keys[i] );
    };
    const unsigned n = std::clamp( std::thread::hardware_concurrency(), 1u, 8u );
    std::vector<std::thread> threads;
    for ( unsigned t = 1; t < n && t < keys.size(); ++t ) threads.emplace_back( work );
    work();
    for ( std::thread& t : threads ) t.join();

    size_t alpha = 0, valid = 0;
    {
        std::unique_lock lock( s_Mutex );
        for ( size_t i = 0; i < keys.size(); ++i ) {
            s_Cache.try_emplace( keys[i], infos[i] );
            alpha += infos[i].HasAlpha;
            valid += infos[i].Valid;
        }
    }
    Logging::Inf( "TextureHeaders: read {} headers ({} compiled, {} with alpha) in {:.1f} ms", keys.size(), valid, alpha,
        std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count() );
    return keys.size();
}

void Clear() {
    std::unique_lock lock( s_Mutex );
    s_Cache.clear();
}
}
