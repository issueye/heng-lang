#!/usr/bin/env python3
"""Windows runtime syntax check, two modes by compiler target.

Non-Windows target: compiles seed/runtime/heng_rt.c with -D_WIN32
against minimal stub Win32 declarations (SRWLOCK /
CONDITION_VARIABLE / CreateThread / io.h), so the Win32 branch of
hg_os.h and the _WIN32 paths in heng_rt.c are type-checked on any
host. Windows target (native MinGW or cross): the stubs must NOT be
used -- -I<stubdir> would shadow the real windows.h/io.h and clash
with CRT declarations (e.g. _fileno dllimport redeclaration under
-Werror); instead the same -Wall -Wextra -Werror syntax check runs
against the real headers, with _WIN32 predefined by the compiler.
Either way this is NOT a Windows build: no linking, no execution.
A Windows run remains unverified (docs/WINDOWS.md).
"""
import os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

WINDOWS_H = r"""
#ifndef STUB_WINDOWS_H
#define STUB_WINDOWS_H
#include <stddef.h>
typedef void *HANDLE;
typedef void *LPVOID;
typedef unsigned long DWORD;
typedef int BOOL;
#define WINAPI
#define INFINITE 0xFFFFFFFFUL
typedef struct { void *ptr; } SRWLOCK;
#define SRWLOCK_INIT {0}
typedef struct { void *ptr; } CONDITION_VARIABLE;
#define CONDITION_VARIABLE_INIT {0}
void InitializeSRWLock(SRWLOCK *);
void AcquireSRWLockExclusive(SRWLOCK *);
void AcquireSRWLockShared(SRWLOCK *);
BOOL TryAcquireSRWLockExclusive(SRWLOCK *);
void ReleaseSRWLockExclusive(SRWLOCK *);
void ReleaseSRWLockShared(SRWLOCK *);
void InitializeConditionVariable(CONDITION_VARIABLE *);
BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *, SRWLOCK *, DWORD, unsigned long);
void WakeConditionVariable(CONDITION_VARIABLE *);
void WakeAllConditionVariable(CONDITION_VARIABLE *);
typedef DWORD (WINAPI *LPTHREAD_START_ROUTINE)(LPVOID);
HANDLE CreateThread(void *, size_t, LPTHREAD_START_ROUTINE, LPVOID, DWORD, DWORD *);
DWORD WaitForSingleObject(HANDLE, DWORD);
BOOL CloseHandle(HANDLE);
typedef union { long long QuadPart; } LARGE_INTEGER;
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
void Sleep(DWORD);
#endif
"""

IO_H = r"""
#ifndef STUB_IO_H
#define STUB_IO_H
#include <stdio.h>
int _access(const char *, int);
int _commit(int);
int _fileno(FILE *);
#endif
"""

def compiler_targets_windows(cc):
    """True iff cc's target predefines _WIN32 (native MinGW or cross).
    None if the probe itself fails (fail closed: never fall back to
    stubs, which on a Windows target only reproduce the shadowing
    failure and mask a broken CC)."""
    p = subprocess.run([cc, "-std=c11", "-E", "-dM", "-x", "c", "-"],
                       input="", capture_output=True, text=True)
    if p.returncode != 0:
        sys.stderr.write(p.stderr)
        return None
    return re.search(r"^#define _WIN32\b", p.stdout, re.M) is not None

def main():
    cc = os.environ.get("CC", "cc")
    rt = os.path.join(ROOT, "seed", "runtime")
    src = os.path.join(rt, "heng_rt.c")
    base = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I" + rt]
    win = compiler_targets_windows(cc)
    if win is None:
        print("win-syntax-check: FAILED (cannot probe CC; "
              "on Windows set CC=gcc)")
        return 1
    if win:
        # Real headers: no stub dir, no -D_WIN32 (predefined; omitting
        # it proves the native branch is what gets checked).
        cmd, mode = base + ["-fsyntax-only", src], "real Win32 headers"
        p = subprocess.run(cmd, capture_output=True, text=True)
    else:
        with tempfile.TemporaryDirectory() as td:
            with open(os.path.join(td, "windows.h"), "w") as f:
                f.write(WINDOWS_H)
            with open(os.path.join(td, "io.h"), "w") as f:
                f.write(IO_H)
            cmd = base + ["-D_WIN32", "-I" + td, "-fsyntax-only", src]
            p = subprocess.run(cmd, capture_output=True, text=True)
        mode = "stub Win32 decls"
    if p.returncode != 0:
        sys.stdout.write(p.stdout)
        sys.stderr.write(p.stderr)
        print("win-syntax-check: FAILED")
        return 1
    print(f"win-syntax-check: ok ({mode}, syntax/type only; "
          "no link or run)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
