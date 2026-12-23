#include "Automation.h"
#include <ddraw.h>
#include <intrin.h>
#include <vector>

using namespace Automation;

// Without a renderer client (the game's own DirectX 7 renderer, dgVoodoo, DXVK, ...) nobody else keeps the window in the
// background, so this does. The user32 hooks only cover calls made through this process's functions.
namespace Dx7Host {
    namespace {
        WNDPROC g_GameWndProc = nullptr;
        HWND g_Window = nullptr;

        LRESULT CALLBACK WndProc( HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam ) {
            switch ( msg ) {
            case GOTHIC_AUTOMATION_WM:
                GothicAutomation_Tick( GOTHIC_AUTOMATION_TICK_MESSAGE );
                return 0;
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_ACTIVATEAPP:
            case WM_ACTIVATE:
            case WM_KILLFOCUS:
                return 0;   // Gothic stays "active" from the one message Adopt sends
            case WM_WINDOWPOSCHANGING: {
                auto* pos = reinterpret_cast<WINDOWPOS*>( lParam );
                pos->flags |= SWP_NOACTIVATE;
                if ( pos->hwndInsertAfter != HWND_BOTTOM ) pos->flags |= SWP_NOZORDER;
                break;
            }
            }
            return CallWindowProcA( g_GameWndProc, hwnd, msg, wParam, lParam );
        }

        void Adopt( HWND hwnd ) {
            if ( g_Window || !hwnd ) return;
            g_Window = hwnd;
            g_GameWndProc = reinterpret_cast<WNDPROC>( SetWindowLongPtrA( hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>( &WndProc ) ) );
            SetWindowPos( hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
            CallWindowProcA( g_GameWndProc, hwnd, WM_ACTIVATEAPP, TRUE, 0 );   // it will never be activated for real
            Inf( "game window adopted, it stays behind every other window" );
        }

        decltype( &ShowWindow ) g_OrigShowWindow = ShowWindow;
        BOOL WINAPI HookedShowWindow( HWND hwnd, int cmd ) {
            if ( hwnd == Global<HWND>( g_Engine->Window ) ) Adopt( hwnd );
            if ( cmd == SW_HIDE ) return g_OrigShowWindow( hwnd, cmd );
            if ( cmd == SW_SHOWMINIMIZED || cmd == SW_MINIMIZE || cmd == SW_SHOWMINNOACTIVE ) return TRUE;
            return g_OrigShowWindow( hwnd, SW_SHOWNOACTIVATE );
        }

        // Nothing here may reach the desktop: focus, cursor, input queues of other threads, display mode.
        decltype( &SetForegroundWindow ) g_OrigSetForegroundWindow = SetForegroundWindow;
        BOOL WINAPI HookedSetForegroundWindow( HWND ) { return TRUE; }
        decltype( &SetActiveWindow ) g_OrigSetActiveWindow = SetActiveWindow;
        HWND WINAPI HookedSetActiveWindow( HWND hwnd ) { return hwnd; }
        decltype( &SetFocus ) g_OrigSetFocus = SetFocus;
        HWND WINAPI HookedSetFocus( HWND hwnd ) { return hwnd; }
        decltype( &BringWindowToTop ) g_OrigBringWindowToTop = BringWindowToTop;
        BOOL WINAPI HookedBringWindowToTop( HWND ) { return TRUE; }
        decltype( &AttachThreadInput ) g_OrigAttachThreadInput = AttachThreadInput;
        BOOL WINAPI HookedAttachThreadInput( DWORD, DWORD, BOOL ) { return TRUE; }
        decltype( &ClipCursor ) g_OrigClipCursor = ClipCursor;
        BOOL WINAPI HookedClipCursor( const RECT* ) { return TRUE; }
        decltype( &SetCursorPos ) g_OrigSetCursorPos = SetCursorPos;
        BOOL WINAPI HookedSetCursorPos( int, int ) { return TRUE; }
        decltype( &ChangeDisplaySettingsA ) g_OrigChangeDisplaySettingsA = ChangeDisplaySettingsA;
        LONG WINAPI HookedChangeDisplaySettingsA( DEVMODEA*, DWORD ) { return DISP_CHANGE_SUCCESSFUL; }

        /** Gothic's main loop: the call in CGameManager::Run that every iteration makes, between two frames. */
        void( __cdecl* g_OrigSysEvent )() = nullptr;
        void __cdecl HookedSysEvent() {
            Adopt( Global<HWND>( g_Engine->Window ) );
            if ( reinterpret_cast<uintptr_t>( _ReturnAddress() ) == g_Engine->LoopSysEventCall + 5 ) {
                GothicAutomation_Tick( GOTHIC_AUTOMATION_TICK_FRAME );
                GothicAutomation_Tick( GOTHIC_AUTOMATION_TICK_BETWEEN_FRAMES );
            }
            g_OrigSysEvent();
        }

        bool g_Silent = false;   // -znosound (gothic_auto.py passes it unless --sound)

        using ReadBoolFn = int( __fastcall* )( void*, void*, const zSTRING&, const char*, int );
        ReadBoolFn g_OrigReadBool = nullptr;
        int __fastcall HookedReadBool( void* option, void* edx, const zSTRING& section, const char* var, int def ) {
            const int value = g_OrigReadBool( option, edx, section, var, def );
            if ( _stricmp( var, "zStartupWindowed" ) == 0 ) return 1;   // never exclusive fullscreen
            if ( g_Silent && ( _stricmp( var, "musicEnabled" ) == 0 || _stricmp( var, "soundEnabled" ) == 0 ) ) return 0;
            return value;
        }

        using ReadRealFn = float( __fastcall* )( void*, void*, const zSTRING&, const char*, float );
        ReadRealFn g_OrigReadReal = nullptr;
        float __fastcall HookedReadReal( void* option, void* edx, const zSTRING& section, const char* var, float def ) {
            if ( _stricmp( var, "soundVolume" ) == 0 || _stricmp( var, "musicVolume" ) == 0 ) return 0.0f;
            return g_OrigReadReal( option, edx, section, var, def );
        }

        /** Fails the open, which Gothic already handles as a missing video file. The callee destroys the string. */
        int( __fastcall* g_OrigOpenVideo )( void*, void*, zSTRING ) = nullptr;
        int __fastcall SkipVideo( void*, void*, zSTRING name ) {
            Inf( "skipping video {}", name.c_str() );
            return 0;
        }
    }

    void Install() {
        g_Silent = HasArg( "-znosound" );
        auto engine = []( auto& original, unsigned address ) { original = reinterpret_cast<std::remove_reference_t<decltype( original )>>( static_cast<uintptr_t>( address ) ); };
        engine( g_OrigSysEvent, g_Engine->SysEvent );
        engine( g_OrigReadBool, g_Engine->OptionReadBool );
        engine( g_OrigReadReal, g_Engine->OptionReadReal );
        engine( g_OrigOpenVideo, g_Engine->OpenVideo );
        BeginHooks();
        Attach( g_OrigSysEvent, &HookedSysEvent );
        Attach( g_OrigReadBool, &HookedReadBool );
        Attach( g_OrigReadReal, &HookedReadReal );
        if ( !HasArg( "-GAUTOMATIONVIDEOS" ) ) Attach( g_OrigOpenVideo, &SkipVideo );
        if ( !HasArg( "-GAUTOMATIONFG" ) ) {
            Attach( g_OrigShowWindow, &HookedShowWindow );
            Attach( g_OrigSetForegroundWindow, &HookedSetForegroundWindow );
            Attach( g_OrigSetActiveWindow, &HookedSetActiveWindow );
            Attach( g_OrigSetFocus, &HookedSetFocus );
            Attach( g_OrigBringWindowToTop, &HookedBringWindowToTop );
            Attach( g_OrigAttachThreadInput, &HookedAttachThreadInput );
            Attach( g_OrigClipCursor, &HookedClipCursor );
            Attach( g_OrigSetCursorPos, &HookedSetCursorPos );
            Attach( g_OrigChangeDisplaySettingsA, &HookedChangeDisplaySettingsA );
        }
        if ( CommitHooks() ) Inf( "no renderer registered, running with the game's own" );
        else Err( "renderer-less hooks failed" );
    }

    std::string Capture() {
        void* renderer = g_Window ? Global<void*>( g_Engine->Renderer ) : nullptr;
        auto* surface = renderer ? At<IDirectDrawSurface7*>( renderer, g_Engine->BackBuffer ) : nullptr;
        if ( !surface ) return "ERR no DirectX 7 back buffer";
        DDSURFACEDESC2 desc = { sizeof( desc ) };
        HDC from = nullptr;
        if ( FAILED( surface->GetSurfaceDesc( &desc ) ) || FAILED( surface->GetDC( &from ) ) ) return "ERR the back buffer can't be read";
        const int width = static_cast<int>( desc.dwWidth ), height = static_cast<int>( desc.dwHeight );
        BITMAPINFO info = { { sizeof( BITMAPINFOHEADER ), width, -height, 1, 32, BI_RGB } };   // top-down
        const DWORD bytes = desc.dwWidth * desc.dwHeight * 4;
        void* pixels = nullptr;
        const HDC to = CreateCompatibleDC( nullptr );
        const HBITMAP bitmap = CreateDIBSection( nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0 );
        bool ok = false;
        if ( bitmap ) {
            const HGDIOBJ old = SelectObject( to, bitmap );
            ok = BitBlt( to, 0, 0, width, height, from, 0, 0, SRCCOPY );
            GdiFlush();
            BITMAPFILEHEADER header = { 0x4D42, 0, 0, 0, sizeof( header ) + sizeof( BITMAPINFOHEADER ) };
            header.bfSize = header.bfOffBits + bytes;
            FILE* f = ok ? fopen( ( g_Dir + "auto_capture.bmp" ).c_str(), "wb" ) : nullptr;
            ok = f && fwrite( &header, sizeof( header ), 1, f ) && fwrite( &info.bmiHeader, sizeof( BITMAPINFOHEADER ), 1, f ) && fwrite( pixels, bytes, 1, f );
            if ( f ) fclose( f );
            SelectObject( to, old );
            DeleteObject( bitmap );
        }
        DeleteDC( to );
        surface->ReleaseDC( from );
        return ok ? std::format( "OK {}x{}", width, height ) : "ERR capture failed";
    }
}
