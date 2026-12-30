#include "Automation.h"
#include <atomic>

using namespace Automation;

// Keeps every window of the process, on every thread, away from the foreground. During start-up Gothic itself calls
// SetForegroundWindow and SetFocus on its main window, hidden or not, and Union shows a splash. The activation hook in
// Automation.cpp only covers the main thread and only refuses an activation that Windows has already begun, so these calls
// are stopped before they reach Windows. They are hooked in win32u.dll, where user32's own calls (message boxes, dialogs)
// arrive too. The cursor is the user's as well: Gothic2NB's raw input dinput.dll assumes that the game starts in front and
// clips the cursor to its window until the game loses the foreground, which it never has here.
namespace Background {
    namespace {
        decltype( &ShowWindow ) g_ShowWindow = nullptr;
        decltype( &ShowWindowAsync ) g_ShowWindowAsync = nullptr;
        decltype( &SetWindowPos ) g_SetWindowPos = nullptr;
        decltype( &SetWindowPlacement ) g_SetWindowPlacement = nullptr;
        decltype( &SetForegroundWindow ) g_SetForegroundWindow = nullptr;
        decltype( &SetActiveWindow ) g_SetActiveWindow = nullptr;
        decltype( &SetFocus ) g_SetFocus = nullptr;
        decltype( &AttachThreadInput ) g_AttachThreadInput = nullptr;
        decltype( &SwitchToThisWindow ) g_SwitchToThisWindow = nullptr;
        decltype( &ClipCursor ) g_ClipCursor = nullptr;
        decltype( &SetCursorPos ) g_SetCursorPos = nullptr;
        decltype( &CreateWindowExA ) g_CreateWindowExA = CreateWindowExA;
        decltype( &CreateWindowExW ) g_CreateWindowExW = CreateWindowExW;

        bool IsTopLevel( HWND hwnd ) { return hwnd && !( GetWindowLongW( hwnd, GWL_STYLE ) & WS_CHILD ); }

        /** The first few calls that would have brought a window forward: shows who tries. */
        void Report( const char* call, HWND hwnd ) {
            static std::atomic<int> count = 0;
            if ( count++ >= 24 ) return;
            char name[128] = {};
            if ( hwnd ) GetClassNameA( hwnd, name, sizeof( name ) );   // not the title: that asks the window's thread
            Inf( "kept in the background: {} on window class '{}', thread {}", call, name, GetCurrentThreadId() );
        }

        /** The show command that leaves activation alone, or -1 for "do nothing". */
        int PassiveShow( int cmd ) {
            switch ( cmd ) {
            case SW_SHOWNORMAL: case SW_SHOWMAXIMIZED: case SW_RESTORE: case SW_SHOWDEFAULT: return SW_SHOWNOACTIVATE;
            case SW_SHOW: return SW_SHOWNA;
            case SW_SHOWMINIMIZED: case SW_MINIMIZE: case SW_SHOWMINNOACTIVE: case SW_FORCEMINIMIZE: return -1;   // can't be captured
            default: return cmd;
            }
        }

        /** Before a window appears: under every other one, so it doesn't cover the user's work either. */
        void SinkToBottom( HWND hwnd ) {
            if ( !IsWindowVisible( hwnd ) ) g_SetWindowPos( hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
        }

        template <typename Fn> BOOL Show( Fn original, const char* call, HWND hwnd, int cmd ) {
            if ( cmd == SW_HIDE || !IsTopLevel( hwnd ) ) return original( hwnd, cmd );
            Dx7Host::OnShowWindow( hwnd );
            const int passive = PassiveShow( cmd );
            if ( passive != cmd ) Report( call, hwnd );
            if ( passive < 0 ) return TRUE;
            SinkToBottom( hwnd );
            return original( hwnd, passive );
        }
        BOOL WINAPI HookedShowWindow( HWND hwnd, int cmd ) { return Show( g_ShowWindow, "ShowWindow", hwnd, cmd ); }
        BOOL WINAPI HookedShowWindowAsync( HWND hwnd, int cmd ) { return Show( g_ShowWindowAsync, "ShowWindowAsync", hwnd, cmd ); }

        BOOL WINAPI HookedSetWindowPos( HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags ) {
            if ( IsTopLevel( hwnd ) ) {
                if ( ( flags & ( SWP_SHOWWINDOW | SWP_NOACTIVATE ) ) == SWP_SHOWWINDOW ) Report( "SetWindowPos", hwnd );
                if ( flags & SWP_SHOWWINDOW ) SinkToBottom( hwnd );
                flags |= SWP_NOACTIVATE;
                if ( after != HWND_BOTTOM ) flags |= SWP_NOZORDER;
            }
            return g_SetWindowPos( hwnd, after, x, y, cx, cy, flags );
        }

        BOOL WINAPI HookedSetWindowPlacement( HWND hwnd, const WINDOWPLACEMENT* placement ) {
            if ( !placement || !IsTopLevel( hwnd ) || placement->showCmd == SW_HIDE ) return g_SetWindowPlacement( hwnd, placement );
            WINDOWPLACEMENT passive = *placement;
            const int cmd = PassiveShow( static_cast<int>( placement->showCmd ) );
            passive.showCmd = cmd < 0 ? SW_SHOWNOACTIVATE : cmd;
            return g_SetWindowPlacement( hwnd, &passive );
        }

        BOOL WINAPI HookedSetForegroundWindow( HWND hwnd ) { Report( "SetForegroundWindow", hwnd ); return TRUE; }
        HWND WINAPI HookedSetActiveWindow( HWND hwnd ) { Report( "SetActiveWindow", hwnd ); return hwnd; }
        HWND WINAPI HookedSetFocus( HWND hwnd ) { Report( "SetFocus", hwnd ); return hwnd; }
        void WINAPI HookedSwitchToThisWindow( HWND hwnd, BOOL ) { Report( "SwitchToThisWindow", hwnd ); }
        /** Sharing an input queue with the user's window would let the game change its focus. */
        BOOL WINAPI HookedAttachThreadInput( DWORD, DWORD, BOOL ) { return TRUE; }

        /** Releasing the clip is stopped too: it can only be another program's. */
        BOOL WINAPI HookedClipCursor( const RECT* rect ) {
            static std::atomic<bool> reported = false;
            if ( rect && !reported.exchange( true ) ) Report( "ClipCursor", nullptr );
            return TRUE;
        }
        BOOL WINAPI HookedSetCursorPos( int, int ) { return TRUE; }

        // A top-level window created with WS_VISIBLE is shown and activated inside the kernel: create it hidden, then show it.
        template <typename Fn, typename Str> HWND Create( Fn original, DWORD exStyle, Str className, Str title, DWORD style, int x, int y,
            int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param ) {
            const bool show = ( style & WS_VISIBLE ) && !( style & WS_CHILD ) && parent != HWND_MESSAGE;
            const HWND hwnd = original( exStyle, className, title, show ? style & ~WS_VISIBLE : style, x, y, width, height, parent, menu, instance, param );
            if ( show && hwnd ) {
                Report( "CreateWindowEx", hwnd );
                Dx7Host::OnShowWindow( hwnd );
                SinkToBottom( hwnd );
                g_ShowWindow( hwnd, SW_SHOWNA );
            }
            return hwnd;
        }
        HWND WINAPI HookedCreateWindowExA( DWORD exStyle, LPCSTR className, LPCSTR title, DWORD style, int x, int y, int width, int height,
            HWND parent, HMENU menu, HINSTANCE instance, LPVOID param ) {
            return Create( g_CreateWindowExA, exStyle, className, title, style, x, y, width, height, parent, menu, instance, param );
        }
        HWND WINAPI HookedCreateWindowExW( DWORD exStyle, LPCWSTR className, LPCWSTR title, DWORD style, int x, int y, int width, int height,
            HWND parent, HMENU menu, HINSTANCE instance, LPVOID param ) {
            return Create( g_CreateWindowExW, exStyle, className, title, style, x, y, width, height, parent, menu, instance, param );
        }

        /** The system call behind a user32 function; user32's own export where win32u.dll has none (before Windows 10 1607). */
        template <typename Fn> void AttachCall( Fn& original, Fn replacement, const char* systemCall, const char* user32Name ) {
            static const HMODULE win32u = GetModuleHandleA( "win32u.dll" ), user32 = GetModuleHandleA( "user32.dll" );
            FARPROC address = win32u ? GetProcAddress( win32u, systemCall ) : nullptr;
            if ( !address ) address = GetProcAddress( user32, user32Name );
            if ( !address ) return;
            original = reinterpret_cast<Fn>( address );
            Attach( original, replacement );
        }
    }

    void Install() {
        AttachCall( g_ShowWindow, &HookedShowWindow, "NtUserShowWindow", "ShowWindow" );
        AttachCall( g_ShowWindowAsync, &HookedShowWindowAsync, "NtUserShowWindowAsync", "ShowWindowAsync" );
        AttachCall( g_SetWindowPos, &HookedSetWindowPos, "NtUserSetWindowPos", "SetWindowPos" );
        AttachCall( g_SetWindowPlacement, &HookedSetWindowPlacement, "NtUserSetWindowPlacement", "SetWindowPlacement" );
        AttachCall( g_SetForegroundWindow, &HookedSetForegroundWindow, "NtUserSetForegroundWindow", "SetForegroundWindow" );
        AttachCall( g_SetActiveWindow, &HookedSetActiveWindow, "NtUserSetActiveWindow", "SetActiveWindow" );
        AttachCall( g_SetFocus, &HookedSetFocus, "NtUserSetFocus", "SetFocus" );
        AttachCall( g_AttachThreadInput, &HookedAttachThreadInput, "NtUserAttachThreadInput", "AttachThreadInput" );
        AttachCall( g_SwitchToThisWindow, &HookedSwitchToThisWindow, "NtUserSwitchToThisWindow", "SwitchToThisWindow" );
        AttachCall( g_ClipCursor, &HookedClipCursor, "NtUserClipCursor", "ClipCursor" );
        AttachCall( g_SetCursorPos, &HookedSetCursorPos, "NtUserSetCursorPos", "SetCursorPos" );
        Attach( g_CreateWindowExA, &HookedCreateWindowExA );
        Attach( g_CreateWindowExW, &HookedCreateWindowExW );
    }
}
