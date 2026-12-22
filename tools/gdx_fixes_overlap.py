"""Checks that ddraw.dll (D3D11Engine) and GDX_Fixes.dll never patch or hook the same bytes of the game exe.

Collects, per game (G2 2.6 fix, G1 1.08k):
- GDX_Fixes: every Code / BytePatch table entry in GDX_Fixes/Fixes/*.cpp (hook prologues, call sites, byte patches).
- ddraw: PatchAddr / PatchJMP / PatchCall sites, DetourAttach(Typed) targets (resolved through HookedFunctions.h and
  GothicMemoryLocations*.h), and raw VirtualProtect writes on a GothicMemoryLocations or literal address, after
  evaluating #if/#ifdef for that game's build define.
Reports every overlapping byte range and every GDX address that ddraw's sources still mention (a leftover install).
DisposeVobs is hooked by both on purpose (Detours chains the two detours); it is listed but not an error.
The runtime counterpart is GDX_Fixes' -GDXFIXESAUDIT, which diffs the loaded exe against the file on disk.

  python tools/gdx_fixes_overlap.py [--markdown]
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ENGINE = os.path.join(ROOT, 'D3D11Engine')
FIXES = os.path.join(ROOT, 'GDX_Fixes', 'Fixes')
GAMES = {
    'G2': ('BUILD_GOTHIC_2_6_fix', 'GothicMemoryLocations2_6_fix.h'),
    'G1': ('BUILD_GOTHIC_1_08k', 'GothicMemoryLocations1_08k.h'),
}
# Hooked by both DLLs on purpose, Detours chains them: zCWorld::DisposeVobs (GDX counts the nesting, ddraw resets
# its vob state) and oCWorld::RemoveVob (GDX updates its vob name index, ddraw only passes through).
SHARED_OK = {'G2': {0x00623960, 0x007800C0}, 'G1': {0x005F55F0, 0x006D6EF0}}
HOOK_BYTES = 5   # Detours writes a JMP rel32

ARRAY = re.compile(r'constexpr\s+(Code|BytePatch)\s+k(\w+?)_(G1|G2)\[\]\s*=\s*\{(.*?)\n\s*\};', re.S)
ENTRY = re.compile(r'\{\s*(0x[0-9A-Fa-f]+)\s*,\s*((?:"(?:\\x[0-9A-Fa-f]{2})*"(?:sv)?\s*)+)', re.S)
HEXBYTES = re.compile(r'\\x([0-9A-Fa-f]{2})')


def read(path):
    with open(path, encoding='utf-8-sig', errors='replace') as f:
        return f.read()


def gdx_sites():
    sites = {'G1': [], 'G2': []}
    for name in sorted(os.listdir(FIXES)):
        if not name.endswith('.cpp'):
            continue
        fix = name[:-4]
        for kind, table, game, body in ARRAY.findall(read(os.path.join(FIXES, name))):
            for addr, literals in ENTRY.findall(body):
                first = re.match(r'"((?:\\x[0-9A-Fa-f]{2})*)"', literals.strip()).group(1)
                size = len(HEXBYTES.findall(first))
                if table.startswith(('Function', 'Hook', 'Detour')):
                    size = max(size, HOOK_BYTES)
                sites[game].append((int(addr, 16), size, f'{fix} ({table})'))
    return sites


def preprocess(text, defines):
    """Keeps the lines active for this set of defines (a small #if/#ifdef/#elif/#else/#endif evaluator)."""
    out, stack = [], []   # stack of [taking, any_taken, parent_active]

    def active():
        return all(s[0] for s in stack)

    def evaluate(expr):
        expr = re.sub(r'//.*', '', expr)
        expr = re.sub(r'defined\s*\(\s*(\w+)\s*\)', lambda m: ' 1 ' if m.group(1) in defines else ' 0 ', expr)
        expr = re.sub(r'defined\s+(\w+)', lambda m: ' 1 ' if m.group(1) in defines else ' 0 ', expr)
        expr = expr.replace('&&', ' and ').replace('||', ' or ').replace('!', ' not ').replace(' not =', '!=')
        expr = re.sub(r'\b[A-Za-z_]\w*\b', lambda m: m.group(0) if m.group(0) in ('and', 'or', 'not') else ('1' if m.group(0) in defines else '0'), expr)
        try:
            return bool(eval(expr, {}, {}))
        except Exception:
            return False

    for line in text.splitlines():
        s = line.strip()
        m = re.match(r'#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)', s)
        if not m:
            out.append(line if active() else '')
            continue
        d, rest = m.group(1), m.group(2).strip()
        if d in ('ifdef', 'ifndef', 'if'):
            parent = active()
            cond = (rest.split()[0] in defines) if d == 'ifdef' else (rest.split()[0] not in defines) if d == 'ifndef' else evaluate(rest)
            stack.append([cond, cond, parent])
        elif d == 'elif' and stack:
            cond = not stack[-1][1] and evaluate(rest)
            stack[-1][0] = cond
            stack[-1][1] |= cond
        elif d == 'else' and stack:
            stack[-1][0] = not stack[-1][1]
            stack[-1][1] = True
        elif d == 'endif' and stack:
            stack.pop()
        out.append('')
    return '\n'.join(out)


def memory_locations(header):
    """'Class::Name' -> address from a GothicMemoryLocations header."""
    names, stack = {}, []
    for line in read(os.path.join(ENGINE, header)).splitlines():
        s = re.sub(r'//.*', '', line)
        m = re.match(r'\s*(?:struct|namespace)\s+(\w+)\s*\{?', s)
        if m:
            stack.append(m.group(1))
            if '{' not in s:
                stack[-1] = m.group(1)
        m = re.search(r'static\s+const\s+(?:unsigned\s+)?int\s+(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)', s)
        if m and stack:
            names[f'{stack[-1]}::{m.group(1)}'] = int(m.group(2), 0)
        for _ in range(s.count('}')):
            if stack:
                stack.pop()
    return names


def ddraw_sites(game):
    define, header = GAMES[game]
    gml = memory_locations(header)

    def resolve(expr):
        expr = expr.strip()
        m = re.fullmatch(r'\(?\s*(?:\(\s*(?:unsigned\s+int|DWORD|uintptr_t|int)\s*\)\s*)?(0x[0-9A-Fa-f]+)\s*\)?', expr)
        if m:
            return int(m.group(1), 16)
        m = re.search(r'GothicMemoryLocations::(\w+)::(\w+)', expr)
        if m:
            return gml.get(f'{m.group(1)}::{m.group(2)}')
        m = re.search(r'\b(0x[0-9A-Fa-f]{6,8})\b', expr)
        return int(m.group(1), 16) if m else None

    def arith(expr):
        """Size argument: a number or GothicMemoryLocations arithmetic (End - Start)."""
        expr = re.sub(r'GothicMemoryLocations::(\w+)::(\w+)', lambda m: str(gml.get(f'{m.group(1)}::{m.group(2)}', 'None')), expr)
        expr = re.sub(r'sizeof\s*\([^)]*\)', '4', expr)
        try:
            v = eval(expr, {}, {}) if re.fullmatch(r'[\s\d+\-*()xXa-fA-F]+', expr) else None
        except Exception:
            v = None
        return v if isinstance(v, int) and 0 < v < 0x10000 else 1

    sources = {}
    for name in os.listdir(ENGINE):
        if name.endswith(('.cpp', '.h')) and not name.startswith('GothicMemoryLocations'):
            sources[name] = preprocess(read(os.path.join(ENGINE, name)), {define})
    originals = {}   # OriginalFunctions member -> address (HookedFunctions.h initializers)
    for m in re.finditer(r'(\w+)\s*=\s*reinterpret_cast<[^>]*>\s*\(\s*(GothicMemoryLocations::\w+::\w+|0x[0-9A-Fa-f]+)\s*\)', sources.get('HookedFunctions.h', '')):
        originals[m.group(1)] = resolve(m.group(2))

    sites, unresolved = [], []
    for name, text in sources.items():
        for m in re.finditer(r'\bPatchAddr\s*\(\s*([^,]+),\s*((?:"(?:[^"\\]|\\.)*"\s*)+)\)', text):
            addr = resolve(m.group(1))
            size = sum(len(re.findall(r'\\x[0-9A-Fa-f]{2}|[^\\"]', lit)) for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(2)))
            (sites if addr else unresolved).append((addr, size, f'{name} PatchAddr') if addr else f'{name}: PatchAddr({m.group(1).strip()})')
        for m in re.finditer(r'\b(PatchJMP|PatchCall)\s*\(\s*([^,]+),', text):
            addr = resolve(m.group(2))
            (sites if addr else unresolved).append((addr, 5, f'{name} {m.group(1)}') if addr else f'{name}: {m.group(1)}({m.group(2).strip()})')
        for m in re.finditer(r'\bDetourAttach(?:Typed)?\s*\(\s*([^,]+),', text):
            target = m.group(1).strip()
            mm = re.search(r'OriginalFunctions\.(\w+)', target)
            addr = originals.get(mm.group(1)) if mm else resolve(target)
            if addr:
                sites.append((addr, HOOK_BYTES, f'{name} DetourAttach {mm.group(1) if mm else target}'))
            elif 'ppOriginal' not in target and 'g_origSetFilter' not in target:
                unresolved.append(f'{name}: DetourAttach({target})')
        for m in re.finditer(r'\bVirtualProtect\s*\(\s*([^,]+),\s*([^,]+?),\s*PAGE_', text):
            addr = resolve(m.group(1))
            if not addr:
                continue
            size_expr = m.group(2).strip()
            size = arith(size_expr)
            if not 0x400000 <= addr < 0x1000000:
                continue
            sites.append((addr, size, f'{name} VirtualProtect'))
    return sites, unresolved, sources


def main():
    markdown = '--markdown' in sys.argv
    gdx = gdx_sites()
    problems = 0
    for game in ('G2', 'G1'):
        ours, unresolved, sources = ddraw_sites(game)
        # PatchAddr helpers inside GothicMemoryLocations.h itself are definitions, not sites
        ours = [s for s in ours if s[2] != 'GothicMemoryLocations.h PatchAddr']
        print(f'== {game}: {len(gdx[game])} GDX_Fixes sites, {len(ours)} ddraw sites')
        rows = []
        for ga, gs, gname in gdx[game]:
            for da, ds, dname in ours:
                if ga < da + ds and da < ga + gs:
                    shared = ga in SHARED_OK[game] and da == ga
                    rows.append((ga, gs, gname, da, ds, dname, 'chained (expected)' if shared else 'OVERLAP'))
                    if not shared:
                        problems += 1
        text_all = '\n'.join(sources.values())
        for ga, gs, gname in gdx[game]:
            if '(Called' in gname:   # kCalled_* tables: engine functions a fix only calls, ddraw may call them too
                continue
            for spelled in {f'0x{ga:08X}', f'0x{ga:08x}', f'0x{ga:X}', f'0x{ga:x}'}:
                for name, text in sources.items():
                    if re.search(r'\b' + re.escape(spelled) + r'\b', text) and not any(r[0] == ga for r in rows):
                        rows.append((ga, gs, gname, ga, 0, f'{name} mentions it', 'LEFTOVER?'))
                        problems += 1
        if markdown:
            print('| GDX site | GDX fix | ddraw site | ddraw | Result |\n|---|---|---|---|---|')
        for ga, gs, gname, da, ds, dname, result in rows:
            if markdown:
                print(f'| 0x{ga:08X}+{gs} | {gname} | 0x{da:08X}+{ds} | {dname} | {result} |')
            else:
                print(f'  0x{ga:08X}+{gs:<3} {gname:45} 0x{da:08X}+{ds:<4} {dname:45} {result}')
        if not rows:
            print('  no shared bytes')
        for u in unresolved:
            print(f'  (not resolved: {u})')
    print('no collisions' if problems == 0 else f'{problems} problems')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
