#pragma once
#include <cstdint>
#include <vector>

class zCPolygon;
class zFILE_VDFS;

/** The lightmaps an indoor world was compiled with (chunk 0xB026 of its ZEN). ZenGin's own loader stays patched out
    (HookedFunctions.cpp): this reads them into the layers of one texture array instead. Outdoor worlds: nothing. */
namespace CompiledLightmaps {
    constexpr uint32_t kLayerSize = 256;
    constexpr uint32_t kMaxLayers = 256;   // PackVertex's 8 bits

    /** ZenGin's mesh loader reached the chunk; `file` stands at its data and is left there. */
    void OnMeshChunk( zFILE_VDFS* file );
    /** ZenGin's mesh loader assigns lightmap `index` to `polygon`. */
    void OnPolygon( const zCPolygon* polygon, int index );
    /** ConvertWorldMesh: what the loader read since the last call is the current world's from now on. */
    void BeginWorld();
    void Reset();

    /** x = layer + 1 + u, y = v. False when the polygon has no lightmap. */
    bool GetUV( const zCPolygon* polygon, const XMFLOAT3& position, float2& uv );
    /** The light at `position` on the polygon, 0..1 as stored. */
    bool Sample( const zCPolygon* polygon, const XMFLOAT3& position, XMFLOAT3& light );
    /** GetUV's result in the far field's per-vertex format: both top bits set, which no RGB9E5 irradiance reaches. */
    uint32_t PackVertex( const float2& uv );

    /** Changes with the current world's texels; 0 layers = none. */
    uint32_t GetGeneration();
    uint32_t GetNumLayers();
    /** B5G6R5, kLayerSize squared per layer. Handed over once per generation, for the upload. */
    std::vector<uint16_t> TakeTexels();
}
