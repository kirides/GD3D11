"""addinc.py <header relative to D3D11Engine/> <file>... : inserts a relative `#include` after the file's last #include."""
import sys, re, os

ENGINE = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', 'D3D11Engine')

inc = sys.argv[1]
for p in sys.argv[2:]:
    s = open(p, newline='').read()
    nl = '\r\n' if '\r\n' in s else '\n'
    rel = os.path.relpath(os.path.join(ENGINE, inc), os.path.dirname(os.path.abspath(p))).replace(os.sep, '/')
    line = f'#include "{rel}"'
    if line in s:
        print('skip', p); continue
    lines = s.split(nl)
    last = max(i for i, l in enumerate(lines) if re.match(r'#\s*include\b', l))
    lines.insert(last + 1, line)
    open(p, 'w', newline='').write(nl.join(lines))
    print('added', line, 'to', p)
