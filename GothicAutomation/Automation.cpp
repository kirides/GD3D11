#include "Automation.h"
#include "../D3D11Engine/Detours/detours.h"
#include <vector>

namespace Automation {
    std::string g_Dir;
    volatile BYTE* g_Keys = nullptr;
    size_t g_Frame = 0;

    namespace {
        bool g_Active = false;
        std::vector<GothicAutomationClient> g_Clients;
        struct Line { int level; std::string text; };
        std::vector<Line> g_EarlyLog;      // replayed to clients that register later
        CRITICAL_SECTION g_LogLock;        // the DirectInput wait thread logs too
        std::string g_LastFields;

        bool HasRenderer() {
            for ( const auto& c : g_Clients ) if ( c.flags & GOTHIC_AUTOMATION_RENDERER ) return true;
            return false;
        }

        decltype( &CreateFileMappingA ) g_OrigCreateFileMappingA = CreateFileMappingA;

        /** Gothic's WinMain exits with code 1 when its "Lock_<game>" mapping exists (another Gothic runs, any folder): give
            every run its own name. It is also the first thing WinMain does, when every client has registered. */
        HANDLE WINAPI HookedCreateFileMappingA( HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect, DWORD high, DWORD low, LPCSTR name ) {
            if ( !name || strncmp( name, "Lock_", 5 ) != 0 ) return g_OrigCreateFileMappingA( file, sa, protect, high, low, name );
            static bool started = false;
            if ( !started ) {
                started = true;
                if ( !HasRenderer() ) Dx7Host::Install();
            }
            const std::string unique = std::format( "{}_{}", name, GetCurrentProcessId() );
            Inf( "single-instance lock '{}' renamed to '{}'", name, unique );
            return g_OrigCreateFileMappingA( file, sa, protect, high, low, unique.c_str() );
        }

        HHOOK g_ActivationBlock = nullptr;
        LRESULT CALLBACK ActivationBlockProc( int code, WPARAM wParam, LPARAM lParam ) {
            if ( code == HCBT_ACTIVATE ) return 1;  // nonzero = refuse
            return CallNextHookEx( g_ActivationBlock, code, wParam, lParam );
        }

        /** File-backed, so the driver needs no shared object namespace. */
        bool MapKeys() {
            HANDLE file = CreateFileA( ( g_Dir + "auto_keys.bin" ).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
            HANDLE map = file == INVALID_HANDLE_VALUE ? nullptr : CreateFileMappingA( file, nullptr, PAGE_READWRITE, 0, 256, nullptr );
            g_Keys = map ? static_cast<volatile BYTE*>( MapViewOfFile( map, FILE_MAP_ALL_ACCESS, 0, 0, 256 ) ) : nullptr;
            if ( !g_Keys ) { Err( "cannot map auto_keys.bin ({})", GetLastError() ); return false; }
            memset( const_cast<BYTE*>( g_Keys ), 0, 256 );
            g_Keys[0] = 0xA5;   // handshake for the driver; DIK 0 is unused
            return true;
        }

        void Start() {
            InitializeCriticalSection( &g_LogLock );
            char path[MAX_PATH] = {};
            GetModuleFileNameA( nullptr, path, MAX_PATH );
            g_Dir.assign( path, strrchr( path, '\\' ) + 1 );
            for ( const char* old : { "auto_log.txt", "auto_events.txt", "auto_capture.bmp" } ) DeleteFileA( ( g_Dir + old ).c_str() );   // of the previous run
            g_Engine = DetectEngine();
            if ( !g_Engine ) { Err( "unknown game exe, automation is off" ); return; }
            if ( !MapKeys() ) return;
            g_Active = true;
            Inf( "active in {}, command line '{}'", g_Engine->Name, GetCommandLineA() );

            // The game never takes the foreground or the keyboard focus: Background.cpp stops the calls that would, this hook
            // refuses whatever is left on the main thread. -GAUTOMATIONFG (attended runs only) leaves activation alone.
            if ( HasArg( "-GAUTOMATIONFG" ) ) Log( 1, "-GAUTOMATIONFG, the game window may take the foreground" );
            else if ( !( g_ActivationBlock = SetWindowsHookExA( WH_CBT, ActivationBlockProc, nullptr, GetCurrentThreadId() ) ) )
                Err( "activation block failed ({})", GetLastError() );

            BeginHooks();
            if ( !HasArg( "-GAUTOMATIONFG" ) ) Background::Install();
            Attach( g_OrigCreateFileMappingA, &HookedCreateFileMappingA );
            Steps::InstallLoadSave();
            if ( !CommitHooks() ) Err( "hooks failed" );
            Input::Install();
        }

        /** Prefixes the window title with "[<GD3D11_AUTOMATION_TITLE>]", so a glance shows which job runs it. The driver may
            extend the label (current step), as long as it keeps the prefix. */
        void UpdateWindowTitle() {
            static const std::wstring label = [] {
                wchar_t buf[256] = {};
                const DWORD n = GetEnvironmentVariableW( L"GD3D11_AUTOMATION_TITLE", buf, _countof( buf ) );
                return n && n < _countof( buf ) ? L"[" + std::wstring( buf, n ) : std::wstring();
            }();
            const HWND hwnd = Global<HWND>( g_Engine->Window );
            if ( label.empty() || !hwnd ) return;
            wchar_t title[512] = {};
            const int len = GetWindowTextW( hwnd, title, _countof( title ) );
            if ( std::wstring_view( title, len ).starts_with( label ) ) return;
            SetWindowTextW( hwnd, ( label + L"] " + std::wstring( title, len ) ).c_str() );
        }

        std::string StateFields( bool changeLog ) {
            std::string text = Steps::StateFields();
            for ( const auto& c : g_Clients ) {
                char extra[512] = {};
                if ( c.OnState ) c.OnState( c.user, changeLog, extra, sizeof( extra ) );
                if ( extra[0] ) text += std::string( " " ) + extra;
            }
            return text;
        }

        /** Appends "frame=N <fields>" to auto_events.txt whenever the state changes, so the driver sees every transition
            (a dialog line that lasts one frame) without polling the game. */
        void LogStateEvents() {
            std::string fields = StateFields( true );
            if ( fields == g_LastFields ) return;
            g_LastFields = std::move( fields );
            if ( FILE* f = fopen( ( g_Dir + "auto_events.txt" ).c_str(), "ab" ) ) {
                fprintf( f, "frame=%zu %s\n", g_Frame, g_LastFields.c_str() );
                fclose( f );
            }
        }

        std::string RunStep( const std::string& cmd, const std::string& arg ) {
            char answer[2048] = {};
            for ( size_t i = g_Clients.size(); i-- > 0; ) {
                const GothicAutomationClient c = g_Clients[i];
                if ( c.OnStep && c.OnStep( c.user, cmd.c_str(), arg.c_str(), answer, sizeof( answer ) ) ) return answer;
            }
            if ( cmd == "state" ) return std::format( "OK frame={} ", g_Frame ) + StateFields( false );
            return cmd == "capture" ? Dx7Host::Capture() : Steps::Execute( cmd, arg );
        }

        /** auto_cmd.txt holds "<id> <command> [args]"; the answer lands in auto_result.txt as "<id> OK|ERR ...". */
        void ServeCommand() {
            const std::string path = g_Dir + "auto_cmd.txt";
            FILE* f = fopen( path.c_str(), "rb" );
            if ( !f ) return;
            char buf[512] = {};
            const size_t n = fread( buf, 1, sizeof( buf ) - 1, f );
            fclose( f );
            DeleteFileA( path.c_str() );
            std::string line( buf, n );
            while ( !line.empty() && ( line.back() == '\n' || line.back() == '\r' ) ) line.pop_back();
            const size_t a = line.find( ' ' );
            if ( a == std::string::npos ) return;
            const size_t b = line.find( ' ', a + 1 );
            const std::string id = line.substr( 0, a );
            const std::string cmd = line.substr( a + 1, b == std::string::npos ? std::string::npos : b - a - 1 );
            const std::string arg = b == std::string::npos ? std::string() : line.substr( b + 1 );
            if ( Steps::Queue( id, line, cmd, arg ) ) return;
            const std::string result = RunStep( cmd, arg );
            Inf( "'{}' -> {}", line, result );
            WriteResult( id, result );
        }
    }

    void Log( int level, const std::string& text ) {
        EnterCriticalSection( &g_LogLock );
        if ( FILE* f = fopen( ( g_Dir + "auto_log.txt" ).c_str(), "ab" ) ) {
            fprintf( f, "%s%s\n", level == 2 ? "ERROR " : level == 1 ? "WARN " : "", text.c_str() );
            fclose( f );
        }
        if ( g_EarlyLog.size() < 64 ) g_EarlyLog.push_back( { level, text } );
        for ( const auto& c : g_Clients ) if ( c.OnLog ) c.OnLog( c.user, level, text.c_str() );
        LeaveCriticalSection( &g_LogLock );
    }

    bool HasArg( const char* name ) {
        std::string cmd = GetCommandLineA(), want = name;
        for ( auto* s : { &cmd, &want } ) for ( char& c : *s ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
        return cmd.find( want ) != std::string::npos;
    }

    int SendEvent( int event, int value ) {
        int handled = 0;
        for ( size_t i = 0; i < g_Clients.size(); i++ )
            if ( g_Clients[i].OnEvent && g_Clients[i].OnEvent( g_Clients[i].user, event, value ) ) handled = 1;
        return handled;
    }

    void WriteResult( const std::string& id, const std::string& text ) {
        const std::string tmp = g_Dir + "auto_result.tmp", dst = g_Dir + "auto_result.txt";
        if ( FILE* f = fopen( tmp.c_str(), "wb" ) ) {
            fprintf( f, "%s %s\n", id.c_str(), text.c_str() );
            fclose( f );
            MoveFileExA( tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING );
        }
    }

    void BeginHooks() {
        DetourTransactionBegin();
        DetourUpdateThread( GetCurrentThread() );
    }
    void Hook( void** original, void* replacement ) {
        if ( const LONG e = DetourAttach( original, replacement ) ) Err( "hook at {} failed ({})", *original, e );
    }
    bool CommitHooks() { return DetourTransactionCommit() == NO_ERROR; }

    void PatchVtable( void** vtable, int index, void* replacement, void** original ) {
        DWORD old;
        if ( !VirtualProtect( &vtable[index], sizeof( void* ), PAGE_READWRITE, &old ) ) return;
        *original = vtable[index];
        vtable[index] = replacement;
        VirtualProtect( &vtable[index], sizeof( void* ), old, &old );
    }
}

using namespace Automation;

int __cdecl GothicAutomation_Version( void ) { return GOTHIC_AUTOMATION_API_VERSION; }
int __cdecl GothicAutomation_IsActive( void ) { return g_Active; }

int __cdecl GothicAutomation_Register( const GothicAutomationClient* client ) {
    if ( !g_Active || !client || client->size != sizeof( GothicAutomationClient ) ) return 0;
    EnterCriticalSection( &g_LogLock );
    g_Clients.push_back( *client );
    if ( client->OnLog ) for ( const auto& l : g_EarlyLog ) client->OnLog( client->user, l.level, l.text.c_str() );
    LeaveCriticalSection( &g_LogLock );
    Inf( "client '{}' registered{}", client->name ? client->name : "?", client->flags & GOTHIC_AUTOMATION_RENDERER ? " (renderer)" : "" );
    return 1;
}

void __cdecl GothicAutomation_Tick( int kind ) {
    if ( !g_Active ) return;
    switch ( kind ) {
    case GOTHIC_AUTOMATION_TICK_BETWEEN_FRAMES: Steps::BetweenFrames(); return;
    case GOTHIC_AUTOMATION_TICK_FRAME:
        ++g_Frame;
        Steps::OnFrame();
        LogStateEvents();
        if ( ( g_Frame & 63 ) == 0 ) UpdateWindowTitle();
        if ( ( g_Frame & 7 ) != 0 ) return;   // looks for a command about every 8th frame
        break;
    default: break;
    }
    ServeCommand();
}

BOOL WINAPI DllMain( HINSTANCE, DWORD reason, void* ) {
    if ( reason != DLL_PROCESS_ATTACH || !HasArg( "-GAUTOMATION" ) ) return TRUE;
    // A second copy from another folder (ddraw.dll's and Union's) does nothing.
    const std::string name = std::format( "Local\\GothicAutomation.{}", GetCurrentProcessId() );
    if ( CreateMutexA( nullptr, FALSE, name.c_str() ) && GetLastError() == ERROR_ALREADY_EXISTS ) return TRUE;
    Start();
    return TRUE;
}
