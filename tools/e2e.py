#!/usr/bin/env python3
"""End-to-end tests (S3): COW aliasing, defer/drop paths, panic classes,
examples 01/02/07 exact output, generated-code ASan cleanliness."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HENG = os.path.join(ROOT, "build", "heng")
ENV = dict(os.environ,
           HENG_RUNTIME_DIR=os.path.join(ROOT, "seed", "runtime"),
           HENG_LIB_DIR=os.path.join(ROOT, "lib", "std"))

failures = []

def run_src(src, cwd, extra_env=None):
    path = os.path.join(cwd, "case.heng")
    with open(path, "w", encoding="utf-8") as f:
        f.write(src)
    env = dict(ENV, **(extra_env or {}))
    p = subprocess.run([HENG, "run", path], capture_output=True, text=True,
                       cwd=cwd, env=env, timeout=60)
    return p.returncode, p.stdout, p.stderr

def check(name, cond, detail=""):
    if cond:
        print(f"  ok {name}")
    else:
        failures.append(name)
        print(f"  FAIL {name} {detail}")

def expect_run(name, src, want_stdout):
    with tempfile.TemporaryDirectory() as cwd:
        rc, out, err = run_src(src, cwd)
        check(name, rc == 0 and out == want_stdout,
              f"rc={rc} out={out!r} want={want_stdout!r} err={err[:300]!r}")

def expect_panic(name, src, want_msg, want_stdout=""):
    with tempfile.TemporaryDirectory() as cwd:
        rc, out, err = run_src(src, cwd)
        check(name, rc == 101 and f"panic: {want_msg}" in err and "-->" in err
              and out == want_stdout,
              f"rc={rc} out={out!r} err={err[:300]!r}")

def main():
    # examples 01/02/07 exact output (07 in temp cwd for report.txt)
    examples = [
        ("01-hello.heng", "你好，衡！\n再打一次招呼：你好，衡！\n"),
        ("02-struct-enum-error.heng", "共 2 个图形，总面积 24.57\n再算一次：24.57\n"),
        ("07-file-io.heng", "读回 19 字节\n衡\nHeng\nM0 冻结\n"),
    ]
    for fname, want in examples:
        with tempfile.TemporaryDirectory() as cwd:
            p = subprocess.run([HENG, "run", os.path.join(ROOT, "docs", "examples", fname)],
                               capture_output=True, text=True, cwd=cwd, env=ENV, timeout=60)
            check(f"example {fname}", p.returncode == 0 and p.stdout == want,
                  f"rc={p.returncode} out={p.stdout!r} err={p.stderr[:300]!r}")
            if fname.startswith("07"):
                with open(os.path.join(cwd, "report.txt"), encoding="utf-8") as f:
                    check("example 07 report.txt", f.read() == "衡\nHeng\nM0 冻结\n")
    # generated-code ASan/UBSan + leak check on 01/02/07
    for fname, want in examples:
        with tempfile.TemporaryDirectory() as cwd:
            env = dict(ENV, HENG_CFLAGS="-fsanitize=address,undefined -g",
                       ASAN_OPTIONS="detect_leaks=1")
            p = subprocess.run([HENG, "run", os.path.join(ROOT, "docs", "examples", fname)],
                               capture_output=True, text=True, cwd=cwd, env=env, timeout=120)
            check(f"example {fname} generated ASan",
                  p.returncode == 0 and p.stdout == want and "Sanitizer" not in p.stderr,
                  f"rc={p.returncode} err={p.stderr[:400]!r}")

    expect_run("cow string alias", '''
import std.io;
fn main() !io !alloc {
    let a = "衡";
    var b = a;
    b.push_str("!");
    io.println(a);
    io.println(b);
}
''', "衡\n衡!\n")

    expect_run("cow list alias + element", '''
import std.io;
fn main() !io !alloc {
    var xs = ["a", "b"];
    var ys = xs;
    ys.push("c");
    ys[0] += "!";
    io.println("{xs.len()} {ys.len()}");
    io.println(xs[0]);
    io.println(ys[0]);
}
''', "2 3\na\na!\n")

    expect_run("defer early return", '''
import std.io;
fn f(flag: bool) -> i64 !io {
    defer io.println("defer");
    if flag { return 1; }
    2
}
fn main() !io !alloc {
    io.println("{f(true)}");
    io.println("{f(false)}");
}
''', "defer\n1\ndefer\n2\n")

    expect_run("defer break/continue", '''
import std.io;
fn main() !io !alloc {
    for i in 0..3 {
        defer io.println("d{i}");
        if i == 0 { continue; }
        if i == 1 { break; }
    }
    io.println("done");
}
''', "d0\nd1\ndone\n")

    expect_run("drop early return", '''
import std.io;
struct Guard { id: i64 }
impl Guard {
    deinit(self) { io.println("drop {self.id}"); }
}
fn make() !io {
    let g = Guard { id: 1 };
    return;
}
fn main() !io !alloc {
    make();
    io.println("done");
}
''', "drop 1\ndone\n")

    expect_panic("panic overflow", '''
fn main() {
    let x: i64 = 9223372036854775807;
    let y = x + 1;
}
''', "overflow")

    expect_panic("panic div zero", '''
fn main() {
    let x = 10;
    let y = x / 0;
}
''', "division by zero")

    expect_panic("panic index oob", '''
fn main() !alloc {
    let xs = [1, 2];
    let v = xs[5];
}
''', "index")

    expect_panic("panic unwinding runs defer", '''
import std.io;
fn boom() !io {
    defer io.println("cleanup");
    let x: i64 = 9223372036854775807;
    let y = x + 1;
}
fn main() !io {
    boom();
}
''', "overflow", want_stdout="cleanup\n")

    if failures:
        print(f"e2e: {len(failures)} failed: {failures}")
        return 1
    print("e2e: all passed")
    return 0

if __name__ == "__main__":
    sys.exit(main())
