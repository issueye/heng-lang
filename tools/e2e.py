#!/usr/bin/env python3
"""End-to-end tests (S3-S6): COW aliasing, defer/drop paths, panic
classes, generic erasure/dictionary dispatch/dyn, ownership analysis +
autofix tier1/report, examples exact output, generated-code ASan."""
import json, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HENG = os.path.join(ROOT, "build", "heng")
ENV = dict(os.environ,
           HENG_RUNTIME_DIR=os.path.join(ROOT, "seed", "runtime"),
           HENG_LIB_DIR=os.path.join(ROOT, "lib", "std"))
# LeakSanitizer is Linux-only in practice: on macOS (Apple clang ASan)
# detect_leaks=1 aborts every ASan binary at startup ("detect_leaks is
# not supported on this platform", rc=134). Leak gate stays on Linux;
# macOS still runs ASan/UBSan proper.
ASAN_OPTIONS = "detect_leaks=1" if sys.platform.startswith("linux") \
    else "detect_leaks=0"

failures = []

def run_src(src, cwd, extra_env=None):
    path = os.path.join(cwd, "case.heng")
    with open(path, "w", encoding="utf-8") as f:
        f.write(src)
    env = dict(ENV, **(extra_env or {}))
    p = subprocess.run([HENG, "run", path], capture_output=True, text=True,
                       cwd=cwd, env=env, timeout=60)
    return p.returncode, p.stdout, p.stderr

def run_heng(args):
    return subprocess.run([HENG] + args, capture_output=True, text=True,
                          timeout=60)

def check(name, cond, detail=""):
    if cond:
        print(f"  ok {name}")
    else:
        failures.append(name)
        print(f"  FAIL {name} {detail}")
        if os.environ.get("GITHUB_ACTIONS") == "true":
            # Surface as a check-run annotation: visible via the public
            # API even when job logs are not.
            msg = f"{name} {detail}"[:900]
            msg = msg.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
            print(f"::error title=e2e FAIL::{msg}")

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
        ("08-lexer-fragment.heng", "ident(heng)\nplus\nnumber(42)\neof\n"),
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
                       ASAN_OPTIONS=ASAN_OPTIONS)
            p = subprocess.run([HENG, "run", os.path.join(ROOT, "docs", "examples", fname)],
                               capture_output=True, text=True, cwd=cwd, env=env, timeout=120)
            check(f"example {fname} generated ASan",
                  p.returncode == 0 and p.stdout == want and "Sanitizer" not in p.stderr,
                  f"rc={p.returncode} err={p.stderr[-400:]!r}")

    # S8 batch1: std method surface for examples/08 + match/mut-fn fixes
    expect_run("s8 chars collect + char methods", """
import std.io;
fn main() !io !alloc {
    let xs = "a1衡".chars().collect();
    io.println("{xs.len()}");
    io.println("{xs[0].is_alphabetic()} {xs[1].is_digit()} {xs[1].to_digit()}");
    io.println("{xs[2].is_alphabetic()}");
    var s = String.from_char('x');
    s.push_char('y');
    io.println(s);
    io.println("{xs.get(9).is_some()}");
}
""", "3\ntrue true 1\ntrue\nxy\nfalse\n")
    expect_run("s8 nested literal pattern + guard fallthrough", """
import std.io;
fn classify(c: Option<char>) -> String {
    match c {
        None => "none",
        Some('+') => "plus",
        Some(x) if x.is_digit() => "digit",
        Some(x) => "other {x}",
    }
}
fn main() !io {
    io.println(classify(Some('h')));
    io.println(classify(Some('+')));
    io.println(classify(Some('4')));
    io.println(classify(None));
}
""", "other h\nplus\ndigit\nnone\n")
    expect_run("s8 mut fn receiver", """
import std.io;
struct Counter { n: i64 }
impl Counter {
    mut fn inc(self) { self.n += 1; }
    fn get(self) -> i64 { self.n }
}
fn main() !io {
    var c = Counter { n: 41 };
    c.inc();
    io.println("{c.get()}");
}
""", "42\n")

    # S8 batch2: diagnostic JSON shape (SPEC §12.4)
    def diag_json(name, src, args, want_severities):
        with tempfile.TemporaryDirectory() as cwd:
            path = os.path.join(cwd, "case.heng")
            with open(path, "w", encoding="utf-8") as f:
                f.write(src)
            p = subprocess.run([HENG] + args + [path], capture_output=True,
                               text=True, cwd=cwd, env=ENV, timeout=60)
            recs = []
            ok = True
            for line in p.stderr.splitlines():
                line = line.strip()
                if not line.startswith("{"):
                    continue
                try:
                    recs.append(json.loads(line))
                except Exception:
                    ok = False
            keys = {"code", "severity", "message", "span", "labels", "fixes", "autofix"}
            for r in recs:
                ok = ok and set(r.keys()) == keys
                sp = r["span"]
                ok = ok and set(sp.keys()) == {"file", "start", "end"}
                ok = ok and set(sp["start"].keys()) == {"line", "col"}
                ok = ok and set(sp["end"].keys()) == {"line", "col"}
                ok = ok and all(set(l.keys()) == {"span", "text"} for l in r["labels"])
                ok = ok and all(set(f.keys()) == {"title", "edits"} and
                                all(set(e.keys()) == {"span", "replacement"}
                                    for e in f["edits"]) for f in r["fixes"])
                if r["severity"] == "autofix":
                    ok = ok and set(r["autofix"].keys()) == {"rule", "kind", "tier", "reason"}
                else:
                    ok = ok and r["autofix"] is None
            sevs = {r["severity"] for r in recs}
            check(name, ok and want_severities <= sevs and (len(recs) > 0 or not want_severities),
                  f"rc={p.returncode} sevs={sevs} err={p.stderr[:300]!r}")
            return recs
    diag_json("s8 diag json error shape",
              "fn main() { let p: *u8 = 0 as *u8; }\n",
              ["check", "--diagnostics=json"], {"error"})
    diag_json("s8 diag json autofix+warning shape", """
import std.io;
struct P { s: String, n: i64 }
fn consume(take p: P) -> i64 { p.n }
fn main() !io !alloc {
    let p = P { s: "hello", n: 7 };
    let n = consume(p);
    io.println("{p.s} {n}");
}
""", ["check", "--diagnostics=json", "--report-autofix"], {"autofix", "warning"})
    # without --report-autofix, json mode emits no autofix records
    recs = diag_json("s8 diag json no autofix by default", """
import std.io;
fn consume(take s: String) -> usize { s.len() }
fn main() !io !alloc {
    let s = "x";
    let n = consume(s);
    io.println("{n} {s}");
}
""", ["check", "--diagnostics=json"], set())
    check("s8 diag json default has no autofix records",
          all(r["severity"] != "autofix" for r in recs), f"recs={recs!r}")

    # S8 batch3: unsafe/extern checker guards
    expect_check_error("s8 extern call outside unsafe E0701", """
extern "C" { fn abs(x: i32) -> i32; }
fn main() { let v = abs(-3); }
""", "E0701")
    expect_check_error("s8 unsafe fn call outside unsafe E0701", """
/// # Safety
/// none.
unsafe fn raw() -> i64 { 7 }
fn main() { let v = raw(); }
""", "E0701")
    expect_check_error("s8 ptr field in safe struct E0703",
                       "struct Bad { p: *u8 }\nfn main() {}\n", "E0703")
    expect_check_error("s8 extern non-FFI param E0704", """
extern "C" { fn f(s: String) -> i32; }
fn main() {}
""", "E0704")
    expect_check_error("s8 deref outside unsafe E0701", """
fn f(p: *i64) -> i64 { *p }
fn main() {}
""", "E0701")
    expect_check_error("s8 get_unchecked outside unsafe E0701", """
fn main() !alloc { let xs = [1, 2]; let v = xs.get_unchecked(0); }
""", "E0701")
    # W0702 warning only: check passes, warning on stderr
    with tempfile.TemporaryDirectory() as cwd:
        path = os.path.join(cwd, "case.heng")
        with open(path, "w", encoding="utf-8") as f:
            f.write("unsafe fn raw() -> i64 { 7 }\nfn main() {}\n")
        p = subprocess.run([HENG, "check", path], capture_output=True,
                           text=True, cwd=cwd, env=ENV, timeout=60)
        check("s8 W0702 missing Safety doc warns",
              p.returncode == 0 and "W0702" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:200]!r}")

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
fn max<T: Ord>(a: T, b: T) -> T {
    if a.cmp(b) == Ordering.Less { b } else { a }
}
fn id<T>(take v: T) -> T { v }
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
struct Pair<T> { first: T, second: T }
impl<T> Pair<T> {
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
fn max<T: Ord>(a: T, b: T) -> T {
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
    let shapes: List<dyn Shape> = [Circle { r: 1.0 }, Rect { w: 2.0, h: 3.0 }];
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
        let items: List<dyn Named> = [Res { id: 1 }, Res { id: 2 }];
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
fn sort_in_place<T: Ord>(mut xs: List<T>) { xs.sort(); }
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
fn g(a: List<i64>, mut b: List<i64>) -> usize { b.push(9); a.len() }
fn main() !io !alloc {
    var xs = [1, 2, 3];
    let n = g(xs, xs);
    io.println("{n}");
    io.println("{xs.len()}");
}
""", "3\n4\n", ["autofix[A2] snapshot tier1"])
    expect_report("autofix A3 field split", """
import std.io;
struct Pair { a: List<i64>, b: List<i64> }
fn both(mut a: List<i64>, mut b: List<i64>) { a.push(1); b.push(2); }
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
fn main() -> Result<(), io.Error> !io {
    let f = fs.File.open("x")?;
    archive(f);
    f.sync()?;
    Ok(())
}
""", "E0501")
    expect_check_error("same-place mut alias E0503", """
import std.io;
fn both(mut a: List<i64>, mut b: List<i64>) { a.push(1); b.push(2); }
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

    # ---- S6: closures / Shared / SyncShared / strict / recursion ----
    def expect_check_report(name, src, fragments):
        with tempfile.TemporaryDirectory() as cwd:
            path = os.path.join(cwd, "case.heng")
            with open(path, "w", encoding="utf-8") as f:
                f.write(src)
            p = subprocess.run([HENG, "check", "--report-autofix", path],
                               capture_output=True, text=True, cwd=cwd, env=ENV, timeout=60)
            check(name, p.returncode == 0 and all(fr in p.stderr for fr in fragments),
                  f"rc={p.returncode} err={p.stderr[:400]!r}")

    def expect_asan_run(name, src, want_stdout):
        with tempfile.TemporaryDirectory() as cwd:
            path = os.path.join(cwd, "case.heng")
            with open(path, "w", encoding="utf-8") as f:
                f.write(src)
            env = dict(ENV, HENG_CFLAGS="-fsanitize=address,undefined -g",
                       ASAN_OPTIONS=ASAN_OPTIONS)
            p = subprocess.run([HENG, "run", path], capture_output=True, text=True,
                               cwd=cwd, env=env, timeout=120)
            check(name, p.returncode == 0 and p.stdout == want_stdout
                  and "Sanitizer" not in p.stderr,
                  f"rc={p.returncode} out={p.stdout!r} err={p.stderr[-400:]!r}")

    expect_report("closure borrow capture mutates outer", """
import std.io;
fn main() !io !alloc {
    var counter = 0;
    let inc = || { counter += 1; counter };
    let a = inc();
    let b = inc();
    io.println("{a} {b} {counter}");
}
""", "1 2 2\n", ["autofix[A5] borrow-shrink tier1"])
    expect_report("closure clone capture escape", """
import std.io;
fn make() -> fn() -> String !alloc { let s = "衡"; || s }
fn main() !io !alloc { io.println(make()()); }
""", "衡\n", ["autofix[A5] clone tier2"])
    expect_report("closure shared-cell capture escape", """
import std.io;
fn make_counter() -> fn() -> i64 {
    var n = 0;
    || { n += 1; n }
}
fn main() !io !alloc {
    let c = make_counter();
    let x = c();
    let y = c();
    io.println("{x} {y}");
}
""", "1 2\n", ["autofix[A5] shared tier2"])
    expect_run("closure escape field/list/generic apply", """
import std.io;
struct Holder { f: fn(i64) -> i64 }
fn apply<T>(f: fn(T) -> T, x: T) -> T { f(x) }
fn main() !io !alloc {
    let base = 100;
    let h = Holder { f: |x: i64| x + base };
    var fs = [|x: i64| x + 1, |x: i64| x + 2];
    io.println("{h.f(1)} {fs[0](10)} {fs[1](10)} {apply(|x: i64| x * 3, 7)}");
}
""", "101 11 12 21\n")
    expect_run("defer closure capture exit-time", """
import std.io;
fn main() !io !alloc {
    var log = "";
    let show = || io.println(log);
    defer show();
    log += "body";
    io.println("end");
}
""", "end\nbody\n")
    expect_check_error("closure escape resource capture E0404", """
import std.io;
import std.fs;
fn make(take f: fs.File) -> fn() -> i64 {
    || f.handle
}
fn main() !io {}
""", "E0404")
    expect_check_error("spawn resource capture E0406", """
import std.io;
import std.fs;
import std.task;
fn main() -> Result<(), io.Error> !io {
    let f = fs.File.open("x")?;
    let h = task.spawn(|| f.handle);
    Ok(())
}
""", "E0406")
    expect_check_report("A8 spawn Shared upgrade report", """
import std.io;
import std.task;
fn main() !io !alloc {
    let v = Shared.new(1);
    let h = task.spawn(|| v.get());
    io.println("{h.join().unwrap()}");
}
""", ["autofix[A8] shared tier2"])
    expect_check_report("A8 spawn var lock-wrap report", """
import std.io;
import std.task;
fn main() !io !alloc {
    var n = 1;
    let h = task.spawn(|| n);
    io.println("{h.join().unwrap()}");
}
""", ["autofix[A8] lock-wrap tier2"])
    expect_check_report("A8 channel send Shared upgrade report", """
import std.io;
import std.task;
fn main() !io !alloc {
    let (tx, rx) = Channel.bounded<Shared<i64>>(1);
    let v = Shared.new(1);
    tx.send(v).unwrap();
}
""", ["autofix[A8] shared tier2"])
    expect_asan_run("Shared cycle + Weak collected at exit", """
import std.io;
struct Node { value: i64, next: Option<Shared<Node>> }
fn main() !io !alloc {
    let weak = {
        var a = Shared.new(Node { value: 1, next: None });
        var b = Shared.new(Node { value: 2, next: Some(a) });
        a.next = Some(b);
        a.downgrade()
    };
    io.println("{weak.upgrade().is_some()}");
}
""", "true\n")
    expect_asan_run("closure stored in Shared cycle collected", """
import std.io;
struct Holder { f: Option<fn() -> i64> }
fn main() !io !alloc {
    var h = Shared.new(Holder { f: None });
    h.f = Some(|| if h.f.is_some() { 1 } else { 0 });
    io.println("ok");
}
""", "ok\n")
    expect_report("SyncShared field + Mutex with_lock lock-wrap", """
import std.io;
struct Counter { n: i64 }
impl Counter {
    fn inc(mut self) { self.n += 1; }
}
fn main() !io !alloc {
    let c = SyncShared.new(Counter { n: 41 });
    c.inc();
    c.n += 1;
    let m = Mutex.new(c.n);
    let v = m.with_lock(|mut g| { g += 1; g });
    io.println("{c.n} {v}");
}
""", "43 44\n", ["autofix[A8] lock-wrap tier2"])
    expect_report("direct recursive enum + Option struct box", """
import std.io;
enum Expr { Num(i64), Add(Expr, Expr) }
fn eval(e: Expr) -> i64 {
    match e {
        Expr.Num(v) => v,
        Expr.Add(a, b) => eval(a) + eval(b),
    }
}
struct Node { value: i64, next: Option<Node> }
fn main() !io !alloc {
    let e = Expr.Add(Expr.Num(1), Expr.Add(Expr.Num(2), Expr.Num(3)));
    var head: Option<Node> = None;
    for i in 0..2000 { head = Some(Node { value: i, next: head }); }
    io.println("{eval(e)} {head.unwrap().value}");
}
""", "6 1999\n", ["autofix[A6] box tier1"])
    expect_report("pure read reorder before mut borrow", """
import std.io;
struct P { a: i64, xs: List<i64> }
fn f(mut xs: List<i64>, n: i64) -> i64 { xs.push(n); xs.len() as i64 }
fn main() !io !alloc {
    var p = P { a: 3, xs: [1] };
    io.println("{f(p.xs, p.a)}");
}
""", "2\n", ["autofix[A2] borrow-shrink tier1", "求值重排"])
    # strict three-piece: tier1 stays auto under #[strict] and flag;
    # tier2 errors on check/build/run; budget errors on build/run too
    tier1_src = """
import std.io;
#[strict]
fn consume(take s: String) -> usize { s.len() }
#[strict]
fn main() !io !alloc { let s = "衡"; let n = consume(s); io.println("{n} {s.len()}"); }
"""
    with tempfile.TemporaryDirectory() as cwd:
        path = os.path.join(cwd, "case.heng")
        with open(path, "w", encoding="utf-8") as f:
            f.write(tier1_src)
        for cmd in (["check"], ["check", "--strict-ownership"], ["run"],
                    ["run", "--strict-ownership"]):
            p = subprocess.run([HENG] + cmd + [path], capture_output=True, text=True,
                               cwd=cwd, env=ENV, timeout=60)
            check(f"strict tier1 stays auto {' '.join(cmd)}",
                  p.returncode == 0 and (cmd[0] == "check" or p.stdout == "3 3\n"),
                  f"rc={p.returncode} out={p.stdout!r} err={p.stderr[:200]!r}")
    with tempfile.TemporaryDirectory() as cwd:
        path = os.path.join(cwd, "case.heng")
        with open(path, "w", encoding="utf-8") as f:
            f.write(deep_src)
        exe = os.path.join(cwd, "case-bin")
        for cmd in (["check", "--strict-ownership"],
                    ["build", "--strict-ownership", "-o", exe],
                    ["run", "--strict-ownership"],
                    ["build", "--autofix-budget=0", "-o", exe],
                    ["run", "--autofix-budget=0"]):
            p = subprocess.run([HENG] + cmd + [path], capture_output=True, text=True,
                               cwd=cwd, env=ENV, timeout=60)
            want = "E0508" if "budget" in " ".join(cmd) else "E0501"
            check(f"strict/budget blocks {' '.join(cmd)}",
                  p.returncode != 0 and want in p.stderr and "修复建议" in p.stderr,
                  f"rc={p.returncode} err={p.stderr[:300]!r}")
        check("strict/budget build produced no binary", not os.path.exists(exe))


    # S7 concurrency: spawn/join, panic capture, channel, scope, mutex
    expect_run("S7 spawn join value", """
import std.io;
import std.task;
fn main() !io !alloc {
    let h = task.spawn(|| 40 + 2);
    io.println("{h.join().unwrap()}");
}
""", "42\n")
    expect_run("S7 join panic captured", """
import std.io;
import std.task;
fn main() !io !alloc {
    let h = task.spawn(|| panic("boom"));
    match h.join() { Ok(_) => io.println("bad"), Err(e) => io.println("panic {e}") }
}
""", "panic boom\n")
    expect_run("S7 channel scope sum", """
import std.io;
import std.task;
fn main() !io !alloc {
    let (tx, rx) = Channel.bounded<i64>(4);
    var sum = 0;
    task.scope(|s| {
        s.spawn(|| { for i in 0..10 { tx.send(i).unwrap(); } });
        while let Some(v) = rx.recv() { sum = sum + v; }
    });
    io.println("{sum}");
}
""", "45\n")
    expect_run("S7 try_send full returns value, try_recv empty", """
import std.io;
import std.task;
fn main() !io !alloc {
    let (tx, rx) = Channel.bounded<i64>(1);
    io.println("{tx.try_send(1).is_ok()}");
    match tx.try_send(2) { Ok(_) => io.println("bad"), Err(e) => io.println("full {e}") }
    io.println("{rx.recv().unwrap()}");
    match rx.try_recv() { Ok(_) => io.println("bad"), Err(_) => io.println("empty") }
}
""", "true\nfull 2\n1\nempty\n")
    expect_run("S7 mutex across tasks", """
import std.io;
import std.task;
fn main() !io !alloc {
    let m = Mutex.new(0);
    task.scope(|s| {
        for i in 0..4 {
            s.spawn(|| { for j in 0..250 { m.with_lock(|mut g| { g = g + 1; }); } });
        }
    });
    io.println("{m.with_lock(|g| g)}");
}
""", "1000\n")
    expect_panic("S7 scope child panic propagates", """
import std.io;
import std.task;
fn main() !io !alloc {
    task.scope(|s| {
        s.spawn(|| panic("child boom"));
        s.spawn(|| io.println("sibling ran"));
    });
    io.println("unreachable");
}
""", "child boom", "sibling ran\n")


    # S7 residuals: Mutex.lock guard, RwLock, AtomicI64/U64/Bool (SPEC §9.3)
    expect_run("S7 mutex guard + rwlock guards", """
import std.io;
fn main() !io !alloc {
    let m = Mutex.new(10);
    var g = m.lock();
    io.println("{g.get()}");
    g.set(20);
    g.with(|mut v| { v = v + 1; });
    io.println("{g.get()}");
    g.drop();
    m.with_lock(|mut v| { v = v + 1; });
    let rw = RwLock.new(5);
    rw.with_write(|mut v| { v = v * 2; });
    io.println("{m.with_lock(|v| v)} {rw.with_read(|v| v)}");
    var r = rw.read();
    io.println("{r.get()} {r.with(|v| v + 1)}");
    r.drop();
    var w = rw.write();
    w.set(33);
    w.drop();
    io.println("{rw.with_read(|v| v)}");
}
""", "10\n21\n22 10\n10 11\n33\n")
    expect_run("S7 atomics i64/u64/bool", """
import std.io;
fn main() !io !alloc {
    let a = AtomicI64.new(5);
    var old = a.fetch_add(3);
    io.println("{old} {a.load()}");
    old = a.fetch_sub(2);
    var sw = a.swap(100);
    io.println("{old} {sw}");
    match a.compare_exchange(100, 7) { Ok(v) => io.println("ok {v} {a.load()}"), Err(v) => io.println("err {v}") }
    match a.compare_exchange(100, 9) { Ok(v) => io.println("bad"), Err(v) => io.println("err {v} {a.load()}") }
    let u = AtomicU64.new(10);
    u.store(20);
    var uold = u.fetch_add(1);
    io.println("{uold} {u.load()}");
    uold = u.fetch_sub(21);
    io.println("{uold} {u.load()}");
    let b = AtomicBool.new(false);
    var bold = b.fetch_or(true);
    io.println("{bold} {b.load()}");
    bold = b.fetch_xor(true);
    io.println("{bold} {b.load()}");
    bold = b.swap(true);
    io.println("{bold}");
    match b.compare_exchange(true, false) { Ok(v) => io.println("ok {v} {b.load()}"), Err(v) => io.println("err {v}") }
}
""", "5 8\n8 6\nok 100 7\nerr 7 7\n20 21\n21 0\nfalse true\ntrue false\nfalse\nok true false\n")
    expect_run("S7 atomic+rwlock across tasks", """
import std.io;
import std.task;
fn main() !io !alloc {
    let a = AtomicI64.new(0);
    let rw = RwLock.new(0);
    task.scope(|s| {
        for i in 0..4 {
            s.spawn(|| { for j in 0..250 { a.fetch_add(1); rw.with_write(|mut g| { g = g + 1; }); } });
        }
    });
    io.println("{a.load()} {rw.with_read(|g| g)}");
}
""", "1000 1000\n")
    expect_run("S7 panic while holding lock frees it", """
import std.io;
import std.task;
fn main() !io !alloc {
    let m = Mutex.new(1);
    let rw = RwLock.new(2);
    let h1 = task.spawn(|| { m.with_lock(|mut g| { g = 10; panic("x"); }); });
    match h1.join() { Ok(_) => io.println("bad"), Err(e) => io.println("caught {e}") }
    let h2 = task.spawn(|| { var g = rw.write(); g.set(20); panic("y"); });
    match h2.join() { Ok(_) => io.println("bad"), Err(e) => io.println("caught {e}") }
    io.println("{m.with_lock(|g| g)} {rw.with_read(|g| g)}");
}
""", "caught x\ncaught y\n1 20\n")
    expect_run("interp holes evaluate left-to-right", """
import std.io;
fn main() !io !alloc {
    let a = AtomicI64.new(5);
    io.println("{a.fetch_add(3)} {a.load()} {a.fetch_sub(2)} {a.swap(100)} {a.load()}");
}
""", "5 8 8 6 100\n")
    expect_check_error("S7 guard is not Send (spawn capture)", """
import std.io;
import std.task;
fn main() !io !alloc {
    let m = Mutex.new(1);
    var g = m.lock();
    let h = task.spawn(|| g.get());
    io.println("{h.join().unwrap()}");
}
""", "E0406")
    expect_check_error("S7 read guard has no set", """
import std.io;
fn main() !io !alloc {
    let rw = RwLock.new(1);
    var r = rw.read();
    r.set(2);
}
""", "E0200")
    expect_panic("S7 atomic fetch_add overflow panics", """
import std.io;
fn main() !io !alloc {
    let a = AtomicI64.new(9223372036854775807);
    io.println("{a.fetch_add(1)}");
}
""", "integer overflow")

    # generics <> (2027-01-01): decl/args/nested/expr-call vs compare/shift
    expect_run("generics angle brackets", """
import std.io;
struct Pair<T> { first: T, second: T }
fn sort2<T: Ord>(mut xs: List<T>) { xs.sort(); }
fn id<T>(take v: T) -> T { v }
fn main() !io !alloc {
    var xs: List<i64> = [3, 1, 2];
    sort2<i64>(xs);
    let p: Pair<i64> = Pair<i64> { first: 40, second: 2 };
    let q: Option<Shared<Pair<i64>>> = Some(Shared.new(p));
    let r: Result<(), String> = Ok(());
    let (tx, rx) = Channel.bounded<Shared<i64>>(1);
    tx.send(Shared.new(7)).unwrap();
    var a = 1;
    var b = 2;
    io.println("{xs[0]} {q.unwrap().first} {r.is_ok()} {id<String>("hi")}");
    io.println("{rx.recv().unwrap().get()} {a < b} {a << 3} {16 >> 2} {xs[0..2].len()}");
}
""", "1 40 true hi\n7 true 8 4 2\n")
    expect_check_error("generics old [] decl rejected",
                       "fn f[T](x: List[T]) -> usize { x.len() }\nfn main() {}\n",
                       "E0300")
    expect_check_error("generics old [] call rejected", """
import std.io;
fn main() !io !alloc { let (tx, rx) = Channel.bounded[i64](1); }
""", "E0300")

    # S8 FFI: Heng calls C (#[link], CString, CBox, mem, get_unchecked)
    expect_run("S8 heng calls C", """
import std.io;
#[link("m")]
extern "C" {
    fn sqrt(x: f64) -> f64;
    fn puts(s: *u8) -> i32;
    fn strlen(s: *u8) -> usize;
    fn free(p: *());
}
fn free_shim(p: *i64) { unsafe { free(p as *()); } }
fn main() !io !alloc {
    unsafe {
        io.println("{sqrt(144.0)}");
        let cs = CString.from_string("hello ffi").unwrap();
        puts(cs.as_ptr());
        io.println("{strlen(cs.as_ptr())}");
        let back = CStr.from_ptr(cs.as_ptr());
        io.println(back.to_string());
        let p: *i64 = mem.alloc<i64>(2);
        *p = 40;
        p[1] = 2;
        io.println("{*p + p[1]}");
        let box = CBox.from_ptr(p, free_shim);
        io.println("{box.get()}");
        let xs = [10, 20, 30];
        io.println("{xs.get_unchecked(1)}");
    }
}
""", "12.0\nhello ffi\n9\nhello ffi\n42\n40\n20\n")
    # S8 FFI: C calls Heng via --lib + --emit-header; panic aborts at boundary
    with tempfile.TemporaryDirectory() as td:
        lib_src = os.path.join(td, "lib.heng")
        with open(lib_src, "w") as f:
            f.write("""
#[repr(C)]
pub struct Point { x: i32, y: i32 }
pub extern "C" fn point_sum(p: Point) -> i32 pure { p.x + p.y }
pub extern "C" fn scale(v: i32, f: fn(i32) -> i32) -> i32 pure { f(v) * 2 }
pub extern "C" fn boom() -> i32 pure { panic("boom"); }
""")
        archive = os.path.join(td, "libpoint.a")
        header = os.path.join(td, "point.h")
        p = run_heng(["build", "--lib", "-o", archive,
                      f"--emit-header={header}", lib_src])
        hdr = open(header).read() if os.path.exists(header) else ""
        check("S8 emit-header + lib", p.returncode == 0 and
              "int32_t point_sum(Point v_p);" in hdr and
              "typedef struct Point" in hdr and os.path.exists(archive),
              f"rc={p.returncode} err={p.stderr[:300]!r} hdr={hdr[:300]!r}")
        main_c = os.path.join(td, "main.c")
        with open(main_c, "w") as f:
            f.write('#include "point.h"\n#include <stdio.h>\n'
                    'static int32_t inc(int32_t v) { return v + 1; }\n'
                    'int main(void) { Point p = {20, 22};\n'
                    '  printf("%d %d\\n", point_sum(p), scale(20, inc));\n'
                    '  return 0; }\n')
        app = os.path.join(td, "app")
        cc = os.environ.get("CC", "cc")
        p = subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                            main_c, archive, "-lm", "-pthread", "-o", app],
                           capture_output=True, text=True)
        out = subprocess.run([app], capture_output=True, text=True) \
            if p.returncode == 0 else None
        check("S8 C calls heng", out is not None and out.returncode == 0 and
              out.stdout == "42 42\n",
              f"cc_rc={p.returncode} cc_err={p.stderr[:300]!r} "
              f"out={out.stdout if out else None!r}")
        boom_c = os.path.join(td, "boom.c")
        with open(boom_c, "w") as f:
            f.write('#include "point.h"\nint main(void) { return boom(); }\n')
        boom = os.path.join(td, "boom")
        p = subprocess.run([cc, "-std=c11", "-Wall", boom_c, archive,
                            "-lm", "-pthread", "-o", boom],
                           capture_output=True, text=True)
        out = subprocess.run([boom], capture_output=True, text=True) \
            if p.returncode == 0 else None
        check("S8 panic across FFI aborts", out is not None and
              out.returncode != 0 and "panic across FFI" in out.stderr,
              f"rc={out.returncode if out else None} "
              f"err={out.stderr[:300] if out else p.stderr[:300]!r}")
    # S8 test subcommand: pass/fail continuation, filter, no tests
    with tempfile.TemporaryDirectory() as td:
        tsrc = os.path.join(td, "t.heng")
        with open(tsrc, "w") as f:
            f.write('fn add(a: i64, b: i64) -> i64 pure { a + b }\n'
                    'test "adds" { assert(add(2, 3) == 5); }\n'
                    'test "fails" { assert(add(2, 2) == 5); }\n'
                    'test "after" { assert(add(1, 1) == 2); }\n')
        p = run_heng(["test", tsrc])
        check("S8 test runs all, exit 1 on failure", p.returncode == 1 and
              "test adds... ok" in p.stdout and
              "test fails... FAILED" in p.stdout and
              "test after... ok" in p.stdout and
              "3 tests: 2 passed, 1 failed" in p.stdout,
              f"rc={p.returncode} out={p.stdout!r} err={p.stderr[:200]!r}")
        p = run_heng(["test", "--filter=adds", tsrc])
        check("S8 test filter", p.returncode == 0 and
              "1 tests: 1 passed, 0 failed" in p.stdout,
              f"rc={p.returncode} out={p.stdout!r}")
        nsrc = os.path.join(td, "none.heng")
        with open(nsrc, "w") as f:
            f.write("fn main() {}\n")
        p = run_heng(["test", nsrc])
        check("S8 test no tests", p.returncode == 0 and
              "0 tests: 0 passed, 0 failed" in p.stdout,
              f"rc={p.returncode} out={p.stdout!r}")



    # M1收口批3: std §12.3 冻结面
    expect_run("std span get/index", """
import std.io;
fn main() !io !alloc {
    let xs = [10, 20, 30];
    let sp = xs.span();
    io.println("{sp.len()} {sp.get(1).unwrap()} {sp[2]} {"hi".span()[0]}");
}
""", "3 20 30 104\n")
    expect_run("std map/set new+ops+COW", """
import std.io;
fn main() !io !alloc {
    var m: Map<i64, String> = Map.new();
    m.insert(1, "x");
    var n = m;
    n.insert(1, "y");
    var st: Set<i64> = Set.new();
    st.insert(3); st.insert(3);
    io.println("{m.get(1).unwrap()} {n.get(1).unwrap()} {m:?} {st.contains(3)} {st.len()} {st.remove(3)} {st.is_empty()}");
}
""", 'x y {1: "x"} true 1 true true\n')
    # Regression (CI #4): Map eq calls the (K,V) tuple eq helper, which
    # was never declared (tuple lacked Eq) -- implicit declaration is
    # an error on gcc>=14/clang. Map == also fell through to C == on
    # HgList. Actually invoking both forces declaration + link.
    expect_run("map/tuple equality helpers", """
import std.io;
fn main() !io !alloc {
    var m: Map<i64, String> = Map.new();
    m.insert(1, "x");
    var n: Map<i64, String> = Map.new();
    n.insert(1, "x");
    var p: Map<i64, String> = Map.new();
    p.insert(1, "y");
    let t = (1, "x");
    let u = (1, "x");
    let v = (2, "x");
    io.println("{m == n} {m == p} {t == u} {t != v} {t:?}");
}
""", 'true false true true (1, "x")\n')
    expect_run("std option/result map", """
import std.io;
fn main() !io !alloc {
    let a: Option<i64> = Some(21);
    let b: Option<i64> = None;
    let c: Result<i64, String> = Ok(21);
    let d: Result<i64, String> = Err("bad");
    io.println("{a.map(|x| x * 2).unwrap()} {b.map(|x| x * 2).is_some()} {c.map(|x| x + 1).unwrap()} {d.map(|x| x + 1):?}");
}
""", '42 false 22 Err("bad")\n')
    expect_run("std chars next/collect/for", """
import std.io;
fn main() !io !alloc {
    var it = "aé衡b".chars();
    let first = it.next().unwrap();
    let rest = it.collect();
    io.println("{first} {rest.len()} {rest[0]} {rest[2]}");
    for c in "xy".chars() { io.println("{c}"); }
}
""", "a 3 é b\nx\ny\n")
    expect_run("std time/process", """
import std.io;
import std.time;
import std.process;
fn main() !io !alloc !time {
    let t0 = time.now();
    time.sleep(Duration.millis(5));
    io.println("{t0.elapsed().as_millis() >= 5} {Duration.secs(18446744073709551615).as_nanos()}");
    let out = process.run("echo", ["hello", "heng"]).unwrap();
    io.println("{out.status} {out.out} {process.args().len() >= 1}");
}
""", "true 18446744073709551615\n0 hello heng\n true\n")
    expect_run("std const/static", """
import std.io;
import std.task;
const N: i64 = 40 + 2;
static A: AtomicI64 = AtomicI64.new(5);
static LOCK: Mutex<i64> = Mutex.new(10);
fn main() !io !alloc {
    task.scope(|s| { s.spawn(|| { A.fetch_add(10); LOCK.with_lock(|mut g| { g = g + 1; }); }); });
    io.println("{N} {A.load()} {LOCK.with_lock(|g| g)}");
}
""", "42 15 11\n")
    expect_check_error("std static list E0402", """
import std.io;
static XS: List<i64> = [1, 2];
fn main() !io !alloc { io.println("{XS.len()}"); }
""", "E0402")
    expect_run("std display/error/iterator", """
import std.io;
struct MyErr { msg: String }
impl Display for MyErr { fn fmt(self, mut f: Formatter) -> Result<(), FmtError> { f.write_str(self.msg); Ok(()) } }
impl Error for MyErr { fn source(self) -> Option<dyn Error> { None } }
struct Counter { n: i64 }
impl Iterator for Counter {
    type Item = i64;
    fn next(mut self) -> Option<i64> {
        if self.n >= 3 { None } else { let v = self.n; self.n = self.n + 1; Some(v) }
    }
}
fn main() !io !alloc {
    let e = MyErr { msg: "boom" };
    var c = Counter { n: 0 };
    io.println("{e} {e.source().is_some()} {c.collect():?}");
    var c2 = Counter { n: 0 };
    for x in c2 { io.println("{x}"); }
}
""", "boom false [0, 1, 2]\n0\n1\n2\n")
    # process.exit: separate process, exit code 3
    with tempfile.TemporaryDirectory() as cwd:
        rc, out, err = run_src("""
import std.io;
import std.process;
fn main() !io !alloc { io.println("before"); process.exit(3); }
""", cwd)
        check("std process.exit code", rc == 3 and out == "before\n",
              f"rc={rc} out={out!r} err={err[:200]!r}")


    # M1收口批4: heng fmt 定版（往返幂等/保注释/<>紧贴/错误拒绝）
    with tempfile.TemporaryDirectory() as td:
        messy = os.path.join(td, "messy.heng")
        with open(messy, "wb") as f:
            f.write(b'import std.io;\r\n// keep me\r\nfn main( ) !io !alloc{\r\n'
                    b'var xs:List<List<i64>>=List.new( );\r\n'
                    b'let a=1+2;\r\n\r\n\r\n\r\n'
                    b'io.println("{a} {xs.len()}"); /* block /* nested */ keep */\r\n'
                    b'let c=Channel.bounded<i64>(16);\r\n'
                    b'if a<10&&a>0 { io.println("lt"); }\r\n}\r\n')
        p1 = run_heng(["fmt", messy])
        once = os.path.join(td, "once.heng")
        with open(once, "w") as f: f.write(p1.stdout)
        p2 = run_heng(["fmt", once])
        check("fmt idempotent + comments + generics",
              p1.returncode == 0 and p2.stdout == p1.stdout and
              "// keep me" in p1.stdout and "/* block /* nested */ keep */" in p1.stdout and
              "List<List<i64>>" in p1.stdout and "Channel.bounded<i64>(16)" in p1.stdout and
              "a < 10 && a > 0" in p1.stdout and "\r" not in p1.stdout and
              "\n\n\n" not in p1.stdout,
              f"rc={p1.returncode} out={p1.stdout!r} err={p1.stderr[:200]!r}")
        p3 = run_heng(["fmt", "--check", once])
        p4 = run_heng(["fmt", "--check", messy])
        check("fmt --check", p3.returncode == 0 and p4.returncode == 1,
              f"once={p3.returncode} messy={p4.returncode}")
        old = os.path.join(td, "old.heng")
        with open(old, "w") as f:
            f.write("import std.io;\nfn main() !io !alloc { var xs: List[i64] = [1]; }\n")
        p5 = run_heng(["fmt", old])
        check("fmt rejects old [] generics",
              p5.returncode == 1 and p5.stdout == "" and "E0300" in p5.stderr,
              f"rc={p5.returncode} out={p5.stdout!r} err={p5.stderr[:200]!r}")
        # whole corpus idempotent (parse-error conformance cases refused)
        import glob as _glob
        corpus = sorted(_glob.glob(os.path.join(ROOT, "docs/examples/*.heng")) +
                        _glob.glob(os.path.join(ROOT, "docs/conformance/*.heng")) +
                        _glob.glob(os.path.join(ROOT, "lib/std/*.heng")))
        bad = []
        for f in corpus:
            q1 = run_heng(["fmt", f])
            if q1.returncode != 0: continue
            tmp = os.path.join(td, "round.heng")
            with open(tmp, "w") as fh: fh.write(q1.stdout)
            q2 = run_heng(["fmt", tmp])
            if q2.returncode != 0 or q2.stdout != q1.stdout: bad.append(f)
        check("fmt corpus idempotent", not bad, f"bad={bad}")

    # M3-c batch1: lint / explain / new / check --watch
    with tempfile.TemporaryDirectory() as td:
        f = os.path.join(td, "lint.heng")
        with open(f, "w") as fh:
            fh.write("import std.io;\nimport std.fs;\n"
                     "extern \"C\" { fn abs(x: i32) -> i32; }\n"
                     "unsafe fn raw() -> i64 { 7 }\n"
                     "fn Unused() -> i64 { Some(1).unwrap() }\n"
                     "pub fn go() !io { io.println(\"hi\"); }\n"
                     "fn main() !io { go(); }\n")
        p = run_heng(["lint", f])
        check("lint rules W0201/W0202/W0203/W0204/W0702/W0703",
              p.returncode == 0 and all(c in p.stderr for c in
              ["W0201","W0202","W0203","W0204","W0702","W0703"]) and
              "unsafe_fns=1" in p.stderr and "extern=1" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:300]!r}")
        p = run_heng(["lint", "--deny=W0702", f])
        check("lint --deny promotes to failure", p.returncode == 1,
              f"rc={p.returncode}")
        p = run_heng(["lint", "--allow=W0201", "--allow=W0202",
                      "--allow=W0203", "--allow=W0204", "--allow=W0702",
                      "--allow=W0703", f])
        check("lint --allow silences", p.returncode == 0 and
              "warnings=0" in p.stderr, f"err={p.stderr[:200]!r}")
        p = run_heng(["lint", "--deny-effect=io", f])
        check("lint --deny-effect E0602",
              p.returncode == 1 and "E0602" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:200]!r}")
        p = run_heng(["lint", "--max-unsafe=1", f])
        check("lint --max-unsafe E0705",
              p.returncode == 1 and "E0705" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:200]!r}")
        p = run_heng(["lint", "--diagnostics=json", f])
        lines = [json.loads(l) for l in p.stdout.splitlines() if l.strip()]
        check("lint json summary", lines and
              lines[-1]["lint"]["unsafe_fns"] == 1 and
              "io" in lines[-1]["lint"]["effects"], f"out={p.stdout[:200]!r}")
        p = run_heng(["explain", "E0501"])
        check("explain E0501", p.returncode == 0 and "use-after-take" in p.stdout
              and "SPEC" in p.stdout, f"out={p.stdout[:200]!r}")
        p = run_heng(["explain", "A7"])
        check("explain A7", p.returncode == 0 and "迭代" in p.stdout,
              f"out={p.stdout[:200]!r}")
        p = run_heng(["explain", "E9999"])
        check("explain unknown rc2", p.returncode == 2, f"rc={p.returncode}")
        p = subprocess.run([HENG, "new", "demo_pkg"], capture_output=True,
                           text=True, cwd=td, timeout=30)
        check("new scaffolds package", p.returncode == 0 and
              os.path.exists(os.path.join(td, "demo_pkg", "heng.toml")) and
              os.path.exists(os.path.join(td, "demo_pkg", "src", "main.heng")),
              f"rc={p.returncode} err={p.stderr[:200]!r}")
        p = subprocess.run([HENG, "new", "demo_pkg"], capture_output=True,
                           text=True, cwd=td, timeout=30)
        check("new refuses existing", p.returncode == 2, f"rc={p.returncode}")
        # watch: change file while watching, expect 2 checks
        wf = os.path.join(td, "watch.heng")
        with open(wf, "w") as fh: fh.write("fn main() {}\n")
        proc = subprocess.Popen([HENG, "check", "--watch", "--watch-max=2",
                                 "--watch-interval-ms=50", wf],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, cwd=td, env=ENV)
        # Wait for check #1 before editing: a fixed sleep races slow
        # runner startup (edit lands before the first check, so no
        # change is ever observed and check #2 never runs).
        import select as _select, time as _time
        werr = ""
        deadline = _time.time() + 20
        while "watch: check #1" not in werr and _time.time() < deadline:
            r, _, _ = _select.select([proc.stderr], [], [], 0.1)
            if r:
                chunk = os.read(proc.stderr.fileno(), 4096).decode(
                    "utf-8", "replace")
                if not chunk:
                    break
                werr += chunk
        with open(wf, "w") as fh: fh.write("fn main() { let x = 1; }\n")
        try:
            _, rest = proc.communicate(timeout=20)
            werr += rest or ""
            check("check --watch reruns on change",
                  proc.returncode == 0 and "watch: check #2" in werr,
                  f"rc={proc.returncode} err={werr[:200]!r}")
        except subprocess.TimeoutExpired:
            proc.kill()
            check("check --watch reruns on change", False, "timeout")

    # M3-c batch2: doc md/html/json
    with tempfile.TemporaryDirectory() as td:
        f = os.path.join(td, "geo.heng")
        with open(f, "w") as fh:
            fh.write("//! 几何库。\n\n/// 一个点。\n"
                     "pub struct Point { pub x: f64, secret: i64 }\n"
                     "impl Point { /// 距离平方。\n"
                     "    pub fn norm2(self) -> f64 { self.x }\n"
                     "    fn hidden(self) -> i64 { self.secret } }\n"
                     "/// 问候。\npub fn greet(take name: String) -> String !alloc { name }\n"
                     "fn private_fn() {}\npub(crate) fn crate_fn() {}\n")
        p = run_heng(["doc", f])
        check("doc md pub only + module/impl docs",
              p.returncode == 0 and "几何库" in p.stdout and
              "pub struct Point" in p.stdout and "norm2" in p.stdout and
              "距离平方" in p.stdout and "secret" not in p.stdout and
              "hidden" not in p.stdout and "private_fn" not in p.stdout and
              "crate_fn" not in p.stdout,
              f"rc={p.returncode} out={p.stdout[:300]!r}")
        p = run_heng(["doc", "--private", f])
        check("doc --private includes all",
              "secret" in p.stdout and "private_fn" in p.stdout and
              "crate_fn" in p.stdout, f"out={p.stdout[:300]!r}")
        p = run_heng(["doc", "--format=json", f])
        try:
            dj = json.loads(p.stdout)
            names = [it["name"] for it in dj["items"]]
            greet = [it for it in dj["items"] if it["name"] == "greet"][0]
            ok = (dj["module"] == "geo" and "Point" in names and
                  greet["effects"] == ["alloc"] and
                  greet["visibility"] == "pub")
        except Exception as e:
            ok = False
            names = str(e)
        check("doc json shape", p.returncode == 0 and ok,
              f"rc={p.returncode} names={names} out={p.stdout[:200]!r}")
        p = run_heng(["doc", "--format=html", f])
        check("doc html standalone escaped",
              p.returncode == 0 and p.stdout.startswith("<!DOCTYPE html>") and
              "pub fn greet(take name: String) -&gt; String !alloc" in p.stdout,
              f"out={p.stdout[:300]!r}")
        outdir = os.path.join(td, "docs")
        p = run_heng(["doc", "--out-dir=" + outdir, f])
        check("doc --out-dir + index",
              p.returncode == 0 and
              os.path.exists(os.path.join(outdir, "geo.md")) and
              os.path.exists(os.path.join(outdir, "index.md")),
              f"rc={p.returncode} err={p.stderr[:200]!r}")

    # M3-c batch3: pkg (SPEC 10.2) path deps, modules, lock, vendor, git
    with tempfile.TemporaryDirectory() as td:
        def write(rel, text):
            p = os.path.join(td, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w") as fh: fh.write(text)
        write("base/heng.toml", '[package]\nname = "base"\nversion = "1.2.0"\nedition = "0.1"\n[dependencies]\n')
        write("base/src/lib.heng", 'pub fn shout(s: String) -> String !alloc { "{s}!" }\n')
        write("greeter/heng.toml", '[package]\nname = "greeter"\nversion = "0.3.1"\nedition = "0.1"\n[dependencies]\nbase = { path = "../base", version = "^1.0" }\n')
        write("greeter/src/lib.heng",
              'import base;\npub struct Greeter { pub name: String }\n'
              'impl Greeter { pub fn hello(self) -> String !alloc { base.shout("hi {self.name}") } }\n'
              'pub fn make(name: String) -> Greeter !alloc { Greeter { name: name } }\n')
        write("app/heng.toml", '[package]\nname = "app"\nversion = "0.1.0"\nedition = "0.1"\n[dependencies]\ngreeter = { path = "../greeter" }\n')
        write("app/src/net/http.heng", 'pub fn status() -> i64 pure { 200 }\nfn internal() -> i64 { 1 }\n')
        write("app/src/main.heng",
              'import std.io;\nimport greeter;\nimport net.http;\n'
              'fn main() !io !alloc { let g = greeter.make("heng");\n'
              '    io.println(g.hello()); io.println("{http.status()}"); }\n'
              'test "smoke" { assert(http.status() == 200); }\n')
        app = os.path.join(td, "app")
        def pkg(*args):
            return subprocess.run([HENG, "pkg"] + list(args),
                                  capture_output=True, text=True, cwd=app,
                                  env=ENV, timeout=120)
        p = pkg("tree")
        check("pkg tree transitive", p.returncode == 0 and
              "greeter 0.3.1" in p.stdout and "base 1.2.0" in p.stdout,
              f"out={p.stdout!r} err={p.stderr[:200]!r}")
        p = pkg("run")
        check("pkg run modules+deps", p.returncode == 0 and
              p.stdout == "hi heng!\n200\n",
              f"rc={p.returncode} out={p.stdout!r} err={p.stderr[:300]!r}")
        check("pkg lock written", os.path.exists(os.path.join(app, "heng.lock"))
              and "sha256:" in open(os.path.join(app, "heng.lock")).read())
        p = pkg("test")
        check("pkg test", p.returncode == 0 and "1 passed" in p.stdout,
              f"out={p.stdout!r} err={p.stderr[:200]!r}")
        p = pkg("verify")
        check("pkg verify", p.returncode == 0, f"err={p.stderr[:200]!r}")
        # private cross-module reference rejected
        write("app/src/main.heng",
              'import net.http;\nfn main() { let x = http.internal(); }\n')
        p = pkg("check")
        check("pkg private cross-module E0202",
              p.returncode == 1 and "E0202" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:200]!r}")
        write("app/src/main.heng",
              'import std.io;\nimport greeter;\nimport net.http;\n'
              'fn main() !io !alloc { let g = greeter.make("heng");\n'
              '    io.println(g.hello()); io.println("{http.status()}"); }\n')
        # vendor + offline with sources removed
        p = pkg("vendor")
        check("pkg vendor", p.returncode == 0 and
              os.path.isdir(os.path.join(app, "vendor", "greeter")),
              f"err={p.stderr[:200]!r}")
        os.rename(os.path.join(td, "greeter"), os.path.join(td, "greeter.bak"))
        os.rename(os.path.join(td, "base"), os.path.join(td, "base.bak"))
        p = pkg("run", "--offline")
        check("pkg offline vendored run", p.returncode == 0 and
              p.stdout == "hi heng!\n200\n",
              f"rc={p.returncode} out={p.stdout!r} err={p.stderr[:300]!r}")
        os.rename(os.path.join(td, "greeter.bak"), os.path.join(td, "greeter"))
        os.rename(os.path.join(td, "base.bak"), os.path.join(td, "base"))
        # checksum drift -> verify fails, update fixes
        # (after vendor, the lock pins vendor/ copies, so drift there)
        with open(os.path.join(app, "vendor/base/src/lib.heng"), "a") as fh:
            fh.write("// drift\n")
        p = pkg("verify")
        check("pkg verify detects drift", p.returncode == 1,
              f"rc={p.returncode}")
        p = pkg("update")
        p2 = pkg("verify")
        check("pkg update relocks", p.returncode == 0 and p2.returncode == 0,
              f"err={p.stderr[:200]!r} {p2.stderr[:200]!r}")
        # version-only dep rejected (no registry v1)
        write("app2/heng.toml", '[package]\nname = "app2"\nversion = "0.1.0"\nedition = "0.1"\n[dependencies]\nfoo = "1.0"\n')
        write("app2/src/main.heng", "fn main() {}\n")
        p = subprocess.run([HENG, "pkg", "check"], capture_output=True,
                           text=True, cwd=os.path.join(td, "app2"),
                           env=ENV, timeout=60)
        check("pkg version-only dep no registry",
              p.returncode != 0 and "no registry" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:200]!r}")

    # M3-c batch4: bindgen complete + variadic/extern static
    with tempfile.TemporaryDirectory() as td:
        with open(os.path.join(td, "dep.h"), "w") as fh:
            fh.write("#ifndef DEP_H\n#define DEP_H\n#define DEP_MAGIC 0x2A\n"
                     "typedef struct { int x; int y; } DepPoint;\n#endif\n")
        hdr = os.path.join(td, "test.h")
        with open(hdr, "w") as fh:
            fh.write('#include "dep.h"\n#include <stdio.h>\n'
                     "#define MAX_ITEMS (1 << 4)\n"
                     '#define NAME_STR "hello"\n'
                     "#ifdef __linux__\n#define PLATFORM 1\n#else\n#define PLATFORM 0\n#endif\n"
                     "typedef int (*CmpFn)(const void *a, const void *b);\n"
                     "typedef void (*LogFn)(const char *fmt, ...);\n"
                     "enum Color { RED = 1, GREEN = 1 << 1, BLUE = RED | GREEN };\n"
                     "struct Flags { unsigned int ready : 1; unsigned int mode : 3; int value; };\n"
                     "union Value { int i; double d; char bytes[16]; };\n"
                     "struct Node { struct { int x; int y; } pos; int data[4];"
                     " struct Node *next; CmpFn cmp; };\n"
                     "struct Opaque;\n"
                     "extern int global_counter;\n"
                     "int printf_like(const char *fmt, ...);\n"
                     "struct Node *make_node(int v);\n"
                     "static inline int helper(int x) { return x + 1; }\n"
                     "long double weird(long double x);\n")
        out_heng = os.path.join(td, "bindings.heng")
        p = run_heng(["bindgen", hdr, "--link=test", "-o", out_heng])
        text = open(out_heng).read() if os.path.exists(out_heng) else ""
        check("bindgen complete coverage",
              p.returncode == 0 and all(x in text for x in [
                  "const DEP_MAGIC: i64 = 42;", "const MAX_ITEMS: i64 = 16;",
                  "const PLATFORM: i64 = 1;", "const BLUE: i64 = 3;",
                  "type CmpFn = fn(*(), *()) -> i32;",
                  "type LogFn = fn(*u8, ...);",
                  "Flags_get_mode", "struct Value { bytes: [u8; 16] }",
                  "next: *Node", "static global_counter: i32;",
                  "fn printf_like(fmt: *u8, ...) -> i32;",
                  "fn make_node(v: i32) -> *Node;",
                  "struct Opaque { _opaque: [u8; 1] }",
                  "#[borrowed]"]) and "helper" not in text.split("extern")[1],
              f"rc={p.returncode} text={text[:400]!r}")
        p = subprocess.run([HENG, "check", out_heng], capture_output=True,
                           text=True, cwd=td, env=ENV, timeout=60)
        check("bindgen output passes check", p.returncode == 0,
              f"rc={p.returncode} err={p.stderr[:300]!r}")
        # compile a C lib and run against the bindings
        with open(os.path.join(td, "lib.c"), "w") as fh:
            fh.write('#include "test.h"\nint global_counter = 7;\n'
                     "int printf_like(const char *fmt, ...) { (void)fmt; return 3; }\n"
                     "struct Node *make_node(int v) { static struct Node n;"
                     " n.data[0] = v; return &n; }\n")
        subprocess.run(["cc", "-c", os.path.join(td, "lib.c"), "-o",
                        os.path.join(td, "lib.o")], check=True, timeout=60)
        subprocess.run(["ar", "rcs", os.path.join(td, "libtest.a"),
                        os.path.join(td, "lib.o")], check=True, timeout=60)
        with open(out_heng, "a") as fh:
            fh.write('import std.io;\nfn main() !io !alloc { unsafe {\n'
                     "    let c = global_counter as i64;\n"
                     "    let cs = CString.from_string(\"x\").unwrap();\n"
                     "    let pr = printf_like(cs.as_ptr(), 1, 2) as i64;\n"
                     '    io.println("counter={c} pr={pr}"); } }\n')
        env = dict(ENV, HENG_CFLAGS="-L" + td)
        p = subprocess.run([HENG, "run", out_heng], capture_output=True,
                           text=True, cwd=td, env=env, timeout=120)
        check("bindgen bindings run against C lib",
              p.returncode == 0 and p.stdout == "counter=7 pr=3\n",
              f"rc={p.returncode} out={p.stdout!r} err={p.stderr[-300:]!r}")
        # variadic/extern static rejected on fast backend
        p = subprocess.run([HENG, "build", "--backend=fast", "-o",
                            os.path.join(td, "fastbin"), out_heng],
                           capture_output=True, text=True, cwd=td, env=ENV,
                           timeout=60)
        check("fast backend rejects variadic E0902",
              p.returncode != 0 and "E0902" in p.stderr,
              f"rc={p.returncode} err={p.stderr[:200]!r}")

    # M3-c batch5: LSP diagnostics/definition/hover/symbols/rename
    import json as _json
    proc = subprocess.Popen([HENG, "lsp"], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, env=ENV)
    def lsp_send(obj):
        body = _json.dumps(obj).encode()
        proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        proc.stdin.flush()
    def lsp_recv():
        headers = {}
        while True:
            line = proc.stdout.readline()
            if line in (b"\r\n", b"\n"):
                break
            k, v = line.decode().split(":", 1)
            headers[k.strip()] = v.strip()
        return _json.loads(proc.stdout.read(int(headers["Content-Length"])))
    try:
        lsp_send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                  "params": {"capabilities": {"general":
                             {"positionEncodings": ["utf-16"]}}}})
        init = lsp_recv()["result"]["capabilities"]
        src = ("import std.io;\n/// 打招呼\n"
               "pub fn greet(name: String) -> String !alloc "
               "{ return \"hi \" + name; }\n"
               "fn main() !io !alloc {\n"
               "    let msg = greet(\"世界\");\n"
               "    let bad: i64 = \"oops\";\n"
               "    io.println(\"{msg}\");\n}\n")
        uri = "file:///tmp/lsp_e2e.heng"
        lsp_send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
                  "params": {"textDocument": {"uri": uri,
                             "languageId": "heng", "version": 1,
                             "text": src}}})
        diags = lsp_recv()["params"]["diagnostics"]
        lsp_send({"jsonrpc": "2.0", "id": 2,
                  "method": "textDocument/definition",
                  "params": {"textDocument": {"uri": uri},
                             "position": {"line": 4, "character": 15}}})
        definition = lsp_recv()["result"]
        lsp_send({"jsonrpc": "2.0", "id": 3, "method": "textDocument/hover",
                  "params": {"textDocument": {"uri": uri},
                             "position": {"line": 4, "character": 15}}})
        hover = lsp_recv()["result"]["contents"]["value"]
        lsp_send({"jsonrpc": "2.0", "id": 4,
                  "method": "textDocument/documentSymbol",
                  "params": {"textDocument": {"uri": uri}}})
        symbols = [x["name"] for x in lsp_recv()["result"]]
        lsp_send({"jsonrpc": "2.0", "id": 5, "method": "shutdown",
                  "params": None})
        lsp_recv()
        lsp_send({"jsonrpc": "2.0", "method": "exit"})
        rc = proc.wait(timeout=30)
        check("lsp diagnostics/definition/hover/symbols",
              init["definitionProvider"] is True
              and any(d["code"] == "E0200" and
                      d["range"]["start"]["line"] == 5 for d in diags)
              and definition["range"]["start"] == {"line": 2, "character": 7}
              and "pub fn greet" in hover and "打招呼" in hover
              and symbols == ["greet", "main"] and rc == 0,
              f"diags={diags!r} def={definition!r} hover={hover!r} "
              f"symbols={symbols!r} rc={rc}")
    except Exception as exc:  # noqa: BLE001
        proc.kill()
        check("lsp diagnostics/definition/hover/symbols", False, repr(exc))

    if failures:
        print(f"e2e: {len(failures)} failed: {failures}")
        return 1
    print("e2e: all passed")
    return 0

if __name__ == "__main__":
    sys.exit(main())
