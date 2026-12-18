#!/usr/bin/env python3
"""Fails when renderer code gains a new raw pointer to a ZenGin object, or to one of GothicAPI's wrappers, that it
keeps beyond a call.

Engine objects (zC*/oC*) die whenever the game decides; a raw pointer kept in a renderer struct or container is
how every use-after-free in this project started. New code keeps an EngineLifetime::Handle, or a wrapper
(VobInfo, MeshVisualInfo, ...) whose lifetime GothicAPI manages, instead. See EngineLifetime.h.

The wrappers themselves (VobInfo, SkeletalVobInfo, MeshInfo, ...) are freed when their vob leaves the world and all
at once on every world or savegame load (GothicAPI::ResetVobs/ResetWorld), so a wrapper pointer kept across frames
dangles just the same. Code outside GothicAPI that keeps one across frames uses VobWrapperRef / WorldMeshRef
(WrapperRef.h) instead; GothicAPI's own headers, which own the wrappers, are not checked for them.

What counts: in renderer headers (D3D11Engine/**/*.h, without the engine-binding headers that describe the game's
own classes), a member-like declaration of such a pointer, or a container whose element or key type is one.
The existing ones are listed in tools/engine_pointer_baseline.txt; only lines that are not in it fail.
A pointer kept next to its EngineLifetime handle (or inside a WrapperRef) is exempt when its line says
`engine-ptr: managed` or `wrapper-ptr: managed`.

Usage:  python tools/check_engine_pointers.py            check (exit 1 on new raw engine pointers)
        python tools/check_engine_pointers.py --update   rewrite the baseline from the current tree
                                                          (only for a reviewed, deliberate exception)
"""
import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "D3D11Engine")
BASELINE = os.path.join(ROOT, "tools", "engine_pointer_baseline.txt")

# Headers that bind the game's own classes (their members ARE engine memory) and generated/third-party code.
SKIP_FILE = re.compile(r"^(z[A-Z]\w*|o[A-Z]\w*|GothicMemoryLocations\w*|HookedFunctions|Gothic_XTypes|zTypes)\.h$")
SKIP_DIR = {"imgui", "Shaders", "lib", "include", "packages", "x64", "Release", "Debug"}

ENGINE_T = r"(?:z|o)C[A-Z]\w*"
WRAPPER_T = (r"(?:BaseVobInfo|VobInfo|SkeletalVobInfo|VobLightInfo|MeshInfo|WorldMeshInfo|SkeletalMeshInfo"
             r"|BaseVisualInfo|MeshVisualInfo|SkeletalMeshVisualInfo)")
# Headers of GothicAPI, which creates, files and frees the wrappers.
WRAPPER_OWNERS = {"GothicAPI.h", "GothicAPIState.h", "WorldObjects.h", "WorldMeshSection.h", "WrapperRef.h"}


def patterns(type_re):
    # `zCVob* Vob;`, `const zCVob* Vob = nullptr;`, `zCVob* Vob{};`
    member = re.compile(r"^\s*(?:const\s+)?" + type_re + r"\s*\*\s*(?:const\s+)?\w+\s*(?:=\s*[^;()]*|\{\s*\})?;")
    # `std::vector<zCVob*> Vobs;`, `flat_hash_map<zCVob*, VobInfo*> Map;`, `std::set<zCMaterial*>`
    container = re.compile(r"<\s*(?:const\s+)?" + type_re + r"\s*\*")
    return member, container


ENGINE_PATTERNS = patterns(ENGINE_T)
WRAPPER_PATTERNS = patterns(WRAPPER_T)


def matches(code, pats):
    member, container = pats
    # No parentheses: a wrapped declaration's last parameter (`const std::map<zCTexture*, X>& info );`) stores nothing
    return member.match(code) or (container.search(code) and code.endswith(";") and "(" not in code and ")" not in code)


def normalize(line):
    line = line.split("//")[0]
    return re.sub(r"\s+", " ", line).strip()


def scan():
    found = set()
    for dirpath, dirnames, filenames in os.walk(SRC):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIR]
        for name in filenames:
            if not name.endswith(".h") or SKIP_FILE.match(name):
                continue
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, ROOT).replace(os.sep, "/")
            check_wrappers = name not in WRAPPER_OWNERS
            with open(path, encoding="utf-8", errors="replace") as f:
                for line in f:
                    # A pointer that is paired with its lifetime handle (EngineLifetime) says so on its line.
                    if "engine-ptr: managed" in line or "wrapper-ptr: managed" in line:
                        continue
                    code = normalize(line)
                    if not code or code.startswith(("*", "/*")):
                        continue
                    if matches(code, ENGINE_PATTERNS) or (check_wrappers and matches(code, WRAPPER_PATTERNS)):
                        found.add(f"{rel}: {code}")
    return found


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--update", action="store_true")
    args = ap.parse_args()

    current = scan()
    if args.update:
        with open(BASELINE, "w", encoding="utf-8", newline="\n") as f:
            f.write("# Raw ZenGin and wrapper pointers kept by renderer code before EngineLifetime / WrapperRef. Do not add to\n")
            f.write("# this list: keep an EngineLifetime::Handle, a GothicAPI-managed wrapper or a WrapperRef instead\n")
            f.write("# (tools/check_engine_pointers.py).\n")
            for entry in sorted(current):
                f.write(entry + "\n")
        print(f"baseline: {len(current)} entries")
        return 0

    baseline = set()
    if os.path.exists(BASELINE):
        with open(BASELINE, encoding="utf-8") as f:
            baseline = {l.rstrip("\n") for l in f if l.strip() and not l.startswith("#")}

    new = sorted(current - baseline)
    if new:
        print("New raw ZenGin or wrapper pointers in renderer code (keep an EngineLifetime::Handle, a managed wrapper"
              " or a WrapperRef instead):")
        for entry in new:
            print("  " + entry)
        return 1
    gone = len(baseline - current)
    print(f"ok: {len(current)} known raw engine/wrapper pointers, none new" + (f" ({gone} baseline entries no longer present)" if gone else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
