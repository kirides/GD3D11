# Zstd textures (GZTX)

Smaller texture files that load straight into the GPU texture. A GZTX file holds the same BCn or uncompressed pixels
as a DDS, cut into zstd frames of at most 256 KiB. BC1, BC3, BC4 and BC5 data is optionally GACL-shuffled first, which
makes it compress better. The format is defined in `Shared/TextureZstd.h`.

There are two kinds of file:

| File | Where | Read by |
|---|---|---|
| `<name>.ZTX` | beside a replacement `.DDS` (normal, material and height maps in `system\GD3D11\Textures\replacements\...`) | GD3D11 (D3D11, D3D12, Vulkan) |
| `<NAME>-C.TEX` with ZTEX format **90** | `_WORK\DATA\TEXTURES\_COMPILED\`, loose or in a VDF, like any compiled texture | GD3D11, or the original renderer with the `zZstdTextures` Union plugin |

A `.ZTX` file takes priority over a `.DDS` of the same name in the same folder.

## Making them: TexZstd

`tools\TexZstd` builds a single static x64 exe with no DLLs:

```
TexZstd [options] <file|folder|@list>...
  -o <dir>       output folder (mirrors input folders); default: beside the input
  --tex          write ZenGin -C.TEX containers (format 90) instead of .ZTX files
  -l <level>     zstd level (default: GACL's choice by frame size, 12-18)
  -j <threads>   files in parallel (default: CPU count)
  --no-shuffle   no GACL shuffle (plain zstd)
  --bler <0..1>  LOSSY block entropy reduction (off by default)
  --verify       decode every output again and compare with the input pixels
  --dry-run      convert in memory, write nothing
  --force        convert even when the output is newer than the input
  -q             only failures and the summary
```

How the tool handles inputs:

- Folders are searched recursively.
- An output that is newer than its input is skipped.
- `-C.TEX` inputs (the game's DXT1/DXT3/16-bit/32-bit compiled textures) become format-90 `-C.TEX` files and need `-o`.

Some typical results at level 19 with shuffle, as a share of the input size:

| Input | Output |
|---|---|
| DXT1 `-C.TEX` | 71 % |
| DXT3 `-C.TEX` | 29 % |
| BC7 DDS | 78 % |
| BC4 normal/height DDS | 90 % |
| BC5 normal DDS | 94 % |

Levels above 19 gain nothing. `--bler` trades quality for size (see the PSNR line in the summary). It is off by default.

## Loading in GD3D11

The setting is `Zstd textures (.ZTX)` in the advanced settings (CTRL+F11), or `[Debug] ZstdTextures`:

| Value | Meaning |
|---|---|
| 0 | `.ZTX` replacement maps are ignored |
| 1 | `.ZTX` replacement maps are decoded on the CPU |
| 2 | Default. On D3D12, `.ZTX` replacement maps go through DirectStorage; other APIs decode on the CPU, as with 1 |

The setting governs only the `.ZTX` replacement maps. Format-90 `-C.TEX` files always load, because the game has no other copy of those textures.

### DirectStorage

DirectStorage 1.4 is used on D3D12 only:

- It reads loose files, decodes zstd on the GPU, reverses the GACL shuffle and writes straight into the texture.
- Loads are batched: workers enqueue and move on, one Submit per 32 textures or 16 MB (or within 2 ms), at most
  256 textures / 96 MB in flight. A completion thread checks each texture's status as the fence passes; until then
  the texture is not bound (`GfxTexture::ContentReady`).
- `dstorage.dll` and `dstoragecore.dll` are loaded at run time from `system\GD3D11\DirectStorage\`. Without them, the CPU path is used.
- A failed request falls back to the CPU decode. The failure is logged with the adapter and driver version.
- After four failures, DirectStorage is switched off for the session.

On Vulkan, DirectStorage could only write to memory, with the zstd decode done on the CPU, so it would gain nothing over our own reader.

### Command-line switches

- `-NOZTX`: ignore `.ZTX` files.
- `-NODSTORAGE`: never use DirectStorage.
- `-GLIVETEXTURES`: check every replacement map on disk each time a texture loads, so files and folders added while the
  game runs are found. Without it, the loose replacement folders are listed once per launch. Applies to `.DDS` too.

### Format-90 `-C.TEX` files

- **With texture streaming on**, the streamer loads them at full quality in their own format (BC1 to BC7), straight into the GPU texture.
- **With texture streaming off**, they go through ZenGin's own texture path, the same way the plugin handles them (see below).

### Log lines

`ZstdTextures (...)` lines in `Log.txt` count `.ZTX` loads per path. They are written every 10 s while loading, when a world finishes loading, and at shutdown.

`ZTEX format 90 (...)` lines count the `-C.TEX` loads.

## The original renderer: zZstdTextures

`plugins\zZstdTextures` is a Union plugin (SDK 1.0m) for Gothic 1 1.08k and Gothic 2 NotR 2.6. It hooks three methods of `zCTextureFileFormatInternal`: `ReadHeader`, `ReadData` and `LoadTexture`.

What happens to each format:

- BC1 and BC2 are passed through as DXT1 and DXT3. Mips smaller than 4x4 are dropped.
- Every other format is decoded on the CPU to ARGB_4444 (with alpha) or RGB_565.

Those four are the only formats `zCTex_D3D` builds surfaces for; it has no DXT5 and no 32-bit format.

Format 90 is free in both games: `zTRnd_TextureFormat` ends at DXT5 = 14. ZenGin itself does not check the format, though: a game with neither the plugin nor GD3D11 misreads these files and can crash. Ship them only together with one of the two.

GD3D11 checks for the plugin's `GzTex_Active` export. When the plugin is loaded, GD3D11 leaves ZenGin's path to it. The streamer still loads these files itself.

See `plugins\zZstdTextures\README.md` for the build and installation steps.
