---
name: settings
description: How GD3D11 settings work end-to-end — declaring a member in GothicRendererSettings, defaults/presets, UserSettings.ini load+save in GothicAPI.cpp, the Settings API registry (GdxSettings.cpp), and the two ImGui windows (player-facing tabs in ImGuiSettingsWindow.cpp, advanced columns in ImGuiShim.cpp). Use whenever adding, renaming, removing, persisting, or exposing a setting, or touching graphics presets, device-capability overrides, the Settings API, or the settings UI.
---

# Settings / configuration

One struct is the single source of truth: **`GothicRendererSettings`** in
[GothicGraphicsState.h](../../../D3D11Engine/GothicGraphicsState.h). Renderer code reads it live:

```cpp
auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
```

## Adding a setting — the six places

| # | Where | What |
|---|---|---|
| 1 | `GothicRendererSettings` ([GothicGraphicsState.h](../../../D3D11Engine/GothicGraphicsState.h)) | the member, next to its group, 1–2 line comment |
| 2 | `SetDefault()` (same file) | the default. Debug/FeatureSet members go in `ResetDebugSettings()` instead; D3D12-only overrides in `ApplyDx12Defaults()`; quality-tier values in the preset tables in [GothicGraphicsState.cpp](../../../D3D11Engine/GothicGraphicsState.cpp) |
| 3 | `GothicAPI::LoadMenuSettings` ([GothicAPI.cpp](../../../D3D11Engine/GothicAPI.cpp)) | read from ini, defaulting to `ds.<Member>` |
| 4 | `GothicAPI::SaveMenuSettings` (same file) | write back — **same section + key** |
| 5 | `Registry::RegisterAll` in [GdxSettings.cpp](../../../D3D11Engine/GdxSettings.cpp) | the Settings API key (see below) |
| 6 | a settings window | player-facing → [ImGuiSettingsWindow.cpp](../../../D3D11Engine/ImGuiSettingsWindow.cpp); tuning/debug/opt-in → `RenderAdvancedColumn1..4` in [ImGuiShim.cpp](../../../D3D11Engine/ImGuiShim.cpp). **Never** the classic `ImGuiShim::RenderSettingsWindow` |

Skip 3+4 only for a deliberately non-persisted runtime toggle (say so in a comment, as
`ImGuiShim::UseClassicSettingsWindow` does). Experimental features hidden from players are forced off under
`PUBLIC_RELEASE` at the end of `LoadMenuSettings` unless `AutomationInput::IsActive()` (world tessellation,
wakes): add new ones there.

## Persistence

`MENU_SETTINGS_FILE` = `system\GD3D11\UserSettings.ini` (`GothicAPI.h`), Win32 `*PrivateProfile*`.
Sections in use: `General`, `Display`, `Shadows`, `SMAA`, `HBAO`, `AO`, `SAO`, `GTAO`, `GI`, `SSGI`, `DDGI`,
`FontRendering`, `Inventory`, `Debug`, plus `Fog` / `Atmoshpere` (sic) / `Rain` / `GodRays` on the
world-scoped side.

**Two files, two scopes.** `Load/SaveMenuSettings` = the global file.
`Load/SaveRendererWorldSettings` (GothicAPI.cpp) is a
*small subset* (fog, atmosphere, rain, god rays, draw distances) written either to the global file or
to `system\GD3D11\ZENResources\[<GameName>\]<World>.INI`. Load order on world load:
global-as-world-settings → per-world INI, so **per-world wins**. Draw distances live only there —
don't also add them to `SaveMenuSettings`.

### Helpers (file-local, top of GothicAPI.cpp)

| Read | Write |
|---|---|
| `GetPrivateProfileFloatA(sec,key,dflt,ini)` | `WritePrivateProfileStringA(sec,key, float_to_string(v,2).c_str(), ini.c_str())` |
| `GetPrivateProfileBoolA(...)` | `... to_string_locale_independent( v ? TRUE : FALSE ) ...` |
| `GetPrivateProfileIntA(...)` (Win32; **clamps negatives to 0**) | `... to_string_locale_independent( v ) ...` |
| `GetPrivateProfileSignedIntA(...)` — required for any `-1 = auto` sentinel | same |
| `GetPrivateProfileArray(sec,key,ptr,n,defaults,ini)` | `WritePrivateProfileArray(...)` |
| `GetPrivateProfileRGB(sec,key,float3&,ini)` (0-255 triplet) | `WritePrivateProfileRGB(...)` |
| `GetPrivateProfileStringA(sec,key,dflt,ini)` | `WritePrivateProfileStringA(...)` |

### Rules that bite

1. **Never `std::to_string` / `atof` here.** A German locale writes `0,5` and the value round-trips to
   garbage. Use `to_string_locale_independent` / `float_to_string( v, precision )`; readers use
   `std::from_chars`.
2. **Default from `ds`, not a literal.** `LoadMenuSettings` builds
   `GothicRendererSettings defaultRendererSettings{}; defaultRendererSettings.SetDefault();` — pass
   `ds.<Member>` so the ini default and `SetDefault()` cannot drift. (Some older lines still hardcode;
   don't copy them.)
3. **The ini is hand-editable — clamp everything.** `std::clamp` enums into range, power-of-two-snap
   counts, and pin values a driver can be crashed by (see `PausedFpsLimit`, `MSAASamples`,
   `ResolutionScalePercent`).
4. **Enums** persist as `int`: cast on the way out, `static_cast` + clamp on the way back.
5. **Renaming a key is a compat break.** Follow the existing migration shape: read the legacy key as
   the default for the new one (`HBAO/Enabled` → `AO/Mode`, `WaterSSR` → `WaterSSRQuality`,
   `EnableDriverExtensions` → `EnableDriverExtensionsOverride`).
6. **`GothicRendererSettings` must stay trivially copyable and `memcmp`-able** — no `std::string`,
   `std::vector`, or owning pointers. `ImGuiShim::BuildFrameUI` copies the whole struct every frame
   and `memcmp`s it to detect edits.

## Settings API (GdxSettings)

`ddraw.dll` exports and Daedalus externals read and write every registered setting by name
([docs/SETTINGS_API.md](../../../docs/SETTINGS_API.md)). Keys are the member paths, registered in
`Registry::RegisterAll` with `GDX_BOOL( m )`, `GDX_INT( m ).Range( lo, hi )`, `GDX_ENUM( m, lo, hi )`,
`GDX_FLOAT( m ).Range(...)`, `GDX_FLOAT3`, `GDX_CHARS`, `GDX_OVERRIDE( m )` (feature overrides). Chain `.Reload( cat )`
when a change needs a shader reload, `.ReadOnly()` / `.RequiresWorld()` where they apply. Writes are queued and
applied at the next frame start (directly inside a frame callback), then go through `FixupSettings`.

## Presets and capability overrides

- `ApplyGraphicsPreset()` / `ApplyShadowPreset()` → `ApplyGraphicsPresets` / `ApplyShadowPresets` in
  [GothicGraphicsState.cpp](../../../D3D11Engine/GothicGraphicsState.cpp). A preset writes a fixed set of
  members, so **adding a quality-relevant setting means adding it to every tier** — otherwise it
  silently keeps its `SetDefault()` value in all presets.
- Editing any preset-driven value by hand flips `GraphicsPreset` / `ShadowQuality` to
  `GRAPHICS_CUSTOM`, done centrally by the `memcmp` block in `ImGuiShim::BuildFrameUI`. Widening the "makes shadows Custom" set means
  extending that comparison.
- **Device-driven settings are a tri-state.** `E_FeatureOverride` = `FEATURE_AUTO(-1)` /
  `FORCE_OFF(0)` / `FORCE_ON(1)`. **Persist only the `*Override`**; the effective `bool` beside it is
  recomputed by `ApplyDeviceCapabilities( caps )` at device init, on the reset button, and whenever the
  combo changes. Renderer code reads the plain bool, never the override — except
  `WantsDriverExtensions()`, which has to answer before the device exists.
- **Device- or vendor-specific defaults that must reach existing inis are migrations**, not one-off flags.
  `[General] SettingsVersion` records the last step run; append a numbered step to `kSettingsMigrations` in
  `GothicGraphicsState.cpp` (never renumber). `MigrateSettings()` runs pending steps at the end of device init
  (both backends, writing what they changed to the ini at once) and on the reset buttons; a `modernOnly` step stops a
  D3D11 run so it still applies after a switch.

## The two UIs

F11 = `UI_OpenSettings` (player window), Ctrl+F11 = `UI_ToggleAdvancedSettings` (advanced columns), both via
`BaseGraphicsEngine::OnUIEvent`. `ImGuiSettings::FixupSettings( settings )` runs first in both and
resolves illegal combinations (TAA+FSR, MSAA+temporal AA, MSAA outside Forward+ on D3D11). Put any new mutual
exclusion **there**, not in one window.

### Player-facing — [ImGuiSettingsWindow.cpp](../../../D3D11Engine/ImGuiSettingsWindow.cpp)

Tabs: Display / Graphics / Effects / World / System, plus `RenderHeader` (preset combo + Save).
High-level feature and quality knobs only; raw tuning numbers belong in the advanced window.
Row helpers (anonymous namespace, top of file) — use them, don't call ImGui directly:

```cpp
ComboRow( "Shadow Quality", "##ShadowQuality", shadowQualities, &settings.ShadowQuality,
    "tooltip", [&] { settings.ApplyShadowPreset(); shadersToReload |= ShaderCategory::LightsAndShadows; } );
CheckRow( "Shadows", &settings.EnableShadows, nullptr, "Shadows" );  // 4th arg = preview image name
SliderFloatRow( "Shadow Strength", "##ShadowStrength", &settings.ShadowStrength, 0.0f, 1.0f );
SliderIntRow( ... );
DistanceRow( ... );   // edits meters, stores Gothic units (x100)
```

- A label ending in ` [*]` marks a restart-only setting (explain it in the tooltip: "[*] Applies after a restart.").
- Options come from `ListItem<T>` arrays ([ImGuiWidgets.h](../../../D3D11Engine/ImGuiWidgets.h)):
  `{ label, value, tooltip, previewName }`.
- **Preview images are free for enum-valued settings** — `ImPreview::NameOf` derives
  `<EnumType>_<Member>`, so dropping `System\GD3D11\Previews\E_WaterSSRQuality_WATER_SSR_HIGH.jpg`
  next to the mod is all it takes ([ImGuiPreviewImages.h](../../../D3D11Engine/ImGuiPreviewImages.h)).
  Checkboxes use a `<name>_On` / `<name>_Off` pair.
- **Shader reloads: OR into the `shadersToReload` parameter**, don't call `ReloadShaders` inline —
  `RenderWindow` issues one reload after the tabs. Use `ReloadD3D11Shaders( cat )` when only the
  D3D11 runtime-compiled shaders care.
- **Backend check is `IsD3D12()` → `Engine::IsModernBackend()`** (true on D3D12 *and* Vulkan, the same renderer), never `settings.GraphicsAPI`
  (that is the *requested* API; a failed init falls back to D3D11 without a restart).
- For a setting the other backend lacks: hide or disable the row but **do not write the value back** —
  a stored HBAO+ choice must survive a round trip through D3D12 (see the `aoModesNoHbao` comment).

### Advanced — `RenderAdvancedColumn1..4` in [ImGuiShim.cpp](../../../D3D11Engine/ImGuiShim.cpp)

Four `ImGui::Begin` columns laid out across the screen by `RenderAdvancedSettingsWindow`
(Col1 Sky/GodRays/DoF, Col2 "General" with the tabs TAA Debug / Shadows / Culling / Featureset, Col3 frame
statistics, Col4 the rest). Opt-in renderer features and debug views go in a Col2 tab. Raw `ImGui::Checkbox / SliderFloat / DragFloat` straight onto
`settings.<Member>`, `ImGui::SetItemTooltip` right after the widget, `ImGui::SeparatorText` for
groups, `BeginDisabled( !master )` for dependents. Reload shaders inline here.
Use `FeatureOverrideRow(...)` (file-local in ImGuiShim.cpp) for every
`E_FeatureOverride` — it renders Auto / Force Off / Force On and re-resolves capabilities on change.

### Tooltip conventions

State the cost or consequence, and **say when a change is not live**: "Takes effect after a restart"
(`UseGpuMorphFold`), "Takes effect on the next world load" (`EnableMeshOptimization`), "Changing this
reloads shaders", "D3D12/Vulkan only".

## Saving from the UI

```cpp
Engine::GraphicsEngine->OnUIEvent( BaseGraphicsEngine::UI_ClosedSettings );
if ( saveForWorld ) Engine::GAPI->SaveRendererWorldSettings( settings );          // per-world INI
else                Engine::GAPI->SaveRendererWorldSettings( settings, MENU_SETTINGS_FILE );
Engine::GAPI->SaveMenuSettings( MENU_SETTINGS_FILE );
```

`saveForWorld` = CTRL held **or** a world INI already exists, and a world is loaded
(`GothicAPI::GetLoadedWorldSettingsPath`).
