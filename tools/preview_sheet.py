#!/usr/bin/env python3
"""Packs the preview images of the F11 settings window into one texture.

  python tools/preview_sheet.py                 the images in tools/auto_out/previews replace or add tiles
  python tools/preview_sheet.py --drop A,B      also removes these images
  python tools/preview_sheet.py --extract DIR   writes every tile of the current sheet as a PNG

Writes blobs/Previews/previews.dds (BC1) and D3D11Engine/ImGuiPreviewSheet.h, which says where each image is in it.
Both belong together: commit them together and rebuild. tools/preview_shots.py calls this after taking pictures.

An image is <preview name>.png, 256 pixels wide (ImPreview::MaxWidth). Images without a PNG are taken from the current
sheet, block by block without loss, so a few can be retaken without having all the others. Equal images share one tile.

Needs ImageMagick (magick) and texconv (https://github.com/microsoft/DirectXTex) on the PATH.
"""
import argparse, hashlib, re, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PNGS = HERE / 'auto_out' / 'previews'
SHEET = HERE.parent / 'blobs' / 'Previews' / 'previews.dds'
HEADER = HERE.parent / 'D3D11Engine' / 'ImGuiPreviewSheet.h'
WIDTH, COLUMNS = 256, 16
BORDER = 2    # repeats the outermost pixels, so filtering and 4x4 blocks never mix two images


def run(*args):
    exe = shutil.which(args[0])
    if not exe:
        sys.exit(f'{args[0]} is not on the PATH')
    r = subprocess.run([exe, *map(str, args[1:])], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'{args[0]} failed: {r.stdout}{r.stderr}')


def tiles():
    """name -> (x, y, w, h) in the current sheet"""
    if not HEADER.exists() or not SHEET.exists():
        return {}
    found = re.findall(r'\{ "(.+?)", (\d+), (\d+), (\d+), (\d+) \}', HEADER.read_text(encoding='utf-8'))
    return {n: tuple(map(int, r)) for n, *r in found}


def extract(names, out):
    """Tiles of the current sheet as PNGs in `out`"""
    from PIL import Image
    if not names:
        return
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        run('texconv', '-nologo', '-y', '-ft', 'png', '-f', 'R8G8B8A8_UNORM', '-o', tmp, SHEET)
        with Image.open(Path(tmp) / f'{SHEET.stem}.png') as img:
            sheet = img.convert('RGB')
    where = tiles()
    for n in names:
        x, y, w, h = where[n]
        sheet.crop((x, y, x + w, y + h)).save(out / f'{n}.png')


def blocks(dds):
    """(header size, width in blocks) of a BC1 file with one mip"""
    h, w = struct.unpack_from('<II', dds, 12)
    return len(dds) - w * h // 2, w // 4


def build(drop=()):
    from PIL import Image
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        files = {p.stem: p for p in PNGS.glob('*.png') if p.stem not in drop}
        before, before_at = SHEET.read_bytes() if SHEET.exists() else b'', tiles()
        old = [n for n in before_at if n not in files and n not in drop]
        extract(old, tmp / 'old')
        files |= {n: tmp / 'old' / f'{n}.png' for n in old}
        if not files:
            sys.exit(f'no images in {PNGS}')

        same = {}   # picture -> [height, file, names]
        for n in sorted(files):
            with Image.open(files[n]) as img:
                if img.width != WIDTH:
                    sys.exit(f'{files[n]} is {img.width} pixels wide, expected {WIDTH}')
                key = hashlib.sha256(img.convert('RGB').tobytes()).digest()
                same.setdefault(key, [img.height, files[n], []])[2].append(n)

        # Rows of images of about the same height; both sides of every cell are whole 4x4 blocks
        order = sorted(same.values(), key=lambda t: (-t[0], t[2]))
        cell_w = WIDTH + 2 * BORDER
        args, where, y = ['magick'], {}, 0
        for i in range(0, len(order), COLUMNS):
            args.append('(')
            for c, (h, file, names) in enumerate(order[i:i + COLUMNS]):
                cell_h = -(-(h + 2 * BORDER) // 4) * 4
                args += ['(', file, '-virtual-pixel', 'edge', '-filter', 'Point', '-set', 'option:distort:viewport',
                         f'{cell_w}x{cell_h}-{BORDER}-{BORDER}', '-distort', 'SRT', '0', '+repage', ')']
                where |= {n: (c * cell_w + BORDER, y + BORDER, WIDTH, h) for n in names}
            args += ['-background', 'black', '-gravity', 'North', '+append', ')']
            y += -(-(order[i][0] + 2 * BORDER) // 4) * 4
        size = (min(len(order), COLUMNS) * cell_w, y)
        png = tmp / f'{SHEET.stem}.png'
        run(*args, '-background', 'black', '-gravity', 'West', '-append', '-alpha', 'off', '-strip', f'PNG24:{png}')
        with Image.open(png) as img:
            if img.size != size:
                sys.exit(f'the sheet is {img.size}, expected {size}')
        SHEET.parent.mkdir(parents=True, exist_ok=True)
        run('texconv', '-nologo', '-y', '-m', '1', '-f', 'BC1_UNORM', '-bc', 'ud', '-o', SHEET.parent, png)

    # Tiles without a PNG: their old blocks, instead of compressing them a second time
    dds = bytearray(SHEET.read_bytes())
    new_start, new_w = blocks(dds)
    for n in old:
        old_start, old_w = blocks(before)
        (ox, oy, w, h), (x, y, *_) = before_at[n], where[n]
        for row in range(-(-(h + 2 * BORDER) // 4)):
            src = old_start + (((oy - BORDER) // 4 + row) * old_w + (ox - BORDER) // 4) * 8
            dst = new_start + (((y - BORDER) // 4 + row) * new_w + (x - BORDER) // 4) * 8
            dds[dst:dst + cell_w * 2] = before[src:src + cell_w * 2]
    SHEET.write_bytes(dds)
    if struct.unpack_from('<II', SHEET.read_bytes(), 12) != size[::-1]:
        sys.exit(f'{SHEET} has the wrong size')

    rows = ''.join(f'    {{ "{n}", {x}, {y}, {w}, {h} }},\n' for n, (x, y, w, h) in sorted(where.items()))
    HEADER.write_text(f"""#pragma once
// Written by tools/preview_sheet.py together with blobs/Previews/previews.dds. Don't edit.
#include <cstdint>
#include <string_view>

namespace ImPreview {{
struct SheetTile {{ std::string_view Name; uint16_t X, Y, Width, Height; }};
inline constexpr int SheetWidth = {size[0]};
inline constexpr int SheetHeight = {size[1]};
inline constexpr SheetTile SheetTiles[] = {{
{rows}}};
}}
""", encoding='utf-8', newline='\r\n')
    print(f'{len(where)} images, {len(order)} tiles, {size[0]}x{size[1]}, {SHEET.stat().st_size / 2**20:.1f} MiB')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--drop', default='', help='image names, comma separated')
    p.add_argument('--extract', metavar='DIR')
    a = p.parse_args()
    if a.extract:
        extract(list(tiles()), Path(a.extract))
    else:
        build(set(filter(None, a.drop.split(','))))


if __name__ == '__main__':
    main()
