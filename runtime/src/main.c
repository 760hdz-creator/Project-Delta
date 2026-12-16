/* Project Delta runtime entry: map memory, load default.xbe, start the entry thread. */
#include <windows.h>
#include <mmsystem.h>
#include <setjmp.h>
#include <stdlib.h>
#include "rt.h"
#ifdef __ANDROID__
#include <SDL3/SDL_main.h>   /* SDLActivity calls SDL_main in libmain.so */
#endif

typedef struct { uint32_t va; GuestFunc fn; } FuncEntry;
extern const FuncEntry g_functable[];
extern const uint32_t g_functable_count;

static FILE *g_missed;

static GuestFunc lookup(uint32_t va) {
    uint32_t lo = 0, hi = g_functable_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (g_functable[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return (lo < g_functable_count && g_functable[lo].va == va) ? g_functable[lo].fn : NULL;
}

void x86_spin(void) { sched_maybe_yield(); }

void x86_unimpl(X86Context *c, uint32_t va, const char *what) {
    rt_fatal("unimplemented at %08X: %s (esp %08X, [esp] %08X)", va, what, c->esp, RD32(c->esp));
}

void x86_call_indirect(X86Context *c, uint32_t va) {
    if (kernel_call(c, va)) return;
    if (dsound_vcall(c, va)) return;
    GuestFunc f = lookup(va);
    if (!f) {
        if (va == 0) {   /* null function pointer: registers and the guest stack for diagnosis */
            LOG("[rt] call 0: eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X\n", c->eax, c->ecx,
                c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
            for (int i = 0; i < 16; i++) LOG("[rt]   [esp+%02X] %08X\n", i * 4, RD32(c->esp + i * 4));
            if (getenv("RC_NULLDUMP")) {   /* esi's dwords, and any string one or two pointers away (object, linker) */
                for (uint32_t i = 0; i < 0x100; i += 4) {
                    uint32_t v = RD32(c->esi + i), w = v >= 0x10000 && v < 0x20000000u ? RD32(v) : 0;
                    char s[2][64] = {"", ""};
                    uint32_t ps[2] = {v, w};
                    for (int j = 0; j < 2; j++)
                        if (ps[j] >= 0x10000 && ps[j] < 0x20000000u)
                            for (int k = 0; k < 63 && RD8(ps[j] + k) >= 0x20 && RD8(ps[j] + k) < 0x7F; k++) s[j][k] = (char)RD8(ps[j] + k);
                    LOG("[rt]   esi+%02X %08X [%s] -> %08X [%s]\n", i, v, s[0], w, s[1]);
                }
            }
            const char *d = getenv("RC_DUMP");   /* RC_DUMP=<hex va>,<hex len>: guest memory at the fatal */
            uint32_t a, n;
            if (d && sscanf(d, "%x,%x", &a, &n) == 2)
                for (uint32_t i = 0; i < n; i += 16)
                    LOG("[rt]   %08X: %08X %08X %08X %08X\n", a + i, RD32(a + i), RD32(a + i + 4), RD32(a + i + 8),
                        RD32(a + i + 12));
        }
        if (g_missed && va) { fprintf(g_missed, "%X\n", va); fflush(g_missed); }
        rt_fatal("indirect call to unlifted %08X (return %08X); added to out/missed_targets.txt", va, RD32(c->esp));
    }
    f(c);
}

/* `jmp reg/mem`: an EH continuation (x86rt.h X86Landing) or a tail jump to a function. */
void x86_jmp_indirect(X86Context *c, uint32_t va) {
    int owned = 0;
    for (X86Landing *L = c->landing; L; L = L->prev) {
        for (uint32_t i = 0; i < L->nconts; i++) {
            if (L->conts[i] != va) continue;
            owned = 1;
            if (c->ebp != L->esp0 - 4) break;
            if (getenv("RC_EHLOG")) LOG("[eh] continue at %08X (esp %08X ebp %08X)\n", va, c->esp, c->ebp);
            if (L->ctx != c) {   /* the jump ran on a copied context: hand the registers to the pad's */
                X86Context *d = L->ctx;
                d->eax = c->eax; d->ecx = c->ecx; d->edx = c->edx; d->ebx = c->ebx;
                d->esp = c->esp; d->ebp = c->ebp; d->esi = c->esi; d->edi = c->edi;
            }
            L->target = va;
            longjmp(L->buf, 1);
        }
    }
    if (owned) rt_fatal("EH continuation %08X: no landing pad with ebp %08X", va, c->ebp);
    x86_call_indirect(c, va);
}

void x86_int(X86Context *c, uint32_t va, uint32_t vector) {
    if (vector == 3) { LOG("[rt] int3 at %08X ignored\n", va); c->esp += 0; return; }
    rt_fatal("int %u at %08X", vector, va);
}
uint32_t x86_in(X86Context *c, uint32_t port, int size) {
    static uint32_t logged[16];
    static int nlogged;
    (void)c;
    if (port == 0x80C0) {
        /* ACPI GPIO input: bit 5 = the video field the encoder is scanning. The XDK 5849 D3D vblank ISR (0x3A2AC9)
         * stores it at device+0x1DF8; GetDisplayFieldStatus (0x396FB0) reports it, and XMV starts a movie only on an
         * even field (0x2D3A33). A constant value left movies black unless the first poll happened to see 0. */
        extern volatile uint32_t g_vblanks;
        return (g_vblanks & 1) << 5;
    }
    for (int i = 0; i < nlogged; i++) if (logged[i] == port) return 0;
    if (nlogged < 16) logged[nlogged++] = port;
    LOG("[rt] in port %X size %d (logged once)\n", port, size);
    return 0;
}
void x86_out(X86Context *c, uint32_t port, uint32_t v, int size) { (void)c; LOG("[rt] out port %X = %X size %d\n", port, v, size); }
uint32_t x86_eflags_id;
void x86_cpuid(uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx) {
    switch (*eax) {
    case 0: *eax = 2; *ebx = 0x756E6547; *edx = 0x49656E69; *ecx = 0x6C65746E; break;   /* "GenuineIntel" */
    case 1: *eax = 0x0683; *ebx = 0; *ecx = 0; *edx = 0x0383F9FF; break;                /* family 6 model 8: MMX SSE */
    case 2: *eax = 0x03020101; *ebx = 0; *ecx = 0; *edx = 0x0C040841; break;            /* cache descriptors */
    default: *eax = *ebx = *ecx = *edx = 0; break;
    }
}
uint64_t x86_rdtsc(X86Context *c) { (void)c; return sched_now_100ns() * 733 / 10; /* 733 MHz */ }
int rc_widescreen(void) { const char *e = getenv("RC_WIDESCREEN"); return !(e && *e == '0'); }

/* Field of view (RC_FOV = horizontal degrees on a 16:9 screen, 96 to 130; unset: the game's 95.6, its "85"). Both axes
 * widen by the same tangent factor. x: the game's half angle. The world is 85; the first-person weapon (exactly 84) keeps
 * its size, the shadow projectors (40 and less) keep their detail, and a scope's zoom gets less of it the closer it is. */
static double fov_zoom(double x) {
    extern volatile int g_set_gen;
    static int gen = -1;
    static double k = 1;
    if (gen != g_set_gen) {
        const char *e = getenv("RC_FOV");
        double d = e ? atof(e) : 0;
        gen = g_set_gen;
        k = d >= 96 && d <= 130 ? tan(d * 3.14159265358979 / 360) / tan(0.83449) : 1;
    }
    double deg = x * 360 / 3.14159265358979, t = (deg - 45) / 40;
    if (k == 1 || t <= 0 || fabs(deg - 84) < 0.02) return 1;
    return 1 + (k - 1) * (t > 1 ? 1 : t);
}

/* Every x87 fptan of the game comes here (recomp/lift.py), with its address. RC_TANLOG=1 logs the sites in use
 * (to find the camera FOV ones). */
double rc_fptan(double x, uint32_t va) {
    static int log = -1;
    if (log < 0) log = getenv("RC_TANLOG") != NULL;
    if (log) {
        static uint32_t sites[64], counts[64];
        static uint64_t calls;
        int i;
        for (i = 0; i < 64 && sites[i] && sites[i] != va; i++) {}
        if (i < 64) { sites[i] = va; if (counts[i]++ < 3) LOG("[tan] %06X x %.5f (fov %.2f)\n", va, x, x * 360 / 3.14159265358979); }
        if (va == 0x136CC1u || va == 0x136D46u) {   /* each projection in use: vertical and horizontal angle, when first seen */
            static float seen[256][2], vert; static int ns;
            if (va == 0x136CC1u) vert = (float)x;
            else {
                int k = 0;
                while (k < ns && !(fabsf(seen[k][0] - vert) < 2e-3f && fabsf(seen[k][1] - (float)x) < 2e-3f)) k++;
                if (k == ns && ns < 256) {
                    seen[ns][0] = vert; seen[ns++][1] = (float)x;
                    LOG("[tan] projection %d: vertical %.2f horizontal %.2f degrees, call %llu\n", ns, vert * 360 / 3.14159265, x * 360 / 3.14159265, (unsigned long long)calls);
                }
            }
        }
        if (calls >= 30000 && calls < 30040) LOG("[tan] call %llu: %06X x %.5f\n", (unsigned long long)calls, va, x);
        if (++calls % 20000 == 0)
            for (i = 0; i < 64 && sites[i]; i++) LOG("[tan] %06X: %u calls\n", sites[i], counts[i]);
    }
    /* the camera's projection (UE2 FPerspectiveMatrix at 0x136CB1): 0x136D46 = horizontal, 0x136CC1 = vertical half
     * angle. Wider tangent = wider view on that axis (ultrawide hor+, gpu_vulkan.c g_wide_kx / ky). Every scene goes
     * through it: the world, the sky, the first-person weapon (84 degrees, x = y) and the shadow projectors (their
     * texture is rendered and projected with the same matrix, so they stay right). */
    extern volatile float g_wide_kx, g_wide_ky;
    static double zoom = 1;   /* vertical first, then horizontal, for each projection */
    if (va == 0x136CC1u) zoom = fov_zoom(x);
    if (va == 0x136D46u) return tan(x) * g_wide_kx * zoom;
    if (va == 0x136CC1u) return tan(x) * g_wide_ky * zoom;
    return tan(x);
}

double x87_load80(uint32_t a) {
    uint64_t mant = RD64(a);
    uint16_t se = RD16(a + 8);
    int exp = se & 0x7FFF;
    double sign = (se & 0x8000) ? -1.0 : 1.0;
    if (exp == 0 && mant == 0) return sign * 0.0;
    if (exp == 0x7FFF) return (mant << 1) ? NAN : sign * INFINITY;
    return sign * ldexp((double)mant, exp - 16383 - 63);
}

void x87_store80(uint32_t a, double v) {
    uint16_t se = signbit(v) ? 0x8000 : 0;
    uint64_t mant = 0;
    if (isnan(v)) { se |= 0x7FFF; mant = 0xC000000000000000ull; }
    else if (isinf(v)) { se |= 0x7FFF; mant = 0x8000000000000000ull; }
    else if (v != 0) {
        int e;
        double m = frexp(fabs(v), &e);
        mant = (uint64_t)ldexp(m, 64);
        se |= (uint16_t)(e - 1 + 16383);
    }
    WR64(a, mant);
    WR16(a + 8, se);
}

#ifdef _WIN32
static LONG WINAPI crash_report(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    uintptr_t addr = r->NumberParameters >= 2 ? (uintptr_t)r->ExceptionInformation[1] : 0;
    HMODULE base = GetModuleHandleA(NULL);
    LOG("FATAL: host exception %08lX at +%llX, data %p (guest %08llX)\n", r->ExceptionCode,
        (unsigned long long)((uintptr_t)r->ExceptionAddress - (uintptr_t)base), (void *)addr,
        (unsigned long long)(addr - (uintptr_t)g_mem));
    uintptr_t *sp = (uintptr_t *)ep->ContextRecord->Rsp;
    MEMORY_BASIC_INFORMATION mbi;
    VirtualQuery(sp, &mbi, sizeof mbi);
    uintptr_t *end = (uintptr_t *)((uint8_t *)mbi.BaseAddress + mbi.RegionSize);
    LOG("FATAL: stack:");
    for (int i = 0, n = 0; sp + i < end && n < 24; i++) {
        uintptr_t v = sp[i];
        if (v > (uintptr_t)base && v < (uintptr_t)base + 0x2000000) { LOG(" +%llX", (unsigned long long)(v - (uintptr_t)base)); n++; }
    }
    LOG("\n");
    ExitProcess(3);
}

/* Sees every exception before its own handlers do: only real faults end the game here. Software exceptions (bit 29: a C++
 * throw E06D7363, .NET, ...) come from DLLs (driver, overlays, audio) that mostly catch them themselves; one that nobody
 * catches still reaches crash_report through the unhandled filter. */
static LONG WINAPI crash_handler(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_SINGLE_STEP && (ep->ContextRecord->Dr6 & 7)) {   /* RC_HWWATCH hit */
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 400) {
            uint32_t va = (uint32_t)strtoul(getenv("RC_HWWATCH"), NULL, 16);
            extern uint32_t nv2a_pb_get(void);
            LOG("[hwwatch] %08X (DR6 %llX) = %08X at +%llX (t=%.2f s, pusher get %08X)\n", va,
                (unsigned long long)(ep->ContextRecord->Dr6 & 7), RD32(va),
                (unsigned long long)(ep->ContextRecord->Rip - (uintptr_t)GetModuleHandleA(NULL)), sched_now_100ns() / 1e7,
                nv2a_pb_get());
        }
        ep->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (r->ExceptionCode < 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;   /* debug prints etc. */
    if (r->ExceptionCode & 0x20000000u) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 5) {
            char mod[MAX_PATH] = "?";
            HMODULE m = NULL;
            /* a C++ throw: the thrower's image base is the 4th parameter; the address itself is in KERNELBASE */
            if (r->ExceptionCode == 0xE06D7363u && r->NumberParameters >= 4) m = (HMODULE)r->ExceptionInformation[3];
            if (m) GetModuleFileNameA(m, mod, sizeof mod);
            const char *b = strrchr(mod, '\\');
            LOG("[rt] exception %08lX in %s, left to its own handler\n", r->ExceptionCode, b ? b + 1 : mod);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return crash_report(ep);
}

static HANDLE g_main_thread;

/* RC_HWWATCH=<guest va>: hardware write watchpoints (DR0-2, 4 bytes) on the main thread for a RAM address and its
 * 0x80000000 / 0xF0000000 mirrors; each write logs the host address of the lifted code that did it (debug: find
 * writers that use computed addresses). */
static DWORD WINAPI hwwatch_set(void *p) {
    (void)p;
    uint32_t va = (uint32_t)strtoul(getenv("RC_HWWATCH"), NULL, 16) & 0x0FFFFFFCu;
    SuspendThread(g_main_thread);
    CONTEXT ctx = {.ContextFlags = CONTEXT_DEBUG_REGISTERS};
    GetThreadContext(g_main_thread, &ctx);
    ctx.Dr0 = (DWORD64)(uintptr_t)(g_mem + va);
    ctx.Dr1 = (DWORD64)(uintptr_t)(g_mem + (va | 0x80000000u));
    ctx.Dr2 = (DWORD64)(uintptr_t)(g_mem + (va | 0xF0000000u));
    /* L0-L2 enabled; each: write (01), 4 bytes (11) */
    ctx.Dr7 = (ctx.Dr7 & ~0xFFF003Full) | 0x15ull | (0xDDDull << 16);
    SetThreadContext(g_main_thread, &ctx);
    ResumeThread(g_main_thread);
    LOG("[hwwatch] watching %08X and mirrors\n", va);
    return 0;
}

/* RC_PROF=<start s>: sample the main thread every ~1 ms for 10 s; writes "rip caller caller2" (RVAs) per sample to
 * out/prof.txt (debug: aggregate with llvm-nm symbols). */
static DWORD WINAPI profiler(void *p) {
    Sleep((DWORD)(uintptr_t)p * 1000);
    FILE *f = fopen("out/prof.txt", "w");
    if (!f) return 0;
    timeBeginPeriod(1);
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    for (int n = 0; n < 10000; n++) {
        Sleep(1);
        if (SuspendThread(g_main_thread) == (DWORD)-1) break;
        CONTEXT ctx = {.ContextFlags = CONTEXT_FULL};
        GetThreadContext(g_main_thread, &ctx);
        uintptr_t got[2] = {0, 0};
        uintptr_t *sp = (uintptr_t *)ctx.Rsp;
        for (int i = 0, k = 0; i < 64 && k < 2; i++)
            if (sp[i] > base && sp[i] < base + 0x2000000) got[k++] = sp[i] - base;
        ResumeThread(g_main_thread);
        fprintf(f, "%llX %llX %llX\n", (unsigned long long)(ctx.Rip - base), (unsigned long long)got[0],
                (unsigned long long)got[1]);
    }
    fclose(f);
    LOG("[prof] done: out/prof.txt\n");
    return 0;
}

static DWORD WINAPI watchdog(void *p) {
    DWORD secs = (DWORD)(uintptr_t)p;
    for (int sample = 0; sample < 60; sample++) {   /* 60 samples, 50 ms apart */
        Sleep(sample ? 50 : secs * 1000);
        SuspendThread(g_main_thread);
        CONTEXT ctx = {.ContextFlags = CONTEXT_FULL};
        GetThreadContext(g_main_thread, &ctx);
        HMODULE base = GetModuleHandleA(NULL);
        LOG("[watchdog] sample %d rip +%llX stack:", sample, (unsigned long long)(ctx.Rip - (uintptr_t)base));
        uintptr_t *sp = (uintptr_t *)ctx.Rsp;
        MEMORY_BASIC_INFORMATION mbi; VirtualQuery(sp, &mbi, sizeof mbi);
        uintptr_t *end = (uintptr_t *)((uint8_t *)mbi.BaseAddress + mbi.RegionSize);
        for (int i = 0, n = 0; sp + i < end && n < 20; i++) {
            uintptr_t v = sp[i];
            if (v > (uintptr_t)base && v < (uintptr_t)base + 0x2000000) { LOG(" +%llX", (unsigned long long)(v - (uintptr_t)base)); n++; }
        }
        LOG("\n");
        /* RC_PEEK="va,len;*ptr_va+off,len": guest memory hex dumps (sample 0); '*' dereferences a guest pointer. */
        const char *pk = sample ? NULL : getenv("RC_PEEK");
        while (pk && *pk) {
            int deref = *pk == '*';
            char *e;
            uint32_t va = (uint32_t)strtoul(pk + deref, &e, 16), off = 0, len = 0x40;
            if (deref) va = RD32(va);
            if (*e == '+') off = (uint32_t)strtoul(e + 1, &e, 16);
            if (*e == ',') len = (uint32_t)strtoul(e + 1, &e, 16);
            va += off;
            for (uint32_t i = 0; i < len; i += 16) {
                LOG("[peek] %08X:", va + i);
                for (uint32_t j = 0; j < 16 && i + j < len; j += 4) LOG(" %08X", RD32(va + i + j));
                LOG("\n");
            }
            pk = strchr(e, ';');
            if (pk) pk++;
        }
        ResumeThread(g_main_thread);
    }
    ExitProcess(4);
}


/* settings.ini [settings] (written by the launcher): RC_* keys become environment variables unless already set,
 * so the env still overrides for tests. */
static void load_settings(void) {
    wchar_t ini[MAX_PATH], buf[8192];
    if (!GetFullPathNameW(L"settings.ini", MAX_PATH, ini, NULL)) return;
    DWORD n = GetPrivateProfileSectionW(L"settings", buf, 8192, ini);
    for (wchar_t *p = buf; p < buf + n && *p; p += wcslen(p) + 1) {
        wchar_t *eq = wcschr(p, L'=');
        if (!eq || wcsncmp(p, L"RC_", 3)) continue;
        *eq = 0;
        if (!_wgetenv(p)) _wputenv_s(p, eq + 1);
        *eq = L'=';
    }
}
#else
/* Linux: SIGSEGV/SIGBUS/SIGILL/SIGFPE report the faulting guest address (on an alternate stack: a fiber's stack
 * may be the thing that overflowed), the same FATAL line as Windows. */
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <execinfo.h>
static void crash_handler(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    uintptr_t addr = (uintptr_t)si->si_addr;
#ifdef __aarch64__
    void *pc = (void *)uc->uc_mcontext.pc;
#else
    void *pc = (void *)uc->uc_mcontext.gregs[REG_RIP];
#endif
    LOG("FATAL: host signal %d at %p, data %p (guest %08llX)\n", sig, pc,
        (void *)addr, (unsigned long long)(addr - (uintptr_t)g_mem));
    void *bt[24];
    int n = backtrace(bt, 24);
    backtrace_symbols_fd(bt, n, 2);
    _exit(3);
}
static void crash_handler_install(void) {
    static uint8_t alt[256 * 1024];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}


/* settings.ini [settings]: RC_* keys become environment variables unless already set (as on Windows). */
static void load_settings(void) {
    FILE *f = fopen("settings.ini", "r");
    if (!f) return;
    char line[1024];
    int in_settings = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line, *e = line + strlen(line);
        while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '[') { in_settings = !strncasecmp(s, "[settings]", 10); continue; }
        char *eq = strchr(s, '=');
        if (!in_settings || !eq || strncmp(s, "RC_", 3)) continue;
        *eq = 0;
        if (!getenv(s)) setenv(s, eq + 1, 0);
    }
    fclose(f);
}
#endif

/* Debug lifts (lift.py with RC_LIFT_FNCOUNT=1) call this at every function entry. RC_FNCOUNT=<t1>,<t2> (guest
 * seconds) counts the calls in that window and writes out/fncount.txt (va count, most called first). */
void rc_fncount(uint32_t va) {
    static uint32_t keys[1 << 16], vals[1 << 16];
    static double t1 = -1, t2;
    static int done;
    if (t1 < 0) {
        const char *e = getenv("RC_FNCOUNT");
        if (!e || sscanf(e, "%lf,%lf", &t1, &t2) != 2) { t1 = 1e30; t2 = 0; }
    }
    if (done) return;
    double now = sched_now_100ns() / 1e7;
    if (now < t1) return;
    if (now >= t2) {
        done = 1;
        FILE *f = fopen("out/fncount.txt", "w");
        if (!f) return;
        for (int i = 0; i < (1 << 16); i++) if (keys[i]) fprintf(f, "%X %u\n", keys[i], vals[i]);
        fclose(f);
        LOG("[fncount] written (%.1f..%.1f s)\n", t1, t2);
        return;
    }
    uint32_t h = (va * 2654435761u) >> 16;
    while (keys[h] && keys[h] != va) h = (h + 1) & 0xFFFF;
    keys[h] = va;
    vals[h]++;
}
void updater_start(void);
int main(int argc, char **argv) {
    const char *xbe = argc > 1 ? argv[1] : "game/default.xbe";
#ifdef _WIN32
    if (argc <= 1 && GetFileAttributesA(xbe) == INVALID_FILE_ATTRIBUTES) {   /* installed: run from the exe's folder */
        char dir[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, dir, MAX_PATH);
        while (n && dir[n - 1] != '\\') n--;
        if (n) { dir[n - 1] = 0; SetCurrentDirectoryA(dir); }
    }
#elif defined(__ANDROID__)
    android_start();   /* sdl_plat.c: the app's files folder, log to out/delta.log, window (on the main stack) */
    linux_set_argv(argv);
#else
    if (argc <= 1 && GetFileAttributesA(xbe) == INVALID_FILE_ATTRIBUTES) {   /* installed: run from the exe's folder */
        char dir[MAX_PATH];
        ssize_t n = readlink("/proc/self/exe", dir, sizeof dir - 1);
        while (n > 0 && dir[n - 1] != '/') n--;
        if (n > 1) { dir[n - 1] = 0; if (chdir(dir)) {} }
    }
    linux_set_argv(argv);
#endif
    load_settings();
#ifdef __ANDROID__
    setenv("RC_SCALE", "2", 0);   /* phone defaults (settings.ini in the files folder overrides) */
#endif
    CreateDirectoryA("out", NULL);
#ifndef _WIN32
    /* installed: delta.sh sends stderr to out/delta.log */
    updater_start();
    crash_handler_install();
    g_missed = fopen("out/missed_targets.txt", "a");
#else
    if (!GetConsoleWindow() && (GetStdHandle(STD_ERROR_HANDLE) == NULL ||
                                GetStdHandle(STD_ERROR_HANDLE) == INVALID_HANDLE_VALUE))
        freopen("out\\delta.log", "w", stderr);   /* installed build (windows subsystem): log to a file */
    updater_start();   /* updater.c: forge release check (installed builds only) */
    ULONG guarantee = 0x10000;
    SetThreadStackGuarantee(&guarantee);
    AddVectoredExceptionHandler(1, crash_handler);
    SetUnhandledExceptionFilter(crash_report);
    if (getenv("RC_TESTEXC")) RaiseException((DWORD)strtoul(getenv("RC_TESTEXC"), NULL, 16), 0, 0, NULL);   /* debug */
    g_missed = fopen("out/missed_targets.txt", "a");
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    if (getenv("RC_PROF")) CreateThread(NULL, 0, profiler, (void *)(uintptr_t)atoi(getenv("RC_PROF")), 0, NULL);
    if (getenv("RC_WATCHDOG")) CreateThread(NULL, 0, watchdog, (void *)(uintptr_t)atoi(getenv("RC_WATCHDOG")), 0, NULL);
#endif
    mem_init();
    if (getenv("RC_HWWATCH")) WaitForSingleObject(CreateThread(NULL, 0, hwwatch_set, NULL, 0, NULL), INFINITE);
    kernel_init();
    uint32_t entry = xbe_load(xbe);
    LOG("[rt] g_mem %p, entry %08X, kernel thunk %08X\n", g_mem, entry, g_kernel_thunk);
    /* The kernel calls the XBE entry point with no arguments on the initial thread. */
    sched_create_thread(entry, 0, 0, 0, g_xbe_stack < 0x40000 ? 0x40000 : g_xbe_stack, 0, 0);
    sched_run();
    LOG("[rt] all guest threads exited\n");
    return 0;
}
