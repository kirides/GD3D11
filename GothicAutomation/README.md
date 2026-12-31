# GothicAutomation.dll

Drives Gothic for automated test runs, with any renderer: GD3D11 (D3D11, D3D12, Vulkan) or the game's own DirectX 7
one. The game stays in the background (never activated, no focus, no real keyboard or mouse, no sound with
`-znosound`, no videos) while a driver loads savegames, moves the hero or a free camera, and takes screenshots.
`tools/gothic_auto.py` is that driver.

- Games: **Gothic 2 NotR 2.6 (fix)** and **Gothic 1 1.08k**, recognized at runtime. Not Gothic 1 1.12f, not the Spacer.
- No window of the process, on any thread, gets the foreground: `Background.cpp` stops the show, activate and focus calls
  before Windows sees them, message boxes included, and any clipping or moving of the mouse cursor. The log lists who tried ("kept in the background: ...").
- **Without `-GAUTOMATION` on the command line it hooks, reads and starts nothing.**
- A plain self-contained Win32 DLL (static CRT, own copy of Detours, no Union SDK).

## Loading

| Renderer | How |
|---|---|
| GD3D11 | `ddraw.dll` loads it from its own folder or `System\`, only with `-GAUTOMATION`. If it is missing, the run ends with exit code 3. |
| DirectX 7 | As a Union 1.0m plugin in the earliest phase: `PluginList = GothicAutomation.dll**` under `[PLUGINS]` in `System\SystemPack.ini`, or in `System\Autorun`. `gothic_auto.py --api DX7` adds the entry and moves `ddraw.dll` aside for the length of the run. |

Every GD3D11 build copies the DLL to `System\`.

## Switches

`-GAUTOMATION` turns it on, `-GLOADSAVE:<slot>` (with `-nomenu`) loads that savegame instead of starting a new game,
`-GAUTOMATIONVIDEOS` keeps videos, `-GAUTOMATIONFG` lets the game take the foreground (attended runs only).

## Files in `System\`

| File | |
|---|---|
| `auto_cmd.txt` | driver -> game: `<id> <step> [args]`, then `PostMessage( game window, WM_APP + 0x3D1 )` |
| `auto_result.txt` | the answer: `<id> OK ...` or `<id> ERR ...` |
| `auto_keys.bin` | 256 bytes, index = DIK code, `0x80` = held: Gothic's whole DirectInput keyboard. Byte 0 = `0xA5` once the DLL runs. |
| `auto_events.txt` | one line for every change of the `state` fields |
| `auto_log.txt` | log of this run |
| `auto_capture.bmp` | the `capture` step (DirectX 7) |

## Built-in steps

`state`, `frametimes`, `clock` (stop, step or restart the game time), `pos`, `beam`, `park`, `waypoints`, `freecam`, `campos`, `lookat`, `camget`, `dlgkey`, `dlgpick`,
`loadsave`, `savegame`, `openmenu`, `menukey`, `console`, `npcfocus`, `takeover`, `inventory`, `script`, `weather`,
`startrain`, `zstartsnow` (Gothic 2), `capture` (DirectX 7), `exit` (Gothic's normal exit).
`.claude/skills/game-automation/SKILL.md` describes them.

## Adding steps from another DLL

Include `GothicAutomation.h` and register a client. Its `OnStep` sees every step before the built-in ones, so it can add
new steps or replace existing ones. All callbacks run on the game's main thread, possibly while Gothic's menu or a
loading screen is open; `OnLog` alone may come from any thread.

```cpp
#include "GothicAutomation.h"

static int __cdecl OnStep( void*, const char* command, const char* args, char* answer, unsigned answerSize ) {
    if ( strcmp( command, "mymod" ) != 0 ) return 0;              // not ours
    sprintf_s( answer, answerSize, "OK did %s", args );           // "OK ..." or "ERR ..."
    return 1;
}

void RegisterSteps() {   // from Game_Init or DllMain
    HMODULE dll = GetModuleHandleA( "GothicAutomation.dll" );     // null in a normal game
    auto reg = dll ? (PFN_GothicAutomation_Register)GetProcAddress( dll, "GothicAutomation_Register" ) : nullptr;
    GothicAutomationClient client = { sizeof( client ), 0, "MyMod", nullptr, OnStep };
    if ( reg ) reg( &client );                                    // 0 unless this is an automation run
}
```

`python tools/gothic_auto.py run --api DX7 --load-save 1 --steps "cmd:mymod something;shot:after;exit"` then calls it.

A renderer registers with the flag `GOTHIC_AUTOMATION_RENDERER` before WinMain runs. It then keeps the window in the
background, skips the videos, mutes the game and calls `GothicAutomation_Tick` itself
(`D3D11Engine/AutomationInput.cpp`). Without one, `Dx7Host.cpp` does all that.
