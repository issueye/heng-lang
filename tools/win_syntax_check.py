#!/usr/bin/env python3
"""Windows runtime syntax check without a cross toolchain.

Compiles seed/runtime/heng_rt.c with -D_WIN32 against minimal stub
Win32 declarations (SRWLOCK / CONDITION_VARIABLE / CreateThread /
io.h), so the Win32 branch of hg_os.h and the _WIN32 paths in
heng_rt.c are type-checked on any host. This is NOT a Windows build:
no real windows.h, no linking, no execution. A real MinGW/MSVC build
and Windows run remain unverified (docs/WINDOWS.md).
"""
import os, subprocess, sys, tempfile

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

def main():
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory() as td:
        with open(os.path.join(td, "windows.h"), "w") as f:
            f.write(WINDOWS_H)
        with open(os.path.join(td, "io.h"), "w") as f:
            f.write(IO_H)
        cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
               "-D_WIN32", "-I" + td,
               "-I" + os.path.join(ROOT, "seed", "runtime"),
               "-fsyntax-only",
               os.path.join(ROOT, "seed", "runtime", "heng_rt.c")]
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode != 0:
            sys.stdout.write(p.stdout)
            sys.stderr.write(p.stderr)
            print("win-syntax-check: FAILED")
            return 1
    print("win-syntax-check: ok (stub Win32 decls, syntax/type only; "
          "no real Windows build or run)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
