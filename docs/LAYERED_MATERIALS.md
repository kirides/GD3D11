# Layered materials

Blend a second texture ("layer") over a Gothic material, controlled by a mask. Typical uses are moss on a wall,
dirt at the foot of a cliff or snow on rock, without touching the original texture or the world meshes.

- Works on **D3D11, D3D12 and Vulkan**, in Gothic 1 and Gothic 2. D3D11 blends colour and normal map but has no ORM maps
  (see below). The original ZenGin draws only the base material.
- Switch: `Layered Materials` in the F11 settings menu, `MaterialLayers` in the settings API. On by default.
- Applies to world geometry, static VOBs and meshes alike.

## Where the files go

One JSON file per material, in `Gothic(2)\system\GD3D11\Materials\`:

```
system\GD3D11\Materials\<MATERIAL NAME>.json
```

The file is found by the **material name**, not by the texture name. This is the name of the `zCMaterial` as it appears in the
world or mesh (for example `OWODWALL_01`). ZenGin shares one material per name, so a single file covers every polygon that
uses it. Matching is case-insensitive, and characters that cannot appear in a file name (`\ / : * ? " < > |`, spaces) are written as `_`.

To find the name of a material, aim the camera at it and use the automation command `pick` (see below), which prints `mat=NAME`.

## File format

```json
{
  "layer": {
    "texture": "MOSS_01",
    "mask": "WALLMASK_01",
    "maskChannel": "r",
    "uvScale": 4.0,
    "maskUvScale": 1.0,
    "contrast": 1.0
  }
}
```

| Field | Default | Meaning |
|---|---|---|
| `texture` | required | The layer texture, without extension, as Gothic would load it (VDF or `_compiled`). Its alpha is the mask when no `mask` is set. A file without it is ignored. |
| `mask` | none | A second texture whose value decides where the layer shows: white is layer, black is base. Without one, the layer texture's alpha is used. |
| `maskChannel` | `"r"` | Which channel of the mask is read: `r`, `g`, `b` or `a`. Anything else counts as `r`. |
| `uvScale` | `1.0` | Multiplies the material's UV for the layer texture. Larger values tile the layer more finely. Clamped to 1/64 to 64. |
| `maskUvScale` | `1.0` | The same for the mask. Clamped to 1/64 to 64. |
| `contrast` | `1.0` | Sharpens the mask around 0.5. `1` is the mask as it is, higher gives a harder edge, `0` blends everything at 50%. Clamped to 0 to 64. |

Texture names are case-insensitive. Numbers must be real JSON numbers. A missing or wrong-typed number falls back to its default.

### What the layer replaces

Where the mask is white, the layer replaces the base's colour, its shading normal and its roughness/metallic/AO. The layer texture
brings its own replacement maps: a `_NORMAL` map and an `_ORM`-family map next to it are picked up like they are for any other
texture. Without a normal map the layer takes the surface's geometric normal, and without an ORM map the base's
material values stay. D3D11 has no ORM maps: there the layer replaces colour and normal only.

## Editing and reloading

The files are read at startup and when a world loads. While the game runs, `matlayers reload` rereads them, so you can tune a
layer and see the result immediately. Without the automation interface, change a file and load a world or restart the game.
Invalid files are skipped and logged to the GD3D11 log with the JSON error position, so check there if a layer does not appear.

The automation commands (game started with `-GAUTOMATION`, see the `game-automation` skill):

- `matlayers reload` rereads `system\GD3D11\Materials\*.json` and answers `OK <n> files`.
- `pick` reports `tex=` and `mat=` for the surface under the crosshair, which is the name to use as the file name.

## Tips

- Keep the mask a grayscale texture and use `maskUvScale` below `uvScale` for large soft patches over fine detail.
- A texture with a useful alpha channel (a moss texture with ragged edges, for example) needs no separate mask.
- A material with no layer file costs nothing extra.
