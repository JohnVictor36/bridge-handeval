#!/usr/bin/env python3
"""Build DDS 3.1.1 as a static library and the handeval engine with g++.

    python build.py          build what is out of date
    python build.py clean    remove build/ and rebuild
    python build.py test     build, then run the sampler tests

Needs g++ >= 11 (C++20).  On Windows this is MinGW-w64 g++; the executables are
linked statically, so they run without any MinGW DLLs.
"""
import concurrent.futures as cf
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
DDS_SRC = os.path.join(ROOT, "third_party", "dds-3.1.1", "library", "src")
BUILD = os.path.join(ROOT, "build")
OBJ = os.path.join(BUILD, "dds3_obj")
LIB = os.path.join(BUILD, "libdds3.a")
CXX = os.environ.get("CXX", "g++")
EXE = ".exe" if os.name == "nt" else ""
FLAGS = ["-std=c++20", "-O3", "-DNDEBUG"]
LINK = ["-pthread"] + (["-static"] if os.name == "nt" else [])


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(" ".join(cmd) + "\n" + r.stdout + r.stderr)
        raise SystemExit(1)


def newer(target, *sources):
    if not os.path.exists(target):
        return True
    t = os.path.getmtime(target)
    return any(os.path.getmtime(s) > t for s in sources)


def build_dds():
    os.makedirs(OBJ, exist_ok=True)
    jobs = []
    for dirpath, _, files in os.walk(DDS_SRC):
        for f in files:
            if f.endswith(".cpp"):
                src = os.path.join(dirpath, f)
                rel = os.path.relpath(src, DDS_SRC).replace(os.sep, "__")
                obj = os.path.join(OBJ, rel[:-4] + ".o")
                jobs.append((src, obj))
    todo = [(s, o) for s, o in jobs if newer(o, s)]
    if todo:
        print(f"compiling {len(todo)} DDS sources ...", flush=True)
        # -w: third-party code; g++ 13 prints a harmless stringop warning in system.cpp
        with cf.ThreadPoolExecutor(os.cpu_count() or 4) as ex:
            list(ex.map(lambda so: run([CXX, *FLAGS, "-w", "-I", DDS_SRC, "-c", so[0], "-o", so[1]]), todo))
    objs = [o for _, o in jobs]
    if newer(LIB, *objs):
        if os.path.exists(LIB):
            os.remove(LIB)
        run(["ar", "rcs", LIB] + objs)
        print("built", os.path.relpath(LIB, ROOT))


def build_exe(name, src, with_dds):
    exe = os.path.join(BUILD, name + EXE)
    srcs = [os.path.join(ROOT, "engine", src), os.path.join(ROOT, "engine", "sampler.hpp")]
    deps = srcs + ([LIB] if with_dds else [])
    if newer(exe, *deps):
        cmd = [CXX, *FLAGS, "-Wall", "-Wextra", "-I", DDS_SRC, srcs[0]]
        cmd += [LIB] if with_dds else []
        run(cmd + ["-o", exe] + LINK)
        print("built", os.path.relpath(exe, ROOT))
    return exe


def main():
    args = sys.argv[1:]
    if "clean" in args and os.path.isdir(BUILD):
        shutil.rmtree(BUILD)
    if not os.path.isdir(DDS_SRC):
        raise SystemExit(f"DDS source not found at {DDS_SRC}")
    os.makedirs(BUILD, exist_ok=True)
    build_dds()
    build_exe("handeval", "handeval.cpp", True)
    test = build_exe("test_sampler", "test_sampler.cpp", False)
    if "test" in args:
        raise SystemExit(subprocess.call([test]))
    print("ok")


if __name__ == "__main__":
    main()
