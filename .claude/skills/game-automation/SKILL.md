---
name: game-automation
description: Launch real Gothic (GD3D11, or the original DirectX 7 renderer) in the background, load a save, teleport, move a free camera, change settings live, take screenshots and read Log.txt with tools/gothic_auto.py. Use to verify a rendering change at runtime instead of only compile-checking, to compare D3D11/D3D12/Vulkan/DX7, to A/B a setting, or to measure GPU timers.
---

# Running the game yourself

`python tools/gothic_auto.py run|sweep ...` (needs `G2_SYSTEM_PATH`; `--game g1` uses `G1_SYSTEM_PATH`). The
`Release_NoOpt` build deploys `ddraw.dll` + shaders into that folder, so **build first, then run**. The script's
docstring is the full reference; this page is the working summary.

The game side is `GothicAutomation.dll` (`GothicAutomation/`, README there): a renderer-independent DLL that any other DLL
can add steps to. GD3D11 loads it under `-GAUTOMATION` and registers its own steps in `D3D11Engine/AutomationInput.cpp`
(settings, reload, pick, RenderDoc, ...). A step that needs no renderer belongs in `GothicAutomation/Steps.cpp`. The builds
deploy it next to `ddraw.dll`; without it a `-GAUTOMATION` run ends with exit code 3.

**Background only.** The tool always launches with `-GAUTOMATION`: the window stays behind everything and never takes
focus, keys go straight into Gothic's DirectInput through `System\auto_keys.bin`, screenshots come from the window
itself (PrintWindow), sound is off (`-znosound`; `--sound` keeps the game's real sound system, e.g. to test step or
effect sounds: set `[SOUND] soundVolume=0` in the copy's Gothic.ini to keep it silent), and Bink videos are skipped. Never launch Gothic without it on a machine someone
is using, never send real input (SendInput), and kill your own process at once if it ever becomes the foreground
window. The DLL stops every call that would bring one of the game's windows forward (log: "kept in the background: ..."), and
the tool prints `FAILURE: the game took the foreground` and hands it back if one gets through, e.g. in a copy with an older
`GothicAutomation.dll`: copy a current one into its `System\`. `-GAUTOMATIONFG` (game may take the foreground; menus like inventory then open) is for attended runs only.

**Label your run.** Pass `--title "<your thread/task name>"`: the game window shows `[<title> | <current step>] Gothic II`,
so whoever looks at the taskbar knows which job owns the running game (default: worktree folder + branch). A launcher
that starts Gothic itself sets `GD3D11_AUTOMATION_TITLE` in the game's environment; the DLL then keeps `[<label>]` in
front of the title.

```
python tools/gothic_auto.py run --api D3D12 --load-save 1 --steps "tp:market;shot:market;set:Display.VisibilityBuffer=1;shot:vis"
python tools/gothic_auto.py sweep --api D3D11,D3D12,Vulkan --load-save 1 --steps "tp:lake;shot:lake"
python tools/gothic_auto.py sweep --api D3D12 --set-each "Shadows.EnableShadows=0|Shadows.EnableShadows=1" --load-save 1 --steps "shot:x"
```

- **`--api DX7`:** the game without GD3D11, e.g. as the reference picture or to test a Union plugin. For the length of the
  run `ddraw.dll` is moved aside and `GothicAutomation.dll**` is added to the PluginList in `System\SystemPack.ini`; needs
  Union 1.0m. Every step works except GD3D11's own (`set:`, `reload`, `eshot`, `wmkey`, `pick X Y`, ...). `shot:` reads
  the game's back buffer, since a covered DirectX 7 window captures black. The log is `System\auto_log.txt`.
- **Start:** `--load-save N` (`-nomenu -GLOADSAVE:N`: the new-game start loads savegame slot N, ~10 s) or
  `--new-game [--world NewWorld\NewWorld.zen] [--time 12:00]`. Both wait for the game state `ingame` instead of `--wait`.
  Without them the run starts in the main menu (use `--wait`, ~25-45 s with a cold shader cache).
- **Launch settings:** `--set Section.Key=Value` (repeatable) is written to `UserSettings.ini` before launch and
  restored afterwards, `Gothic.ini` too. Needed for restart-only settings (GraphicsAPI, MSAA, resolution,
  VisibilityBuffer, AccurateNormals). Extra command line: `--args "-GPUTIMERS -VKNODESCHEAP"`.
- With `--api`, `ShadowStrength` and `SunLightStrength` are pinned to that API's defaults (D3D11 0.4/1.5, D3D12/Vulkan
  0.15/2): the ini shares them, and D3D11 at 0.15 renders sun-facing-away surfaces near black. `--set` wins;
  `GD3D11_AUTO_KEEP_INI_LIGHT=1` keeps the ini's values.
- **Output:** `tools/auto_out/<run>/` (gitignored): screenshots, the run's slice of `Log.txt`, `events.txt`. Read PNGs
  with Read; downscale first when you only need layout.
- Public-build-hidden features (world tessellation, wakes) keep their ini values under `-GAUTOMATION`, so a
  test can switch them on with `--set` or `set:`.

## Steps (`;`-separated)

| Step | What |
|---|---|
| `wait:SEC`, `log:TEXT`, `waitfor:COND[,SEC]` | sleep; wait for Log.txt text; wait for a game state (`ingame`, `dialog`, `nodialog`, `choices`, `changed`, `key=value&...`) |
| `key:NAME[+NAME]`, `hold:NAME:SEC`, `text:STR` | game input via DirectInput |
| `wmkey:NAME` | posted WM_KEYDOWN for GD3D11's own hotkeys (`f11` settings, `num0` reload shaders) |
| `click:X,Y` | client pixels (in the main menu a click activates the highlighted entry) |
| `shot:LABEL` / `eshot:LABEL` | window capture PNG (includes ImGui) / engine NUMPAD7 JPEG (no overlays) |
| `tp:ALIAS` / `beam:NAME` | teleport the hero (`oCNpc::BeamTo`) to an alias from `tools/gothic_waypoints.json`, any waypoint, freepoint or named vob; then parks him |
| `park:on|off`, `pos`, `waypoints` | park (asleep, immortal) or release the hero; print position; dump every waypoint |
| `freecam:on|off`, `freecam_pos:x,y,z[,yaw,pitch]`, `freecam_lookat:x,y,z[,dist]` or `NAME[,dist]`, `camget` | Gothic's free camera; units are cm, yaw 0 = +Z, pitch > 0 looks down |
| `set:Sec.Key=V[,...]`, `setfast:...`, `reset`, `reload` | live settings (with/without shader reload), back to launch settings, reload shaders only |
| `state`, `pick:N`, `dlgkey:NAME` | game state line; choose dialog option N; keys into the dialog list |
| `console:TEXT` | a line for Gothic's marvin console (F2), e.g. `console:insert PC_Itemfeller`, `console:set time 12 0`; prints the console's answer. Without TEXT it writes all commands to `console.txt` |
| `npcfocus[:NAME]`, `takeover[:NAME]` | show or set the hero's focused NPC; marvin's O key: the focused NPC (or the nearest one called NAME) becomes the hero, `takeover:PC_HERO` goes back |
| `inventory:open|close|state|select N [CATEGORY]` | the hero's inventory, also in the background; unparks him. `select` marks item N (from 0) and scrolls its row to the top, for the same page in two builds; CATEGORY (0..8) in Gothic 1 only. Answers `item= count= top= page=` |
| `cmd:clock hold [TOTAL_MS]`, `cmd:clock step MS [FRAME_MS]`, `cmd:clock run` | game time stands still (animations, water, wind, clouds, rain, day time) while frames go on, at the same total time in every run if given; let MS pass and hold again (100 ms frames pass time fast); back to normal. `waitfor:clock=held` after a step |
| `exit` | Gothic's normal exit, waits for it and prints the exit code (to test shutdown code) |
| `quit` | end the run (kills the game) |

- `set:` writes a separate `GD3D11\auto_settings.ini` that the DLL loads over the live settings; the real ini is never
  touched and the game never saves. Key names are the ini ones (`GothicAPI.cpp` Load/SaveMenuSettings). The
  "Reloading shaders..." text stays a few seconds: wait before a `shot`.
- `console:` needs no marvin mode and answers `ERR` only for a command Gothic doesn't know; read the text for the rest
  (`'X' not found.`). `edit focus|abilities|species|combat|ai` open a second console that takes the next lines
  (`console:VAR = VALUE`) until `console:close`. `save game`/`load game` use slot 0: test copies only.
  Run `set time` before `insert`: in the test an inserted PC_Itemfeller was gone from the spot after it.
- After a teleport the tool waits 2.5 s for streaming. With `freecam_lookat` + `dist` the camera flies along its line of
  sight and can end up inside a wall; pick another approach with `freecam_pos`. `tp:` the hero near the target first
  so the area is simulated and streamed in.

## GPU A/B profiling

`tools/gpuprofile_ab.ps1` runs settings variants against each other with `-GPUTIMERS`: interleaved launches
(A B / B A per repeat) per API, spots visited per launch (`tools/gpuprofile_run.py`), ini backup + SHA-256 restore,
optional `-Deploy <System-shaped build folder>` with restore. `tools/gpuprofile_extract.py <result dir>` writes
`SUMMARY.md`, `summary.csv`, `zones_long.csv` (median of the 5 s GPU-zone blocks per launch, then over launches; real
swapchain size and screenshot diffs per launch). The script header has the notebook command and examples.

## Raw DLL commands

Custom Python drivers can `import gothic_auto` and call `Game.cmd("<command> [args]")` (answer `OK ...`/`ERR ...`
through `System\auto_cmd.txt` / `auto_result.txt`; any of them as a step: `cmd:TEXT`, e.g. `cmd:frametimes`). Commands without a step of their own:

`pick X Y` (vis-buffer pick at a client pixel vs. the old ray pick: object, texture, material, world position),
`matlayers reload`, `zstartsnow [STRENGTH]` (snow weather) / `startrain [STRENGTH]` (rain; G1 too) / `weather` (report), Gothic 2 only, `script FUNC`
(parameterless Daedalus function), `frametimes`, `uploadpeaks`, `gpumem` (needs `-D3D12MEMLOG`: every live GPU heap and resource to `System\auto_gpumem.txt`), `skelinst|vismatloop on|off|default`, `applyini [reload]`,
`rdoccapture` / `rdocstatus` (with `-RENDERDOCLOAD`), `loadsave` (lifetime stress),
`quicksave SLOT [REQUESTS] [frame|between|menu]` (a save like a quicksave mod's: REQUESTS backbuffer captures to
`System\auto_capture_<i>.bmp`, then the menu's save with its thumbnail; overwrites the slot, test copies only,
`openmenu` (Gothic's real in-game main menu, "save game" selected) and `menukey DIK [READS]` (a key for it: `0x1C` Enter,
`0xD0`/`0xC8` down/up, `0x01` Esc; READS 2 for a slot's name field). Save to slot 2: `cmd:openmenu;wait:1;cmd:menukey 0x1C;
wait:1;cmd:menukey 0xD0;wait:1;cmd:menukey 0x1C;wait:1;cmd:menukey 0x1C 2`. `state` reports `worlds=N`, the world draws so far,
and `compiling=1` while shaders or pipelines are still being built: an effect can be missing from the picture until it is 0.

## Preview images of the F11 settings

`python tools/preview_shots.py [--only SCENE,...]` retakes them from `tools/preview_shots.json` (place,
camera, time, crop, and the settings of every picture; docstring has the format). The clock is held, so the pictures of
one setting differ in nothing but that setting. A new option needs an entry there and, unless its enum member names the
file (`ImGuiPreviewImages.h`), a preview name in `ImGuiSettingsWindow.cpp`. `--draft` keeps whole frames to find a crop.
The PNGs land in `tools/auto_out/previews`; `tools/preview_sheet.py` packs them into `blobs/Previews/previews.dds` (BC1)
and writes `ImGuiPreviewSheet.h` with the place of every image, so rebuild and commit both. Tiles without a PNG are kept.

## Gothic 1

Build `Release_NoOpt_G1` (deploys to `G1_SYSTEM_PATH`), then `--game g1`. Teleports support G2 NotR 2.6 and
G1 1.08k (not 1.12f, not Spacer).

## Gotchas

- Several Gothic instances may run at once (picture comparisons, runtime tests; perf numbers still run alone), each from
  its own game folder: `powershell -File tools\make_instance_folder.ps1 -Dest B:\DevDrive\sacred-work\<job>-game`
  (~15 s: VDFs and texture packs hard-linked, own `Data\$Templates$`, shared shader cache), then
  `G2_SYSTEM_PATH=<copy>\System`; `-Remove` deletes it. Never copy files over a hard-linked one (writes into the source).
- Why: Union extracts its plugin DLLs into `Data\$Templates$` at every start and crashes (c0000417 in Shw32) when
  another instance has them loaded, so a copy whose `Data` is a junction to the original fails too. Gothic's own
  `Lock_Gothic II` single-instance check (exit code 1) is renamed per process by the DLL under `-GAUTOMATION`.
- Runs sharing one folder overwrite `ddraw.dll`, ini files and the command files: one run per folder.
- Under `-GAUTOMATION` Tab/Esc open no in-game menus (the window is never active); use `openmenu` and `inventory:open`. With `-nomenu`, Esc **quits** Gothic.
- The tool ends a run by terminating the process unless the last step is `exit`; WM_CLOSE and `script` on the `ExitGame`
  external don't work.
- `Log.txt` is in `System\` (not `GD3D11\`), flushed lazily, and truncated on launch; a killed game loses the tail.
- The first start of a game exe path (any new copy) shows Union's modal "First start!" box ("Game system settings have
  been updated ... Please restart the game!") unless the exe already has AppCompat layers in
  `HKCU\...\AppCompatFlags\Layers` (`HighDpiAware  DisableNXShowUI`); Union then records the path under
  `HKCU\Software\Piranha Bytes\Union`. `gothic_auto.py` seeds the layers before every launch and presses OK on any
  start-up `#32770` box of its own process (posted WM_COMMAND, logged); `make_instance_folder.ps1` seeds them too and
  `-Remove` deletes both entries.
- Timing runs: check that no other process is loading the GPU (`Get-Counter '\GPU Engine(*)\Utilization Percentage'`),
  and compare A-vs-A first; launch-to-launch noise is often larger than the effect.
- D3D11 sometimes never reaches `ingame` from `--new-game`; use `--load-save`.
