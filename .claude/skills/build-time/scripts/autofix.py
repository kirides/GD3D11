"""Builds with ninja -k 0, maps "incomplete/unknown type X" errors to the header defining X and adds the include.
Repeats until clean or no progress. Usage: autofix.py <build> [maxrounds]"""
import re, subprocess, sys, os, glob, collections

build = sys.argv[1]
rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 8
ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', 'D3D11Engine')).replace(chr(92), '/')
BS = chr(92)

# type/function name -> defining header (project headers only)
defs = {}
hdrs = [h for h in glob.glob(ROOT + '/**/*.h', recursive=True)
        if not re.search(r'[\\/](include|vendor|Detours|Shaders)[\\/]', h)]
for h in hdrs:
    rel = os.path.relpath(h, ROOT).replace(BS, '/')
    try:
        txt = open(h, encoding='utf-8', errors='ignore').read()
    except OSError:
        continue
    for m in re.finditer(r'^(?:class|struct|enum(?: class)?)\s+(?:__declspec\([^)]*\)\s*)?(\w+)\s*(?::[^;{]*)?\{', txt, re.M):
        defs.setdefault(m.group(1), rel)
    for m in re.finditer(r'^(?:inline\s+|static\s+|constexpr\s+)*[\w:<>*& ]+?\b(\w+)\s*\([^;{]*\)\s*(?:const\s*)?\{', txt, re.M):
        defs.setdefault(m.group(1), rel)
    for m in re.finditer(r'^\s*(?:using|typedef)\s+(\w+)\s*=', txt, re.M):
        defs.setdefault(m.group(1), rel)
    for m in re.finditer(r'^namespace\s+(\w+)', txt, re.M):
        defs.setdefault(m.group(1), rel)
override = {'SetDebugName': 'D3D11_Helpers.h'}
defs.update(override)

pat = re.compile(r"^(.*?):\d+:\d+: error: (?:.*?incomplete (?:result |return )?type '(?:const )?(?:struct |class )?([\w:]+)'"
                 r"|unknown type name '(\w+)'|use of undeclared identifier '(\w+)'|no (?:member|type) named '(\w+)' in namespace"
                 r"|.*?incomplete type '(?:const )?([\w:]+)' named in nested name specifier|no template named '(\w+)'"
                 r"|variable has incomplete type '(?:const )?(?:struct |class )?([\w:]+)'|field has incomplete type '(?:const )?([\w:]+)')")
for r in range(rounds):
    out = subprocess.run(['ninja', '-C', build, '-k', '0', 'D3D11Engine'], capture_output=True, text=True).stdout
    errs = [l for l in out.splitlines() if ': error: ' in l]
    if not errs:
        print('clean after', r, 'rounds'); break
    fixes = collections.defaultdict(set); unknown = collections.Counter()
    for l in errs:
        m = pat.match(l)
        if not m:
            unknown[l.split(': error: ')[-1][:100]] += 1; continue
        f = os.path.normpath(m.group(1).replace(BS, '/')).replace(BS, '/')
        name = next(g for g in m.groups()[1:] if g).split('::')[0]
        h = defs.get(name)
        if not f.startswith(ROOT) or re.search(r'/(zC|oC)\w*\.h$|/GothicAPI\.h$', f):
            unknown[f'HEADER {name} in {os.path.basename(f)}'] += 1; continue
        if not h or f.endswith(h):
            unknown[f'{name} in {os.path.basename(f)}'] += 1; continue
        fixes[f].add(h)
    if not fixes:
        print('no fixable errors'); [print('  ', k, v) for k, v in unknown.most_common(30)]; break
    for f, hs in fixes.items():
        for h in sorted(hs):
            subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), 'addinc.py'), h, f])
    if unknown:
        print('unmapped:', unknown.most_common(10))
