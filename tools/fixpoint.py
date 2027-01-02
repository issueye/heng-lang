#!/usr/bin/env python3
"""M3-a fixpoint (self-hosting byte identity) gate.

Chain (release backend = transpile C, docs/FIXPOINT.md):

  build/heng1   stage0-built stage1 compiler (`make stage1`)
  gen2.c        heng1  --emit-c build/stage1.heng   (strict ownership)
  hengc2        cc -O1 gen2.c + seed/runtime/heng_rt.c
  gen3.c        hengc2 --emit-c build/stage1.heng   (strict ownership)
  hengc3        cc -O1 gen3.c + seed/runtime/heng_rt.c

Gate: gen2.c == gen3.c byte for byte AND hengc2 == hengc3 byte for
byte, then the conformance suite runs under hengc2 (HENG override in
tools/conformance.py; the stage1-only case stays skipped there and is
covered by `make stage1-compare`).

Determinism controls (audit in docs/FIXPOINT.md):
  * identical relative input path string for both generations, because
    generated C embeds it in #line / hg_panic_at;
  * identical C input path and identical -o path for both cc runs
    (renamed afterwards), because the input file name lands in the ELF
    symtab STT_FILE entry;
  * -g0 -fno-ident -ffile-prefix-map, explicit --build-id=sha1
    (some ld defaults are uuid), LC_ALL=C / TZ=UTC /
    SOURCE_DATE_EPOCH=0 / ZERO_AR_DATE=1 in the child environment.

On mismatch the first differing offset is reported, with line context
for generated C and section/hex context for binaries.

Usage: python3 tools/fixpoint.py [--skip-conformance]
Env:   CC (default cc), HENG_FIXPOINT_OPT (default -O1, see docs/FIXPOINT.md)
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
WORK = os.path.join(BUILD, "fixpoint")
STAGE1_SRC_REL = "build/stage1.heng"  # identical argv string both gens
HENG1_REL = "build/heng1"
GEN_C_REL = "build/fixpoint/gen.c"    # identical cc input both gens
OUT_REL = "build/fixpoint/hengc"      # identical -o both gens


def det_env():
    env = dict(os.environ)
    env.update({
        "LC_ALL": "C",
        "TZ": "UTC",
        "SOURCE_DATE_EPOCH": "0",
        "ZERO_AR_DATE": "1",
    })
    return env


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_timed(label, args, timeout, stdout_path=None):
    print(f"fixpoint: {label} ...", flush=True)
    t0 = time.time()
    out_f = open(stdout_path, "wb") if stdout_path else subprocess.PIPE
    try:
        p = subprocess.run(args, cwd=ROOT, env=det_env(), timeout=timeout,
                           stdout=out_f, stderr=subprocess.PIPE)
    finally:
        if stdout_path:
            out_f.close()
    dt = time.time() - t0
    print(f"fixpoint: {label} rc={p.returncode} in {dt:.1f}s", flush=True)
    if p.returncode != 0:
        sys.stderr.write(p.stderr.decode("utf-8", "replace")[-4000:])
    return p.returncode


def emit_c(compiler_rel, out_path):
    return run_timed(
        f"{compiler_rel} --emit-c {STAGE1_SRC_REL} -> {os.path.basename(out_path)}",
        [compiler_rel, "build", "--strict-ownership", "--emit-c",
         STAGE1_SRC_REL],
        timeout=900, stdout_path=out_path)


def compile_c(gen_path, final_name):
    """Compile gen_path via the shared GEN_C_REL/OUT_REL names so no
    generation-specific path can leak into the binary, then rename."""
    shutil.copyfile(gen_path, os.path.join(ROOT, GEN_C_REL))
    cc = os.environ.get("CC", "cc")
    opt = os.environ.get("HENG_FIXPOINT_OPT", "-O1")
    args = [
        cc, "-std=c11", opt, "-g0", "-fno-ident",
        "-Wall", "-Werror=implicit-function-declaration",
        "-Wno-builtin-declaration-mismatch",
        "-Wno-discarded-qualifiers",
        "-Iseed/runtime",
        f"-ffile-prefix-map={ROOT}=.",
        "-ffile-prefix-map=seed/runtime=heng-runtime",
        "-ffunction-sections", "-fdata-sections",
        GEN_C_REL, "seed/runtime/heng_rt.c",
        "-lm", "-pthread",
        "-Wl,--gc-sections", "-Wl,--build-id=sha1",
        "-o", OUT_REL,
    ]
    rc = run_timed(f"{cc} {opt} {os.path.basename(gen_path)} -> {final_name}",
                   args, timeout=1800)
    if rc != 0:
        return rc
    os.replace(os.path.join(ROOT, OUT_REL), os.path.join(WORK, final_name))
    return 0


def first_diff(a, b):
    with open(a, "rb") as fa, open(b, "rb") as fb:
        off = 0
        while True:
            ca, cb = fa.read(1 << 20), fb.read(1 << 20)
            if ca == cb:
                if not ca:
                    return None
                off += len(ca)
                continue
            for i in range(min(len(ca), len(cb))):
                if ca[i] != cb[i]:
                    return off + i
            return off + min(len(ca), len(cb))


def report_c_diff(a, b, off):
    for path in (a, b):
        data = open(path, "rb").read()
        line_no = data.count(b"\n", 0, off) + 1
        lines = data.decode("utf-8", "replace").splitlines()
        print(f"  {os.path.basename(path)}: first diff at byte {off}, "
              f"line {line_no}")
        for n in range(max(1, line_no - 2), min(len(lines), line_no + 2) + 1):
            mark = ">" if n == line_no else " "
            print(f"  {mark} {n}: {lines[n - 1][:200]}")


def report_bin_diff(a, b, off):
    for path in (a, b):
        data = open(path, "rb").read()
        lo, hi = max(0, off - 16), min(len(data), off + 48)
        print(f"  {os.path.basename(path)}: first diff at byte {off} "
              f"(0x{off:x}), context {data[lo:hi].hex()}")
    # Which ELF section holds the offset (best effort, readelf may
    # be absent; the offset/hex above is the portable evidence).
    try:
        p = subprocess.run(["readelf", "-S", "-W", a], capture_output=True,
                           text=True, timeout=30)
        for line in p.stdout.splitlines():
            m = re.match(r"\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+[0-9a-f]+\s+"
                         r"([0-9a-f]+)\s+([0-9a-f]+)", line)
            if m:
                name, soff, ssize = m.group(1), int(m.group(2), 16), \
                    int(m.group(3), 16)
                if soff <= off < soff + ssize:
                    print(f"  section containing diff: {name} "
                          f"(file offset 0x{soff:x}, size 0x{ssize:x})")
                    break
    except (OSError, subprocess.TimeoutExpired):
        pass


def compare(a, b, label, is_c):
    sa, sb = os.path.getsize(a), os.path.getsize(b)
    ha, hb = sha256(a), sha256(b)
    print(f"fixpoint: {os.path.basename(a)} {sa} bytes sha256={ha}")
    print(f"fixpoint: {os.path.basename(b)} {sb} bytes sha256={hb}")
    if sa == sb and ha == hb:
        print(f"fixpoint: {label} BYTE-IDENTICAL")
        return True
    print(f"fixpoint: {label} MISMATCH", file=sys.stderr)
    off = first_diff(a, b)
    if off is not None:
        (report_c_diff if is_c else report_bin_diff)(a, b, off)
    return False


def main():
    skip_conformance = "--skip-conformance" in sys.argv[1:]
    for rel in (HENG1_REL, STAGE1_SRC_REL):
        if not os.path.exists(os.path.join(ROOT, rel)):
            print(f"fixpoint: {rel} missing, run `make stage1` first",
                  file=sys.stderr)
            return 2
    if os.path.isdir(WORK):
        shutil.rmtree(WORK)
    os.makedirs(WORK)

    gen2 = os.path.join(WORK, "gen2.c")
    gen3 = os.path.join(WORK, "gen3.c")
    hengc2 = os.path.join(WORK, "hengc2")
    hengc3 = os.path.join(WORK, "hengc3")

    if emit_c(HENG1_REL, gen2) != 0:
        return 1
    if compile_c(gen2, "hengc2") != 0:
        return 1
    if emit_c("build/fixpoint/hengc2", gen3) != 0:
        return 1
    if compile_c(gen3, "hengc3") != 0:
        return 1

    ok = compare(gen2, gen3, "generated C (gen2.c vs gen3.c)", is_c=True)
    ok = compare(hengc2, hengc3, "binaries (hengc2 vs hengc3)",
                 is_c=False) and ok
    if not ok:
        return 1

    for exe in (hengc2, hengc3):
        p = subprocess.run([exe, "--version"], capture_output=True,
                           text=True, cwd=ROOT, env=det_env(), timeout=30)
        print(f"fixpoint: {os.path.basename(exe)} --version: "
              f"{p.stdout.strip()} (rc={p.returncode})")
        if p.returncode != 0:
            return 1

    if not skip_conformance:
        env = det_env()
        env["HENG"] = hengc2
        print("fixpoint: conformance under hengc2 ...", flush=True)
        t0 = time.time()
        p = subprocess.run([sys.executable, "tools/conformance.py"],
                           cwd=ROOT, env=env, timeout=1800)
        print(f"fixpoint: conformance rc={p.returncode} "
              f"in {time.time() - t0:.1f}s", flush=True)
        if p.returncode != 0:
            return 1

    print("fixpoint: PASS (hengc2 == hengc3, generated C identical)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
