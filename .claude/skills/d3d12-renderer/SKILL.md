---
name: d3d12-renderer
description: How the D3D12/Vulkan renderer (D3D12GraphicsEngine over the RHI) is built and what rules it follows — RHI-only code, root layouts shared with Vulkan push constants, runtime DXC shaders, GPU-driven indirect draws, bindless materials, visibility buffer, upload rings, debug switches. Use whenever adding, porting, refactoring, or reviewing anything in D3D12Engine/, VulkanEngine/, RHI/ or Shaders/D3D12/.
---

# D3D12/Vulkan renderer

Read [CLAUDE.md](../../../CLAUDE.md) first (build, 32-bit constraints, allocation rule). This skill is the
D3D12/Vulkan detail.

## Doctrine

1. **Additive, never regress D3D11.** D3D11 stays the default and the fallback. A D3D12/Vulkan init failure must
   cleanly fall back to `new D3D11GraphicsEngine`. Shared code (`GothicAPI`, `ShaderRegistry`, `Shaders/*.hlsl`,
   `WorldObjects`) changes must stay backend-neutral; re-check D3D11 compiles.
2. **D3D11 is the behavioural spec.** For a feature D3D11 has, mirror the equally named D3D11 method's state, math
   and order. When a value looks arbitrary (alpha ref, blend, cull), it almost always matches D3D11 — check first.
   Structure may differ: D3D12 is Forward+ on a GPU-driven scene, there is no D3D11-style deferred G-buffer.
3. **One renderer, two APIs.** Renderer code uses only `Rhi::` objects and `D3D12CmdList` (`RHI/Rhi.h`,
   `RHI/RhiCmdList.h`). Native calls (`D3D12Rhi::Native*()`, `VulkanRhi::*`) are for third-party glue (FFX, ImGui,
   DRED) and need a backend check (`m_Api == Rhi::Backend::Vulkan`). Every change must work on both; test both.
4. **Offload the single-threaded engine.** Prefer GPU-driven paths that cut per-draw CPU cost, but land them as an
   optimisation of a working path, not as a prerequisite.

## Where things live

| Area | Files |
|---|---|
| Device, frame loop, present, upload rings | `D3D12GraphicsEngine.{h,cpp}`, `D3D12Device.*` |
| Scene passes (world/VOB/skeletal/water/particles/decals/sky/shadows/light cull) | `D3D12Scene.cpp` |
| PSOs + root signatures | `D3D12PipelineState.*`, `D3D12RootLayout.*` (builder + shader-reflection validator) |
| Shader compile/cache | `D3D12ShaderBackend.*` → `system\GD3D11\cache\` (hash covers the source and every include) |
| GPU scene, culling, indirect streams | `D3D12GpuScene.*`, `D3D12GpuWorld.*`, `D3D12Cull.cpp`, `D3D12MeshArena.*`, `D3D12VobArena.*`, `D3D12GeometryStreams.*` |
| Visibility buffer | `D3D12VisGBuffer.*` (prepass + normals/velocity CS), `D3D12VisResolve.*`, `D3D12VisPick.*`, `D3D12VisOutline.*` |
| Lighting/shadows/GI | `D3D12ShadowMap.*`, `D3D12PointShadows.*`, `D3D12RayTracing.*`, `D3D12SSGI.cpp`, `D3D12DDGI.cpp`, `D3D12AO.cpp`, `D3D12GTAO.cpp` |
| Post | `D3D12PostFX.cpp`, `D3D12Taa.cpp`, `D3D12Fsr.cpp` (FSR 1/2/3, D3D12 and Vulkan), `D3D12DoF.cpp` |
| Textures | `D3D12Texture.*`, `D3D12TexturePool.*`, `D3D12TilePool.*`, `D3D12MipFeedback.*`; .ZTX via DirectStorage: `D3D12DirectStorage.*` (batched; `GfxTexture::AsyncState` gates binding), format see `docs/TEXTURE_ZSTD.md` |
| Vulkan RHI | `VulkanEngine/VulkanRhi*.cpp` (`VulkanRhiPipeline.cpp` builds pipeline layouts), `VulkanSpirvReflect.h` (read-only) |
| Shaders | `Shaders/D3D12/*.hlsl`, shared includes in `Shaders/D3D12/include/` |

`D3D12GraphicsEngine.cpp` and `D3D12Scene.cpp` are already large: put a new subsystem in its own file pair and let
the engine call into it.

## Shaders and root layouts

- Shaders compile **at runtime** with the DXC COM API (SM 6.6 DXIL, or SPIR-V for Vulkan), so `.hlsl` edits reload
  live (NUMPAD0). For quick experiments edit the deployed copies in `System\GD3D11\Shaders\D3D12`; the next build's
  post-step overwrites them.
- Bindless: `ResourceDescriptorHeap[index]` with `NonUniformResourceIndex` wherever the index can differ per lane.
- **Root constants are declared once** in `include/PushLayout.hlsli` + `include/RootLayout_{World,Skeletal,PointShadow,Passes}.hlsli`
  (`GD_SLOT_CBUFFER`, slot tuples `(register, dwords, push offset | GD_UBO, stages)`), and the C++ root signature
  includes the same header (`AddConstantsAt`, `AddPerDrawConstants`). On D3D12 they are plain cbuffers (DXIL stays
  byte-identical); on Vulkan each block is a push constant at a fixed offset or a deduplicated UBO. All root
  signatures must fit 64 DWORDs / 256 B of push data. Change both sides together.
- After shader edits: `python tools/validate_spirv.py`, and `python tools/dxil_identity.py` when a change should not
  alter DXIL (baseline from `git archive <rev> D3D11Engine tools`). They skip `PSResolveWorld/Vob/Skel` (entry name is
  a variable); compile those separately.
- AMD Vulkan pitfall: in a `WaveReadLaneFirst` material loop, don't `break` after the fetch (the compiler sinks the
  fetch out of the loop); use a `done` flag.

## GPU-driven drawing

- **Indirect draw rule (settled, measured):** command signature = draw args only; the command index rides in
  `StartInstanceLocation`; the command buffer is bound as a per-instance vertex stream with bindless material
  indices + draw key. No per-draw root constants (AMD pays per constant argument). See the DECIDED note in
  `include/WorldCmdStream.hlsl`; `VobCmdStream.hlsl` / `SkelCmdStream.hlsl` follow it, and so do the lit and tessellated
  world passes (`WORLD_CMD_FULL`, `WORLD_CMD_CP`) and all point-light cube casters (`CUBE_CMD_STREAM` in PointShadow.hlsl, GPU-built and the CPU ring of skinned/attachment
  casters). There is no constant-argument fallback any more: D3D12 and Vulkan create draw-only (or dispatch-only)
  signatures only (the Vulkan RHI rejects anything else). A new indirect draw must use a draw-only signature plus a
  command stream.
- **Vertex pulling is the only path** for the world family (world, water, sky dome, grass, VOBs and attachments from
  the arenas, skinned bodies, ghosts, particles, decals, every shadow caster): the VSs read vertices through the
  stream table (`include/WorldVertexPull.hlsl`, `VobVertexPull.hlsl`, `SkinnedVertexPull.hlsl`) or root SRVs, and
  their PSOs have no input layout. There are no input-assembler twins and no `PullPick`. `m_VertexPullWorld` now only
  means "this frame has a world VB in the stream table"; passes that need it skip without it. What still uses the
  input assembler: blended VOBs (`World.VobAlphaVsBlob`), the per-mesh point-light VOB
  caster (`VSCubeVob`), inventory items, previews, UI, video, lines and quad marks. World sections and VOB sub-meshes
  have no buffers of their own here (`MeshesOwnBuffers` in WorldConverter.cpp): bind one mesh with `BindStaticMesh`. Vulkan floor: 1.3 plus the
  extensions `VK_KHR_push_descriptor` and `VK_KHR/EXT_vertex_attribute_divisor` (zero divisor). Never use 1.4 core.
- Visibility buffer (`[Display] VisibilityBuffer`, restart): R32G32_UINT draw key (`kind<<28 | cmd index`) +
  primitive. The resolve (`VisBufferResolve`) is opt-in. Tessellated world, grass, decals, water and blended
  geometry stay forward. Editor picking reads the vis buffer back.
- MSAA (`[Display] MSAASamples` 2/4/8, live, `D3D12Msaa.cpp`) wraps the lit block: the single-sample prepass and all its
  readers stay, `BeginMsaaPhase` lays the same draws into a multisampled depth, sky + lit passes shade against it, and
  `EndMsaaPhase` resolves into `m_SceneColor`. Everything later is single-sample. Draw code picks its PSO through
  `ScenePipes()`; a PSO made for the lit scene needs its twin in `D3D12PipelineState::CreateMsaaSet`, its shader file in
  `AddMsaaVariants`. Alpha-tested shaders write coverage (`include/MsaaCoverage.hlsl`), and the fog composites evaluate every
  sample of an edge pixel (`include/MsaaEdge.hlsl`). In the MSAA phase the prepass writes no G-buffer
  (`PrepassWritesGBuffer()`), but `MotionGBufferActive()` must stay true: the VOB instance stride follows it. Check
  with `python tools/validate_spirv.py --msaa 4`.
  With `VisBufferResolve` that prepass writes `m_MsaaVis` (its only target) and a second `D3D12VisResolve` shades each
  pixel once per triangle it sees: one indirect draw per rank, coverage output (`include/VisMsaa.hlsl`, `VIS_FETCH`).
- Keep the per-visual `Instances` clear-after-draw contract (mirrors D3D11). A VOB snapshot for later passes must be
  taken right after the main command build, before the instance lists are cleared.

## Memory and frame resources

- Per-frame dynamic data comes from `UploadRing`s (`D3D12GraphicsEngine.h`): they grow on demand and shrink after a
  quiet window; `-TINYUPLOADRINGS` starts them at 4 KiB to test growth. Textures go through the staging pool.
- D3D7 Lock vertex buffers (`D3D12VertexBuffer` dynamic FF buffers) must stay CPU-readable: Gothic reads them back.
- Never read write-combined/ReBAR memory on the CPU.
- Frame fences: after `WaitForGpuIdle` the open frame needs a fresh fence value, never one already signalled, or a
  later `MoveToNextFrame` returns early and rings get overwritten under the GPU.
- Under RenderDoc (`GpuDebug::CaptureFriendly()`, or `-CAPTUREFRIENDLY`) staging chunks are unmapped between
  batches and rings shrink faster.
- Point-light shadows are atlases, not cube arrays: per tier a Texture2DArray of 2048^2 D16 pages, a cube's faces six
  tiles (layout in `include/GPULightShared.h`, casters `PointShadow.hlsl CubeFaceClip`, lookup `PointShadowAtlasUv`).
  Depth textures pay alignment + metadata per array slice (64-192 KiB per 64^2 slice on RDNA3), so never go back to
  one slice per face. Slot counts: `PointlightShadowStaticCubes` / `DynamicCubes`, 0 = by GPU class.

## Debug and measurement switches

| Switch | Effect |
|---|---|
| `-GPUTIMERS` | per-pass GPU timers in Log.txt (D3D12 and Vulkan) |
| `-GISTATICLIGHTS` | SSGI and DDGI use static level lights again (old look). By default the lit passes write the non-static share into the scene alpha (`GiBounceWeight`) and SSGI bounces only that; DDGI's probe light list skips static non-PFX lights |
| `-FOGZONELOG` | log every Gothic fog zone (zCZoneZFog) collected on world load: box, colour, range, volume, ground |
| `-D3D12GBV`, `-D3D12GBVPASSES`, `-D3D12MEMLOG` | GPU-based validation (full GBV can TDR; PASSES limits it to named GPU scopes), memory log |
| `-GRENDERHOST` | D3D12 in a 64-bit process (`RenderHost/`, client in `D3D11Engine/RenderHost/`): opt-in build, `GD3D11_BUILD_RENDERHOST=true` builds and deploys it with ddraw.dll, both must be the same build. Players get it as a separate zip (`tools/package_render_host.ps1`), whose `GD3D11/RenderHost/enabled.txt` turns it on without the switch for GraphicsAPI=D3D12. `-RENDERHOSTPARITY` switches the same features off in-process, `-RENDERHOSTNOMARKERS` sends no scope names. The GPU reads the per-frame buffers from the host's own UPLOAD copies, filled at each submit from what `Rhi::Resource::NoteWrite` named (a buffer that never notes is compared); a mapped buffer the GPU reads in place must therefore come from `CreateGpuReadRing` or `Caps::MappedReadHeap()`. `-RENDERHOSTSHARED` reads the shared memory itself, `-RENDERHOSTVRAM` puts the copies in video memory, `-RENDERHOSTVERIFY` logs writes nobody noted. Frame generation (`FrameGeneration` setting: AMD's in `RenderHost/FrameGen.cpp`, DLSS with `DlssFrameMultiplier` in `Dlss.cpp`; `D3D12FrameGen.cpp`) exists only here: what is drawn after `PrepareFrameGeneration` counts as HUD and is not interpolated, `-RENDERHOSTFGONLY` shows only the generated pictures. DLSS (`RenderHost/Dlss.cpp`, only here too): players put four files of NVIDIA's Streamline into `System\GD3D11\RenderHost\DLSS`; never add an NVIDIA file or non-MIT header to the repo, the build or the zip. `-RENDERHOSTDLSSANY` goes through those files on other cards. Anti-Lag 2 (`RenderHost/AntiLag.cpp`, `OnBeforeInput`) waits on its own host thread right before Gothic polls input; so does NVIDIA Reflex (`HostReflex` in `Dlss.cpp`, needs two more files), which is asked every frame even while off and gets one Streamline frame token per Present. DLSS frame generation (two more files, RTX 40 and newer) replaces the swapchain through `SurfaceFactory`, forces Reflex on and must own the frame latency object, so its swapchain hands out none; `RenderHost.log` tells its status and shown pictures per second. The 5 s stats line shows `input to GPU done` |
| `-D3D12NARROWARGSYNC`, `-D3D12LEGACYBARRIERS` | flicker hunting: barriers after GPU-written command lists name only their two readers again; legacy barriers instead of enhanced ones |
| `-VKVALIDATION` / `-VKNOVALIDATION` | Vulkan validation (needs a registered **32-bit** layer; check Log.txt says it loaded) |
| `-VKDESCHEAP`, `-VKMEMLOG`, `-VKAFTERMATH` | native descriptor heaps, memory log, Aftermath |
| `-VKNOMUTABLE`, `-VKNOFP16`, `-VKNOHEAPUBO`, `-VKPASCAL` | force the GTX 10xx paths on any GPU: typed bindless heap (one array per descriptor type, `VulkanSpirvHeapSplit.h` rewrites heap bindings), SPIR-V without 16-bit types, no heap UBO array (`GD_HEAP_CB` reads heap CBVs as `StructuredBuffer<T>`, macro `GD_HEAP_CB_STRUCTURED`; never declare `ConstantBuffer<T> x = GD_HEAP(i)` directly); `-VKPASCAL` = all three |
| `-VKOFF=name[,name]` | pretend optional Vulkan features are missing: safe, mutable, fp16, heapubo, nulldesc, sparse, eds3, m5, swapm1, budget, fault, timestamps, push128. ExecuteIndirect maps to vkCmdDraw(Indexed)Indirect(Count) / vkCmdDispatchIndirect; the zero vertex-attribute divisor (VK_KHR/EXT_vertex_attribute_divisor) is a device requirement because the VOB/CUBE command streams use it. Permutation runner: `pascalvk-tmp/permute.py` pattern (one gothic_auto run per set, -VKVALIDATION, shot diff vs base) |
| `-GPUNOSKELINST`, `-GPUNOVISMATLOOP` | A/B switches for skinned instancing, resolve material loop |
| `-GPUNOSSRCOPYROWS`, `-GPUNOIGPUDEFAULTS` | water-only frames copy the whole opaque snapshot again; skip the settings migrations (`MigrateSettings`: integrated-GPU ShadowMapSize 512 / fog zone volumes off, NVIDIA ThreadedShadowCulling off) |
| automation `halffog`, `reducedsmaa`, `ssrcopyrows` on\|off\|default, `igpufixes fog=.. smaa=.. rows=..` | in-launch A/B of the integrated-GPU fixes: half-res fog ([Debug] HalfResFogOverride), SMAA capped at MEDIUM (ReducedSmaaOverride), snapshot row limit; `igpufixes` sets all in one step |
| `igpufixes` round 2 keys (each on\|off\|default) | `bloom` quarter-res bloom start ([Debug] QuarterResBloomOverride, also `quarterbloom`), `backdrop` skip the transparency backdrop copy without additive draws (default follows IntegratedGpuTuning; decals and quad marks never read it; particles count per emitter only when the box of their visible ADD particles is inside the particle view-projection, mesh emitters only in the frustum; occluded ones still count; water surfaces never read it, they have their own scene copy; -BACKDROPLOG logs the reader counts and the first four ADD particle readers as vob|texture@metres(x,y,z), unnamed vobs as class^parent, once a second), and exact ones on by default: `fogedge` half-res fog edge borrow (off = full fog, -GPUFOGEDGEFULL), `skyvis` fog sky visibility once per frame (-GPUNOFOGSKYVIS), `lum` 4x4-block exposure reduce (-GPUNOLUMBLOCK4), `bloomfold` bloom added in the tonemap (-GPUNOBLOOMFOLD), `smaaclear` on = clear SMAA targets again (-GPUSMAACLEAR). -GPUNOBLOOMR11 keeps RGBA16F bloom mips under the tuning |

Never quote timers from validation runs. For small A/Bs prefer in-launch toggles (automation `skelinst`,
`vismatloop`) over separate launches; launch-to-launch noise is larger than most effects.

## Verifying a change

1. Compile `Release_NoOpt` (CLAUDE.md). New `.cpp`: `python tools/vcxproj_add.py --filter "..." <files>`.
2. Run it on **D3D12 and Vulkan** with the `game-automation` skill: screenshots at a few spots, Log.txt free of new
   warnings and validation messages. Compare against D3D11 when the feature exists there.
3. Performance claims need `-GPUTIMERS` numbers from both builds on the same spots, with nothing else loading the GPU.
