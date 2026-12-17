"""hdrcheck.py <build> <header>... : compiles a TU that includes only the header (with the PCH), reports errors + time."""
import sys, re, subprocess, time, os

build = sys.argv[1]
cmds = subprocess.run(['ninja', '-C', build, '-t', 'commands', 'D3D11Engine'], capture_output=True, text=True).stdout.splitlines()
base = [l for l in cmds if re.search(r'[\\/]D3D11PFX_Blur\.cpp\s*$', l)][0]
for h in sys.argv[2:]:
    src = os.path.abspath(os.path.join(build, 'hdrcheck.cpp'))
    open(src, 'w').write(''.join(f'#include "{x}"\n' for x in h.split('+')))
    cmd = re.sub(r'-o \S+\.obj', lambda m: '-o hdrcheck.obj -fsyntax-only', base)
    cmd = re.sub(r'-c \S+$', lambda m: '-c ' + src, cmd)
    cmd = re.sub(r' -MD -MT \S+ -MF \S+', '', cmd)
    t = time.time()
    best = 1e9
    for _ in range(3):
        t = time.time(); r = subprocess.run(cmd, cwd=build, capture_output=True, text=True); best = min(best, time.time() - t)
    errs = [l for l in r.stderr.splitlines() if 'error' in l]
    print(f'{h}: {best:.3f}s rc={r.returncode}')
    for l in errs[:15]:
        print('   ', l[-200:])
