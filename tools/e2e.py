#!/usr/bin/env python3
"""End-to-end tests (S3+S4+S5): COW aliasing, defer/drop paths, panic
classes, generic erasure/dictionary dispatch/dyn, ownership analysis +
autofix tier1/report, examples exact output, generated-code ASan."""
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

def expect_check_error(name, src, want_code):
    with tempfile.TemporaryDirectory() as cwd:
        path = os.path.join(cwd, "case.heng")
        with open(path, "w", encoding="utf-8") as f:
            f.write(src)
        p = subprocess.run([HENG, "check", path], capture_output=True, text=True,
                           cwd=cwd, env=ENV, timeout=60)
        check(name, p.returncode != 0 and want_code in p.stderr,
              f"rc={p.returncode} err={p.stderr[:300]!r}")

def expect_report(name, src, want_stdout, want_fragments, extra_args=None):
    with tempfile.TemporaryDirectory() as cwd:
        path = os.path.join(cwd, "case.heng")
        with open(path, "w", encoding="utf-8") as f:
            f.write(src)
        p = subprocess.run([HENG, "run", "--report-autofix"] + (extra_args or []) + [path],
                           capture_output=True, text=True, cwd=cwd, env=ENV, timeout=60)
        ok = p.returncode == 0 and p.stdout == want_stdout and all(
            frag in p.stderr for frag in want_fragments)
        check(name, ok, f"rc={p.returncode} out={p.stdout!r} err={p.stderr[:400]!r}")

def expect_check_ok_no_report(name, src):
    with tempfile.TemporaryDirectory() as cwd:
        path = os.path.join(cwd, "case.heng")
        with open(path, "w", encoding="utf-8") as f:
            f.write(src)
        p = subprocess.run([HENG, "check", "--report-autofix", path],
                           capture_output=True, text=True, cwd=cwd, env=ENV, timeout=60)
        check(name, p.returncode == 0 and "autofix[" not in p.stderr,
              f"rc={p.returncode} err={p.stderr[:300]!r}")

def main():
    # examples 01/02/03/07 exact output (07 in temp cwd for report.txt)
    examples = [
        ("01-hello.heng", "你好，衡！\n再打一次招呼：你好，衡！\n"),
        ("02-struct-enum-error.heng", "共 2 个图形，总面积 24.57\n再算一次：24.57\n"),
        ("03-generics.heng", "最高分 = 7\n排序后：1 2 3\n"),
        ("04-ownership.heng", "衡！\nmsg 还在：衡\nxs 长度 3\nb.next = 1\n"),
        ("05-autofix.heng", "衡语言 的字节长度是 9\n你好\nxs 最终长度 4\n快照长度 3，ys 长度 4\n"),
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
    # generated-code ASan/UBSan + leak check on 01/02/03/07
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


    # ---- S4: generic erasure + dictionary passing + dyn ----
    expect_run("generic fn multi instantiation", '''
import std.io;
struct Score { value: i64 }
impl Ord for Score {
    fn cmp(self, other: Self) -> Ordering { self.value.cmp(other.value) }
}
fn max[T: Ord](a: T, b: T) -> T {
    if a.cmp(b) == Ordering.Less { b } else { a }
}
fn id[T](take v: T) -> T { v }
fn main() !io !alloc {
    io.println("{max(3, 7)}");
    io.println(max("a", "b"));
    io.println("{max(Score { value: 3 }, Score { value: 7 }).value}");
    io.println("{id(42)}");
    io.println(id("衡"));
}
''', "7\nb\n7\n42\n衡\n")

    expect_run("generic struct + impl method", '''
import std.io;
struct Pair[T] { first: T, second: T }
impl[T] Pair[T] {
    fn get_first(self) -> T { self.first }
}
fn main() !io !alloc {
    let p = Pair { first: 1, second: 2 };
    io.println("{p.first} {p.second} {p.get_first()}");
    let q = Pair { first: "a", second: "b" };
    io.println("{q.first}{q.second}");
}
''', "1 2 1\nab\n")

    expect_check_error("trait bound error E0206", '''
import std.io;
struct NoOrd { value: i64 }
fn max[T: Ord](a: T, b: T) -> T {
    if a.cmp(b) == Ordering.Less { b } else { a }
}
fn main() !io {
    let best = max(NoOrd { value: 1 }, NoOrd { value: 2 });
    io.println("{best.value}");
}
''', "E0206")

    expect_run("dyn polymorphic dispatch in List", '''
import std.io;
trait Shape {
    fn area(self) -> f64;
    fn name(self) -> String;
}
struct Circle { r: f64 }
impl Shape for Circle {
    fn area(self) -> f64 { 3.0 * self.r * self.r }
    fn name(self) -> String { "circle" }
}
struct Rect { w: f64, h: f64 }
impl Shape for Rect {
    fn area(self) -> f64 { self.w * self.h }
    fn name(self) -> String { "rect" }
}
fn main() !io !alloc {
    let shapes: List[dyn Shape] = [Circle { r: 1.0 }, Rect { w: 2.0, h: 3.0 }];
    for s in shapes {
        io.println("{s.name()} {s.area()}");
    }
}
''', "circle 3.0\nrect 6.0\n")

    expect_run("dyn drop in List and field", '''
import std.io;
trait Named { fn label(self) -> String; }
struct Res { id: i64 }
impl Res {
    fn deinit(self) !io { io.println("drop {self.id}"); }
}
impl Named for Res {
    fn label(self) -> String { "res{self.id}" }
}
struct Holder { item: dyn Named }
fn main() !io !alloc {
    {
        let items: List[dyn Named] = [Res { id: 1 }, Res { id: 2 }];
        io.println(items[0].label());
        io.println(items[1].label());
        let h = Holder { item: Res { id: 3 } };
        io.println(h.item.label());
    }
    io.println("done");
}
''', "res1\nres2\nres3\ndrop 3\ndrop 1\ndrop 2\ndone\n")

    expect_run("sort custom Ord + generic writeback", '''
import std.io;
struct Score { value: i64 }
impl Ord for Score {
    fn cmp(self, other: Self) -> Ordering { self.value.cmp(other.value) }
}
fn sort_in_place[T: Ord](mut xs: List[T]) { xs.sort(); }
fn main() !io !alloc {
    var scores = [Score { value: 3 }, Score { value: 1 }, Score { value: 2 }];
    scores.sort();
    io.println("{scores[0].value} {scores[1].value} {scores[2].value}");
    var xs = [3, 1, 2];
    sort_in_place(xs);
    io.println("{xs[0]} {xs[1]} {xs[2]}");
    var words = ["b", "a"];
    words.sort();
    io.println("{words[0]}{words[1]}");
}
''', "1 2 3\n1 2 3\nab\n")

    expect_run("tuple value + destructure", '''
import std.io;
fn main() !io !alloc {
    let t = (1, "衡");
    io.println("{t.0} {t.1}");
    let (a, b) = t;
    io.println("{a} {b}");
}
''', "1 衡\n1 衡\n")

    # ---- S5: ownership analysis + autofix tier1 + report ----
    expect_report("autofix A1 use-after-take in loop", """
import std.io;
fn consume(take s: String) -> usize { s.len() }
fn main() !io !alloc {
    let s = "衡";
    var i = 0;
    while i < 3 { let n = consume(s); io.println("{n} {s}"); i += 1; }
}
""", "3 衡\n3 衡\n3 衡\n", ["autofix[A1] clone tier1"])
    expect_report("autofix A1 branch merge", """
import std.io;
fn consume(take s: String) -> usize { s.len() }
fn main() !io !alloc {
    let s = "衡";
    var n: usize = 0;
    if s.len() > 0 { n = consume(s); }
    io.println("{s} {n}");
}
""", "衡 3\n", ["autofix[A1] clone tier1"])
    expect_report("autofix A2 borrow/mut snapshot", """
import std.io;
fn g(a: List[i64], mut b: List[i64]) -> usize { b.push(9); a.len() }
fn main() !io !alloc {
    var xs = [1, 2, 3];
    let n = g(xs, xs);
    io.println("{n}");
    io.println("{xs.len()}");
}
""", "3\n4\n", ["autofix[A2] snapshot tier1"])
    expect_report("autofix A3 field split", """
import std.io;
struct Pair { a: List[i64], b: List[i64] }
fn both(mut a: List[i64], mut b: List[i64]) { a.push(1); b.push(2); }
fn main() !io !alloc {
    var p = Pair { a: [0], b: [0] };
    both(p.a, p.b);
    io.println("{p.a.len()} {p.b.len()}");
}
""", "2 2\n", ["autofix[A3] borrow-shrink tier1"])
    expect_report("autofix A7 iterate modify snapshot", """
import std.io;
fn main() !io !alloc {
    var xs = [1, 2, 3];
    var seen = 0;
    for x in xs { seen += 1; if x == 2 { xs.push(4); } }
    io.println("seen={seen} len={xs.len()}");
}
""", "seen=3 len=4\n", ["autofix[A7] snapshot tier1"])
    expect_report("autofix A4 return local alias", """
import std.io;
fn make() -> String { let base = "你好"; let alias = base; alias }
fn main() !io !alloc { io.println(make()); }
""", "你好\n", ["autofix[A4] clone tier1"])
    expect_report("autofix A2 alias write COW", """
import std.io;
fn main() !io !alloc {
    var a = [1, 2];
    var b = a;
    b.push(3);
    io.println("{a.len()} {b.len()}");
}
""", "2 3\n", ["autofix[A2] clone tier1"])
    expect_report("autofix A1 partial move field", """
import std.io;
struct P { s: String, n: i64 }
fn consume(take s: String) -> usize { s.len() }
fn main() !io !alloc {
    let p = P { s: "hi", n: 3 };
    let n = consume(p.s);
    io.println("{p.s} {p.n} {n}");
}
""", "hi 3 2\n", ["autofix[A1] clone tier1"])
    expect_report("autofix A1 deep clone tier2 warns", """
import std.io;
struct P { s: String, n: i64 }
fn consume(take p: P) -> i64 { p.n }
fn main() !io !alloc {
    let p = P { s: "hello", n: 7 };
    let n = consume(p);
    io.println("{p.s} {n}");
}
""", "hello 7\n", ["autofix[A1] clone tier2", "W0501"])
    expect_check_error("resource double consume E0501", """
import std.io;
import std.fs;
fn archive(take f: fs.File) {}
fn main() -> Result[(), io.Error] !io {
    let f = fs.File.open("x")?;
    archive(f);
    f.sync()?;
    Ok(())
}
""", "E0501")
    expect_check_error("same-place mut alias E0503", """
import std.io;
fn both(mut a: List[i64], mut b: List[i64]) { a.push(1); b.push(2); }
fn main() !io !alloc { var xs = [0]; both(xs, xs); }
""", "E0503")
    expect_check_ok_no_report("span dead before mut: borrow shrink, no report", """
import std.io;
fn main() !io !alloc {
    var ys = [10, 20];
    let view = ys.span();
    io.println("{view.len()}");
    ys.push(30);
}
""")
    # strict: tier2 becomes error; budget: tier2 over cap errors
    deep_src = """
import std.io;
struct P { s: String, n: i64 }
fn consume(take p: P) -> i64 { p.n }
fn main() !io !alloc {
    let p = P { s: "hello", n: 7 };
    let n = consume(p);
    io.println("{p.s} {n}");
}
"""
    with tempfile.TemporaryDirectory() as cwd:
        path = os.path.join(cwd, "case.heng")
        with open(path, "w", encoding="utf-8") as f:
            f.write(deep_src)
        p = subprocess.run([HENG, "check", "--strict-ownership", path],
                           capture_output=True, text=True, cwd=cwd, env=ENV, timeout=60)
        check("strict tier2 -> E0501", p.returncode != 0 and "E0501" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:300]!r}")
        p = subprocess.run([HENG, "check", "--autofix-budget=0", path],
                           capture_output=True, text=True, cwd=cwd, env=ENV, timeout=60)
        check("autofix budget exceeded -> E0508", p.returncode != 0 and "E0508" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:300]!r}")
        p = subprocess.run([HENG, "check", "--diagnostics=json", "--report-autofix", path],
                           capture_output=True, text=True, cwd=cwd, env=ENV, timeout=60)
        check("autofix JSON report shape",
              p.returncode == 0 and '"severity":"autofix"' in p.stderr
              and '"rule":"A1"' in p.stderr and '"kind":"clone"' in p.stderr
              and '"tier":2' in p.stderr,
              f"rc={p.returncode} err={p.stderr[:300]!r}")

    if failures:
        print(f"e2e: {len(failures)} failed: {failures}")
        return 1
    print("e2e: all passed")
    return 0

if __name__ == "__main__":
    sys.exit(main())
