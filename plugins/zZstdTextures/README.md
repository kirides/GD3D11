# zZstdTextures (Union plugin)

Lets Gothic 1 (1.08k) and Gothic 2 NotR (2.6) load compiled textures (`_COMPILED/<NAME>-C.TEX`) whose pixel data is
a GZTX envelope (zstd frames, optional GACL shuffle; see `Shared/TextureZstd.h`). Such files have the normal 36-byte
ZTEX header with format **90**, which is not a `zTRnd_TextureFormat` in either game (the enum ends at DXT5 = 14),
so a game without this plugin never mistakes them for one of its own formats.

Make them with `tools/TexZstd`: `TexZstd --tex -o <out> <dir with -C.TEX or .DDS>`.

## What it does

Hooks `zCTextureFileFormatInternal` (addresses from the Union SDK name lists):

| | G1 1.08k | G2A 2.6 |
|---|---|---|
| ReadHeader | 0x005C7A30 | 0x005F2560 |
| ReadData | 0x005C7A90 | 0x005F25C0 |
| LoadTexture(zFILE&, zCTextureExchange*) | 0x005C7D10 | 0x005F2840 |

LoadTexture reads the header inline, so it is hooked too. For format 90 the hooks replace the format with one the
engine can use and decode the mips ZenGin asks for into the texture exchange:

- BC1 / BC2 stay compressed (DXT1 / DXT3); mips under 4x4 are dropped, as `zCTex_D3D` refuses them.
- Everything else (BC3, BC4, BC5, BC7, uncompressed) is decoded on the CPU to ARGB_4444 (with alpha) or RGB_565.
  `zCTex_D3D` builds surfaces only for those, DXT1 and DXT3 (no DXT5, no 32-bit).

Other textures pass through to the original functions.

## With GD3D11

GD3D11 reads format 90 itself, at full quality and straight to the GPU. When this plugin is loaded it exports
`GzTex_Active()` (see `src/GzTex.h`), and GD3D11 then leaves the ZenGin path to it: the two never hook the same
functions twice.

## Build

`zZstdTextures.vcxproj` (Win32, v145, static CRT; vcpkg manifest with the x86-windows-static triplet for zstd and
DirectXTex). Union SDK 1.0m `Include` and `Lib` are in `Union/v1.0m`; the SDK's prebuilt build tools are not
needed and not included. Output: one DLL that imports only Windows and Union's `Shw32.dll`.

Install it like any Union plugin: put the DLL in `System/Autorun`, or pack it in a VDF under `System\Autorun`.
