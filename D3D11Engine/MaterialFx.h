#pragma once
#include "Types.h"
#include <functional>
#include <vector>

class zCMaterial;
class zCTexture;

// ZenGin's per-material stages on top of the base texture: texAniMap UV scroll (every material group,
// zCMaterial::ApplyTexAniMapping), vertex waves (zCPolygon::ApplyMorphing) and, on objects, the
// environmentalMapping overlay and the detail texture (zRenderManager.cpp). Water-shaded water keeps its own
// TexCoord2 scroll and vertex-color waves.
namespace MaterialFx {
    // D3D12: a material's slot in the MaterialFx table rides in the bindless diffuse index's top 16 bits;
    // 0 = none. Every shader reading a diffuse index masks with kDiffuseSlotMask.
    constexpr uint32_t kSlotShift = 16;
    constexpr uint32_t kDiffuseSlotMask = 0x0000FFFFu;
    constexpr uint32_t kMaxSlots = 4096;

    // Mirrors Shaders/D3D12/include/MaterialFx.hlsl. Entry 0 carries the frame globals instead.
    struct Entry {
        float ScrollU, ScrollV;
        float EnvStrength;      // < 0: additive (water); entry 0: GothicAPI::GetRoomEnvLight
        float DetailScale;      // 0 = no detail texture
        uint32_t DetailSlot;
        uint32_t EnvCubeSlot;   // entry 0: the reflection cube, 0xFFFFFFFF = env mapping off
        float EnvGlobal;        // entry 0: GetObjectEnvGlobal; else GetItemEnvFactor
        float WaveTimeMs;       // entry 0: this frame's wave clock
        float Wave[4];          // see GetWave; entry 0: [0] = the previous frame's wave clock, [1] = 1 when objects wave too
        // Blend layer (MaterialLayers: system\GD3D11\Materials\<material name>.json), all 0 without one
        // Entry 0: LayerDiffuse / LayerMask = ZenGin's env texture for objects / water, 0xFFFFFFFF = the cube
        uint32_t LayerDiffuse;  // the blend texture's SRV slot, 0 = no layer
        uint32_t LayerMask;     // the mask's SRV slot, 0xFFFFFFFF = the blend texture's alpha is the mask
        uint32_t LayerNormal;   // the blend texture's normal map, 0xFFFFFFFF = none (flat)
        uint32_t LayerOrm;      // the blend texture's ORM slot, packed like MatOrmIndex (format in the top bits)
        float LayerUvScale;     // layer uv = material uv * this
        float LayerMaskUvScale; // mask uv = material uv * this
        float LayerContrast;    // mask weight sharpened around 0.5 (1 = as painted)
        uint32_t LayerMaskChannel;   // 0..3 = r, g, b, a of the mask
    };
    static_assert( sizeof( Entry ) == 80, "must match MaterialFx.hlsl and Shaders/MaterialFx.h" );

    /** What resolveTexture gives FillTable: bindless slots of a texture and of its replacement maps. */
    struct TextureSlots {
        uint32_t Diffuse = UINT32_MAX;   // UINT32_MAX = not resident yet
        uint32_t Normal = UINT32_MAX;    // UINT32_MAX = no normal map
        uint32_t Orm = UINT32_MAX;       // packed like MatOrmIndex; the default ORM when the texture has none
    };

    /** This frame's UV offset; false (offset untouched) when the material doesn't scroll. */
    bool GetOffset( zCMaterial* mat, float2& offset );

    /** The env overlay strength of an object material, negative when additive; 0 without env mapping or with it off. */
    float GetEnvStrength( zCMaterial* mat );

    /** Registers a material of a metal or glass item (VobInfo::UpdateItemEnv), so it gets a table slot. */
    void AddItemMaterial( zCMaterial* mat );

    /** How much of an item's env strength (VobInfo::ItemEnv) this material of it takes, by material group as in
        oCItem::Render; negative when additive, 0 for materials of no such item or with env mapping off. */
    float GetItemEnvFactor( zCMaterial* mat );

    /** Sky-fog luma times the user strength, 0 with env mapping off: ZenGin's stage alpha is strength * this. */
    float GetEnvGlobal();

    /** GetEnvGlobal for objects: always the outdoor sky, wherever the camera is (indoor objects' own light is near 0),
        times the time of day, which ZenGin's object light carries and the baked light in the shaders lacks. */
    float GetObjectEnvGlobal();

    /** ZenGin's env texture (zEnvMapTextureName / zWaterEnvMapTextureName in Gothic.ini), loaded on first use in a
        world and kept for the session; nullptr before that, with the sky picture chosen or a missing texture. Main thread. */
    zCTexture* GetEnvTexture( bool water );

    /** Whether the last FillTable held a material with a blended env overlay. */
    bool HasEnvObjects();

    /** Whether the material has a waveMode the non-water shaders animate. Ignores settings, so it is stable. */
    bool HasWaves( zCMaterial* mat );

    /** Whether a non-waving world material shares vertices with a waving one. ZenGin moves each shared zCVertex,
        so those vertices move with the waving material; its table entry's Wave.x is -1 and the world shaders look
        up the vertex's wave source (GetWorldWaveSources). */
    bool IsWaveBorder( zCMaterial* mat );

    /** HasWaves or IsWaveBorder: the world VS moves some of the material's vertices, so it needs the material. */
    bool HasVertexMotion( zCMaterial* mat );

    /** The waving materials' table slot of every wrapped world vertex, two 16-bit slots per element (vertex 2n in
        the low half), 0 = the vertex follows its own material. Empty when no non-waving material borders a
        waving one. The version changes with every SetWorldWaveSources. */
    const std::vector<uint32_t>& GetWorldWaveSources();
    uint32_t GetWorldWaveSourcesVersion();

    /** WorldConverter: `sources[v]` = the waving material that moves wrapped world vertex v, nullptr = none.
        `border` = the non-waving materials owning such vertices. Replaces the previous world's set. */
    void SetWorldWaveSources( const std::vector<zCMaterial*>& sources, const std::vector<zCMaterial*>& border );

    /** { max amplitude, grid size, zTFFT time scale, 1 = wall mode (pushes x and z) } of a waving material;
        false when it doesn't wave or WaterWaves is off. */
    bool GetWave( zCMaterial* mat, float4& wave );

    /** The wave clock (total ms) of this frame and of the previous one, for motion vectors. Main thread. */
    void GetWaveTimes( float& nowMs, float& prevMs );

    /** The material's detail texture and its uv scale; nullptr when it has none or detail textures are off. */
    zCTexture* GetDetailTexture( zCMaterial* mat, float& scale );

    /** `diffuseSlot` with the material's table slot packed in; unchanged when it has no stage. Thread-safe. */
    uint32_t PackDiffuseIndex( uint32_t diffuseSlot, zCMaterial* mat );

    /** Refreshes the first `count` entries; resolveTexture gives the bindless slots of a detail or layer texture
        (Diffuse UINT32_MAX = not resident). Returns whether they differ from the previous call. Main thread. */
    bool FillTable( Entry* table, uint32_t& count, uint32_t envCubeSlot, const std::function<TextureSlots( zCTexture* )>& resolveTexture );

    void OnMaterialDeleted( zCMaterial* mat );
}
