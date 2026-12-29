#!/usr/bin/env python3
"""Cross-compile lifted ARM64->C files (build/gen_eh/*.c) for PS5 (x86_64-sie-ps5)."""
import concurrent.futures
import os
import subprocess
import sys
import time
from pathlib import Path

WORK = Path(os.environ.get("WORK", "/work"))
OUT_OBJ = Path(os.environ.get("OUT_OBJ", "/out/obj-lifted"))
GEN_DIR = WORK / "build" / "gen_eh"
RT_DIR = WORK / "affogato" / "runtime"
FREE_DIR = RT_DIR / "freestanding"
CLANG = os.environ.get("PS5_CLANG", "/usr/bin/clang")
JOBS = int(os.environ.get("JOBS", os.cpu_count() or 16))
OPTNONE_LIMIT = 5000

BASE_FLAGS = [
    "-target", "x86_64-sie-ps5",
    "-fvisibility-nodllstorageclass=default",
    "-fno-stack-protector",
    "-fno-plt",
    "-femulated-tls",
    "-fdenormal-fp-math=ieee",
    "-march=znver2",
    "-ffp-contract=off",
    "-fno-strict-aliasing",
    "-fno-slp-vectorize",
    "-ffunction-sections",
    "-fdata-sections",
    "-fPIC",
    "-w",
    "-nostdlibinc",
    "-isystem", str(FREE_DIR),
    f"-I{RT_DIR}",
    f"-I{GEN_DIR}",
    "-D__PS5__=1",
    "-D__declspec(x)=",
    "-Dinline=inline __attribute__((always_inline))",
]

DATA_ONLY = {"table.c", "imports.c", "mod_switches.c"}


def is_word_byte(b: int) -> bool:
    return b == ord("_") or (48 <= b <= 57) or (65 <= b <= 90) or (97 <= b <= 122)


def big_functions(src: Path, limit: int):
    data = src.read_bytes()
    out = []
    cur = None
    n = 0
    for line in data.split(b"\n"):
        if cur is None:
            r = line[7:] if line.startswith(b"static ") else line
            if not r.startswith(b"void "):
                continue
            r = r[5:]
            i = 0
            while i < len(r) and is_word_byte(r[i]):
                i += 1
            if i == 0:
                continue
            rest = r[i:]
            if rest == b"(Ctx *c) {":
                cur = (r[:i].decode("ascii"), "Ctx *c")
                n = 0
            elif rest == b"(Ctx *c, uint64_t rp) {":
                cur = (r[:i].decode("ascii"), "Ctx *c, uint64_t rp")
                n = 0
        else:
            if line.startswith(b"}"):
                if n > limit:
                    out.append((n, cur[0], cur[1]))
                cur = None
            elif not line.startswith(b"  case 0x"):
                n += 1
    return out


def compile_one(src: Path):
    name = src.name
    obj = OUT_OBJ / f"{src.stem}.o"
    if obj.exists() and obj.stat().st_size > 0 and obj.stat().st_mtime >= src.stat().st_mtime:
        return (name, 0, 0.0, "cached")
    t0 = time.monotonic()
    if name in DATA_ONLY:
        cmd = [CLANG, "-c", "-O0", *BASE_FLAGS, str(src), "-o", str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        return (name, r.returncode, time.monotonic() - t0, r.stderr[-500:] if r.returncode else "data -O0")

    big = big_functions(src, OPTNONE_LIMIT)
    extra = []
    if big:
        hdr = OUT_OBJ / f"{src.stem}.optnone.h"
        lines = ['#include "runtime.h"\n']
        for _, fn, params in big:
            lines.append(f"void {fn}({params}) __attribute__((optnone, noinline));\n")
        hdr.write_text("".join(lines))
        extra = ["-include", str(hdr)]

    cmd = [CLANG, "-c", "-O2", *BASE_FLAGS, *extra, str(src), "-o", str(obj)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    dt = time.monotonic() - t0
    note = f"{len(big)} big optnone" if big else ""
    return (name, r.returncode, dt, r.stderr[-800:] if r.returncode else note)


def main():
    OUT_OBJ.mkdir(parents=True, exist_ok=True)
    files = sorted(GEN_DIR.glob("*.c"))
    if not files:
        print(f"No .c files in {GEN_DIR}", file=sys.stderr)
        sys.exit(1)
    # Sort largest first so long files start immediately
    files.sort(key=lambda p: p.stat().st_size, reverse=True)
    print(f"Compiling {len(files)} lifted C files for PS5 with {JOBS} jobs -> {OUT_OBJ}", flush=True)
    t0 = time.monotonic()
    done = 0
    failed = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as ex:
        futs = {ex.submit(compile_one, f): f for f in files}
        for fut in concurrent.futures.as_completed(futs):
            name, rc, dt, note = fut.result()
            done += 1
            if rc != 0:
                failed.append((name, rc, note))
                print(f"  FAIL {name} (rc={rc}): {note}", flush=True)
            elif done % 25 == 0 or done == len(files) or dt > 10.0:
                print(f"  [{done}/{len(files)}] {name} {dt:.1f}s {note}", flush=True)
    elapsed = time.monotonic() - t0
    print(f"Finished {done} files in {elapsed:.1f}s ({len(failed)} failed)", flush=True)
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
