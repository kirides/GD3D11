#pragma once
#include <cstdint>
#include <string>
#include <vector>

class GfxTexture;
namespace TextureZstd { struct View; }

/** Loads GZTX zstd textures (Shared/TextureZstd.h, docs/TEXTURE_ZSTD.md): `<name>.ZTX` replacement maps, preferred over
    the `.DDS` of the same name. Every backend decodes on the CPU; D3D12 can hand physical files to DirectStorage. */
namespace TextureZstdLoader {
    enum class Mode : int {
        Off = 0,            // .ZTX files are ignored, DDS only
        Cpu = 1,            // .ZTX decoded on the loading worker
        DirectStorage = 2,  // D3D12: DirectStorage (GPU zstd + GACL unshuffle) for loose files, else as Cpu
    };

    /** Main thread: the effective mode (setting [Debug] ZstdTextures, -NOZTX, -NODSTORAGE); workers read the last one. */
    void SetMode( int setting );
    Mode GetMode();

    /** A backend that writes envelope frames straight into a texture. Runs on loader workers. */
    struct GpuLoadArgs {
        const std::wstring* PhysicalPath;   // loose file on disk
        uint64_t EnvelopeOffset;            // where the GZTX header starts in that file
        const TextureZstd::View* View;
        uint32_t FirstMip;                  // in: mips to skip at the top; out: mips skipped (may be fewer)
        const std::string* Name;
    };
    /** Returns the texture, or null to fall back to the CPU decode (logged by the backend). */
    using GpuLoadFn = GfxTexture* ( * )( GpuLoadArgs& args );
    /** Set by the D3D12 engine once DirectStorage is up; null to remove (waits for loads in flight). */
    void SetGpuLoader( GpuLoadFn fn );

    /** Worker: loads the .ZTX at `vdfsPath` without its top `skipMips` mips (where the size allows). Thread safe. */
    bool Load( const std::string& vdfsPath, const std::string& name, std::vector<uint8_t>& storage, GfxTexture** ppTexture,
        uint32_t skipMips, uint64_t* bytes, uint32_t* skipped );

    /** "<name><suffix>" with the suffix's extension replaced by .ZTX ("_NORMAL.DDS" -> "_NORMAL.ZTX"). */
    std::string ZtxSuffix( const char* ddsSuffix );

    /** Logs the loads since the last summary (count, bytes read/decoded, time per path). Main thread. */
    void LogSummary( const char* reason );

    /** Logs a periodic summary at most every 10 s. Main thread, once per frame. */
    void Tick();
}
