#!/usr/bin/env python3
"""Local release packaging (docs/RELEASE.md). Builds dist/ artifacts
only: no upload, no tag, no Release. Deterministic tarball (sorted
entries, fixed mtime/uid/gid, gzip mtime 0) plus a .sha256 sidecar
and an in-package MANIFEST.json (version/platform/git commit/file
hashes).

Licensed under Apache-2.0 (LICENSE, DECISIONS §15): the package
includes LICENSE and MANIFEST.json records "Apache-2.0". No C
compiler is bundled (no tcc): the release backend probes the system
compiler at run time ($CC, then cc/gcc/clang).
"""
import gzip
import hashlib
import io
import json
import os
import platform
import subprocess
import sys
import tarfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def git_commit():
    try:
        p = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT,
                           capture_output=True, text=True, timeout=10)
        return p.stdout.strip() if p.returncode == 0 else "unknown"
    except Exception:
        return "unknown"


def collect():
    """(arcname, source_path_or_bytes, mode) entries, package-relative."""
    entries = []

    def add_file(arc, src, mode=0o644):
        entries.append((arc, src, mode))

    def add_tree(arc_prefix, src_dir):
        for dirpath, dirnames, filenames in os.walk(src_dir):
            dirnames.sort()
            for fn in sorted(filenames):
                src = os.path.join(dirpath, fn)
                rel = os.path.relpath(src, src_dir)
                add_file(os.path.join(arc_prefix, rel), src)

    def add_bytes(arc, data, mode=0o644):
        entries.append((arc, data, mode))

    heng_bin = os.path.join(ROOT, "build", "heng")
    if not os.path.exists(heng_bin):
        print("package: build/heng missing, run `make` first", file=sys.stderr)
        return None
    add_file("bin/heng", heng_bin, 0o755)
    fast_rt = os.path.join(ROOT, "build", "fast-rt", "x86_64")
    if os.path.isdir(fast_rt):
        add_tree("bin/fast-rt/x86_64", fast_rt)
    add_tree("lib/std", os.path.join(ROOT, "lib", "std"))
    add_tree("seed/runtime", os.path.join(ROOT, "seed", "runtime"))
    add_tree("docs", os.path.join(ROOT, "docs"))
    for name in ("VERSION", "README.md", "CHANGELOG.md", "LICENSE"):
        add_file(name, os.path.join(ROOT, name))
    # Launch wrappers: resolve package root from the script location
    # so std/runtime discovery works from any cwd. The fast backend
    # finds bin/fast-rt relative to the executable on its own.
    add_bytes("heng", (
        "#!/bin/sh\n"
        "# Heng launcher (package wrapper, docs/RELEASE.md)\n"
        "root=$(CDPATH= cd -- \"$(dirname -- \"$0\")\" && pwd)\n"
        "HENG_LIB_DIR=${HENG_LIB_DIR:-$root/lib/std}\n"
        "HENG_RUNTIME_DIR=${HENG_RUNTIME_DIR:-$root/seed/runtime}\n"
        "export HENG_LIB_DIR HENG_RUNTIME_DIR\n"
        "exec \"$root/bin/heng\" \"$@\"\n").encode(), 0o755)
    add_bytes("heng.bat", (
        "@echo off\r\n"
        "rem Heng launcher (package wrapper, docs/RELEASE.md)\r\n"
        "rem NOTE: Windows host support is unverified (docs/WINDOWS.md).\r\n"
        "set \"ROOT=%~dp0\"\r\n"
        "if not defined HENG_LIB_DIR set \"HENG_LIB_DIR=%ROOT%lib\\std\"\r\n"
        "if not defined HENG_RUNTIME_DIR set \"HENG_RUNTIME_DIR=%ROOT%seed\\runtime\"\r\n"
        "\"%ROOT%bin\\heng.exe\" %*\r\n").encode())
    return entries


def main():
    skip_build = "--skip-build" in sys.argv
    version = open(os.path.join(ROOT, "VERSION"), encoding="utf-8").read().strip()
    if not skip_build:
        p = subprocess.run(["make", "-j4"], cwd=ROOT)
        if p.returncode != 0:
            print("package: make failed", file=sys.stderr)
            return 1
    heng_bin = os.path.join(ROOT, "build", "heng")
    if os.path.exists(heng_bin):
        out = subprocess.run([heng_bin, "--version"], capture_output=True,
                             text=True).stdout.strip()
        if f"heng {version} " not in out and not out.startswith(f"heng {version}"):
            print(f"package: VERSION {version!r} does not match "
                  f"`heng --version` {out!r}; sync VERSION, seed/src/main.c "
                  f"and stage1/src/main.heng (docs/RELEASE.md §1)",
                  file=sys.stderr)
            return 1
    if not os.path.exists(os.path.join(ROOT, "LICENSE")):
        print("package: LICENSE missing from repository root; "
              "refusing to package (Apache-2.0, docs/RELEASE.md §3)",
              file=sys.stderr)
        return 1
    entries = collect()
    if entries is None:
        return 1
    os_name = platform.system().lower()
    arch = platform.machine().lower()
    pkg = f"heng-{version}-{os_name}-{arch}"
    mtime = int(os.environ.get("SOURCE_DATE_EPOCH", "0"))

    # Read all payloads first so MANIFEST.json can hash them.
    payloads = []  # (arcname, bytes, mode)
    for arc, src, mode in entries:
        data = src if isinstance(src, bytes) else open(src, "rb").read()
        payloads.append((arc, data, mode))
    manifest = {
        "name": "heng", "version": version, "spec": "0.1",
        "platform": f"{os_name}-{arch}", "git_commit": git_commit(),
        "license": "Apache-2.0",
        "bundled_c_compiler": None,
        "system_c_compiler_probe": ["$CC", "cc", "gcc", "clang"],
        "files": [{"path": arc, "sha256": sha256(data), "size": len(data)}
                  for arc, data, _ in sorted(payloads)],
    }
    payloads.append(("MANIFEST.json",
                     (json.dumps(manifest, ensure_ascii=False, indent=1)
                      + "\n").encode(), 0o644))
    payloads.sort(key=lambda e: e[0])

    dist = os.path.join(ROOT, "dist")
    os.makedirs(dist, exist_ok=True)
    tar_path = os.path.join(dist, pkg + ".tar.gz")
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
        for arc, data, mode in payloads:
            info = tarfile.TarInfo(f"{pkg}/{arc}")
            info.size = len(data)
            info.mtime = mtime
            info.mode = mode
            info.uid = info.gid = 0
            info.uname = info.gname = ""
            tar.addfile(info, io.BytesIO(data))
    with open(tar_path, "wb") as f:
        with gzip.GzipFile(filename="", mode="wb", fileobj=f, mtime=0) as gz:
            gz.write(buf.getvalue())
    digest = sha256(open(tar_path, "rb").read())
    with open(tar_path + ".sha256", "w", encoding="utf-8") as f:
        f.write(f"{digest}  {os.path.basename(tar_path)}\n")
    print(f"package: {tar_path} ({os.path.getsize(tar_path)} bytes, "
          f"{len(payloads)} files)")
    print(f"package: sha256 {digest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
