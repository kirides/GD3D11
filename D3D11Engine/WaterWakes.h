#pragma once
#include <cstdint>
#include <vector>
#include <DirectXMath.h>

/** Characters that wade or swim, as disturbance sources for the D3D12/Vulkan water ripple simulation
    (D3D12Engine/D3D12WaterRipples.cpp).

    Where the data comes from: ZenGin's zCCollObjectCharacter::FindFloorWaterCeiling (hooked in WaterSwim.cpp)
    measures floor, water surface and ceiling under a test location. Its callers in zCollisionObjectMiscChar.cpp
    pass the vob position (the model's centre, not its feet): MarkSpatialStateAsUninited and the uninited/failed
    paths of DoCollisionDetection use the current position, TestHardCollisions the candidate position of this
    frame's move, possibly several times per frame (wall slide retries), into a local state that is copied into
    m_oSpatialState only if the move is accepted. Every call of one collision pass is for the same character, and
    the last one of the pass is the position the character ends up at (accepted candidate, or the old position
    after a rejected one), so each collision object keeps only its latest sample of the frame. A collision object
    is not moved by anything else, so the object pointer identifies the character.

    All calls happen on the game thread; Update/Sources are called by the renderer once per frame. */
namespace WaterWakes {
    struct Source {
        float x, z;        // world position
        float radius;      // world units
        float strength;    // 0..1, from the horizontal speed
        float pulse;       // 0..1, one-off ring for a character that just fell into the water
        float waterY;
    };

    /** From the FindFloorWaterCeiling hook: the result for one call. Only calls that found water are passed. */
    void Record( const void* collisionObject, const DirectX::XMFLOAT3& testLocation, float waterY, float floorY );

    /** Once per rendered frame: turns this frame's samples into sources around the camera. */
    void Update( float dt, const DirectX::XMFLOAT3& camera );

    /** This frame's sources, nearest to the camera first, at most kMaxSources. */
    const std::vector<Source>& Sources();

    /** Seconds since the last frame that had a source (large when there never was one). */
    float SecondsSinceLastSource();

    /** Bumped by Clear(); the GPU field starts over when it changes. */
    uint32_t Generation();

    /** World change / vobs reset: forgets every character. */
    void Clear();

    constexpr size_t kMaxSources = 32;
    constexpr float kMaxDistance = 3200.0f;   // world units from the camera (xz)
}
