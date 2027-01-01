/* hg_os.h - OS shim for the Heng runtime (M1 收口批 2).
 *
 * One internal surface for threads/synchronization, two implementations:
 *   POSIX   : pthread mutex/cond/rwlock/thread
 *   Windows : SRWLOCK (mutex + rwlock), CONDITION_VARIABLE, CreateThread
 * The runtime ABI (heng_rt.h) is unchanged; only heng_rt.c includes this.
 * Semantics matched to the POSIX defaults the runtime relies on:
 * non-recursive mutex, cond wait atomically releases the mutex,
 * rwlock shared/exclusive, thread join/detach exactly once (caller
 * tracks state, see HgTask.joined).
 *
 * Windows status: code-isolated and syntax-checked against stub Win32
 * declarations (tools/win_syntax_check.py); NOT yet run on Windows or
 * linked with MSVC/MinGW. See docs/WINDOWS.md. */
#ifndef HG_OS_H
#define HG_OS_H

#include <stdbool.h>
#include <stdlib.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef SRWLOCK HgMutex;
typedef CONDITION_VARIABLE HgCond;
typedef SRWLOCK HgRwLock;
typedef HANDLE HgThread;
#define HG_MUTEX_INIT SRWLOCK_INIT

static inline void hg_os_mutex_init(HgMutex *m) { InitializeSRWLock(m); }
static inline void hg_os_mutex_destroy(HgMutex *m) { (void)m; }
static inline void hg_os_mutex_lock(HgMutex *m) { AcquireSRWLockExclusive(m); }
static inline bool hg_os_mutex_trylock(HgMutex *m) {
    return TryAcquireSRWLockExclusive(m) != 0;
}
static inline void hg_os_mutex_unlock(HgMutex *m) { ReleaseSRWLockExclusive(m); }

static inline void hg_os_cond_init(HgCond *c) { InitializeConditionVariable(c); }
static inline void hg_os_cond_destroy(HgCond *c) { (void)c; }
static inline void hg_os_cond_wait(HgCond *c, HgMutex *m) {
    SleepConditionVariableSRW(c, m, INFINITE, 0);
}
static inline void hg_os_cond_signal(HgCond *c) { WakeConditionVariable(c); }
static inline void hg_os_cond_broadcast(HgCond *c) { WakeAllConditionVariable(c); }

static inline void hg_os_rw_init(HgRwLock *r) { InitializeSRWLock(r); }
static inline void hg_os_rw_destroy(HgRwLock *r) { (void)r; }
static inline void hg_os_rw_rdlock(HgRwLock *r) { AcquireSRWLockShared(r); }
static inline void hg_os_rw_wrlock(HgRwLock *r) { AcquireSRWLockExclusive(r); }
static inline void hg_os_rw_unlock_read(HgRwLock *r) { ReleaseSRWLockShared(r); }
static inline void hg_os_rw_unlock_write(HgRwLock *r) { ReleaseSRWLockExclusive(r); }

typedef struct HgThreadStart {
    void *(*fn)(void *);
    void *arg;
} HgThreadStart;
static DWORD WINAPI hg_os_thread_trampoline(LPVOID p) {
    HgThreadStart s = *(HgThreadStart *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
static inline bool hg_os_thread_create(HgThread *t, void *(*fn)(void *), void *arg) {
    HgThreadStart *s = (HgThreadStart *)malloc(sizeof *s);
    if (!s) return false;
    s->fn = fn;
    s->arg = arg;
    HANDLE h = CreateThread(NULL, 0, hg_os_thread_trampoline, s, 0, NULL);
    if (!h) { free(s); return false; }
    *t = h;
    return true;
}
static inline void hg_os_thread_join(HgThread t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
static inline void hg_os_thread_detach(HgThread t) { CloseHandle(t); }

#else /* POSIX */
#include <pthread.h>

typedef pthread_mutex_t HgMutex;
typedef pthread_cond_t HgCond;
typedef pthread_rwlock_t HgRwLock;
typedef pthread_t HgThread;
#define HG_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER

static inline void hg_os_mutex_init(HgMutex *m) { pthread_mutex_init(m, NULL); }
static inline void hg_os_mutex_destroy(HgMutex *m) { pthread_mutex_destroy(m); }
static inline void hg_os_mutex_lock(HgMutex *m) { pthread_mutex_lock(m); }
static inline bool hg_os_mutex_trylock(HgMutex *m) {
    return pthread_mutex_trylock(m) == 0;
}
static inline void hg_os_mutex_unlock(HgMutex *m) { pthread_mutex_unlock(m); }

static inline void hg_os_cond_init(HgCond *c) { pthread_cond_init(c, NULL); }
static inline void hg_os_cond_destroy(HgCond *c) { pthread_cond_destroy(c); }
static inline void hg_os_cond_wait(HgCond *c, HgMutex *m) {
    pthread_cond_wait(c, m);
}
static inline void hg_os_cond_signal(HgCond *c) { pthread_cond_signal(c); }
static inline void hg_os_cond_broadcast(HgCond *c) {
    pthread_cond_broadcast(c);
}

static inline void hg_os_rw_init(HgRwLock *r) { pthread_rwlock_init(r, NULL); }
static inline void hg_os_rw_destroy(HgRwLock *r) { pthread_rwlock_destroy(r); }
static inline void hg_os_rw_rdlock(HgRwLock *r) { pthread_rwlock_rdlock(r); }
static inline void hg_os_rw_wrlock(HgRwLock *r) { pthread_rwlock_wrlock(r); }
static inline void hg_os_rw_unlock_read(HgRwLock *r) { pthread_rwlock_unlock(r); }
static inline void hg_os_rw_unlock_write(HgRwLock *r) { pthread_rwlock_unlock(r); }

static inline bool hg_os_thread_create(HgThread *t, void *(*fn)(void *), void *arg) {
    return pthread_create(t, NULL, fn, arg) == 0;
}
static inline void hg_os_thread_join(HgThread t) { pthread_join(t, NULL); }
static inline void hg_os_thread_detach(HgThread t) { pthread_detach(t); }
#endif

#endif /* HG_OS_H */
