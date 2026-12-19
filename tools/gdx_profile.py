#!/usr/bin/env python3
"""Attribute GDX_Fixes -GDXPROFILE samples (System\\GDX_Fixes_profile.bin) to ZenGin functions.

  python tools/gdx_profile.py <System dir> [--from S] [--to S] [--top 30] [--game g2|g1]

Self time per exe function (Union's Names_*.hpp symbol dump), samples in other modules per module, and for each
exe function how much of its code is x87 (fld/fmul/fsqrt/...) and whether it calls __ftol.
"""
import argparse, bisect, os, re, struct, sys
from collections import Counter

NAMES = {'g2': r'B:\D\Dev\g2addon\work\ZenGin\Gothic_II_Addon\Names_G2A.hpp',
         'g1': r'B:\D\Dev\g2addon\work\ZenGin\Gothic_I_Classic\Names_G1.hpp'}
EXE = {'g2': 'Gothic2.exe', 'g1': 'GothicMod.exe'}
FTOL = {'g2': 0x007D0F48, 'g1': None}


def load_names(path):
    addrs, names = [], []
    for line in open(path, encoding='latin1'):
        m = re.match(r'0x([0-9A-F]{8}) (.*)', line)
        if not m or m.group(2).startswith('<'):
            continue
        addrs.append(int(m.group(1), 16)); names.append(m.group(2).strip())
    return addrs, names


def short(name):
    m = re.search(r'([\w:~`\'<>]+(?:operator\S*)?)\(', name)
    return m.group(1) if m else name[:80]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('system'); ap.add_argument('--from', dest='t0', type=float, default=0)
    ap.add_argument('--to', dest='t1', type=float, default=1e9); ap.add_argument('--top', type=int, default=30)
    ap.add_argument('--game', default='g2')
    a = ap.parse_args()
    data = open(os.path.join(a.system, 'GDX_Fixes_profile.bin'), 'rb').read()
    samples = [s for s in struct.iter_unpack('<5I', data) if a.t0 * 1000 <= s[0] < a.t1 * 1000]
    mods = []
    for line in open(os.path.join(a.system, 'GDX_Fixes_profile_modules.txt')):
        b, sz, n = line.split(None, 2); mods.append((int(b, 16), int(sz, 16), n.strip()))
    addrs, names = load_names(NAMES[a.game])
    if a.game == 'g1':
        FTOL['g1'] = next((ad for ad, n in zip(addrs, names) if n == '__ftol'), None)
    import pefile, capstone
    pe = pefile.PE(os.path.join(a.system, EXE[a.game]), fast_load=True)
    img = pe.get_memory_mapped_image(); base = pe.OPTIONAL_HEADER.ImageBase
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    exe_end = base + pe.OPTIONAL_HEADER.SizeOfImage

    per_fn, per_mod, x87_at = Counter(), Counter(), Counter()
    for t, eip, *_ in samples:
        if base <= eip < exe_end:
            i = bisect.bisect_right(addrs, eip) - 1
            per_fn[i] += 1
            ins = next(md.disasm(img[eip - base:eip - base + 16], eip), None)
            if ins and ins.mnemonic.startswith('f') and ins.mnemonic not in ('fnop',):
                x87_at[i] += 1
        else:
            per_mod[next((n for b, sz, n in mods if b <= eip < b + sz), '?')] += 1
    n = len(samples)
    dur = (samples[-1][0] - samples[0][0]) / 1000 if samples else 0
    exe_total = sum(per_fn.values())
    print(f'{n} samples over {dur:.1f} s; exe {exe_total} ({100*exe_total/max(n,1):.1f}%)')
    print('\nother modules:')
    for m, c in per_mod.most_common(12):
        print(f'  {100*c/n:5.1f}%  {m}')
    print(f'\ntop {a.top} exe functions (self time); x87 = share of the function\'s instructions that are x87, '
          'at-x87 = share of its samples sitting on an x87 instruction')
    print(f'  {"%all":>5} {"%exe":>5}  {"x87":>4} {"at-x87":>6} ftol  address     function')
    for i, c in per_fn.most_common(a.top):
        start = addrs[i]; end = addrs[i + 1] if i + 1 < len(addrs) else start + 0x400
        end = min(end, start + 0x4000)
        total = x87 = 0; ftol = False
        for ins in md.disasm(img[start - base:end - base], start):
            total += 1
            if ins.mnemonic.startswith('f') and ins.mnemonic != 'fnop':
                x87 += 1
            if ins.mnemonic == 'call' and FTOL[a.game] and ins.op_str == hex(FTOL[a.game]):
                ftol = True
        print(f'  {100*c/n:5.1f} {100*c/max(exe_total,1):5.1f}  {100*x87/max(total,1):3.0f}% {100*x87_at[i]/c:5.0f}%  '
              f'{"yes " if ftol else "    "}  0x{start:08X}  {short(names[i])}')


if __name__ == '__main__':
    main()
