# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

GD3D11 is a rendering mod for **Gothic** and **Gothic II** (2002-era games). It ships as a `ddraw.dll`
that impersonates Windows' DirectDraw, then uses hooking + in-memory assembler patches to replace
Gothic's internal ZENGIN renderer with a modern GPU-driven one. The DLL is loaded into the game's
32-bit process; there is no standalone executable and no separate "engine" — the mod *is* a wrapper
that intercepts the old game's draw calls and re-renders the scene on a modern graphics API.

- **Target process is 32-bit (Win32) only.** Address space is scarce and a recurring source of
  bugs/crashes. This constraint shapes most memory decisions — see *Performance constraints* below.
- Supported games: Gothic 1 1.08k and Gothic 2 NotR 2.6; the DLL auto-detects which one at runtime.
- **D3D11** is the default, battle-tested backend. A second, GPU-driven renderer runs on **D3D12** or
  **Vulkan 1.3** through one RHI (see *Graphics backends*).

## Skills

Project skills in `.claude/skills/` hold the detail; read the matching one before working in its area:

| Skill | When |
|---|---|
| `d3d12-renderer` | anything in `D3D12Engine/`, `VulkanEngine/`, `RHI/` or `Shaders/D3D12/` |
| `settings` | adding/renaming/exposing a setting, presets, the settings UIs, the Settings API |
| `logging` | adding or reviewing log lines, reading Log.txt |
| `game-automation` | running the real game: screenshots, A/B of a setting, GPU timers, picking |
| `build-time` | builds got slower, or you are growing a widely included header |

## Building

There is no unit test suite and no lint step. The first check for every change is a **compile + link**;
the `game-automation` skill can then run the real game in the background for a runtime check.

Canonical fast compile-check (produces `D3D11Engine/Release_NoOpt/ddraw.dll`):

```bash
MSBUILD="/c/Program Files/Microsoft Visual Studio/18/Community/MSBuild/Current/Bin/MSBuild.exe"
"$MSBUILD" D3D11Engine/D3D11Engine.vcxproj //p:Configuration=Release_NoOpt //p:Platform=Win32 //m //verbosity:minimal
```

Toolchain: VS 2026 (VS 18 Community), MSVC v145, Windows SDK 10.0.26100, `stdcpp23`, x86/Win32 only.

- **Requires [vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set.** The `.vcxproj` and the CMake
  presets both read `vcpkg.json` (manifest mode, `x86-windows-static-md`). Without `VCPKG_ROOT` the build fails at
  configure/import time, not with a missing-header error.
- **The `.vcxproj` is the canonical build.** CMake/Clang presets exist (`Release_NoOpt_Clang`, ...) and are used for
  build-time profiling (`build-time` skill), not as the compile-check.
- **The IDE clang/clangd language server is misconfigured** (wrong target/stdlib, can't find Tracy, can't parse
  C++23 / `std::span`). Ignore its diagnostics and trust MSBuild.
- The post-build step copies `ddraw.dll`/`.pdb` and `Shaders\` to `$(G2_SYSTEM_PATH)` (G1 configs: `G1_SYSTEM_PATH`).
  Without that variable only the final Xcopy fails; MSBuild compiled the DLL fine. Building `Release_NoOpt` therefore
  also **deploys into the game folder** that the automation runs from.
- Configs (`.sln`): `Release_AVX2` / `Release_G1_AVX2` (shipping G2/G1), `Release` / `Release_G1` (SSE2),
  `Release_NoOpt` / `Release_NoOpt_G1` (dev: optimization off so the VS debugger works; there is no true debug build,
  debug/release CRTs can't be mixed), `Spacer_NET` (world editor). `PUBLIC_RELEASE` is defined in the shipping configs.
- `/p:GD3D11_DISABLE_ANALYZE=true` skips `/analyze` (roughly halves a release build; CI passes it).

## Architecture

**Interception layer (`D3D7/`, ZENGIN hooks).** Gothic calls into what it thinks is DirectDraw/D3D7.
`D3D7/MyDirectDraw*` and `MyDirect3DDevice7` implement those COM interfaces and translate the old
fixed-function draw stream (2D UI, sky, HUD) into modern draw calls. Separately, ZENGIN internals are
hooked so the mod takes over world/VOB/skeletal rendering wholesale — e.g. the `zCBspNodeRender` hook
(`OnStartWorldRendering`) replaces Gothic's entire BSP-tree traversal; the engine culls and draws the
scene itself instead of following Gothic's per-node calls.

**Global objects (`Engine::`, in [Engine.h](D3D11Engine/Engine.h)).** `Engine::GraphicsEngine` (the active backend,
a `BaseGraphicsEngine*`), `Engine::GAPI` (`GothicAPI` — the scene/state model + Gothic-side glue),
`Engine::ImGuiHandle`, and two `ThreadPool`s (`RenderingThreadPool`, `WorkerThreadPool`).
`Engine::CreateGraphicsEngine()` picks and instantiates the backend.

**Test automation (`GothicAutomation/`).** A renderer-independent DLL that drives the game under `-GAUTOMATION`, also with
the original DirectX 7 renderer; other DLLs register step callbacks. `AutomationInput.cpp` is GD3D11's client.

**Backend abstraction.** `BaseGraphicsEngine` ([BaseGraphicsEngine.h](D3D11Engine/BaseGraphicsEngine.h)) is the
neutral interface every renderer implements. Scene code (`GothicAPI`, the D3D7 wrappers, editor primitives) stays
backend-agnostic by routing through `BaseGraphicsEngine` virtuals, the abstract resource bases `GfxVertexBuffer` /
`GfxTexture` (backends downcast with `D3D11Texture::From(...)` etc. at the native-bind sites), and `ShaderRegistry`
(backend-neutral shader declaration table + hashing). `Gfx*` flag enums are deliberately not D3D11/DXGI values
(except `ETextureFormat`, which *is* DXGI); each backend translates them.

**D3D11 backend (`D3D11*.cpp/.h`).** Deferred shading or Forward+, cascaded shadow maps, HBAO+/ASSAO, water
refraction, atmospheric scattering, TAA/FSR, compute post-FX, instanced VOB/vegetation, Direct2D UI. It is the
behavioural reference: when a D3D12 feature exists in D3D11, the D3D11 method of the same name is the spec.

**D3D12/Vulkan renderer (`D3D12Engine/`, class `D3D12GraphicsEngine`).** Forward+ shading on a GPU-driven scene:
mesh/VOB arenas, GPU culling with Hi-Z, `ExecuteIndirect` world/VOB/skeletal streams, bindless (SM 6.6 heap)
materials, a visibility buffer (picking, normals/velocity rebuild, optional compute-classified resolve), CSM + point
shadows, SSGI/DDGI, ray-traced shadows, FSR 1/2/3, plus extras D3D11 does not have (water wakes, tessellated
snow prints). It talks only to the **RHI** (`RHI/Rhi.h`, `RHI/RhiCmdList.h`): D3D12-shaped vocabulary,
refcounted `Rhi::` objects, `D3D12CmdList` = `Rhi::CmdList` (redundant-state filter). Implementations:
`D3D12Engine/D3D12Rhi.*` (thin forwarders, `D3D12Rhi::Native*()` escape hatches) and `VulkanEngine/VulkanRhi*.cpp`
(translation, `VulkanRhi::*` escape hatches). A native call needs a backend check. Details: `d3d12-renderer` skill.

**HLSL.** D3D11 shaders are `Shaders/*.hlsl`, compiled at runtime with FXC (`D3DCompileFromFile`, SM 5.x; D3D11
can't consume SM6). D3D12/Vulkan shaders are `Shaders/D3D12/*.hlsl` (+ `include/`), compiled at runtime with the
DXC COM API to DXIL SM 6.6+ or SPIR-V, so both keep live reload (NUMPAD0, or the automation `reload` step).
`Shaders/include/` holds renderer-neutral HLSL that both compilers build (snow surface/light `SnowSurface.hlsl`,
footprint compute `SnowTracksCore.hlsl`, snow-geometry field and grid `SnowField.hlsl`, `ParticleWeather.hlsl`,
`MaterialLayerBlend.hlsl`, `FogZones.hlsl`, `RainWetnessSample.h`): a feature in both renderers keeps its math there
and each renderer only wraps its own resources around it. The same goes for the host side
(`SnowTracks`/`SnowTrackMap`, `ParticleWeather.h`, `FogZones::FillConstants`): plan once, record per backend.
`dxcompiler.dll` + `dxil.dll` must sit beside the mod; CI's packaging step fetches DXC 1.10.2611.19 from NuGet.

## Graphics backends

- Player selects the API in `UserSettings.ini` (`[Display] GraphicsAPI=D3D11|D3D12|Vulkan`) or with
  `-GD3D11`/`-GD3D12`/`-GVULKAN`; the settings window can switch it (restart required).
- D3D12 is **additive, not a migration**: D3D11 stays the default and is never deprecated. `d3d12.dll`/`dxgi.dll`/
  `vulkan-1.dll` are loaded dynamically (no import-lib link), so the D3D11 path keeps its Windows 7 floor. Any D3D12
  or Vulkan init failure falls back cleanly to `new D3D11GraphicsEngine`; a failed Vulkan `InitScene()` keeps menus/UI only.
- **Vulkan** is `new D3D12GraphicsEngine( Rhi::Backend::Vulkan )`: same renderer, same HLSL, volk + VMA. Root
  constants map to push constants at fixed offsets declared in `Shaders/D3D12/include/PushLayout.hlsli` +
  `RootLayout_*.hlsli` (must match `D3D12RootLayout` on the C++ side; `VulkanSpirvReflect.h` only reads SPIR-V).
  Indirect draws use draw-only command signatures (per-draw data in a command stream, the DECIDED note in
  `Shaders/D3D12/include/WorldCmdStream.hlsl`): native `vkCmdDrawIndexed*Indirect*`; the Vulkan RHI rejects any
  other signature. Vulkan 1.3 plus push descriptors and the zero vertex-attribute divisor (both as extensions, never 1.4 core) is the
  floor. Native descriptor heaps
  (`VK_EXT_descriptor_heap`) are opt-in with `-VKDESCHEAP` (slower on RDNA3). Validation is on in dev builds when
  a 32-bit layer is registered (`-VKVALIDATION`/`-VKNOVALIDATION`); messages go to Log.txt. Never read host-visible
  memory on the CPU unless it is cached (ReBAR/write-combined reads crawl).
- Offline shader checks: `tools/validate_spirv.py` (spirv-val, then spirv-cross reflection against the Vulkan binding lowering), `tools/dxil_identity.py` (DXIL byte-identity vs a baseline),
  `tools/check_vk_bindings.py`.
- PCH: `pch.h` is force-included (`/FI`) and precompiled for every project `.cpp`, so new files need only a plain
  `<ClCompile>` + `.filters` entry (`python tools/vcxproj_add.py --filter "Engine\Vulkan" <files>`). Third-party
  sources (`include/`, `vendor/`, `Detours/`) are `NotUsing`. Keep `pch.h` to stable external headers. After adding
  or growing a large `.cpp`, run `python tools/vcxproj_sort_sources.py` (largest first for `/MP`).
- Hub headers (`WorldObjects.h`, `GothicGraphicsState.h`, `GothicAPI.h`, `BaseGraphicsEngine.h`,
  `D3D11GraphicsEngine.h`, `D3D12GraphicsEngine.h`) reach 36–130 TUs each: forward-declare, hold subsystems via
  `std::unique_ptr`, keep bodies in the `.cpp`. `GothicAPI.h` must never include the `zC*`/`oC*` headers (they include
  it). See the `build-time` skill.
- Frame hooks: `OnBeginFrame` = Gothic BeginScene, `OnEndFrame` = EndScene (both every frame, menu and in-game).
  Camera uses **reversed-Z** (D32_FLOAT, clear 0.0, GREATER_EQUAL); world/VOB geometry is packed 36-byte
  `ExVertexStructGPU`.

## Performance constraints (READ FIRST)

**Minimize per-frame (re-)allocations. This is the standing rule of the project**, driven by the
32-bit address space limit — hundreds of small buffers each reserve a large VA slab and exhaust the
process. When you write per-frame or per-draw code:

- **D3D11 constant buffers:** per-draw/per-object CBs go through the per-frame ring
  (`DynamicConstantBufferPool`): `AllocateDynamicCB(data,size)` + `BindDynamicCBTo{Vertex,Pixel,Geometry}Shader(slot,
  alloc)`. Never create individually owned `ID3D11Buffer` CBs for per-frame data. Offsets are 256-byte aligned. First
  Map of a frame = `WRITE_DISCARD`, all others = `WRITE_NO_OVERWRITE`; keep Update→Bind close, within one frame.
- **D3D12/Vulkan dynamic data** comes from the per-frame `UploadRing`s (UI, lines, FX, instances, skeletal,
  particles, decals). They grow on demand and shrink after a quiet window; never `CreateCommittedResource` or
  `new` on the frame path. Static data lives in DEFAULT heaps and is uploaded through the staging pool.
- **Indirect draws (settled, measured):** command signatures carry draw arguments only; the command index goes in
  `StartInstanceLocation` and the command buffer is bound as a per-instance vertex stream with the bindless
  material indices. No per-draw root constants. Bigger payloads = one index into a frame-wide buffer. See the
  DECIDED note in `Shaders/D3D12/include/WorldCmdStream.hlsl`.
- **Do not reorder alpha-blended decals** (painter's order); batch only *consecutive* same-material runs.
  Exception: `UIRenderer2D` may merge a 2D UI primitive into an earlier batch when its screen rect overlaps
  nothing drawn in between.
- Prefer reusing an existing shader/input layout by synthesizing a dummy attribute over authoring a new one, when
  the pixel shader doesn't read the dropped attribute.

If you introduce an allocation on the frame path, justify why it can't be pooled, and log any silent
cap (top-N, overflow drop) rather than truncating quietly.

## Conventions

- Match the surrounding code's style, naming, and comment density: `ComPtr`, `XRESULT`/`XLE(...)` error handling,
  Tracy `ZoneScoped`, `Logging::` for new log lines (`logging` skill).
- **Keep comments short: one or two lines, never more.** Say what the code does or why it is the way it
  is, and stop — don't restate the code, don't narrate the reasoning that led to it, and don't recap the
  bug that motivated it. That history belongs in the commit message, not in the file. This applies to
  new comments *and* to existing over-long ones you touch.
- New settings: player-facing ones in `ImGuiSettingsWindow.cpp`, tuning/debug/opt-in ones in the advanced window
  (`RenderAdvancedColumn*` in `ImGuiShim.cpp`, Ctrl+F11). Never in the classic `ImGuiShim::RenderSettingsWindow`.
- Experimental features that are not ready for players (world/water tessellation, water wakes) are forced off under
  `PUBLIC_RELEASE` in `LoadMenuSettings` unless `AutomationInput::IsActive()`; follow that pattern for new ones.
  The snow settings are player settings: off by default, saved like any other.
- Never keep a raw `zC*`/`oC*` pointer or a GothicAPI wrapper pointer (`VobInfo*`, `MeshInfo*`, ...) across frames:
  wrappers are freed on every world load. Keep an `EngineLifetime::Handle` or a `VobWrapperRef` / `WorldMeshRef`
  (`WrapperRef.h`); `tools/check_engine_pointers.py` (CI) fails on new raw ones.
- `#ifndef BUILD_SPACER` guards code that must not run in the Spacer (world editor) build.
- Use `#if DEBUG_D3D11` instead of `#if _DEBUG`; `_DEBUG` is never defined.
- Some world-load paths (`LoadWorldMeshFromFile`, `CreatezCPolygonsForSections`) are dead code — keep them
  compiling but don't invest in their fidelity.
- Many sources are CRLF, some UTF-8 with BOM: keep each file's line endings and encoding when editing.
- Commits: one fix or feature per commit, merged into master fast-forward.
