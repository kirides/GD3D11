#!/usr/bin/env python3
"""One background (-GAUTOMATION) launch for tools/gpuprofile_ab.ps1: start the game with -GPUTIMERS, visit spots,
let each one settle, record the measurement window per spot, grab one screenshot per spot, then exit.

The game logs a nested "GPU zones" tree every 5 s (D3D12GpuTimers::MaybeLog); gpuprofile_extract.py later keeps the
blocks that fall completely inside a spot's measurement window. Output in --out:
  run.txt       driver log            spots.txt  '<spot> measure <t0> <t1>' (wall clock, same clock as Log.txt)
  Log.txt       the game's whole Log.txt of this launch (the game truncates it at start)
  <spot>.png    window capture after the measurement window (a capture stalls the game ~1 s, so never inside it)
  meta.json     api, settings, args, result
  <spot>_gpumem.txt  live GPU heaps/resources (D3D12 with --args=-D3D12MEMLOG): bytes, count, heap, name, shape

Spot poses (--spot NAME=POSE, repeatable, visited in order):
  beam WP                       teleport the hero to a waypoint / alias from gothic_waypoints.json (camera behind him)
  at WP dx dy dz yaw pitch      beam to WP, then free camera at hero + (dx,dy,dz) cm
  cam X Y Z yaw pitch           free camera at an absolute world position (hero stays where he is)
  a bare NAME means 'beam NAME'.

Never takes focus: if the game window ever becomes the foreground window, the game is killed at once. Only the
process this script started is touched. Needs G2_SYSTEM_PATH (or --system).
"""
import argparse, ctypes, ctypes.wintypes as wt, json, os, shutil, sys, time
from pathlib import Path

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('--api', required=True, help='D3D12 | Vulkan | D3D11 (D3D11 has no GPU zones)')
ap.add_argument('--out', required=True, help='output directory of this launch')
ap.add_argument('--system', default='', help='Gothic System folder (default: G2_SYSTEM_PATH)')
ap.add_argument('--set', action='append', default=[], help='Section.Key=Value written to UserSettings.ini for this launch')
ap.add_argument('--args', default='', help='extra Gothic command line (space separated)')
ap.add_argument('--save', type=int, default=-1, help='savegame slot to load; -1 = start a new game')
ap.add_argument('--spot', action='append', default=[], help='NAME[=POSE], see above')
ap.add_argument('--settle', type=float, default=8, help='seconds after arriving before measuring (streaming, shader warm-up)')
ap.add_argument('--dwell', type=float, default=25, help='measured seconds per spot (GPU zones log every 5 s)')
ap.add_argument('--shots', type=int, default=1, help='1 = one window capture per spot after the measurement')
ap.add_argument('--load-timeout', type=float, default=600)
a = ap.parse_args()

if a.system:
    os.environ['G2_SYSTEM_PATH'] = a.system
sys.path.insert(0, str(Path(__file__).parent))
import gothic_auto as ga  # noqa: E402

u32 = ctypes.windll.user32
k32 = ctypes.windll.kernel32
k32.OpenProcess.restype = wt.HANDLE
out = Path(a.out)
out.mkdir(parents=True, exist_ok=True)
g = ga.Game('g2', run_name=None)
try:
    g.out.rmdir()   # gothic_auto made tools/auto_out/<timestamp>; everything goes to --out instead
except OSError:
    pass
g.out = out
rep = open(out / 'run.txt', 'w', encoding='utf-8')
spots_txt = open(out / 'spots.txt', 'w', encoding='utf-8')
meta = {'api': a.api, 'set': a.set, 'args': a.args, 'save': a.save, 'spots': a.spot,
        'settle': a.settle, 'dwell': a.dwell, 'result': 'unknown'}


def say(*p):
    line = time.strftime('[%H:%M:%S] ') + ' '.join(str(x) for x in p)
    print(line, flush=True)
    rep.write(line + '\n')
    rep.flush()


def stamp():
    now = time.time()
    return time.strftime('%H:%M:%S', time.localtime(now)) + f'.{int(now % 1 * 1000):03d}'


def fg_guard():
    h = u32.GetForegroundWindow()
    pid = wt.DWORD()
    u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
    if g.proc and pid.value == g.proc.pid:
        say('GUARD: the game became the foreground window -> killing it')
        g.proc.kill()
        return False
    return True


def dwell(sec):
    t0 = time.time()
    while time.time() - t0 < sec:
        if not g.alive() or not fg_guard():
            return False
        time.sleep(0.25)
    return True


def exit_game(pid):
    """Gothic 2 2.6: gameMan->exitGame = 1 ends the game normally (Log.txt gets flushed). False on other builds."""
    h = k32.OpenProcess(0x0008 | 0x0010 | 0x0020, False, pid)
    if not h:
        return False
    v = ctypes.c_uint32()
    n = ctypes.c_size_t()
    ok = False
    if k32.ReadProcessMemory(h, ctypes.c_void_p(0x8C2958), ctypes.byref(v), 4, ctypes.byref(n)) and v.value:
        one = ctypes.c_uint32(1)
        ok = bool(k32.WriteProcessMemory(h, ctypes.c_void_p(v.value + 0x14), ctypes.byref(one), 4, ctypes.byref(n)))
    k32.CloseHandle(h)
    return ok


def hero():
    r = g.cmd('pos').split()
    return tuple(map(float, r[1:4]))


def go(name, pose):
    p = pose.split()
    if p[0] == 'cam':
        return g.cmd('campos ' + ' '.join(p[1:]), timeout=30)
    wp = p[1]
    r = g.cmd('beam ' + ga.WAYPOINTS.get(wp.lower(), wp), timeout=60)
    time.sleep(2.5)
    if p[0] == 'beam':
        return r
    px, py, pz = hero()
    dx, dy, dz = map(float, p[2:5])
    return r + ' | ' + g.cmd(f'campos {px + dx:.1f} {py + dy:.1f} {pz + dz:.1f} ' + ' '.join(p[5:]), timeout=30)


try:
    g.apply_settings(a.api, a.set)
    args = ['-GPUTIMERS', '-nomenu'] + ([f'-GLOADSAVE:{a.save}'] if a.save >= 0 else []) + a.args.split()
    say(f'launch api={a.api} args={" ".join(args)} set={a.set} out={out}')
    g.launch(args)
    g._log_offset = 0   # the game truncates Log.txt at start; keep the whole file
    say(f'pid={g.proc.pid}')
    t0 = time.time()
    s = {}
    while time.time() - t0 < a.load_timeout and g.alive() and fg_guard():
        s = g.waitfor('ingame', 10)
        if s:
            break
    if not s:
        meta['result'] = 'NOT in game' if g.alive() else f'DIED before in-game, code={g.proc.returncode & 0xFFFFFFFF:#x}'
        raise SystemExit
    say(f'in game after {time.time() - t0:.1f} s')
    dwell(5)
    alive = True
    for item in a.spot:
        if not alive:
            break
        name, _, pose = item.partition('=')
        pose = pose.strip() or f'beam {name}'
        r = go(name, pose)
        say(f'spot {name}: {pose} -> {r}')
        alive = dwell(a.settle)
        if not alive:
            break
        m0 = stamp()
        alive = dwell(a.dwell)
        m1 = stamp()
        spots_txt.write(f'{name} measure {m0} {m1}\n')
        spots_txt.flush()
        if alive and a.shots:
            try:
                g.grab(name)
            except Exception as e:  # a failed capture must not lose the timing data
                say('capture failed:', e)
        if alive and '-D3D12MEMLOG' in a.args and a.api == 'D3D12':
            say('gpumem:', g.cmd('gpumem', timeout=30))
            report = Path(g.system) / 'auto_gpumem.txt'
            if report.exists():
                shutil.move(str(report), str(out / f'{name}_gpumem.txt'))
        g.cmd('freecam off')
    if not g.alive():
        meta['result'] = f'DIED, code={g.proc.returncode & 0xFFFFFFFF:#x}'
        raise SystemExit
    ok = exit_game(g.proc.pid)
    say('exitGame flag set' if ok else 'exitGame flag not set (not G2 2.6?) -> terminating')
    te = time.time()
    try:
        if not ok:
            raise TimeoutError
        g.proc.wait(120)
        meta['result'] = f'ok, exited code={g.proc.returncode & 0xFFFFFFFF:#x} after {time.time() - te:.1f} s'
    except Exception:
        meta['result'] = 'ok, terminated (Log.txt tail may be missing)'
except SystemExit:
    pass
except Exception as e:
    meta['result'] = f'driver error: {e!r}'
finally:
    say('RESULT:', meta['result'])
    g.finish()   # kills our process if still alive, copies Log.txt (whole file), restores the ini files
    (out / 'meta.json').write_text(json.dumps(meta, indent=1), encoding='utf-8')
    rep.close()
    spots_txt.close()
sys.exit(0 if meta['result'].startswith('ok') else 1)
