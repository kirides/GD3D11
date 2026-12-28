#pragma once
#include <cstdint>
#include <vector>
#include "EngineLifetime.h"
#include <DirectXMath.h>

/** Footprints in the ground snow and the snow/rain that characters carry, for every renderer: the footprint map's
    window and passes are planned by SnowTrackMap.h and run by D3D12Engine/D3D12SnowTracks.cpp or D3D11SnowTracks.cpp
    on the shared compute code (Shaders/include/SnowTracksCore.hlsl); Shaders/include/SnowSurface.hlsl shades both.

    Footprints. Every character within kTrackRange of the camera is followed through its foot nodes: the model's
    nodes named "...FOOT" with an L/R side ("BIP01 L FOOT"), and for four-legged bodies (bounding box longer than
    tall) the "...HAND" nodes as front feet. A node's world position is the vob's world matrix x model scale x the
    node chain (ZenGin's zCModel::GetTrafoNodeToModel / CalcNodeListBBoxWorld order). The floor under a foot is the
    plane of the vob's ground poly (zCVob::groundPoly: the static-world polygon straight below the vob, recomputed
    by zCVob::CalcGroundPoly whenever the vob moves; never a water poly). A foot touches down when its height above
    that floor drops to the lowest height it has had lately (+ a small margin) while it barely moves; that is one
    stamp, oriented along the body's heading, its weight rolled toward the toe when running or climbing and toward the
    heel when walking or going downhill. Its shape, size and depth come from a print profile picked by the
    model's name (HUMANS -> boot, ORC -> big bare foot, WOLF -> paw, SNAPPER -> three-toed claw, TROLL -> huge
    round sole, ...; see PrintProfileFor): length from the bounding box height times the profile's factor, width
    capped by the body's width. Unknown models fall back to a boot (two legs) or a paw (four). The foot must lift (or slide
    half a foot length) before it can stamp again. In deep snow a foot that swings low through the snow between two
    prints ploughs a shallow furrow behind it (PrintShape::Drag), so a slow walk leaves a dragged trail. No stamps while the cover is under kMinCover, on water, off the
    ground poly's plane by more than a quarter body height (on a bridge or a vob), or after a teleport.

    The prints fill in while snow falls and fade while the cover melts: FillClock() advances with the snowfall
    (and with every bit of cover that melts), and a print is gone once the clock moved one unit past its stamp,
    shallow parts first (the GPU stores clock + depth - 1 per texel, see SnowTrackMap.h).

    Actor weather. Characters within kActorRange keep a snow and a wetness value 0..1: snow builds while they stand
    in falling snow (exposure to the sky from the rain map, read back from the GPU for a few probe points over the
    character's head, 2-3 frames late), holds a while and then melts, slower under a roof; rain melts it fast and
    wets them, melting snow wets them a little, both dry slowly. The skeletal instance record carries the pair
    (ActorWeather) to the lit skinned shaders (D3D12: the skeletal instance record; D3D11: BoneTransformRange). D3D11
    takes the snow only (its wet look comes from the scene wetness).

    Nothing keeps an engine pointer across frames: characters are keyed by their EngineLifetime vob handle, read
    from the live SkeletalVobInfo each frame, and forgotten when they are not seen. Main thread only. */
class zCModel;
class zCVob;
class zCSoundFX;
struct SkeletalVobInfo;

namespace SnowTracks {
    /** The print a foot leaves (Shaders/include/SnowTracksCore.hlsl StPrintShape draws each). */
    enum class PrintShape : uint32_t {
        Boot = 0,      // humans: sole and heel
        BareFoot = 1,  // orcs, goblins, zombies: broad sole, heel and toes
        Paw = 2,       // wolves, shadowbeasts, rats, lurkers: a main pad and four toe pads
        Claw = 3,      // scavengers, snappers, demons, dragons: three long toes and a spur
        Hoof = 4,      // sheep, boars: two cloven halves
        Round = 5,     // trolls, golems: a huge round sole with blunt toes
        Bones = 6,     // skeletons: a narrow bony foot
        Drag = 7,      // a furrow a foot ploughs through deep snow between prints, or a body's trench through snow as geometry
    };

    struct Stamp {
        float x, z;          // centre of the print, world units
        float floorY;        // floor height under it
        float dirX, dirZ;    // heading, unit length (toe direction)
        float length, width; // world units
        float side;          // -1 left, +1 right (mirrors the sole)
        PrintShape shape = PrintShape::Boot;
        float depth = 1.0f;  // 0..1 of the full print depth: how hard the creature presses (its weight)
        float roll = 0.0f;   // where the weight lands: -1 heel (walking downhill), 0 even, +1 toe (running, uphill)
    };

    struct Probe {
        uint64_t key;        // the character (ActorKey)
        float x, y, z;       // top centre of the character's bounding box
        float radius;        // half the smaller horizontal extent: four more samples at this distance
    };

    /** Once per frame, before the skeletal instance records are written (frame open). */
    void Update();

    /** This frame's new stamps (nearest to the camera first, at most kMaxStamps). */
    const std::vector<Stamp>& Stamps();
    /** Monotonic fill clock in "print lifetimes"; see the header comment. */
    double FillClock();
    /** Bumped when every print must go (another world, vobs reset). */
    uint32_t Generation();
    /** True while footprints are wanted: setting on and some cover lies. */
    bool FootprintsActive();

    /** This frame's exposure probes, nearest first, at most kMaxProbes. */
    const std::vector<Probe>& Probes();
    /** The GPU's answer for a probe of an earlier frame: 0 = covered, 1 = open sky. */
    void ReportExposure( uint64_t key, float exposure );

    /** Packed (snow, wetness) as two halves (snow in the low 16 bits) for the skeletal instance record, or
        kNoActorWeather when the character is not simulated (the shader then uses the per-frame dusting). */
    uint32_t ActorWeather( const EngineLifetime::Handle& vob );
    /** Whether ActorWeather returns snow or wetness for any character. */
    bool AnyActorWeather();
    constexpr uint32_t kNoActorWeather = 0xFFFFFFFFu;

    /** How far this character sinks into the ground snow this frame, world units >= 0 (0 when not tracked). It
        stands in the snow where the ground shader puts snow (cover x sky exposure x slope x drift noise, the
        same function as include/SnowNoise.hlsl), times GroundSnowDepth, and only while a foot is on the floor;
        it eases in and out over a few tenths of a second. Constant within a frame (set by Update). */
    float ActorSink( const EngineLifetime::Handle& vob );

    /** A skeletal world matrix (ZenGin layout: translation in the last column) moved down by `sink`. Every
        consumer of a character's world matrix that must agree on depth uses it: the instance record (all passes),
        its attachments and the previous-frame copy for motion vectors. */
    inline DirectX::XMMATRIX SinkWorld( DirectX::XMMATRIX m, float sink ) {
        if ( sink != 0.0f ) m.r[1] = DirectX::XMVectorAdd( m.r[1], DirectX::XMVectorSet( 0.0f, 0.0f, 0.0f, -sink ) );
        return m;
    }

    /** A character's world matrix as every renderer draws it: the vob's world matrix x model scale, moved down by
        ActorSink. Constant within a frame, so the previous-frame copy for motion vectors uses it too. */
    DirectX::XMMATRIX SkeletalWorld( const SkeletalVobInfo* vi, zCModel* model );

    /** The ground snow cover the shaders see, 0..1: GetSnowCover x GroundSnowStrength while GroundSnow is on, else 0.
        Every renderer's snow (D3D12 ShadowCB, D3D11 SnowCB) and its rain-map gate read this one value. */
    float ShadedCover();

    /** The rest (bind) pose palette of a model, for the snow on characters (include/SnowSurface.hlsl SkinSnowRestMask
        decides from it where snow can sit, so it sticks to the body and never to a swinging limb): each node's
        model-space rest matrix, the chain of the proto nodes' default transforms in GetBoneTransforms' order and
        layout. Writes `count` matrices; minY/maxY = the nodes' height range (translation in the last column). */
    void RestPose( zCModel* model, uint32_t count, DirectX::XMFLOAT4X4* out, float& minY, float& maxY );

    /** Fires melt the ground snow around them: the nearest lit, warm, non-static lights that never moved (camp
        fires, braziers, wall torches; not carried torches, spells or Gothic's baked level lights). Each melts a
        circle that grows over kHeatMeltSeconds while it burns and snows over again in kHeatReturnSeconds once it is
        out. kMaxHeat entries for the shaders (include/SnowSurface.hlsl SnowHeatMelt): x, y, z = the light, w = the
        melted radius in world units, 0 = unused. Set by Update. */
    constexpr size_t kMaxHeat = 8;
    const DirectX::XMFLOAT4* HeatSources();
    /** SnowHeatMelt on the CPU: 0 = untouched .. 1 = melted bare, at a world position (without the edge noise). */
    float HeatMelt( float x, float y, float z );

    /** Gothic 2 ground step sound (zCModel::DoAniEvents): a varied snow crunch from Data\GD3D11_Snow.vdf when the
        character stands in the ground snow, else `original` (null = none). Main thread; see SnowTracks.cpp. */
    zCSoundFX* StepSound( zCVob* actor, zCSoundFX* original, int matGroup );
    /** Patches the ground-sound pick in zCModel::DoAniEvents (Gothic 2 only; elsewhere nothing). */
    void HookStepSounds();

    /** World change / vobs reset: forgets every character, every print and every fire. */
    void Clear();

    inline uint64_t ActorKey( const EngineLifetime::Handle& h ) { return ( static_cast<uint64_t>( h.Gen ) << 32 ) | h.Index; }

    constexpr float kTrackRange = 2500.0f;   // characters this close to the camera (xz) leave prints
    constexpr float kActorRange = 4000.0f;   // ... and gather snow
    constexpr size_t kMaxStamps = 64;
    constexpr size_t kMaxProbes = 64;
    constexpr float kMinCover = 0.02f;
    constexpr float kDeepPrintScale = 1.0f / 12.0f;   // cover x GroundSnowDepth at which prints reach their widest
    constexpr float kHeatRange = 6000.0f;             // fires this close to the camera melt snow
    constexpr float kHeatMeltSeconds = 40.0f;         // a lit fire clears its circle in this time ...
    constexpr float kHeatReturnSeconds = 240.0f;      // ... and the snow closes it again in this time after it went out
    constexpr float kStepSnowMin = 0.35f;             // ground snow (0..1) under a character before its steps crunch
    constexpr float kStepRunSpeed = 260.0f;           // world units / s: faster steps use the run crunches
}
