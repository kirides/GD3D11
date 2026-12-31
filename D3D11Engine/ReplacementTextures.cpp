#include "ReplacementTextures.h"

#include "Engine.h"
#include "Logging.h"
#include "RHI/GpuDebug.h"
#include "../Shared/StringHash.h"
#include "ThreadPool.h"
#include "VdfsLock.h"
#include "zFILE_VDFS.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

namespace {
    using ReplacementTextures::Kind;
    constexpr size_t kKinds = static_cast<size_t>( Kind::Count );

    // By Kind. No suffix is the end of another one, so the order of the checks does not matter.
    constexpr std::array<std::string_view, kKinds> kSuffixes = { "_NORMAL", "_ORM", "_OR", "_ROUGH", "_FX", "_HEIGHT" };
    constexpr std::array<const char*, 2> kExtensions = { ".ZTX", ".DDS" };   // in the order they are preferred

    constexpr const char* kWorkDir = R"(\_WORK\DATA\TEXTURES\REPLACEMENTS\)";
    constexpr const char* kSystemDir = R"(\SYSTEM\GD3D11\TEXTURES\REPLACEMENTS\NORMALMAPS_)";

    /** One loose folder: per kind and extension the sorted hashes of the texture names. A hit is only a hint. */
    struct Folder {
        std::array<std::array<std::vector<uint32_t>, 2>, kKinds> Hashes;

        bool Has( Kind kind, size_t ext, uint32_t hash ) const {
            const auto& v = Hashes[static_cast<size_t>( kind )][ext];
            return std::binary_search( v.begin(), v.end(), hash );
        }
    };

    std::once_flag s_ListOnce;
    std::string s_WorkPath, s_SystemPath;   // on disk, set by StartListing
    std::atomic<bool> s_Started{ false };
    Folder s_Work, s_System;

    /** ANSI upper case like the file system compares, then the project's hash. */
    void ToUpper( std::string& s ) { CharUpperBuffA( s.data(), static_cast<DWORD>( s.size() ) ); }

    void ListFolder( const std::string& dir, Folder& folder ) {
        const auto start = std::chrono::steady_clock::now();
        uint32_t other = 0;
        WIN32_FIND_DATAA found;
        const HANDLE search = FindFirstFileExA( ( dir + "*" ).c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH );
        if ( search != INVALID_HANDLE_VALUE ) {
            do {
                if ( found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) continue;
                std::string_view name( found.cFileName );
                CharUpperBuffA( found.cFileName, static_cast<DWORD>( name.size() ) );
                const auto ext = std::ranges::find_if( kExtensions, [&]( const char* e ) { return name.ends_with( e ); } );
                if ( ext == kExtensions.end() ) { ++other; continue; }
                name.remove_suffix( 4 );
                const auto suffix = std::ranges::find_if( kSuffixes, [&]( std::string_view s ) { return name.ends_with( s ); } );
                if ( suffix == kSuffixes.end() ) { ++other; continue; }
                name.remove_suffix( suffix->size() );
                folder.Hashes[suffix - kSuffixes.begin()][ext - kExtensions.begin()].push_back( StringHash::Fnv1aUpper( name ) );
            } while ( FindNextFileA( search, &found ) );
            FindClose( search );
        }

        size_t bytes = 0;
        std::array<size_t, kKinds> count{};
        for ( size_t k = 0; k < kKinds; ++k ) {
            for ( auto& v : folder.Hashes[k] ) {
                std::ranges::sort( v );
                v.erase( std::unique( v.begin(), v.end() ), v.end() );
                v.shrink_to_fit();
                count[k] += v.size();
                bytes += v.capacity() * sizeof( uint32_t );
            }
        }
        Logging::Inf( "Replacement textures: {} _NORMAL, {} _ORM, {} _OR, {} _ROUGH, {} _FX, {} _HEIGHT, {} other files in {} ({:.1f} KB, {:.1f} ms)",
            count[0], count[1], count[2], count[3], count[4], count[5], other, dir, bytes / 1024.0,
            std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count() );
    }

    void EnsureListed() {
        std::call_once( s_ListOnce, [] {
            ListFolder( s_WorkPath, s_Work );
            ListFolder( s_SystemPath, s_System );
        } );
    }

    using VdfExistsFn = long( __cdecl* )( const char*, long );
    VdfExistsFn ArchiveLookup() {
        static const VdfExistsFn s_fn = []() -> VdfExistsFn {
            const HMODULE vdfs = VdfsLock::Supported() ? GetModuleHandleA( "vdfs32g.dll" ) : nullptr;
            return vdfs ? reinterpret_cast<VdfExistsFn>( GetProcAddress( vdfs, "vdf_fexists" ) ) : nullptr;
        }();
        return s_fn;
    }

    /** Index lookup in the mounted archives, no disk access. */
    bool InArchives( const std::string& upperPath ) {
        constexpr long kVirtual = 1;   // VDF_VIRTUAL
        const VdfsLock::Scope lock;
        return ArchiveLookup()( upperPath.c_str(), kVirtual ) > 0;
    }

    bool ExistsAnywhere( const std::string& path ) {
        const auto file = zFILE_VDFS::Create( path );
        return file && file->Exists();
    }
}

namespace ReplacementTextures {
    void StartListing( const std::string& gameDirectory, const std::string& gameName ) {
        if ( s_Started.load( std::memory_order_relaxed ) ) return;
        if ( GpuDebug::CommandLineHas( "-GLIVETEXTURES" ) || !ArchiveLookup() ) {
            Logging::Inf( "Replacement textures: every file is checked on disk ({})", ArchiveLookup() ? "-GLIVETEXTURES" : "no archive lookup" );
            return;
        }
        s_WorkPath = gameDirectory + kWorkDir;
        s_SystemPath = gameDirectory + kSystemDir + gameName + '\\';
        s_Started.store( true, std::memory_order_release );
        // A cancelled job does not matter: the first lookup lists the folders itself then
        if ( Engine::WorkerThreadPool ) Engine::WorkerThreadPool->enqueue( []( const std::stop_token& token ) { if ( !token.stop_requested() ) EnsureListed(); } );
    }

    Lookup::Lookup( std::string_view textureName, std::string_view gameName, bool zstd )
        : m_Name( textureName ), m_SystemDir( kSystemDir ), m_Zstd( zstd ), m_Listed( s_Started.load( std::memory_order_acquire ) ) {
        ToUpper( m_Name );
        m_Hash = StringHash::Fnv1aUpper( m_Name );
        m_SystemDir.append( gameName ).push_back( '\\' );
        ToUpper( m_SystemDir );
        if ( m_Listed ) EnsureListed();
    }

    std::string Lookup::Find( Kind kind ) const {
        std::string path;
        path.reserve( MAX_PATH );
        for ( const bool work : { true, false } ) {
            const Folder& folder = work ? s_Work : s_System;
            for ( size_t ext = m_Zstd ? 0 : 1; ext < kExtensions.size(); ++ext ) {
                path.assign( work ? std::string_view( kWorkDir ) : m_SystemDir ).append( m_Name )
                    .append( kSuffixes[static_cast<size_t>( kind )] ).append( kExtensions[ext] );
                // Not listed: no disk access. Listed: the file may be gone by now, or only share the hash.
                if ( m_Listed && !folder.Has( kind, ext, m_Hash ) ? InArchives( path ) : ExistsAnywhere( path ) ) return path;
            }
        }
        return {};
    }
}
