#!/usr/bin/env python3
"""Checks every GDX_Fixes address against real game exes on disk.

Reads the tables in GDX_Fixes/Fixes/*.cpp and *.h: arrays named k<Name>_G2[] / k<Name>_G1[] of Code
({ address, "original bytes"sv }) or BytePatch ({ address, "original"sv, "replacement"sv }). For each exe given
(or found under the usual install folders), identifies the game from the PE link timestamp + image size (as
GdxCore.cpp does), maps each address to its file offset through the section headers and compares the bytes.
Also checks that a BytePatch's two strings have the same length and that no two patches of one game overlap.

  python tools/gdx_fixes_verify.py [exe ...] [--markdown]

Exit code 1 on any mismatch. Needs `pip install pefile`.
"""
import glob
import os
import re
import sys

import pefile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAMES = {(0x3F966D87, 0x752000): 'G2', (0x3CCE9C48, 0x66F000): 'G1'}   # GdxCore.cpp CurrentGame()

ARRAY = re.compile(r'constexpr\s+(Code|BytePatch)\s+k(\w+?)_(G1|G2)\[\]\s*=\s*\{(.*?)\n\s*\};', re.S)
ENTRY = re.compile(r'\{\s*(0x[0-9A-Fa-f]+)\s*,\s*"((?:\\x[0-9A-Fa-f]{2})*)"sv(?:\s*,\s*"((?:\\x[0-9A-Fa-f]{2})*)"sv)?', re.S)


def unescape(s):
    return bytes(int(h, 16) for h in re.findall(r'\\x([0-9A-Fa-f]{2})', s))


def load_tables():
    rows = []   # (fix, table, game, address, expected, replacement or None)
    for path in sorted(glob.glob(os.path.join(ROOT, 'GDX_Fixes', 'Fixes', '*.*'))):
        if not path.endswith(('.cpp', '.h')):
            continue
        fix = os.path.splitext(os.path.basename(path))[0]
        text = open(path, encoding='utf-8').read()
        for kind, name, game, body in ARRAY.findall(text):
            body = re.sub(r'"\s+"', '', body)   # adjacent string literals, as the compiler joins them
            for addr, expected, replacement in ENTRY.findall(body):
                rows.append((fix, f'k{name}_{game}', game, int(addr, 16), unescape(expected),
                             unescape(replacement) if kind == 'BytePatch' else None))
    return rows


def default_exes():
    found = []
    for pattern in ('B:/D/Spiele/*/System/Gothic2*.exe', 'B:/D/Spiele/*/System/GothicMod*.exe'):
        found += glob.glob(pattern)
    for var in ('G2_SYSTEM_PATH', 'G1_SYSTEM_PATH'):
        if os.environ.get(var):
            found += glob.glob(os.path.join(os.environ[var], 'Gothic2.exe')) + glob.glob(os.path.join(os.environ[var], 'GothicMod.exe'))
    seen, out = set(), []
    for p in found:
        key = os.path.normcase(os.path.realpath(p))
        if key not in seen:
            seen.add(key)
            out.append(p)
    return out


def read_va(pe, va, n):
    rva = va - pe.OPTIONAL_HEADER.ImageBase
    for s in pe.sections:
        if s.VirtualAddress <= rva < s.VirtualAddress + max(s.Misc_VirtualSize, s.SizeOfRawData):
            off = s.PointerToRawData + (rva - s.VirtualAddress)
            if rva - s.VirtualAddress + n > s.SizeOfRawData:
                return None   # not backed by file data (packed or bss)
            return pe.__data__[off:off + n]
    return None


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    markdown = '--markdown' in sys.argv
    rows = load_tables()
    problems = 0

    for game in ('G1', 'G2'):
        spans = sorted((r[3], r[3] + len(r[4]), r[0]) for r in rows if r[2] == game and r[5] is not None)
        for (a0, a1, f0), (b0, b1, f1) in zip(spans, spans[1:]):
            if b0 < a1:
                print(f'OVERLAP {game}: {f0} 0x{a0:08X}-0x{a1:08X} and {f1} 0x{b0:08X}')
                problems += 1
    for r in rows:
        if r[5] is not None and len(r[4]) != len(r[5]):
            print(f'SIZE {r[0]} 0x{r[3]:08X}: original {len(r[4])} bytes, replacement {len(r[5])}')
            problems += 1

    exes = args or default_exes()
    results = {}   # (fix, game, addr) -> {exe: result}
    columns = []
    for exe in exes:
        pe = pefile.PE(exe, fast_load=True)
        game = GAMES.get((pe.FILE_HEADER.TimeDateStamp, pe.OPTIONAL_HEADER.SizeOfImage))
        label = os.path.relpath(exe, 'B:/D/Spiele') if exe.replace('\\', '/').startswith('B:/D/Spiele') else exe
        laa = 'LAA' if pe.FILE_HEADER.Characteristics & 0x20 else 'no LAA'
        print(f'detect {label}: {game or "unknown"} (link time 0x{pe.FILE_HEADER.TimeDateStamp:08X}, image size '
              f'0x{pe.OPTIONAL_HEADER.SizeOfImage:X}, {laa}, header checksum 0x{pe.OPTIONAL_HEADER.CheckSum:08X})')
        if not game:
            continue
        columns.append(label)
        for fix, table, g, addr, expected, _ in rows:
            if g != game:
                continue
            data = read_va(pe, addr, len(expected))
            ok = 'ok' if data == expected else ('no file data' if data is None else 'MISMATCH ' + data.hex())
            if ok != 'ok':
                problems += 1
            results.setdefault((fix, g, addr, expected), {})[label] = ok

    if markdown:
        print('| Fix | Game | Address | Original bytes | ' + ' | '.join(columns) + ' |')
        print('|---|---|---|---|' + '---|' * len(columns))
    for (fix, game, addr, expected), per in results.items():
        shown = expected.hex() if len(expected) <= 8 else expected[:8].hex() + f'.. ({len(expected)} B)'
        cells = [per.get(c, '-') for c in columns]
        if markdown:
            print(f'| {fix} | {game} | 0x{addr:08X} | {shown} | ' + ' | '.join(cells) + ' |')
        else:
            print(f'{fix:22} {game} 0x{addr:08X} {shown:28} ' + '  '.join(cells))
    print(f'{len(rows)} entries, {len(columns)} exes: {", ".join(columns)}')
    print('all match' if problems == 0 else f'{problems} problems')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
