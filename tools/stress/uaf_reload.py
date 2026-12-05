"""Lifetime stress soak with in-process savegame reloads: one background (-GAUTOMATION) Gothic 2 launch on save 7
with the LifetimeDebug switches. For DURATION seconds it beams the hero around (every BEAM_EVERY s) and every
RELOAD_EVERY s queues an automation 'loadsave' (alternating between SLOTS), then exits normally via gameMan->exitGame.

usage: python -I uaf_reload.py API TAG [--slots 7,5] [--duration 260] [--beam-every 5] [--reload-every 20]
       [--no-quarantine] [--tools-dir DIR] [--gameman-ptr 0x8C2958]
The defaults are the fast timing (about 8 reloads in ~5 min). API is D3D12, Vulkan or D3D11.
NEWWORLD uses the 18-spot Khorinis route; any other world gets 18 spread waypoints from the 'waypoints' dump.
Never takes focus: if the game window ever becomes the foreground window, the game is killed at once.
Only the Gothic2.exe started here is ever terminated. Results: <run>/soak.txt, Log_full.txt, events.txt, result.json.
"""
import argparse, ctypes, ctypes.wintypes as wt, json, shutil, sys, time
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument('api'); ap.add_argument('tag')
ap.add_argument('--slots', default='7,5')
ap.add_argument('--duration', type=float, default=260)
ap.add_argument('--beam-every', type=float, default=5)
ap.add_argument('--reload-every', type=float, default=20)
ap.add_argument('--no-quarantine', action='store_true')
ap.add_argument('--ingame-timeout', type=float, default=600)
ap.add_argument('--tools-dir', default=str(Path(__file__).resolve().parent.parent),
                help='folder holding gothic_auto.py (default: the repo tools/ folder)')
ap.add_argument('--gameman-ptr', type=lambda v: int(v, 0), default=0x8C2958,
                help='address of the CGameManager pointer (default 0x8C2958 = Gothic 2 2.6 fix); exitGame is at +0x14')
a = ap.parse_args()
sys.path.insert(0, a.tools_dir)
import gothic_auto as ga  # noqa: E402  (path comes from --tools-dir)
SLOTS = [int(s) for s in a.slots.split(',')]

FLAGS = ['-GLIFETIMECHECK', '-GQUARANTINE', '-GSTRESSREADD', '-GSTRESSTEX', '-GFAILFAST', '-GSTRESSSLOWEXTRACT',
         '-GSTRESSPOISONVISUALS']
if a.no_quarantine:
    FLAGS.remove('-GQUARANTINE')
KHORINIS = ['city_gate', 'market', 'harbor', 'upper_quarter', 'onars_farm', 'lake', 'forest', 'farm2', 'monastery',
            'lighthouse', 'xardas_tower', 'mill', 'farm3', 'pass', 'troll_area', 'castle_mine', 'kaserne', 'poor_quarter']

u32 = ctypes.windll.user32
k32 = ctypes.windll.kernel32
k32.OpenProcess.restype = wt.HANDLE

g = ga.Game('g2', time.strftime('%Y%m%d_%H%M%S_') + a.tag)
rep = open(g.out / 'soak.txt', 'w', encoding='utf-8')
res = {'api': a.api, 'slots': SLOTS, 'reloads_done': 0, 'reloads_tried': 0, 'beams_ok': 0, 'beams_err': 0,
       'worlds': [], 'result': '?'}


def say(*p):
    line = time.strftime('[%H:%M:%S] ') + ' '.join(str(x) for x in p)
    print(line, flush=True); rep.write(line + '\n'); rep.flush()


def fg_guard():
    h = u32.GetForegroundWindow()
    pid = wt.DWORD(); u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
    if g.proc and pid.value == g.proc.pid:
        say('GUARD: game became the foreground window -> killing it'); g.proc.kill()
        return False
    return True


def exit_game(pid):
    h = k32.OpenProcess(0x0008 | 0x0010 | 0x0020, False, pid)
    if not h:
        return False
    v = ctypes.c_uint32(); n = ctypes.c_size_t(); ok = False
    if k32.ReadProcessMemory(h, ctypes.c_void_p(a.gameman_ptr), ctypes.byref(v), 4, ctypes.byref(n)) and v.value:
        one = ctypes.c_uint32(1)
        ok = bool(k32.WriteProcessMemory(h, ctypes.c_void_p(v.value + 0x14), ctypes.byref(one), 4, ctypes.byref(n)))
    k32.CloseHandle(h)
    return ok


def dwell(sec):
    t0 = time.time()
    while time.time() - t0 < sec:
        if not g.alive() or not fg_guard():
            return False
        time.sleep(0.5)
    return True


def route_for_world():
    s = g.state() or {}
    world = s.get('world', '?')
    res['worlds'].append(world)
    if world == 'NEWWORLD':
        return world, [ga.WAYPOINTS.get(w, w) for w in KHORINIS]
    r = g.cmd('waypoints', timeout=30)
    pts = []
    try:
        for line in (g.system / 'auto_waypoints.txt').read_text('utf-8', 'replace').splitlines():
            p = line.split()
            if len(p) == 4:
                pts.append((p[0], float(p[1]), float(p[2]), float(p[3])))
    except OSError:
        pass
    if not pts:
        say(f'world {world}: waypoints -> {r}, no route; staying put')
        return world, []
    # farthest-point sampling: 18 well spread waypoints
    pick = [pts[0]]
    d = [((q[1] - pts[0][1]) ** 2 + (q[3] - pts[0][3]) ** 2) for q in pts]
    while len(pick) < min(18, len(pts)):
        i = max(range(len(pts)), key=lambda k: d[k])
        pick.append(pts[i])
        d = [min(d[k], (pts[k][1] - pts[i][1]) ** 2 + (pts[k][3] - pts[i][3]) ** 2) for k in range(len(pts))]
    say(f'world {world}: {len(pts)} waypoints, route ' + ' '.join(p[0] for p in pick))
    return world, [p[0] for p in pick]


def do_reload(i, slot):
    """Queue 'loadsave slot', poke the message pump until the load has run, wait for in-game. True when back in game."""
    res['reloads_tried'] += 1
    r = g.cmd(f'loadsave {slot}')
    g.cmd('state', timeout=3)
    t0 = time.time(); last_poke = t0
    while g.alive() and time.time() - t0 < 400:
        if not fg_guard():
            return False
        log = g.log_text()
        if log.count('loaded (loadsave)') > i:
            break
        if log.count('(loadsave)') - log.count('loaded (loadsave)') <= i and time.time() - last_poke > 5:
            g.cmd('state', timeout=3)
            last_poke = time.time()
        time.sleep(0.5)
    ok = g.alive() and g.log_text().count('loaded (loadsave)') > i
    ing = bool(g.waitfor('ingame', 400)) if ok else False
    say(f'reload {i + 1} slot {slot}: {r} -> loaded {ok} ingame {ing} ({time.time() - t0:.1f}s)')
    return ing


try:
    g.apply_settings(a.api, [])
    args = ['-nomenu', f'-GLOADSAVE:{SLOTS[0]}', *FLAGS]
    say(f'launch api={a.api} slots={SLOTS} args={" ".join(args)} out={g.out}')
    g.launch(args)
    g._log_offset = 0  # the game truncates Log.txt on launch
    say(f'pid={g.proc.pid}')
    t0 = time.time(); s = {}
    while time.time() - t0 < a.ingame_timeout and g.alive() and fg_guard():
        s = g.waitfor('ingame', 10)
        if s:
            break
    if not g.alive():
        res['result'] = f'DIED before in-game, code={g.proc.returncode & 0xFFFFFFFF:#x}'
        raise SystemExit
    if not s:
        res['result'] = f'NOT in game after {a.ingame_timeout:.0f}s'
        raise SystemExit
    say(f'in game after {time.time() - t0:.1f}s: ' + ' '.join(f'{k}={v}' for k, v in s.items()))
    dwell(10)
    world, route = route_for_world()
    t_soak = time.time(); t_last_reload = t_soak; bi = 0; ri = 0
    while time.time() - t_soak < a.duration and g.alive():
        if time.time() - t_last_reload >= a.reload_every:
            slot = SLOTS[(ri + 1) % len(SLOTS)]
            if not do_reload(ri, slot):
                break
            ri += 1; res['reloads_done'] = ri
            t_last_reload = time.time()
            dwell(5)
            world, route = route_for_world(); bi = 0
            continue
        if route:
            wp = route[bi % len(route)]; bi += 1
            r = g.cmd('beam ' + wp, timeout=60)
            res['beams_ok' if r.startswith('OK') else 'beams_err'] += 1
            say(f'beam {world}/{wp}: {r}  (t={time.time() - t_soak:.0f}s)')
        if not dwell(a.beam_every):
            break
    if not g.alive():
        res['result'] = (f'DIED during soak after {time.time() - t_soak:.0f}s, '
                         f'code={g.proc.returncode & 0xFFFFFFFF:#x}')
        raise SystemExit
    if res['reloads_done'] < res['reloads_tried']:
        res['result'] = 'reload did not come back in game -> terminated'
        raise SystemExit
    say('soak done, exitGame flag:', exit_game(g.proc.pid))
    te = time.time()
    try:
        g.proc.wait(180)
        res['result'] = f'exited, code={g.proc.returncode & 0xFFFFFFFF:#x} after {time.time() - te:.1f}s'
    except Exception:
        res['result'] = 'did not exit within 180s after exitGame -> terminated'
except SystemExit:
    pass
except Exception as e:
    res['result'] = f'driver error: {e!r}' + (
        f' (game code={g.proc.returncode & 0xFFFFFFFF:#x})' if g.proc and g.proc.poll() is not None else '')
finally:
    say('RESULT:', res['result'], f"reloads {res['reloads_done']}/{res['reloads_tried']}",
        f"beams ok {res['beams_ok']} err {res['beams_err']}")
    g.finish()  # terminates only our own process if it is still running
    try:
        shutil.copyfile(g.log_path, g.out / 'Log_full.txt')
    except OSError:
        pass
    (g.out / 'result.json').write_text(json.dumps(res, indent=1))
    say('out:', g.out)
