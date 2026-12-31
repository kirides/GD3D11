// GDX_Updater.exe, started by the renderer (D3D11Engine\UpdateNotifier.cpp):
//   check   <game folder> <stable|nightly> <VERSION_NUMBER> <BUILD_DATE>   looks for a newer build, writes the result to update.ini
//   install <game folder> <process id>   downloads that build, installs it once the game has quit
// See README.md for update.ini.
#include "Net.h"
#include "Package.h"
#include "Release.h"
#include "../Shared/UpdaterProtocol.h"

#include <shellapi.h>
#include <ctime>
#include <fstream>
#include <system_error>

#pragma comment( lib, "shell32.lib" )
#pragma comment( lib, "user32.lib" )

namespace fs = std::filesystem;

namespace {
    constexpr size_t kMaxReply = 16u << 20;
    constexpr size_t kMaxPackage = 512u << 20;

    std::wstring Widen( std::string_view text, UINT codePage = CP_UTF8 ) {
        std::wstring wide( MultiByteToWideChar( codePage, 0, text.data(), static_cast<int>( text.size() ), nullptr, 0 ), L'\0' );
        MultiByteToWideChar( codePage, 0, text.data(), static_cast<int>( text.size() ), wide.data(), static_cast<int>( wide.size() ) );
        return wide;
    }

    std::string Narrow( std::wstring_view text ) {
        std::string narrow( WideCharToMultiByte( CP_UTF8, 0, text.data(), static_cast<int>( text.size() ), nullptr, 0, nullptr, nullptr ), '\0' );
        WideCharToMultiByte( CP_UTF8, 0, text.data(), static_cast<int>( text.size() ), narrow.data(), static_cast<int>( narrow.size() ), nullptr, nullptr );
        return narrow;
    }

    /** what() in UTF-8. File errors of the STL are in the system's language and code page. */
    std::string Message( const std::exception& e ) {
        if ( dynamic_cast<const std::system_error*>( &e ) ) return Narrow( Widen( e.what(), CP_ACP ) );
        return e.what();
    }

    /** System\GD3D11\Update: update.ini, the log and, while installing, the new and the replaced files. */
    class UpdateFolder {
    public:
        explicit UpdateFolder( const fs::path& game ) : m_folder( game / L"System" / L"GD3D11" / L"Update" ) {
            fs::create_directories( m_folder );
            if ( !std::ofstream( LogPath(), std::ios::app ) ) throw std::runtime_error( "The folder can't be written" );
        }

        void Set( const wchar_t* key, std::string_view value ) const {
            // The profile API ends a value at the first line break; other control characters have no business here either.
            std::string line( value );
            std::ranges::replace_if( line, []( unsigned char c ) { return c < 0x20; }, ' ' );
            WritePrivateProfileStringW( L"Update", key, Widen( line ).c_str(), Ini().c_str() );
        }

        std::string Get( const wchar_t* key ) const {
            wchar_t value[2048] = {};
            GetPrivateProfileStringW( L"Update", key, L"", value, _countof( value ), Ini().c_str() );
            return Narrow( value );
        }

        void Log( std::string_view text ) const {
            const std::time_t now = std::time( nullptr );
            char stamp[32] = {};
            std::strftime( stamp, sizeof( stamp ), "%Y-%m-%d %H:%M:%S  ", std::localtime( &now ) );
            std::ofstream( LogPath(), std::ios::app ) << stamp << text << '\n';
        }

        fs::path Staging() const { return m_folder / L"new"; }
        fs::path Backup() const { return m_folder / L"old"; }

        void Clean() const {
            std::error_code ignored;   // this exe itself may be in the backup, the next run gets it
            fs::remove_all( Staging(), ignored );
            fs::remove_all( Backup(), ignored );
        }

    private:
        std::wstring Ini() const { return ( m_folder / L"update.ini" ).wstring(); }
        fs::path LogPath() const { return m_folder / L"updater.log"; }
        fs::path m_folder;
    };

    void Check( const UpdateFolder& folder, bool nightly, const std::string& rendererVersion, const std::string& builtOn ) {
        const std::string running = Release::PackageVersion( rendererVersion );
        if ( running.empty() ) throw std::runtime_error( "Local builds are not updated" );

        const auto reply = Net::Get( Release::ApiUrl( nightly ), kMaxReply );
        const auto builds = Release::Parse( { reinterpret_cast<const char*>( reply.data() ), reply.size() }, nightly );
        const auto update = Release::FindUpdate( builds, running, builtOn );

        // Also written when it isn't newer, so that the settings window can say so.
        const Release::Build found = builds.empty() ? Release::Build{} : builds.front();
        folder.Set( L"Page", found.Page );
        folder.Set( L"Url", found.Url );
        folder.Set( L"Sha256", found.Sha256 );
        folder.Set( L"Channel", nightly ? "nightly" : "stable" );
        folder.Set( L"CheckedBy", rendererVersion );
        folder.Set( L"CheckError", "" );
        folder.Set( L"Error", "" );
        folder.Set( L"Status", update ? "available" : "current" );
        // Last: the game may end a check to install the version it has already shown.
        folder.Set( L"Version", found.Version );
        folder.Log( running + ( nightly ? ", nightly: " : ", stable: " ) + ( update ? found.Version + " is available" : "nothing newer" ) );
    }

    void Install( const UpdateFolder& folder, const fs::path& game, HANDLE gameProcess ) {
        const std::string version = folder.Get( L"Version" );
        const std::string url = folder.Get( L"Url" );
        if ( version.empty() || folder.Get( L"Status" ) == "current" || !Release::IsTrustedUrl( url ) ) throw std::runtime_error( "There is no update to install" );

        folder.Set( L"Error", "" );
        folder.Set( L"Status", "downloading" );
        folder.Log( "Downloading " + version );
        folder.Clean();
        std::vector<fs::path> files;
        {
            const auto zip = Net::Get( Widen( url ), kMaxPackage );
            if ( Net::Sha256( zip ) != folder.Get( L"Sha256" ) ) throw std::runtime_error( "The download is damaged (wrong checksum)" );
            files = Package::Extract( zip, folder.Staging() );
        }

        folder.Set( L"Status", "ready" );
        folder.Log( "Ready, waiting for the game to quit" );
        WaitForSingleObject( gameProcess, INFINITE );
        // The player may have started the game again during the download.
        while ( Package::IsGameRunning( game ) ) Sleep( 500 );

        folder.Set( L"Status", "installing" );
        Package::Install( files, folder.Staging(), game, folder.Backup() );
        folder.Set( L"Status", "installed" );
        folder.Log( "Installed " + version + " (" + std::to_string( files.size() ) + " files)" );
    }
}

int WINAPI wWinMain( HINSTANCE, HINSTANCE, PWSTR, int ) {
    int argc = 0;
    const std::unique_ptr<LPWSTR, decltype( &LocalFree )> argv( CommandLineToArgvW( GetCommandLineW(), &argc ), &LocalFree );
    const std::wstring_view command = argc > 1 ? argv.get()[1] : L"";
    const bool check = command == L"check" && argc == 6;
    const bool install = command == L"install" && argc == 4;
    if ( !check && !install ) return UpdaterProtocol::WrongArguments;

    // Opened first: later the id could belong to another process.
    const std::unique_ptr<void, decltype( &CloseHandle )> gameProcess(
        install ? OpenProcess( SYNCHRONIZE, FALSE, wcstoul( argv.get()[3], nullptr, 10 ) ) : nullptr, &CloseHandle );

    // One updater per game folder at a time, also with two games of the same folder running.
    const std::wstring gameFolder = argv.get()[2];
    const std::wstring runName = UpdaterProtocol::MutexName( L"Run", gameFolder );
    const std::wstring installName = UpdaterProtocol::MutexName( L"Install", gameFolder );
    const std::unique_ptr<void, decltype( &CloseHandle )> mutex( CreateMutexW( nullptr, FALSE, runName.c_str() ), &CloseHandle );
    if ( !mutex || GetLastError() == ERROR_ALREADY_EXISTS ) return UpdaterProtocol::AlreadyRunning;

    // Tells a game that was started again that its update is already on the way.
    const std::unique_ptr<void, decltype( &CloseHandle )> installing( install ? CreateMutexW( nullptr, FALSE, installName.c_str() ) : nullptr, &CloseHandle );

    try {
        const fs::path game = gameFolder;
        const UpdateFolder folder( game );
        try {
            if ( check ) {
                folder.Clean();
                Check( folder, argv.get()[3] == std::wstring_view( L"nightly" ), Narrow( argv.get()[4] ), Narrow( argv.get()[5] ) );
            } else {
                if ( !gameProcess ) throw std::runtime_error( "The game is not running" );
                Install( folder, game, gameProcess.get() );
                folder.Clean();
            }
            return UpdaterProtocol::Done;
        } catch ( const std::exception& e ) {
            const std::string reason = Message( e );
            folder.Log( "Failed: " + reason );
            // A failed check (no internet) leaves the last result alone.
            if ( check ) {
                folder.Set( L"CheckError", reason );
                return UpdaterProtocol::Failed;
            }
            folder.Set( L"Error", reason );
            folder.Set( L"Status", "failed" );
            // While the game runs its settings window shows the error.
            if ( gameProcess && WaitForSingleObject( gameProcess.get(), 0 ) == WAIT_OBJECT_0 ) {
                MessageBoxW( nullptr, ( L"GD3D11 could not be updated.\n\n" + Widen( reason ) + L"." ).c_str(), L"GD3D11", MB_ICONWARNING );
            }
        }
    } catch ( const std::exception& ) {
        return UpdaterProtocol::FolderNotWritable;
    }
    return UpdaterProtocol::Failed;
}
