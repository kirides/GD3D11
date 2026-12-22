#pragma once
#include <cstdint>
#include <DirectXMath.h>

/** Loads textures nearest to the camera first (D3D12/Vulkan).

    Keys are squared distances from the camera in world units; smaller loads first. Two users:
    - The GPU world/scene resolve queues (D3D12GpuWorld, D3D12GpuScene) cache textures in synchronously through
      ZENGIN. They sort their queues by key and ask MayLoad() before each texture that is not resident yet: a frame
      loads at most TextureLoadBudgetMs worth (0 = no time cap), nearest first across both queues, and the rest
      waits for the next frame instead of making this one long.
    - TextureStreamer (own worker threads): Request() reads CurrentKey(), set by a Scope around the call, and its
      workers take the nearest job first.
    Main thread only, except CurrentKey/Scope, which are thread-local. */
namespace TextureLoadPriority {
    constexpr float kNeutralKey = 4000.0f * 4000.0f;   // no known position: as if 40 m away
    constexpr float kLowestKey = 3.0e38f;              // wanted, but by nothing visible (detail textures)

    /** Main thread, once per frame before any texture is resolved. */
    void BeginFrame();

    /** Camera position of this frame. */
    DirectX::XMFLOAT3 Camera();

    float KeyForBox( const DirectX::XMFLOAT3& min, const DirectX::XMFLOAT3& max );
    float KeyForSphere( const DirectX::XMFLOAT3& center, float radius );

    /** Whether a not yet resident texture with this key may load now. False: call Defer(key) and retry next frame. */
    bool MayLoad( float key );
    void Defer( float key );
    /** A texture load that just happened (key, wall time it took). */
    void Charge( float key, double ms );

    /** Key of the request being made on this thread (kNeutralKey outside any Scope). */
    float CurrentKey();
    /** `mipFeedback`: what is requested inside gets its size from mip feedback (or is only alpha-tested), so the
        TextureStreamer need not load it in full while it isn't drawn. */
    struct Scope {
        explicit Scope( float key, bool mipFeedback = false );
        ~Scope();
        Scope( const Scope& ) = delete;
        Scope& operator=( const Scope& ) = delete;
        float Previous;
        bool PreviousFeedback;
    };
    bool CurrentHasMipFeedback();

    /** -TEXPRIOLOG: one log line per frame that loaded or deferred textures. */
    bool LogEnabled();

    struct Stats {
        uint32_t LoadedFrame = 0;     // loads this frame
        uint32_t DeferredFrame = 0;   // loads pushed to a later frame this frame
        uint64_t LoadedTotal = 0;
        uint64_t DeferredFrames = 0;  // frames that deferred at least one load
        double SpentMs = 0.0;         // this frame
        double AvgLoadMs = 0.0;
    };
    Stats GetStats();
}
