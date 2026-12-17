---
name: build-time
description: Keep GD3D11's compile times down and find what makes them slow — clang -ftime-trace profiling of per-header/per-TU cost, the hub-header rules (WorldObjects.h, GothicAPI.h, BaseGraphicsEngine.h, D3D11/D3D12GraphicsEngine.h), pimpl/forward-declare/out-of-line patterns, PCH/ThinLTO/source-order build settings, and the verification matrix. Use when builds got slower, when adding members/includes/inline code to a widely included header, when adding a large .cpp, or when asked to speed up MSBuild or CMake/Clang builds.
---

# Build time

Measured 2026-09-30, 16 threads, clean builds: MSBuild `Release_NoOpt` 111 → 28 s, `Release_AVX2` (no
`/analyze`) → 40 s, Clang `Release_NoOpt_Clang` 95 → 25 s, `Release_AVX2_Clang` 148 → 39 s. Clang total
compile CPU 642 → 373 s. Almost all of it was **frontend** work (parsing + template instantiation) repeated
in every TU, so the rule is: **measure, then keep heavy things out of headers that 50–130 TUs include.**

Round 2, 2026-12-17 (MSVC `Release_AVX2`, clean, 16 threads): it had crept back to 54 s without `/analyze` and
134 s with it; now ~47.5 s / ~87 s. Of the 47.5 s, ~25 s is compiling (pch.cpp 3.3 s serial, then the vendor
batch, then the main batch, which is throughput bound) and ~20 s is the LTCG link, ~14 s of it code generation
(211 CPU-s over 74k functions, already ~15 threads wide). The biggest single win was magic_enum (section 2).

## 1. Measure first — never guess

A header is only worth touching if `cost × includers` is large. Profile with Clang (MSVC has no
equivalent per-header view); the fixes help MSBuild just as much.

```bash
# Trace build (keep it separate from the preset dirs)
cmake --preset Release_NoOpt_Clang -B out/build/trace -DCMAKE_CXX_FLAGS="-m32 -ftime-trace -ftime-trace-granularity=200"
ninja -C out/build/trace D3D11Engine
S=.claude/skills/build-time/scripts
python $S/agg.py out/build/trace 40        # per header: inclusive s, #TUs, exclusive s, top includers; templates; slowest TUs
python $S/attrib.py out/build/trace D3D11PFX_Blur WorldObjects.h   # one TU at 10 µs: which parse/instantiation inside WorldObjects.h costs what
python $S/attrib.py out/build/trace hdr:GothicAPI.h GothicAPI.h    # a TU that includes only that header
python $S/hdrcheck.py out/build/trace GothicAPI.h WorldObjects.h+BaseGraphicsEngine.h   # syntax-only time, best of 3; '+' = marginal cost
```

- Baseline for `hdrcheck.py` is the empty TU (PCH only), ~0.065 s. Current reference points:
  `WorldObjects.h` 0.23 s, `GothicAPI.h`+`BaseGraphicsEngine.h` 0.38 s, `D3D11GraphicsEngine.h` 0.44 s,
  `D3D12GraphicsEngine.h` 0.59 s. A change that moves these up needs a reason.
- `<main file>` in `attrib.py` output = end-of-TU `PerformPendingInstantiations`, i.e. function templates
  pulled in by **inline code in headers** (ctors, accessors, logging). Find the trigger with
  `python -c` over the trace JSON: the parent `InstantiateFunction` events of the hot `CheckConstraintSatisfaction`.
- **MSVC view** (what ships; costs differ from Clang's, e.g. magic_enum was 10x worse under MSVC). `cl` reads extra
  options from the `CL` and `LINK` environment variables, so no project edit is needed:
  - per-file front-end time and start/end timestamps: `CL=/Bt+` on a full `-t:Rebuild` (parse the
    `time(...c1xx.dll)=Ns < start - end >` lines; with `/analyze` each file appears twice, the second is the analysis);
  - linker phases / LTCG hot functions: `LINK=/time+` or `LINK=/d2:-cgsummary`;
  - one file's per-header, per-class and per-function front-end cost: `CL=/d1reportTime` and
    `msbuild D3D11Engine.vcxproj -t:ClCompile -p:SelectedFiles=MeshManager.cpp -p:Configuration=Release_AVX2 ...`.
    Don't use `/d1reportTime` on a full `/MP` build: the processes' output interleaves.
  Reference points (single-file `c1xx`, after round 2): a 4-line TU with `MeshManager.h` + `BaseGraphicsEngine.h`
  0.31 s of headers; a small D3D12 TU 0.57 s, of which the `D3D12GraphicsEngine` class body is 0.10 s (dozens of
  1–3 ms member container types, no single culprit).
- Wall vs. throughput: from `.ninja_log`, compare `sum(obj durations)/16` to the build's end. Equal ⇒ only less
  CPU helps; big gap ⇒ a long TU starts late (fix ordering, or split that TU).

## 2. What is expensive (and the fix)

| Pattern | Cost seen | Fix |
|---|---|---|
| `Logging::X("..{}", "literal")` / `LE(x)` passing `#x` | 15–30 ms **per distinct literal length** | Already fixed centrally: `Logging::Detail::FmtArg` maps `char[N]` → `string_view`. Don't bypass `Logging` with raw `std::format` in headers. |
| `gtl::flat_hash_map`/`std::unordered_map` **members** of a widely included class | 25–40 ms per distinct map type per TU (gtl's `std::tuple` layers) | Pimpl: `struct Lookup; std::unique_ptr<Lookup> m_Lookup;` defined in the .cpp (see `PointLightSlotSelector`, `D3D11GraphicsShader::Reflection`, `GothicAPIState`). For a public member, a named type in its own header held by `unique_ptr` (`SkeletalNodeAttachments.h`; SkeletalVobInfo was 55–90 ms per TU). |
| `std::span<T>` in class members / inline bodies | 10–40 ms per distinct `T` (MSVC STL C++23 `const_iterator` concept checks); vector→span return ~70 ms | Declarations are free; move span-returning/constructing **bodies** to the .cpp. Virtual defaults `{}` with span params → define out of line. |
| By-value subsystem members in a hub (`D3D11DeferredRenderer`, `D3D12VobArena`, `TransparencyQueue`, `BspPortalCuller`, …) | drags the whole subsystem header into every includer | `std::unique_ptr<X>` + forward declaration, construct in the .cpp ctor init list (same declaration order ⇒ same init/destroy order). |
| `__declspec(selectany)` / `inline` globals of container type in headers | ctor+dtor instantiated in every TU | `extern` in a small header (`GothicStateCache.h`), define in one .cpp. |
| Big inline ctors / thread spawning / resource creation in headers (`ThreadPool`, `RenderToTextureBuffer`, `HookExceptionFilter`) | 20–100 ms per TU | Move bodies to a .cpp; keep the declaration and default args in the header. |
| `magic_enum::enum_name(value)` / `enum_type_name` on an enum | ~0.25 s `is_reflected` + ~0.25 s `enum_name` **per enum per TU** under MSVC, scaling with the probed range (the settings windows reflected ~20 enums: 9–10 s each) | `pch.h` sets the default range to [-8, 31]. An enum with values outside it declares its own `magic_enum::customize::enum_range<E>` (shader IDs: `ShaderIDs.h`, bounded by `COUNT` and checked by static_asserts in `ShaderRegistry.cpp`; `DXGI_FORMAT`: `D3D12Texture.cpp`), otherwise those values get an empty name. |
| `std::tie` comparators, `std::chrono` math, `make_unique` default member initializers | 5–15 ms each | Plain comparisons; out-of-line bodies; initialize in the .cpp ctor. |
| Headers that are only needed for a pointer/reference/signature type | whole include chain | Forward-declare. Opaque enums need the underlying type: `enum class EWorldTransparencyVariant : uint8_t;`. Nested namespace types: `namespace MorphGpu { struct Job; }`. |

Container **types** still need the element complete only where members are used: `std::vector<Fwd>` and
`std::unique_ptr<Fwd>` members are fine if the owning class's ctor/dtor are defined in the .cpp. An inline
ctor can force the `unique_ptr` deleter to instantiate on an incomplete type — declare ctor and dtor, define
them out of line.

## 3. Hub-header rules

`WorldObjects.h` (132 TUs), `GothicGraphicsState.h` (125), `GothicAPI.h` (117), `BaseGraphicsEngine.h`
(115), `D3D11GraphicsEngine.h` (50), `D3D12Engine/D3D12GraphicsEngine.h` (36):

- No new includes unless the header itself can't compile without them. Heavy containers go in
  `GothicAPIState.h` / the class's own pimpl, not the class body.
- Split rarely used heavy types into their own header instead of growing the hub: `WorldMeshSection.h`
  (`WorldMeshSectionInfo`), `UIRenderer2DTypes.h` vs. `UIRenderer2D.h`, `GothicStateCache.h`.
- **Include-cycle trap:** the Gothic class headers (`zC*.h`, `oC*.h`) include `GothicAPI.h` for their inline
  hook code. `GothicAPI.h` must **never** include them — forward-declare (`class oCNPC;`,
  `template <class T> class zCTree;`). If `zCVob.h` suddenly reports "incomplete type GothicAPI", something put
  a `zC*` include on `GothicAPI.h`'s path. `zCObject.h`↔`zCClassDef.h` are mutually included; the forward
  declaration in `zCObject.h` keeps that working.
- Forward declarations must match the definition's key (`struct FpsLimiter;`, not `class`) or MSVC warns C4099.

## 4. Doing a header diet safely

1. Measure (section 1), pick the item with the largest `cost × TUs`.
2. Edit the header: remove includes, forward-declare, pimpl/unique_ptr, move bodies out of line.
3. Let the compiler list the fallout and fix includes in the **.cpp** that uses the type:
   `python $S/autofix.py out/build/trace 8` rebuilds with `ninja -k 0`, maps
   "incomplete/unknown type X" to the project header defining X and inserts the include (via `addinc.py`).
   It refuses to edit `zC*`/`oC*`/`GothicAPI.h` and files outside `D3D11Engine/` — fix those by hand
   (usually a forward declaration). Review every `+#include` it added: `git diff -U0 | grep '^[-+]#include'`.
4. Re-measure; revert anything that didn't pay.

Editing pitfalls: many files are CRLF, some UTF-8 with BOM — read/write with `newline=''` and keep the
file's endings. In Git Bash heredocs, `'\\'` inside Python gets mangled; use `chr(92)`. The maintainer may
be editing the same tree concurrently — make targeted edits, not whole-file rewrites from stale copies.

## 5. Build settings already in place (don't redo, don't regress)

- **PCH**: `pch.h` precompiled + force-included in both builds; third-party `include/`, `vendor/`,
  `Detours/` excluded (vcxproj `NotUsing`, CMake `SKIP_PRECOMPILE_HEADERS`). Keep `pch.h` to stable external
  headers. Clang adds `-fpch-instantiate-templates` (CMake omits it for MSVC-target clang).
- **ThinLTO** for Clang release: `GD3D11_CLANG_LTO=THIN|FULL|OFF` (full LTO = one serial 52 s link).
- **Largest sources first**: CMake sorts via `gd3d11_sort_sources_by_size_desc`; the vcxproj via
  `python tools/vcxproj_sort_sources.py` (re-run after adding/growing a big .cpp; MSBuild 29 → 25 s). Ninja 1.12
  does not reorder by logged durations, so without this `GothicAPI.cpp` (~12 s) started last.
- `/p:GD3D11_DISABLE_ANALYZE=true` skips `/analyze` (~45% of an MSVC release build); CI passes it.
- `/analyze` scope: vendored sources (the `NotUsing` items) have `EnablePREfast=false` (their batch runs alone
  before the main batch: 95.5 → 88.7 s); `/external:anglebrackets /external:W3 /analyze:external-` skips analysis of
  `<...>` headers while keeping their compiler warnings at the project level. Include new vendored sources the same way.
- `CMAKE_CONFIGURE_DEPENDS` on the vcxproj: CMake reconfigures when sources are added there.
- Did **not** help: `UseMultiToolTask` (retested 2026-12-17: pch.cpp still runs alone and the main batch has gaps,
  compile span 31 → 42 s), `/Z7` instead of `/ZI`, Ninja scheduling from its log, `LINK=/CGTHREADS:16` (link
  20 → 24 s; the default is already ~15 threads wide), turning off `/Qpar` (no change in LTCG time).
- Untried / next levers: splitting `GothicAPI.cpp` (8.8k lines), `D3D11GraphicsEngine.cpp` (10.2k) or `D3D12Scene.cpp` (6.7k) if the
  tail comes back; unity builds (risky: anonymous-namespace/static name clashes); `-fpch-codegen`;
  fewer LTCG functions (the link is ~40% of a no-`/analyze` build and scales with generated code, so template
  bloat such as `std::format` argument stores shows up there too).

## 6. Verification matrix after moving code between headers

`#ifdef`s hide code from a single configuration, so compile at least:

| Build | Why |
|---|---|
| Clang trace/`Release_NoOpt_Clang` | fast iteration, catches missing includes |
| MSBuild `Release_NoOpt` (canonical, see CLAUDE.md) | MSVC is the shipping compiler |
| MSBuild `Release_NoOpt_G1` | `BUILD_GOTHIC_1_08k` paths |
| A `PUBLIC_RELEASE` config — `Release_AVX2 /p:GD3D11_DISABLE_ANALYZE=true` or `Release_AVX2_Clang` | `hook_infunc`'s `__try`/`ExpFilter` path is compiled only there |
| MSBuild `Spacer_NET` | `BUILD_SPACER_NET` paths (`Release_NoOpt_Spacer` fails on a pre-existing `/ZI`+`/GL` clash) |

Then report before/after numbers from clean builds, not incremental ones.
