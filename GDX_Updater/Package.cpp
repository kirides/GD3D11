#include "Package.h"

#include <fstream>

#pragma warning( push, 0 )
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "contrib/zip/src/miniz.h"
#pragma warning( pop )

namespace fs = std::filesystem;

namespace {
    std::string Lower( std::string text ) {
        for ( char& c : text ) {
            if ( c >= 'A' && c <= 'Z' ) c += 'a' - 'A';
        }
        return text;
    }

    /** Only plain relative paths below System and Data may come out of a package. */
    bool IsSafeName( std::string_view name ) {
        if ( !name.starts_with( "System/" ) && !name.starts_with( "Data/" ) ) return false;
        for ( const char c : name ) {
            if ( c < 0x20 || c == 0x7F || std::string_view( "\\:*?\"<>|" ).find( c ) != std::string_view::npos ) return false;
        }
        for ( size_t start = 0; start <= name.size(); ) {
            const size_t end = std::min( name.find( '/', start ), name.size() );
            const std::string_view part = name.substr( start, end - start );
            if ( part.empty() || part.ends_with( '.' ) || part.ends_with( ' ' ) ) return false;
            start = end + 1;
        }
        return true;
    }

    /** Settings belong to the player, whatever a package contains. */
    bool IsPlayerFile( const std::string& name ) {
        const std::string lower = Lower( name );
        return lower == "system/gdx_fixes.ini" || lower == "system/gd3d11/usersettings.ini"
            || lower.starts_with( "system/gd3d11/zenresources/" ) || lower.starts_with( "system/gd3d11/update/" );
    }

    /** Virus scanners like to hold new files for a moment. */
    bool Move( const fs::path& from, const fs::path& to ) {
        for ( int attempt = 0; ; attempt++ ) {
            if ( MoveFileExW( from.c_str(), to.c_str(), MOVEFILE_COPY_ALLOWED ) ) return true;
            const DWORD error = GetLastError();
            if ( attempt == 15 || ( error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED && error != ERROR_LOCK_VIOLATION ) ) {
                SetLastError( error );
                return false;
            }
            Sleep( 200 );
        }
    }
}

std::vector<fs::path> Package::Extract( std::span<const uint8_t> zip, const fs::path& staging ) {
    mz_zip_archive archive = {};
    if ( !mz_zip_reader_init_mem( &archive, zip.data(), zip.size(), 0 ) ) throw std::runtime_error( "The package is not a valid zip file" );
    const std::unique_ptr<mz_zip_archive, void( * )( mz_zip_archive* )> close( &archive, []( mz_zip_archive* a ) { mz_zip_reader_end( a ); } );

    std::vector<fs::path> files;
    bool hasLauncher = false;
    bool hasRenderer = false;
    for ( mz_uint i = 0; i < mz_zip_reader_get_num_files( &archive ); i++ ) {
        mz_zip_archive_file_stat stat = {};
        if ( !mz_zip_reader_file_stat( &archive, i, &stat ) ) throw std::runtime_error( "The package is damaged" );
        const std::string name = stat.m_filename;
        if ( name.ends_with( '/' ) || IsPlayerFile( name ) ) continue;
        if ( !IsSafeName( name ) ) throw std::runtime_error( "Unexpected file in the package: " + name );

        size_t size = 0;
        const std::unique_ptr<void, void( * )( void* )> data( mz_zip_reader_extract_to_heap( &archive, i, &size, 0 ), []( void* p ) { mz_free( p ); } );
        if ( !data && stat.m_uncomp_size != 0 ) throw std::runtime_error( "The package is damaged: " + name );

        const fs::path file = fs::path( name ).make_preferred();
        fs::create_directories( ( staging / file ).parent_path() );
        std::ofstream out( staging / file, std::ios::binary | std::ios::trunc );
        if ( size != 0 ) out.write( static_cast<const char*>( data.get() ), static_cast<std::streamsize>( size ) );
        out.close();
        if ( !out ) throw std::runtime_error( "Can't write " + name + " (is the disk full?)" );

        files.push_back( file );
        hasLauncher |= name == "System/ddraw.dll";
        hasRenderer |= name.starts_with( "System/GD3D11/Bin/" );
    }
    if ( !hasLauncher || !hasRenderer ) throw std::runtime_error( "The package has no renderer in it" );

    // The DLLs that know the version go last: after an interrupted installation the old one still asks for the update.
    std::ranges::stable_partition( files, []( const fs::path& file ) { return file.parent_path().filename() != L"Bin"; } );
    return files;
}

bool Package::IsGameRunning( const fs::path& game ) {
    const HANDLE file = CreateFileW( ( game / L"System" / L"ddraw.dll" ).c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr );
    if ( file == INVALID_HANDLE_VALUE ) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle( file );
    return false;
}

void Package::Install( const std::vector<fs::path>& files, const fs::path& staging, const fs::path& game, const fs::path& backup ) {
    size_t done = 0;
    size_t lost = 0;
    std::vector<bool> replaced( files.size() );
    std::string problem;
    try {
        for ( ; done < files.size(); done++ ) {
            const fs::path& file = files[done];
            const fs::path target = game / file;
            fs::create_directories( target.parent_path() );
            fs::create_directories( ( backup / file ).parent_path() );
            if ( fs::exists( target ) ) {
                if ( !Move( target, backup / file ) ) throw std::runtime_error( "Can't replace " + file.string() );
                replaced[done] = true;
            }
            if ( !Move( staging / file, target ) ) {
                // This file is only half done, so the loop below doesn't cover it.
                if ( replaced[done] && !Move( backup / file, target ) ) lost++;
                throw std::runtime_error( "Can't write " + file.string() );
            }
        }
        return;
    } catch ( const std::exception& e ) {
        problem = e.what();
    }

    while ( done-- > 0 ) {
        const fs::path& file = files[done];
        if ( !Move( game / file, staging / file ) || ( replaced[done] && !Move( backup / file, game / file ) ) ) lost++;
    }
    if ( lost != 0 ) throw std::runtime_error( problem + ". " + std::to_string( lost ) + " old files could not be put back, please install GD3D11 again by hand" );
    throw std::runtime_error( problem + ". The previous version was kept" );
}
