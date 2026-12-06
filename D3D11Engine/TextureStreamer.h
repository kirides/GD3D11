#pragma once
#include <cstdint>
#include <cstddef>

class zCTexture;
class GfxTexture;

/** Loads Gothic's compiled textures (_COMPILED/<name>-C.TEX) itself, on its own worker threads, instead of going
    through zCTexture::CacheIn and zCResourceManager. Keyed by texture name: workers never touch a zCTexture.
    Every texture first gets its small mips (cheap: they are the start of the file), then the full chain.
    Opt-in (RendererSettings.TextureStreaming), modern backends only. */
namespace TextureStreamer {
    /** What is resident for a texture right now. Pointers stay valid until the next OnBeginFrame. */
    struct Resident {
        GfxTexture* Diffuse = nullptr;  // full chain if loaded, else the small mips
        GfxTexture* Normal = nullptr;
        GfxTexture* Fx = nullptr;
        GfxTexture* Height = nullptr;
        int FxMaterial = 0;             // EAdditionalMaterial of Fx
        bool FullRes = false;
    };

    enum class Result {
        NotStreamed,    // not ours (disabled, tile/procedural texture, no compiled file, PAL8): use CacheIn
        Pending,        // ours, nothing to draw yet
        Ready,          // Diffuse is set
    };

    bool IsActive();

    /** Main thread: marks the texture used this frame and queues whatever it still lacks. */
    Result Request( zCTexture* tex, Resident& out );

    /** Any thread: the current state, without queueing or bookkeeping. */
    Result Peek( zCTexture* tex, Resident& out );

    /** Main thread, once per frame before recording: publishes finished loads, evicts over budget. */
    void OnBeginFrame();

    /** Main thread: drops every streamed texture (texture quality change, purge). */
    void Flush();

    /** Stops the workers and frees everything. Shutdown only. */
    void Shutdown();

    struct Stats {
        uint32_t Entries = 0;
        uint32_t FullResident = 0;
        uint32_t Unsupported = 0;
        uint32_t QueuedLow = 0;
        uint32_t QueuedFull = 0;
        uint64_t FullBytes = 0;
        uint64_t LoadedLowTotal = 0;
        uint64_t LoadedFullTotal = 0;
        uint64_t EvictedTotal = 0;
        double AvgFullLoadMs = 0.0;
    };
    Stats GetStats();
}
