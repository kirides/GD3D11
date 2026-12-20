#!/usr/bin/env python3
"""Summarize a gpuprofile_ab.ps1 result folder: median -GPUTIMERS zones per API / variant / spot.

usage: python tools/gpuprofile_extract.py RESULT_DIR [--baseline VARIANT]

RESULT_DIR holds one folder per launch, named <api>_<variant>_r<rep> (written by gpuprofile_run.py: Log.txt,
spots.txt, meta.json, <spot>.png). For every spot the GPU-zone blocks (logged every 5 s) that lie completely inside the
spot's measurement window are kept; per launch the median over those blocks is taken, then the median over the
launches (repeats) of the same API + variant. Writes into RESULT_DIR:
  zones_long.csv   api,variant,rep,spot,block,zone,ms      (every block, every zone path; for your own analysis)
  summary.csv      api,variant,spot,metric,median,min,max,n_launches
  SUMMARY.md       key metrics side by side with the delta to the baseline variant, launch checks, image diffs
Metrics (GPU ms per frame unless noted): frame (whole GPU frame), fps and cpu (ms/frame, main thread), shadows (csm
cull + sun cascades + point shadow cubes + rain shadow map), prepass (Depth Prepass), visgbuf (Visibility buffer
G-buffer), lit (Lit Geometry Pass, contains the resolves when they are on), resolves (world + VOB + skeletal resolve),
ao (SSAO / XeGTAO zones), water (contains rtwater), fog, rtshadows (Ray-traced shadows), ddgi (DDGI), ssgi (SSGI),
rtscene (Ray tracing scene: TLAS build + instances), rtwater (Water ray tracing, inside water), post (everything at
the top level that is none of the above).
Image diffs need Pillow + numpy (skipped otherwise).
"""
import argparse, csv, json, re, statistics as st
from collections import defaultdict
from pathlib import Path

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('result_dir')
ap.add_argument('--baseline', default='', help='variant the others are compared with (default: the first one seen)')
a = ap.parse_args()
R = Path(a.result_dir)

TS = re.compile(r'^\[(\d\d):(\d\d):(\d\d(?:\.\d+)?)\]')
HEAD = re.compile(r'GPU zones: (\d+) frames, ([\d.]+) fps, CPU ([\d.]+) ms/frame')
ZONE = re.compile(r'GPU zones:\s+([\d.]+) ms (\s*)(.+?)(?: \(x[\d.]+\))?$')
SWAP = re.compile(r'swapchain created \((\d+)x(\d+)\)', re.I)
METRICS = ['frame', 'fps', 'cpu', 'shadows', 'prepass', 'visgbuf', 'lit', 'resolves', 'ao', 'water', 'fog', 'rtshadows', 'ddgi', 'ssgi', 'rtscene',
           'rtwater', 'post']
TOP = {'csm cull': 'shadows', 'Sun Shadow Cascade': 'shadows', 'Point Shadows (cubes)': 'shadows', 'RainShadowmap': 'shadows',
       'Depth Prepass': 'prepass', 'Visibility buffer G-buffer': 'visgbuf', 'Lit Geometry Pass': 'lit',
       'Water visibility': 'water', 'DrawWaterSurfaces': 'water', 'SSR history capture (gated)': 'water',
       'Fog Setup': 'fog', 'Fog Composition': 'fog',
       'Ray-traced shadows': 'rtshadows', 'DDGI': 'ddgi', 'SSGI': 'ssgi', 'Ray tracing scene': 'rtscene'}
RESOLVES = {'Visibility buffer world resolve', 'Visibility buffer VOB resolve', 'Visibility buffer skeletal resolve'}


def sec(h, m, s):
    return int(h) * 3600 + int(m) * 60 + float(s)


def parse_stamp(t):
    h, m, s = t.split(':')
    return sec(h, m, s)


def blocks(lines):
    """[(t0, t1, {zone path: ms, '#fps':, '#cpu':})] in log order."""
    out, cur, stack = [], None, []
    for ln in lines:
        m = TS.match(ln)
        if not m:
            continue
        t = sec(*m.groups())
        h = HEAD.search(ln)
        if h:
            n, fps = int(h.group(1)), float(h.group(2))
            cur = {'#t1': t, '#t0': t - n / fps if fps > 0 else t, '#fps': fps, '#cpu': float(h.group(3)), 'z': {}}
            out.append(cur)
            stack = []
            continue
        z = ZONE.search(ln)
        if not z or cur is None or abs(t - cur['#t1']) > 1.0:
            continue
        depth = len(z.group(2)) // 2
        name = z.group(3).strip()
        stack = stack[:depth] + [name]
        path = ' / '.join(stack)
        cur['z'][path] = cur['z'].get(path, 0.0) + float(z.group(1))
    return out


def metrics(b):
    m = {k: 0.0 for k in METRICS}
    m['fps'], m['cpu'] = b['#fps'], b['#cpu']
    for path, ms in b['z'].items():
        parts = path.split(' / ')
        if len(parts) == 1:
            name = parts[0]
            if name == 'frame':
                m['frame'] += ms
            elif name in TOP:
                m[TOP[name]] += ms
            elif re.search(r'SSAO|GTAO|HBAO', name):
                m['ao'] += ms
            else:
                m['post'] += ms
        if parts[-1] in RESOLVES:
            m['resolves'] += ms
        if parts[-1] == 'Water ray tracing':
            m['rtwater'] += ms
    return m


launches = []   # dicts: dir, api, variant, rep, meta, swap, per spot -> [metric dicts], per spot -> [blocks]
for d in sorted(p for p in R.iterdir() if p.is_dir() and (p / 'meta.json').exists()):
    mm = re.match(r'^(.+?)_(.+)_r(\d+)$', d.name)
    if not mm:
        continue
    api, variant, rep = mm.group(1), mm.group(2), int(mm.group(3))
    meta = json.loads((d / 'meta.json').read_text(encoding='utf-8'))
    log = (d / 'Log.txt').read_text(encoding='utf-8', errors='replace').splitlines() if (d / 'Log.txt').exists() else []
    sw = [f'{x}x{y}' for x, y in SWAP.findall('\n'.join(log))]
    bl = blocks(log)
    spots = {}
    if (d / 'spots.txt').exists():
        for ln in (d / 'spots.txt').read_text(encoding='utf-8').splitlines():
            p = ln.split()
            if len(p) == 4 and p[1] == 'measure':
                t0, t1 = parse_stamp(p[2]), parse_stamp(p[3])
                spots[p[0]] = [b for b in bl if b['#t0'] >= t0 - 0.05 and b['#t1'] <= t1 + 0.05]
    launches.append({'dir': d, 'api': api, 'variant': variant, 'rep': rep, 'meta': meta, 'swap': sw, 'spots': spots,
                     'errors': sum(1 for ln in log if re.search(r'DEVICE_HUNG|DEVICE_REMOVED|VK_ERROR_DEVICE_LOST', ln))})

if not launches:
    raise SystemExit(f'no launch folders in {R}')
apis = list(dict.fromkeys(L['api'] for L in launches))
variants = list(dict.fromkeys(L['variant'] for L in launches))
spot_names = list(dict.fromkeys(s for L in launches for s in L['spots']))
base = a.baseline or variants[0]

# ---- long CSV ------------------------------------------------------------------------------------------------------
with open(R / 'zones_long.csv', 'w', newline='', encoding='utf-8') as f:
    w = csv.writer(f)
    w.writerow(['api', 'variant', 'rep', 'spot', 'block', 'zone', 'ms'])
    for L in launches:
        for spot, bl in L['spots'].items():
            for i, b in enumerate(bl):
                w.writerow([L['api'], L['variant'], L['rep'], spot, i, '#fps', f"{b['#fps']:.2f}"])
                w.writerow([L['api'], L['variant'], L['rep'], spot, i, '#cpu_ms', f"{b['#cpu']:.3f}"])
                for path, ms in b['z'].items():
                    w.writerow([L['api'], L['variant'], L['rep'], spot, i, path, f'{ms:.4f}'])

# ---- medians: per launch (over blocks), then over launches ---------------------------------------------------------
per = defaultdict(list)   # (api, variant, spot, metric) -> [launch medians]
for L in launches:
    for spot, bl in L['spots'].items():
        if not bl:
            continue
        ms = [metrics(b) for b in bl]
        for k in METRICS:
            per[(L['api'], L['variant'], spot, k)].append(st.median(x[k] for x in ms))


def med(api, var, spot, k):
    v = per.get((api, var, spot, k))
    return st.median(v) if v else None


with open(R / 'summary.csv', 'w', newline='', encoding='utf-8') as f:
    w = csv.writer(f)
    w.writerow(['api', 'variant', 'spot', 'metric', 'median', 'min', 'max', 'n_launches'])
    for (api, var, spot, k), v in sorted(per.items()):
        w.writerow([api, var, spot, k, f'{st.median(v):.4f}', f'{min(v):.4f}', f'{max(v):.4f}', len(v)])

# ---- image diffs ---------------------------------------------------------------------------------------------------
try:
    import numpy as np
    from PIL import Image

    def imgdiff(x, y):
        p = np.asarray(Image.open(x).convert('RGB'), dtype=np.int16)
        q = np.asarray(Image.open(y).convert('RGB'), dtype=np.int16)
        if p.shape != q.shape:
            return 'size differs'
        d = np.abs(p - q).max(axis=2)
        return f'mean {d.mean():.2f}, >8: {100 * (d > 8).mean():.2f}%, >32: {100 * (d > 32).mean():.2f}%'
except ImportError:
    imgdiff = None

# ---- markdown ------------------------------------------------------------------------------------------------------
md = [f'# GPU profile A/B: {R.name}', '']
m0 = launches[0]['meta']
md += [f'- Launches: {len(launches)}; APIs: {", ".join(apis)}; variants: {", ".join(variants)} (baseline **{base}**)',
       f'- Settings per variant: ' + '; '.join(
           f'**{v}** = `{" ".join(next(L["meta"]["set"] for L in launches if L["variant"] == v))}`' for v in variants),
       f'- Per spot: {m0.get("settle")} s settle, {m0.get("dwell")} s measured; numbers are medians over the 5 s '
       'GPU-zone blocks of a launch, then the median over launches; [min..max] over launches.',
       '- GPU ms per frame; fps and cpu (main thread ms/frame) come from the same blocks. -GPUTIMERS itself costs '
       'Vulkan ~0.6 ms CPU per frame, so compare variants within one API.', '']
md += ['## Launch checks', '', '| launch | result | swapchain | blocks per spot | device lost |', '|---|---|---|---|---|']
for L in launches:
    md.append(f"| {L['dir'].name} | {L['meta'].get('result')} | {', '.join(L['swap']) or '?'} | "
              f"{', '.join(f'{s}:{len(b)}' for s, b in L['spots'].items()) or '-'} | {L['errors'] or ''} |")
md.append('')
if len({s for L in launches for s in L['swap']}) > 1:
    md += ['**Warning: the launches did not all render at the same back-buffer size.**', '']

KEY = ['frame', 'fps', 'cpu', 'prepass', 'visgbuf', 'lit', 'resolves', 'shadows', 'ao', 'water', 'fog', 'rtshadows',
       'ddgi', 'ssgi', 'rtscene', 'rtwater', 'post']
for api in apis:
    md += [f'## {api}', '']
    for spot in spot_names:
        md += [f'### {spot}', '', '| metric | ' + ' | '.join(variants) + ' | ' +
               ' | '.join(f'{v} vs {base}' for v in variants if v != base) + ' |',
               '|---|' + '---|' * (len(variants) * 2 - 1)]
        for k in KEY:
            vals = {v: med(api, v, spot, k) for v in variants}
            if all(x is None or (x == 0 and k not in ('frame',)) for x in vals.values()):
                continue
            cells = []
            for v in variants:
                x = per.get((api, v, spot, k))
                cells.append(f'{st.median(x):.3f} [{min(x):.3f}..{max(x):.3f}]' if x else '-')
            deltas = []
            for v in variants:
                if v == base:
                    continue
                b, x = vals[base], vals[v]
                if b is None or x is None:
                    deltas.append('-')
                else:
                    rel = f' ({100 * (x - b) / b:+.1f}%)' if b > 0.0005 else ''
                    deltas.append(f'{x - b:+.3f}{rel}')
            md.append(f'| {k} | ' + ' | '.join(cells) + ' | ' + ' | '.join(deltas) + ' |')
        md.append('')
    # overview: frame per spot
md += ['## Overview: GPU frame ms (median)', '',
       '| api | spot | ' + ' | '.join(variants) + ' | ' + ' | '.join(f'{v} vs {base}' for v in variants if v != base) + ' |',
       '|---|---|' + '---|' * (len(variants) * 2 - 1)]
for api in apis:
    for spot in spot_names:
        vals = {v: med(api, v, spot, 'frame') for v in variants}
        cells = [f'{vals[v]:.3f}' if vals[v] is not None else '-' for v in variants]
        deltas = [(f'{100 * (vals[v] - vals[base]) / vals[base]:+.1f}%' if vals[v] and vals[base] else '-')
                  for v in variants if v != base]
        md.append(f'| {api} | {spot} | ' + ' | '.join(cells) + ' | ' + ' | '.join(deltas) + ' |')
md.append('')

if imgdiff:
    md += ['## Screenshots', '', 'Max channel difference per pixel. "same variant" = two launches of one variant: '
           'that is the noise floor (NPCs, wind, clouds move). A variant pair well above it is a real image change.', '',
           '| api | spot | pair | diff |', '|---|---|---|---|']
    for api in apis:
        for spot in spot_names:
            shots = {(L['variant'], L['rep']): L['dir'] / f'{spot}.png' for L in launches if L['api'] == api}
            shots = {k: p for k, p in shots.items() if p.exists()}
            reps = sorted({r for _, r in shots})
            for v in variants:
                if v != base and (base, reps[0] if reps else 0) in shots and (v, reps[0] if reps else 0) in shots:
                    r = reps[0]
                    md.append(f'| {api} | {spot} | {base} r{r} vs {v} r{r} | {imgdiff(shots[(base, r)], shots[(v, r)])} |')
            if len(reps) > 1 and (base, reps[0]) in shots and (base, reps[1]) in shots:
                md.append(f'| {api} | {spot} | same variant: {base} r{reps[0]} vs r{reps[1]} | '
                          f'{imgdiff(shots[(base, reps[0])], shots[(base, reps[1])])} |')
    md.append('')

(R / 'SUMMARY.md').write_text('\n'.join(md), encoding='utf-8')
print('\n'.join(md))
print(f'\nwrote {R / "SUMMARY.md"}, summary.csv, zones_long.csv')
