"""Attribute fine-grained trace events (ParseClass, Instantiate*, ...) to the innermost Source span."""
import json, sys, collections, os, re, subprocess, time

BS = chr(92)
build, name = sys.argv[1], sys.argv[2]
focus = sys.argv[3:]  # header name substrings to detail
cmds = subprocess.run(['ninja', '-C', build, '-t', 'commands', 'D3D11Engine'], capture_output=True, text=True).stdout.splitlines()
if name.startswith('hdr:'):
    hdrs = name[4:].split('+'); name = 'hdr'
    src = os.path.abspath(os.path.join(build, 'attrib_hdr.cpp'))
    open(src, 'w').write(''.join(f'#include "{x}"\n' for x in hdrs))
    cmd = [l for l in cmds if re.search(r'[\\/]D3D11PFX_Blur\.cpp\s*$', l)][0]
    cmd = re.sub(r'-c \S+$', lambda m: '-c ' + src, cmd)
else:
    cmd = [l for l in cmds if re.search(r'[\\/]' + re.escape(name) + r'\.cpp\s*$', l)][0]
out = 'attrib_' + name + '.obj'
cmd = re.sub(r'-o \S+\.obj', lambda m: '-o ' + out + ' -ftime-trace -ftime-trace-granularity=10', cmd)
cmd = cmd.replace(' -ftime-trace-granularity=200', '')
t = time.time(); subprocess.run(cmd, cwd=build); print('compile', round(time.time() - t, 2))
d = json.load(open(os.path.join(build, out[:-4] + '.json')))['traceEvents']


def norm(p):
    p = os.path.normpath(p.replace(BS, '/')).replace(BS, '/')
    m = re.search(r'GD3D11/D3D11Engine/(.*)', p)
    return m.group(1) if m else p.split('/include/')[-1]


stack = {}; spans = []
for e in d:
    if e.get('name') == 'Source':
        if e['ph'] == 'b':
            stack.setdefault(e['id'], []).append((e['ts'], e['args']['detail']))
        elif e['ph'] == 'e':
            ts, det = stack[e['id']].pop(); spans.append((ts, e['ts'], norm(det)))
spans.sort(key=lambda s: (s[0], -s[1]))
evs = [e for e in d if e.get('ph') == 'X' and e.get('name') in ('ParseClass', 'InstantiateClass', 'InstantiateFunction',
       'ParseDeclarationOrFunctionDefinition', 'ParseFunctionDefinition', 'CheckConstraintSatisfaction', 'PerformPendingInstantiations')]
evs.sort(key=lambda e: (e['ts'], -e['dur']))


def innermost(ts):
    best = None
    for s in spans:
        if s[0] <= ts < s[1]:
            if best is None or s[0] >= best[0]:
                best = s
    return best[2] if best else '<main file>'


# self-time of events: subtract nested events
res = collections.defaultdict(collections.Counter)
st = []
for e in evs:
    while st and st[-1]['ts'] + st[-1]['dur'] <= e['ts']:
        st.pop()
    e['self'] = e['dur']
    if st:
        st[-1]['self'] -= e['dur']
    st.append(e)
for e in evs:
    h = innermost(e['ts'])
    det = e.get('args', {}).get('detail', '')
    res[h][e['name'] + ' ' + det[:110]] += e['self'] / 1e6
tot = sorted(((sum(c.values()), h) for h, c in res.items()), reverse=True)
for v, h in tot[:25]:
    print(f'{v:6.3f} {h}')
for f in focus:
    for h, c in res.items():
        if f in h:
            print('=====', h, round(sum(c.values()), 3))
            for k, v in c.most_common(30):
                print(f'  {v*1000:7.1f}ms {k}')
