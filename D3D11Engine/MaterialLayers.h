#pragma once
#include <cstdint>
#include <string>
#include <string_view>

class zCMaterial;
class zCTexture;

// Layered materials: a material named NAME gets a blend layer from system\GD3D11\Materials\NAME.json,
//   { "layer": { "texture": "MOSS_01", "mask": "WALLMASK_01", "maskChannel": "r",
//                "uvScale": 4.0, "maskUvScale": 1.0, "contrast": 1.0 } }
// texture = the blend texture (it brings its own _NORMAL/_ORM replacement maps), mask = where it shows (white = layer;
// without one the blend texture's alpha is the mask), maskChannel r|g|b|a, uvScale/maskUvScale multiply the material's
// uv, contrast sharpens the mask around 0.5. Keyed by the material, not its texture: ZenGin shares one zCMaterial per
// name, so one file covers every polygon of that material in worlds and meshes. D3D11 blends colour and normal map
// (no ORM maps); ZenGin draws the base only.
namespace MaterialLayers {
    struct Layer {
        std::string Texture;
        std::string Mask;              // empty = the blend texture's alpha
        uint32_t MaskChannel = 0;      // 0..3 = r, g, b, a
        float UvScale = 1.0f;
        float MaskUvScale = 1.0f;
        float Contrast = 1.0f;
    };

    /** Rescans system\GD3D11\Materials\*.json. Main thread (startup, world load, automation 'matlayers reload'). Returns
        the number of valid files. Re-resolves the GPU materials so a material that gains or loses a layer follows. */
    int Reload();

    /** Whether the material has a layer file. Any thread: a cached name lookup, no file access. */
    bool Has( zCMaterial* mat );

    /** The material's layer and its textures (zCTexture::Load on first use, held for the session). Main thread. */
    bool Resolve( zCMaterial* mat, Layer& layer, zCTexture*& texture, zCTexture*& mask );

    /** "NAME" -> the file stem: upper case, characters not allowed in a path replaced by '_'. Empty for an empty name. */
    std::string FileStem( std::string_view materialName );

    void OnMaterialDeleted( zCMaterial* mat );
}
