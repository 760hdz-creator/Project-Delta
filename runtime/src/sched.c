/* Cooperative guest threads on host fibers. One host thread runs everything; a guest thread
 * runs until it waits, sleeps or yields. Guest time follows host time. */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#ifndef _WIN32
/* Linux: fibers on ucontext, each with an 8 MB lazily committed stack (DXVK, vkd3d's HLSL compiler and the
 * Vulkan driver also run on these stacks: more room than the 256 KB Windows fibers). */
#include <sys/mman.h>
#ifdef __ANDROID__
/* Android's libc has no ucontext functions: a minimal aarch64 switch (callee-saved x19-x30, d8-d15, sp). A new
 * fiber's first switch "returns" into rc_fiber_start, which calls fiber_tramp. */
#define FIBER_STACK (8u << 20)
#define FRAME 176   /* 12 x + 8 d registers = 160 bytes, rounded to keep sp 16-byte aligned */
void rc_ctx_swap(void **save_sp, void *load_sp);
void rc_fiber_start(void);
__asm__(".text\n"
        ".global rc_ctx_swap\n.type rc_ctx_swap,%function\nug_ctx_swap:\n"
        "    sub sp, sp, #176\n"
        "    stp x19, x20, [sp, #0]\n    stp x21, x22, [sp, #16]\n    stp x23, x24, [sp, #32]\n"
        "    stp x25, x26, [sp, #48]\n    stp x27, x28, [sp, #64]\n    stp x29, x30, [sp, #80]\n"
        "    stp d8, d9, [sp, #96]\n    stp d10, d11, [sp, #112]\n    stp d12, d13, [sp, #128]\n"
        "    stp d14, d15, [sp, #144]\n"
        "    mov x2, sp\n    str x2, [x0]\n    mov sp, x1\n"
        "    ldp x19, x20, [sp, #0]\n    ldp x21, x22, [sp, #16]\n    ldp x23, x24, [sp, #32]\n"
        "    ldp x25, x26, [sp, #48]\n    ldp x27, x28, [sp, #64]\n    ldp x29, x30, [sp, #80]\n"
        "    ldp d8, d9, [sp, #96]\n    ldp d10, d11, [sp, #112]\n    ldp d12, d13, [sp, #128]\n"
        "    ldp d14, d15, [sp, #144]\n"
        "    add sp, sp, #176\n    ret\n"
        ".global rc_fiber_start\n.type rc_fiber_start,%function\nug_fiber_start:\n"
        "    mov x29, #0\n    bl rc_fiber_entry\n    brk #0\n");
typedef struct { void *sp; } Fiber;
static Fiber main_fb, *running_fb = &main_fb;
static void fiber_tramp(void);
void rc_fiber_entry(void) { fiber_tramp(); }
static void *ConvertThreadToFiber(void *p) { (void)p; return &main_fb; }
static void *CreateFiber(size_t size, void (*fn)(void *), void *arg) {
    (void)size; (void)fn; (void)arg;   /* fiber_tramp starts sched_current() */
    Fiber *f = calloc(1, sizeof *f);
    uint8_t *stk = mmap(NULL, FIBER_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (!f || stk == MAP_FAILED) return NULL;
    mprotect(stk, 65536, PROT_NONE);   /* guard (covers 4/16/64 KB pages) */
    uint64_t *frame = (uint64_t *)(stk + FIBER_STACK - FRAME);
    memset(frame, 0, FRAME);
    frame[11] = (uint64_t)(uintptr_t)rc_fiber_start;   /* x30 */
    f->sp = frame;
    return f;
}
static void SwitchToFiber(void *to) {
    Fiber *from = running_fb;
    running_fb = to;
    rc_ctx_swap(&from->sp, ((Fiber *)to)->sp);
}
#else
#include <ucontext.h>
static ucontext_t main_uc;
static ucontext_t *running_uc = &main_uc;
static void fiber_tramp(void);
#define FIBER_STACK (8u << 20)
static void *ConvertThreadToFiber(void *p) { (void)p; return &main_uc; }
static void *CreateFiber(size_t size, void (*fn)(void *), void *arg) {
    (void)size; (void)fn; (void)arg;   /* fiber_tramp starts sched_current() */
    ucontext_t *uc = calloc(1, sizeof *uc);
    uint8_t *stk = mmap(NULL, FIBER_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (stk == MAP_FAILED) return NULL;
    mprotect(stk, 4096, PROT_NONE);   /* guard page */
    getcontext(uc);
    uc->uc_stack.ss_sp = stk;
    uc->uc_stack.ss_size = FIBER_STACK;
    uc->uc_link = NULL;
    makecontext(uc, fiber_tramp, 0);
    return uc;
}
static void SwitchToFiber(void *f) {
    ucontext_t *from = running_uc;
    running_uc = f;
    swapcontext(from, f);
}
#endif
#endif

/* Guest KPCR layout (subset used by XDK code). */
#define KPCR_SIZE        0x300
#define KPCR_EXCEPTION   0x00
#define KPCR_STACKBASE   0x04
#define KPCR_STACKLIMIT  0x08
#define KPCR_SELF_TIB    0x18
#define KPCR_SELF_PCR    0x1C
#define KPCR_PRCB        0x20
#define KPCR_IRQL        0x24
#define KPCR_CURTHREAD   0x28   /* KPRCB starts here: CurrentThread */
#define KTHREAD_SIZE     0x200
#define KTHREAD_TLSDATA  0x28

enum { T_READY, T_DONE };

struct GThread {
    X86Context ctx;
    void *fiber;
    int state;
    uint32_t kthread, kpcr;
    uint32_t start, arg1, arg2, routine;
    uint32_t exit_status;
    void (*host_fn)(X86Context *c);
    GThread *next;
    void *bt[12];   /* RC_THREADDUMP: host backtrace at the last yield */
    int nbt;
};
static int threaddump = -1;

static void *main_fiber;
static GThread *threads, *current;
static LARGE_INTEGER qpf, qpc0;

static volatile uint64_t paused_100ns;   /* time spent in the in-game menu (menu.c) */
void sched_pause_add(uint64_t d) { paused_100ns += d; }
uint64_t sched_now_100ns(void) {
    LARGE_INTEGER t;
    if (!qpf.QuadPart) { QueryPerformanceFrequency(&qpf); QueryPerformanceCounter(&qpc0); }
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)(t.QuadPart - qpc0.QuadPart) * 1e7 / (double)qpf.QuadPart) - paused_100ns;
}

GThread *sched_current(void) { return current; }
X86Context *sched_current_ctx(void) { return current ? &current->ctx : NULL; }

/* Guest threads only switch when they wait; a thread that polls (input, timers) without waiting
 * would starve the others. Polling points call this to yield after 1 ms of continuous running. */
static uint64_t slice_start;
void sched_maybe_yield(void) {
    /* called on every MMIO read, kernel and HLE call: read the clock only every 32nd time (it was ~10% of the CPU
     * on a phone in busy scenes) */
    static uint32_t n;
    if (!current || (++n & 31)) return;
    uint64_t run = sched_now_100ns() - slice_start;
    if (run < 10000) return;
    /* Not inside an interrupt or DPC, as on the Xbox: the level (irql) is global here, and when the DPC thread paused in the
     * middle of one, the game's thread could not have its GPU interrupt serviced and froze for good (D3D 0x39AA30). A handler
     * that polls for another thread still gets out after 100 ms. */
    extern int kernel_irql(void);
    if (kernel_irql() >= 2 && run < 1000000) return;
    rc_sched_yield();
}
uint32_t sched_thread_object(GThread *t) { return t->kthread; }

static void WINAPI fiber_main(void *p) {
    GThread *t = p;
    X86Context *c = &t->ctx;
    if (t->host_fn) {
        t->host_fn(c);
        sched_exit_thread(0);
    }
    /* Guest call: routine(arg1, arg2) stdcall, or start(arg2) when there is no routine. */
    if (t->routine) {
        c->esp -= 4; WR32(c->esp, t->arg2);
        c->esp -= 4; WR32(c->esp, t->arg1);
        c->esp -= 4; WR32(c->esp, THREAD_EXIT_VA);
        x86_call_indirect(c, t->routine);
    } else {
        c->esp -= 4; WR32(c->esp, t->arg2);
        c->esp -= 4; WR32(c->esp, THREAD_EXIT_VA);
        x86_call_indirect(c, t->start);
    }
    sched_exit_thread(c->eax);
}
#ifndef _WIN32
static void fiber_tramp(void) { fiber_main(sched_current()); }
#endif

GThread *sched_create_thread(uint32_t start, uint32_t arg1, uint32_t arg2, uint32_t routine, uint32_t stack_size,
                             uint32_t tls_size, int suspended) {
    (void)suspended;
    GThread *t = calloc(1, sizeof *t);
    if (stack_size < 0x10000) stack_size = 0x10000;
    uint32_t stack = mem_alloc(stack_size, 0x1000);
    if (!stack) rt_fatal("no memory for thread stack");
    t->kthread = karea_alloc(KTHREAD_SIZE);
    t->kpcr = karea_alloc(KPCR_SIZE);
    WR8(t->kthread, 6); /* DISPATCHER_HEADER.Type = ThreadObject */
    WR8(t->kthread + 2, KTHREAD_SIZE / 4);
    if (tls_size) {
        uint32_t tls = mem_alloc(tls_size + 16, 16);
        WR32(t->kthread + KTHREAD_TLSDATA, tls);
    }
    WR32(t->kpcr + KPCR_EXCEPTION, 0xFFFFFFFF);
    WR32(t->kpcr + KPCR_STACKBASE, stack + stack_size);
    WR32(t->kpcr + KPCR_STACKLIMIT, stack);
    WR32(t->kpcr + KPCR_SELF_TIB, t->kpcr);
    WR32(t->kpcr + KPCR_SELF_PCR, t->kpcr);
    WR32(t->kpcr + KPCR_PRCB, t->kpcr + KPCR_CURTHREAD);
    WR32(t->kpcr + KPCR_CURTHREAD, t->kthread);
    t->ctx.esp = stack + stack_size - 16;
    t->ctx.fs_base = t->kpcr;
    t->ctx.fcw = 0x027F;
    t->ctx.mxcsr = 0x1F80;
    t->start = start;
    t->arg1 = arg1;
    t->arg2 = arg2;
    t->routine = routine;
    t->fiber = CreateFiber(256 * 1024, fiber_main, t);
    if (!t->fiber) rt_fatal("CreateFiber failed");
    /* append to keep creation order */
    GThread **pp = &threads;
    while (*pp) pp = &(*pp)->next;
    *pp = t;
    LOG("[sched] thread %08X start=%08X routine=%08X stack=%08X+%X\n", t->kthread, start, routine, stack, stack_size);
    return t;
}

GThread *sched_create_host_thread(void (*fn)(X86Context *c)) {
    GThread *t = sched_create_thread(0, 0, 0, 0, 0x10000, 0, 0);
    t->host_fn = fn;
    return t;
}

void guest_call(X86Context *c, uint32_t va, int nargs, const uint32_t *args) {
    for (int i = nargs - 1; i >= 0; i--) { c->esp -= 4; WR32(c->esp, args[i]); }
    c->esp -= 4;
    WR32(c->esp, THREAD_EXIT_VA);
    x86_call_indirect(c, va);
}

void rc_sched_yield(void) {
#ifdef _WIN32
    if (threaddump > 0 && current) current->nbt = RtlCaptureStackBackTrace(1, 12, current->bt, NULL);
#endif
    SwitchToFiber(main_fiber);
}

_Noreturn void sched_exit_thread(uint32_t status) {
    current->state = T_DONE;
    current->exit_status = status;
    WR32(current->kthread + 4, 1); /* SignalState: thread objects signal on exit */
    LOG("[sched] thread %08X exited (%u)\n", current->kthread, status);
    SwitchToFiber(main_fiber);
    rt_fatal("dead thread resumed");
}

/* A round in which every thread only polled (waits, the frame-end wait) takes a few microseconds; then the host
 * thread sleeps a quarter millisecond instead of spinning a whole core (heat and battery on phones, and the frame
 * pacing does not need more: the game clock has 1 ms steps). RC_NOIDLE=1 keeps the old spin. */
#ifdef _WIN32
static void idle_sleep(void) {
    static HANDLE timer;
    static int init;
    if (!init) {
        init = 1;
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                       TIMER_ALL_ACCESS);
    }
    if (!timer) { Sleep(0); return; }
    LARGE_INTEGER due;
    due.QuadPart = -2500;   /* 250 us, relative, 100 ns units */
    if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, INFINITE);
}
#else
#include <time.h>
static void idle_sleep(void) {
    struct timespec ts = {0, 250000};
    nanosleep(&ts, NULL);
}
#endif

#ifdef __ANDROID__
static GThread *last_run;
#endif
#ifdef _WIN32
/* A guest thread that spins in memory never comes back to the scheduler and the game freezes for good. After 5 s without a
 * round, say once in the log where it is: host return addresses (llvm-symbolizer, base 0x140000000) and the GPU's state. */
static volatile uint32_t sched_rounds;
static DWORD WINAPI watchdog(void *guest_thread) {
    extern void nv2a_hang_dump(void);
    extern int menu_is_open(void), kernel_irql(void);
    extern uint32_t kernel_irq_pending(void);
    uint32_t last = 0; int stuck = 0;
    for (;;) {
        Sleep(1000);
        if (sched_rounds != last || menu_is_open()) { last = sched_rounds; stuck = 0; continue; }
        if (++stuck != 5) continue;
        GThread *t = current;
        LOG("[watchdog] thread %08X (start %08X) has run for 5 s without a pause: frozen? irql %d, interrupts waiting %X\n",
            t ? t->kthread : 0, t ? t->start : 0, kernel_irql(), kernel_irq_pending());
        nv2a_hang_dump();
        DWORD64 pc[24]; int n = 0;
        CONTEXT c; c.ContextFlags = CONTEXT_FULL;
        SuspendThread(guest_thread);   /* no LOG until it runs again: it may hold the log's lock */
        if (GetThreadContext(guest_thread, &c))
            while (n < 24 && c.Rip) {
                DWORD64 base, est; void *hd;
                pc[n++] = c.Rip;
                PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, NULL);
                if (!f) break;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &hd, &est, NULL);
            }
        ResumeThread(guest_thread);
        char buf[512]; int k = 0;
        for (int i = 0; i < n; i++) k += snprintf(buf + k, sizeof buf - k, " +%llX", (unsigned long long)(pc[i] - (uintptr_t)GetModuleHandleA(NULL)));
        LOG("[watchdog]   host:%s\n", buf);
    }
}
#endif

void sched_run(void) {
#ifdef _WIN32
    {
        HANDLE me = NULL;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, 0, FALSE, DUPLICATE_SAME_ACCESS))
            CloseHandle(CreateThread(NULL, 0, watchdog, me, 0, NULL));
    }
#endif
    sched_now_100ns(); /* start the clock */
    int idle_ok = !(getenv("RC_NOIDLE") && *getenv("RC_NOIDLE") == '1');
    main_fiber = ConvertThreadToFiber(NULL);
    for (;;) {
        int alive = 0;
        uint64_t round_start = sched_now_100ns();
#ifdef _WIN32
        sched_rounds++;
#endif
        for (GThread *t = threads; t; t = t->next) {
            if (t->state == T_DONE) continue;
            alive = 1;
#ifdef __ANDROID__
            {   /* the in-game menu (menu.c) runs on the thread that flipped: the others wait */
                extern int menu_is_open(void);
                static GThread *menu_thread;
                if (!menu_is_open()) menu_thread = NULL;
                else if (!menu_thread) menu_thread = last_run;
                if (menu_thread && t != menu_thread) continue;
            }
            last_run = t;
#endif
            current = t;
            slice_start = sched_now_100ns();
            SwitchToFiber(t->fiber);
            current = NULL;
            {   /* RC_SLICELOG=<ms>: log guest slices longer than ms (threads that do not reach a yield point) */
                static int slicelog = -1;
                if (slicelog < 0) { const char *e = getenv("RC_SLICELOG"); slicelog = e ? atoi(e) : 0; }
                uint64_t d = sched_now_100ns() - slice_start;
                if (slicelog && d >= (uint64_t)slicelog * 10000)
                    LOG("[sched] thread %08X ran %.1f ms without yielding (t=%.1f s)\n", t->kthread, d / 1e4,
                        sched_now_100ns() / 1e7);
            }
        }
        if (!alive) return;
        {   /* RC_THREADDUMP=<s>: every s seconds, each guest thread's esp and the guest return addresses on its stack */
            static int period = -1; static uint64_t next;
            if (period < 0) { const char *e = getenv("RC_THREADDUMP"); period = e ? atoi(e) : 0; threaddump = period; }
            uint64_t now = sched_now_100ns();
            if (period && now >= next) {
                if (next) for (GThread *t = threads; t; t = t->next) {
                    if (t->state == T_DONE) continue;
                    char buf[512];
                    int k = snprintf(buf, sizeof buf, "[threads] %08X start %05X esp %08X:", t->kthread, t->start, t->ctx.esp);
                    for (uint32_t a = t->ctx.esp, m = 0; a < t->ctx.esp + 0x800 && m < 14; a += 4) {
                        uint32_t v = RD32(a);
                        if (v >= 0x11005 && v < 0x3B3000 && g_mem[v - 5] == 0xE8) { k += snprintf(buf + k, sizeof buf - k, " %X", v); m++; }
                    }
                    LOG("%s\n", buf);
                    k = snprintf(buf, sizeof buf, "[threads]   host:");
                    for (int i = 0; i < t->nbt && k < 480; i++)
                        k += snprintf(buf + k, sizeof buf - k, " +%llX",
                                      (unsigned long long)((uintptr_t)t->bt[i] - (uintptr_t)GetModuleHandleA(NULL)));
                    LOG("%s\n", buf);
                }
                next = now + (uint64_t)period * 10000000ull;
            }
        }
#ifdef __ANDROID__
        extern int menu_is_open(void);
        if (!menu_is_open())
#endif
        kernel_poll();
#ifndef _WIN32
        linux_pump_events();   /* SDL events belong to this (main) thread; the Windows build has a window thread */
#endif
#ifdef __ANDROID__
        android_pad_poll();   /* SDL may call into Java: only from this (the thread's own) stack */
        if (g_android_relaunch) android_relaunch();
#endif
        uint64_t round_len = sched_now_100ns() - round_start;
        if (idle_ok && round_len < 400) idle_sleep();   /* < 40 us: nothing but polling */
        else Sleep(0);
        {   /* RC_ROUNDLOG=1: scheduler rounds per second, idle sleeps, round length histogram */
            static int on = -1; static uint64_t next, n, idle, h[6];
            if (on < 0) on = getenv("RC_ROUNDLOG") != NULL;
            if (on) {
                n++; idle += round_len < 400;
                h[round_len < 100 ? 0 : round_len < 400 ? 1 : round_len < 1000 ? 2 : round_len < 10000 ? 3 : round_len < 50000 ? 4 : 5]++;
                uint64_t now = sched_now_100ns();
                if (now >= next) {
                    if (next) LOG("[sched] %llu rounds/s, %llu idle; <10us %llu <40us %llu <100us %llu <1ms %llu <5ms %llu more %llu\n",
                                  n / 5, idle / 5, h[0], h[1], h[2], h[3], h[4], h[5]);
                    next = now + 50000000; n = idle = 0; memset(h, 0, sizeof h);
                }
            }
        }
    }
}

#ifdef __ANDROID__
volatile int g_android_relaunch;
#endif

void sched_sleep_until(uint64_t t100ns) {
    while (sched_now_100ns() < t100ns) rc_sched_yield();
}
