# GDX_Updater.exe

Finds and installs newer GD3D11 builds. The renderer starts it (`D3D11Engine\UpdateNotifier.cpp`); it is a separate process because
the game's DLLs can't be replaced while the game runs, and so that no network or zip code runs inside the 32-bit game.

| Command | Started | What it does |
|---|---|---|
| `check <game folder> <stable\|nightly> <VERSION_NUMBER> <BUILD_DATE>` | at every game start, only with `[General] CheckForUpdates=1`, and when the channel changes | Asks the GitHub API for the newest build of the channel (`[General] UpdateChannel`: 0 = stable, 1 = nightly). |
| `install <game folder> <process id>` | by a click in the F11 menu | Downloads the package, checks its SHA-256 against GitHub's, unpacks it, waits until no game of that folder runs, then swaps the files. |

- Only `https://github.com/kirides/GD3D11/releases/download/` is accepted as a source. The checksum comes from
  GitHub too: it finds damaged downloads, but can't tell when somebody else publishes under that account.
- Closing the game during a download is fine: the updater finishes on its own and then installs. If the game was started again by then,
  it waits for that one too (a loaded `ddraw.dll` can't be opened for writing), and the game shows that the update is on its way.
- If the updater is ended during the download, nothing has changed yet and the build is offered again. If it is ended while it swaps
  the files, the game folder holds a mix, but `GD3D11\Bin` comes last, so the old renderer offers the build again and that repairs it.
- A check that fails keeps the last result. The System tab says why and offers to check again, also when the `Update` folder can't be written
  (that comes as an exit code, see `Shared\UpdaterProtocol.h`).
- Each game folder has its own updater, so Gothic 1 and Gothic 2 can update at the same time.
- Old files are moved aside first. If any file can't be replaced, all of them are put back.
- Never touched: `UserSettings.ini`, `GDX_Fixes.ini`, `ZENResources\`. Files a newer package no longer has are left where they are.
- An older build is never offered: a nightly on the stable channel waits for the next release.
- Nightlies are ordered by the workflow run in their tag, not by date: a run that failed and was repeated is published late.
- Local builds (`17.10-dev`) and the Spacer are never updated. A build that isn't in the channel's list (other channel, branch, fork) is only offered
  one from a later day; a release is also offered a newer release from the same day.

## `System\GD3D11\Update\update.ini`

Section `[Update]`. Written by the updater: `Version`, `Page`, `Url`, `Sha256` of the channel's newest build,
`Channel`, `CheckedBy` (the renderer that asked), `CheckError` (why the last check failed), `Error` (why the installation failed)
and `Status` (`current`, `available`, `downloading`, `ready`, `installing`, `installed`, `failed`). Written by the renderer: `Skip`
(version not to offer), and `Status=current` once it has seen `installed` at the first start after an update.

`updater.log` next to it has one line per step.
