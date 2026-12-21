#!/usr/bin/env python3
"""Tests GDX_Fixes' VdfReadAhead on a game's real Vdfs32g.dll, without the game.

  python tools/vdfs_stress/run.py [--game-dir "B:/Games/Gothic II"] [--seconds 8] [--raw] [--keep]

Builds vdfs_stress.cpp with the fix's own sources (x86), copies the game's vdfs/Union DLLs and two
archives into a scratch folder, then runs there:
  diff    394086 results of random seeks, tells and reads equal the plain DLL's
  fix     open/close only, small and big reads, own and shared files on 4-8 threads: no crash, no wrong data
  speed   4-byte reads against one global lock around every call
--raw also runs the plain DLL on 4 threads: Union's vdfs32g 1.0.0.1 is expected to crash or hang there (heap corruption).
The game folder is only read. Default: the folder above G2_SYSTEM_PATH. Exit code 1 if a test failed.
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
DLLS = ['Vdfs32g.dll', 'Shw32.dll', 'msvcr100.dll', 'msvcp100.dll', 'BugslayerUtil.dll', 'ImageHl2.dll', 'MsDbi.dll', 'SystemPack.ini']
ARCHIVES = ['Meshes.vdf', 'Meshes_Addon.vdf']
SOURCES = ['GDX_Fixes/GdxCore.cpp', 'GDX_Fixes/Audit.cpp', 'GDX_Fixes/Fixes/VdfReadAhead.cpp'] + [
    f'D3D11Engine/Detours/{n}.cpp' for n in ('creatwth', 'detours', 'disasm', 'disolarm', 'disolarm64', 'disolia64', 'disolx64', 'disolx86', 'image', 'modules')]


def archive_files(path):
    """Paths of an archive's files between 3 and 400 KB."""
    out = []
    with open(path, 'rb') as f:
        header = f.read(296)
        count, root = struct.unpack('<I', header[272:276])[0], struct.unpack('<I', header[288:292])[0]
        f.seek(root)
        table = f.read(count * 80)

    def walk(i, folder):
        while True:
            entry = table[i * 80:i * 80 + 80]
            name = entry[:64].rstrip(b' \0').decode('latin1')
            offset, size, kind, _ = struct.unpack('<4I', entry[64:])
            if kind & 0x80000000:
                walk(offset, folder + '\\' + name)
            elif 3000 < size < 400000:
                out.append(folder + '\\' + name)
            if kind & 0x40000000:
                return
            i += 1
    walk(0, '')
    return out


def build(work):
    vswhere = os.path.join(os.environ['ProgramFiles(x86)'], 'Microsoft Visual Studio', 'Installer', 'vswhere.exe')
    vs = subprocess.run([vswhere, '-latest', '-prerelease', '-property', 'installationPath'], capture_output=True, text=True).stdout.strip()
    obj = os.path.join(work, 'obj')
    os.makedirs(obj, exist_ok=True)
    flags = f'/nologo /c /O2 /MT /EHsc /std:c++latest /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /I"{ROOT}" /Fo"{obj}\\\\"'
    ours = [os.path.join(ROOT, s) for s in SOURCES if 'Detours' not in s] + [os.path.join(HERE, 'vdfs_stress.cpp')]
    detours = [os.path.join(ROOT, s) for s in SOURCES if 'Detours' in s]
    quote = lambda files: ' '.join(f'"{os.path.normpath(f)}"' for f in files)
    script = os.path.join(work, 'build.cmd')
    # Fixed at the game's own base: the addresses the fix checks for engine code are then mapped
    with open(script, 'w') as f:
        f.write(f'@call "{vs}\\VC\\Auxiliary\\Build\\vcvars32.bat" >nul\n'
                f'cl {flags} /FI"{ROOT}\\GDX_Fixes\\pch.h" {quote(ours)} || exit /b 1\n'
                f'cl {flags} {quote(detours)} || exit /b 1\n'
                f'link /nologo /BASE:0x400000 /FIXED /OUT:"{work}\\System\\vdfs_stress.exe" "{obj}\\*.obj" user32.lib || exit /b 1\n')
    r = subprocess.run(['cmd', '/c', script], cwd=work, capture_output=True, text=True, errors='replace')
    if r.returncode:
        sys.exit(r.stdout + r.stderr)


def run(work, args, timeout):
    exe = os.path.join(work, 'System', 'vdfs_stress.exe')
    try:
        r = subprocess.run([exe] + [str(a) for a in args], cwd=work, capture_output=True, text=True, errors='replace', timeout=timeout)
        code, lines = r.returncode, r.stdout.strip().splitlines()
    except subprocess.TimeoutExpired:
        code, lines = 'hung', []
    if isinstance(code, int) and code > 3:
        code = f'{code:#010x}'
    print(f'  {" ".join(str(a) for a in args):24} exit {code}: {" | ".join(lines[1:]) or " ".join(lines)}', flush=True)
    return code, lines


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--game-dir', default=os.path.dirname(os.environ.get('G2_SYSTEM_PATH', '').rstrip('\\/')))
    p.add_argument('--seconds', type=int, default=8)
    p.add_argument('--raw', action='store_true', help='also run the plain DLL on 4 threads (expected to crash or hang)')
    p.add_argument('--keep', action='store_true', help='keep the scratch folder')
    a = p.parse_args()
    if not os.path.isfile(os.path.join(a.game_dir, 'System', 'Vdfs32g.dll')):
        sys.exit('no System\\Vdfs32g.dll there: pass --game-dir or set G2_SYSTEM_PATH')

    work = tempfile.mkdtemp(prefix='vdfs_stress_')
    try:
        os.makedirs(os.path.join(work, 'System'))
        os.makedirs(os.path.join(work, 'Data'))
        for name in DLLS:
            if os.path.isfile(os.path.join(a.game_dir, 'System', name)):
                shutil.copy(os.path.join(a.game_dir, 'System', name), os.path.join(work, 'System'))
        files = []
        for name in ARCHIVES:
            source = os.path.join(a.game_dir, 'Data', name)
            if os.path.isfile(source):
                shutil.copy(source, os.path.join(work, 'Data'))
                files += archive_files(source)
        with open(os.path.join(work, 'files.txt'), 'w', encoding='latin1') as f:
            f.write('\n'.join(files))
        with open(os.path.join(work, 'vdfs.cfg'), 'w') as f:
            f.write('[VDFS]\nData\\*.VDF\n[END]\n')
        build(work)

        s, limit = a.seconds, a.seconds + 60
        if a.raw:
            print('plain DLL (expected to fail):')
            run(work, ['raw', 'own', 4, s, 0], limit)
            run(work, ['raw', 'own', 4, s, 700], limit)
        print('VdfReadAhead:')
        tests = [['diff'], ['fix', 'own', 4, s, 0], ['fix', 'own', 8, s, 700], ['fix', 'own', 4, s, 20000], ['fix', 'same', 8, s, 700]]
        bad = sum(run(work, t, 180 if t == ['diff'] else limit)[0] != 0 for t in tests)
        log = os.path.join(work, 'System', 'GDX_Fixes.log')
        if os.path.isfile(log):
            with open(log, errors='replace') as f:
                print('  ' + f.read().strip().replace('\n', '\n  '))
        print('4-byte reads, one global lock against VdfReadAhead:')
        for threads in (1, 4, 8):
            for mode in ('lock', 'fix'):
                bad += run(work, [mode, 'own', threads, s, 4], limit)[0] != 0
        print('ok' if not bad else f'{bad} FAILED')
        return 1 if bad else 0
    finally:
        if a.keep:
            print('kept', work)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
