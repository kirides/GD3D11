---
name: logging
description: How to log in GD3D11 — the async std::format Logging:: API (Inf/Wrn/Err/Dbg), the legacy LogInfo() streams, and the LightingLog resource-audit wrappers. Use whenever adding, changing, or reviewing a log line, diagnosing something via Log.txt, or wrapping a creation/per-frame check in a report helper.
---

# Logging

Two systems coexist. **Write new code against `Logging::`.** Leave existing `LogInfo()` lines alone —
there is no migration in flight.

| API | File | Use for |
|---|---|---|
| `Logging::{Dbg,Inf,Wrn,Err}` | [Logging.h](../../../D3D11Engine/Logging.h) | all new code |
| `LightingLog::{Check,CheckQuiet,Require,RequireOnce,CheckOnce,Degraded}` | [LightingResourceLog.h](../../../D3D11Engine/LightingResourceLog.h) | D3D11 lighting/shadow resource creation + per-frame null checks |
| `LogInfo()/LogWarn()/LogError()` + `<<` | [Logger.h](../../../D3D11Engine/Logger.h) | legacy only; don't add new ones |

Everything lands in `Log.txt` in the game's `System\` folder (truncated at launch). Both systems share the one file
(`Logging.cpp` reuses `LOGFILE` when `Log::Clear()` already set it).

## Logging::

```cpp
#include "Logging.h"
Logging::Inf( "CSM: {} cascades ready at {}x{} ({} MB)", m_numCascades, m_size, m_size, mb );
Logging::Wrn( "D3D12Device::Init: failed to create the direct command queue (0x{:08X}).",
    static_cast<uint32_t>( hr ) );
Logging::Err( "D3D12GraphicsEngine::Init: failed to create the VOB pipeline." );
Logging::Dbg( "D3D12: adapter {} ({}) rated 0x{:X}.", i, DescriptionToNarrow( desc ), score );
```

- Async: the call formats into a 1 KB stack buffer and memcpys into a double-buffered queue; a
  detached worker writes it out every second or at 64 KB. **Cheap enough for init/rare paths, still
  not free — never per-draw or per-frame-per-object.**
- Level filter is checked *before* formatting (`Detail::MinLevel`). Default: `Info` under
  `PUBLIC_RELEASE`, `Debug` otherwise. `Logging::SetMinLevel()` exists but nothing calls it today.
- **Warn and Error auto-append `  (file:line)`.** Info and Debug don't — so an Info line must name
  its own subsystem, e.g. `"ShadowAtlas: ..."`, `"D3D12: ..."`.
- `Logging::WrnAt( where, fmt, args... )` takes an explicit `std::source_location` — for shared helpers
  that take `std::source_location where = std::source_location::current()` so the warning names their
  caller (see `ConstantBufferPool::Allocate`).

### Rules that bite

1. **The format string must be a compile-time constant.** `FormatSite`'s ctor is `consteval`; a
   runtime `std::string`/`std::string_view` as the *first* argument will not compile. Pass the
   runtime text as an argument (`"{}"`, s) instead.
2. **Cast `HRESULT` to `uint32_t`** before `{:08X}` — it is signed `long` and formats as a negative
   otherwise. Codebase convention is `0x{:08X}`.
3. **No wide strings.** `std::format` won't mix `char`/`wchar_t`. Narrow to UTF-8 first
   (`WideCharToMultiByte( CP_UTF8, ... )`, as `D3D12ShaderBackend.cpp` does).
4. `Logging::Shutdown()` is the final drain, called from `Engine.cpp` on teardown. It try_locks
   everything because it runs under the loader lock — never add a join or a blocking wait there.
5. Loops that would emit thousands of lines: log **one summary** after the loop
   (`"...: {} slot DSVs + {} face DSVs."`), not a line per iteration.

## LightingLog:: (D3D11 lighting/shadow resources)

Creation-time audit trail so a missing view is *named* in Log.txt instead of silently shading black.

```cpp
if ( !LightingLog::Check( hr, m_texture.Get(), std::format( "CSM atlas ({}x{})", size, size ) ) )
    return XR_FAILED;                      // logs both success (Info) and failure (Error)

LightingLog::CheckQuiet( hr, dsv.Get(), std::format( "cube DSV {}", i ) );   // silent on success
LightingLog::Require( pooledBuffer, "Forward+ light buffer" );               // null check, silent OK

static bool s_reported = false;                                             // per-frame call sites:
LightingLog::RequireOnce( srv, s_reported, "rain shadow SRV" );              // reports once, re-arms
LightingLog::CheckOnce( hr, srv, s_reported, "rain shadowmap" );

LightingLog::Degraded( "HBAO+ context", "ambient occlusion falls back to SAO" ); // optional resource
```

Pick by call frequency: **once at init** → `Check`; **once per slot in a loop** → `CheckQuiet` +
one `Logging::Inf` summary; **every frame** → `RequireOnce`/`CheckOnce` with a call-site `static bool`.

## Legacy LogInfo()

`LogInfo() << "Loaded: " << name;` — synchronous, opens/fopen-appends/closes `Log.txt` per line, holds
a global mutex. `LogInfoBox()/LogWarnBox()/LogErrorBox()` also pop a MessageBox. `LogWarn`/`LogError`
prefix file/line/`__FUNCSIG__`. Also `XLE(x)` / `LE(x)` / `LE_R` / `LE_RV` / `LE_RB` in
[Logger.h](../../../D3D11Engine/Logger.h) for `XRESULT`/`HRESULT` check-and-log-and-return.

Don't bulk-convert these; convert one only when you are already rewriting the surrounding code.

## Unrelated knob

`RendererSettings.EnableDebugLog` is **not** a log level — it gates extra shader-compile/GPU-debug
output at its own call sites. See the [settings](../settings/SKILL.md) skill.
