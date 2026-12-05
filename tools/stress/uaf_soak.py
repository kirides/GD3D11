"""Lifetime stress soak: one background (-GAUTOMATION) Gothic 2 launch on a savegame with the LifetimeDebug switches,
beams the hero across Khorinis for DURATION seconds (vob/light streaming), then a normal exit via gameMan->exitGame.

usage: python -I uaf_soak.py API TAG [--slot 7] [--duration 540] [--beam-every 30] [--no-slowextract] [--poison]
       [--tools-dir DIR] [--gameman-ptr 0x8C2958]
Never takes focus: if the game window ever becomes the foreground window, the game is killed at once.
Only the Gothic2.exe started here is ever terminated. Results: <run>/soak.txt, Log.txt, events.txt.
"""
import argparse, ctypes, ctypes.wintypes as wt, shutil, sys, time
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument('api'); ap.add_argument('tag')
ap.add_argument('--slot', type=int, default=7)
ap.add_argument('--duration', type=float, default=540)
ap.add_argument('--beam-every', type=float, default=30)
ap.add_argument('--ingame-timeout', type=float, default=900)
ap.add_argument('--no-slowextract', action='store_true')
ap.add_argument('--poison', action='store_true')
ap.add_argument('--tools-dir', default=str(Path(__file__).resolve().parent.parent),
                help='folder holding gothic_auto.py (default: the repo tools/ folder)')
ap.add_argument('--gameman-ptr', type=lambda v: int(v, 0), default=0x8C2958,
                help='address of the CGameManager pointer (default 0x8C2958 = Gothic 2 2.6 fix); exitGame is at +0x14')
a = ap.parse_args()
sys.path.insert(0, a.tools_dir)
import gothic_auto as ga  # noqa: E402  (path comes from --tools-dir)

FLAGS = ['-GLIFETIMECHECK', '-GQUARANTINE', '-GSTRESSREADD', '-GSTRESSTEX', '-GFAILFAST']
if not a.no_slowextract:
    FLAGS.append('-GSTRESSSLOWEXTRACT')
if a.poison:
    FLAGS.append('-GSTRESSPOISONVISUALS')
ROUTE = ['city_gate', 'market', 'harbor', 'upper_quarter', 'onars_farm', 'lake', 'forest', 'farm2', 'monastery',
         'lighthouse', 'xardas_tower', 'mill', 'farm3', 'pass', 'troll_area', 'castle_mine', 'kaserne', 'poor_quarter']

u32 = ctypes.windll.user32
k32 = ctypes.windll.kernel32
k32.OpenProcess.restype = wt.HANDLE

g = ga.Game('g2', time.strftime('%Y%m%d_%H%M%S_') + a.tag)
rep = open(g.out / 'soak.txt', 'w', encoding='utf-8')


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


result = 'unknown'
try:
    g.apply_settings(a.api, [])
    args = ['-nomenu', f'-GLOADSAVE:{a.slot}', *FLAGS]
    say(f'launch api={a.api} slot={a.slot} args={" ".join(args)} out={g.out}')
    g.launch(args)
    say(f'pid={g.proc.pid}')
    t0 = time.time(); s = {}
    while time.time() - t0 < a.ingame_timeout and g.alive() and fg_guard():
        s = g.waitfor('ingame', 10)
        if s:
            break
    if not g.alive():
        result = f'DIED before in-game, code={g.proc.returncode & 0xFFFFFFFF:#x}'
        raise SystemExit
    if not s:
        result = f'NOT in game after {a.ingame_timeout:.0f}s'
        raise SystemExit
    say(f'in game after {time.time() - t0:.1f}s: ' + ' '.join(f'{k}={v}' for k, v in s.items()))
    dwell(15)
    t_soak = time.time(); i = 0
    while time.time() - t_soak < a.duration and g.alive():
        wp = ROUTE[i % len(ROUTE)]; i += 1
        r = g.cmd('beam ' + ga.WAYPOINTS.get(wp, wp), timeout=60)
        say(f'beam {wp}: {r}  (t={time.time() - t_soak:.0f}s)')
        if not dwell(a.beam_every):
            break
    if not g.alive():
        result = f'DIED during soak after {time.time() - t_soak:.0f}s, code={g.proc.returncode & 0xFFFFFFFF:#x}'
        raise SystemExit
    try:
        g.grab('end')
    except Exception as e:
        say('grab failed:', e)
    say('soak done, exitGame flag:', exit_game(g.proc.pid))
    te = time.time()
    try:
        g.proc.wait(180)
        result = f'exited normally? code={g.proc.returncode & 0xFFFFFFFF:#x} after {time.time() - te:.1f}s'
    except Exception:
        result = 'did not exit within 180s after exitGame -> terminated'
except SystemExit:
    pass
except Exception as e:
    result = f'driver error: {e!r}' + (f' (game code={g.proc.returncode & 0xFFFFFFFF:#x})' if g.proc and g.proc.poll() is not None else '')
finally:
    say('RESULT:', result)
    g.finish()
    try:
        shutil.copyfile(g.log_path, g.out / 'Log_full.txt')
    except OSError:
        pass
    say('out:', g.out)
