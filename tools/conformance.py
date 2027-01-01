#!/usr/bin/env python3
"""Conformance runner: reads case headers in docs/conformance/*.heng.

Categories: run | run-panic | check-error | autofix | test (see docs/conformance/README.md).
Cases beyond the current compiler stage are reported as SKIP with a reason,
never silently counted as pass.
"""
import os, re, subprocess, sys, glob, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# HENG env override lets the fixpoint gate run the suite under the
# self-compiled hengc2 (tools/fixpoint.py); default is stage0.
HENG = os.environ.get("HENG") or os.path.join(ROOT, "build", "heng")
if not os.path.isabs(HENG):
    HENG = os.path.join(ROOT, HENG)
CASES = sorted(glob.glob(os.path.join(ROOT, "docs", "conformance", "*.heng")))

# Cases whose feature stage has not landed yet: name-prefix -> reason.
# Updated as S3-S8 land; keep honest.
SKIP_REASONS = {}  # S7 landed: concurrency cases run for real

def parse_header(path):
    meta = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = re.match(r"//\s*(case|spec|expect|s0):\s*(.*)", line)
            if m:
                meta[m.group(1)] = m.group(2).strip()
            elif line.strip() and not line.startswith("//"):
                break
    return meta

def run_cmd(args, timeout=20):
    p = subprocess.run(args, capture_output=True, text=True, timeout=timeout, cwd=ROOT)
    return p.returncode, p.stdout, p.stderr

def main():
    passed = failed = skipped = 0
    failures, skips = [], []
    for path in CASES:
        name = os.path.basename(path)
        meta = parse_header(path)
        case, expect = meta.get("case", ""), meta.get("expect", "")
        skip_reason = next((r for k, r in SKIP_REASONS.items() if name.startswith(k)), None)
        if meta.get("s0", "").startswith("no"):
            skipped += 1; skips.append(f"{name}: stage1-only case ({meta.get('s0')})"); continue
        if skip_reason:
            skipped += 1; skips.append(f"{name}: {skip_reason}"); continue
        try:
            if case == "check-error":
                want = re.search(r"diagnostic:\s*(E\d+)", expect).group(1)
                rc, out, err = run_cmd([HENG, "check", path])
                m = re.search(r"error\[(E\d+)\]", err)
                got = m.group(1) if m else None
                if rc != 0 and got == want:
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want {want}, got rc={rc} code={got}")
            elif case == "run":
                want = expect.split("stdout:", 1)[1].strip().replace(" / ", "\n")
                rc, out, err = run_cmd([HENG, "run", path])
                if rc == 0 and out.strip() == want:
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want stdout {want!r}, got rc={rc} out={out.strip()!r} err={err.strip()[:200]!r}")
            elif case == "test":
                want = expect.split("stdout:", 1)[1].strip()
                rc, out, err = run_cmd([HENG, "test", path])
                if rc == 0 and want in out:
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want test stdout {want!r}, got rc={rc} out={out.strip()!r} err={err.strip()[:200]!r}")
            elif case == "run-panic":
                want = expect.split("panic:", 1)[1].strip()
                rc, out, err = run_cmd([HENG, "run", path])
                if rc == 101 and f"panic: {want}" in err and "-->" in err:
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want panic {want!r} rc=101, got rc={rc} err={err.strip()[:200]!r}")
            elif case == "autofix":
                m = re.search(r"autofix:\s*(\w+) tier(\d)", expect)
                kind, tier = m.group(1), m.group(2)
                rule = re.search(r"(A\d+)", meta.get("spec", ""))
                want_out = expect.split("stdout:", 1)[1].strip() if "stdout:" in expect else None
                rc, out, err = run_cmd([HENG, "run", "--report-autofix", path])
                ok = rc == 0 and f" {kind} tier{tier}" in err
                if rule:
                    ok = ok and f"autofix[{rule.group(1)}]" in err
                if want_out is not None:
                    ok = ok and out.strip() == want_out
                if ok:
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want autofix {kind} tier{tier} stdout {want_out!r}, got rc={rc} out={out.strip()!r} err={err.strip()[:300]!r}")
            else:
                skipped += 1; skips.append(f"{name}: category {case} not yet supported by runner")
        except subprocess.TimeoutExpired:
            failed += 1; failures.append(f"{name}: timeout")
    print(f"conformance: {passed} passed, {failed} failed, {skipped} skipped, {len(CASES)} total")
    for s in skips:
        print(f"  SKIP {s}")
    for f in failures:
        print(f"  FAIL {f}")
    return 1 if failed else 0

if __name__ == "__main__":
    sys.exit(main())
