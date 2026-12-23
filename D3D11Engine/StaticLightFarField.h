#pragma once
#include <cstdint>
#include <memory>
#include <vector>

struct VobInfo;
struct SkeletalVobInfo;
struct ExVertexStruct;
class zCVob;

/** The static point lights' contribution beyond StaticLightNearRadius, baked at world load: irradiance per
    wrapped world vertex (RGB9E5, GPU vertex order) and per VOB (VobInfo::FarFieldColor), occluded by the world
    mesh, static VOBs and usable furniture (beds, stoves, chests; not doors). Lights in the bake
    (VobLightInfo::FarFieldBaked) fade out per pixel as this fades in. */
class StaticLightFarField {
public:
    StaticLightFarField();
    ~StaticLightFarField();

    /** ConvertWorldMesh, after wrapping: the wrapped vertices' normals. `indoorWorld`: their colors are ZenGin's
        lightStatic, kept as the bake (see UsesEngineLight). */
    void CaptureWorldVertices( const std::vector<ExVertexStruct>& wrapped, bool indoorWorld );
    /** World unload: drops everything and clears the lights' flags. */
    void Reset();
    /** End of world load, main thread: bake (or read the cache) for these VOBs and non-NPC models. */
    void Bake( const std::vector<VobInfo*>& vobs, const std::vector<SkeletalVobInfo*>& models );
    /** Once per frame, main thread: true when Bake() should run again (setting switched on, or a baked light
        was removed, moved or switched off). Rate-limited. */
    bool NeedsRebake();
    /** Bake again on the next frame, ignoring the cache file. */
    void RequestRebake();

    /** Baked data present and the setting on. */
    bool IsActive() const;
    /** Indoor world (mine, dungeon): the bake is the light the world was compiled with, at every distance. It is the
        whole static lighting there, darkness included, so covered surfaces take no flat ambient. */
    bool UsesEngineLight() const { return m_EngineLight && IsActive(); }
    /** Ambient strength while UsesEngineLight(); surfaces outside the bake scale it by GroundLevel. */
    static float EngineAmbient();
    /** 0..1: the compiled light under a VOB (characters, moved objects), relative to EngineAmbient(). */
    static float GroundLevel( zCVob* vob );
    /** While UsesEngineLight(): the light on a moving VOB (display color, w = its direction for the shaders), and as
        a FarFieldColor. */
    static XMFLOAT4 MoverLight( zCVob* vob );
    static uint32_t MoverFarField( zCVob* vob );
    /** The same for any VOB: a static one gets the static lamps that reach it (traces rays). */
    static uint32_t VobFarField( zCVob* vob );
    /** Bumped whenever the baked data changes. */
    uint32_t GetVersion() const { return m_Version; }
    const std::vector<uint32_t>& GetVertexIrradiance() const { return m_VertexIrradiance; }

    /** The lit shaders' crossfade band from the settings; invFade 0 when inactive. */
    static void Crossfade( bool active, float& nearRadius, float& invFade );

    /** Instance color for a VOB: green stays the ground light, the other bytes carry the far field when active. */
    static uint32_t ComposeInstanceColor( uint32_t groundColor, uint32_t farFieldColor, bool active ) {
        if ( !active ) return groundColor;
        const bool compiled = ( farFieldColor >> 30 ) == 1u;   // its green byte is the light's direction
        return compiled ? farFieldColor : ( groundColor & 0x0000FF00u ) | farFieldColor;
    }

private:
    struct Impl;
    std::unique_ptr<Impl> m;
    std::vector<uint32_t> m_VertexIrradiance;
    uint32_t m_Version = 0;
    bool m_EngineLight = false;
};

StaticLightFarField& GetStaticLightFarField();
