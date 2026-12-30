#pragma once
#include "Engine.h"
#include "GothicAutomation.h"
#include <format>
#include <string>

namespace Automation {
    extern std::string g_Dir;             // the exe's folder with a trailing backslash: all auto_* files are there
    extern volatile BYTE* g_Keys;         // auto_keys.bin, shared with the driver: 256 bytes, index = DIK code, 0x80 = held
    extern size_t g_Frame;

    void Log( int level, const std::string& text );
    template <typename... Args> void Inf( std::format_string<Args...> f, Args&&... args ) { Log( 0, std::format( f, std::forward<Args>( args )... ) ); }
    template <typename... Args> void Err( std::format_string<Args...> f, Args&&... args ) { Log( 2, std::format( f, std::forward<Args>( args )... ) ); }

    /** -NAME on the command line, any case. */
    bool HasArg( const char* name );
    int SendEvent( int event, int value );   // 1 when a client handled it
    void WriteResult( const std::string& id, const std::string& text );

    // Hooks go through these inside BeginHooks/CommitHooks.
    void BeginHooks();
    void Hook( void** original, void* replacement );
    bool CommitHooks();
    template <typename Fn> void Attach( Fn& original, Fn replacement ) { Hook( reinterpret_cast<void**>( &original ), reinterpret_cast<void*>( replacement ) ); }
    void PatchVtable( void** vtable, int index, void* replacement, void** original );
}

namespace Input {
    /** Waits for Gothic's DirectInput devices and replaces them: keys come from g_Keys, the mouse stands still. */
    void Install();
    /** The next `reads` calls of zCInput::GetKey return this DIK code (Gothic's menus read their keys there). */
    void QueueMenuKey( WORD dik, int reads );
}

namespace Steps {
    void InstallLoadSave();                     // -GLOADSAVE:<slot>
    std::string Execute( const std::string& cmd, const std::string& arg );
    /** Steps that change the world or load games: queued for BetweenFrames, which also writes their answer. */
    bool Queue( const std::string& id, const std::string& line, const std::string& cmd, const std::string& arg );
    std::string StateFields();
    void OnFrame();
    void BetweenFrames();
}

namespace Background {
    /** Call between BeginHooks and CommitHooks: no window of the process is activated, focused or put in front,
        and the process neither clips nor moves the cursor. */
    void Install();
}

namespace Dx7Host {
    /** No renderer registered: keep the window in the background, skip videos, mute the game, tick from the main loop. */
    void Install();
    /** "capture": the frame Gothic last presented, as auto_capture.bmp. Unlike a window capture it also works covered. */
    std::string Capture();
    /** Any top-level window is about to be shown; adopts the game's when no renderer did. */
    void OnShowWindow( HWND hwnd );
}
