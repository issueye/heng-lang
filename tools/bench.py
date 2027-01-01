#!/usr/bin/env python3
"""Speed calibration runner (SPEC §13.2 frozen methodology).

  * single core via taskset when available (--cpu, --no-taskset)
  * median of 5 runs (--runs), fresh process each run; the stage0
    compiler has no incremental cache, so "cold" = empty cache by
    construction.  Each run reads a distinct identical copy of the
    corpus so the corpus pages are not warm from the previous run;
    the compiler binary itself stays page-cache warm after run 1 and
    OS page cache is NOT dropped (needs privileges) -- both noted in
    the report.  Build outputs are deleted before every run.
  * line counts are non-empty, non-comment lines
  * machine specs (CPU/memory/storage/OS/C compiler) are recorded

Measures: check throughput per corpus profile, emit-C throughput
(frontend+codegen, no C compiler), cold build to runnable binary at
-O0 (dev-mode proxy via HENG_CFLAGS; stage0 has no dev/release flag
and no tcc/fast backend yet -- M3) and at the driver's default -O2
(release proxy), plus hello-world size (default / stripped / static
stripped, SPEC §13.1 target is static+strip).

Usage: python3 tools/bench.py [--quick] [--json-out bench.json]
"""
import argparse
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bench_gen  # noqa: E402

PROFILES = [
    # name, gen kwargs
    ("plain", dict(generic=0.0, trait=0.0, autofix=0.0)),
    ("mixed(g.2/t.1/a.2)", dict(generic=0.2, trait=0.1, autofix=0.2)),
    ("generic-heavy(g.8)", dict(generic=0.8, trait=0.1, autofix=0.1)),
    ("trait-heavy(t.9)", dict(generic=0.0, trait=0.9, autofix=0.0)),
    ("autofix-heavy(a.9)", dict(generic=0.0, trait=0.0, autofix=0.9)),
]


def code_lines(text):
    return sum(1 for ln in text.splitlines()
               if ln.strip() and not ln.strip().startswith("//"))


def machine_specs():
    cpu = "unknown"
    try:
        for ln in Path("/proc/cpuinfo").read_text().splitlines():
            if ln.startswith("model name"):
                cpu = ln.split(":", 1)[1].strip()
                break
    except OSError:
        pass
    mem = "unknown"
    try:
        for ln in Path("/proc/meminfo").read_text().splitlines():
            if ln.startswith("MemTotal"):
                mem = f"{int(ln.split()[1]) // 1024} MiB"
    except OSError:
        pass
    storage = "unknown"
    try:
        best = ""
        for ln in Path("/proc/mounts").read_text().splitlines():
            parts = ln.split()
            if len(parts) >= 3 and str(ROOT).startswith(parts[1]) \
                    and len(parts[1]) >= len(best):
                best, storage = parts[1], f"{parts[2]} on {parts[1]}"
    except OSError:
        pass
    cc = subprocess.run(["cc", "--version"], capture_output=True, text=True)
    ccver = cc.stdout.splitlines()[0] if cc.stdout else "unknown"
    head = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT,
                          capture_output=True, text=True)
    return {
        "cpu": cpu,
        "cores_visible": os.cpu_count(),
        "memory_total": mem,
        "os": f"{platform.system()} {platform.release()} {platform.machine()}",
        "storage": storage,
        "cc": ccver,
        "git_head": head.stdout.strip() or "unknown",
        "tcc": shutil.which("tcc") or "absent",
    }


class Runner:
    def __init__(self, heng, cpu, use_taskset):
        self.heng = str(heng)
        self.prefix = (["taskset", "-c", str(cpu)]
                       if use_taskset and shutil.which("taskset") else [])
        self.taskset = bool(self.prefix)

    def run_once(self, argv, env_extra=None, stdout_file=None):
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        out = open(stdout_file, "wb") if stdout_file else subprocess.DEVNULL
        t0 = time.perf_counter()
        r = subprocess.run(self.prefix + argv, cwd=ROOT, env=env,
                           stdout=out, stderr=subprocess.PIPE)
        dt = time.perf_counter() - t0
        if stdout_file:
            out.close()
        return dt, r

    def median(self, make_argv, runs, env_extra=None, stdout_file=None,
               before=None, env_fn=None):
        times = []
        for i in range(runs):
            if before:
                before(i)
            env = env_fn(i) if env_fn else env_extra
            dt, r = self.run_once(make_argv(i), env, stdout_file)
            if r.returncode != 0:
                raise SystemExit(
                    f"bench command failed rc={r.returncode}: {make_argv(i)}\n"
                    + r.stderr.decode(errors="replace")[:2000])
            times.append(dt)
        return statistics.median(times), times


def write_copies(tmp, name, text, runs):
    paths = []
    for i in range(runs):
        p = tmp / f"{name}-{i}.heng"
        p.write_text(text, encoding="utf-8")
        paths.append(str(p))
    return paths


def fmt_rate(lines, seconds):
    return f"{lines / seconds:,.0f}"


def main(argv=None):
    sys.stdout.reconfigure(line_buffering=True)
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--heng", default=str(ROOT / "build" / "heng"))
    ap.add_argument("--lines", type=int, default=100_000,
                    help="check corpus target code lines")
    ap.add_argument("--build-lines", type=int, default=20_000,
                    help="cold-build corpus target code lines")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--cpu", type=int, default=0)
    ap.add_argument("--no-taskset", action="store_true")
    ap.add_argument("--quick", action="store_true",
                    help="smaller corpora, 3 runs (smoke only, not §13.2)")
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--json-out")
    args = ap.parse_args(argv)
    if args.quick:
        args.lines, args.build_lines, args.runs = 20_000, 5_000, 3

    runner = Runner(args.heng, args.cpu, not args.no_taskset)
    specs = machine_specs()
    results = {"specs": specs, "taskset_cpu": args.cpu if runner.taskset else None,
               "runs": args.runs, "check": [], "build": [], "hello": {}}

    print("## Machine specs")
    for k, v in specs.items():
        print(f"- {k}: {v}")
    print(f"- single core: {'taskset -c ' + str(args.cpu) if runner.taskset else 'NO taskset'}"
          f"; median of {args.runs}; fresh process + distinct corpus copy per run; "
          "no compiler cache exists in stage0; OS page cache not dropped")

    with tempfile.TemporaryDirectory(prefix="heng-bench-") as td:
        tmp = Path(td)
        corpora = {}
        for name, dens in PROFILES:
            lines, _ = bench_gen.gen_synthetic(
                args.lines,
                {"generic": dens["generic"], "trait": dens["trait"],
                 "autofix": dens["autofix"]}, seed=1)
            corpora[name] = "\n".join(lines) + "\n"
        ex_lines, _ = bench_gen.gen_examples(args.lines, ROOT / "docs" / "examples")
        corpora["examples-amplified"] = "\n".join(ex_lines) + "\n"

        print("\n## check throughput (target >= 300,000 lines/s)")
        print("| corpus | code lines | median ms | lines/s | runs ms |")
        print("|---|---:|---:|---:|---|")
        for name, text in corpora.items():
            n = code_lines(text)
            paths = write_copies(tmp, "check", text, args.runs)
            med, times = runner.median(
                lambda i, p=paths: [runner.heng, "check", p[i]], args.runs)
            print(f"| {name} | {n:,} | {med*1000:.1f} | {fmt_rate(n, med)} | "
                  + " ".join(f"{t*1000:.0f}" for t in times) + " |")
            results["check"].append({"corpus": name, "lines": n,
                                     "median_s": med, "times_s": times,
                                     "lines_per_s": n / med})

        # ---- cold build to runnable (mixed corpus) ----
        if not args.skip_build:
            lines, _ = bench_gen.gen_synthetic(
                args.build_lines,
                {"generic": 0.2, "trait": 0.1, "autofix": 0.2}, seed=1)
            text = "\n".join(lines) + "\n"
            n = code_lines(text)
            paths = write_copies(tmp, "build", text, args.runs)
            print(f"\n## cold build to runnable, mixed corpus {n:,} code lines "
                  "(dev target >= 100,000 lines/s; release >= 20,000)")
            print("| mode | median ms | lines/s | runs ms |")
            print("|---|---:|---:|---|")
            emit_out = tmp / "emit.c"
            med, times = runner.median(
                lambda i: [runner.heng, "build", "--emit-c", paths[i]],
                args.runs, stdout_file=str(emit_out))
            c_lines = code_lines(emit_out.read_text(errors="replace"))
            print(f"| emit-C only (frontend+codegen) | {med*1000:.1f} | "
                  f"{fmt_rate(n, med)} | " + " ".join(f"{t*1000:.0f}" for t in times) + " |")
            results["build"].append({"mode": "emit-c", "lines": n,
                                     "generated_c_lines": c_lines,
                                     "median_s": med, "times_s": times,
                                     "lines_per_s": n / med})
            # M3-b fast backend: cold = empty blob cache per run,
            # warm = cache populated by the cold runs' corpus shape
            exe = tmp / "bench-exe-fast"
            med, times = runner.median(
                lambda i: [runner.heng, "build", "--backend=fast",
                           "-o", str(exe), paths[i]],
                args.runs,
                env_fn=lambda i: {"HENG_FAST_CACHE":
                                  str(tmp / f"fast-cache-{i}")},
                before=lambda i: exe.unlink(missing_ok=True))
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            print(f"| build --backend=fast (cold cache) | {med*1000:.1f} | "
                  f"{fmt_rate(n, med)} | "
                  + " ".join(f"{t*1000:.0f}" for t in times)
                  + f" | (runs: {r.returncode == 0}, out={r.stdout.strip()!r})")
            results["build"].append({"mode": "fast-cold", "lines": n,
                                     "median_s": med, "times_s": times,
                                     "lines_per_s": n / med,
                                     "binary_runs": r.returncode == 0})
            med, times = runner.median(
                lambda i: [runner.heng, "build", "--backend=fast",
                           "-o", str(exe), paths[i]],
                args.runs,
                env_extra={"HENG_FAST_CACHE": str(tmp / "fast-cache-0")},
                before=lambda i: exe.unlink(missing_ok=True))
            print(f"| build --backend=fast (warm cache) | {med*1000:.1f} | "
                  f"{fmt_rate(n, med)} | "
                  + " ".join(f"{t*1000:.0f}" for t in times) + " |")
            results["build"].append({"mode": "fast-warm", "lines": n,
                                     "median_s": med, "times_s": times,
                                     "lines_per_s": n / med})
            for mode, env in [("build -O0 (dev proxy, HENG_CFLAGS)",
                               {"HENG_CFLAGS": "-O0"}),
                              ("build -O2 (driver default, release proxy)", {})]:
                exe = tmp / "bench-exe"
                med, times = runner.median(
                    lambda i: [runner.heng, "build", "-o", str(exe), paths[i]],
                    args.runs, env_extra=env,
                    before=lambda i: exe.unlink(missing_ok=True))
                # verify the produced binary actually runs (untimed)
                r = subprocess.run([str(exe)], capture_output=True, text=True)
                ok = r.returncode == 0
                print(f"| {mode} | {med*1000:.1f} | {fmt_rate(n, med)} | "
                      + " ".join(f"{t*1000:.0f}" for t in times)
                      + f" | (runs: {ok}, out={r.stdout.strip()!r})")
                results["build"].append({"mode": mode, "lines": n,
                                         "median_s": med, "times_s": times,
                                         "lines_per_s": n / med,
                                         "binary_runs": ok})

        # ---- hello size + cold build ----
        hello = str(ROOT / "docs" / "examples" / "01-hello.heng")
        print("\n## hello world (target: static strip < 200 KB)")
        variants = [("default (dynamic, unstripped)", {}, False),
                    ("dynamic, stripped", {}, True),
                    ("static, stripped (SPEC target)", {"HENG_CFLAGS": "-static"}, True)]
        for label, env, do_strip in variants:
            exe = tmp / "hello"
            exe.unlink(missing_ok=True)
            dt, r = runner.run_once([runner.heng, "build", "-o", str(exe), hello],
                                    env_extra=env)
            if r.returncode != 0:
                print(f"| {label} | FAILED rc={r.returncode} |")
                results["hello"][label] = {"failed": True}
                continue
            if do_strip:
                subprocess.run(["strip", str(exe)], check=True)
            size = exe.stat().st_size
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            print(f"| {label} | {size:,} B ({size/1024:.1f} KiB) | build {dt*1000:.0f} ms "
                  f"| runs: {run.returncode == 0} |")
            results["hello"][label] = {"bytes": size, "build_s": dt,
                                       "runs": run.returncode == 0}

    if args.json_out:
        Path(args.json_out).write_text(json.dumps(results, indent=2),
                                       encoding="utf-8")
        print(f"\nJSON: {args.json_out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
