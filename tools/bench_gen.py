#!/usr/bin/env python3
"""Synthetic benchmark corpus generator (SPEC §13.2).

Generates a single-module Heng program of approximately --lines
non-empty, non-comment lines.  Unit mix is controlled by density
parameters (fractions of generated units, remainder is plain code):

  --generic-density   generic fn with trait bound + concrete callers
  --trait-density     struct + trait decl + trait/Ord impls + caller
  --autofix-density   ownership autofix triggers (A1 use-after-take,
                      A7 iterate-while-modifying)

--mode examples instead amplifies docs/examples/*.heng: each copy has
its top-level declarations renamed with a per-copy suffix, imports and
`main` are dropped, and one shared import/main pair is emitted.  This
keeps the shape of hand-written example code at benchmark scale.

Output is deterministic for a given --seed.  The generated program
checks cleanly and, when built and run, prints a checksum line.
"""
import argparse
import random
import re
import sys
from pathlib import Path


def plain_unit(i):
    return [
        f"fn plain_{i}(x: i64) -> i64 {{",
        f"    let a = x + {i % 97};",
        "    let b = a * 2 - 1;",
        "    let c = b + a;",
        "    if c > 10 { c } else { b }",
        "}",
        "",
    ]


def generic_unit(i):
    return [
        f"fn pick_{i}<T: Ord>(a: T, b: T) -> T {{",
        "    if a.cmp(b) == Ordering.Less { b } else { a }",
        "}",
        f"fn ident_{i}<T>(take v: T) -> T {{ v }}",
        f"fn use_generic_{i}(x: i64) -> i64 {{",
        f"    let m = pick_{i}(x, x + 1);",
        f"    ident_{i}(m) + pick_{i}(m, x)",
        "}",
        "",
    ]


def trait_unit(i):
    return [
        f"struct Item_{i} {{ value: i64, tag: i64 }}",
        f"trait Weigh_{i} {{",
        "    fn weigh(self) -> i64;",
        "}",
        f"impl Weigh_{i} for Item_{i} {{",
        "    fn weigh(self) -> i64 { self.value + self.tag }",
        "}",
        f"impl Ord for Item_{i} {{",
        "    fn cmp(self, other: Self) -> Ordering {",
        "        self.value.cmp(other.value)",
        "    }",
        "}",
        f"fn use_trait_{i}(x: i64) -> i64 {{",
        f"    let it = Item_{i} {{ value: x, tag: {i % 13} }};",
        "    it.weigh()",
        "}",
        "",
    ]


def autofix_unit(i):
    return [
        f"fn consume_{i}(take s: String) -> usize {{ s.len() }}",
        f"fn autofix_{i}() -> usize !alloc {{",
        f'    let name = "heng-bench-{i % 1000}";',
        f"    let n = consume_{i}(name);",
        "    let m = name.len();",
        "    var xs = [1, 2, 3];",
        "    for x in xs {",
        "        if x == 2 { xs.push(4); }",
        "    }",
        "    n + m + xs.len()",
        "}",
        "",
    ]


UNITS = {
    "plain": plain_unit,
    "generic": generic_unit,
    "trait": trait_unit,
    "autofix": autofix_unit,
}


def code_lines(lines):
    return sum(1 for ln in lines if ln.strip() and not ln.strip().startswith("//"))


def gen_synthetic(target_lines, densities, seed):
    total_density = sum(densities.values())
    if total_density > 1.0:
        raise SystemExit(f"densities sum to {total_density:.2f} > 1.0")
    rng = random.Random(seed)
    lines = ["import std.io;", ""] + plain_unit(0)  # main's checksum target
    n_code = code_lines(lines)
    counters = {k: 0 for k in UNITS}
    counters["plain"] = 1
    # Decide the category of each unit up front in blocks so the mix is
    # interleaved through the file rather than clustered.
    while n_code < target_lines:
        block = []
        for name, density in densities.items():
            block += [name] * round(density * 100)
        block += ["plain"] * (100 - len(block))
        rng.shuffle(block)
        for name in block:
            if n_code >= target_lines:
                break
            unit = UNITS[name](counters[name])
            lines += unit
            n_code += code_lines(unit)
            counters[name] += 1
    lines += [
        "fn main() !io !alloc {",
        '    io.println("bench checksum {plain_0(1)}");',
        "}",
    ]
    return lines, counters


DECL_RE = re.compile(
    r"^(?:pub\s+)?(?:mut\s+|unsafe\s+)?(fn|struct|enum|trait)\s+([A-Za-z_][A-Za-z0-9_]*)",
    re.M,
)


def strip_main_and_imports(src):
    src = re.sub(r"^import\s+[\w.]+;\s*$", "", src, flags=re.M)
    m = re.search(r"^fn main\b", src, flags=re.M)
    if not m:
        return src
    brace = src.index("{", m.start())
    depth = 0
    i = brace
    in_str = in_char = in_line_comment = False
    while i < len(src):
        c = src[i]
        nxt = src[i + 1] if i + 1 < len(src) else ""
        if in_line_comment:
            if c == "\n":
                in_line_comment = False
        elif in_str:
            if c == "\\":
                i += 1
            elif c == '"':
                in_str = False
        elif in_char:
            if c == "\\":
                i += 1
            elif c == "'":
                in_char = False
        elif c == "/" and nxt == "/":
            in_line_comment = True
        elif c == '"':
            in_str = True
        elif c == "'":
            in_char = True
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return src[: m.start()] + src[i + 1 :]
        i += 1
    return src[: m.start()]


def gen_examples(target_lines, examples_dir):
    files = sorted(Path(examples_dir).glob("*.heng"))
    if not files:
        raise SystemExit(f"no .heng examples under {examples_dir}")
    bodies = []
    imports = []
    for f in files:
        text = f.read_text(encoding="utf-8")
        for imp in re.findall(r"^import\s+([\w.]+);", text, flags=re.M):
            if imp not in imports:
                imports.append(imp)
        bodies.append(strip_main_and_imports(text))
    lines = [f"import {imp};" for imp in imports] + [""]
    n_code = code_lines(lines)
    copies = 0
    while n_code < target_lines:
        for body in bodies:
            names = [name for _kind, name in DECL_RE.findall(body) if name != "main"]
            renamed = body
            # Longest first so a name that prefixes another is safe.
            for name in sorted(set(names), key=len, reverse=True):
                renamed = re.sub(rf"\b{re.escape(name)}\b", f"{name}_{copies}", renamed)
            body_lines = renamed.splitlines()
            lines += body_lines
            lines.append("")
            n_code += code_lines(body_lines)
        copies += 1
    lines += [
        "fn main() !io {",
        '    io.println("bench examples amplified");',
        "}",
    ]
    return lines, {"copies_of_example_set": copies, "example_files": len(files)}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mode", choices=["synthetic", "examples"], default="synthetic")
    ap.add_argument("--lines", type=int, default=100_000,
                    help="target non-empty non-comment lines (default 100000)")
    ap.add_argument("--generic-density", type=float, default=0.2)
    ap.add_argument("--trait-density", type=float, default=0.1)
    ap.add_argument("--autofix-density", type=float, default=0.2)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--examples-dir", default="docs/examples")
    ap.add_argument("-o", "--out", default="-", help="output path (default stdout)")
    args = ap.parse_args(argv)

    if args.mode == "examples":
        lines, stats = gen_examples(args.lines, args.examples_dir)
    else:
        densities = {
            "generic": args.generic_density,
            "trait": args.trait_density,
            "autofix": args.autofix_density,
        }
        lines, stats = gen_synthetic(args.lines, densities, args.seed)
    text = "\n".join(lines) + "\n"
    if args.out == "-":
        sys.stdout.write(text)
    else:
        Path(args.out).write_text(text, encoding="utf-8")
    print(f"bench_gen: {code_lines(lines)} code lines, units={stats}",
          file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
