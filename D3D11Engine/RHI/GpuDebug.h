#pragma once
#include <atomic>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

/** Command-line switches for GPU fault hunting (D3D12 and Vulkan). All off by default; each costs GPU time. */
namespace GpuDebug {
    /** Case-insensitive search of the process command line for `flag` (e.g. "-GPUHEAPCHECK"). */
    inline bool CommandLineHas( const char* flag ) {
        static const std::string s_upper = [] {
            std::string s = GetCommandLineA();
            for ( char& c : s ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
            return s;
        }();
        std::string upper = flag;
        for ( char& c : upper ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
        return s_upper.find( upper ) != std::string::npos;
    }

    /** Every bindless heap index is checked against the live-slot bitmap; violations are logged by shader and line. */
    inline bool HeapCheck() { static const bool s = CommandLineHas( "-GPUHEAPCHECK" ); return s; }
    /** Vulkan: a breadcrumb named after the pipeline around every draw and dispatch. */
    inline bool VkDrawCrumbs() { static const bool s = CommandLineHas( "-VKDRAWCRUMBS" ); return s; }
    /** Vulkan on NVIDIA: VK_NV_device_diagnostics_config for Nsight Aftermath dumps, SPIR-V with debug info. */
    inline bool VkAftermath() { static const bool s = CommandLineHas( "-VKAFTERMATH" ); return s; }
    /** D3D12: debug layer with GPU-based validation, also in release builds. */
    inline bool D3D12Gbv() { static const bool s = CommandLineHas( "-D3D12GBV" ); return s; }
    /** D3D12: -D3D12GBVFULL is -D3D12GBV with resource-state tracking and guarded shader patching. The 32-bit game
        runs out of address space with those on, so plain -D3D12GBV leaves them off. */
    inline bool D3D12GbvFull() { static const bool s = CommandLineHas( "-D3D12GBVFULL" ); return s; }
    /** D3D12: -D3D12GBVSTATE is lean -D3D12GBV plus resource-state tracking (barrier checks), still with unguarded
        patches. Sits between lean and full in address space. */
    inline bool D3D12GbvState() { static const bool s = CommandLineHas( "-D3D12GBVSTATE" ); return s; }
    /** D3D12: -D3D12GBVPASSES="GPU scene,Visibility buffer" validates only inside GPU scopes whose name contains one
        of the comma-separated parts (case-insensitive); everything else records unpatched. Patching costs 20-30 MB of
        address space per pipeline, so this is what makes -D3D12GBVSTATE / -D3D12GBVFULL fit in the 32-bit game. */
    inline const std::vector<std::string>& D3D12GbvPasses() {
        static const std::vector<std::string> s_parts = [] {
            std::vector<std::string> parts;
            const std::string line = GetCommandLineA();
            std::string upper = line;
            for ( char& c : upper ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
            const size_t at = upper.find( "-D3D12GBVPASSES=" );
            if ( at == std::string::npos ) return parts;
            size_t i = at + strlen( "-D3D12GBVPASSES=" );
            std::string value;
            if ( at > 0 && line[at - 1] == '"' ) {   // the whole argument quoted: "-D3D12GBVPASSES=a b"
                const size_t end = line.find( '"', i );
                value = line.substr( i, end == std::string::npos ? std::string::npos : end - i );
            } else if ( i < line.size() && line[i] == '"' ) {   // only the value quoted: -D3D12GBVPASSES="a b"
                const size_t end = line.find( '"', i + 1 );
                value = line.substr( i + 1, end == std::string::npos ? std::string::npos : end - i - 1 );
            } else {
                const size_t end = line.find_first_of( " \t", i );
                value = line.substr( i, end == std::string::npos ? std::string::npos : end - i );
            }
            size_t start = 0;
            while ( start <= value.size() ) {
                size_t comma = value.find( ',', start );
                if ( comma == std::string::npos ) comma = value.size();
                std::string part = value.substr( start, comma - start );
                while ( !part.empty() && part.front() == ' ' ) part.erase( part.begin() );
                while ( !part.empty() && part.back() == ' ' ) part.pop_back();
                for ( char& c : part ) c = static_cast<char>( tolower( static_cast<unsigned char>( c ) ) );
                if ( !part.empty() ) parts.push_back( part );
                start = comma + 1;
            }
            return parts;
        }();
        return s_parts;
    }
    /** True when the GPU scope `name` is one -D3D12GBVPASSES selects. */
    inline bool D3D12GbvPassSelected( const wchar_t* name, size_t length ) {
        const auto& parts = D3D12GbvPasses();
        if ( parts.empty() || !name ) return false;
        std::string lower( length, ' ' );
        for ( size_t i = 0; i < length; ++i )
            lower[i] = name[i] < 128 ? static_cast<char>( tolower( static_cast<int>( name[i] ) ) ) : '?';
        for ( const std::string& part : parts )
            if ( lower.find( part ) != std::string::npos ) return true;
        return false;
    }
    /** D3D12, with lean -D3D12GBV: patch every pipeline's shaders when it is created instead of on first use. */
    inline bool D3D12GbvFrontLoad() { static const bool s = CommandLineHas( "-D3D12GBVFRONTLOAD" ); return s; }
    /** D3D12: memory telemetry. Every 500 ms one log line (when anything moved) with the process's private bytes, used
        and largest free address space, D3D12MA block/allocation bytes per heap type, and resources and pipelines created
        since the last line; every single allocation of 16 MB or more is logged as it happens. For finding spikes. */
    /** Vulkan: memory telemetry. Every second (when anything moved) one log line with private bytes, address space,
        VMA block/allocation bytes and budget usage per memory heap, live RHI objects and resource bytes by heap type,
        pending/held deferred destructions and the debug name tables. For finding leaks across world loads. */
    inline bool VkMemLog() { static const bool s = CommandLineHas( "-VKMEMLOG" ); return s; }
    /** Vulkan: root-signature lowering report. Logs every root signature's parameters (kind, size, visibility, pushed
        or uniform buffer, push offset, push bytes used vs. the device limit), once per distinct shader stage its push
        block and which root constants it reads pushed or as uniform buffers, and every 3000 frames how often each root
        constant is set and flushed. */
    inline bool VkLowerLog() { static const bool s = CommandLineHas( "-VKLOWERLOG" ); return s; }
    inline bool D3D12MemLog() { static const bool s = CommandLineHas( "-D3D12MEMLOG" ); return s; }
    /** D3D12/Vulkan: per-frame upload rings start at 4 KiB, to exercise their growth. */
    inline bool TinyUploadRings() { static const bool s = CommandLineHas( "-TINYUPLOADRINGS" ); return s; }
    /** D3D12: a capture tool (RenderDoc) is in the process, or -CAPTUREFRIENDLY forces the same behaviour for testing;
        -NOCAPTUREFRIENDLY turns it off (A/B under RenderDoc).
        The capture tool shadows and serialises memory we keep mapped, so staging chunks are mapped only while a batch
        fills them and the idle pool and upload rings shrink quickly. */
    inline bool CaptureFriendly() {
        static const bool s = !CommandLineHas( "-NOCAPTUREFRIENDLY" )
            && ( GetModuleHandleA( "renderdoc.dll" ) != nullptr || CommandLineHas( "-CAPTUREFRIENDLY" ) );
        return s;
    }
    /** D3D12: timestamp queries around the main passes, averages logged every few seconds (D3D12GpuTimers). */
    inline bool GpuTimers() { static const bool s = CommandLineHas( "-GPUTIMERS" ); return s; }
    /** Timing experiment only, renders WRONG: the main-view opaque world prepass drops its per-draw b6 constants
        (draw-only signature), so the visibility buffer holds stale draw keys. Measures what the constants cost. */
    inline bool ExpWorldPrepassNoConstants() { static const bool s = CommandLineHas( "-GPUEXPNOCONST" ); return s; }
    /** Timing experiment, may drop draws: the GPU world's material ExecuteIndirects use max count 1024 instead of
        the cluster count. Shows whether their cost follows the max count rather than the commands drawn. */
    inline bool ExpWorldMaxCount() { static const bool s = CommandLineHas( "-GPUEXPMAXCOUNT" ); return s; }
    /** A/B switch: the G-buffer / visibility-buffer prepasses draw their opaque prefix through the alpha-clipping
        pixel shaders again (as before the opaque twins), instead of the clip-free early-depth ones. */
    /** Timing experiments only, render WRONG materials: the main-view VOB depth prepass drops per-draw constants.
        -GPUEXPVOBB10 keeps only b10 { VertexBase, InstanceBase } (geometry stays right with vertex pulling);
        -GPUEXPVOBNOCONST drops all three (draw-only; geometry is right only with [Debug] VertexPulling=0).
        Shows whether D3D12's cost follows the number of constant arguments or any constant at all. */
    inline bool ExpVobPrepassB10Only() { static const bool s = CommandLineHas( "-GPUEXPVOBB10" ); return s; }
    inline bool ExpVobPrepassNoConstants() { static const bool s = CommandLineHas( "-GPUEXPVOBNOCONST" ); return s; }
    /** A/B switch: the GPU world's prepass and cascade draws keep their per-draw b6 root constants instead of the
        WORLD_CMD_STREAM pipelines (material from the command buffer as an instance stream, draw-only signature). */
    inline std::atomic<int>& WorldCmdStreamOverride() { static std::atomic<int> s{ -1 }; return s; }   // automation `worldstream on|off|default`
    inline bool NoWorldCmdStream() {
        static const bool s = CommandLineHas( "-GPUNOWORLDSTREAM" );
        const int o = WorldCmdStreamOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 0;
    }
    /** A/B switch for the CPU-written point-light casters (skinned bodies, node attachments): their per-draw b1 / b10
        constants instead of CUBE_CMD_STREAM. -GPUNOCASTERSTREAM, automation `casterstream on|off|default` at runtime. */
    inline std::atomic<int>& CasterCmdStreamOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool NoCasterCmdStream() {
        static const bool s = CommandLineHas( "-GPUNOCASTERSTREAM" );
        const int o = CasterCmdStreamOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 0;
    }
    /** -GPUNOSKELINST: skinned bodies go back to one draw per NPC sub-mesh (A/B for the skinned instancing).
        -GPUSKELINSTLOG: logs skeletal command, draw and attachment batch counts every 5 s. */
    /** Runtime override of -GPUNOSKELINST for in-launch A/B (automation `skelinst on|off|default`):
        -1 = the command line decides, 0 = off, 1 = on. */
    inline std::atomic<int>& SkelInstancingOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool NoSkelInstancing() {
        static const bool s = CommandLineHas( "-GPUNOSKELINST" );
        const int o = SkelInstancingOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 0;
    }
    inline bool SkelInstancingLog() { static const bool s = CommandLineHas( "-GPUSKELINSTLOG" ); return s; }
    /** Visibility-buffer resolves: fetch a pixel's material textures in one WaveReadLaneFirst loop over the wave's
        materials (Shaders/D3D12/include/MaterialFetch.hlsl) instead of a NonUniformResourceIndex waterfall around every
        fetch. On unless -GPUNOVISMATLOOP; automation `vismatloop on|off|default` overrides it at runtime
        (-1 = the command line decides, 0 = off, 1 = on). */
    inline std::atomic<int>& VisMatLoopOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool VisMatLoop() {
        static const bool s = !CommandLineHas( "-GPUNOVISMATLOOP" );
        const int o = VisMatLoopOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 1;
    }
    /** -VISMATSTATS: the resolves count waves and distinct materials per wave; logged every 5 s (D3D12VisResolve). */
    inline bool VisMatStats() { static const bool s = CommandLineHas( "-VISMATSTATS" ); return s; }
    /** A/B switch: the opaque scene snapshot is copied every frame while opaque SSR is on, instead of only on frames
        whose lit pixels want SSR (Shaders/D3D12/SsrGate.hlsl). */
    /** Diagnostic: D3D12GpuWorld logs every change of a world material's resolved slots (diffuse/normal/ORM/flags),
        with the material and texture names, why it was resolved and whether the material is animated. */
    inline bool WorldMaterialLog() { static const bool s = CommandLineHas( "-GPUWORLDMATLOG" ); return s; }
    inline bool NoSsrGate() { static const bool s = CommandLineHas( "-GPUNOSSRGATE" ); return s; }
    /** A/B switch: frames where only visible water reads the opaque snapshot copy every row again instead of the rows
        down to the lowest water pixel plus a margin (SsrGate.hlsl [36]). -GPUNOSSRCOPYROWS, automation
        `ssrcopyrows on|off|default` at runtime (-1 = the command line decides, 0 = whole screen, 1 = rows). */
    inline std::atomic<int>& SsrCopyRowsOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool SsrCopyRows() {
        static const bool s = !CommandLineHas( "-GPUNOSSRCOPYROWS" );
        const int o = SsrCopyRowsOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 1;
    }
    /** A/B switch for the half-resolution fog upsample: pixels whose bilinear neighbours all lie on another surface
        evaluate the full fog themselves, as before, instead of borrowing the closest-depth neighbour's colour.
        -GPUFOGEDGEFULL, automation `igpufixes fogedge=off` (-1 = command line, 1 = full, 0 = nearest neighbour). */
    inline std::atomic<int>& FogEdgeFullOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool FogEdgeFull() {
        static const bool s = CommandLineHas( "-GPUFOGEDGEFULL" );
        const int o = FogEdgeFullOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 1;
    }
    /** The fog's viewer sky visibility (9 rain-map lookups, the same for every pixel) is drawn once per frame into a
        1x1 target and read as a constant. -GPUNOFOGSKYVIS or `igpufixes skyvis=off` evaluates it per pixel again. */
    inline std::atomic<int>& FogSkyVisOnceOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool FogSkyVisOnce() {
        static const bool s = !CommandLineHas( "-GPUNOFOGSKYVIS" );
        const int o = FogSkyVisOnceOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 1;
    }
    /** Auto-exposure reduce: 4x4 pixels per thread from four bilinear taps (CS_LumReduce LUM_REDUCE_BLOCK4) instead of
        one load per pixel. -GPUNOLUMBLOCK4 or `igpufixes lum=off` for the per-pixel reduce. */
    inline std::atomic<int>& LumReduceBlock4Override() { static std::atomic<int> s{ -1 }; return s; }
    inline bool LumReduceBlock4() {
        static const bool s = !CommandLineHas( "-GPUNOLUMBLOCK4" );
        const int o = LumReduceBlock4Override().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 1;
    }
    /** -GPUNOBLOOMR11: keep the bloom pyramid in RGBA16F under integrated-GPU tuning (A/B; read at pyramid creation). */
    inline bool NoBloomR11() { static const bool s = CommandLineHas( "-GPUNOBLOOMR11" ); return s; }
    /** Bloom added in the tonemap resolve and the exposure meter instead of a full-screen add onto the scene colour.
        -GPUNOBLOOMFOLD or `igpufixes bloomfold=off` for the separate composite. */
    inline std::atomic<int>& BloomInTonemapOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool BloomInTonemap() {
        static const bool s = !CommandLineHas( "-GPUNOBLOOMFOLD" );
        const int o = BloomInTonemapOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 1;
    }
    /** Skip the transparency backdrop copy (full-screen scene colour copy) on frames with no additive transparent draw.
        Particles are judged by the previous frame, so the first frame of a new additive effect may use the unfogged
        reference: on by default with integrated-GPU tuning only. `igpufixes backdrop=on|off|default`,
        -GPUNOBACKDROPSKIP / -GPUBACKDROPSKIP (-1 = follow the tuning, 0 = always copy, 1 = skip). */
    inline std::atomic<int>& TransparencyBackdropSkipOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool TransparencyBackdropSkip( bool integratedGpuTuning ) {
        static const int s = CommandLineHas( "-GPUNOBACKDROPSKIP" ) ? 0 : CommandLineHas( "-GPUBACKDROPSKIP" ) ? 1 : -1;
        int o = TransparencyBackdropSkipOverride().load( std::memory_order_relaxed );
        if ( o < 0 ) o = s;
        return o < 0 ? integratedGpuTuning : o == 1;
    }
    /** SMAA's edge and blend-weight targets are written in full (SMAA_EDGE_NO_DISCARD), so they are not cleared first.
        -GPUSMAACLEAR or `igpufixes smaaclear=on` clears them anyway (A/B; on Vulkan each clear is its own render pass). */
    inline std::atomic<int>& SmaaClearOverride() { static std::atomic<int> s{ -1 }; return s; }
    inline bool SmaaClear() {
        static const bool s = CommandLineHas( "-GPUSMAACLEAR" );
        const int o = SmaaClearOverride().load( std::memory_order_relaxed );
        return o < 0 ? s : o == 1;
    }
    inline bool ClipOpaqueGBuf() { static const bool s = CommandLineHas( "-GPUCLIPOPAQUEGBUF" ); return s; }
    /** Timing experiment for the point-light shadow lookups in the lit shaders (PBRLighting.hlsl GPU_EXP_POINT_SHADOW):
        -GPUEXPPOINTSHADOW:1 no cube lookups (lit), :2 static tier only (no dynamic overlay), :3 two taps per tier,
        :4 one tap per tier. 0 (default) = normal. Changes the image; for A/B timing only. */
    inline int ExpPointShadow() {
        static const int s = [] {
            const char* cmd = GetCommandLineA();
            const char* at = cmd ? strstr( cmd, "-GPUEXPPOINTSHADOW:" ) : nullptr;
            return at ? atoi( at + 19 ) : 0;
        }();
        return s;
    }
    /** Vulkan: time the RHI's recording calls (draws, dispatches, descriptor pushes, ExecuteIndirect) for the per-frame
        "Vulkan recording" log line. Off by default: four QueryPerformanceCounter calls per draw cost 0.05-0.07 ms of
        main-thread time per frame (run18 CPU profile). */
    inline bool VkRecordTicks() { static const bool s = CommandLineHas( "-VKRECORDTICKS" ); return s; }
}
