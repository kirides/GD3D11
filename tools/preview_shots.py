#!/usr/bin/env python3
"""Takes the preview images of the F11 settings window from the running game.

Every setting has a scene in tools/preview_shots.json: a place, a camera, a time of day and a crop. The tool goes there,
lets the scene settle, stops the game clock ("clock hold": animations, water, wind, clouds and the day time all stand
still) and then takes one picture per option, changing nothing but that option. So all pictures of one setting show the
same moment from the same spot. The pictures go to tools/auto_out/previews as PNGs, and tools/preview_sheet.py packs them
into the texture the game loads, next to the ones that were not retaken. Rebuild afterwards: a header says what is where.

  python tools/preview_shots.py                     all scenes
  python tools/preview_shots.py --only rain,snow     some scenes
  python tools/preview_shots.py --only rain --draft   whole frames to tools/auto_out only, to look for a camera or crop
  python tools/preview_shots.py --list              scenes and the images they make

Runs in the background like tools/gothic_auto.py, on a copy of the game made by tools/make_instance_folder.ps1
(G2_SYSTEM_PATH). It starts from GD3D11's default settings, not from the copy's UserSettings.ini, which is restored
afterwards. Needs Pillow, ImageMagick and texconv. Scenes with the same launch settings share one game start.
All scenes take about 12 minutes. normal_maps only shows a difference with a normal map pack for Khorinis' upper town in
the copy (GD3D11/Textures/replacements/NormalMaps_Original); without one, leave it out.
Two runs show the same scene but not the same pixels: people walk about, and wind and swell depend on the time played.
So always retake whole scenes, and look at the pictures before committing them (someone may stand in the way).

preview_shots.json
  base      settings on top of the defaults, for every scene
  scenes    name -> {
    api       D3D12 (default), D3D11 or Vulkan
    launch    settings that only work from the start of the game or the world load
    time      "HH:MM"
    at        waypoint the hero is sent to (he is not in the picture unless the camera sees him)
    before    steps in gothic_auto.py's step language, run while the clock still runs (weather, NPCs, ...)
    camera    [x, y, z, yaw, pitch], as printed by the camget step
    settle    game seconds between arriving and stopping the clock (default 3)
    crop      [x, y, w, h] in pixels of the 1600x900 frame
    zoom      true: enlarge the crop pixel by pixel, for settings about single pixels; 128 or 256 wide scales evenly
    walk      true: the hero can walk in 'before' ("park:off;hold:w:2"); needs a game start of its own
    reload    true: reload the shaders for every option
    set       settings for the whole scene
    images    preview name -> settings of that option; "" as value for none. "A|B" saves one picture under both names.
              "step": MS lets that much game time pass first, for an effect that fades (wet ground)
  }
"""
import argparse, json, os, shutil, sys, time
from pathlib import Path

import gothic_auto as ga
import preview_sheet

HERE = Path(__file__).resolve().parent
FRAME = (1600, 900)
WIDTH = preview_sheet.WIDTH   # of the finished images
CLOCK_MS = 1000000   # the game's total time in every picture: the same waves and clouds in every run


def pairs(settings):
    return [f'{k}={v}' for k, v in settings.items()]


def start(api, settings, title, walk=False):
    """The game with GD3D11's default settings plus these, in the new game's start world. There Xardas starts to talk to
    the hero, and that talk stays open wherever the hero is sent: nobody else walks up to him. It also holds him, so for
    a scene where he has to walk he leaves before it begins."""
    g = ga.Game('g2', time.strftime('previews_%H%M%S_') + api, title=title)
    g.apply_settings(api, [])          # keeps a backup of the ini, which finish() puts back
    g.ini.write_bytes(b'')
    light = {'.'.join(k): v for k, v in ga.API_LIGHT_DEFAULTS[api == 'D3D11'].items()}
    for sk, v in {'Display.GraphicsAPI': api, **light, **settings}.items():
        ga._ini_set(g.ini, *sk.split('.', 1), v)
    exe = g.system / 'Gothic2_auto.exe'   # own name: AMD's driver keeps one shader cache per exe name
    if not exe.exists():
        shutil.copy2(g.exe, exe)
    g.exe = exe
    g.launch(['-nomenu', '-3D:NewWorld\\NewWorld.zen', '-time:12:00'])
    if not g.waitfor('ingame', 300):
        raise RuntimeError('not in game after 300 s')
    if walk:
        g.cmd('beam NW_CITY_HABOUR_02')
    elif not g.waitfor('dialog', 30):
        print('  Xardas does not talk')
    g.console('toggle desktop')   # no health bar, subtitles or messages in the picture
    return g


def clock(g, args):
    r = g.cmd('clock ' + args)
    if not r.startswith('OK') or args.startswith('step') and not g.waitfor('clock=held', 60):
        raise RuntimeError(f'clock {args}: {r}')


def built(g, limit=180.0):
    """Waits until no shader or pipeline is built any more; until then an effect may be missing in the picture. A change
    of settings starts that work a few frames later, so it has to stay idle for a while."""
    t0, first = time.time(), None
    while time.time() - t0 < limit:
        st = g.state()
        if st and st.get('compiling') == '0':
            first = first or (time.time(), int(st['frame']))
            if time.time() - first[0] > 0.4 and int(st['frame']) - first[1] > 20:
                return
        else:
            first = None
        time.sleep(0.05)
    print(f'  still building shaders after {limit:.0f} s')


def settled(g, label, limit=12.0, quiet=0.35):
    """Captures until two pictures in a row are the same but for noise: textures loaded, temporal filters converged."""
    from PIL import Image, ImageChops, ImageStat
    built(g)
    last, same, t0 = None, 0, time.time()
    while True:
        shot = g.grab(label)
        if not shot:
            raise RuntimeError(f'{label}: no picture from the game (see Log.txt)')
        with Image.open(shot) as img:
            now = img.convert('RGB')
        small = now.resize((now.width // 4, now.height // 4), Image.BOX)
        if last:
            same = same + 1 if max(ImageStat.Stat(ImageChops.difference(small, last)).mean) < quiet else 0
        if same >= 2:
            return now
        if time.time() - t0 > limit:
            print(f'  {label}: still changing after {limit:.0f} s, used as it is')
            return now
        last = small
        time.sleep(0.4)


def arrive(g, s):
    built(g)
    clock(g, 'run')
    g.freecam(False)                    # the hero sleeps while the camera is free
    if s.get('time'):
        g.console('set time ' + s['time'].replace(':', ' '))
    g.cmd('startrain 1')               # the day's own rain is over; a scene that wants some starts it in 'before'
    if s.get('at'):
        if not g.beam(s['at'], settle=1.0):
            raise RuntimeError(f'no waypoint {s["at"]}')
    if s.get('before'):
        g.steps(s['before'])
    if s.get('camera'):
        g.freecam_pos(','.join(map(str, s['camera'])), settle=0.5)
    clock(g, f'hold {CLOCK_MS - 1000 * s.get("settle", 3):.0f}')
    clock(g, f'step {1000 * s.get("settle", 3):.0f}')


def save(img, s, name):
    from PIL import Image
    side = (img.width - FRAME[0]) // 2
    if side > 0 and img.height > FRAME[1]:    # D3D11: the picture is of the window, with its frame
        img = img.crop((side, img.height - side - FRAME[1], side + FRAME[0], img.height - side))
    if img.size != FRAME:
        raise RuntimeError(f'the frame is {img.size}, expected {FRAME}')
    x, y, w, h = s['crop']
    img = img.crop((x, y, x + w, y + h))
    img = img.resize((WIDTH, round(h * WIDTH / w)), Image.NEAREST if s.get('zoom') else Image.LANCZOS)
    preview_sheet.PNGS.mkdir(parents=True, exist_ok=True)
    img.save(preview_sheet.PNGS / f'{name}.png')


def take(g, name, s, draft):
    print(f'== {name}')
    g.set_title(name)
    g._rt_overrides.clear()
    g.set_runtime(pairs(s.get('set', {})), reload=False)
    arrive(g, s)
    settled(g, f'{name}_0')
    for files, settings in s['images'].items():
        g._rt_overrides.clear()
        settings = dict(settings or {})
        step = settings.pop('step', 0)
        if not g.set_runtime(pairs({**s.get('set', {}), **settings}), reload=s.get('reload', False)):
            raise RuntimeError(f'{files}: settings not applied')
        if step:
            clock(g, f'step {step} 50')
        img = settled(g, files.split('|')[0])
        if not draft:
            for f in files.split('|'):
                save(img, s, f)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--only', default='', help='scene names, comma separated')
    p.add_argument('--draft', action='store_true', help='only keep the whole frames, in tools/auto_out')
    p.add_argument('--list', action='store_true')
    p.add_argument('--title', default='Preview images', help='shown in the title of the game window')
    a = p.parse_args()
    table = json.loads((HERE / 'preview_shots.json').read_text(encoding='utf-8'))
    scenes = table['scenes']
    only = [n for n in a.only.split(',') if n]
    if unknown := [n for n in only if n not in scenes]:
        sys.exit(f'no scene {", ".join(unknown)}; there are {", ".join(scenes)}')
    if a.list:
        for n, s in scenes.items():
            print(n, *('  ' + f for k in s['images'] for f in k.split('|')), sep='\n')
        return
    starts = {}
    for n, s in scenes.items():
        if not only or n in only:
            starts.setdefault((s.get('api', 'D3D12'), s.get('walk', False), tuple(s.get('launch', {}).items())), []).append(n)
    failed = []
    for (api, walk, launch), names in starts.items():
        g = None
        try:
            g = start(api, {**table['base'], **dict(launch)}, a.title, walk)
            for n in names:
                try:
                    take(g, n, scenes[n], a.draft)
                except RuntimeError as e:
                    if not g.alive():
                        raise
                    print(f'  FAILED: {e}')
                    failed.append(n)
        finally:
            if g:
                g.finish()
    if not a.draft:
        preview_sheet.build()
    if failed:
        sys.exit('failed scenes: ' + ', '.join(failed))


if __name__ == '__main__':
    main()
