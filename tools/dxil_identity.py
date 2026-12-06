#!/usr/bin/env python3
"""DXIL identity check for shader-source refactors that must not change D3D12 codegen.

Compiles every (file, entry, target, defines) the D3D12 backend passes to CompileFromFile (the same list
tools/validate_spirv.py builds) to DXIL, once per global macro set, and records a SHA-256 per blob.
Run it before an edit with --out, after it with --compare, on the same DXC.

Usage:  python tools/dxil_identity.py --dxc DXC --out base.json
        python tools/dxil_identity.py --dxc DXC --out new.json --compare base.json
To use the x86 dxcompiler.dll the game ships, pass --dxc tools/dxc_x86/dxc_x86.exe with DXC_DLL set to it
(its dxil.dll must sit next to it). Defines in IGNORED_DEFINES only steer the Vulkan path, so they are left
out of the comparison key: an entry that gains one must still produce the same DXIL.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import validate_spirv as vs  # noqa: E402

# Release DXIL flags of D3D12ShaderBackend.cpp (CompileSource), with native 16-bit types.
DXIL_ARGS = ["-O3", "-enable-16bit-types", "-all-resources-bound",
             "-D", "GD_HEAP(i)=ResourceDescriptorHeap[i]",
             "-D", "GD_HEAP_NONUNIFORM(i)=ResourceDescriptorHeap[NonUniformResourceIndex(i)]"]
# Layout selectors (include/PushLayout.hlsli): which root signature's push block a shared file declares.
IGNORED_DEFINES = {"GD_PUSH_LAYOUT_OFF", "SKELETAL_GHOST", "PREVIEW_GHOST", "PREVIEW_SKELETAL", "WORLD_TRANSPARENCY",
                   "HIZ_REDUCE", "VOBCULL_SCENE_ARGS"}


def key_of(entry, globals_):
    file, ep, target, defines = entry
    d = " ".join(f"{n}={v}" for n, v in defines if n not in IGNORED_DEFINES)
    g = " ".join(f"{n}={v}" for n, v in globals_)
    return f"{file}:{ep} {target} [{d}] {{{g}}}"


def run_one(dxc, entry, globals_):
    file, ep, target, defines = entry
    macro_args = []
    for name, value in list(defines) + globals_:
        macro_args += ["-D", f"{name}={value}"]
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "out.bin")
        cmd = [dxc, *DXIL_ARGS, "-I", ".", "-E", ep, "-T", target, *macro_args, file, "-Fo", out]
        r = subprocess.run(cmd, cwd=vs.SHADER_DIR, capture_output=True, text=True)
        # Some DXC builds exit 0 after a preprocessor error and leave a stale or empty blob: check stderr too.
        if r.returncode != 0 or not os.path.isfile(out) or "error:" in (r.stderr or ""):
            return "COMPILE FAILED: " + (r.stderr or r.stdout).strip()[:400]
        return hashlib.sha256(open(out, "rb").read()).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--compare")
    ap.add_argument("--filter")
    opts = ap.parse_args()
    dxc = os.path.abspath(opts.dxc)
    entries, unresolved = vs.collect_entries()
    for u in unresolved:
        print("UNRESOLVED", u)
    if opts.filter:
        entries = [e for e in entries if opts.filter in e[0] or opts.filter in e[1]]
    jobs = [(e, g) for e in entries for g in vs.GLOBAL_MACRO_SETS]
    hashes = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        futures = {pool.submit(run_one, dxc, e, g): key_of(e, g) for e, g in jobs}
        for f in concurrent.futures.as_completed(futures):
            k = futures[f]
            if k in hashes and hashes[k] != f.result():
                print("KEY COLLISION with different DXIL:", k)
            hashes[k] = f.result()
    json.dump(dict(sorted(hashes.items())), open(opts.out, "w"), indent=0)
    failed = [k for k, v in hashes.items() if v.startswith("COMPILE FAILED")]
    for k in failed:
        print("FAIL", k, hashes[k])
    print(f"{len(entries)} entries x {len(vs.GLOBAL_MACRO_SETS)} macro sets = {len(hashes)} blobs, {len(failed)} failed")
    if not opts.compare:
        return 1 if failed else 0
    base = json.load(open(opts.compare))
    same = sum(1 for k in hashes if base.get(k) == hashes[k])
    diff = [k for k in hashes if k in base and base[k] != hashes[k]]
    new = [k for k in hashes if k not in base]
    gone = [k for k in base if k not in hashes]
    for k in diff:
        print("DIFFERENT", k)
    for k in new:
        print("NEW", k)
    for k in gone:
        print("GONE", k)
    print(f"identical {same}, different {len(diff)}, new {len(new)}, gone {len(gone)}")
    return 1 if failed or diff or new or gone else 0


if __name__ == "__main__":
    sys.exit(main())
