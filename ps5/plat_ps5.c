/* PS5 (Prospero / FreeBSD-based ORBIS) host platform layer for Affogato / Hotel-Luigi.
 * Implements plat.h and posix/win32_absent.h natively on PS5_PayloadSDK + RADV + static glslang/opus. */
#ifdef __PS5__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
long ps5_pathconf(const char *path, int name) {
    (void)path; (void)name;
    return 4096;
}
#endif
#include "plat.h"
#include "posix/win32_absent.h"
#include "plat_hash.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <pthread.h>
#include <pthread_np.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#include <ps5platform/shm.h>
#include <vulkan/vulkan.h>

/* ---- PS5 kernel / system service imports ---- */
int32_t sceKernelMprotect(const void *address, size_t length, int protection);
int32_t sceKernelVirtualQuery(const void *addr, int flags, void *info, size_t size);
int sceKernelUsleep(unsigned microseconds);
uint64_t sceKernelReadTsc(void);
uint64_t sceKernelGetTscFrequency(void);
int sceSystemServiceLoadExec(const char *path, const char *const *argv);
void arc4random_buf(void *buf, size_t nbytes);

#define KPROT_READ  0x01
#define KPROT_WRITE 0x02
#define KPROT_EXEC  0x04

#define PS5_PG   4096ull
#define PS5_CPG  16384ull   /* PS5 hardware protection page: 16 KiB */
#define PS5_UNIT 65536ull   /* PS5 direct memory backing unit: 64 KiB */

/* Set by ps5_main.c before ag_host_main */
char g_ps5_exe_path[1024] = "/data/hotel-luigi/build/hotel-luigi";
void (*plat_exit_hook)(int code);

int __argc;
char **__argv;

extern const char __ehdr_start __attribute__((visibility("hidden")));
#define SELF_MODULE ((HMODULE)&__ehdr_start)

static DWORD self_tid(void) {
    return (DWORD)pthread_getthreadid_np();
}

static uint64_t g_tsc_base, g_ns_base, g_tsc_hz;

void ps5_tsc_init(void) {
    if (g_tsc_hz) return;
    uint64_t hz = sceKernelGetTscFrequency();
    if (!hz) return;
    struct timespec ts;
    uint64_t t0 = sceKernelReadTsc();
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t1 = sceKernelReadTsc();
    g_tsc_base = t0 + (t1 >= t0 ? (t1 - t0) / 2 : 0);
    g_ns_base = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    __atomic_store_n(&g_tsc_hz, hz, __ATOMIC_RELEASE);
}

uint64_t ps5_now_ns_fast(void) {
    uint64_t hz = __atomic_load_n(&g_tsc_hz, __ATOMIC_ACQUIRE);
    if (__builtin_expect(hz != 0, 1)) {
        uint64_t t = sceKernelReadTsc();
        uint64_t d = t > g_tsc_base ? t - g_tsc_base : 0;
        return g_ns_base + (uint64_t)(((__uint128_t)d * 1000000000ULL) / hz);
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int64_t mono_ns(void) {
    return (int64_t)ps5_now_ns_fast();
}
static struct timespec ns_to_ts(int64_t ns) {
    struct timespec ts = { (time_t)(ns / 1000000000LL), (long)(ns % 1000000000LL) };
    return ts;
}
static struct timespec realtime_after(DWORD ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t ns = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec + (int64_t)ms * 1000000LL;
    return ns_to_ts(ns);
}

/* ================================================================ waitable handles */
enum { H_THREAD = 1, H_EVENT, H_SEM, H_TIMER, H_FILE, H_FIND, H_MAP };
typedef struct PH {
    int kind, refs;
    pthread_mutex_t m;
    pthread_cond_t cv;
    int signaled, manual, suspended, waiters;
    LONG count, max;
    int64_t due;
    LPTHREAD_START_ROUTINE fn;
    void *arg;
    DWORD code;
    volatile uint32_t tid;
    int fd;
    DIR *dir;
    char *dir_path, *pattern;
} PH;
#define PSEUDO_THREAD ((HANDLE)(intptr_t)-2)

static PH *ph_new(int kind, int refs) {
    PH *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->kind = kind;
    h->refs = refs;
    pthread_mutex_init(&h->m, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&h->cv, &ca);
    pthread_condattr_destroy(&ca);
    return h;
}
static void ph_wait_until(PH *h, int64_t until) {
    struct timespec ts = ns_to_ts(until);
    pthread_cond_timedwait(&h->cv, &h->m, &ts);
}
static void ph_release(PH *h) {
    if (__atomic_sub_fetch(&h->refs, 1, __ATOMIC_ACQ_REL)) return;
    pthread_mutex_destroy(&h->m);
    pthread_cond_destroy(&h->cv);
    free(h);
}

static void *thread_entry(void *p) {
    PH *h = p;
    h->tid = self_tid();
    pthread_mutex_lock(&h->m);
    while (h->suspended) pthread_cond_wait(&h->cv, &h->m);
    pthread_mutex_unlock(&h->m);
    DWORD code = h->fn(h->arg);
    pthread_mutex_lock(&h->m);
    h->code = code;
    h->signaled = 1;
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->m);
    ph_release(h);
    return NULL;
}

HANDLE CreateThread(SECURITY_ATTRIBUTES *sa, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD flags, DWORD *id) {
    (void)sa;
    PH *h = ph_new(H_THREAD, 2);
    if (!h) return NULL;
    h->fn = fn;
    h->arg = arg;
    h->suspended = (flags & CREATE_SUSPENDED) != 0;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    /* Cap stack size on PS5: boot.c asks for 1 GiB reservation, but PS5 commits thread stacks in direct memory. */
    if (!stack) stack = (SIZE_T)4 << 20;
    if (stack > ((SIZE_T)16 << 20)) stack = (SIZE_T)16 << 20;
    if (stack < ((SIZE_T)2 << 20)) stack = (SIZE_T)2 << 20;
    stack = (stack + 0xffff) & ~(SIZE_T)0xffff;
    pthread_attr_setstacksize(&at, stack);
    pthread_t th;
    int e = pthread_create(&th, &at, thread_entry, h);
    pthread_attr_destroy(&at);
    if (e) {
        printf("plat_ps5: pthread_create(stack=%zu) failed: %d\n", (size_t)stack, e);
        fflush(stdout);
        ph_release(h);
        ph_release(h);
        errno = e;
        return NULL;
    }
    if (id) {
        while (!h->tid) sched_yield();
        *id = (DWORD)h->tid;
    }
    return h;
}
HANDLE GetCurrentThread(void) { return PSEUDO_THREAD; }
DWORD GetCurrentThreadId(void) { return self_tid(); }
DWORD GetThreadId(HANDLE h) {
    if (h == PSEUDO_THREAD) return GetCurrentThreadId();
    PH *p = h;
    if (!p || p->kind != H_THREAD) return 0;
    while (!p->tid && !p->suspended) sched_yield();
    return (DWORD)p->tid;
}
DWORD ResumeThread(HANDLE h) {
    PH *p = h;
    if (!p || h == PSEUDO_THREAD || p->kind != H_THREAD) return (DWORD)-1;
    pthread_mutex_lock(&p->m);
    DWORD was = (DWORD)p->suspended;
    p->suspended = 0;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    return was;
}
DWORD SuspendThread(HANDLE h) { (void)h; errno = ENOTSUP; return (DWORD)-1; }
BOOL SetThreadPriority(HANDLE h, int prio) { (void)h; (void)prio; return TRUE; }
int GetThreadPriority(HANDLE h) { (void)h; return THREAD_PRIORITY_NORMAL; }
BOOL GetExitCodeThread(HANDLE h, DWORD *code) {
    PH *p = h;
    pthread_mutex_lock(&p->m);
    *code = p->signaled ? p->code : 259;
    pthread_mutex_unlock(&p->m);
    return TRUE;
}

HANDLE CreateEventA(SECURITY_ATTRIBUTES *sa, BOOL manual, BOOL initial, LPCSTR name) {
    (void)sa; (void)name;
    PH *h = ph_new(H_EVENT, 1);
    if (h) { h->manual = manual; h->signaled = initial; }
    return h;
}
BOOL SetEvent(HANDLE h) {
    PH *p = h;
    pthread_mutex_lock(&p->m);
    p->signaled = 1;
    if (p->waiters) pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    return TRUE;
}
BOOL ResetEvent(HANDLE h) {
    PH *p = h;
    pthread_mutex_lock(&p->m);
    p->signaled = 0;
    pthread_mutex_unlock(&p->m);
    return TRUE;
}
HANDLE CreateSemaphoreA(SECURITY_ATTRIBUTES *sa, LONG initial, LONG max, LPCSTR name) {
    (void)sa; (void)name;
    PH *h = ph_new(H_SEM, 1);
    if (h) { h->count = initial; h->max = max; }
    return h;
}
BOOL ReleaseSemaphore(HANDLE h, LONG n, LONG *prev) {
    PH *p = h;
    pthread_mutex_lock(&p->m);
    if (prev) *prev = p->count;
    int ok = n > 0 && p->count <= p->max - n;
    if (ok) {
        p->count += n;
        if (p->waiters) pthread_cond_broadcast(&p->cv);
    }
    pthread_mutex_unlock(&p->m);
    return ok;
}
HANDLE CreateWaitableTimerExW(SECURITY_ATTRIBUTES *sa, LPCWSTR name, DWORD flags, DWORD access) {
    (void)sa; (void)name; (void)access;
    PH *h = ph_new(H_TIMER, 1);
    if (h) h->manual = (flags & 1) != 0;
    return h;
}
BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, void *fn, LPVOID arg, BOOL resume) {
    (void)fn; (void)arg; (void)resume;
    PH *p = h;
    if (period) return FALSE;
    int64_t ns;
    if (due->QuadPart <= 0) ns = mono_ns() - due->QuadPart * 100LL;
    else {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        int64_t now = (int64_t)(((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
        ns = mono_ns() + (due->QuadPart - now) * 100LL;
    }
    pthread_mutex_lock(&p->m);
    p->due = ns;
    p->signaled = 0;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    return TRUE;
}

static int ph_ready(PH *p) {
    if (p->kind == H_SEM) return p->count > 0;
    if (p->kind == H_TIMER && p->due && mono_ns() >= p->due) { p->signaled = 1; p->due = 0; }
    return p->signaled;
}
static void ph_consume(PH *p) {
    if (p->kind == H_SEM) p->count--;
    else if ((p->kind == H_EVENT || p->kind == H_TIMER) && !p->manual) p->signaled = 0;
}
DWORD WaitForSingleObject(HANDLE h, DWORD ms) {
    if (!h || h == INVALID_HANDLE_VALUE || h == PSEUDO_THREAD) return WAIT_FAILED;
    PH *p = h;
    int64_t deadline = ms == INFINITE ? INT64_MAX : mono_ns() + (int64_t)ms * 1000000LL;
    pthread_mutex_lock(&p->m);
    while (!ph_ready(p)) {
        int64_t until = deadline;
        if (p->kind == H_TIMER && p->due && p->due < until) until = p->due;
        if (until == INT64_MAX) {
            p->waiters++;
            pthread_cond_wait(&p->cv, &p->m);
            p->waiters--;
        } else {
            if (mono_ns() >= deadline) { pthread_mutex_unlock(&p->m); return WAIT_TIMEOUT; }
            p->waiters++;
            ph_wait_until(p, until);
            p->waiters--;
        }
    }
    ph_consume(p);
    pthread_mutex_unlock(&p->m);
    return WAIT_OBJECT_0;
}
DWORD WaitForMultipleObjects(DWORD n, const HANDLE *h, BOOL all, DWORD ms) {
    int64_t deadline = ms == INFINITE ? INT64_MAX : mono_ns() + (int64_t)ms * 1000000LL;
    if (all) {
        for (DWORD i = 0; i < n; i++) {
            int64_t left = deadline == INT64_MAX ? -1 : (deadline - mono_ns()) / 1000000LL;
            if (WaitForSingleObject(h[i], left < 0 ? (deadline == INT64_MAX ? INFINITE : 0) : (DWORD)left) != WAIT_OBJECT_0)
                return WAIT_TIMEOUT;
        }
        return WAIT_OBJECT_0;
    }
    for (;;) {
        for (DWORD i = 0; i < n; i++)
            if (WaitForSingleObject(h[i], 0) == WAIT_OBJECT_0) return WAIT_OBJECT_0 + i;
        if (mono_ns() >= deadline) return WAIT_TIMEOUT;
        Sleep(1);
    }
}
BOOL CloseHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE || h == PSEUDO_THREAD) return FALSE;
    PH *p = h;
    if (p->kind == H_FILE || p->kind == H_MAP) close(p->fd);
    ph_release(h);
    return TRUE;
}

void GetSystemTimeAsFileTime(FILETIME *ft) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t t = (uint64_t)ts.tv_sec * 10000000ULL + (uint64_t)ts.tv_nsec / 100ULL + 116444736000000000ULL;
    ft->dwLowDateTime = (DWORD)t;
    ft->dwHighDateTime = (DWORD)(t >> 32);
}

/* ================================================================ critical sections, condvars, once */
void InitializeCriticalSection(CRITICAL_SECTION *cs) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(cs, &a);
    pthread_mutexattr_destroy(&a);
}
static BOOL cv_wait(CONDITION_VARIABLE *cv, pthread_mutex_t *m, DWORD ms) {
    if (ms == INFINITE) return pthread_cond_wait(cv, m) == 0;
    struct timespec ts = realtime_after(ms);
    if (pthread_cond_timedwait(cv, m, &ts) == ETIMEDOUT) { errno = ETIMEDOUT; return FALSE; }
    return TRUE;
}
BOOL SleepConditionVariableCS(CONDITION_VARIABLE *cv, CRITICAL_SECTION *cs, DWORD ms) { return cv_wait(cv, cs, ms); }
BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *cv, SRWLOCK *l, DWORD ms, ULONG flags) { (void)flags; return cv_wait(cv, l, ms); }
static pthread_mutex_t g_once_lock = PTHREAD_MUTEX_INITIALIZER;
BOOL InitOnceExecuteOnce(INIT_ONCE *once, BOOL (*fn)(INIT_ONCE *, PVOID, PVOID *), PVOID param, PVOID *ctx) {
    if (__atomic_load_n(&once->done, __ATOMIC_ACQUIRE)) return TRUE;
    pthread_mutex_lock(&g_once_lock);
    BOOL ok = TRUE;
    if (!once->done) {
        ok = fn(once, param, ctx);
        if (ok) __atomic_store_n(&once->done, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_once_lock);
    return ok;
}

/* ================================================================ x86-64 System V ABI fibers */
DWORD FlsAlloc(void (*dtor)(PVOID)) {
    pthread_key_t k;
    return pthread_key_create(&k, dtor) ? FLS_OUT_OF_INDEXES : (DWORD)k;
}

typedef struct {
    uint64_t rbx, rbp, r12, r13, r14, r15, rsp;
    uint32_t mxcsr;
    uint16_t fcw;
    uint16_t pad;
} FiberCtx;

void ag_ps5_fiber_swap(FiberCtx *from, const FiberCtx *to);
void ag_ps5_fiber_trampoline(void);

__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl ag_ps5_fiber_swap\n"
    ".type ag_ps5_fiber_swap,@function\n"
    "ag_ps5_fiber_swap:\n"
    "  movq %rbx, 0(%rdi)\n"
    "  movq %rbp, 8(%rdi)\n"
    "  movq %r12, 16(%rdi)\n"
    "  movq %r13, 24(%rdi)\n"
    "  movq %r14, 32(%rdi)\n"
    "  movq %r15, 40(%rdi)\n"
    "  movq %rsp, 48(%rdi)\n"
    "  stmxcsr 56(%rdi)\n"
    "  fnstcw  60(%rdi)\n"
    "  movq 0(%rsi), %rbx\n"
    "  movq 8(%rsi), %rbp\n"
    "  movq 16(%rsi), %r12\n"
    "  movq 24(%rsi), %r13\n"
    "  movq 32(%rsi), %r14\n"
    "  movq 40(%rsi), %r15\n"
    "  movq 48(%rsi), %rsp\n"
    "  ldmxcsr 56(%rsi)\n"
    "  fldcw   60(%rsi)\n"
    "  ret\n"
    ".size ag_ps5_fiber_swap, .-ag_ps5_fiber_swap\n"
    ".p2align 4\n"
    ".globl ag_ps5_fiber_trampoline\n"
    ".type ag_ps5_fiber_trampoline,@function\n"
    "ag_ps5_fiber_trampoline:\n"
    "  movq %r12, %rdi\n"
    "  call ag_ps5_fiber_run\n"
    "  ud2\n"
    ".size ag_ps5_fiber_trampoline, .-ag_ps5_fiber_trampoline\n"
);

typedef struct Fiber {
    FiberCtx uc;
    LPFIBER_START_ROUTINE fn;
    void *arg, *stack;
    size_t stack_size;
} Fiber;

static _Thread_local Fiber *t_fiber;

void ag_ps5_fiber_run(Fiber *f) {
    f->fn(f->arg);
    plat_exit_process(70);
}

LPVOID ConvertThreadToFiber(LPVOID arg) {
    Fiber *f = calloc(1, sizeof *f);
    if (f) { f->arg = arg; t_fiber = f; }
    return f;
}

LPVOID CreateFiberEx(SIZE_T commit, SIZE_T reserve, DWORD flags, LPFIBER_START_ROUTINE fn, LPVOID arg) {
    (void)commit; (void)flags;
    Fiber *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    size_t sz = reserve ? (size_t)reserve : ((size_t)1 << 20);
    if (sz < ((size_t)512 << 10)) sz = (size_t)512 << 10;
    if (sz > ((size_t)4 << 20)) sz = (size_t)4 << 20;
    sz = (sz + PS5_UNIT - 1) & ~(PS5_UNIT - 1);
    f->stack_size = sz;
    f->stack = plat_alloc(sz);
    if (!f->stack) { free(f); return NULL; }
    f->fn = fn;
    f->arg = arg;
    /* Set up stack so `ret` in ag_ps5_fiber_swap jumps to ag_ps5_fiber_trampoline with 16-byte aligned stack on entry */
    uintptr_t top = ((uintptr_t)f->stack + sz) & ~(uintptr_t)15;
    top -= 8; /* return address slot: after ret, rsp is 16-byte aligned before call */
    *(uint64_t *)top = (uint64_t)(uintptr_t)ag_ps5_fiber_trampoline;
    f->uc.rsp = (uint64_t)top;
    f->uc.r12 = (uint64_t)(uintptr_t)f;
    f->uc.mxcsr = 0x1F80u;
    f->uc.fcw = 0x037Fu;
    return f;
}

void SwitchToFiber(LPVOID fiber) {
    Fiber *from = t_fiber, *to = fiber;
    t_fiber = to;
    ag_ps5_fiber_swap(&from->uc, &to->uc);
}

void DeleteFiber(LPVOID fiber) {
    Fiber *f = fiber;
    if (f->stack) ps5_vrange_release(f->stack, f->stack_size);
    free(f);
}

/* ================================================================ virtual memory (ps5_vrange_*) */
typedef struct {
    uintptr_t base;
    size_t size;
    int ww;
} Region;

static Region *g_regions;
static size_t g_nregions, g_cap;
static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;

static size_t align_up(size_t n, size_t a) { return (n + a - 1) & ~(a - 1); }
static uintptr_t align_down(uintptr_t n, size_t a) { return n & ~(uintptr_t)(a - 1); }

static int shm_prot_of_win(DWORD p) {
    switch (p & 0xff) {
    case PAGE_READONLY: return PS5_SHM_READ;
    case PAGE_READWRITE: return PS5_SHM_READ | PS5_SHM_WRITE;
    case PAGE_EXECUTE_READ: return PS5_SHM_READ | PS5_SHM_EXEC;
    case PAGE_EXECUTE_READWRITE: return PS5_SHM_READ | PS5_SHM_WRITE | PS5_SHM_EXEC;
    default: return 0;
    }
}
static int kprot_of_posix(int prot) {
    int kp = 0;
    if (prot & PROT_READ) kp |= KPROT_READ;
    if (prot & PROT_WRITE) kp |= KPROT_WRITE;
    if (prot & PROT_EXEC) kp |= KPROT_EXEC;
    return kp;
}

static void reg_add(uintptr_t base, size_t size, int ww) {
    pthread_mutex_lock(&g_reg_lock);
    if (g_nregions == g_cap) {
        g_cap = g_cap ? g_cap * 2 : 256;
        g_regions = realloc(g_regions, g_cap * sizeof *g_regions);
    }
    g_regions[g_nregions++] = (Region){ base, size, ww };
    pthread_mutex_unlock(&g_reg_lock);
}

static int ww_of(uintptr_t a, size_t n) {
    int ww = 0;
    pthread_mutex_lock(&g_reg_lock);
    for (size_t i = 0; i < g_nregions && !ww; i++)
        if (a >= g_regions[i].base && a + n <= g_regions[i].base + g_regions[i].size) ww = g_regions[i].ww;
    pthread_mutex_unlock(&g_reg_lock);
    return ww;
}

/* 16 KiB-safe mprotect on PS5: granting write rounds outward, restricting write/access rounds inward (matches macOS) */
int plat_mprotect(void *p, size_t size, int prot) {
    uintptr_t a = (uintptr_t)p, e = a + size;
    if (prot & PROT_WRITE) {
        a = align_down(a, PS5_CPG);
        e = align_up(e, PS5_CPG);
    } else {
        a = align_up(a, PS5_CPG);
        e = align_down(e, PS5_CPG);
    }
    if (e <= a) return 0;
    return sceKernelMprotect((const void *)a, (size_t)(e - a), kprot_of_posix(prot)) == 0 ? 0 : -1;
}

void *plat_map_fixed(uint64_t addr, size_t size) {
    uintptr_t lo = align_down((uintptr_t)addr, PS5_UNIT);
    uintptr_t hi = align_up((uintptr_t)addr + size, PS5_UNIT);
    size_t span = (size_t)(hi - lo);
    int r = ps5_vrange_reserve_at((void *)lo, span);
    if (r != 0) {
        printf("plat_ps5: ps5_vrange_reserve_at(0x%llx, 0x%zx) failed: %#x\n",
               (unsigned long long)lo, span, (unsigned)r);
        fflush(stdout);
        return NULL;
    }
    r = ps5_vrange_commit((void *)lo, span, PS5_SHM_READ | PS5_SHM_WRITE);
    if (r != 0) {
        printf("plat_ps5: ps5_vrange_commit(0x%llx, 0x%zx) failed: %#x\n",
               (unsigned long long)lo, span, (unsigned)r);
        fflush(stdout);
        ps5_vrange_release((void *)lo, span);
        return NULL;
    }
    memset((void *)lo, 0, span);
    reg_add(lo, span, 0);
    return (void *)(uintptr_t)addr;
}

void *plat_alloc(size_t size) {
    size_t span = align_up(size ? size : PS5_UNIT, PS5_UNIT);
    void *base = NULL;
    if (ps5_vrange_reserve(span, NULL, PS5_UNIT, &base) != 0 || !base) return NULL;
    if (ps5_vrange_commit(base, span, PS5_SHM_READ | PS5_SHM_WRITE) != 0) {
        ps5_vrange_release(base, span);
        return NULL;
    }
    memset(base, 0, span);
    reg_add((uintptr_t)base, span, 0);
    return base;
}

void *plat_reserve(size_t size) {
    size_t span = align_up(size ? size : PS5_UNIT, PS5_UNIT);
    void *base = NULL;
    if (ps5_vrange_reserve(span, NULL, PS5_UNIT, &base) != 0 || !base) return NULL;
    reg_add((uintptr_t)base, span, 0);
    return base;
}

int plat_commit(void *p, size_t size) {
    uintptr_t a = align_down((uintptr_t)p, PS5_CPG);
    size_t n = align_up((uintptr_t)p + size, PS5_CPG) - a;
    if (ps5_vrange_commit((void *)a, n, PS5_SHM_READ | PS5_SHM_WRITE) != 0) return 0;
    return 1;
}

int plat_protect(void *p, size_t size, int prot) {
    int pp = prot == PLAT_RW ? (PROT_READ | PROT_WRITE) : prot == PLAT_RO ? PROT_READ : PROT_NONE;
    return plat_mprotect(p, size, pp) == 0;
}

/* ================================================================ 16 KiB software write-watch (PS5 hardware page = 16 KiB) */
#define PS5_CPG_SHIFT 14
#define WW_BLOCK_CPGS 16 /* 256 KiB block opened per write fault (16 x 16 KiB: low VMA fragmentation) */
typedef struct {
    uintptr_t base;
    size_t pages;        /* count of 16 KiB pages */
    uint64_t *ro, *dirty;
} WwSoft;
static WwSoft g_soft[128];
static size_t g_nsoft;
static volatile int g_soft_spin;
#define WTEST(m, i) (((m)[(i) >> 6] >> ((i) & 63)) & 1ull)
#define WSET(m, i)  ((m)[(i) >> 6] |= 1ull << ((i) & 63))
#define WCLR(m, i)  ((m)[(i) >> 6] &= ~(1ull << ((i) & 63)))

static void soft_lock(void) { while (__atomic_exchange_n(&g_soft_spin, 1, __ATOMIC_ACQUIRE)) YieldProcessor(); }
static void soft_unlock(void) { __atomic_store_n(&g_soft_spin, 0, __ATOMIC_RELEASE); }

static WwSoft *soft_of(uintptr_t a) {
    for (size_t k = 0; k < g_nsoft; k++)
        if (a >= g_soft[k].base && a - g_soft[k].base < (g_soft[k].pages << PS5_CPG_SHIFT)) return &g_soft[k];
    return NULL;
}

static int soft_add(uintptr_t base, size_t size, int committed) {
    const char *e = getenv("AG_WW_SOFT");
    if (e && !atoi(e)) return 0;
    size_t pages = size >> PS5_CPG_SHIFT;
    if (!pages) return 0;
    size_t words = (pages + 63) >> 6;
    uint64_t *m = calloc(words * 2, sizeof(uint64_t));
    if (!m) return 0;
    if (committed) {
        if (sceKernelMprotect((void *)base, size, KPROT_READ) != 0) { free(m); return 0; }
        memset(m, 0xff, words * sizeof(uint64_t));
        if (pages & 63) m[words - 1] = (1ull << (pages & 63)) - 1ull;
    }
    soft_lock();
    int ok = g_nsoft < sizeof g_soft / sizeof g_soft[0];
    if (ok) g_soft[g_nsoft++] = (WwSoft){ base, pages, m, m + words };
    soft_unlock();
    if (!ok) {
        free(m);
        if (committed) sceKernelMprotect((void *)base, size, KPROT_READ | KPROT_WRITE);
    }
    return ok;
}

static void soft_drop(uintptr_t base) {
    soft_lock();
    WwSoft *s = soft_of(base), old = {0};
    if (s) { old = *s; *s = g_soft[--g_nsoft]; }
    soft_unlock();
    if (old.ro) free(old.ro);
}

static void soft_open(WwSoft *s, size_t i, size_t end) {
    while (i < end) {
        if (!WTEST(s->ro, i)) { i++; continue; }
        size_t run = i;
        while (i < end && WTEST(s->ro, i)) { WCLR(s->ro, i); WSET(s->dirty, i); i++; }
        if (sceKernelMprotect((void *)(s->base + (run << PS5_CPG_SHIFT)), (i - run) << PS5_CPG_SHIFT, KPROT_READ | KPROT_WRITE) != 0) {
            /* VMA split limit hit: collapse entire region back to RW so the write cannot infinite-fault */
            sceKernelMprotect((void *)s->base, s->pages << PS5_CPG_SHIFT, KPROT_READ | KPROT_WRITE);
            size_t words = (s->pages + 63) >> 6;
            memset(s->ro, 0, words * sizeof(uint64_t));
            memset(s->dirty, 0xff, words * sizeof(uint64_t));
            return;
        }
    }
}

int plat_ww_fault(uintptr_t a) {
    int err = errno, again = 0;
    soft_lock();
    WwSoft *s = soft_of(a);
    if (s) {
        size_t pg = (a - s->base) >> PS5_CPG_SHIFT;
        size_t b = pg & ~(size_t)(WW_BLOCK_CPGS - 1);
        size_t e = b + WW_BLOCK_CPGS;
        if (e > s->pages) e = s->pages;
        if (WTEST(s->ro, pg)) { soft_open(s, b, e); again = 1; }
        else again = (int)WTEST(s->dirty, pg);
    }
    soft_unlock();
    errno = err;
    return again;
}

static void soft_wrote(uintptr_t a, size_t n) {
    if (!n || !__atomic_load_n(&g_nsoft, __ATOMIC_RELAXED)) return;
    soft_lock();
    for (size_t k = 0; k < g_nsoft; k++) {
        WwSoft *s = &g_soft[k];
        uintptr_t s_end = s->base + (s->pages << PS5_CPG_SHIFT);
        uintptr_t lo = a > s->base ? a : s->base;
        uintptr_t hi = a + n < s_end ? a + n : s_end;
        if (lo < hi) {
            size_t i = (lo - s->base) >> PS5_CPG_SHIFT;
            size_t e = ((hi - s->base) + PS5_CPG - 1) >> PS5_CPG_SHIFT;
            if (e > s->pages) e = s->pages;
            soft_open(s, i, e);
        }
    }
    soft_unlock();
}

static void soft_state(uintptr_t a, size_t n, int ro, int dirty) {
    soft_lock();
    WwSoft *s = soft_of(a);
    if (s) {
        size_t i = (a - s->base) >> PS5_CPG_SHIFT;
        size_t e = i + (n >> PS5_CPG_SHIFT);
        if (e > s->pages) e = s->pages;
        for (size_t p = i; p < e; p++) {
            if (ro) WSET(s->ro, p); else WCLR(s->ro, p);
            if (dirty) WSET(s->dirty, p); else WCLR(s->dirty, p);
        }
        if (ro && e > i) sceKernelMprotect((void *)(s->base + (i << PS5_CPG_SHIFT)), (e - i) << PS5_CPG_SHIFT, KPROT_READ);
    }
    soft_unlock();
}

static void soft_hold(WwSoft *s, size_t run, size_t end) {
    if (end > run && sceKernelMprotect((void *)(s->base + (run << PS5_CPG_SHIFT)), (end - run) << PS5_CPG_SHIFT, KPROT_READ) != 0)
        for (size_t i = run; i < end; i++) { WCLR(s->ro, i); WSET(s->dirty, i); }
}

int plat_ww_primary(uintptr_t *base, size_t *size) {
    uintptr_t best_b = 0; size_t best_s = 0;
    pthread_mutex_lock(&g_reg_lock);
    for (size_t i = 0; i < g_nregions; i++) {
        if (g_regions[i].ww == 3 && g_regions[i].size > best_s) {
            best_b = g_regions[i].base; best_s = g_regions[i].size;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    if (best_s) { if (base) *base = best_b; if (size) *size = best_s; return 1; }
    return 0;
}

int plat_ww_scan_ranges(const void *base, size_t size, int reset, PlatWwRange *out, size_t cap, size_t *n_out, int *full_out) {
    if (n_out) *n_out = 0;
    if (full_out) *full_out = 0;
    if (!size || !out || !cap) return 0;
    uintptr_t start = align_down((uintptr_t)base, PS5_CPG);
    uintptr_t end = align_up((uintptr_t)base + size, PS5_CPG);
    if (ww_of(start, end - start) != 3) return 0;
    size_t n = 0;
    int overflow = 0;
    soft_lock();
    WwSoft *s = soft_of(start);
    if (s) {
        size_t i = (start - s->base) >> PS5_CPG_SHIFT;
        size_t e = (end - s->base) >> PS5_CPG_SHIFT;
        if (e > s->pages) e = s->pages;
        while (i < e) {
            uint64_t w = s->dirty[i >> 6] >> (i & 63);
            if (!w) { i = (i | 63) + 1; continue; }
            i += (size_t)__builtin_ctzll(w);
            if (i >= e) break;
            size_t run = i;
            while (i < e && WTEST(s->dirty, i)) {
                if (reset) { WCLR(s->dirty, i); WSET(s->ro, i); }
                i++;
            }
            if (reset) soft_hold(s, run, i);
            if (n < cap) {
                out[n].start = (uint64_t)(s->base + (run << PS5_CPG_SHIFT));
                out[n].end = (uint64_t)(s->base + (i << PS5_CPG_SHIFT));
                n++;
            } else {
                overflow = 1;
            }
        }
    }
    soft_unlock();
    if (n_out) *n_out = n;
    if (full_out) *full_out = overflow;
    return 1;
}

static void soft_query_4k(int reset, uintptr_t start, uintptr_t end, PVOID *addrs, ULONG_PTR *count) {
    ULONG_PTR cap = *count, n = 0;
    soft_lock();
    WwSoft *s = soft_of(start);
    if (s) {
        size_t i = (start - s->base) >> PS5_CPG_SHIFT;
        size_t e = ((end - s->base) + PS5_CPG - 1) >> PS5_CPG_SHIFT;
        if (e > s->pages) e = s->pages;
        while (i < e && (!addrs || n < cap)) {
            uint64_t w = s->dirty[i >> 6] >> (i & 63);
            if (!w) { i = (i | 63) + 1; continue; }
            i += (size_t)__builtin_ctzll(w);
            if (i >= e) break;
            size_t run = i;
            while (i < e && WTEST(s->dirty, i) && (!addrs || n + 4 <= cap)) {
                uintptr_t pa = s->base + (i << PS5_CPG_SHIFT);
                if (addrs) {
                    for (int sub = 0; sub < 4 && n < cap; sub++) {
                        uintptr_t p4 = pa + (uintptr_t)sub * 4096;
                        if (p4 >= start && p4 < end) addrs[n++] = (void *)p4;
                    }
                } else {
                    n += 4;
                }
                if (reset) { WCLR(s->dirty, i); WSET(s->ro, i); }
                i++;
            }
            if (reset) soft_hold(s, run, i);
            if (addrs && n + 4 > cap) break;
        }
    }
    soft_unlock();
    *count = n;
}

LPVOID VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD prot) {
    if (!size) return NULL;
    if (!(type & MEM_RESERVE)) {
        uintptr_t a = align_down((uintptr_t)addr, PS5_CPG);
        size_t n = align_up((uintptr_t)addr + size, PS5_CPG) - a;
        int ww = ww_of(a, n);
        int sp = shm_prot_of_win(prot);
        if (!sp) sp = PS5_SHM_READ | PS5_SHM_WRITE;
        if (ps5_vrange_commit((void *)a, n, (ww == 3 && (sp & PS5_SHM_WRITE)) ? PS5_SHM_READ : sp) != 0) return NULL;
        if (ww == 3 && (sp & PS5_SHM_WRITE)) soft_state(a, n, 1, 0);
        return addr;
    }
    void *base = NULL;
    size_t span;
    if (addr) {
        uintptr_t lo = align_down((uintptr_t)addr, PS5_UNIT);
        uintptr_t hi = align_up((uintptr_t)addr + size, PS5_UNIT);
        span = (size_t)(hi - lo);
        if (ps5_vrange_reserve_at((void *)lo, span) != 0) return NULL;
        base = (void *)lo;
    } else {
        span = align_up(size, PS5_UNIT);
        if (ps5_vrange_reserve(span, NULL, PS5_UNIT, &base) != 0 || !base) return NULL;
    }
    if (type & MEM_COMMIT) {
        int sp = shm_prot_of_win(prot);
        if (!sp) sp = PS5_SHM_READ | PS5_SHM_WRITE;
        if (ps5_vrange_commit(base, span, sp) != 0) {
            ps5_vrange_release(base, span);
            return NULL;
        }
        memset(base, 0, span);
    }
    int ww = 0;
    if (type & MEM_WRITE_WATCH) {
        ww = soft_add((uintptr_t)base, span, (type & MEM_COMMIT) != 0) ? 3 : 2;
    }
    reg_add((uintptr_t)base, span, ww);
    return addr ? addr : base;
}

BOOL VirtualFree(LPVOID addr, SIZE_T size, DWORD type) {
    if (type & MEM_DECOMMIT) {
        uintptr_t a = align_down((uintptr_t)addr, PS5_CPG);
        size_t n = align_up((uintptr_t)addr + size, PS5_CPG) - a;
        if (ww_of(a, n) == 3) soft_state(a, n, 0, 0);
        return ps5_vrange_decommit((void *)a, n) == 0;
    }
    pthread_mutex_lock(&g_reg_lock);
    for (size_t i = 0; i < g_nregions; i++) {
        if (g_regions[i].base == (uintptr_t)addr) {
            Region r = g_regions[i];
            g_regions[i] = g_regions[--g_nregions];
            pthread_mutex_unlock(&g_reg_lock);
            if (r.ww == 3) soft_drop(r.base);
            return ps5_vrange_release((void *)r.base, r.size) == 0;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    errno = EINVAL;
    return FALSE;
}

BOOL VirtualProtect(LPVOID addr, SIZE_T size, DWORD prot, DWORD *old) {
    MEMORY_BASIC_INFORMATION mi;
    if (old) *old = VirtualQuery(addr, &mi, sizeof mi) ? mi.Protect : PAGE_NOACCESS;
    int pp = 0;
    switch (prot & 0xff) {
    case PAGE_READONLY: pp = PROT_READ; break;
    case PAGE_READWRITE: pp = PROT_READ | PROT_WRITE; break;
    case PAGE_EXECUTE_READ: pp = PROT_READ | PROT_EXEC; break;
    case PAGE_EXECUTE_READWRITE: pp = PROT_READ | PROT_WRITE | PROT_EXEC; break;
    default: pp = PROT_NONE; break;
    }
    if ((pp & PROT_WRITE) && size) soft_wrote((uintptr_t)addr, size);
    return plat_mprotect(addr, size, pp) == 0;
}

SIZE_T VirtualQuery(LPCVOID addr, MEMORY_BASIC_INFORMATION *mi, SIZE_T len) {
    if (len < sizeof *mi) return 0;
    memset(mi, 0, sizeof *mi);
    uintptr_t a = (uintptr_t)addr, page = a & ~(uintptr_t)4095;
    struct { uint64_t start, end, offset; int32_t prot, type; uint8_t bits; char name[32]; uint8_t pad[64]; } vq;
    memset(&vq, 0, sizeof vq);
    if (sceKernelVirtualQuery(addr, 1, &vq, 72) != 0) {
        mi->BaseAddress = (void *)page;
        mi->State = MEM_FREE;
        mi->Protect = PAGE_NOACCESS;
        mi->RegionSize = PS5_PG;
        return sizeof *mi;
    }
    if (a < vq.start) {
        mi->BaseAddress = (void *)page;
        mi->RegionSize = (SIZE_T)(vq.start - page);
        mi->State = MEM_FREE;
        mi->Protect = PAGE_NOACCESS;
        return sizeof *mi;
    }
    int r = (vq.prot & KPROT_READ) != 0;
    int w = (vq.prot & KPROT_WRITE) != 0;
    int x = (vq.prot & KPROT_EXEC) != 0;
    mi->BaseAddress = (void *)page;
    mi->AllocationBase = (void *)(uintptr_t)vq.start;
    mi->RegionSize = (SIZE_T)(vq.end - page);
    mi->Protect = !r ? PAGE_NOACCESS : x ? (w ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ) : w ? PAGE_READWRITE : PAGE_READONLY;
    mi->AllocationProtect = mi->Protect;
    mi->State = r ? MEM_COMMIT : MEM_RESERVE;
    mi->Type = 0x20000;
    return sizeof *mi;
}

BOOL IsBadReadPtr(const void *p, UINT_PTR n) {
    if (!p) return TRUE;
    MEMORY_BASIC_INFORMATION mi;
    for (uintptr_t a = (uintptr_t)p, end = a + (n ? n : 1); a < end; a = (uintptr_t)mi.BaseAddress + mi.RegionSize)
        if (!VirtualQuery((void *)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || mi.Protect == PAGE_NOACCESS) return TRUE;
    return FALSE;
}

UINT GetWriteWatch(DWORD flags, PVOID base, SIZE_T size, PVOID *addrs, ULONG_PTR *count, ULONG *gran) {
    uintptr_t start = (uintptr_t)base & ~(uintptr_t)4095, end = align_up((uintptr_t)base + size, 4096);
    int ww = size ? ww_of(start, end - start) : 0;
    if (!ww) return 1;
    *gran = 4096;
    if (ww == 3) {
        soft_query_4k((flags & WRITE_WATCH_FLAG_RESET) != 0, start, end, addrs, count);
        return 0;
    }
    ULONG_PTR cap = *count, n = 0;
    for (uintptr_t pg = start; pg < end && n < cap; pg += 4096) addrs[n++] = (void *)pg;
    *count = n;
    return 0;
}

UINT ResetWriteWatch(LPVOID base, SIZE_T size) {
    uintptr_t a = (uintptr_t)base & ~(uintptr_t)4095, n = align_up((uintptr_t)base + size, 4096) - a;
    int ww = size ? ww_of(a, n) : 0;
    if (!ww) return 1;
    if (ww == 3) { ULONG_PTR all = n >> 12; soft_query_4k(1, a, a + n, NULL, &all); return 0; }
    return 0;
}

void GetSystemInfo(SYSTEM_INFO *si) {
    memset(si, 0, sizeof *si);
    si->wProcessorArchitecture = 9;
    si->dwPageSize = 4096;
    si->dwAllocationGranularity = 65536;
    si->lpMinimumApplicationAddress = (void *)0x10000;
    si->lpMaximumApplicationAddress = (void *)0x7ffffffeffffull;
    si->dwNumberOfProcessors = 8; /* PS5 Zen 2: 8 cores / 16 threads, title gets up to 7-8 */
    si->dwActiveProcessorMask = 0xFFu;
}

/* ================================================================ static module dispatch (RADV, glslang, opus) */
#define H_VULKAN  ((HMODULE)(uintptr_t)0x1001)
#define H_GLSLANG ((HMODULE)(uintptr_t)0x1002)
#define H_OPUS    ((HMODULE)(uintptr_t)0x1003)

/* RADV ICD entry point linked statically from libvulkan_radeon.ps5.a */
PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

/* Statically linked glslang shim (vk_glslang_shim.c) */
int ag_glsl_to_spirv(int stage, const char *src, uint32_t **words, size_t *count, char *log, size_t log_size);
void ag_spirv_free(uint32_t *words);
int ag_glsl_has_spvopt(void);
void ag_glsl_set_spvopt(long min_words);

/* Statically linked libopus (libopus.a) */
int opus_decoder_get_size(int channels);
int opus_decoder_init(void *st, int32_t Fs, int channels);
int opus_decode(void *st, const unsigned char *data, int32_t len, int16_t *pcm, int frame_size, int decode_fec);

/* ---- RADV Vulkan trampolines (no Vulkan loader on PS5) ---- */
static VkInstance g_vk_instance = VK_NULL_HANDLE;

void ps5_crash_log(const char *fmt, ...);

__attribute__((used, noreturn)) void ps5_vk_missing(const char *name) {
    ps5_crash_log("plat_ps5: FATAL: Vulkan function %s called before vkCreateInstance or unsupported by RADV\n", name);
    printf("plat_ps5: FATAL: Vulkan function %s called before vkCreateInstance or unsupported by RADV\n", name);
    fflush(stdout);
    plat_exit_process(5);
}

#define PS5_VK_FUNCS(X) \
    X(vkDestroyInstance) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceProperties2) \
    X(vkGetPhysicalDeviceFeatures2) \
    X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceMemoryProperties2) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkCreateDevice) \
    X(vkDestroyDevice) \
    X(vkGetDeviceProcAddr) \
    X(vkGetDeviceQueue) \
    X(vkDeviceWaitIdle) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR) \
    X(vkQueueSubmit) \
    X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) \
    X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkResetCommandBuffer) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdClearColorImage) \
    X(vkCreateSemaphore) \
    X(vkDestroySemaphore) \
    X(vkCreateFence) \
    X(vkDestroyFence) \
    X(vkWaitForFences) \
    X(vkResetFences)

#define DEF_VK_TRAMP(name) \
    extern char ps5_vk_stub_##name[]; \
    __attribute__((used)) static void *ps5_vk_ptr_##name = ps5_vk_stub_##name; \
    void ps5_vk_tramp_##name(void); \
    __asm__( \
        ".pushsection .text.ps5_vk,\"ax\",@progbits\n" \
        ".globl ps5_vk_tramp_" #name "\n.type ps5_vk_tramp_" #name ",@function\n.p2align 4\n" \
        "ps5_vk_tramp_" #name ":\n" \
        "\tjmp *ps5_vk_ptr_" #name "(%rip)\n" \
        ".p2align 4\nps5_vk_stub_" #name ":\n" \
        "\tleaq ps5_vk_name_" #name "(%rip), %rdi\n" \
        "\tjmp ps5_vk_missing\n" \
        ".popsection\n" \
        ".pushsection .rodata.ps5_vk,\"a\",@progbits\n" \
        "ps5_vk_name_" #name ":\n\t.asciz \"" #name "\"\n" \
        ".popsection\n" \
    );
PS5_VK_FUNCS(DEF_VK_TRAMP)
#undef DEF_VK_TRAMP

static const struct { const char *name; void **ptr; void *tramp; } g_vk_tramps[] = {
#define ENT(name) { #name, &ps5_vk_ptr_##name, (void *)ps5_vk_tramp_##name },
    PS5_VK_FUNCS(ENT)
#undef ENT
};

static PFN_vkVoidFunction VKAPI_CALL ps5_vkGetInstanceProcAddr(VkInstance inst, const char *name) {
    return vk_icdGetInstanceProcAddr(inst ? inst : g_vk_instance, name);
}
static VkResult VKAPI_CALL ps5_vkEnumerateInstanceExtensionProperties(const char *layer, uint32_t *count, VkExtensionProperties *props) {
    PFN_vkEnumerateInstanceExtensionProperties f = (PFN_vkEnumerateInstanceExtensionProperties)vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    return f ? f(layer, count, props) : VK_ERROR_INITIALIZATION_FAILED;
}
static VkResult VKAPI_CALL ps5_vkEnumerateInstanceLayerProperties(uint32_t *count, VkLayerProperties *props) {
    PFN_vkEnumerateInstanceLayerProperties f = (PFN_vkEnumerateInstanceLayerProperties)vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceLayerProperties");
    if (f) return f(count, props);
    *count = 0;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL ps5_vkEnumerateInstanceVersion(uint32_t *ver) {
    PFN_vkEnumerateInstanceVersion f = (PFN_vkEnumerateInstanceVersion)vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    if (f) return f(ver);
    *ver = VK_API_VERSION_1_3;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL ps5_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *out) {
    PFN_vkCreateInstance f = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!f) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = f(ci, alloc, out);
    if (r == VK_SUCCESS && out && *out) {
        g_vk_instance = *out;
        for (size_t i = 0; i < sizeof g_vk_tramps / sizeof g_vk_tramps[0]; i++) {
            PFN_vkVoidFunction fn = vk_icdGetInstanceProcAddr(*out, g_vk_tramps[i].name);
            if (fn) __atomic_store_n(g_vk_tramps[i].ptr, (void *)fn, __ATOMIC_RELEASE);
        }
    }
    return r;
}

HMODULE LoadLibraryA(LPCSTR name) {
    if (!name) return NULL;
    if (!strcasecmp(name, "vulkan-1.dll") || strstr(name, "libvulkan")) return H_VULKAN;
    if (!strcasecmp(name, "ag_glslang.dll") || strstr(name, "ag_glslang")) return H_GLSLANG;
    if (!strcasecmp(name, "libopus-0.dll") || strstr(name, "libopus")) return H_OPUS;
    return NULL;
}

/* Statically linked game_eh_bind (games/lm3/runtime/game_shim_eh.c) */
extern void game_eh_bind(void (*catch_call)(void *, void (*)(void *, uint64_t)), const void **table, int *count);

void *GetProcAddress(HMODULE m, LPCSTR name) {
    if (!name) return NULL;
    if (!strcmp(name, "game_eh_bind")) return (void *)game_eh_bind;
    if (m == H_VULKAN) {
        if (!strcmp(name, "vkGetInstanceProcAddr")) return (void *)ps5_vkGetInstanceProcAddr;
        if (!strcmp(name, "vkCreateInstance")) return (void *)ps5_vkCreateInstance;
        if (!strcmp(name, "vkEnumerateInstanceExtensionProperties")) return (void *)ps5_vkEnumerateInstanceExtensionProperties;
        if (!strcmp(name, "vkEnumerateInstanceLayerProperties")) return (void *)ps5_vkEnumerateInstanceLayerProperties;
        if (!strcmp(name, "vkEnumerateInstanceVersion")) return (void *)ps5_vkEnumerateInstanceVersion;
        for (size_t i = 0; i < sizeof g_vk_tramps / sizeof g_vk_tramps[0]; i++)
            if (!strcmp(name, g_vk_tramps[i].name)) return g_vk_tramps[i].tramp;
        return (void *)vk_icdGetInstanceProcAddr(g_vk_instance, name);
    }
    if (m == H_GLSLANG) {
        if (!strcmp(name, "ag_glsl_to_spirv")) return (void *)ag_glsl_to_spirv;
        if (!strcmp(name, "ag_spirv_free")) return (void *)ag_spirv_free;
        if (!strcmp(name, "ag_glsl_has_spvopt")) return (void *)ag_glsl_has_spvopt;
        if (!strcmp(name, "ag_glsl_set_spvopt")) return (void *)ag_glsl_set_spvopt;
        return NULL;
    }
    if (m == H_OPUS) {
        if (!strcmp(name, "opus_decoder_get_size")) return (void *)opus_decoder_get_size;
        if (!strcmp(name, "opus_decoder_init")) return (void *)opus_decoder_init;
        if (!strcmp(name, "opus_decode")) return (void *)opus_decode;
        return NULL;
    }
    return NULL;
}

HMODULE GetModuleHandleA(LPCSTR name) {
    if (!name) return SELF_MODULE;
    return LoadLibraryA(name);
}
HMODULE LoadLibraryExW(LPCWSTR path, HANDLE file, DWORD flags) {
    (void)path; (void)file; (void)flags;
    return NULL;
}
BOOL FreeLibrary(HMODULE m) { (void)m; return TRUE; }
DWORD GetModuleFileNameA(HMODULE m, LPSTR out, DWORD n) {
    (void)m;
    if (!out || !n) return 0;
    int w = snprintf(out, n, "%s", g_ps5_exe_path);
    return w < 0 || (DWORD)w >= n ? 0 : (DWORD)w;
}
DWORD GetModuleFileNameW(HMODULE m, WCHAR *out, DWORD n) {
    char a[1024];
    DWORD len = GetModuleFileNameA(m, a, sizeof a), i;
    if (!n) return 0;
    for (i = 0; i < len && i + 1 < n; i++) out[i] = (WCHAR)(unsigned char)a[i];
    out[i] = 0;
    return len < n ? len : n;
}
BOOL GetModuleHandleExA(DWORD flags, LPCSTR name_or_addr, HMODULE *out) {
    if (!out) return FALSE;
    *out = (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) ? SELF_MODULE : GetModuleHandleA(name_or_addr);
    return *out != NULL;
}

void ps5_crash_log(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    int fd = open("/data/hotel-luigi/crash.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        fsync(fd);
        close(fd);
    }
    fprintf(stderr, "%.*s", n, buf);
}

void plat_exit_process(int code) {
    if (code != 0) ps5_crash_log("plat_ps5: exit(%d)\n", code);
    printf("plat_ps5: exit(%d) -> sceSystemServiceLoadExec(\"exit\")\n", code);
    fflush(NULL);
    if (plat_exit_hook) plat_exit_hook(code);
    sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);
}
void RaiseException(DWORD code, DWORD flags, DWORD n, const ULONG_PTR *args) {
    (void)code; (void)flags; (void)n; (void)args;
}

/* ================================================================ files & directories */
#undef fopen
static int narrow_path(LPCWSTR in, char *out, size_t n) {
    size_t i = 0;
    for (; in[i]; i++) { if (i + 1 >= n || (unsigned)in[i] > 0xff) return 0; out[i] = (char)in[i]; }
    out[i] = 0;
    return 1;
}
const char *plat_path(const char *in, char *out, size_t n) {
    snprintf(out, n, "%s", in);
    for (char *p = out; *p; p++) if (*p == '\\') *p = '/';
    if (!out[0] || access(out, F_OK) == 0) return out;
    /* Never scan shader/pipeline cache directories (thousands of lowercase hex files!) */
    if (strstr(out, "/cache/") || strstr(out, "cache/vk")) return out;
    char done[4096];
    size_t len = 0;
    const char *p = out;
    if (*p == '/') { done[len++] = '/'; while (*p == '/') p++; }
    done[len] = 0;
    while (*p) {
        const char *end = strchr(p, '/');
        size_t k = end ? (size_t)(end - p) : strlen(p);
        char comp[256];
        snprintf(comp, sizeof comp, "%.*s", (int)k, p);
        char probe[4096];
        snprintf(probe, sizeof probe, "%s%s%s", done, len && done[len - 1] != '/' ? "/" : "", comp);
        if (access(probe, F_OK) != 0 && strcmp(comp, ".") && strcmp(comp, "..")) {
            DIR *d = opendir(len ? done : ".");
            struct dirent *e;
            while (d && (e = readdir(d))) {
                if (!strcasecmp(e->d_name, comp)) { snprintf(comp, sizeof comp, "%s", e->d_name); break; }
            }
            if (d) closedir(d);
            snprintf(probe, sizeof probe, "%s%s%s", done, len && done[len - 1] != '/' ? "/" : "", comp);
        }
        snprintf(done, sizeof done, "%s", probe);
        len = strlen(done);
        p += k;
        while (*p == '/') p++;
    }
    snprintf(out, n, "%s", done);
    return out;
}
FILE *plat_fopen(const char *path, const char *mode) {
    char p[4096];
    snprintf(p, sizeof p, "%s", path);
    for (char *q = p; *q; q++) if (*q == '\\') *q = '/';
    /* Fast path: try exact path first (avoids O(N) opendir/readdir scans for writes and cache files) */
    FILE *f = fopen(p, mode);
    if (f) return f;
    if (mode && (mode[0] == 'w' || mode[0] == 'a') && (strstr(p, "/cache/") || strstr(p, "cache/vk"))) return NULL;
    return fopen(plat_path(path, p, sizeof p), mode);
}
FILE *_wfopen(const WCHAR *path, const WCHAR *mode) {
    char p[4096], m[16];
    return narrow_path(path, p, sizeof p) && narrow_path(mode, m, sizeof m) ? plat_fopen(p, m) : NULL;
}
#define PATH(var, in) char var##_buf[4096]; const char *var = plat_path((in), var##_buf, sizeof var##_buf)

static DWORD err_from_errno(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    default: return (DWORD)e;
    }
}
static _Thread_local DWORD t_last_error;
#undef GetLastError
DWORD GetLastError(void) { return t_last_error ? t_last_error : err_from_errno(errno); }
static void fail_errno(void) { t_last_error = err_from_errno(errno); }
static void ok_error(void) { t_last_error = 0; errno = 0; }
static BOOL sys_ok(int r) { if (r) fail_errno(); return r == 0; }

BOOL CreateDirectoryA(LPCSTR path, SECURITY_ATTRIBUTES *sa) {
    (void)sa;
    PATH(p, path);
    if (mkdir(p, 0755) == 0) { ok_error(); return TRUE; }
    /* PS5 sandbox may return EPERM on mkdir of an already-existing directory */
    struct stat st;
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
        errno = EEXIST;
        t_last_error = ERROR_ALREADY_EXISTS;
        return FALSE;
    }
    fail_errno();
    return FALSE;
}
BOOL RemoveDirectoryA(LPCSTR path) { PATH(p, path); return sys_ok(rmdir(p)); }
BOOL DeleteFileA(LPCSTR path) { PATH(p, path); return sys_ok(unlink(p)); }
BOOL MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags) {
    PATH(a, from); PATH(b, to);
    if (!(flags & MOVEFILE_REPLACE_EXISTING) && access(b, F_OK) == 0) { errno = EEXIST; return sys_ok(-1); }
    return sys_ok(rename(a, b));
}
static void ft_from(FILETIME *ft, struct timespec ts) {
    uint64_t t = (uint64_t)ts.tv_sec * 10000000ULL + (uint64_t)ts.tv_nsec / 100ULL + 116444736000000000ULL;
    ft->dwLowDateTime = (DWORD)t;
    ft->dwHighDateTime = (DWORD)(t >> 32);
}
BOOL GetFileAttributesExA(LPCSTR path, GET_FILEEX_INFO_LEVELS level, void *out) {
    (void)level;
    PATH(p, path);
    struct stat st;
    if (stat(p, &st)) return FALSE;
    WIN32_FILE_ATTRIBUTE_DATA *d = out;
    memset(d, 0, sizeof *d);
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : 0x80;
    ft_from(&d->ftLastWriteTime, st.st_mtim);
    ft_from(&d->ftLastAccessTime, st.st_atim);
    ft_from(&d->ftCreationTime, st.st_ctim);
    d->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32);
    d->nFileSizeLow = (DWORD)st.st_size;
    return TRUE;
}
DWORD GetTempPathA(DWORD n, LPSTR out) {
    const char *t = getenv("TMPDIR");
    return (DWORD)snprintf(out, n, "%s/", t && *t ? t : "/data/tmp");
}
char *_fullpath(char *out, const char *path, size_t n) {
    PATH(p, path);
    if (p[0] == '/') snprintf(out, n, "%s", p);
    else { char cwd[4096]; if (!getcwd(cwd, sizeof cwd)) return NULL; snprintf(out, n, "%s/%s", cwd, p); }
    return out;
}

HANDLE CreateFileA(LPCSTR path, DWORD acc, DWORD share, SECURITY_ATTRIBUTES *sa, DWORD disposition, DWORD flags, HANDLE tmpl) {
    (void)share; (void)sa; (void)tmpl;
    PATH(p, path);
    int o = (acc & GENERIC_WRITE) ? ((acc & GENERIC_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disposition) {
    case CREATE_NEW: o |= O_CREAT | O_EXCL; break;
    case CREATE_ALWAYS: o |= O_CREAT | O_TRUNC; break;
    case OPEN_ALWAYS: o |= O_CREAT; break;
    case TRUNCATE_EXISTING: o |= O_TRUNC; break;
    default: break;
    }
    if (flags & FILE_FLAG_WRITE_THROUGH) o |= O_SYNC;
    int existed = (disposition == CREATE_ALWAYS || disposition == OPEN_ALWAYS) ? (access(p, F_OK) == 0) : 0;
    int fd = open(p, o | O_CLOEXEC, 0644);
    if (fd < 0) { fail_errno(); return INVALID_HANDLE_VALUE; }
    struct stat st;
    if (!fstat(fd, &st) && S_ISDIR(st.st_mode)) { close(fd); errno = EISDIR; fail_errno(); return INVALID_HANDLE_VALUE; }
    PH *h = ph_new(H_FILE, 1);
    if (!h) { close(fd); return INVALID_HANDLE_VALUE; }
    h->fd = fd;
    if (existed) t_last_error = ERROR_ALREADY_EXISTS; else ok_error();
    return h;
}
HANDLE CreateFileW(LPCWSTR path, DWORD access, DWORD share, SECURITY_ATTRIBUTES *sa, DWORD disposition, DWORD flags, HANDLE tmpl) {
    char p[4096];
    if (!WideCharToMultiByte(CP_UTF8, 0, path, -1, p, sizeof p, NULL, NULL)) return INVALID_HANDLE_VALUE;
    return CreateFileA(p, access, share, sa, disposition, flags, tmpl);
}
static int file_fd(HANDLE h) { PH *p = h; return h && h != INVALID_HANDLE_VALUE && (p->kind == H_FILE || p->kind == H_MAP) ? p->fd : -1; }
int _get_osfhandle_fd(HANDLE h) { return file_fd(h); }
BOOL ReadFile(HANDLE h, LPVOID buf, DWORD n, DWORD *got, OVERLAPPED *ov) {
    int fd = file_fd(h);
    if (got) *got = 0;
    if (n && buf) soft_wrote((uintptr_t)buf, n);
    size_t done = 0;
    off_t off = ov ? (off_t)(((uint64_t)ov->OffsetHigh << 32) | ov->Offset) : 0;
    while (done < n) {
        ssize_t r = ov ? pread(fd, (uint8_t *)buf + done, n - done, off + (off_t)done) : read(fd, (uint8_t *)buf + done, n - done);
        if (r < 0) { if (errno == EINTR) continue; fail_errno(); if (got) *got = (DWORD)done; return FALSE; }
        if (r == 0) break;
        done += (size_t)r;
    }
    if (got) *got = (DWORD)done;
    if (ov) ov->InternalHigh = done;
    return TRUE;
}
BOOL WriteFile(HANDLE h, LPCVOID buf, DWORD n, DWORD *put, OVERLAPPED *ov) {
    int fd = file_fd(h);
    if (put) *put = 0;
    size_t done = 0;
    off_t off = ov ? (off_t)(((uint64_t)ov->OffsetHigh << 32) | ov->Offset) : 0;
    while (done < n) {
        ssize_t r = ov ? pwrite(fd, (const uint8_t *)buf + done, n - done, off + (off_t)done) : write(fd, (const uint8_t *)buf + done, n - done);
        if (r < 0) { if (errno == EINTR) continue; fail_errno(); if (put) *put = (DWORD)done; return FALSE; }
        done += (size_t)r;
    }
    if (put) *put = (DWORD)done;
    return TRUE;
}
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER to, LARGE_INTEGER *pos, DWORD how) {
    off_t r = lseek(file_fd(h), (off_t)to.QuadPart, how == FILE_END ? SEEK_END : how == FILE_CURRENT ? SEEK_CUR : SEEK_SET);
    if (r < 0) { fail_errno(); return FALSE; }
    if (pos) pos->QuadPart = r;
    return TRUE;
}
BOOL SetEndOfFile(HANDLE h) {
    int fd = file_fd(h);
    off_t at = lseek(fd, 0, SEEK_CUR);
    if (at < 0 || ftruncate(fd, at)) { fail_errno(); return FALSE; }
    return TRUE;
}
BOOL GetFileSizeEx(HANDLE h, LARGE_INTEGER *size) {
    struct stat st;
    if (fstat(file_fd(h), &st)) { fail_errno(); return FALSE; }
    size->QuadPart = st.st_size;
    return TRUE;
}
BOOL FlushFileBuffers(HANDLE h) { return fsync(file_fd(h)) == 0; }
DWORD GetFileAttributesA(LPCSTR path) {
    PATH(p, path);
    struct stat st;
    if (stat(p, &st)) { fail_errno(); return INVALID_FILE_ATTRIBUTES; }
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : (st.st_mode & S_IWUSR) ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY;
}
BOOL SetFileAttributesA(LPCSTR path, DWORD attr) {
    PATH(p, path);
    struct stat st;
    if (stat(p, &st)) { fail_errno(); return FALSE; }
    mode_t m = (attr & FILE_ATTRIBUTE_READONLY) ? (st.st_mode & ~(mode_t)0222) : (st.st_mode | S_IWUSR);
    return chmod(p, m) == 0;
}

/* ================================================================ directory listing */
static int glob_match_ci(const char *pat, const char *str) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return 1;
            for (; *str; str++) if (glob_match_ci(pat, str)) return 1;
            return 0;
        }
        if (!*str) return 0;
        if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*str)) return 0;
        pat++; str++;
    }
    return *str == 0;
}

static int find_next(PH *h, WIN32_FIND_DATAA *fd) {
    struct dirent *e;
    while ((e = readdir(h->dir))) {
        if (!glob_match_ci(h->pattern, e->d_name)) continue;
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", h->dir_path, e->d_name);
        struct stat st;
        if (stat(full, &st)) continue;
        memset(fd, 0, sizeof *fd);
        fd->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        ft_from(&fd->ftLastWriteTime, st.st_mtim);
        ft_from(&fd->ftLastAccessTime, st.st_atim);
        ft_from(&fd->ftCreationTime, st.st_ctim);
        fd->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32);
        fd->nFileSizeLow = (DWORD)st.st_size;
        snprintf(fd->cFileName, sizeof fd->cFileName, "%s", e->d_name);
        return 1;
    }
    errno = 0;
    t_last_error = ERROR_NO_MORE_FILES;
    return 0;
}
HANDLE FindFirstFileA(LPCSTR pattern, WIN32_FIND_DATAA *fd) {
    PATH(p, pattern);
    const char *slash = strrchr(p, '/');
    char dir[4096];
    snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - p) : 1, slash ? p : ".");
    if (!dir[0]) snprintf(dir, sizeof dir, "/");
    PH *h = ph_new(H_FIND, 1);
    if (!h) return INVALID_HANDLE_VALUE;
    h->dir = opendir(dir);
    if (!h->dir) { fail_errno(); ph_release(h); return INVALID_HANDLE_VALUE; }
    h->dir_path = strdup(dir);
    h->pattern = strdup(slash ? slash + 1 : p);
    if (!strcmp(h->pattern, "*.*")) h->pattern[1] = 0;
    if (!find_next(h, fd)) { FindClose(h); t_last_error = ERROR_FILE_NOT_FOUND; return INVALID_HANDLE_VALUE; }
    return h;
}
BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA *fd) { return find_next(h, fd); }
static void find_w(const WIN32_FIND_DATAA *a, WIN32_FIND_DATAW *w) {
    memset(w, 0, sizeof *w);
    w->dwFileAttributes = a->dwFileAttributes;
    w->ftCreationTime = a->ftCreationTime;
    w->ftLastAccessTime = a->ftLastAccessTime;
    w->ftLastWriteTime = a->ftLastWriteTime;
    w->nFileSizeHigh = a->nFileSizeHigh;
    w->nFileSizeLow = a->nFileSizeLow;
    MultiByteToWideChar(CP_UTF8, 0, a->cFileName, -1, w->cFileName, MAX_PATH);
}
HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW *fd) {
    char p[4096];
    WIN32_FIND_DATAA a;
    if (!WideCharToMultiByte(CP_UTF8, 0, pattern, -1, p, sizeof p, NULL, NULL)) return INVALID_HANDLE_VALUE;
    HANDLE h = FindFirstFileA(p, &a);
    if (h != INVALID_HANDLE_VALUE) find_w(&a, fd);
    return h;
}
BOOL FindNextFileW(HANDLE h, WIN32_FIND_DATAW *fd) {
    WIN32_FIND_DATAA a;
    if (!find_next(h, &a)) return FALSE;
    find_w(&a, fd);
    return TRUE;
}
BOOL FindClose(HANDLE h) {
    PH *p = h;
    if (!p || h == INVALID_HANDLE_VALUE || p->kind != H_FIND) return FALSE;
    closedir(p->dir);
    free(p->dir_path);
    free(p->pattern);
    ph_release(p);
    return TRUE;
}

/* ================================================================ UTF-8 <-> UTF-32 (manual, locale-independent) */
int MultiByteToWideChar(UINT cp, DWORD flags, LPCSTR in, int n, WCHAR *out, int cap) {
    (void)cp; (void)flags;
    const unsigned char *s = (const unsigned char *)in;
    size_t len = n < 0 ? strlen(in) + 1 : (size_t)n;
    int count = 0;
    for (size_t i = 0; i < len;) {
        uint32_t wc = 0;
        unsigned char c = s[i];
        if (c < 0x80) { wc = c; i++; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < len) { wc = ((c & 0x1Fu) << 6) | (s[i + 1] & 0x3Fu); i += 2; }
        else if ((c & 0xF0) == 0xE0 && i + 2 < len) { wc = ((c & 0x0Fu) << 12) | ((s[i + 1] & 0x3Fu) << 6) | (s[i + 2] & 0x3Fu); i += 3; }
        else if ((c & 0xF8) == 0xF0 && i + 3 < len) { wc = ((c & 0x07u) << 18) | ((s[i + 1] & 0x3Fu) << 12) | ((s[i + 2] & 0x3Fu) << 6) | (s[i + 3] & 0x3Fu); i += 4; }
        else { wc = 0xFFFD; i++; }
        if (cap) { if (count >= cap) return 0; out[count] = (WCHAR)wc; }
        count++;
    }
    return count;
}
int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR in, int n, LPSTR out, int cap, LPCSTR dflt, BOOL *used) {
    (void)cp; (void)flags; (void)dflt;
    if (used) *used = FALSE;
    size_t len = n < 0 ? wcslen(in) + 1 : (size_t)n;
    int count = 0;
    for (size_t i = 0; i < len; i++) {
        uint32_t wc = (uint32_t)in[i];
        char buf[4];
        int k = 0;
        if (wc < 0x80) { buf[0] = (char)wc; k = 1; }
        else if (wc < 0x800) { buf[0] = (char)(0xC0 | (wc >> 6)); buf[1] = (char)(0x80 | (wc & 0x3F)); k = 2; }
        else if (wc < 0x10000) { buf[0] = (char)(0xE0 | (wc >> 12)); buf[1] = (char)(0x80 | ((wc >> 6) & 0x3F)); buf[2] = (char)(0x80 | (wc & 0x3F)); k = 3; }
        else { buf[0] = (char)(0xF0 | (wc >> 18)); buf[1] = (char)(0x80 | ((wc >> 12) & 0x3F)); buf[2] = (char)(0x80 | ((wc >> 6) & 0x3F)); buf[3] = (char)(0x80 | (wc & 0x3F)); k = 4; }
        if (cap) { if (count + k > cap) return 0; memcpy(out + count, buf, (size_t)k); }
        count += k;
    }
    return count;
}

/* ================================================================ file mappings (read-only via heap/direct memory) */
HANDLE CreateFileMappingA(HANDLE file, SECURITY_ATTRIBUTES *sa, DWORD prot, DWORD hi, DWORD lo, LPCSTR name) {
    (void)sa; (void)prot; (void)hi; (void)lo; (void)name;
    int fd = dup(file_fd(file));
    if (fd < 0) { fail_errno(); return NULL; }
    PH *h = ph_new(H_MAP, 1);
    if (!h) { close(fd); return NULL; }
    h->fd = fd;
    return h;
}
typedef struct { void *base; size_t len; } View;
static View g_views[256];
static pthread_mutex_t g_view_lock = PTHREAD_MUTEX_INITIALIZER;
LPVOID MapViewOfFile(HANDLE map, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T n) {
    (void)access;
    int fd = file_fd(map);
    uint64_t off = ((uint64_t)off_hi << 32) | off_lo;
    if (!n) {
        struct stat st;
        if (fstat(fd, &st) || (uint64_t)st.st_size < off) return NULL;
        n = (SIZE_T)((uint64_t)st.st_size - off);
    }
    uint8_t *p = malloc(n ? n : 1);
    if (!p) return NULL;
    size_t done = 0;
    while (done < n) {
        ssize_t r = pread(fd, p + done, n - done, (off_t)(off + done));
        if (r < 0) { if (errno == EINTR) continue; free(p); return NULL; }
        if (r == 0) break;
        done += (size_t)r;
    }
    pthread_mutex_lock(&g_view_lock);
    for (int i = 0; i < 256; i++) if (!g_views[i].base) { g_views[i] = (View){ p, n }; break; }
    pthread_mutex_unlock(&g_view_lock);
    return p;
}
BOOL UnmapViewOfFile(LPCVOID v) {
    pthread_mutex_lock(&g_view_lock);
    for (int i = 0; i < 256; i++) {
        if (g_views[i].base == v) {
            void *p = g_views[i].base;
            g_views[i].base = NULL;
            pthread_mutex_unlock(&g_view_lock);
            free(p);
            return TRUE;
        }
    }
    pthread_mutex_unlock(&g_view_lock);
    return FALSE;
}

/* ================================================================ time, misc, crypto */
static void to_systemtime(const struct tm *t, long ns, SYSTEMTIME *st) {
    st->wYear = (WORD)(t->tm_year + 1900);
    st->wMonth = (WORD)(t->tm_mon + 1);
    st->wDayOfWeek = (WORD)t->tm_wday;
    st->wDay = (WORD)t->tm_mday;
    st->wHour = (WORD)t->tm_hour;
    st->wMinute = (WORD)t->tm_min;
    st->wSecond = (WORD)t->tm_sec;
    st->wMilliseconds = (WORD)(ns / 1000000);
}
void GetLocalTime(SYSTEMTIME *st) { struct timespec ts; struct tm t; clock_gettime(CLOCK_REALTIME, &ts); localtime_r(&ts.tv_sec, &t); to_systemtime(&t, ts.tv_nsec, st); }
void GetSystemTime(SYSTEMTIME *st) { struct timespec ts; struct tm t; clock_gettime(CLOCK_REALTIME, &ts); gmtime_r(&ts.tv_sec, &t); to_systemtime(&t, ts.tv_nsec, st); }
BOOL GetProcessAffinityMask(HANDLE p, DWORD_PTR *proc, DWORD_PTR *sys) {
    (void)p;
    *proc = *sys = 0xFFu;
    return TRUE;
}
BOOLEAN SystemFunction036(PVOID buf, ULONG n) {
    arc4random_buf(buf, n);
    return TRUE;
}

HANDLE CreateMutexA(SECURITY_ATTRIBUTES *sa, BOOL owned, LPCSTR name) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct { char name[128]; PH *h; } named[16];
    PH *h = NULL;
    pthread_mutex_lock(&lock);
    for (int i = 0; name && i < 16 && !h; i++)
        if (named[i].h && !strcmp(named[i].name, name)) { h = named[i].h; __atomic_add_fetch(&h->refs, 1, __ATOMIC_ACQ_REL); }
    if (!h) {
        h = (PH *)CreateSemaphoreA(sa, 1, 1, NULL);
        for (int i = 0; name && h && i < 16; i++)
            if (!named[i].h) { snprintf(named[i].name, sizeof named[i].name, "%s", name); named[i].h = h; h->refs++; break; }
    }
    pthread_mutex_unlock(&lock);
    if (h && owned) WaitForSingleObject(h, INFINITE);
    return h;
}
BOOL ReleaseMutex(HANDLE h) { return ReleaseSemaphore(h, 1, NULL); }

BOOL CopyFileA(LPCSTR from, LPCSTR to, BOOL fail_if_exists) {
    PATH(a, from); PATH(b, to);
    int in = open(a, O_RDONLY | O_CLOEXEC);
    if (in < 0) { fail_errno(); return FALSE; }
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | (fail_if_exists ? O_EXCL : 0), 0644);
    if (out < 0) { fail_errno(); close(in); return FALSE; }
    char buf[1 << 16];
    ssize_t n;
    int ok = 1;
    while (ok && (n = read(in, buf, sizeof buf)) != 0) {
        if (n < 0) { if (errno == EINTR) continue; ok = 0; break; }
        for (ssize_t done = 0; ok && done < n;) {
            ssize_t w = write(out, buf + done, (size_t)(n - done));
            if (w < 0 && errno != EINTR) ok = 0; else if (w > 0) done += w;
        }
    }
    if (!ok) fail_errno();
    close(in);
    if (close(out)) ok = 0;
    if (!ok) unlink(b);
    return ok;
}

BOOL GetUserNameW(WCHAR *out, DWORD *n) {
    const char *u = "Player";
    int k = MultiByteToWideChar(CP_UTF8, 0, u, -1, out, (int)*n);
    if (!k) return FALSE;
    *n = (DWORD)k;
    return TRUE;
}

HANDLE plat_fd_handle(int fd) {
    static _Thread_local PH h;
    h.kind = H_FILE;
    h.refs = 1 << 30;
    h.fd = fd;
    return &h;
}

BOOL CryptAcquireContextA(HCRYPTPROV *p, LPCSTR c, LPCSTR prov, DWORD type, DWORD flags) { (void)c; (void)prov; (void)type; (void)flags; *p = 1; return TRUE; }
BOOL CryptReleaseContext(HCRYPTPROV p, DWORD flags) { (void)p; (void)flags; return TRUE; }
BOOL CryptGenRandom(HCRYPTPROV p, DWORD n, BYTE *out) { (void)p; return SystemFunction036(out, n); }
BOOL CryptCreateHash(HCRYPTPROV p, UINT alg, HCRYPTPROV key, DWORD flags, HCRYPTHASH *h) {
    (void)p; (void)key; (void)flags;
    PlatHash *ph = (alg == CALG_SHA1 || alg == CALG_MD5) ? malloc(sizeof *ph) : NULL;
    if (!ph) { *h = 0; return FALSE; }
    ph_init(ph, alg == CALG_SHA1);
    *h = (HCRYPTHASH)ph;
    return TRUE;
}
BOOL CryptHashData(HCRYPTHASH h, const BYTE *data, DWORD n, DWORD flags) { (void)flags; ph_update((PlatHash *)h, data, n); return TRUE; }
BOOL CryptGetHashParam(HCRYPTHASH h, DWORD param, BYTE *out, DWORD *n, DWORD flags) {
    (void)flags;
    PlatHash *ph = (PlatHash *)h;
    unsigned size = ph->sha1 ? 20 : 16;
    if (param != HP_HASHVAL || *n < size) { *n = size; return FALSE; }
    *n = ph_final(ph, out);
    return TRUE;
}
BOOL CryptDestroyHash(HCRYPTHASH h) { free((PlatHash *)h); return TRUE; }

int posix_fadvise(int fd, off_t off, off_t len, int advice) {
    (void)fd; (void)off; (void)len; (void)advice;
    return 0;
}

char *strsignal(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS:  return "SIGBUS";
    case SIGILL:  return "SIGILL";
    case SIGFPE:  return "SIGFPE";
    case SIGABRT: return "SIGABRT";
    default:      return "SIGNAL";
    }
}
long ps5_pathconf(const char *path, int name) {
    (void)path; (void)name;
    return 4096;
}
#endif
