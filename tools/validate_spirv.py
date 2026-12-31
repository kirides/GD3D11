#!/usr/bin/env python3
"""Offline SPIR-V validation of the D3D12 HLSL shaders (VULKAN_IMPLEMENTATION_PLAN.md, Phase 0).

MSBuild never compiles HLSL: both backends compile at runtime. This script finds every
(file, entry, target, defines) the D3D12 backend passes to CompileFromFile, compiles each with the
same DXC SPIR-V arguments the engine uses (D3D12ShaderBackend.cpp: AppendSpirvArguments), runs
spirv-val on the result, then checks the module's reflection (spirv-cross --reflect) against the Vulkan
lowering (VulkanRhiPipeline.cpp: kShiftB/T/U/S, kRegistersPerClass; see check_reflection).

Usage:  python tools/validate_spirv.py [--dxc PATH] [--spirv-val PATH] [--filter SUBSTR] [--keep DIR] [--debug]
Needs the Vulkan SDK (dxc.exe with SPIR-V codegen, spirv-val.exe, spirv-cross.exe); found via VULKAN_SDK or
C:\\VulkanSDK. --no-reflect skips the reflection checks.
To test the x86 dxcompiler.dll the game ships (older than the SDK's), pass --dxc tools/dxc_x86/dxc_x86.exe
with DXC_DLL set to that DLL; --debug uses the -Zi -O1 flags of DEBUG_D3D11 builds.
--descriptor-heap (native VK_EXT_descriptor_heap) needs DXC 1.10.2611+ (Microsoft.Direct3D.DXC nuget, x64/dxc.exe)
and --heap-stride, the device's slot stride (default 64).
"""
import argparse
import concurrent.futures
import glob
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ENGINE_DIR = os.path.join(ROOT, "D3D11Engine", "D3D12Engine")
SHADER_DIR = os.path.join(ROOT, "D3D11Engine", "Shaders", "D3D12")

# Keep in sync with AppendSpirvArguments + the release flags in D3D12ShaderBackend.cpp.
SPIRV_ARGS = [
    "-spirv", "-fspv-target-env=vulkan1.3", "-fvk-use-dx-layout",
    "-fspv-use-unknown-image-format", "-fvk-support-nonzero-base-instance", "-fvk-support-nonzero-base-vertex",
    "-fvk-b-shift", "0", "0", "-fvk-t-shift", "16", "0",
    "-fvk-u-shift", "32", "0", "-fvk-s-shift", "48", "0",
    "-fvk-bind-resource-heap", "0", "1",
    "-O3", "-enable-16bit-types",
]

# D3D12ShaderBackend::AppendGlobalMacros adds these to every compile; cover each value once.
GLOBAL_MACRO_SETS = [
    [("NORMAL_MAP_RESTORE_Z", "0"), ("NORMAL_MAP_MODE", "1"), ("IGPU_TUNING", "0")],
    [("NORMAL_MAP_RESTORE_Z", "1"), ("NORMAL_MAP_MODE", "2"), ("IGPU_TUNING", "1")],
    # integrated-GPU tuning with the optional lit-shader features compiled out
    [("NORMAL_MAP_RESTORE_Z", "1"), ("NORMAL_MAP_MODE", "1"), ("IGPU_TUNING", "1"), ("FEAT_RT_SHADOWS", "0"), ("FEAT_OPAQUE_SSR", "0"), ("FEAT_DDGI", "0"), ("FEAT_WETNESS", "0"), ("FEAT_SNOW", "0")],
    # what the default settings compile
    [("NORMAL_MAP_RESTORE_Z", "1"), ("NORMAL_MAP_MODE", "1"), ("IGPU_TUNING", "0"), ("FEAT_RT_SHADOWS", "0"), ("FEAT_DDGI", "0"), ("FEAT_SNOW", "0")],
]

TARGET_ALIASES = {"Shadermodel_VS": "vs_6_6", "Shadermodel_PS": "ps_6_6", "Shadermodel_CS": "cs_6_6",
                  "Shadermodel_HS": "hs_6_6", "Shadermodel_DS": "ds_6_6"}

# --msaa: D3D12PipelineState::CreateMsaaSet's shaders (D3D12ShaderBackend::AddMsaaVariants keeps the same lists).
MSAA_FILES = {"World.hlsl", "DepthPrepass.hlsl", "Vob.hlsl", "Skeletal.hlsl", "Vegetation.hlsl", "Sky.hlsl",
              "HeightFog.hlsl", "FogZones.hlsl", "Water.hlsl", "MsaaResolve.hlsl"}
MSAA_VIS_FILES = {"VisClassify.hlsl", "VisResolve.hlsl", "VisResolveVob.hlsl", "VisResolveSkel.hlsl"}   # with VisBufferResolve
MSAA_SKIP = "GBuf|Rim|Transparent|Snow|Ghost|Blend|PSVisible"

# Call name -> index of the defines argument.
CALLS = {"CompileFromFile": 4, "makeComputePSO": 5, "CompileWorldPullVs": 2}


# Vulkan lowering of space-0 registers (VulkanRhiPipeline.cpp): binding = class shift + register, 16 per class.
REGISTERS_PER_CLASS = 16
CLASS_NAMES = ("b (CBV)", "t (SRV)", "u (UAV)", "s (sampler)")
HEAP_SET = 1                 # -fvk-bind-resource-heap 0 1: ResourceDescriptorHeap is set 1 binding 0
PUSH_LIMIT = 256             # push layouts need maxPushConstantsSize >= 256 (VulkanRhiDevice.cpp: PushLayouts)
UBO_LIMIT = 65536            # a D3D12 cbuffer is at most 64 KiB; Vulkan guarantees only 16 KiB, every desktop GPU 64 KiB
SCALAR_SIZE = {"float": 4, "int": 4, "uint": 4, "bool": 4, "half": 2, "short": 2, "ushort": 2,
               "double": 8, "int64": 8, "uint64": 8}
VEC_PREFIX = {"vec": "float", "ivec": "int", "uvec": "uint", "bvec": "bool", "f16vec": "half",
              "i16vec": "short", "u16vec": "ushort", "dvec": "double", "i64vec": "int64", "u64vec": "uint64"}


def type_size(types, name, member=None):
    """Byte size of a reflected member/type under its layout decorations; None if not derivable."""
    member = member or {}
    if name in types:   # struct
        size = 0
        for m in types[name]["members"]:
            s = type_size(types, m["type"], m)
            if s is None or "offset" not in m:
                return None
            size = max(size, m["offset"] + s)
        elem = size
    else:
        mt = re.fullmatch(r"(f16|d|i|u|)mat(\d)(?:x(\d))?", name)
        mv = re.fullmatch(r"(\w*?vec)(\d)", name)
        if mt:
            cols, rows = int(mt.group(2)), int(mt.group(3) or mt.group(2))
            scalar = {"f16": 2, "d": 8}.get(mt.group(1), 4)
            stride = member.get("matrix_stride", 16)
            # GLSL matCxR; row_major stores rows as the strided vectors
            elem = (rows - 1) * stride + cols * scalar if member.get("row_major") else (cols - 1) * stride + rows * scalar
        elif mv and mv.group(1) in VEC_PREFIX:
            elem = SCALAR_SIZE[VEC_PREFIX[mv.group(1)]] * int(mv.group(2))
        elif name in SCALAR_SIZE:
            elem = SCALAR_SIZE[name]
        else:
            return None
    dims = member.get("array", [])
    if dims:
        if not all(member.get("array_size_is_literal", [True] * len(dims))) or 0 in dims or "array_stride" not in member:
            return None
        count = 1
        for d in dims:
            count *= d
        return (count - 1) * member["array_stride"] + elem
    return elem


def check_reflection(refl):
    """Problems the Vulkan lowering would only show at runtime (or not at all): a register past its class range
    lands on another class's binding, a resource outside set 0 / the heap set, a push block or cbuffer too big."""
    problems = []
    types = refl.get("types", {})
    # resource kind -> register class it must come from (0 b, 1 t, 2 u, 3 s)
    def class_of(kind, r):
        if kind == "ubos":
            return 0
        if kind in ("separate_images", "acceleration_structures"):
            return 1
        if kind == "ssbos":
            return 1 if r.get("readonly") else 2
        if kind == "images":
            return 2
        if kind == "separate_samplers":
            return 3
        return None
    seen = {}
    for kind in ("ubos", "ssbos", "textures", "separate_images", "separate_samplers", "images",
                 "acceleration_structures", "subpass_inputs"):
        for r in refl.get(kind, []):
            name, dset, binding = r.get("name", "?"), r.get("set"), r.get("binding")
            if dset == HEAP_SET:
                if binding != 0:
                    problems.append(f"{name}: set {HEAP_SET} binding {binding}; the heap set only has binding 0")
                continue
            if dset != 0:
                problems.append(f"{name}: descriptor set {dset}; only register space 0 lowers")
                continue
            cls = class_of(kind, r)
            if cls is None:
                problems.append(f"{name}: {kind} has no D3D12 register class (combined image samplers are not lowered)")
                continue
            if binding is None or binding // REGISTERS_PER_CLASS != cls:
                got = CLASS_NAMES[binding // REGISTERS_PER_CLASS] if binding is not None and binding < 4 * REGISTERS_PER_CLASS else "none"
                problems.append(f"{name}: {CLASS_NAMES[cls]} resource at binding {binding}, which is the "
                                f"{got} range; register {binding - cls * REGISTERS_PER_CLASS if binding is not None else '?'}"
                                f" >= {REGISTERS_PER_CLASS} spills into the next class")
            if binding in seen and seen[binding] != (kind, cls):
                problems.append(f"{name}: binding {binding} is also a {seen[binding][0]}")
            seen.setdefault(binding, (kind, cls))
            if kind == "ubos" and r.get("block_size", 0) > UBO_LIMIT:
                problems.append(f"{name}: cbuffer is {r['block_size']} B, more than {UBO_LIMIT} B")
    for p in refl.get("push_constants", []):
        size = type_size(types, p["type"])
        if size is None:
            problems.append(f"{p.get('name', '?')}: push block size not derivable from the reflection")
        elif size > PUSH_LIMIT:
            problems.append(f"{p.get('name', '?')}: push block is {size} B, more than {PUSH_LIMIT} B")
    return problems


def find_tool(explicit, name, required=True):
    if explicit:
        return os.path.abspath(explicit)   # DXC runs with cwd = the shader folder
    candidates = []
    if os.environ.get("VULKAN_SDK"):
        candidates.append(os.path.join(os.environ["VULKAN_SDK"], "Bin", name))
    candidates += sorted(glob.glob(os.path.join("C:\\", "VulkanSDK", "*", "Bin", name)), reverse=True)
    for c in candidates:
        if os.path.isfile(c):
            return c
    if not required:
        return None
    sys.exit(f"{name} not found; pass it explicitly or set VULKAN_SDK")


def split_args(text, start):
    """Splits the argument list of the call whose '(' is at text[start]. Returns (args, end)."""
    depth, args, cur, i, in_str = 0, [], [], start, False
    while i < len(text):
        ch = text[i]
        if in_str:
            cur.append(ch)
            if ch == "\\":
                cur.append(text[i + 1])
                i += 1
            elif ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
            cur.append(ch)
        elif ch in "([{":
            depth += 1
            if depth > 1:
                cur.append(ch)
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                args.append("".join(cur).strip())
                return args, i
            cur.append(ch)
        elif ch == "," and depth == 1:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
        i += 1
    return args, i


def parse_macro_arrays(text):
    arrays = {}
    for m in re.finditer(r"D3D_SHADER_MACRO\s+(\w+)\[\]\s*=\s*\{(.*?)\};", text, re.S):
        pairs = re.findall(r'\{\s*"(\w+)"\s*,\s*"([^"]*)"\s*\}', m.group(2))
        arrays[m.group(1)] = pairs
    return arrays


def collect_entries():
    entries, unresolved = set(), []
    for path in sorted(glob.glob(os.path.join(ENGINE_DIR, "*.cpp"))):
        text = open(path, encoding="utf-8", errors="replace").read()
        macros = parse_macro_arrays(text)
        for call, defines_index in CALLS.items():
            for m in re.finditer(r"\b" + call + r"\s*\(", text):
                args, _ = split_args(text, m.end() - 1)
                if len(args) < 3 or not args[0].startswith('"') or not args[1].startswith('"'):
                    continue   # the helper's own definition / forwarding body
                target = TARGET_ALIASES.get(args[2], args[2].strip('"'))
                if call == "makeComputePSO":
                    target = "cs_6_6"
                elif call == "CompileWorldPullVs":
                    target = "vs_6_6"
                expr = args[defines_index] if len(args) > defines_index else ""
                # `cond ? a : b` (a PSO variant chosen at runtime): compile both branches.
                tern = re.fullmatch(r"[^?]+\?\s*(\w+)\s*:\s*(\w+)", expr)
                for name in (tern.groups() if tern else (expr,)):
                    defines = ()
                    if name not in ("nullptr", ""):
                        if name not in macros:
                            unresolved.append(f"{os.path.basename(path)}: defines '{name}' for {args[0]} {args[1]}")
                            continue
                        defines = tuple(macros[name])
                    entries.add((args[0].strip('"'), args[1].strip('"'), target, defines))
    return sorted(entries), unresolved


def write_wrapper(tmp, file):
    """Like the engine (D3D12ShaderBackend.cpp), every shader starts with include/HeapCheck.hlsl."""
    wrapper = os.path.join(tmp, "gd_wrap_" + file)
    with open(wrapper, "w", encoding="utf-8") as w:
        w.write(f'#include "include/HeapCheck.hlsl"\n#include "{file}"\n')
    return wrapper


def run_one(dxc, spirv_val, spirv_cross, entry, globals_, keep_dir):
    file, ep, target, defines = entry
    macro_args = []
    for name, value in list(defines) + globals_:
        macro_args += ["-D", f"{name}={value}"]
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(keep_dir or tmp, f"{file}.{ep}.{abs(hash((defines, tuple(globals_))))}.spv")
        cmd = [dxc, *SPIRV_ARGS, "-I", ".", "-E", ep, "-T", target, *macro_args, write_wrapper(tmp, file), "-Fo", out]
        r = subprocess.run(cmd, cwd=SHADER_DIR, capture_output=True, text=True)
        if r.returncode != 0:
            return False, "compile", (r.stderr or r.stdout).strip()
        v = subprocess.run([spirv_val, "--target-env", "vulkan1.3", "--scalar-block-layout", out],
                           capture_output=True, text=True)
        if v.returncode != 0:
            return False, "validate", (v.stderr or v.stdout).strip()
        if spirv_cross:
            x = subprocess.run([spirv_cross, out, "--reflect"], capture_output=True, text=True)
            if x.returncode != 0:
                return False, "reflect", (x.stderr or x.stdout).strip()
            problems = check_reflection(json.loads(x.stdout))
            if problems:
                return False, "reflect", "\n  ".join(problems)
        return True, "", ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc")
    ap.add_argument("--spirv-val")
    ap.add_argument("--spirv-cross")
    ap.add_argument("--no-reflect", action="store_true", help="skip the spirv-cross reflection checks")
    ap.add_argument("--filter", help="only files/entries containing this substring")
    ap.add_argument("--keep", help="keep the .spv files in this directory")
    ap.add_argument("--list", action="store_true", help="only list the extracted entries")
    ap.add_argument("--debug", action="store_true", help="-Zi -O1 like DEBUG_D3D11 builds instead of -O3")
    ap.add_argument("--descriptor-heap", action="store_true",
                    help="native VK_EXT_descriptor_heap lowering (-fspv-use-descriptor-heap) instead of the emulated heap")
    ap.add_argument("--heap-stride", type=int, default=64,
                    help="--descriptor-heap slot stride in bytes (VulkanDevice.cpp: HeapSlotStride, a power of two 8..256)")
    ap.add_argument("--msaa", type=int, metavar="N", help="the opaque scene shaders as the MSAA set compiles them (GD_MSAA=N)")
    ap.add_argument("--no-16bit", action="store_true",
                    help="the path for GPUs without shaderFloat16 (Pascal): no -enable-16bit-types, USE_FP16_LIGHTING=0")
    opts = ap.parse_args()
    if opts.no_16bit:
        SPIRV_ARGS.remove("-enable-16bit-types")
        for g in GLOBAL_MACRO_SETS:
            g.append(("USE_FP16_LIGHTING", "0"))
    if opts.descriptor_heap:
        i = SPIRV_ARGS.index("-fvk-bind-resource-heap")
        # Like AppendSpirvArguments + the GD_NATIVE_HEAP macros: without a stride DXC emits an unlaid-out heap array.
        SPIRV_ARGS[i:i + 3] = ["-fspv-use-descriptor-heap", "-fvk-resource-heap-stride", str(opts.heap_stride),
                               "-D", "GD_NATIVE_HEAP=1", "-D", f"GD_NATIVE_HEAP_STRIDE={opts.heap_stride}"]
    if opts.debug:
        i = SPIRV_ARGS.index("-O3")
        SPIRV_ARGS[i:i + 1] = ["-Zi", "-O1"]

    entries, unresolved = collect_entries()
    if opts.msaa:
        entries = [e for e in entries if e[0] in MSAA_VIS_FILES or e[1] == "PSSnowFieldVis" or (e[0] in MSAA_FILES
                   and (any(n == "VISBUFFER" for n, _ in e[3]) or not re.search(MSAA_SKIP, e[1])))]
        for g in GLOBAL_MACRO_SETS:
            g.append(("GD_MSAA", str(opts.msaa)))
    if opts.filter:
        entries = [e for e in entries if opts.filter in e[0] or opts.filter in e[1]]
    for u in unresolved:
        print("UNRESOLVED", u)
    if opts.list:
        for e in entries:
            print(*e[:3], " ".join(f"{n}={v}" for n, v in e[3]))
        print(f"{len(entries)} entries")
        return 0

    dxc = find_tool(opts.dxc, "dxc.exe")
    if opts.descriptor_heap:
        # -fvk-resource-heap-stride needs DXC 1.10.2611+ (the engine's own probe: IsDescriptorHeapCodegenAvailable);
        # the Vulkan SDK's dxc.exe is older. The nuget package Microsoft.Direct3D.DXC has a fitting x64 dxc.exe.
        ver = subprocess.run([dxc, "--version"], capture_output=True, text=True).stdout
        m = re.search(r"\((\d+)\.(\d+)\.(\d+)", ver)
        if not m or tuple(map(int, m.groups())) < (1, 10, 2611):
            sys.exit(f"--descriptor-heap needs DXC 1.10.2611 or newer; {dxc} is {ver.strip() or 'unknown'}. Pass --dxc.")
    spirv_val = find_tool(opts.spirv_val, "spirv-val.exe")
    spirv_cross = None if opts.no_reflect else find_tool(opts.spirv_cross, "spirv-cross.exe", required=False)
    if not opts.no_reflect and not spirv_cross:
        print("note: spirv-cross.exe not found, reflection checks skipped")
    if opts.keep:
        opts.keep = os.path.abspath(opts.keep)   # DXC runs with cwd = the shader folder
        os.makedirs(opts.keep, exist_ok=True)

    jobs = [(e, g) for e in entries for g in GLOBAL_MACRO_SETS]
    failures = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        futures = {pool.submit(run_one, dxc, spirv_val, spirv_cross, e, g, opts.keep): (e, g) for e, g in jobs}
        for f in concurrent.futures.as_completed(futures):
            ok, stage, msg = f.result()
            if not ok:
                failures += 1
                (file, ep, target, defines), g = futures[f]
                print(f"FAIL [{stage}] {file}:{ep} ({target}) {dict(defines + tuple(g))}\n  {msg}\n")
    print(f"{len(entries)} entries x {len(GLOBAL_MACRO_SETS)} global macro sets: "
          f"{len(jobs) - failures} passed, {failures} failed, {len(unresolved)} unresolved")
    return 1 if failures or unresolved else 0


if __name__ == "__main__":
    sys.exit(main())
