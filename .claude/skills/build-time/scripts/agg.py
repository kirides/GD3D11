import json, sys, glob, collections, os, re

root = sys.argv[1]
topn = int(sys.argv[2]) if len(sys.argv) > 2 else 45
files = [f for f in glob.glob(root + '/D3D11Engine/CMakeFiles/D3D11Engine.dir/**/*.json', recursive=True)
         if not f.endswith('.pch.json')]
BS = chr(92)
inc = collections.Counter(); exc = collections.Counter(); cnt = collections.Counter()
tot = collections.Counter(); inst = collections.Counter(); tu = []
who = collections.defaultdict(collections.Counter)  # header -> includer counts


def norm(p):
    p = os.path.normpath(p.replace(BS, '/')).replace(BS, '/')
    m = re.search(r'GD3D11/D3D11Engine/(.*)', p)
    if m:
        return m.group(1)
    m = re.search(r'(Include/[^/]*/(um|ucrt|shared|winrt)/.*|MSVC/[^/]*/include/.*|vcpkg_installed/[^/]*/include/.*)', p)
    return m.group(1) if m else p


for f in files:
    d = json.load(open(f))['traceEvents']
    stack = {}; spans = []
    for e in d:
        n = e.get('name')
        if n == 'Source':
            if e['ph'] == 'b':
                stack.setdefault(e['id'], []).append((e['ts'], e['args']['detail']))
            elif e['ph'] == 'e':
                ts, det = stack[e['id']].pop(); spans.append((ts, e['ts'], norm(det)))
        elif n and n.startswith('Total '):
            tot[n] += e['dur'] / 1e6
        elif n in ('InstantiateClass', 'InstantiateFunction') and 'dur' in e:
            det = re.sub(r'<.*', '<>', e['args']['detail']); inst[n[11:] + ' ' + det] += e['dur'] / 1e6
        if n == 'ExecuteCompiler' and 'dur' in e:
            tu.append((e['dur'] / 1e6, f))
    spans.sort(key=lambda s: (s[0], -s[1]))
    st = []
    for s in spans:
        while st and st[-1][1] <= s[0]:
            st.pop()
        dur = (s[1] - s[0]) / 1e6
        inc[s[2]] += dur; cnt[s[2]] += 1; exc[s[2]] += dur
        if st:
            exc[st[-1][2]] -= dur
            who[s[2]][st[-1][2]] += 1
        else:
            who[s[2]]['<TU>'] += 1
        st.append(s)

print('TUs', len(files), 'total compile s', round(sum(t for t, _ in tu), 1))
for k, v in sorted(tot.items(), key=lambda x: -x[1])[:12]:
    print(f'{v:8.1f} {k}')
print('--- inclusive header cost: incl s, count, excl s')
for k, v in inc.most_common(topn):
    top = ', '.join(f'{a}x{c}' for a, c in who[k].most_common(3))
    print(f'{v:7.1f} {cnt[k]:4d} {exc[k]:7.1f}  {k}   <- {top}')
print('--- exclusive header cost')
for k, v in exc.most_common(30):
    print(f'{v:7.1f} {cnt[k]:4d}  {k}')
print('--- templates')
for k, v in inst.most_common(30):
    print(f'{v:7.1f} {k[:130]}')
print('--- slowest TUs')
for t, f in sorted(tu, reverse=True)[:15]:
    print(f'{t:6.1f} {os.path.basename(f)}')
