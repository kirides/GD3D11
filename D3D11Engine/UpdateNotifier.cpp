#include "UpdateNotifier.h"
#include "Logging.h"
#include "../Shared/UpdaterProtocol.h"

#include <array>
#include <filesystem>
#include <optional>

namespace {
    HANDLE s_updater = nullptr;     // the last GDX_Updater.exe started, kept to see whether it still runs
    bool s_installing = false;      // ...and whether it was started to install
    ULONGLONG s_lastRead = 0;
    std::optional<UpdateNotifier::EChannel> s_checked;  // last channel asked for in this session
    std::optional<UpdateNotifier::EChannel> s_shown;    // channel s_state belongs to
    bool s_justUpdated = false;
    bool s_startFailed = false;
    UpdateNotifier::State s_state;

    /** The folder with System and Data, from the exe's path: the working directory isn't Unicode-safe. */
    const std::filesystem::path& GameFolder() {
        static const std::filesystem::path folder = [] {
            std::array<wchar_t, 1024> exe = {};
            GetModuleFileNameW( nullptr, exe.data(), static_cast<DWORD>( exe.size() ) - 1 );
            return std::filesystem::path( exe.data() ).parent_path().parent_path();
        }();
        return folder;
    }

    const std::wstring& IniPath() {
        static const std::wstring path = ( GameFolder() / L"System\\GD3D11\\Update\\update.ini" ).wstring();
        return path;
    }

    std::string Read( const wchar_t* key ) {
        std::array<wchar_t, 1024> value = {};
        GetPrivateProfileStringW( L"Update", key, L"", value.data(), static_cast<DWORD>( value.size() ), IniPath().c_str() );
        std::array<char, 2048> narrow = {};
        WideCharToMultiByte( CP_UTF8, 0, value.data(), -1, narrow.data(), static_cast<int>( narrow.size() ) - 1, nullptr, nullptr );
        return narrow.data();
    }

    const char* NameOf( UpdateNotifier::EChannel channel ) {
        return channel == UpdateNotifier::EChannel::Nightly ? "nightly" : "stable";
    }

    /** For plain ASCII only. */
    std::wstring Widen( std::string_view text ) {
        return { text.begin(), text.end() };
    }

    bool IsRunning() {
        return s_updater && WaitForSingleObject( s_updater, 0 ) == WAIT_TIMEOUT;
    }

    /** Why the last start of GDX_Updater.exe brought no result, else empty. A failed installation has its own status. */
    std::string Problem() {
        if ( s_startFailed ) return "System\\GD3D11\\Bin\\GDX_Updater.exe could not be started. An antivirus program may have blocked or removed it.";
        DWORD code = UpdaterProtocol::Done;
        if ( !s_updater || IsRunning() || !GetExitCodeProcess( s_updater, &code ) ) return {};
        if ( code == UpdaterProtocol::FolderNotWritable ) return "The folder System\\GD3D11\\Update can't be written, so updates don't work.";
        if ( s_installing || code == UpdaterProtocol::Done || code == UpdaterProtocol::AlreadyRunning ) return {};
        const std::string reason = Read( L"CheckError" );
        return reason.empty() ? "The last check failed." : "The last check failed: " + reason + ".";
    }

    /** The game was closed and started again while GDX_Updater.exe still downloads or waits. */
    bool IsInstalledByPreviousRun( const std::string& status ) {
        if ( status != "downloading" && status != "ready" && status != "installing" ) return false;
        const HANDLE mutex = OpenMutexW( SYNCHRONIZE, FALSE, UpdaterProtocol::MutexName( L"Install", GameFolder().wstring() ).c_str() );
        if ( mutex ) CloseHandle( mutex );
        return mutex != nullptr;
    }

    bool Start( const std::wstring& command, bool install ) {
        if ( IsRunning() ) return false;
        if ( s_updater ) CloseHandle( s_updater );
        s_updater = nullptr;
        s_installing = install;
        s_lastRead = 0;

        const std::wstring exe = ( GameFolder() / L"System\\GD3D11\\Bin\\GDX_Updater.exe" ).wstring();
        std::wstring commandLine = L"\"" + exe + L"\" " + command;
        STARTUPINFOW startup = {};
        startup.cb = sizeof( startup );
        PROCESS_INFORMATION process = {};
        s_startFailed = !CreateProcessW( exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process );
        if ( s_startFailed ) {
            Logging::Wrn( "UpdateNotifier: can't start GDX_Updater.exe (error {})", static_cast<uint32_t>( GetLastError() ) );
            return false;
        }
        CloseHandle( process.hThread );
        s_updater = process.hProcess;
        return true;
    }

    /** The backslash at the end of "D:\" would escape the closing quote, so it is doubled. */
    std::wstring Quoted( const std::wstring& text ) {
        return L" \"" + text + ( text.ends_with( L'\\' ) ? L"\\\"" : L"\"" );
    }
}

bool UpdateNotifier::IsSupported() {
#if defined(IS_DEV_BUILD) || defined(BUILD_SPACER) || defined(BUILD_SPACER_NET)
    return false;
#else
    return true;
#endif
}

void UpdateNotifier::OnGameStart() {
    if ( !IsSupported() || Read( L"Status" ) != "installed" ) return;
    // Tagged builds are "<version>-<hash>".
    const std::string version = Read( L"Version" );
    s_justUpdated = !version.empty() && ( version == VERSION_NUMBER || std::string_view( VERSION_NUMBER ).starts_with( version + "-" ) );
    WritePrivateProfileStringW( L"Update", L"Status", L"current", IniPath().c_str() );
}

bool UpdateNotifier::WasJustUpdated() {
    return s_justUpdated;
}

void UpdateNotifier::Check( EChannel channel ) {
    // While another one runs, GetState tries again.
    if ( !IsSupported() || IsRunning() ) return;
    s_checked = channel;
    if ( Start( L"check" + Quoted( GameFolder().wstring() ) + Quoted( Widen( NameOf( channel ) ) )
        + Quoted( Widen( VERSION_NUMBER ) ) + Quoted( Widen( BUILD_DATE ) ), false ) ) {
        Logging::Inf( "UpdateNotifier: looking for a newer {} build", NameOf( channel ) );
    }
}

const UpdateNotifier::State& UpdateNotifier::GetState( EChannel channel ) {
    const ULONGLONG now = GetTickCount64();
    if ( s_lastRead != 0 && s_shown == channel && now - s_lastRead < 1000 ) return s_state;
    if ( s_checked != channel ) Check( channel );
    s_lastRead = now;
    s_shown = channel;

    s_state = {};
    s_state.Problem = Problem();
    // After an update, or a change of the channel, the file still has the old result.
    if ( !IsSupported() || Read( L"CheckedBy" ) != VERSION_NUMBER || Read( L"Channel" ) != NameOf( channel ) ) return s_state;

    s_state.Version = Read( L"Version" );
    s_state.Page = Read( L"Page" );
    const std::string status = Read( L"Status" );
    if ( s_state.Version.empty() || status == "current" ) return s_state;

    const bool ownInstall = s_installing && IsRunning();
    if ( ownInstall || IsInstalledByPreviousRun( status ) ) {
        s_state.Status = status == "ready" ? EStatus::Ready : EStatus::Downloading;
        s_state.CanCancel = ownInstall;
    } else if ( Read( L"Skip" ) == s_state.Version ) {
        s_state.Status = EStatus::Skipped;
    } else if ( status == "failed" ) {
        s_state.Status = EStatus::Failed;
        s_state.Error = Read( L"Error" );
    } else {
        s_state.Status = EStatus::Available;
    }
    return s_state;
}

void UpdateNotifier::Install() {
    // A check that is still running would only confirm what the player has just seen.
    if ( !s_installing && IsRunning() ) {
        TerminateProcess( s_updater, UpdaterProtocol::Done );
        WaitForSingleObject( s_updater, 1000 );
    }
    if ( Start( L"install" + Quoted( GameFolder().wstring() ) + L" " + std::to_wstring( GetCurrentProcessId() ), true ) ) {
        Logging::Inf( "UpdateNotifier: {} will be installed when the game quits", s_state.Version );
    }
}

void UpdateNotifier::CancelInstall() {
    // It only touches the game's files after this process has ended, so there is nothing to undo.
    if ( s_installing && IsRunning() ) TerminateProcess( s_updater, UpdaterProtocol::Done );
    s_installing = false;
    s_lastRead = 0;
}

void UpdateNotifier::SkipVersion( bool skip ) {
    WritePrivateProfileStringW( L"Update", L"Skip", skip ? Widen( s_state.Version ).c_str() : nullptr, IniPath().c_str() );
    s_lastRead = 0;
}
