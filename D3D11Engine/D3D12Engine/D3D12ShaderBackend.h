#pragma once
#include <d3dcommon.h>   // ID3DBlob, D3D_SHADER_MACRO
#include <string>
#include <vector>
#include "../RHI/Rhi.h"

struct ID3D12ShaderReflection;   // <d3d12shader.h>; only the reflection entry point below needs it

// Which intermediate language DXC emits: DXIL for D3D12, SPIR-V (Vulkan 1.3) for Vulkan.
using ShaderIL = Rhi::ShaderTarget;

// Loads and compiles the D3D12 backend's HLSL shaders from disk (Shaders\D3D12\*.hlsl, shipped to
// system\GD3D11\shaders\D3D12\). Sources are read via zFILE_VDFS (with a physical filesystem fallback
// for dev/hot-reload) and compiled at runtime with the DXC COM API (SM6.6), to DXIL or SPIR-V. This keeps
// the D3D11-style "edit .hlsl, reload" workflow instead of baking shader blobs into the engine binary.
class D3D12ShaderBackend {
public:
    // The IL every CompileFromFile emits; set from the device caps before the first compile.
    void SetTarget( ShaderIL il ) { m_IL = il; }
    ShaderIL GetTarget() const { return m_IL; }
    /** GD_MSAA=<samples> on every compile of this instance (0 = off): the MSAA phase's shader set. */
    void SetMsaaSamples( uint32_t samples );

    // Compile one entrypoint from Shaders\D3D12\<fileName> to a DXIL (or SPIR-V) ID3DBlob.
    // Returns false (and logs) if the file cannot be found or fails to compile.
    //
    // Results are cached per IL in system\GD3D11\cache\ and re-used on later runs. The entry hashes the
    // source AND every file it transitively #include'd, so editing a shared header invalidates exactly the
    // shaders that pull it in.
    bool CompileFromFile( const std::string& fileName, const char* entryPoint,
                          const char* target, ID3DBlob** ppCode,
                          const D3D_SHADER_MACRO* defines = nullptr );

    // True when dxcompiler.dll loads and was built with SPIR-V codegen (compiles a trivial shader once).
    static bool IsSpirvCodegenAvailable( std::string* outReason = nullptr );
    /** Whether dxcompiler.dll lowers heap access to VK_EXT_descriptor_heap (-fspv-use-descriptor-heap, DXC 1.10.2611+),
        including heap byte-address buffers. Probes once, with the given slot stride. */
    static bool IsDescriptorHeapCodegenAvailable( uint32_t stride, std::string* outReason = nullptr );

    // Logs one "N reused from disk, M compiled" line for the compiles since the last call, then zeroes it.
    static void LogAndResetCacheStats( const char* context );

    // Reads raw HLSL text for a shader file: zFILE_VDFS first, physical fallback second.
    static bool LoadShaderSource( const std::string& fileName, std::string& outSource );

    // Creates a DXC reflection interface over a DXIL container produced by CompileFromFile, so the
    // shader's actual resource bindings can be checked against the C++ root signature
    // (D3D12RootLayout::ValidateShaders). Returns false — quietly, this is a diagnostic path — if
    // dxcompiler.dll is unavailable or the container carries no reflection part.
    static bool Reflect( ID3DBlob* code, struct ID3D12ShaderReflection** ppReflection );

    // True for a DXIL container (as opposed to a SPIR-V module).
    static bool IsDxil( ID3DBlob* code );

    // Appends the backend-wide configuration macros (currently the normal-map convention pair,
    // mirroring D3D11's ShaderRegistry normalmappingConfigurationBuilder) that CompileFromFile adds to
    // every compile. The Definition pointers are static literals, so the vector may outlive this call.
    // NOT null-terminated — the caller adds the {nullptr,nullptr} sentinel.
    // fileName/target: the tuning macros below are only appended to the pixel shaders of the files that include the
    // lit-pass lighting header, so flipping one recompiles those few instead of every shader.
    static void AppendGlobalMacros( std::vector<D3D_SHADER_MACRO>& list, const std::string& fileName, const char* target );

    // The settings that AppendGlobalMacros turns into shader permutations, packed into one value: a change
    // means the compiled shaders no longer match (the engine reloads them). CompiledSettingsKey() is the key
    // of the last FreezeSettings (~0u before the first).
    static uint32_t SettingsKey( const struct GothicRendererSettings& s );
    static uint32_t CompiledSettingsKey();
    /** Whether the lit shaders carry the wetness or snow code, so that SCENE_DRY twins differ from them. */
    static bool LitShadersHaveWeather();
    // Main thread, before a set of shaders is built: every compile uses these settings until the next call, so one
    // that changes while the build threads run cannot mix permutations (OpenFrame then sees another key and reloads).
    static void FreezeSettings( const struct GothicRendererSettings& s );
    // Main thread, once per frame before SettingsKey: notes the first time the scene is wet (rain, or the manual
    // wetness override). With the integrated-GPU tuning the lit shaders are compiled without the wetness code until then
    // and keep it afterwards (one reload per session at most). Likewise for ground snow (FEAT_SNOW) the first time snow settles; that one
    // also leaves the shaders again while GroundSnow is switched off.
    static void ObserveWeather( const struct GothicRendererSettings& s );

    // -GPUHEAPCHECK: compiles GD_HEAP() as a checked access (Shaders/D3D12/include/HeapCheck.hlsl). Set before
    // the first compile; the engine enables it once the check buffers exist.
    static void SetHeapCheck( bool enabled );
    // Compiles MipFeedback() (Shaders/D3D12/include/MaterialFx.hlsl) as a real write (GD_MIP_FEEDBACK). Set before the first compile.
    static void SetMipFeedback( bool enabled );
    // The scene colour is R11G11B10_FLOAT: compiles the gradient passes with SCENE_COLOR_R11G11B10 (they dither their
    // writes, Shaders/include/SceneColorDither.hlsl). Set before the first compile, precompile included.
    static void SetSceneColorR11G11B10( bool enabled );
    /** Whether the device has ray queries; call before the first SettingsKey. */
    static void SetRayQuery( bool available );
    // false: DXIL and SPIR-V compile without -enable-16bit-types and with USE_FP16_LIGHTING=0. Set before the first compile.
    static void SetNative16Bit( bool enabled );
    // false: SPIR-V compiles with GD_HEAP_CB_STRUCTURED (heap CBVs read as StructuredBuffer<T>), as
    // Rhi::Caps::HeapConstantBuffers says. Set before the first compile.
    static void SetHeapConstantBuffers( bool enabled );
    // false: SPIR-V compiles with GD_PUSH_LAYOUT_OFF (include/PushLayout.hlsli), as Rhi::Caps::PushLayouts says. Set before the first compile.
    static void SetPushLayouts( bool enabled );
    // Non-zero: SPIR-V lowers ResourceDescriptorHeap onto VK_EXT_descriptor_heap (-fspv-use-descriptor-heap) with this
    // slot stride, and compiles with GD_NATIVE_HEAP (include/HeapCheck.hlsl). Rhi::Caps::NativeDescriptorHeapStride.
    // Set before the first compile.
    static void SetNativeDescriptorHeap( uint32_t stride );
    static bool IsHeapCheckEnabled();
    // "File.hlsl:Entry" for a GD_SHADER_ID a heap-check report carries.
    static std::string ShaderNameForId( uint32_t id );

    // ---- Background precompilation ---------------------------------------------------------------------
    // Every CompileFromFile that succeeds is recorded (file, entry, target, caller defines) in a manifest that is
    // kept in system\GD3D11\cache\ (union over runs; entries whose source file is gone are pruned). StartPrecompile
    // replays the manifest on worker threads, which only fills the on-disk cache above: the engine's own (serial)
    // pipeline creation then finds every shader already compiled. The settings-driven shader permutations are
    // replayed under `settingsKey`, so a settings change or a hot-reload can compile its new permutations in the
    // background while the old shaders keep rendering, and only swap (cache hits only) once everything is ready.
    struct PrecompileStatus {
        bool Active = false;        // workers are running
        uint32_t Total = 0;         // shaders in this batch
        uint32_t Done = 0;          // finished (reused from the cache, or compiled)
        uint32_t Compiled = 0;      // of those, how many needed a real DXC compile
        uint32_t ElapsedMs = 0;
        const char* Reason = "";
    };

    // Starts the workers and returns true, or returns false when there is nothing to do (no manifest yet, or a
    // batch is already running). `background` lowers the thread priority and leaves cores free for the game.
    // Main thread only: it reads the shader sources (VDFS is not thread-safe) before the workers start.
    bool StartPrecompile( const char* reason, bool background, uint32_t settingsKey );
    // Blocks until the running batch (if any) is finished.
    static void WaitForPrecompile();
    // Stops the running batch and joins its threads; engine teardown calls this.
    static void CancelPrecompile();
    // Asks the running batch to stop after the shaders in progress, without waiting for it.
    static void StopPrecompile();
    static PrecompileStatus GetPrecompileStatus();
    /** Adds the GD_MSAA=<samples> twin of every recorded opaque scene shader to the manifest, for the next StartPrecompile. */
    void AddMsaaVariants( uint32_t samples, bool vis ) const;
    /** The GD_MSAA value a StartPrecompile replays; recorded shaders of other sample counts are left out. */
    static void SetMsaaReplay( uint32_t samples );
    // Writes the manifest if it gained entries since it was last written (best effort).
    static void SaveManifest();

    // While held, the sources a precompile batch read stay available to other threads after the batch ends (the
    // pipeline build that follows it compiles the same shaders from the cache and must not go back to VDFS from a
    // worker thread). Release when the whole reload is finished.
    static void HoldSources( bool hold );

    // The pipeline-creation stage that follows a precompile batch on a reload (the engine builds the new pipeline
    // set on a worker thread and swaps it in). Progress for the overlay; steps are the engine's passes.
    struct PipelineBuildStatus {
        bool Active = false;
        uint32_t Done = 0;
        uint32_t Total = 0;
        uint32_t ElapsedMs = 0;
    };
    static void BeginPipelineBuild();
    static void PipelineBuildStep();      // one pass finished (any thread)
    static void EndPipelineBuild();
    static PipelineBuildStatus GetPipelineBuildStatus();

private:
    bool CompileImpl( const std::string& fileName, const char* entryPoint, const char* target, ID3DBlob** ppCode,
                      const D3D_SHADER_MACRO* defines, bool* outCompiled );
    static void PrecompileWorker( ShaderIL il, bool background );

    ShaderIL m_IL = ShaderIL::DXIL;
    std::string m_MsaaSamples;   // GD_MSAA's value, empty = not defined
};
