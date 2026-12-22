#pragma once
#include <cstdint>
#include <cstddef>

class zCTexture;
class GfxTexture;

/** Loads Gothic's compiled textures (_COMPILED/<name>-C.TEX) itself, on its own worker threads, instead of going
    through zCTexture::CacheIn and zCResourceManager. Keyed by texture name: workers never touch a zCTexture.
    Every texture first gets its small mips (cheap: they are the start of the file), then the full chain.
    RendererSettings.TextureStreaming: on by default on integrated GPUs, opt-in elsewhere; modern backends only. */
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

    /** Main thread: the texture for an inventory preview, without its unneeded top mips and without replacement maps.
        `texels` is the wanted square root of width * height. A full copy the world already holds is reused; otherwise a
        small copy of its own loads, even with streaming off, and goes away once unused. NotStreamed: use CacheIn. */
    Result RequestItem( zCTexture* tex, float texels, GfxTexture*& out );

    /** Main thread, once per frame before recording: publishes finished loads, evicts over budget. */
    void OnBeginFrame();

    /** Main thread: TextureMipCache has the mips this texture's file lacks; reloads its copies with them. */
    void OnMipsReady( const std::string& name );

    /** Main thread: drops every streamed texture (texture quality change, purge). */
    void Flush();

    /** Main thread: GPU mip feedback for the frame just read back. `needBySlot[slot]` is log2 + 1 of the texture size
        at which one texel covers one pixel for whatever used heap slot `slot` (0 = not drawn); slotOf maps a texture to
        its slot (UINT32_MAX = none). Full chains then load only as large as drawn, and are trimmed under budget. */
    void ApplyMipFeedback( const uint32_t* needBySlot, uint32_t slotCount, uint32_t ( *slotOf )( GfxTexture* ) );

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
        uint64_t TrimmedTotal = 0;      // full chains reloaded smaller (or tiled ones shrunk) under budget pressure
        uint64_t GrownTotal = 0;        // tiled textures that got larger mips streamed in
        uint32_t Tiled = 0;             // full chains that are tiled textures
        uint32_t WithFeedback = 0;      // entries with a recent mip feedback value
        uint32_t UsedNow = 0;           // entries requested in the last 2 frames
        uint32_t FeedbackNow = 0;       // entries with mip feedback in the last 4 frames
        bool FeedbackActive = false;
        double AvgFullLoadMs = 0.0;
    };
    Stats GetStats();
}
