#!/usr/bin/env python3
"""Drive a real Gothic process (GD3D11, or the game's own DirectX 7 renderer): launch, load a save, move, change settings,
take screenshots.

Runs in the background: the game is launched with -GAUTOMATION, for which GothicAutomation.dll (loaded by GD3D11's
ddraw.dll, or by Union with --api DX7) keeps its window behind everything, never activates it or takes focus, never
touches the real keyboard and mouse (keys go straight into Gothic's DirectInput through <System>/auto_keys.bin), keeps
the game silent (-znosound -znomusic as well, unless --sound) and skips every Bink video (startup logos, the new-game
intro; --videos plays them). Window messages (engine hotkeys, clicks) are posted, screenshots are taken from the window
itself (PrintWindow), so nothing here needs focus or moves your mouse. Settings are applied by editing
UserSettings.ini before launch (and restored afterwards, Gothic.ini too), so a launch-only setting change = one relaunch.

--api DX7 runs without GD3D11: ddraw.dll is moved aside and GothicAutomation.dll is added to Union's PluginList in
System/SystemPack.ini until the run ends. Everything but GD3D11's own steps works (set, reload, matlayers, cmd:pick, eshot, wmkey).

Examples (from the repo root):
  python tools/gothic_auto.py run --api D3D12 --wait 40 --steps "shot:menu"
  python tools/gothic_auto.py run --api Vulkan --set Display.VSync=0 --steps "key:enter;wait:5;shot:ingame"
  python tools/gothic_auto.py sweep --api DX7,D3D11 --load-save 1 --steps "hold:w:2;shot:walked;exit"
  python tools/gothic_auto.py sweep --api D3D11,D3D12 --set-each "Shadows.EnableShadows=0|Shadows.EnableShadows=1" --steps "shot:x"

Fast start: --load-save N (-nomenu -GLOADSAVE:N; the DLL turns the new-game start into loading savegame slot N, which
skips the intro and the new-game setup), or --new-game (-nomenu) [--world W.zen] [--time HH:MM]: skips the main menu,
starts a new game (its intro videos are skipped). Either way the run waits for the game state "ingame" instead of --wait.

Runtime changes, no restart, nothing saved (the game only writes migrated defaults to UserSettings.ini, at start; the tool loads a separate ini):
  set:Sec.Key=V[,Sec.Key=V]  (apply + reload shaders)  setfast:... (no reload)  reset (back to the launch settings)  reload (shaders)
Free camera (hero asleep; needs a loaded world):
  freecam:on|off  freecam_pos:x,y,z[,yawDeg,pitchDeg]  freecam_lookat:x,y,z[,dist]|NAME[,dist] (NAME = alias/waypoint/hero)  camget
  lookat only aims unless dist is given: then the camera flies along its line of sight to dist units (cm) from the target.

Step language (";" separated): beam:NAME|tp:ALIAS (teleport player to waypoint, then park him)  park:on|off  pos  waypoints (dump)
The hero is immortal while -GAUTOMATION runs; a beam parks him (asleep: no AI or physics, hits don't move him), park:off undoes it.
  wait:SEC  key:NAME[+NAME] (game input)  wmkey:NAME (GD3D11 hotkey: f11, num0)  hold:NAME:SEC  text:STR  click:X,Y  shot:LABEL (window capture, png)  eshot:LABEL (engine NUMPAD7 jpg)
  log:SUBSTRING (wait until Log.txt contains it, 120 s)  state (print the game state)  cmd:TEXT (any DLL command, e.g. frametimes)  exit (Gothic's normal exit)  quit (kill)
  console:TEXT (Gothic's marvin console, F2: insert PC_Itemfeller, cheat full, set time 12 0, kill, ...; prints its answer)
    console: (without TEXT: writes all its commands to console.txt)  console:close (closes an "edit ..." console)
  npcfocus[:NAME] (show the hero's focused NPC, or focus NAME)  takeover[:NAME] (marvin's O key: the focused NPC, or the
    nearest one called NAME, instance or display name, becomes the hero; takeover:PC_HERO goes back)
  inventory:open|close|state|select N [CATEGORY] (the hero's inventory; works in the background, unlike key:tab)
    select marks item N (from 0) and scrolls its row to the top, the same every time; CATEGORY (0..8) is Gothic 1 only
  pick:N (dialog: choose option N, 1-based)  dlgkey:NAME[+NAME] (keys straight into the dialog option list, which ignores key:)
Waiting on game state instead of sleeping: waitfor:COND[,SEC] (default 120 s), COND = ingame | dialog | nodialog |
  choices (dialog waiting for a pick) | changed (the dialog state differs from when the wait began: opened/closed, next
  line, new options) | key=value[&key=value] over the 'state' fields (frame game world player loading paused dialog mode
  select choices sel npc list). Waits follow the DLL's per-frame change log (<System>/auto_events.txt).
Key names: enter esc space up down left right tab f1..f12 num0..num9 a..z 0..9 ctrl alt shift
Output: tools/auto_out/<run>/ (screenshots, Log.txt copy). Env: G2_SYSTEM_PATH / G1_SYSTEM_PATH (--game g1|g2).
Window title: "[<--title> | <current step>] Gothic II", so a glance at the taskbar shows whose run it is. --title defaults
to $GD3D11_AUTOMATION_TITLE, else "<worktree folder> <git branch>". Launchers that start Gothic themselves get the
"[<label>]" prefix from the DLL by setting GD3D11_AUTOMATION_TITLE in the game's environment.
"""
import argparse, mmap, ctypes, ctypes.wintypes as wt, os, shutil, subprocess, sys, time, itertools, re, threading
from pathlib import Path

u32 = ctypes.windll.user32
ctypes.windll.user32.SetProcessDPIAware()  # physical pixels for window capture
k32 = ctypes.windll.kernel32

# Set 1 scancodes; arrows are extended keys.
SC = {'esc': 1, 'enter': 0x1C, 'space': 0x39, 'tab': 0x0F, 'ctrl': 0x1D, 'shift': 0x2A, 'alt': 0x38,
      'up': 0x48, 'down': 0x50, 'left': 0x4B, 'right': 0x4D, 'back': 0x0E,
      **{f'f{i}': 0x3A + i for i in range(1, 11)}, 'f11': 0x57, 'f12': 0x58,
      **{c: s for c, s in zip('qwertyuiop', range(0x10, 0x1A))},
      **{c: s for c, s in zip('asdfghjkl', range(0x1E, 0x27))},
      **{c: s for c, s in zip('zxcvbnm', range(0x2C, 0x33))},
      **{str(d): (0x0B if d == 0 else 1 + d) for d in range(10)},
      'num0': 0x52, 'num1': 0x4F, 'num2': 0x50, 'num3': 0x51, 'num4': 0x4B, 'num5': 0x4C, 'num6': 0x4D,
      'num7': 0x47, 'num8': 0x48, 'num9': 0x49}
EXT = {'up', 'down', 'left', 'right'}
WM_AUTOMATION = 0x8000 + 0x3D1  # WM_APP + 0x3D1, GOTHIC_AUTOMATION_WM
VK_NUM7 = 0x67
VK = {'f1': 0x70, 'f11': 0x7A, 'esc': 0x1B, 'enter': 0x0D, 'num7': 0x67, 'num0': 0x60, 'space': 0x20}
VK.update({f'f{i}': 0x6F + i for i in range(1, 13)})


def _ini_set(path, sec, key, val):
    k32.WritePrivateProfileStringW(sec, key, str(val), str(path))


UNION_LAYERS = r'Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers'


def seed_union_layers(exe):
    """Union (Shw32.dll), on the first start of an exe path it has no HKCU\\Software\\Piranha Bytes\\Union entry for,
    writes these AppCompat layers (DEP off, DPI aware) and stops on a modal "First start!" box ("Game system settings
    have been updated ... Please restart the game!") unless the layers are already there. Writing them first (what
    Union itself writes) means the box never shows and the very first run already has them."""
    import winreg
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, UNION_LAYERS) as k:
        try:
            winreg.QueryValueEx(k, str(exe))
        except FileNotFoundError:
            winreg.SetValueEx(k, str(exe), 0, winreg.REG_SZ, 'HighDpiAware  DisableNXShowUI')
            print(f'  seeded AppCompat layers for {exe} (Union first start)')


def _window_text(h):
    buf = ctypes.create_unicode_buffer(1024)
    u32.GetWindowTextW(h, buf, 1024)
    return buf.value


def _class_name(h):
    buf = ctypes.create_unicode_buffer(256)
    u32.GetClassNameW(h, buf, 256)
    return buf.value


WAYPOINTS = {}
_wp_file = Path(__file__).parent / 'gothic_waypoints.json'
if _wp_file.exists():
    import json
    WAYPOINTS = {k.lower(): v for k, v in json.loads(_wp_file.read_text()).items() if not k.startswith('_')}


# [is D3D11] -> {(section, key): value}: GothicRendererSettings::SetDefault (D3D11) / ApplyDx12Defaults (D3D12, Vulkan)
API_LIGHT_DEFAULTS = {
    True: {('Shadows', 'ShadowStrength'): '0.4', ('General', 'SunLightStrength'): '1.5'},
    False: {('Shadows', 'ShadowStrength'): '0.15', ('General', 'SunLightStrength'): '2'},
}


# Engine error boxes (zERROR "Error-Message" and similar) fail a run instead of being clicked away.
ERROR_BOX = re.compile(r'error|fault|fatal|not present|exception', re.I)
# make_instance_folder.ps1 writes this into every copy; the automation refuses other folders unless allowed.
DX7_KEPT = '.auto-kept'  # suffix of the files a DX7 run moves aside until it ends
INSTANCE_MARKER = '.gd3d11-instance'
ALLOW_REAL_INSTALL = os.environ.get('GOTHIC_AUTO_ALLOW_REAL_INSTALL') == '1'


class Game:
    def __init__(self, game='g2', run_name=None, sound=False, title=None):
        env = 'G2_SYSTEM_PATH' if game == 'g2' else 'G1_SYSTEM_PATH'
        if env not in os.environ:
            sys.exit(f'{env} is not set')
        self.system = Path(os.environ[env])
        self.root = self.system.parent
        if not (self.root / INSTANCE_MARKER).exists() and not ALLOW_REAL_INSTALL:
            sys.exit(f'{self.root} has no {INSTANCE_MARKER}: not an instance folder from tools/make_instance_folder.ps1. The game '
                     f'writes Gothic.ini, paths.d, logs and settings there. Point {env} at an instance, or pass '
                     f'--allow-real-install (GOTHIC_AUTO_ALLOW_REAL_INSTALL=1) to run in a real install anyway.')
        # Gothic 1's Gothic.exe is the packed retail exe, which only starts GothicStarter and exits
        self.exe = self.system / ('Gothic2.exe' if game == 'g2' else 'GothicMod.exe')
        self.ini = self.system / 'GD3D11' / 'UserSettings.ini'
        self.gothic_ini = self.system / 'Gothic.ini'  # Gothic writes it on exit; the automation's muted sound must not stick
        self.sound = sound
        self.out = Path(__file__).parent / 'auto_out' / (run_name or time.strftime('%Y%m%d_%H%M%S'))
        self.out.mkdir(parents=True, exist_ok=True)
        self.proc = None
        self.hwnd = 0
        self._ini_backup = None
        self._gothic_ini_backup = None
        self._log_offset = 0
        self.keys = None
        self._rt_overrides = {}
        self.error_box = None
        self.foreground_grabs = 0
        self.title = title or default_title()
        self.dx7 = False

    # ---- settings -------------------------------------------------------------------------------------------
    def _dx7_restore(self):
        """Puts back what _dx7_prepare moved, also after a driver that was killed."""
        for name in ('ddraw.dll', 'SystemPack.ini'):
            kept = self.system / (name + DX7_KEPT)
            if kept.exists():
                os.replace(kept, self.system / name)

    def _dx7_prepare(self):
        """Gothic's own DirectX 7 renderer: ddraw.dll steps aside and Union loads GothicAutomation.dll as a plugin."""
        plugin, pack, ddraw = (self.system / n for n in ('GothicAutomation.dll', 'SystemPack.ini', 'ddraw.dll'))
        for f in (plugin, pack):
            if not f.exists():
                raise RuntimeError(f'{f} is missing: --api DX7 needs Union 1.0m and GothicAutomation.dll (any GD3D11 build deploys it)')
        shutil.copy2(pack, self.system / (pack.name + DX7_KEPT))
        buf = ctypes.create_unicode_buffer(4096)
        k32.GetPrivateProfileStringW('PLUGINS', 'PluginList', '', buf, 4096, str(pack))
        if plugin.name.lower() not in buf.value.lower():  # "**" = loaded in Union's earliest phase, before WinMain
            _ini_set(pack, 'PLUGINS', 'PluginList', ', '.join(filter(None, [buf.value.strip(), plugin.name + '**'])))
        if ddraw.exists():
            os.replace(ddraw, self.system / (ddraw.name + DX7_KEPT))
        for key, v in (('zVidResFullscreenX', 1600), ('zVidResFullscreenY', 900), ('zStartupWindowed', 1)):
            _ini_set(self.gothic_ini, 'VIDEO', key, v)

    def apply_settings(self, api, overrides):
        self._dx7_restore()
        self._ini_backup = self.ini.read_bytes() if self.ini.exists() else None
        self._gothic_ini_backup = self.gothic_ini.read_bytes() if self.gothic_ini.exists() else None
        self.dx7 = api.upper() == 'DX7'
        if self.dx7:
            if overrides:
                print('  --set is for GD3D11 only, ignored with DX7')
            return self._dx7_prepare()
        _ini_set(self.ini, 'General', 'AllowNumpadKeys', 1)
        if api:
            _ini_set(self.ini, 'Display', 'GraphicsAPI', api)
            # Both renderers share these keys but default differently (SetDefault vs ApplyDx12Defaults): pin each
            # API's own default so an ini last saved by the other one doesn't skew the picture. --set still wins.
            if not os.environ.get('GD3D11_AUTO_KEEP_INI_LIGHT'):
                for (sec, key), v in API_LIGHT_DEFAULTS[api.upper() == 'D3D11'].items():
                    _ini_set(self.ini, sec, key, v)
        for item in overrides:
            sk, v = item.split('=', 1)
            sec, key = sk.split('.', 1)
            _ini_set(self.ini, sec, key, v)

    def restore_settings(self):
        self._dx7_restore()
        if self._ini_backup is not None:
            self.ini.write_bytes(self._ini_backup)
            self._ini_backup = None
        if self._gothic_ini_backup is not None:
            self.gothic_ini.write_bytes(self._gothic_ini_backup)
            self._gothic_ini_backup = None

    # ---- process / window -----------------------------------------------------------------------------------
    def launch(self, args=(), timeout=120):
        self._log_offset = self.log_path.stat().st_size if self.log_path.exists() else 0
        si = subprocess.STARTUPINFO()
        si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        si.wShowWindow = 4  # SW_SHOWNOACTIVATE: covers the process's first window only, GothicAutomation.dll keeps the others back
        if self.dx7:
            self._log_offset = 0  # auto_log.txt starts anew with every run
            args = ['-zwindow', *args]
        quiet = [] if self.sound else ['-znosound', '-znomusic']
        (self.system / 'auto_events.txt').unlink(missing_ok=True)  # the previous run's log; the DLL starts a new one
        env = dict(os.environ, GD3D11_AUTOMATION_TITLE=self.title)  # the DLL keeps "[<title>" on the window
        seed_union_layers(self.exe)
        self._user_window = u32.GetForegroundWindow()
        self.proc = subprocess.Popen([str(self.exe), '-GAUTOMATION', *quiet, *args], cwd=str(self.root), startupinfo=si, env=env)
        self.error_box = None
        threading.Thread(target=self._watch_error_boxes, daemon=True).start()
        if not any(a.upper() == '-GAUTOMATIONFG' for a in args):
            threading.Thread(target=self._watch_foreground, daemon=True).start()
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.proc.poll() is not None:
                missing = ': GothicAutomation.dll is missing or not usable, see Log.txt' if self.proc.returncode == 3 else ''
                raise RuntimeError(f'game exited early (code {self.proc.returncode}){missing}' + (f', error box {self.error_box!r}' if self.error_box else ''))
            self._accept_dialogs()
            self.hwnd = self._find_window()
            if self.hwnd:
                self.set_title()
                self._attach_keys()
                return
            time.sleep(0.5)
        raise TimeoutError('no game window')

    def _attach_keys(self, timeout=60):
        """Map <System>/auto_keys.bin, the DLL's DirectInput key block (-GAUTOMATION); index = DIK code."""
        path = self.system / 'auto_keys.bin'
        if not path.exists() or path.stat().st_size < 256:
            path.write_bytes(bytes(256))
        self._keyfile = open(path, 'r+b')
        self.keys = mmap.mmap(self._keyfile.fileno(), 256)
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.keys[0] == 0xA5:  # handshake written by GothicAutomation.dll
                return
            time.sleep(0.5)
        raise RuntimeError('GothicAutomation.dll did not answer (is it in the System folder?)')

    def _boxes(self):
        """Visible message boxes (class #32770) of our process: [(hwnd, text, [(control id, label)])]."""
        boxes = []

        def cb(h, _):
            pid = wt.DWORD()
            u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
            if self.proc and pid.value == self.proc.pid and u32.IsWindowVisible(h) and _class_name(h) == '#32770':
                boxes.append(h)
            return True
        u32.EnumWindows(ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)(cb), 0)
        result = []
        for h in boxes:
            parts, buttons = [], []

            def ccb(c, _):
                if _class_name(c) == 'Button':
                    buttons.append((u32.GetDlgCtrlID(c), _window_text(c)))
                elif _window_text(c):
                    parts.append(_window_text(c))
                return True
            u32.EnumChildWindows(h, ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)(ccb), 0)
            result.append((h, ' | '.join(' '.join(t.split()) for t in [_window_text(h)] + parts if t.strip()), buttons))
        return result

    def _accept_dialogs(self):
        """Start-up message boxes of our process (class #32770, e.g. Union's "First start!" when the layers could not
        be seeded): log them and press their default button with a posted WM_COMMAND - no focus, no real input.
        Engine error boxes are left to the error-box watcher."""
        for h, msg, buttons in self._boxes():
            if not buttons or ERROR_BOX.search(msg):
                continue
            # IDOK / IDYES first; a MessageBox with only "OK" gives that button IDCANCEL (2).
            cid, label = next((b for b in buttons if b[0] in (1, 6)), buttons[0])
            print(f'  start-up dialog: {msg!r} -> pressing {label!r}')
            u32.PostMessageW(h, 0x0111, cid, 0)  # WM_COMMAND, BN_CLICKED from control cid

    def _watch_error_boxes(self):
        """Background: an engine error box ("Error-Message", zERROR faults) fails the run; it is logged and the game
        killed, so no modal box is left on the user's screen."""
        proc = self.proc
        while proc.poll() is None:
            for _, msg, _ in self._boxes():
                if ERROR_BOX.search(msg):
                    self.error_box = msg
                    print(f'  FAILURE: engine error box: {msg!r} -> killing the game')
                    (self.out / 'error_box.txt').write_text(msg + '\n', encoding='utf-8')
                    proc.kill()
                    return
            time.sleep(0.5)

    def _watch_foreground(self):
        """Background: the game must never hold the foreground. If it does (a GothicAutomation.dll from before the
        process-wide block, a window nobody thought of), say so and give the foreground back to the window that had it.
        An older DLL can also leave no window in front at all. The user closing or minimizing a window does the same, so
        with a current DLL that is only mentioned: neither counted as a grab nor answered with a focus change."""
        proc, last, pid, nobody = self.proc, self._user_window, wt.DWORD(), 0
        plugin = self.system / 'GothicAutomation.dll'
        old_dll = not plugin.exists() or b'kept in the background' not in plugin.read_bytes()
        while proc.poll() is None:
            h = u32.GetForegroundWindow()
            if h:
                nobody = 0
                u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
            else:  # also for a moment in every normal window switch
                nobody += 1
            if h and pid.value != proc.pid:
                last = h
            elif not h and nobody == 10 and not old_dll:
                print(f'  note: no window had the foreground for 0.2 s at {time.strftime("%H:%M:%S")} (not the game\'s doing as far as known)')
            elif h or nobody == 10:
                self.foreground_grabs += 1
                if self.foreground_grabs <= 5:
                    print(f'  FAILURE: the game took the foreground (window class {_class_name(h)!r}), giving it back' if h else
                          '  WARNING: no window has had the foreground for 0.2 s, giving it back to the last one')
                if u32.IsWindow(last):
                    u32.SetForegroundWindow(last)
            time.sleep(0.02)

    def _find_window(self):
        found = []

        def cb(h, _):
            pid = wt.DWORD()
            u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
            if pid.value == self.proc.pid and u32.IsWindowVisible(h) and _class_name(h) != '#32770':
                r = wt.RECT()
                u32.GetWindowRect(h, ctypes.byref(r))
                found.append(((r.right - r.left) * (r.bottom - r.top), h))
            return True
        u32.EnumWindows(ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)(cb), 0)
        return max(found)[1] if found else 0  # largest visible window; early splash windows come and go

    def set_title(self, step=''):
        """Window title "[<title> | <step>] <Gothic's own title>"."""
        # The largest visible window right now: at launch that is Union's splash, which stays open; the game window
        # shows up later, so self.hwnd (kept while it is a window) would leave the label on the splash.
        hwnd = self._find_window() or self.hwnd
        if not hwnd:
            return
        buf = ctypes.create_unicode_buffer(512)
        u32.GetWindowTextW(hwnd, buf, 512)
        t = buf.value
        base = t.split('] ', 1)[1] if t.startswith('[') and '] ' in t else t  # drop our or the DLL's prefix
        step = step if len(step) <= 60 else step[:57] + '...'
        u32.SetWindowTextW(hwnd, f'[{self.title}' + (f' | {step}' if step else '') + f'] {base}')

    def refresh_window(self):
        # The largest visible window, not the cached one: launch() may have caught Union's splash, which stays open.
        self.hwnd = self._find_window() or (self.hwnd if u32.IsWindow(self.hwnd) else 0)

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def exit_game(self, timeout=60):
        """Gothic's normal exit (its shutdown code runs), unlike quit, which kills the process."""
        r = self.cmd('exit')
        try:
            return f'{r}, exit code {self.proc.wait(timeout)}' if r.startswith('OK') else r
        except subprocess.TimeoutExpired:
            return f'ERR still running after {timeout} s'

    def quit(self):
        if self.alive():
            self.proc.terminate()
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                self.proc.kill()

    # ---- log ------------------------------------------------------------------------------------------------
    @property
    def log_path(self):
        return self.system / ('auto_log.txt' if self.dx7 else 'Log.txt')

    def log_text(self):
        if not self.log_path.exists():
            return ''
        data = self.log_path.read_bytes()
        return (data[self._log_offset:] if len(data) >= self._log_offset else data).decode('utf-8', 'replace')

    def wait_log(self, needle, timeout=120):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if needle in self.log_text():
                return True
            if not self.alive():
                raise RuntimeError('game died while waiting for log text: ' + needle)
            time.sleep(0.5)
        return False

    # ---- input ----------------------------------------------------------------------------------------------
    def key(self, combo, hold=0.08):
        names = combo.lower().split('+')
        for n in names:
            self._press(n, True)
        time.sleep(hold)
        for n in reversed(names):
            self._press(n, False)
        time.sleep(0.15)

    def hold(self, name, sec):
        self._press(name, True)
        time.sleep(sec)
        self._press(name, False)

    def _press(self, name, down):
        self.keys[SC[name] | (0x80 if name in EXT else 0)] = 0x80 if down else 0  # DirectInput code: +0x80 = extended

    # ---- commands served by the DLL on the game's main thread (GothicAutomation_Tick) --------------------------
    def cmd(self, text, timeout=15):
        """Send '<command> [args]' via auto_cmd.txt; returns the DLL's answer ('OK ...' / 'ERR ...')."""
        self._cmd_id = getattr(self, '_cmd_id', 0) + 1
        cid = str(self._cmd_id)
        res = self.system / 'auto_result.txt'
        res.unlink(missing_ok=True)
        tmp = self.system / 'auto_cmd.tmp'
        tmp.write_text(f'{cid} {text}' + chr(10))
        for attempt in range(50):
            try:
                os.replace(tmp, self.system / 'auto_cmd.txt')  # atomic: the DLL never sees a half-written file
                break
            except PermissionError:  # the DLL is still reading or deleting the previous command
                if attempt == 49:
                    raise
                time.sleep(0.02)
        self.refresh_window()
        u32.PostMessageW(self.hwnd, WM_AUTOMATION, 0, 0)  # serve it now on the main thread (works in menus too)
        t0 = time.time()
        while time.time() - t0 < timeout:
            try:
                line = res.read_text(errors='replace').strip()
                if line.split(' ', 1)[0] == cid:
                    return line.split(' ', 1)[1] if ' ' in line else ''
            except (FileNotFoundError, PermissionError):  # not answered yet, or still being written
                pass
            if self.proc is not None and not self.alive():
                return 'ERR the game is gone (see Log.txt)'
            time.sleep(0.02)
        return 'ERR timeout (world not loaded? the tick runs in-game only)'

    # ---- game state: wait on it instead of sleeping ---------------------------------------------------------------
    def state(self):
        """The DLL's 'state' line as a dict ({} while it can't answer yet, e.g. before the first frame)."""
        r = self.cmd('state', timeout=5)
        if not r.startswith('OK'):
            return {}
        return dict(kv.split('=', 1) for kv in r.split()[1:] if '=' in kv)

    DIALOG_KEYS = ('dialog', 'mode', 'select', 'choices', 'sel', 'npc', 'list')
    CONDITIONS = {
        'ingame': lambda s: s.get('game') == '1' and s.get('player') == '1' and s.get('world', '-') != '-'
                            and s.get('loading') == '0' and s.get('paused') == '0',
        'dialog': lambda s: s.get('dialog') == '1',
        'nodialog': lambda s: s.get('dialog') == '0',
        'choices': lambda s: s.get('dialog') == '1' and s.get('select') == '1' and s.get('choices', '0') != '0',
    }

    @staticmethod
    def _parse_state(line):
        return dict(kv.split('=', 1) for kv in line.split() if '=' in kv)

    def waitfor(self, cond, timeout=120.0, poll=0.05):
        """Wait until cond holds; returns the state that satisfied it, or None on timeout.

        Event-driven: the DLL appends a line to <System>/auto_events.txt on every frame where the game state changes
        (dialog opened, options changed, loading over, ...), so even a one-frame state is seen; this reads the new lines
        as they come. Conditions on 'frame' poll the 'state' command instead (the frame changes every frame)."""
        events = self.system / 'auto_events.txt'
        offset = events.stat().st_size if events.exists() else 0
        start = self.state()
        if cond == 'changed':
            ref = tuple(start.get(k) for k in self.DIALOG_KEYS)
            test = lambda s: bool(s) and tuple(s.get(k) for k in self.DIALOG_KEYS) != ref
        elif cond in self.CONDITIONS:
            test = self.CONDITIONS[cond]
        else:
            want = [kv.split('=', 1) for kv in cond.split('&')]
            test = lambda s: all(s.get(k) == v for k, v in want)
        if start and cond != 'changed' and test(start):
            return start
        by_frame = 'frame=' in cond
        t0 = time.time()
        pending = b''
        while time.time() - t0 < timeout:
            if not self.alive():
                raise RuntimeError(f'game died while waiting for {cond} (exit code {self.proc.returncode:#x})' + (f', error box {self.error_box!r}' if self.error_box else '') if self.proc is not None and self.proc.returncode is not None else f'game died while waiting for {cond}')
            if by_frame:
                s = self.state()
                if s and test(s):
                    return s
            elif events.exists():
                if events.stat().st_size < offset:  # a new run's DLL started the log over
                    offset, pending = 0, b''
                with open(events, 'rb') as f:
                    f.seek(offset)
                    data = f.read()
                offset += len(data)
                pending += data
                *lines, pending = pending.split(b'\n')
                for line in lines:
                    s = self._parse_state(line.decode('utf-8', 'replace'))
                    if s and test(s):
                        return s
            time.sleep(poll)
        return None

    def beam(self, target, settle=2.5):
        """Teleport the player to a waypoint/freepoint/vob name, or an alias from tools/gothic_waypoints.json."""
        name = WAYPOINTS.get(target.lower(), target)
        r = self.cmd(f'beam {name}')
        print(f'  beam {name}: {r}')
        time.sleep(settle)  # let the world stream in and the camera settle
        return r.startswith('OK')

    # ---- runtime settings (never saved: a separate ini is loaded over the live settings) --------------------------
    def set_runtime(self, pairs, reload=True):
        """Apply 'Section.Key=Value' overrides on top of the launch ini without restarting or saving anything."""
        for item in pairs:
            sk, v = item.split('=', 1)
            self._rt_overrides[sk.strip()] = v.strip()
        return self._apply_runtime(reload)

    def reset_runtime(self, reload=True):
        self._rt_overrides.clear()
        return self._apply_runtime(reload)

    def _apply_runtime(self, reload):
        dst = self.system / 'GD3D11' / 'auto_settings.ini'
        shutil.copyfile(self.ini, dst)  # the launch ini, plus defaults migrated at start
        for sk, v in self._rt_overrides.items():
            sec, key = sk.split('.', 1)
            _ini_set(dst, sec, key, v)
        r = self.cmd('applyini reload' if reload else 'applyini', timeout=120)
        print(f'  settings {dict(self._rt_overrides)}: {r}')
        return r.startswith('OK')

    def console(self, text=''):
        """A line for Gothic's marvin console (F2); returns 'OK <the console's answer>' / 'ERR ...'. No text: list its commands."""
        r = self.cmd(f'console {text}'.strip(), timeout=120)  # "load game" takes a while
        print(f'  {r}')
        if r.startswith('OK') and not text.strip():
            shutil.copy(self.system / 'auto_console.txt', self.out / 'console.txt')
            print(f'  -> {self.out / "console.txt"}')
        return r

    def reload_shaders(self):
        r = self.cmd('reload', timeout=180)
        print(f'  reload shaders: {r}')
        return r.startswith('OK')

    # ---- free camera (hero asleep; use freecam:off to give the game back) -----------------
    def freecam(self, on):
        r = self.cmd('freecam on' if on else 'freecam off')
        print(f'  freecam {"on" if on else "off"}: {r}')
        return r.startswith('OK')

    def freecam_pos(self, args, settle=1.5):
        r = self.cmd('campos ' + ' '.join(a.strip() for a in args.split(',')))
        print(f'  campos: {r}')
        time.sleep(settle)
        return r.startswith('OK')

    def freecam_lookat(self, args, settle=1.5):
        """x,y,z[,dist] or NAME[,dist]; NAME = alias from gothic_waypoints.json, a waypoint, or hero."""
        t = [a.strip() for a in args.split(',')]
        try:
            float(t[0])
            target = ' '.join(t[:3]); rest = t[3:]
        except ValueError:
            target = '@' + WAYPOINTS.get(t[0].lower(), t[0]); rest = t[1:]
        r = self.cmd(f'lookat {target} {" ".join(rest)}'.strip())
        print(f'  lookat {target}: {r}')
        time.sleep(settle)
        return r.startswith('OK')

    def camget(self):
        r = self.cmd('camget')
        print(f'  camera: {r}  (x y z yaw pitch; feed to freecam_pos)')
        return r

    def wmkey(self, name):
        """Window-message key (WM_KEYDOWN/UP): reaches GD3D11's own hotkeys (F11 settings, NUMPAD0 shader reload)."""
        self.refresh_window()
        u32.PostMessageW(self.hwnd, 0x100, VK[name], 0)
        u32.PostMessageW(self.hwnd, 0x101, VK[name], 0)
        time.sleep(0.3)

    def text(self, s):
        for c in s.lower():
            self.key('space' if c == ' ' else c) if (c == ' ' or c in SC) else None

    def click(self, x, y):
        self.refresh_window()   # posted: the real cursor stays where it is
        lp = (y & 0xFFFF) << 16 | (x & 0xFFFF)
        for msg, wp in ((0x200, 0), (0x201, 1), (0x202, 0)):  # WM_MOUSEMOVE, WM_LBUTTONDOWN (MK_LBUTTON), WM_LBUTTONUP
            u32.PostMessageW(self.hwnd, msg, wp, lp)
            time.sleep(0.05)

    # ---- screenshots ----------------------------------------------------------------------------------------
    def grab(self, label):
        """Capture the presented client area (what the player sees, ImGui included) from the window itself, even
        while other windows cover it (PrintWindow, PW_RENDERFULLCONTENT). Falls back to the engine screenshot."""
        from PIL import Image
        if self.dx7:  # a covered DirectX 7 window captures black: the DLL saves the game's back buffer instead
            r = self.cmd('capture')
            if not r.startswith('OK'):
                print(f'  shot {label}: {r}')
                return None
            dst = self.out / f'{label}.png'
            with Image.open(self.system / 'auto_capture.bmp') as img:
                img.convert('RGB').save(dst)
            (self.system / 'auto_capture.bmp').unlink()
            print(f'  shot -> {dst}')
            return dst
        self.refresh_window()
        g32 = ctypes.windll.gdi32
        r = wt.RECT()
        u32.GetClientRect(self.hwnd, ctypes.byref(r))
        w, h = r.right, r.bottom
        dst = self.out / f'{label}.png'
        img = None
        if w > 0 and h > 0:
            wdc = u32.GetDC(self.hwnd)
            mdc = g32.CreateCompatibleDC(wdc)
            bmp = g32.CreateCompatibleBitmap(wdc, w, h)
            old = g32.SelectObject(mdc, bmp)
            ok = u32.PrintWindow(self.hwnd, mdc, 1 | 2)  # PW_CLIENTONLY | PW_RENDERFULLCONTENT
            g32.SelectObject(mdc, old)
            if ok:
                class BMI(ctypes.Structure):
                    _fields_ = [('biSize', wt.DWORD), ('biWidth', wt.LONG), ('biHeight', wt.LONG), ('biPlanes', wt.WORD),
                                ('biBitCount', wt.WORD), ('biCompression', wt.DWORD), ('biSizeImage', wt.DWORD),
                                ('biXPelsPerMeter', wt.LONG), ('biYPelsPerMeter', wt.LONG), ('biClrUsed', wt.DWORD),
                                ('biClrImportant', wt.DWORD)]
                bmi = BMI(ctypes.sizeof(BMI), w, -h, 1, 32, 0, 0, 0, 0, 0, 0)  # top-down BGRA
                buf = ctypes.create_string_buffer(w * h * 4)
                if g32.GetDIBits(mdc, bmp, 0, h, buf, ctypes.byref(bmi), 0) == h:
                    img = Image.frombuffer('RGB', (w, h), buf.raw, 'raw', 'BGRX', 0, 1)
            g32.DeleteObject(bmp)
            g32.DeleteDC(mdc)
            u32.ReleaseDC(self.hwnd, wdc)
        if img is None or not img.getbbox():  # failed, or all black (nothing composed for the window)
            print('  window capture failed or black; using the engine screenshot')
            return self.eshot(label)
        img.save(dst)
        print(f'  shot -> {dst}')
        return dst

    def eshot(self, label, timeout=15):
        """Engine screenshot: NUMPAD7 -> engine writes <root>/system/screenshots/GD3D11_<ts>.jpg; move it into the run dir."""
        d = self.root / 'system' / 'screenshots'
        before = set(d.glob('*.jpg')) if d.exists() else set()
        self.refresh_window()
        u32.PostMessageW(self.hwnd, 0x100, VK_NUM7, 0)  # WM_KEYDOWN reaches GothicAPI::OnWindowMessage
        u32.PostMessageW(self.hwnd, 0x101, VK_NUM7, 0)
        t0 = time.time()
        while time.time() - t0 < timeout:
            new = (set(d.glob('*.jpg')) if d.exists() else set()) - before
            if new:
                time.sleep(0.5)  # let WIC finish
                dst = self.out / f'{label}.jpg'
                shutil.move(str(next(iter(new))), dst)
                print(f'  shot -> {dst}')
                return dst
            time.sleep(0.2)
        print(f'  shot {label}: no file appeared')
        return None

    # ---- scripting ------------------------------------------------------------------------------------------
    def steps(self, script):
        for raw in filter(None, (s.strip() for s in script.split(';'))):
            cmd, _, arg = raw.partition(':')
            if not self.alive() and cmd not in ('quit', 'exit'):
                raise RuntimeError(f'game died before step "{raw}"' + (f' (error box {self.error_box!r})' if getattr(self, 'error_box', None) else ''))
            print(f'> {raw}')
            self.set_title(raw)
            if cmd == 'wait': time.sleep(float(arg))
            elif cmd == 'key': self.key(arg)
            elif cmd in ('beam', 'tp'): print('  ok' if self.beam(arg) else '  FAILED')
            elif cmd == 'pos': print('  ' + self.cmd('pos'))
            elif cmd == 'park': print('  ' + self.cmd('park ' + (arg or 'on')))
            elif cmd == 'waypoints':
                r = self.cmd('waypoints')
                print('  ' + r)
                if r.startswith('OK'): shutil.copy(self.system / 'auto_waypoints.txt', self.out / 'waypoints.txt')
            elif cmd == 'set': print('  ok' if self.set_runtime(arg.split(',')) else '  FAILED')
            elif cmd == 'setfast': print('  ok' if self.set_runtime(arg.split(','), reload=False) else '  FAILED')
            elif cmd == 'reset': print('  ok' if self.reset_runtime() else '  FAILED')
            elif cmd == 'reload': print('  ok' if self.reload_shaders() else '  FAILED')
            elif cmd == 'freecam': print('  ok' if self.freecam(arg.lower() in ('on', '1', '')) else '  FAILED')
            elif cmd == 'freecam_pos': print('  ok' if self.freecam_pos(arg) else '  FAILED')
            elif cmd == 'freecam_lookat': print('  ok' if self.freecam_lookat(arg) else '  FAILED')
            elif cmd == 'camget': self.camget()
            elif cmd == 'wmkey': self.wmkey(arg.lower())
            elif cmd == 'hold': n, s = arg.split(':'); self.hold(n, float(s))
            elif cmd == 'text': self.text(arg)
            elif cmd == 'click': x, y = arg.split(','); self.click(int(x), int(y))
            elif cmd == 'shot': self.grab(arg or 'shot')
            elif cmd == 'eshot': self.eshot(arg or 'eshot')
            elif cmd == 'log': print('  found' if self.wait_log(arg) else '  TIMEOUT')
            elif cmd == 'state': print('  ' + self.cmd('state'))
            elif cmd == 'cmd': print('  ' + self.cmd(arg))
            elif cmd == 'console': self.console(arg)
            elif cmd == 'inventory': print('  ' + self.cmd('inventory ' + (arg or 'open')))
            elif cmd in ('npcfocus', 'takeover'): print('  ' + self.cmd(f'{cmd} {arg}'.strip()))
            elif cmd == 'pick': print('  ' + self.cmd('dlgpick ' + arg))
            elif cmd == 'dlgkey': print('  ' + self.cmd('dlgkey ' + ' '.join(str(SC[n] | (0x80 if n in EXT else 0)) for n in arg.lower().split('+'))))
            elif cmd == 'waitfor':
                c, _, t = arg.partition(',')
                t0 = time.time()
                s = self.waitfor(c.strip(), float(t) if t else 120.0)
                print(f'  {c}: ' + (f'after {time.time() - t0:.1f} s  ' + ' '.join(f'{k}={v}' for k, v in s.items()) if s else 'TIMEOUT'))
            elif cmd == 'exit': print('  ' + self.exit_game())
            elif cmd == 'quit': break
            else: sys.exit(f'unknown step {raw}')

    def finish(self):
        self.quit()
        if self.log_path.exists():
            (self.out / 'Log.txt').write_bytes(self.log_path.read_bytes()[self._log_offset:])
        if (self.system / 'auto_events.txt').exists():
            shutil.copy(self.system / 'auto_events.txt', self.out / 'events.txt')
        (self.system / 'GD3D11' / 'auto_settings.ini').unlink(missing_ok=True)
        self.restore_settings()


def default_title():
    """$GD3D11_AUTOMATION_TITLE, else "<worktree folder> <branch>" of the checkout this script runs from."""
    if os.environ.get('GD3D11_AUTOMATION_TITLE'):
        return os.environ['GD3D11_AUTOMATION_TITLE']
    repo = Path(__file__).resolve().parent.parent
    try:
        branch = subprocess.run(['git', '-C', str(repo), 'rev-parse', '--abbrev-ref', 'HEAD'], capture_output=True,
                                text=True, timeout=10).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        branch = ''
    return f'{repo.name} {branch}'.strip()


def run_once(a, api, overrides, label=None):
    title = a.title or default_title()
    g = Game(a.game, label, sound=a.sound, title=f'{title} {label}' if label else title)
    try:
        g.apply_settings(api, overrides)
        print(f'== launch api={api or "(ini)"} set={overrides} out={g.out}')
        g.launch(a.args.split())
        if a.wait is not None:
            time.sleep(a.wait)
        elif '-nomenu' in a.args.split():
            t0 = time.time()
            s = g.waitfor('ingame', 300)
            print(f'  in game after {time.time() - t0:.1f} s' if s else '  warning: not in game after 300 s')
        else:
            time.sleep(30)  # main menu: no game state to wait on yet
        g.steps(a.steps)
    finally:
        g.finish()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('mode', choices=['run', 'sweep'])
    p.add_argument('--game', default='g2', choices=['g1', 'g2'])
    p.add_argument('--allow-real-install', action='store_true',
                   help='run even if the game folder has no .gd3d11-instance marker (a real install, not a copy)')
    p.add_argument('--api', default='', help='D3D11|D3D12|Vulkan|DX7 (comma list in sweep mode); DX7 = the game without GD3D11')
    p.add_argument('--set', action='append', default=[], help='Section.Key=Value for UserSettings.ini (repeatable)')
    p.add_argument('--set-each', default='', help='sweep: variants "A=1|A=2"; a variant may hold ","-joined sets')
    p.add_argument('--args', default='', help='extra Gothic command line, e.g. "-nomenu -zwindow"')
    p.add_argument('--new-game', action='store_true', help='-nomenu: skip MENU_MAIN, start a new game directly')
    p.add_argument('--world', default='', help='-3D:<world.zen> (with --new-game), no spaces, e.g. NewWorld\\NewWorld.zen')
    p.add_argument('--time', default='', help='-time:HH:MM initial in-game time (with --new-game)')
    p.add_argument('--load-save', type=int, default=None, metavar='SLOT',
                   help='-nomenu -GLOADSAVE:SLOT: load savegame slot SLOT (Saves/savegameSLOT) instead of a new game')
    p.add_argument('--sound', action='store_true', help='keep sound and music (default: silent)')
    p.add_argument('--videos', action='store_true',
                   help='-GAUTOMATIONVIDEOS: play Bink videos (logos, intro) instead of skipping them')
    p.add_argument('--wait', type=float, default=None,
                   help='seconds after the window appears before steps run (default: wait until in game with '
                        '--new-game/--load-save, else 30)')
    p.add_argument('--steps', default='shot:menu')
    p.add_argument('--title', default='', help='job label for the window title, e.g. the thread or task name '
                                                '(default: $GD3D11_AUTOMATION_TITLE, else worktree folder + git branch)')
    a = p.parse_args()
    global ALLOW_REAL_INSTALL
    ALLOW_REAL_INSTALL = ALLOW_REAL_INSTALL or a.allow_real_install
    extra = a.args.split()
    if a.load_save is not None:
        slot = Path(os.environ.get('G2_SYSTEM_PATH' if a.game == 'g2' else 'G1_SYSTEM_PATH', '.')).parent / 'Saves' / f'savegame{a.load_save}'
        if not slot.exists():
            sys.exit(f'no savegame in slot {a.load_save} ({slot})')
        extra.append(f'-GLOADSAVE:{a.load_save}')
    if a.new_game or a.world or a.time or a.load_save is not None:
        extra.append('-nomenu')
    if a.world: extra.append('-3D:' + a.world)
    if a.time: extra.append('-time:' + a.time)
    if a.videos: extra.append('-GAUTOMATIONVIDEOS')
    a.args = ' '.join(extra)
    if a.mode == 'run':
        run_once(a, a.api, a.set)
    else:
        variants = a.set_each.split('|') if a.set_each else ['']
        for api, var in itertools.product(a.api.split(',') if a.api else [''], variants):
            ov = a.set + [v for v in var.split(',') if v]
            tag = f'{api or "default"}_{var.replace("=", "-").replace(",", "_")}'.strip('_')
            run_once(a, api, ov, time.strftime('%H%M%S_') + tag)


if __name__ == '__main__':
    main()
