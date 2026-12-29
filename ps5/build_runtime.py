#!/usr/bin/env python3
"""Cross-compile Affogato + LM3 + PS5 runtime sources into /out/obj-rt."""
import concurrent.futures
import os
import subprocess
import sys
import time
from pathlib import Path

WORK = Path(os.environ.get("WORK", "/work"))
TC = Path(os.environ.get("TC", "/tc"))
OUT = Path(os.environ.get("OUT", "/out"))
OUT_OBJ = OUT / "obj-rt"
PS5CC = str(TC / "mkw" / "bin" / "ps5cc")

RT = WORK / "affogato" / "runtime"
LM3_RT = WORK / "games" / "lm3" / "runtime"
PS5_DIR = WORK / "ps5"

COMMON_FLAGS = [
    "-O2",
    "-march=znver2",
    "-fno-omit-frame-pointer",
    "-ffunction-sections",
    "-fdata-sections",
    "-fPIC",
    "-D__PS5__=1",
    "-D_GNU_SOURCE",
    "-D__declspec(x)=",
    "-D__stdcall=",
    "-D__cdecl=",
    "-DAG_VERSION=\"ps5-dev\"",
    "-Wno-unused-function",
    "-Wno-unused-parameter",
    "-Wno-sign-compare",
    "-Wno-missing-field-initializers",
    f"-I{PS5_DIR / 'include'}",
    f"-I{RT / 'posix'}",
    f"-I{RT / 'split'}",
    f"-I{RT}",
    f"-I{LM3_RT}",
    f"-I{RT / 'gen_static'}",
    f"-I{RT / 'gen'}",
    f"-I{TC / 'mkw' / 'deps' / 'include'}",
    f"-I{TC / 'deps' / 'cpm' / 'vulkanheaders' / 'v1.4.345' / 'include'}",
    f"-I{OUT / 'deps' / 'include'}",
]

HOST_SOURCES = [
    RT / "hostrt.c",
    RT / "boot.c",
    RT / "nnsdk.c",
    RT / "libcxx.c",
    RT / "os_threads.c",
    RT / "nvn_stub.c",
    RT / "nvn_gl.c",
    RT / "nvn_vk.c",
    RT / "nvn_reflex.c",
    RT / "mx_translate.c",
    RT / "tex_decode.c",
    RT / "tex_pack.c",
    RT / "nnfs.c",
    RT / "clib.c",
    RT / "nntime.c",
    RT / "nnhid.c",
    RT / "nnpad_sdl.c",
    RT / "nnpad_renhdrum.c",
    RT / "display.c",
    RT / "nnpl.c",
    RT / "nnfontll.c",
    RT / "nnmovie.c",
    RT / "nnmisc.c",
    RT / "nnaudio.c",
    RT / "plat_audio_sdl.c",
    RT / "nniostream.c",
    RT / "nncxxrt.c",
    RT / "nncxxlib.c",
    RT / "nnlibc2.c",
    RT / "sdklift_rt.c",
    RT / "nnsdk2.c",
    RT / "nnnet.c",
    RT / "mp_net.c",
    RT / "nnfsdir.c",
    RT / "nnunwind.c",
    RT / "nvn_sdk.c",
    RT / "nvn_c4.c",
    RT / "nvn_c5.c",
    RT / "gfx_options.c",
    RT / "hitch.c",
    RT / "r2_imports.c",
    RT / "b3_imports.c",
    RT / "watch.c",
    RT / "native.c",
    RT / "game_tbl.c",
    RT / "pcmenu.c",
    RT / "posix" / "gl_android.c",
    RT / "vk_glslang_shim.c",
    # Game-specific LM3 runtime sources
    LM3_RT / "lm3_imports.c",
    LM3_RT / "prompts.c",
    LM3_RT / "xbox_art.c",
    LM3_RT / "debug_menu.c",
    LM3_RT / "presence.c",
    LM3_RT / "game_shim_eh.c",
    # PS5 platform layer
    PS5_DIR / "plat_ps5.c",
    PS5_DIR / "sdl_ps5.c",
    PS5_DIR / "ps5_main.c",
    PS5_DIR / "ps5_stubs.c",
]

# Table sources: compiled with -I runtime/gen BEFORE -I runtime/split (no runtime/split!)
TABLE_SOURCES = [
    RT / "gen" / "sdkdata.c",
    RT / "gen" / "sdklift_gen.c",
    RT / "ag_tables.c",
]

TABLE_FLAGS = [
    "-O1",
    "-march=znver2",
    "-fno-strict-aliasing",
    "-ffunction-sections",
    "-fdata-sections",
    "-fPIC",
    "-w",
    "-D__PS5__=1",
    "-D_GNU_SOURCE",
    "-D__declspec(x)=",
    f"-I{PS5_DIR / 'include'}",
    f"-I{RT / 'posix'}",
    f"-I{RT / 'gen'}",
    f"-I{RT}",
    f"-I{LM3_RT}",
]


def compile_one(src: Path, flags: list[str], out_name: str):
    obj = OUT_OBJ / out_name
    t0 = time.monotonic()
    cmd = [PS5CC, "-c", *flags, str(src), "-o", str(obj)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    return (src.name, r.returncode, time.monotonic() - t0, r.stderr)


def main():
    OUT_OBJ.mkdir(parents=True, exist_ok=True)
    jobs = []
    for src in HOST_SOURCES:
        jobs.append((src, COMMON_FLAGS, f"rt_{src.stem}.o"))
    for src in TABLE_SOURCES:
        jobs.append((src, TABLE_FLAGS, f"tbl_{src.stem}.o"))

    print(f"Compiling {len(jobs)} runtime/table C files for PS5...", flush=True)
    t0 = time.monotonic()
    failed = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 16) as ex:
        futs = {ex.submit(compile_one, s, f, o): (s, o) for s, f, o in jobs}
        for fut in concurrent.futures.as_completed(futs):
            name, rc, dt, err = fut.result()
            if rc != 0:
                failed.append((name, err))
                print(f"FAIL {name} ({dt:.1f}s):\n{err[:2000]}", flush=True)
            else:
                print(f"  ok  {name} ({dt:.1f}s)", flush=True)
    print(f"Done in {time.monotonic() - t0:.1f}s ({len(failed)} failed)", flush=True)
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
