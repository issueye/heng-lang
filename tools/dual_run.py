#!/usr/bin/env python3
"""Dual-backend gate (M3-b): every example and conformance case runs
under both the C backend and the fast (SSA) backend; stdout and exit
code must match exactly. check-error cases must fail with the same
diagnostic code under both backends; run-panic cases must panic with
the same category. This is the fast backend's correctness evidence --
the C backend is the reference semantics.

Usage: python3 tools/dual_run.py [--filter substr]
"""
import glob
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HENG = os.environ.get("HENG") or os.path.join(ROOT, "build", "heng")
if not os.path.isabs(HENG):
    HENG = os.path.join(ROOT, HENG)


def parse_header(path):
    meta = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = re.match(r"//\s*(case|spec|expect|s0|dual):\s*(.*)", line)
            if m:
                meta[m.group(1)] = m.group(2).strip()
            elif line.strip() and not line.startswith("//"):
                break
    return meta


def run_one(path, case, backend):
    """Returns (rc, stdout, stderr) or ('timeout', '', '')."""
    args = [HENG, "test" if case == "test" else "run"]
    if backend == "fast":
        args.append("--backend=fast")
    args.append(path)
    env = dict(os.environ)
    env.setdefault("HENG_RUNTIME_DIR", os.path.join(ROOT, "seed/runtime"))
    env.setdefault("HENG_LIB_DIR", os.path.join(ROOT, "lib/std"))
    with tempfile.TemporaryDirectory() as cwd:
        try:
            p = subprocess.run(args, capture_output=True, text=True,
                               timeout=30, cwd=cwd, env=env)
            return p.returncode, p.stdout, p.stderr
        except subprocess.TimeoutExpired:
            return "timeout", "", ""


def check_error_one(path, backend):
    args = [HENG, "build", "-o", os.devnull]
    if backend == "fast":
        args.append("--backend=fast")
    args.append(path)
    try:
        p = subprocess.run(args, capture_output=True, text=True,
                           timeout=30, cwd=ROOT)
    except subprocess.TimeoutExpired:
        return "timeout", None
    m = re.search(r"error\[(E\d+)\]", p.stderr)
    return p.returncode, m.group(1) if m else None


def main():
    filt = None
    if "--filter" in sys.argv:
        filt = sys.argv[sys.argv.index("--filter") + 1]
    cases = []
    for path in sorted(glob.glob(os.path.join(ROOT, "docs/examples/*.heng"))):
        cases.append((path, "run"))
    for path in sorted(glob.glob(os.path.join(ROOT, "docs/conformance/*.heng"))):
        meta = parse_header(path)
        cases.append((path, meta.get("case", "run")))
    passed = failed = skipped = 0
    failures = []
    for path, case in cases:
        name = os.path.relpath(path, ROOT)
        if filt and filt not in name:
            continue
        dual = parse_header(path).get("dual", "")
        if dual.startswith("c-only"):
            # Explicit fast-backend gap (E0902): counted and printed,
            # never silently treated as dual-run pass (SPEC §14).
            skipped += 1
            print(f"SKIP {name} {case}: {dual}")
            continue
        if case == "check-error":
            rc_c, code_c = check_error_one(path, "c")
            rc_f, code_f = check_error_one(path, "fast")
            ok = rc_c != 0 and rc_f != 0 and code_c == code_f and code_c
            detail = f"C rc={rc_c} {code_c}, fast rc={rc_f} {code_f}"
        else:
            rc_c, out_c, err_c = run_one(path, case, "c")
            rc_f, out_f, err_f = run_one(path, case, "fast")
            if case == "run-panic":
                want_rc = 101
            elif case == "run-exit":
                meta = parse_header(path)
                want_rc = int(re.search(r"exit:\s*(\d+)",
                                        meta.get("expect", "")).group(1))
            else:
                want_rc = 0
            ok = rc_c == rc_f == want_rc and out_c == out_f
            detail = (f"C rc={rc_c} out={out_c.strip()!r}, "
                      f"fast rc={rc_f} out={out_f.strip()!r}")
            if case == "run-panic" and ok:
                cat_c = re.search(r"panic: ([^\n]*)", err_c)
                cat_f = re.search(r"panic: ([^\n]*)", err_f)
                ok = bool(cat_c and cat_f and
                          cat_c.group(1) == cat_f.group(1))
                detail += f", panic C={cat_c and cat_c.group(1)!r} fast={cat_f and cat_f.group(1)!r}"
        if ok:
            passed += 1
            print(f"OK   {name} {case}")
        else:
            failed += 1
            failures.append(f"{name} {case}: {detail}")
            print(f"DIFF {name} {case}: {detail}")
            if os.environ.get("GITHUB_ACTIONS") == "true":
                m = f"{name} {case}: {detail}"[:900].replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
                print(f"::error title=dual-run DIFF::{m}")
    print(f"dual-run: {passed} passed, {failed} failed, "
          f"{skipped} skipped (c-only), {passed + failed + skipped} total")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
