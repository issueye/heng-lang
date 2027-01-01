#!/usr/bin/env python3
"""Conformance runner: reads case headers in docs/conformance/*.heng.

Categories: run | run-panic | run-exit | check-error | autofix | test
(see docs/conformance/README.md). Cases beyond the current compiler
stage are reported as SKIP with a reason, never silently counted as pass.

SPEC §14 three-piece rule for autofix cases (§7.2 A1-A10): every
autofix case is checked three ways --
  1. pass: compile+run, stdout and the expected rule/kind/tier match;
  2. report snapshot: `check --diagnostics=json --report-autofix`
     autofix records must equal <case>.autofix.json (normalized:
     basename, line/col, rule/kind/tier/message; regenerate with
     --update-snapshots and review the diff);
  3. strict: `check --strict-ownership` must reject tier2 fixes with
     the rule's strict error code, and must still accept tier1 fixes
     (SPEC §7.1: tier1 stays automatic under strict mode).
The runner also gates coverage: each of A1..A10 needs at least one
autofix case, or the run fails even if every case passes.
"""
import json
import os, re, subprocess, sys, glob

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# HENG env override lets the fixpoint gate run the suite under the
# self-compiled hengc2 (tools/fixpoint.py); default is stage0.
HENG = os.environ.get("HENG") or os.path.join(ROOT, "build", "heng")
if not os.path.isabs(HENG):
    HENG = os.path.join(ROOT, HENG)
CASES = sorted(glob.glob(os.path.join(ROOT, "docs", "conformance", "*.heng")))

# Cases whose feature stage has not landed yet: name-prefix -> reason.
SKIP_REASONS = {}

# Strict-mode error code per autofix rule (seed/src/own.c strict_code).
STRICT_CODE = {"A1": "E0501", "A2": "E0502", "A3": "E0503", "A4": "E0504",
               "A5": "E0505", "A6": "E0506", "A7": "E0507", "A8": "E0406",
               "A9": "E0509", "A10": "E0501"}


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


def run_cmd(args, timeout=30):
    p = subprocess.run(args, capture_output=True, text=True, timeout=timeout, cwd=ROOT)
    return p.returncode, p.stdout, p.stderr


def autofix_snapshot(path):
    """Normalized autofix records from the JSON report, or None on error."""
    rc, out, err = run_cmd([HENG, "check", "--diagnostics=json",
                            "--report-autofix", path])
    if rc != 0:
        return None
    records = []
    for line in err.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            d = json.loads(line)
        except json.JSONDecodeError:
            continue
        if d.get("severity") != "autofix":
            continue
        af = d.get("autofix") or {}
        span = d.get("span") or {}
        start = span.get("start") or {}
        records.append({
            "rule": af.get("rule"), "kind": af.get("kind"),
            "tier": af.get("tier"), "message": d.get("message"),
            "file": os.path.basename(span.get("file") or ""),
            "line": start.get("line"), "col": start.get("col"),
        })
    return records


def check_autofix_three_piece(path, meta, update):
    """Returns list of failure strings (empty = all three pieces pass)."""
    name = os.path.basename(path)
    expect = meta.get("expect", "")
    m = re.search(r"autofix:\s*([\w-]+) tier(\d)", expect)
    kind, tier = m.group(1), int(m.group(2))
    rule_m = re.search(r"(A\d+)", meta.get("spec", ""))
    rule = rule_m.group(1) if rule_m else None
    want_out = expect.split("stdout:", 1)[1].strip().replace(" / ", "\n") \
        if "stdout:" in expect else None
    fails = []
    # piece 1: pass + report contains expected rule/kind/tier
    rc, out, err = run_cmd([HENG, "run", "--report-autofix", path])
    if rc != 0:
        fails.append(f"{name} [pass]: rc={rc} err={err.strip()[-600:]!r}")
    else:
        if f" {kind} tier{tier}" not in err:
            fails.append(f"{name} [pass]: want autofix {kind} tier{tier}, "
                         f"err={err.strip()[:300]!r}")
        if rule and f"autofix[{rule}]" not in err:
            fails.append(f"{name} [pass]: want rule {rule} in report")
        if want_out is not None and out.strip() != want_out:
            fails.append(f"{name} [pass]: want stdout {want_out!r}, "
                         f"got {out.strip()!r}")
    # piece 2: report snapshot
    snap_path = path[:-len(".heng")] + ".autofix.json"
    records = autofix_snapshot(path)
    if records is None:
        fails.append(f"{name} [snapshot]: JSON report check failed")
    elif update:
        with open(snap_path, "w", encoding="utf-8") as f:
            json.dump(records, f, ensure_ascii=False, indent=1)
            f.write("\n")
    elif not os.path.exists(snap_path):
        fails.append(f"{name} [snapshot]: missing {os.path.basename(snap_path)} "
                     f"(run with --update-snapshots)")
    else:
        with open(snap_path, encoding="utf-8") as f:
            want_records = json.load(f)
        if records != want_records:
            fails.append(f"{name} [snapshot]: report drift\n"
                         f"    want {want_records}\n    got  {records}")
    # piece 3: strict behaviour per tier (SPEC §7.1)
    rc, out, err = run_cmd([HENG, "check", "--strict-ownership", path])
    if tier == 2:
        code = STRICT_CODE.get(rule or "", "E0500")
        if rc == 0 or f"error[{code}]" not in err:
            fails.append(f"{name} [strict]: tier2 must fail with {code}, "
                         f"got rc={rc} err={err.strip()[-600:]!r}")
    else:
        if rc != 0:
            fails.append(f"{name} [strict]: tier1 stays automatic under "
                         f"strict mode (SPEC §7.1), got rc={rc} "
                         f"err={err.strip()[-600:]!r}")
    return fails


def main():
    update = "--update-snapshots" in sys.argv
    passed = failed = skipped = 0
    failures, skips = [], []
    autofix_rules = set()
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
                    failed += 1; failures.append(f"{name}: want stdout {want!r}, got rc={rc} out={out.strip()!r} err={err.strip()[-600:]!r}")
            elif case == "run-exit":
                want_rc = int(re.search(r"exit:\s*(\d+)", expect).group(1))
                want_err = expect.split("stderr:", 1)[1].strip() if "stderr:" in expect else None
                rc, out, err = run_cmd([HENG, "run", path])
                if rc == want_rc and (want_err is None or want_err in err):
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want exit {want_rc} stderr {want_err!r}, got rc={rc} err={err.strip()[-600:]!r}")
            elif case == "test":
                want = expect.split("stdout:", 1)[1].strip()
                rc, out, err = run_cmd([HENG, "test", path])
                if rc == 0 and want in out:
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want test stdout {want!r}, got rc={rc} out={out.strip()!r} err={err.strip()[-600:]!r}")
            elif case == "run-panic":
                want = expect.split("panic:", 1)[1].strip()
                rc, out, err = run_cmd([HENG, "run", path])
                if rc == 101 and f"panic: {want}" in err and "-->" in err:
                    passed += 1
                else:
                    failed += 1; failures.append(f"{name}: want panic {want!r} rc=101, got rc={rc} err={err.strip()[-600:]!r}")
            elif case == "autofix":
                rule_m = re.search(r"(A\d+)", meta.get("spec", ""))
                if rule_m:
                    autofix_rules.add(rule_m.group(1))
                fails = check_autofix_three_piece(path, meta, update)
                if fails:
                    failed += 1; failures.extend(fails)
                else:
                    passed += 1
            else:
                skipped += 1; skips.append(f"{name}: category {case} not yet supported by runner")
        except subprocess.TimeoutExpired:
            failed += 1; failures.append(f"{name}: timeout")
    # §14 coverage gate: A1..A10 each need an autofix three-piece case.
    missing = [f"A{i}" for i in range(1, 11) if f"A{i}" not in autofix_rules]
    if missing:
        failed += 1
        failures.append(f"coverage: §7.2 rules without autofix case: {missing}")
    print(f"conformance: {passed} passed, {failed} failed, {skipped} skipped, {len(CASES)} total"
          f" (autofix rules covered: {','.join(sorted(autofix_rules, key=lambda r: int(r[1:])) )})")
    for s in skips:
        print(f"  SKIP {s}")
    for f in failures:
        print(f"  FAIL {f}")
        if os.environ.get("GITHUB_ACTIONS") == "true":
            m = f[:900].replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
            print(f"::error title=conformance FAIL::{m}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
