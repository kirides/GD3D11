#include "BaseGraphicsEngine.h"
#include "ImGuiShim.h"
#include "GothicAPI.h"
#include "zCView.h"
#include "UIRenderer2D.h"
#include <algorithm>
#include <iostream>
#include <string>
#include "fpslimiter.h"
#include "zCInput.h"
#include "AutomationInput.h"
#include "oCGame.h"

BaseGraphicsEngine::BaseGraphicsEngine() :
    m_UIRenderer2D( std::make_unique<UIRenderer2D>( *this ) ),
    m_FrameLimiter( std::make_unique<FpsLimiter>() ),
    m_PausedFrameLimiter( std::make_unique<FpsLimiter>() ) {}

BaseGraphicsEngine::~BaseGraphicsEngine() = default;

void BaseGraphicsEngine::FlushUI2D() { m_UIRenderer2D->Flush(); }

bool BaseGraphicsEngine::IsWorldDrawSkipped() const {
    return m_WorldImageReady && Engine::GAPI->IsSaveScreenOpen();
}

bool BaseGraphicsEngine::IsWorldFrozen() {
    // A load started from an in-game menu stays paused, so load_screen has to veto both.
    oCGame* game = oCGame::GetGame();
    return game && !game->load_screen && (game->GetSingleStep() || game->save_screen);
}

void BaseGraphicsEngine::ExpireWorldImage() {
    const bool frozen = IsWorldFrozen();
    m_LastWorldImageKept = m_WorldImageReady;
    if ( !frozen && !m_WorldWasFrozen ) m_WorldImageReady = false;
    m_WorldWasFrozen = frozen;
}

void BaseGraphicsEngine::CaptureWorldImage( bool thumbnail, byte** data, INT2& buffersize, int& pixelsize ) {
    BeginOffFrameRender();
    FlushUI2D();
    const bool reused = m_WorldImageReady;
    if ( !reused ) {
        // PresentPending stays set afterwards: in an open frame this was the frame's world render.
        ResetPresentPending();
        ZenGinVobToggleScope vobToggles;
        OnStartWorldRendering();
    }
    GetBackbufferData( thumbnail, data, buffersize, pixelsize );
    EndOffFrameRender();
    Logging::Inf( "World image captured for the game: {}x{}, {}.", buffersize.x, buffersize.y,
        reused ? "from the frame already drawn" : "world drawn for it" );
}

void BaseGraphicsEngine::DrawUI2D( std::span<const UIVertex2D>, std::span<const UIBatch2D>, const UIItemFrame& ) {}

XRESULT BaseGraphicsEngine::DrawSkeletalMesh( SkeletalVobInfo*, const std::span<XMFLOAT4X4>, float4, const XMFLOAT4X4&, float ) { return XR_SUCCESS; }
XRESULT BaseGraphicsEngine::DrawSkeletalVertexNormals( SkeletalVobInfo*, const XMFLOAT4X4&, const std::span<XMFLOAT4X4>, float4, float ) { return XR_SUCCESS; }

bool BaseGraphicsEngine::UseUIRenderer2D() const {
    return SupportsUI2D() && (Engine::GAPI->GetRendererState().RendererSettings.NativeUIRenderer || m_UI2DScopeDepth > 0);
}

/** Resolves the limit for the frame about to start; see BaseGraphicsEngine.h. */
int BaseGraphicsEngine::ResolveFrameLimit() const {
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;

    // An automation run is never the active window and must still run at full speed.
    int limit = (!m_IsWindowActive && settings.EnableInactiveFpsLock && !AutomationInput::IsActive()) ? 20 : settings.FpsLimit;

    // Nothing about a paused game is worth rendering at full speed, and ZENGIN's paused loop has
    // no pacing of its own (see PausedFrameLimiterBeginFrame). Not optional - the runaway framerate
    // it prevents crashes drivers. Videos and load screens still get to run unthrottled: they're
    // paused too, but they're waiting on data, not on the player.
    if ( Engine::GAPI->IsIngameMenuPaused()
        && !settings.BinkVideoRunning && !Engine::GAPI->IsInSavingLoadingState() ) {
        const int pausedLimit = std::clamp( settings.PausedFpsLimit,
            GothicRendererSettings::PausedFpsLimitMin, GothicRendererSettings::PausedFpsLimitMax );
        limit = limit != 0 ? std::min( limit, pausedLimit ) : pausedLimit;
    }
    return limit;
}

/** Arms the frame limiter for the frame about to start. Shared by every backend; see
    BaseGraphicsEngine.h for why this lives outside of OnBeginFrame. */
void BaseGraphicsEngine::FrameLimiterBeginFrame() {
    if ( int limit = ResolveFrameLimit(); limit != 0 ) {
        m_FrameLimiter->SetLimit( limit );
        m_FrameLimiter->Start();
    } else {
        m_FrameLimiter->Reset();
    }
}

/** Arms the nested paused/menu loop's own limiter, if this frame is one of its frames.
    See BaseGraphicsEngine.h for the whole story. */
void BaseGraphicsEngine::PausedFrameLimiterBeginFrame() {
    const bool mainLoopTicked = (g_MainLoopFrameTick != m_LastSeenMainLoopTick);
    m_LastSeenMainLoopTick = g_MainLoopFrameTick;
    m_PacingPausedFrame = false;

    // Without the main-loop patch every frame is already paced from OnBeginFrame/OnEndFrame,
    // nested ones included - ResolveFrameLimit() applies the paused cap there too.
    if ( !g_MainLoopFramePacingInstalled ) return;
    if ( mainLoopTicked ) return; // the main-loop patch is pacing this frame itself

    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( settings.BinkVideoRunning || Engine::GAPI->IsInSavingLoadingState() ) return;
    if ( !Engine::GAPI->IsIngameMenuPaused() ) return;

    const int limit = ResolveFrameLimit();
    if ( limit == 0 ) return;

    m_PacingPausedFrame = true;
    // The main loop normally does this once per iteration; nobody does it in the nested loop.
    WaitForFrameLatencyWaitable();
    m_PausedFrameLimiter->SetLimit( limit );
    m_PausedFrameLimiter->Start();
}

/** Paces out a nested paused/menu frame armed by PausedFrameLimiterBeginFrame(). */
void BaseGraphicsEngine::PausedFrameLimiterEndFrame() {
    if ( !m_PacingPausedFrame ) return;
    m_PacingPausedFrame = false;
    m_PausedFrameLimiter->Wait();
}

/** Paces out the frame that just finished. Shared by every backend; see
    BaseGraphicsEngine.h for why this lives outside of OnEndFrame. */
void BaseGraphicsEngine::FrameLimiterEndFrame() {
    auto& rendererState = Engine::GAPI->GetRendererState();
    if ( !rendererState.RendererSettings.BinkVideoRunning && !Engine::GAPI->IsInSavingLoadingState() ) {
        m_FrameLimiter->Wait();
    }
}

void BaseGraphicsEngine::OnUIEvent(EUIEvent uiEvent)
{
    if ( uiEvent == UI_OpenSettings ) {
        if ( auto hImgui = Engine::ImGuiHandle ) {
            // Show settings
            if ( hImgui->AdvancedSettingsVisible ) {
                hImgui->AdvancedSettingsVisible = false;
            }
            hImgui->SettingsVisible = !hImgui->SettingsVisible;
            GothicAPI::UpdateShouldBlockGameInput();
        }
        UpdateClipCursor();
    } else if ( uiEvent == UI_ToggleAdvancedSettings ) {
        if ( auto hImgui = Engine::ImGuiHandle ) {
            // Show settings
            if ( hImgui->SettingsVisible ) {
                hImgui->SettingsVisible = false;
            }
            hImgui->AdvancedSettingsVisible = !hImgui->AdvancedSettingsVisible;
            GothicAPI::UpdateShouldBlockGameInput();
        }
        UpdateClipCursor();
    } else if ( uiEvent == UI_ClosedSettings ) {
        // Settings can be closed in multiple ways
        if ( auto hImgui = Engine::ImGuiHandle; hImgui && hImgui->GetIsActive() ) {
            // Show settings
            hImgui->SettingsVisible = false;
            hImgui->AdvancedSettingsVisible = false;
        }
        GothicAPI::UpdateShouldBlockGameInput();

        UpdateClipCursor();
    } else if ( uiEvent == UI_OpenEditor ) {
        if (Engine::ImGuiHandle) {
            Engine::ImGuiHandle->ToggleEditor();
            GothicAPI::UpdateShouldBlockGameInput();
        }
    }
}

bool BaseGraphicsEngine::HasSettingsWindow() const {
    return Engine::ImGuiHandle && Engine::ImGuiHandle->GetIsActive();
}

namespace {
    BOOL CALLBACK EnumWindowsKillSplashProc( HWND hwnd, LPARAM lParam ) {
        // Verify the window belongs to the current process
        DWORD windowPid;
        GetWindowThreadProcessId( hwnd, &windowPid );

        if ( windowPid != GetCurrentProcessId() ) {
            return TRUE; // continue
        }

        char windowTitle[256];
        // Get the window text
        if ( GetWindowTextA( hwnd, windowTitle, sizeof( windowTitle ) ) ) {
            // Check if the title matches "Union Splash"
            if ( std::string( windowTitle ) == "Union Splash" ) {
                std::cout << "Found 'Union Splash'. Closing window handle..." << std::endl;

                // PostMessage is safer than SendMessage as it doesn't block
                PostMessage( hwnd, WM_CLOSE, 0, 0 );

                // Return FALSE to stop enumerating once found
                return FALSE;
            }
        }
        return TRUE; // Continue searching
    }
}

/** Set by the CreateWindowExA hook (DLLMain.cpp) when Gothic creates its main window: keeps that window
    hidden from its creation until RevealOutputWindow(), covering the seconds before SetWindow() too. */
bool g_HoldGameWindowHidden = false;

namespace {
    /** Timer that shows the window if no frame was presented this long after SetWindow(). WM_TIMER only
        arrives while Gothic pumps messages, so it can never fire into a stalled load. */
    constexpr UINT_PTR kRevealTimerId = 0x6D3D;
    constexpr UINT kRevealTimeoutMs = 30000;

    /** Frames to keep retrying DirectInput's Acquire after the window became active (it fails while
        another window still owns the foreground). */
    constexpr int kInputAcquireRetryFrames = 120;

    /** AdjustWindowRectExForDpi (Windows 10 1607+) so the frame matches the monitor's DPI the window is on. */
    void AdjustWindowRectForWindowDpi( HWND hWnd, RECT& rect, DWORD style, DWORD exStyle ) {
        using GetDpiForWindowFn = UINT( WINAPI* )( HWND );
        using AdjustForDpiFn = BOOL( WINAPI* )( LPRECT, DWORD, BOOL, DWORD, UINT );
        static const HMODULE user32 = GetModuleHandleA( "user32.dll" );
        static const auto getDpi = user32 ? reinterpret_cast<GetDpiForWindowFn>( GetProcAddress( user32, "GetDpiForWindow" ) ) : nullptr;
        static const auto adjust = user32 ? reinterpret_cast<AdjustForDpiFn>( GetProcAddress( user32, "AdjustWindowRectExForDpi" ) ) : nullptr;
        const UINT dpi = ( getDpi && hWnd ) ? getDpi( hWnd ) : 0;
        if ( adjust && dpi ) {
            adjust( &rect, style, FALSE, exStyle, dpi );
        } else {
            AdjustWindowRectEx( &rect, style, FALSE, exStyle );
        }
    }

    constexpr LONG kWindowedStyle = ( WS_OVERLAPPEDWINDOW | WS_VISIBLE ) & ~( WS_MAXIMIZEBOX | WS_THICKFRAME );
}

void BaseGraphicsEngine::CommonSetWindow( HWND hWnd ) {
    if ( m_OutputWindow || !hWnd ) return;
    m_OutputWindow = hWnd;

#if defined(BUILD_SPACER) || defined(BUILD_SPACER_NET)
    // The spacer's view is a child of its MFC frame: nothing to hide, show it right away. Its foreground
    // window is that frame, never the view, so it counts as active from the start (as it always did).
    RevealOutputWindow();
    m_IsWindowActive = true;
#ifndef BUILD_SPACER_NET
    // Force hide mouse cursor
    while ( ShowCursor( false ) >= 0 );
#endif
#else
    // Gothic created and showed its window long before the first frame can be presented (device and
    // pipeline creation, the menu world load). Shown, that window is black, sits at 0,0, doesn't pump
    // messages and swallows every click on that part of the desktop. Keep it hidden until the first
    // Present; WM_WINDOWPOSCHANGING keeps Gothic from showing it again meanwhile.
    m_IsWindowActive = false;
    ShowWindow( hWnd, SW_HIDE );
    SetTimer( hWnd, kRevealTimerId, kRevealTimeoutMs, nullptr );

    // Force hide mouse cursor
    while ( ShowCursor( false ) >= 0 );
#endif
}

void BaseGraphicsEngine::ForceActivateOutputWindow() {
    HWND hWnd = m_OutputWindow;
    if ( !hWnd ) return;

    // Windows only hands the foreground to the thread that owns it (or one attached to it), so borrow
    // the current foreground thread's input state for the switch.
    HWND hCurWnd = GetForegroundWindow();
    const DWORD dwMyID = GetCurrentThreadId();
    const DWORD dwCurID = hCurWnd ? GetWindowThreadProcessId( hCurWnd, nullptr ) : 0;
    const bool attach = dwCurID && dwCurID != dwMyID && AttachThreadInput( dwCurID, dwMyID, TRUE );

    if ( IsIconic( hWnd ) ) ShowWindow( hWnd, SW_RESTORE );
    SetWindowPos( hWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_SHOWWINDOW );
    SetWindowPos( hWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_SHOWWINDOW );
    SetForegroundWindow( hWnd );
    BringWindowToTop( hWnd );

    if ( attach ) AttachThreadInput( dwCurID, dwMyID, FALSE );

    SetActiveWindow( hWnd );
    SetFocus( hWnd );
}

void BaseGraphicsEngine::RevealOutputWindow() {
    if ( m_OutputWindowRevealed || !m_OutputWindow ) return;
    m_OutputWindowRevealed = true;
    g_HoldGameWindowHidden = false;
    KillTimer( m_OutputWindow, kRevealTimerId );

    EnumWindows( EnumWindowsKillSplashProc, 0 );

    if ( AutomationInput::IsActive() ) {
        // Automation runs in the background: shown behind every other window, never activated, no DirectInput
        // acquire (the automation devices need none) and no cursor clip.
        ShowWindow( m_OutputWindow, SW_SHOWNOACTIVATE );
        SetWindowPos( m_OutputWindow, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
        m_IsWindowActive = false;
        m_MonitorCheckPending = true;
        return;
    }

    ShowWindow( m_OutputWindow, SW_SHOW );
    ForceActivateOutputWindow();

    // The real state: SetForegroundWindow can be refused (the player clicked elsewhere while the game
    // loaded). Then the taskbar button flashes and WM_ACTIVATE brings us through UpdateFocus later.
    m_IsWindowActive = ( GetForegroundWindow() == m_OutputWindow );

    // Gothic acquired its DirectInput devices while the window was hidden (DISCL_FOREGROUND refuses
    // that) and only acquires again on an activation change, which a window that starts out active
    // never sees: the game looked focused but ignored the keyboard until Alt+Tab. Acquire them here.
    m_InputAcquireFramesLeft = kInputAcquireRetryFrames;
    m_MonitorCheckPending = true;

#ifndef BUILD_SPACER_NET
    UpdateClipCursor();
#endif
}

void BaseGraphicsEngine::OnOutputPresented() {
    if ( !m_OutputWindowRevealed ) {
        RevealOutputWindow();
    }
}

bool BaseGraphicsEngine::ReacquireGameInput() {
#if !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
    zCInput* input = zCInput::GetInput();
    if ( !input ) return false;

    // Gothic's own LPDIRECTINPUTDEVICE7 globals. Acquire is vtable slot 7 (IUnknown's 3, then
    // GetCapabilities, EnumObjects, GetProperty, SetProperty). DI_OK and S_FALSE (already acquired)
    // both succeed; DIERR_OTHERAPPHASPRIO means another window still has the foreground.
    auto acquire = []( unsigned int globalAddress ) {
        void* device = *reinterpret_cast<void**>( globalAddress );
        if ( !device ) return false;
        using AcquireFn = HRESULT( STDMETHODCALLTYPE* )( void* );
        const auto fn = reinterpret_cast<AcquireFn>( ( *reinterpret_cast<void***>( device ) )[7] );
        return SUCCEEDED( fn( device ) );
    };

    // Only the devices Gothic has enabled: it disables them while our settings UI owns the input.
    constexpr int kKeyboard = 1, kMouse = 2;
    bool ok = true;
    if ( input->GetDeviceEnabled( kKeyboard ) ) ok &= acquire( GothicMemoryLocations::GlobalObjects::DInput7DeviceKeyboard );
    if ( input->GetDeviceEnabled( kMouse ) ) ok &= acquire( GothicMemoryLocations::GlobalObjects::DInput7DeviceMouse );
    return ok;
#else
    return true;
#endif
}

void BaseGraphicsEngine::ApplyWindowStyle( WindowModes windowMode, RECT windowRect, UINT swpFlags ) {
    if ( !m_OutputWindow ) return;

    // Until the first Present the window stays hidden: no WS_VISIBLE, no SWP_SHOWWINDOW, no activation.
    const LONG visibleBit = m_OutputWindowRevealed ? WS_VISIBLE : 0;
    if ( !m_OutputWindowRevealed ) {
        swpFlags = ( swpFlags & ~SWP_SHOWWINDOW ) | SWP_NOACTIVATE;
    }
    if ( AutomationInput::IsActive() ) {
        swpFlags |= SWP_NOACTIVATE | SWP_NOZORDER;   // stays in the background
    }

    if ( windowMode == WindowModes::WINDOW_MODE_WINDOWED ) {
        // Standard window styles for a Win32 window in windowed mode: no maximize and no resizing
        SetWindowLong( m_OutputWindow, GWL_STYLE, ( kWindowedStyle & ~WS_VISIBLE ) | visibleBit );

        LONG exStyle = WS_EX_APPWINDOW;
        SetWindowLong( m_OutputWindow, GWL_EXSTYLE, exStyle );
    } else {
        // Remove frame border for fullscreen-ish modes
        LONG style = GetWindowLong( m_OutputWindow, GWL_STYLE );
        style &= ~(WS_CAPTION | WS_THICKFRAME);
        SetWindowLong( m_OutputWindow, GWL_STYLE, style );

        LONG exStyle = GetWindowLong( m_OutputWindow, GWL_EXSTYLE );
        exStyle &= ~(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);
        SetWindowLong( m_OutputWindow, GWL_EXSTYLE, exStyle );
    }

    SetWindowPos( m_OutputWindow, nullptr, windowRect.left, windowRect.top,
        windowRect.right - windowRect.left, windowRect.bottom - windowRect.top, swpFlags );
}

void BaseGraphicsEngine::GetOutputMonitorRects( RECT& monitorRect, RECT* workRect ) const {
    HMONITOR monitor = m_OutputWindow
        ? MonitorFromWindow( m_OutputWindow, MONITOR_DEFAULTTONEAREST )
        : MonitorFromPoint( POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY );
    MONITORINFO mi = {};
    mi.cbSize = sizeof( mi );
    if ( monitor && GetMonitorInfoA( monitor, &mi ) ) {
        monitorRect = mi.rcMonitor;
        if ( workRect ) *workRect = mi.rcWork;
        return;
    }
    monitorRect = RECT{ 0, 0, GetSystemMetrics( SM_CXSCREEN ), GetSystemMetrics( SM_CYSCREEN ) };
    if ( workRect ) *workRect = monitorRect;
}

INT2 BaseGraphicsEngine::GetOutputMonitorSize() const {
    RECT rc = {};
    GetOutputMonitorRects( rc );
    return INT2( rc.right - rc.left, rc.bottom - rc.top );
}

INT2 BaseGraphicsEngine::ClampToOutputMonitor( INT2 size ) const {
    const INT2 monitor = GetOutputMonitorSize();
    if ( monitor.x <= 0 || monitor.y <= 0 ) return size;
    // Clamping one axis alone would invent an aspect ratio nobody picked; the monitor's own mode is
    // always valid and is what "too big for this monitor" should become (borderless on it).
    if ( size.x > monitor.x || size.y > monitor.y ) return monitor;
    return size;
}

void BaseGraphicsEngine::SetPreferredResolution( INT2 size ) {
    if ( size.x <= 0 || size.y <= 0 ) return;
    m_PreferredResolution = size;
    const INT2 monitor = GetOutputMonitorSize();
    m_PreferredIsMonitorSize = size.x >= monitor.x && size.y >= monitor.y;
}

INT2 BaseGraphicsEngine::GetPreferredResolution() {
    return ( m_PreferredResolution.x > 0 && m_PreferredResolution.y > 0 ) ? m_PreferredResolution : GetBackbufferResolution();
}

void BaseGraphicsEngine::PlaceOutputWindow( INT2 size, bool borderless ) {
    if ( !m_OutputWindow || size.x <= 0 || size.y <= 0 ) return;

    RECT monitorRect = {}, workRect = {};
    GetOutputMonitorRects( monitorRect, &workRect );

    if ( borderless ) {
        // Cover the monitor the window is on, not the primary one at 0,0.
        ApplyWindowStyle( WindowModes::WINDOW_MODE_FULLSCREEN_BORDERLESS, monitorRect );
    } else {
        // Fixed-size window whose CLIENT area equals the target resolution, at the frame size of the DPI
        // of the monitor it is on.
        RECT wr = { 0, 0, size.x, size.y };
        AdjustWindowRectForWindowDpi( m_OutputWindow, wr, kWindowedStyle, WS_EX_APPWINDOW );
        const int w = wr.right - wr.left;
        const int h = wr.bottom - wr.top;

        RECT cur = {};
        const bool haveCur = GetWindowRect( m_OutputWindow, &cur ) != FALSE;
        const bool wasCovering = haveCur && EqualRect( &cur, &monitorRect );

        int x, y;
        if ( !haveCur || wasCovering || !m_OutputWindowRevealed ) {
            // First placement, or leaving borderless: center on the work area.
            x = workRect.left + ( ( workRect.right - workRect.left ) - w ) / 2;
            y = workRect.top + ( ( workRect.bottom - workRect.top ) - h ) / 2;
        } else {
            x = cur.left;
            y = cur.top;
        }
        // Keep it on its monitor's work area (title bar reachable) as far as it fits.
        x = std::max<int>( workRect.left, std::min<int>( x, workRect.right - w ) );
        y = std::max<int>( workRect.top, std::min<int>( y, workRect.bottom - h ) );

        ApplyWindowStyle( WindowModes::WINDOW_MODE_WINDOWED, RECT{ x, y, x + w, y + h } );

        // Safety net: if something still keeps the window from taking this size (Gothic's minimum track size did,
        // see GameWindowHold), the client area differs from the target. D3D11/D3D12 stretch over that, but a Vulkan
        // swapchain must be the client size, so measure the client area and correct the outer size by the difference.
        RECT client = {};
        if ( GetClientRect( m_OutputWindow, &client ) ) {
            const int dx = size.x - ( client.right - client.left );
            const int dy = size.y - ( client.bottom - client.top );
            if ( dx || dy ) {
                Logging::Inf( "Output window: client {}x{} for {}x{}; correcting the window size by {},{}.",
                    client.right - client.left, client.bottom - client.top, size.x, size.y, dx, dy );
                SetWindowPos( m_OutputWindow, nullptr, 0, 0, w + dx, h + dy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE );
            }
        }
    }

    m_OutputMonitor = MonitorFromWindow( m_OutputWindow, MONITOR_DEFAULTTONEAREST );
    m_OutputMonitorSize = GetOutputMonitorSize();
}

void BaseGraphicsEngine::UpdateOutputWindow( INT2& requestedResolution ) {
    if ( !m_OutputWindow || !m_OutputWindowRevealed ) return;

    if ( m_InputAcquireFramesLeft > 0 && m_IsWindowActive ) {
        if ( ReacquireGameInput() ) {
            m_InputAcquireFramesLeft = 0;
        } else {
            --m_InputAcquireFramesLeft;
        }
    }
    KeepUICursorUsable();
    ReleaseClipCursorIfInactive();

#if !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
    if ( !m_MonitorCheckPending ) return;
    // A minimized window reports a parking position; look again once it is restored.
    if ( IsIconic( m_OutputWindow ) ) return;
    m_MonitorCheckPending = false;
    if ( IsExclusiveFullscreen() ) return;

    const HMONITOR monitor = MonitorFromWindow( m_OutputWindow, MONITOR_DEFAULTTONEAREST );
    const INT2 monitorSize = GetOutputMonitorSize();
    if ( monitorSize.x <= 0 || monitorSize.y <= 0 ) return;
    if ( monitor == m_OutputMonitor && monitorSize == m_OutputMonitorSize ) return;

    const INT2 preferred = ( m_PreferredResolution.x > 0 && m_PreferredResolution.y > 0 ) ? m_PreferredResolution : requestedResolution;
    const INT2 target = m_PreferredIsMonitorSize ? monitorSize : ClampToOutputMonitor( preferred );

    Logging::Inf( "Window is now on a {}x{} monitor (was {}x{}): resolution {} -> {}.",
        monitorSize.x, monitorSize.y, m_OutputMonitorSize.x, m_OutputMonitorSize.y,
        requestedResolution.toString(), target.toString() );

    m_OutputMonitor = monitor;
    m_OutputMonitorSize = monitorSize;

    if ( target != requestedResolution ) {
        requestedResolution = target;   // the backend's pending-resize check applies it this frame
    } else {
        // Same resolution, other monitor (or DPI): re-fit the frame and keep it on that monitor. A window
        // without a caption is a borderless one and covers its new monitor.
        const bool borderless = ( GetWindowLong( m_OutputWindow, GWL_STYLE ) & WS_CAPTION ) != WS_CAPTION;
        PlaceOutputWindow( requestedResolution, borderless );
    }
#endif
}

void BaseGraphicsEngine::KeepUICursorUsable() {
#if !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
    // Our UI took Gothic's mouse away (SetEnableGothicInput) and needs the OS cursor. Alt+Tab, Gothic's
    // fullscreen focus handling (ShowCursor pairs, foreign input queues) or a mod can undo either.
    const ImGuiShim* imgui = Engine::ImGuiHandle;
    if ( !imgui || !imgui->IsActive || AutomationInput::IsActive() ) return;
    if ( GetForegroundWindow() != m_OutputWindow || IsIconic( m_OutputWindow ) ) return;

    static int s_Repairs = 0;
    auto logRepair = []( const char* what ) {
        if ( ++s_Repairs <= 20 ) Logging::Wrn( "UI cursor: {} while the settings/script UI is open; restored.", what );
    };

    // An enabled mouse makes Gothic re-acquire it every frame, and its exclusive mode hides the cursor.
    if ( zCInput* input = zCInput::GetInput(); input && input->GetDeviceEnabled( 2 ) ) {
        input->SetDeviceEnabled( 2, 0 );
        if ( void* device = *reinterpret_cast<void**>( GothicMemoryLocations::GlobalObjects::DInput7DeviceMouse ) ) {
            using UnacquireFn = HRESULT( STDMETHODCALLTYPE* )( void* );
            reinterpret_cast<UnacquireFn>( ( *reinterpret_cast<void***>( device ) )[8] )( device );
        }
        logRepair( "Gothic's mouse was enabled again" );
    }

    CURSORINFO ci = { sizeof( ci ) };
    if ( !GetCursorInfo( &ci ) || WindowFromPoint( ci.ptScreenPos ) != m_OutputWindow ) return;
    if ( ci.flags == 0 ) {   // hidden, not merely suppressed by touch input
        int count = ShowCursor( TRUE );
        const bool countWasNegative = count <= 0;
        while ( count < 0 ) count = ShowCursor( TRUE );
        if ( count > 0 ) ShowCursor( FALSE );   // keep the count at 0, as SetEnableGothicInput leaves it
        logRepair( countWasNegative ? "cursor hidden (show count below 0)" : "cursor hidden (show count fine)" );
    } else if ( !ci.hCursor && !ImGui::GetIO().MouseDrawCursor ) {
        // The window class has no cursor; ImGui only sets one on WM_SETCURSOR or when its shape changes.
        SetCursor( LoadCursor( nullptr, IDC_ARROW ) );
        logRepair( "no cursor image" );
    }
#endif
}

/** Update focus window state */
void BaseGraphicsEngine::UpdateFocus( bool focusState ) {
    bool hasFocus = (GetForegroundWindow() == m_OutputWindow);
    if ( m_IsWindowActive == hasFocus || hasFocus != focusState ) {
        return;
    }

    if ( !m_OutputWindowRevealed ) return;

    m_IsWindowActive = hasFocus;
    if ( hasFocus ) {
        m_InputAcquireFramesLeft = kInputAcquireRetryFrames;
    }
    UpdateClipCursor();
}

/** True while the output window is the foreground window: clipping the cursor is only ever ours then. */
bool BaseGraphicsEngine::OutputWindowHasForeground() const {
#ifdef BUILD_SPACER
    return m_IsWindowActive;   // the spacer's view is a child; its foreground window is the MFC frame
#else
    return m_OutputWindow && GetForegroundWindow() == m_OutputWindow && !IsIconic( m_OutputWindow );
#endif
}

/** Update clipping cursor onto window */
void BaseGraphicsEngine::UpdateClipCursor() {
#ifndef BUILD_SPACER_NET
    RECT rect;
    // Asks the OS for the foreground: a stale m_IsWindowActive must never confine the cursor for another app.
    // People use open settings window to navigate to other screens
    if ( OutputWindowHasForeground() && m_OutputWindowRevealed && !HasSettingsWindow() && !AutomationInput::IsActive() ) {
        GetClientRect( m_OutputWindow, &rect );
        ClientToScreen( m_OutputWindow, reinterpret_cast<LPPOINT>(&rect) + 0 );
        ClientToScreen( m_OutputWindow, reinterpret_cast<LPPOINT>(&rect) + 1 );
        if ( ClipCursor( &rect ) ) {
            // Windows clamps the rect to the desktop (a window as big as the monitor): remember what it stored,
            // or the release below never matches and the clip outlives the focus.
            if ( !GetClipCursor( &m_ClaimedClipRect ) ) m_ClaimedClipRect = rect;
            m_HoldsClipCursor = true;
        }
    } else if ( m_HoldsClipCursor ) {
        if ( GetClipCursor( &rect ) && EqualRect( &rect, &m_ClaimedClipRect ) ) {
            ClipCursor( nullptr );
        }
        m_HoldsClipCursor = false;
    }
#endif
}

void BaseGraphicsEngine::ReleaseClipCursorIfInactive() {
#if !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
    if ( OutputWindowHasForeground() ) return;
    if ( m_HoldsClipCursor ) {
        Logging::Inf( "Cursor clip was still held while the game window is inactive; released." );
        UpdateClipCursor();
        return;
    }

    // Diagnostic only: someone else confined the cursor to our window while another app has the foreground.
    static bool s_LoggedForeignClip = false;
    if ( s_LoggedForeignClip || !m_OutputWindowRevealed ) return;
    RECT clip, client;
    if ( !GetClipCursor( &clip ) || !GetClientRect( m_OutputWindow, &client ) ) return;
    ClientToScreen( m_OutputWindow, reinterpret_cast<LPPOINT>(&client) + 0 );
    ClientToScreen( m_OutputWindow, reinterpret_cast<LPPOINT>(&client) + 1 );
    const RECT desktop = { GetSystemMetrics( SM_XVIRTUALSCREEN ), GetSystemMetrics( SM_YVIRTUALSCREEN ),
        GetSystemMetrics( SM_XVIRTUALSCREEN ) + GetSystemMetrics( SM_CXVIRTUALSCREEN ),
        GetSystemMetrics( SM_YVIRTUALSCREEN ) + GetSystemMetrics( SM_CYVIRTUALSCREEN ) };
    if ( EqualRect( &clip, &client ) && !EqualRect( &clip, &desktop ) ) {
        s_LoggedForeignClip = true;
        Logging::Wrn( "Cursor is clipped to the game window while it is inactive, not by GD3D11 (another hook or plugin)." );
    }
#endif
}

/** Message-Callback for the main window */
LRESULT BaseGraphicsEngine::OnWindowMessage( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam ) {
    switch ( msg ) {
        case WM_NCACTIVATE: UpdateFocus( !!wParam ); break;
        case WM_ACTIVATE: UpdateFocus( !!LOWORD( wParam ) ); break;
        case WM_SETFOCUS: UpdateFocus( true ); break;
        case WM_KILLFOCUS:
        case WM_ENTERIDLE: UpdateFocus( false ); break;
        case WM_WINDOWPOSCHANGING:
            // Keep the window hidden until the first Present, whoever tries to show it (Gothic does).
            if ( !m_OutputWindowRevealed && hWnd == m_OutputWindow && lParam ) {
                reinterpret_cast<WINDOWPOS*>( lParam )->flags &= ~SWP_SHOWWINDOW;
            }
            // Automation: nobody brings the window forward; it stays where RevealOutputWindow put it, at the bottom.
            if ( AutomationInput::IsActive() && hWnd == m_OutputWindow && lParam ) {
                auto* pos = reinterpret_cast<WINDOWPOS*>( lParam );
                pos->flags |= SWP_NOACTIVATE;
                if ( pos->hwndInsertAfter != HWND_BOTTOM ) pos->flags |= SWP_NOZORDER;
            }
            break;
        case WM_WINDOWPOSCHANGED:
            UpdateClipCursor();
            m_MonitorCheckPending = true;
            break;
        case WM_DISPLAYCHANGE:
        case 0x02E0: // WM_DPICHANGED: we size the window ourselves (UpdateOutputWindow), not to its suggestion
            m_MonitorCheckPending = true;
            break;
        case WM_TIMER:
            if ( wParam == kRevealTimerId && hWnd == m_OutputWindow ) {
                Logging::Wrn( "No frame presented {} s after the window was created; showing it anyway.", kRevealTimeoutMs / 1000 );
                RevealOutputWindow();
            }
            break;
    }
    return 0;
}

XRESULT BaseGraphicsEngine::AppendCachedDisplayModes( std::vector<DisplayModeInfo>* modeList, bool includeSuperSampling ) const {
    if ( !modeList ) return XR_SUCCESS;

    modeList->reserve( modeList->size() + m_CachedDisplayModes.size() );
    for ( const DisplayModeInfo& mode : m_CachedDisplayModes ) {
        modeList->push_back( mode );
    }

    if ( includeSuperSampling && !modeList->empty() ) {
        // Put supersampling resolutions in, up to just below 8k
        int i = 2;
        DisplayModeInfo ssBase = modeList->back();
        while ( ssBase.Width * i < 8192 && ssBase.Height * i < 8192 ) {
            DisplayModeInfo info( static_cast<int>(ssBase.Width * i), static_cast<int>(ssBase.Height * i) );
            modeList->push_back( info );
            ++i;
        }
    }

    return XR_SUCCESS;
}

void BaseGraphicsEngine::ResizeOutputWindow( INT2 size ) {
    if ( !m_OutputWindow || size.x <= 0 || size.y <= 0 ) return;

#ifndef BUILD_SPACER
    // Fullscreen-borderless when the resolution covers the monitor the window is on, else windowed.
    const INT2 monitor = GetOutputMonitorSize();
    PlaceOutputWindow( size, size.x >= monitor.x && size.y >= monitor.y );

    zCView::SetWindowMode( size.x, size.y, 32 );
    // Inform Gothic of the resolution (drives its virtual UI coordinate space).
    zCView::SetVirtualMode( size.x, size.y, 32 );
    POINT virtualSize = { 8192, 8192 };
    zCViewDraw::GetScreen().SetVirtualSize( virtualSize );
#endif
}

void BaseGraphicsEngine::ApplyZViewModeIfChanged( INT2 backbufferSize ) {
    // Running SetMode per frame re-derives layouts that were set in pixels (oCViewDocument sizes the book
    // that way) and ratchets them smaller each frame. First frame still applies it.
    if ( m_AppliedZViewMode.x == backbufferSize.x && m_AppliedZViewMode.y == backbufferSize.y ) return;
    m_AppliedZViewMode = backbufferSize;

    zCView::SetWindowMode( backbufferSize.x, backbufferSize.y, 32 );
    zCView::SetVirtualMode( backbufferSize.x, backbufferSize.y, 32 );

    // SetMode leaves the zCViewDraw screen's virtual size derived from pixels; restore the 8192 space the
    // document/page views are authored in (D3D11 OnResize does the same right after its SetVirtualMode).
    POINT virtualSize = { 8192, 8192 };
    zCViewDraw::GetScreen().SetVirtualSize( virtualSize );
}
