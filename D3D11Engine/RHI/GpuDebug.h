#pragma once
#include <cctype>
#include <cstring>
#include <string>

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
    /** D3D12, with lean -D3D12GBV: patch every pipeline's shaders when it is created instead of on first use. */
    inline bool D3D12GbvFrontLoad() { static const bool s = CommandLineHas( "-D3D12GBVFRONTLOAD" ); return s; }
    /** D3D12: memory telemetry. Every 500 ms one log line (when anything moved) with the process's private bytes, used
        and largest free address space, D3D12MA block/allocation bytes per heap type, and resources and pipelines created
        since the last line; every single allocation of 16 MB or more is logged as it happens. For finding spikes. */
    inline bool D3D12MemLog() { static const bool s = CommandLineHas( "-D3D12MEMLOG" ); return s; }
    /** D3D12: timestamp queries around the main passes, averages logged every few seconds (D3D12GpuTimers). */
    inline bool GpuTimers() { static const bool s = CommandLineHas( "-GPUTIMERS" ); return s; }
}
