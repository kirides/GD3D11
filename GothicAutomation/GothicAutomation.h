#pragma once
/** GothicAutomation.dll: drives Gothic 1 (1.08k) and Gothic 2 (2.6) in the background for automated runs, with any
    renderer. Without -GAUTOMATION on the command line it hooks and touches nothing. See README.md.

    Other DLLs register a client to add their own steps (GD3D11: settings, shader reload, picking). All callbacks
    but OnLog run on the game's main thread. Everything is extern "C" __cdecl and exported by name. */

#ifdef __cplusplus
extern "C" {
#endif

#define GOTHIC_AUTOMATION_API_VERSION 1

/** GothicAutomationClient::flags: this client is the renderer. It keeps the window in the background, skips videos,
    mutes the game and calls GothicAutomation_Tick; without such a client the DLL does all that itself. */
#define GOTHIC_AUTOMATION_RENDERER 1u

enum GothicAutomationEvent {
    GOTHIC_AUTOMATION_EVENT_INPUT = 1,   /* value 0 / 1: take the game's input away (free camera) or give it back; return 1 if done */
    GOTHIC_AUTOMATION_EVENT_CAMERA = 2,  /* the free camera was moved */
    GOTHIC_AUTOMATION_EVENT_SAVING = 3,  /* value = slot: "savegame" starts to write */
    GOTHIC_AUTOMATION_EVENT_SAVED = 4    /* value = slot: it is written */
};

typedef struct GothicAutomationClient {
    unsigned size;      /* sizeof( GothicAutomationClient ) */
    unsigned flags;
    const char* name;
    void* user;         /* passed to every callback */
    /** Every step, before the built-in ones, newest client first. Return 1 when it is handled, with "OK ..." or
        "ERR ..." in answer; 0 passes it on. */
    int( __cdecl* OnStep )( void* user, const char* command, const char* args, char* answer, unsigned answerSize );
    /** Extra "key=value" pairs (space-separated) for the "state" step. changeLog 1: every frame, for auto_events.txt,
        which gets a line on every change; leave out values that change all the time. */
    void( __cdecl* OnState )( void* user, int changeLog, char* fields, unsigned fieldsSize );
    int( __cdecl* OnEvent )( void* user, int event, int value );
    /** level: 0 info, 1 warning, 2 error. Earlier lines are replayed when the client registers. */
    void( __cdecl* OnLog )( void* user, int level, const char* message );
} GothicAutomationClient;   /* unused callbacks may be null */

enum GothicAutomationTick {
    GOTHIC_AUTOMATION_TICK_FRAME = 0,           /* once per world frame */
    GOTHIC_AUTOMATION_TICK_BETWEEN_FRAMES = 1,  /* from the main loop, outside any render */
    GOTHIC_AUTOMATION_TICK_MESSAGE = 2          /* GOTHIC_AUTOMATION_WM arrived */
};

/** Posted to the game window by the driver after it has written auto_cmd.txt (WM_APP + 0x3D1). */
#define GOTHIC_AUTOMATION_WM ( 0x8000 + 0x3D1 )

#ifdef GOTHIC_AUTOMATION_EXPORTS
#define GOTHIC_AUTOMATION_FN __declspec( dllexport )
#else
#define GOTHIC_AUTOMATION_FN
#endif

GOTHIC_AUTOMATION_FN int __cdecl GothicAutomation_Version( void );
/** 1 when this is an automation run and the game is a supported one. */
GOTHIC_AUTOMATION_FN int __cdecl GothicAutomation_IsActive( void );
/** The struct is copied. A renderer must register before WinMain creates the window (its DllMain is fine).
    Returns 1, or 0 when the DLL is not active or the client is not usable. */
GOTHIC_AUTOMATION_FN int __cdecl GothicAutomation_Register( const GothicAutomationClient* client );
/** Renderer clients only. */
GOTHIC_AUTOMATION_FN void __cdecl GothicAutomation_Tick( int kind );

typedef int( __cdecl* PFN_GothicAutomation_IsActive )( void );
typedef int( __cdecl* PFN_GothicAutomation_Register )( const GothicAutomationClient* );
typedef void( __cdecl* PFN_GothicAutomation_Tick )( int );

#ifdef __cplusplus
}
#endif
