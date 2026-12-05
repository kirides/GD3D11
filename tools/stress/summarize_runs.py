"""Summarise lifetime stress runs written by uaf_reload_runs.ps1.

usage: python -I summarize_runs.py OUT_DIR [--prefix reload_run] [--quote 20]

For every OUT_DIR/<prefix>N folder: API, driver result, reloads, private bytes (first sample, in game, end, peak),
error lines, LifetimeCheck lines, EngineLifetime warnings by kind, wrappers with no or a stale vob handle,
device-removed hangs (0x887A0006) with their DRED lines, and crash dumps. Then a per-API table, and every distinct
error / LifetimeCheck / EngineLifetime / DRED line (addresses masked) with how often it was seen.
"""
import argparse, csv, json, re, sys
from collections import Counter, defaultdict
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument('out_dir')
ap.add_argument('--prefix', default='reload_run')
ap.add_argument('--quote', type=int, default=20, help='max distinct lines quoted per category')
a = ap.parse_args()

LEVEL = re.compile(r'^\[[\d:.]+\] ([A-Z]) ')
ENGINE_KINDS = {
    'held_destroyed_vob': re.compile(r'EngineLifetime: .* held vob .* after the engine destroyed it'),
    'retired_wrapper_on_list': re.compile(r'EngineLifetime: retired vob wrapper .* still on'),
    'light_info_outlived': re.compile(r'EngineLifetime: light info .* outlived its light'),
}
MASK = re.compile(r'\b(0x)?[0-9A-Fa-f]{8,16}\b|\b\d{3,}\b')


def mem_rows(path):
    """mem.csv rows as (time, private_mb). Older samplers wrote German decimal commas (8 fields per row)."""
    rows = []
    try:
        lines = path.read_text('utf-8', 'replace').splitlines()[1:]
    except OSError:
        return rows
    for line in lines:
        f = line.split(',')
        try:
            if len(f) == 5:
                rows.append((f[0], float(f[2])))
            elif len(f) == 8:
                rows.append((f[0], float(f[2] + '.' + f[3])))
        except ValueError:
            pass
    return rows


def ingame_time(soak):
    m = re.search(r'^\[(\d\d:\d\d:\d\d)\] in game after', soak, re.M)
    return m.group(1) if m else None


runs = sorted((p for p in Path(a.out_dir).glob(a.prefix + '*') if p.is_dir() and p.name[len(a.prefix):].isdigit()),
              key=lambda p: int(p.name[len(a.prefix):]))
if not runs:
    sys.exit(f'no {a.prefix}N folders in {a.out_dir}')

per_api = defaultdict(list)
distinct = defaultdict(Counter)
print(f"{'run':<14}{'api':<8}{'result':<34}{'reloads':>8}{'priv MB first/ingame/end/peak':>32}"
      f"{'E':>5}{'LC':>5}{'held':>6}{'retir':>6}{'light':>6}{'nohdl':>6}{'stale':>6}{'hang':>5}{'dmp':>5}")
for rd in runs:
    res = {}
    try:
        res = json.loads((rd / 'result.json').read_text('utf-8'))
    except (OSError, ValueError):
        pass
    log_path = rd / 'Log_full.txt' if (rd / 'Log_full.txt').exists() else rd / 'Log.txt'
    try:
        log = log_path.read_text('utf-8', 'replace').splitlines()
    except OSError:
        log = []
    soak = (rd / 'soak.txt').read_text('utf-8', 'replace') if (rd / 'soak.txt').exists() else ''
    errs = [l for l in log if (m := LEVEL.match(l)) and m.group(1) == 'E']
    lc = [l for l in log if 'LifetimeCheck' in l]
    eng = [l for l in log if 'EngineLifetime:' in l]
    kinds = {k: sum(1 for l in eng if r.search(l)) for k, r in ENGINE_KINDS.items()}
    nohdl = sum(1 for l in log if 'no vob handle' in l)
    stale = sum(1 for l in log if re.search(r'vob handle is stale|stale (vob )?handle', l))
    hang = [l for l in log if '887A0006' in l.upper() or 'DEVICE_HUNG' in l.upper() or 'DEVICE_REMOVED' in l.upper()]
    dred = [l for l in log if 'DRED' in l and 'breadcrumbs enabled' not in l]
    dumps = [p.name for p in rd.iterdir() if p.suffix.lower() == '.dmp']
    mem = mem_rows(rd / 'mem.csv')
    t_in = ingame_time(soak)
    m_in = next((v for t, v in mem if t_in and t >= t_in), None)
    pm = (mem[0][1], m_in, mem[-1][1], max(v for _, v in mem)) if mem else None
    api = res.get('api', '?')
    r = {'run': rd.name, 'api': api, 'result': res.get('result', '?'), 'reloads': res.get('reloads_done', 0),
         'tried': res.get('reloads_tried', 0), 'mem': pm, 'E': len(errs), 'LC': len(lc), **kinds,
         'nohdl': nohdl, 'stale': stale, 'hang': len(hang), 'dumps': dumps}
    per_api[api].append(r)
    for cat, lines in (('error', errs), ('LifetimeCheck', lc), ('EngineLifetime', eng), ('hang/DRED', hang + dred)):
        for l in lines:
            body = l.split('| ', 1)[-1]
            distinct[cat][MASK.sub('#', body)] += 1
    ms = '/'.join('-' if v is None else f'{v:.0f}' for v in pm) if pm else '-'
    print(f"{rd.name:<14}{api:<8}{r['result'][:33]:<34}{r['reloads']:>4}/{r['tried']:<3}{ms:>32}"
          f"{r['E']:>5}{r['LC']:>5}{kinds['held_destroyed_vob']:>6}{kinds['retired_wrapper_on_list']:>6}"
          f"{kinds['light_info_outlived']:>6}{nohdl:>6}{stale:>6}{r['hang']:>5}{len(dumps):>5}")

print('\nper API:')
for api, rs in per_api.items():
    clean = sum(1 for r in rs if r['result'].startswith('exited, code=0x0'))
    tot = lambda k: sum(r[k] for r in rs)
    mems = [r['mem'] for r in rs if r['mem']]
    mtxt = (f"in game {min(m[1] or m[0] for m in mems):.0f}-{max(m[1] or m[0] for m in mems):.0f} MB, "
            f"end {min(m[2] for m in mems):.0f}-{max(m[2] for m in mems):.0f}, peak max {max(m[3] for m in mems):.0f}"
            if mems else 'no mem samples')
    print(f"  {api}: {len(rs)} runs, {clean} clean exit 0, reloads {tot('reloads')}/{tot('tried')}, "
          f"E {tot('E')}, LifetimeCheck {tot('LC')}, held {tot('held_destroyed_vob')}, "
          f"retired {tot('retired_wrapper_on_list')}, light {tot('light_info_outlived')}, no handle {tot('nohdl')}, "
          f"stale {tot('stale')}, hangs {tot('hang')}, dumps {sum(len(r['dumps']) for r in rs)}; {mtxt}")

for cat, c in distinct.items():
    if not c:
        continue
    print(f'\ndistinct {cat} lines ({len(c)}; addresses/numbers masked as #):')
    for text, n in c.most_common(a.quote):
        print(f'  {n:>5}x  {text}')
