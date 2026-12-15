# GD3D11 Settings API

Read and write every renderer setting from C/C++ (exports of `ddraw.dll`) or from Daedalus (externals).
Declarations: [D3D11Engine/GdxSettings.h](../D3D11Engine/GdxSettings.h).

- **Keys** are the setting names, case-insensitive: `EnableLowClouds`, `SunLightColor.x`, `HbaoSettings.Radius`.
  List them all with `GDX_Settings_GetKeyCount` + `GDX_Settings_GetKeyNameIndexed`.
- **Types:** `1` int (bools are 0/1, enums their number), `2` float, `3` string. `GDX_Settings_GetType` returns `0` for an unknown key.
- **Results:** `0` Success, `1` UnknownKey, `2` TypeMismatch, `3` NotAvailable, `4` ReadOnly, `5` InvalidValue,
  `6` UnknownPreset, `7` InvalidHandle.
- **Presets:** `Graphics` (p0 1-6), `Shadows` (p0 1-5), `ASSAO` (p0 0-3), `WORLD:OldWorld`, `WORLD:NewWorld`,
  `WORLD:AddonWorld`, `Defaults`.

## When a write takes effect

A write from any thread is checked, queued, and applied at the start of the next frame. `Success` means
*accepted*, so reading the value back in the same frame still returns the old one.

Inside a **frame callback** a write applies at once, without locking or allocating, and can be read back immediately.

## C++

```cpp
using GetIndexFn   = DWORD( __cdecl* )( const char* );
using GetFloatIxFn = float( __cdecl* )( DWORD );
using SetFloatIxFn = DWORD( __cdecl* )( DWORD, float );
using FrameCb      = void( __cdecl* )( void* );
using RegisterFn   = DWORD( __cdecl* )( FrameCb, void* );
using UnregisterFn = DWORD( __cdecl* )( DWORD );

struct FogFade {
    GetFloatIxFn getFloat;
    SetFloatIxFn setFloat;
    DWORD density;      // key index, resolved once
    float target;
};

static void __cdecl OnFrame( void* user ) {
    auto* f = static_cast<FogFade*>( user );
    const float d = f->getFloat( f->density );
    f->setFloat( f->density, d + ( f->target - d ) * 0.02f );   // applied now
}

HMODULE gd = GetModuleHandleA( "ddraw.dll" );
auto getIndex   = (GetIndexFn)GetProcAddress( gd, "GDX_Settings_GetKeyIndex" );
auto registerCb = (RegisterFn)GetProcAddress( gd, "GDX_Settings_RegisterFrameCallback" );
auto unregister = (UnregisterFn)GetProcAddress( gd, "GDX_Settings_UnregisterFrameCallback" );
if ( !getIndex || !registerCb || !unregister ) return;   // not GD3D11, or too old

static FogFade fade{
    (GetFloatIxFn)GetProcAddress( gd, "GDX_Settings_GetFloatIndexed" ),
    (SetFloatIxFn)GetProcAddress( gd, "GDX_Settings_SetFloatIndexed" ),
    getIndex( "FogGlobalDensity" ), 0.00008f };

DWORD handle = registerCb( OnFrame, &fade );
// ... later, and always before FreeLibrary of your module:
unregister( handle );
```

## Daedalus

```c
var int GDX_FogDensityIdx;

func void GDX_InitSettings() {            // call from INIT_GLOBAL
    GDX_FogDensityIdx = GDX_Settings_GetKeyIndex("FogGlobalDensity");
};

func void GDX_MakeItFoggy() {
    var int r;
    r = GDX_Settings_SetFloatIndexed(GDX_FogDensityIdx, 0.00008);
    if (r != 0) { Print(ConcatStrings("GD3D11 settings error: ", IntToString(r))); };

    GDX_Settings_SetInt("EnableRain", 1);
    GDX_Settings_SetString("SunLightColor.x", "0.9");     // numbers may be written as text
    GDX_Settings_ApplyPreset("ASSAO", 2);

    Print(GDX_Settings_GetString("SharpeningMode"));      // any key reads as text
};
```

Daedalus has no frame callbacks; its writes are always queued.

`GDX_Settings_GetString` returns one shared string, like Gothic's own `IntToString`: two calls in one expression
(`ConcatStrings(GDX_Settings_GetString(a), GDX_Settings_GetString(b))`) both yield `b`. Store the first result in a
variable before the second call.

## Best practices

- **Resolve key indices once, at startup**, then use the `*Indexed` functions. Indices are not stable across GD3D11
  versions: never hardcode them, never keep them in a savegame. In Daedalus, resolve them again in `INIT_GLOBAL`
  (globals are saved).
- **Check the result codes.** `NotAvailable` means "no renderer yet", "needs a loaded world" or "write queue full"
  (4096 writes without a frame in between). Try again later.
- **Use a frame callback for anything that changes every frame** (fades, weather blends). Keep it short: no I/O, no
  waiting, no locks shared with other threads. It runs every frame, in menus too.
- **Don't change settings that reload shaders every frame:** presets, `EnableShadows`, `ShadowMapSize`,
  `NumShadowCascades`, `AoMode`, `AllowNormalmaps`, `textureMaxSize`, `WaterSSRQuality`, `WindQuality` and others.
  Each change rebuilds shaders or textures. Writing a key with the value it already has costs nothing, but
  `GDX_Settings_ApplyPreset` always re-applies and reloads, even with the preset that is already active.
- **Unregister before unloading your module.** `GDX_Settings_UnregisterFrameCallback` waits for a call that is
  already running, so `FreeLibrary` is safe once it returns.
- **Your changes are the player's settings.** Writes change the live settings, and the settings window saves them
  if the player presses Save. Change only what your mod needs, and restore the original values when your effect ends.
  Like an edit in the settings window, any write switches `GraphicsPreset` to Custom, and a write to `ShadowMapSize`,
  `NumShadowCascades` or `ShadowFilterMode` switches `ShadowQuality` to Custom. Don't write those two back to
  "restore" them: writing a preset key re-applies the whole preset and reloads shaders.
- **Strings:** size the buffer `GDX_Settings_GetStringLength(key) + 1`. `GetStringInto` always NUL-terminates and
  returns the number of characters written.
- **Leave debug and restart-only keys alone.** `DebugSettings.*` are developer tools, and keys such as `GraphicsAPI`,
  `UseGpuMorphFold` or `UseGpuUpload*` only take effect after a restart.
