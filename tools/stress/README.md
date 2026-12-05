# Lifetime stress scripts

Background stress tests for the use-after-free / lifetime hardening (`LifetimeDebug`, `EngineLifetime`).
Everything runs under `-GAUTOMATION` through `tools/gothic_auto.py`: the game window stays behind, input goes through
the automation channel, and if the game ever becomes the foreground window the driver kills it at once. Only the
`Gothic2.exe` a driver started is ever terminated.

| File | What it does |
| --- | --- |
| `uaf_reload_runs.ps1` | Runner: backs up the game folder and writes a SHA-256 manifest, deploys the build, runs `uaf_reload.py` once per API in `-Apis` (and optionally one `uaf_soak.py` D3D12 soak), then always restores and compares the manifest. |
| `uaf_reload.py` | One launch on a savegame: beams the hero around and queues an in-process `loadsave` every `--reload-every` seconds, alternating between `--slots`; exits normally at the end. |
| `uaf_soak.py` | One launch, beams across 18 Khorinis spots for `--duration` seconds, no reloads. |
| `summarize_runs.py` | Per-run and per-API table: exit, reloads, private bytes, error / `LifetimeCheck` / `EngineLifetime:` counts, hangs with DRED lines, dumps; then every distinct finding line. |

Both drivers turn on all lifetime switches: `-GLIFETIMECHECK -GQUARANTINE -GSTRESSREADD -GSTRESSTEX -GFAILFAST
-GSTRESSSLOWEXTRACT -GSTRESSPOISONVISUALS` (`uaf_reload.py --no-quarantine` drops `-GQUARANTINE`; `uaf_soak.py` needs
`--poison` for the last one, the runner passes it).

## Requirements

- Gothic 2 Night of the Raven with the 2.6 fix (the normal exit writes `gameMan->exitGame` at `[0x8C2958]+0x14`; pass
  `--gameman-ptr` to the drivers for another executable).
- Savegames in the slots you pass. The defaults expect slot 7 in `NEWWORLD` and slot 5 in `ADDONWORLD`. `NEWWORLD`
  uses a fixed 18-spot Khorinis route; any other world gets 18 well-spread waypoints from the automation `waypoints`
  dump. The route restarts after every reload.
- A Release build (`ddraw.dll` + `ddraw.pdb`) and Python 3 on `PATH`.

## Running

Build first, keeping the build out of the game folder:

```powershell
$env:G1_SYSTEM_PATH = "$PWD\_out\System"; $env:G2_SYSTEM_PATH = $env:G1_SYSTEM_PATH
msbuild Direct3D7Wrapper.sln -t:D3D11Engine -p:Configuration=Release_AVX2 -p:Platform=Win32
```

Then, for 5 fast reload runs per API (about 5 minutes and 8 reloads per run):

```powershell
.\tools\stress\uaf_reload_runs.ps1 -GameSystem 'C:\Games\Gothic II\System' -NoSoak `
    -Apis 'D3D12,D3D12,D3D12,D3D12,D3D12,Vulkan,Vulkan,Vulkan,Vulkan,Vulkan,D3D11,D3D11,D3D11,D3D11,D3D11'
python -I tools\stress\summarize_runs.py _out
```

Runner parameters (defaults in brackets):

- `-GameSystem` Gothic 2 `System` folder to deploy into [`B:\D\Spiele\Gothic 2 GOG\System`]
- `-Repo` GD3D11 checkout; shaders come from `D3D11Engine\shaders`, `gothic_auto.py` from `tools` [this checkout]
- `-Bin` folder with `ddraw.dll` and `ddraw.pdb` [`<Repo>\Release_AVX2`]
- `-OutDir` results and backup [`<Repo>\_out`]; runs land in `<OutDir>\reload_runN` (`-RunPrefix`)
- `-Apis` one run per entry: `D3D12`, `Vulkan`, `D3D11` [`D3D12,Vulkan,D3D11`]; the drivers switch the renderer
  through `GD3D11\UserSettings.ini` `Display.GraphicsAPI`
- `-Slots` [`7,5`], `-Duration` [260 s], `-ReloadEvery` [20 s], `-BeamEvery` [5 s], `-NoQuarantine`
- `-NoSoak` skips the trailing D3D12 soak; `-SoakDuration` [540 s]
- `-Python` [`python`]

The runner refuses to start while `Gothic2.exe` runs or when `<OutDir>\backup` already exists (rename the old one
first). It restores `ddraw.dll`, `ddraw.pdb`, `Gothic.ini`, `GD3D11\UserSettings.ini` and `GD3D11\shaders` and prints
`RESTORED: manifest after restore == before` or the differing files. If the game is still running at the end it does
not restore; copy the files back from `<OutDir>\backup` by hand.

Each run folder holds `driver.txt` (driver output), `soak.txt`, `Log_full.txt` (the whole game log; the game rewrites
`Log.txt` on every launch), `result.json`, `mem.csv` (private bytes / virtual size / working set every 5 s) and any
new crash dump from `GD3D11\Crashes` with the matching `ddraw.pdb`.

## Reading the results

Lifetime findings only appear as log lines, so a clean log means nothing was detected:

- error level lines (`[time] E ...`); grep for the level marker, a plain `Err` grep also matches other words
- `LifetimeCheck frame N: ...` from `-GLIFETIMECHECK`, including wrappers that hold `no vob handle` or a stale one
- `EngineLifetime: ... held vob ... after the engine destroyed it`, `retired vob wrapper ... still on`,
  `light info ... outlived its light`
- `LifetimeDebug: write-after-free` from `-GQUARANTINE`
- a D3D12 device hang (`0x887A0006`) with the DRED breadcrumb dump that follows it

The `python` exit status of a runner launched with `*>&1` is often 1 because Python writes to stderr; check the
`RESULT:` lines instead.
