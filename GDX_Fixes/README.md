# GDX_Fixes.dll

Gothic engine fixes that don't depend on a renderer, split out of GD3D11's `ddraw.dll`. Any player can load
it: with GD3D11, with another renderer, or with the original DirectX 7 one. Every fix can be switched off.

- Games: **Gothic 2 NotR 2.6 (fix)** (`Gothic2.exe`) and **Gothic 1 1.08k** (`GothicMod.exe`), with or without
  the 4 GB patch. The game is recognized at runtime from the exe's link timestamp and image size; on any other
  exe (Spacer, G1 1.12f, unknown builds) the DLL does nothing.
- One self-contained Win32 DLL (static CRT, no redistributable needed). Hooks use its own copy of Detours.
- Log: `System\GDX_Fixes.log`, one line per fix: applied / disabled by ini / skipped (reason). Under GD3D11 the
  same lines also go to `System\Log.txt`.

## Settings: `System\GDX_Fixes.ini`

Written with the defaults on first start. `1` = on, `0` = off; a restart applies a change.

```ini
[Fixes]
ResourceCacheLock=1
SaveWriteBuffer=0
```

| Id | Games | What it does |
|---|---|---|
| `ResourceCacheLock` | G2, G1 | Resource manager: locks the class cache lists that the loader thread and the game thread both edit (corrupted lists, hangs, crashes). |
| `PurgeCachesProgress` | G2, G1 | Resource manager: `PurgeCaches` can't spin forever on a resource it can't remove (hang on texture quality changes). |
| `SaveWriteBuffer` | G2, G1 | Savegames are written from memory at close instead of thousands of small writes and seeks (~5x faster saves), also in a mod's own `saves_<name>` folder. `-GNOSAVEBUFFER` also turns it off, `-GSAVEVERIFY` checks every file. |
| `ArchiveNameLookup` | G2, G1 | The archiver of `SAVEDAT.SAV` finds the names of script variables through a hash index instead of walking 97 chains; the file stays the same byte for byte. `-GNOARCHIVENAMELOOKUP` also turns it off, `-GARCHIVENAMEVERIFY` compares every lookup. |
| `SaveObjectLookup` | G2, G1 | While saving, objects already written are looked up in a flat hash map instead of the engine's sparse array; the file stays the same. `-GNOSAVEOBJECTLOOKUP` also turns it off, `-GSAVEOBJECTVERIFY` compares every lookup. |
| `VdfReadAhead` | G2, G1 | Small VDF reads are served from a 64 KiB buffer per file (faster loading). Opening and closing files is serialized (heap corruption in Union's vdfs32g). With Union's vdfs32g, archive files are read at their own offset without any global lock, the engine's included. `-GNOVDFREADAHEAD` also turns it off, `-GVDFVERIFY` checks every read. |
| `OctreeBuild` | G2 | Ray-cast octrees compute each polygon's center once and sort polygons into all 8 children in one SIMD pass (after each world load). `-GOCTREEVERIFY` compares with the game's build. |
| `NpcCleanUpModel` | G2 | NPC disposal doesn't rebuild a shrunk NPC's model just to throw it away. |
| `ZSpyBroadcast` | G2, G1 | zSpy control messages go to the zSpy window only, not as a broadcast to every window. |
| `LowFpsNaNCheck` | G2, G1 | A NaN position no longer makes each ray walk the whole BSP tree (framerate collapse). |
| `IntegerOverflowCrash` | G2, G1 | The game timer no longer crashes with an integer overflow after long uptimes. |
| `TextureCacheState` | G2, G1 | Released tile-texture slices (fonts, UI) are marked cached-out, not cached-in. |
| `FreelookSettings` | G2, G1 | The F6 free camera no longer warps the cursor every frame while the mouse device is off. |
| `VdfsLaaMessage` | G2, G1 | No "B: VFILE:" error messages from the 4 GB patch. Skipped under Union, which fixes this itself. |
| `EnterWorldWait` | G2 | The world is shown on the first frame after entering it instead of after a 2.5 s black wait. |
| `SpawnSpread` | G2 | NPCs that come into range enter the world one per frame instead of all in one frame (a crowd cost 40-80 ms at once). After loading, a level change or a teleport everybody still enters at once. |
| `ProgressThrottle` | G2, G1 | The loading bar is redrawn every 32 vobs instead of every 8 while a world loads or saves. |
| `RemoveVobFromLeafs` | G2, G1 | Lights leave BSP leaf light lists by swap-with-last instead of shifting the rest. |
| `RayPolyIntersectionSSE` | G2, G1 | Ray/polygon collision tests on SSE2 instead of x87, same hit/miss decisions. |
| `ReleaseVobLightRefsOnce` | G2, G1 | World disposal clears the vob light cache once instead of once per vob (30-50 ms per load). |
| `FloorCeilSSE` | G2, G1 | The exe's `floor()`/`ceil()` on SSE2 instead of two x87 rounding-mode switches per call: ~137 ns -> ~5 ns, bit-exact (particles, light animation, model animation). `-GFLOORVERIFY` compares every call. |
| `UnpackQuatSSE` | G2, G1 | Off by default. Animation: packed bone rotations decoded on SSE2 (1: bit-exact, 2/fast: rsqrt, <=2e-7 error). Measured gain ~1.4 ns per call, too small to matter. `-GUNPACKQUATVERIFY` compares every call. |
| `WaypointLookup` | G2, G1 | `zCWayNet::GetWaypoint` from a hash index (gtl flat map, CIStringID key) instead of a binary search over a linked list: ~21 us -> ~0.3 us per call, exact (rebuilt after every waynet change, engine code if the list is not strictly sorted). `-GWAYPOINTVERIFY` compares every call. |
| `VobNameLookup` | G2, G1 | `oCWorld::SearchVobByName` misses answered from a hash index instead of walking all vobs: ~100-180 us -> ~1 us per call, exact (inserted/removed/renamed vobs walk until the next rebuild). `-GVOBNAMEVERIFY` compares every call. |
| `RayCacheRemove` | G2, G1 | Ray caches of collision objects leave their global list by a hash index instead of a walk over the whole list for each. `-GRAYCACHEVERIFY` compares with the walk. |
| `AniNameLookup` | G2, G1 | `zCModelPrototype::SearchAniIndex` tries the position the name had last time and proves it against the sorted array before using it. `-GANINAMEVERIFY` compares with the engine's search. |
| `VarReferenceReset` | G2, G1 | Script variables that point to a deleted item or NPC are cleared in one tight loop instead of three calls per variable. |

Values in `GDX_Fixes.ini`: `0`/`off`/`false`, `1`/`on`/`true`, and `2`/`fast` for the fixes that offer an
approximating variant (a fix without one runs `2` as `1`).

Each fix lives in `Fixes\<Id>.cpp`; its header comment says what it patches, why that is safe and why it helps.

Patches that only make sense with a replacement renderer stay in GD3D11's `ddraw.dll`: dynamic-light polygon
maps, D3D7 focus-loss handling, the texture-size-below-32 check (D3D7 wrapper caps), godmode frontier lines
(GD3D11's line drawing), the main menu's `Sleep(50)` (protects native DX7), lightmaps, the other load-time skips,
DX7 window and swapchain workarounds. The GAMESTART-sound tweak also stays there: it is a taste change
(`SetIsFixed(FALSE)` on the menu jingle), not a fix.

Checked against the exes and the ZenGin source and kept in `ddraw.dll` on purpose:

- `zCBspBase::AddVobLightToLeafs` (G2 0x00530D75/0x00530F05, G1 0x0051E425/0x0051E5B5): skips the leaf
  light-list sort and the `SetLightColorStatDirty/DynDirty` marking. ZenGin's renderer lights vobs from exactly
  that list and those flags, so vobs would not react to torches and spells without GD3D11.
- `zCBspTree::LoadBIN` (G2 0x005396C9, G1 0x00525BC4): skips copying the `BSP_LEAF_LIGHT` chunk into
  `leafList[i].lightPosition`, which ZenGin's static vob lighting reads.
- `zCActiveSnd::AutoCalcObstruction` detour: re-activates the session camera because GD3D11 switches
  `zCCamera::activeCam`; on ZenGin's renderer an extra `Activate()` mid-frame resets the view transform. Its
  "NPC sounds are never obstructed" part is a taste change, not a fix.

Candidates for later, still in `ddraw.dll`: the SSE `zCQuat`/`zMAT4` replacements (not bit-identical to x87),
the crash dump writer and the stack-reserve trim.

### Compatibility checks

- Every byte patch knows the original bytes of the unpatched exe. If another plugin (Union, SystemPack, a mod)
  changed any of them, the whole fix is skipped and logged instead of patching over foreign code.
- Every hook knows its target's original first bytes. If another hook already jumps from there, GDX_Fixes
  chains onto it with a warning; any other difference skips the fix.
- `tools/gdx_fixes_verify.py` checks every address and original byte against game exes on disk.
- `tools/vdfs_stress/run.py` runs `VdfReadAhead` on a game's real `Vdfs32g.dll` without the game: random calls compared
  with the plain DLL, several threads on the same archives, speed against one global lock. Run it for a new vdfs32g.
- `tools/gdx_fixes_overlap.py` lists the exe bytes GD3D11's `ddraw.dll` and GDX_Fixes patch or hook per game and
  fails on any shared range. Only `zCWorld::DisposeVobs` is hooked by both, on purpose: Detours chains the two.
- GD3D11's own patches are checked the same way at run time: written only over the original bytes or its own,
  logged as "already patched" when they hold the patch, skipped with a hex dump otherwise.
  One known exception: zMouseFix.dll hooks the Bink `PlayFrame` vtable slot to re-acquire the mouse and hide the
  cursor during videos; GD3D11 draws videos itself, so it overrides that slot and logs the override.
- `-GDXFIXESAUDIT` checks 20 s after start that every byte GDX wrote is still there and writes every range of the
  exe changed by anyone to `System\GDX_Fixes_audit.txt`. A second copy of the DLL (another folder) does nothing.

## Loading it

- **With GD3D11:** nothing to do. `ddraw.dll` loads `GDX_Fixes.dll` from its own folder, else from `System\`,
  before it installs its own hooks. Without the DLL GD3D11 runs on with a warning in `Log.txt`.
- **Without GD3D11 (Union / SystemPack):** put `GDX_Fixes.dll` into `System\` and add it with a `**` suffix to
  the plugin list in `System\SystemPack.ini` (not `Union.ini`):

  ```ini
  [PLUGINS]
  PluginList = gothic-jit.dll, GDX_Fixes.dll**
  ```

  Union 1.0m (`Shw32.dll`) loads list entries in three phases: `name**` in "Pre load plugins **", right after it
  reads its options and before VDFS and `Union.patch`; `name*` in "Pre load plugins *", just before
  `Union.patch`; a plain `name` in "Post load plugins", after Union's init. With `**` GDX_Fixes logs "Loaded
  ~80 ms after process start", so every patch lands long before the game runs that code. A plain name also
  works (about 2 s in, still before the game window opens), but then `Union.patch` has already written its own
  `LOW_FPS_NaN_check`, and GDX logs `LowFpsNaNCheck` as skipped. `VdfsLaaMessage` is always skipped under Union,
  which fixes that itself. The marker is a suffix: `*GDX_Fixes.dll` fails with "Plugin '*GDX_FIXES.DLL' not
  loaded ... Code: 6".
  Any other loader works too: the DLL applies the fixes in its `DllMain`.
- Don't load it from two places with two different files: the second copy finds the first one's patches and
  skips them (logged).

## C API (`GdxFixes.h`)

All `extern "C"`, `__cdecl`, exported by name:

```c
int         GdxFixes_Init(void);                       // applies the enabled fixes once; returns how many are active
int         GdxFixes_IsActive(const char* id);         // 1 if the fix with that ini id was applied
void        GdxFixes_SetLogCallback(void (*cb)(int level, const char* message)); // 0 debug .. 3 error; replays earlier lines
const char* GdxFixes_Version(void);
```

`GdxFixes_Init` is idempotent and already called from `DllMain`, so a host only needs it for the count.
