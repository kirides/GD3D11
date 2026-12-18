#pragma once
#include <cstdint>
#include <map>
#include <vector>
#include <DirectXMath.h>

class zCVob;
template <class T> class zCTree;
struct WorldMeshSectionInfo;
struct FogZoneConstantBuffer;

/** Gothic's fog zones (zCZoneZFog vobs, default zones excluded), snapshotted by value when a world loads.
    Zones never move in game, so no vob pointer is kept: nothing here can outlive its vob. */
namespace FogZones {
    struct Zone {
        DirectX::XMFLOAT3 Min;
        DirectX::XMFLOAT3 Max;
        DirectX::XMFLOAT3 Color;   // fogColor, 0..1
        float FogRange;            // fogRangeCenter: Gothic's far plane deep inside the zone
        float InnerRange;          // innerRangePerc: full effect inside this fraction of the ellipsoid
        bool FadeOutSky;
        bool OverrideColor;        // the zone tints the fog (else Gothic only shortens the far plane)
        bool Volume;               // drawn as mist: it tints, or pulls the far plane in to kVolumeMaxRange
        float GroundY;             // typical world mesh height under the zone; the mist thins out above it
        float SubtractLight;       // share of sun and sky light the zone removes (vob name *_SUB<percent>), 0 = none
    };

    /** Zones without a tint that keep a far plane beyond this widen the view (mountain tops) rather than fog it. */
    constexpr float kVolumeMaxRange = 8000.0f;

    /** Replaces the list; logs every zone under -FOGZONELOG. The world mesh gives each zone its ground height. */
    void Collect( zCTree<zCVob>* vobTree, const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections );
    /** Re-reads the zones when a zone vob was added or removed, or once a second for zones scripts change in place. Main thread. */
    void Update( zCTree<zCVob>* vobTree, const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections );
    /** A zone vob entered or left the world: the next Update re-reads at once. */
    void MarkDirty();
    bool IsFogZone( zCVob* vob );
    void Reset();
    const std::vector<Zone>& All();

    /** Gothic's zCZone::GetCamPosWeight: 0 at the centre, 1 on and outside the box's inscribed ellipsoid. */
    float CamPosWeight( const Zone& z, const DirectX::XMFLOAT3& camPos );

    /** How far the camera is inside the colour-overriding zones, eased like ProcessZoneList's colour blend
        (0 outside, 1 deep inside); -1 when the camera is in no such zone's box. */
    float OverrideEntryWeight( const DirectX::XMFLOAT3& camPos );

    /** Up to maxCount Volume zone indices (darkening zones with darkening) whose ellipsoid comes within maxDistance of
        camPos, nearest first. */
    uint32_t SelectNear( const DirectX::XMFLOAT3& camPos, float maxDistance, uint32_t* outIndices, uint32_t maxCount,
        bool darkening = false );

    /** Light a darkening zone leaves at p; CPU mirror of Shaders/include/FogZoneSub.h. */
    float SubLightAt( const Zone& z, const DirectX::XMFLOAT3& p );

    /** The kFogZoneMaxSub darkening zones nearest camPos as shader slots (Shaders/include/FogZoneSub.h, amount 0 =
        unused), for every renderer's lit passes. Returns the light they leave at camPos. */
    float FillSubSlots( const DirectX::XMFLOAT3& camPos, DirectX::XMFLOAT4* centerAmount, DirectX::XMFLOAT4* invRadiusInner );

    /** Light the darkening zones leave at the camera (1 = none, or zones off); auto exposure divides it out. */
    float SubLightAtCamera();

    /** The volume pass constants of this frame for every renderer. Returns the mist zone count; the composite also
        runs with 0 while cb.FZ_SubCamera < 1 (the camera is inside a darkening zone). Leaves FZ_NoiseIndex to the backend. */
    uint32_t FillConstants( FogZoneConstantBuffer& cb );
}
