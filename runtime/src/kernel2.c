/* xboxkrnl exports THUG imports beyond the Project Gauntlet set (kernel.c). Registered by kernel2_register. */
#include <windows.h>
#include <ctype.h>
#include "rt.h"

#define STATUS_SUCCESS                0x00000000u
#define STATUS_INVALID_HANDLE         0xC0000008u
#define STATUS_INVALID_DEVICE_REQUEST 0xC0000010u
#define STATUS_NO_MEMORY              0xC0000017u
#define STATUS_NOT_IMPLEMENTED        0xC0000002u
#define STATUS_MUTANT_NOT_OWNED       0xC0000046u

#define K(name) static uint32_t k_##name(X86Context *c)

enum { MutantObject = 2 };

/* ---- I/O manager: device objects for the XPP (USB peripheral) driver. No IRPs are ever queued here. */
K(IoCreateDevice) {
    /* (DriverObject, DeviceExtensionSize, DeviceName, DeviceType, Exclusive, *DeviceObject) */
    uint32_t ext = ARG(1), d = mem_alloc(0x60 + ext, 16);
    if (!d) return STATUS_NO_MEMORY;
    WR16(d + 0x00, 3);                     /* IO_TYPE_DEVICE */
    WR16(d + 0x02, (uint16_t)(0x60 + ext));
    WR32(d + 0x04, 1);                     /* ReferenceCount */
    WR32(d + 0x08, ARG(0));                /* DriverObject */
    WR32(d + 0x0C, d);                     /* MountedOrSelfDevice */
    WR32(d + 0x18, ext ? d + 0x60 : 0);    /* DeviceExtension */
    WR8(d + 0x1C, (uint8_t)ARG(3));        /* DeviceType */
    WR8(d + 0x1E, 1);                      /* StackSize */
    WR32(d + 0x20, 512);                   /* SectorSize */
    WR32(ARG(5), d);
    return STATUS_SUCCESS;
}
K(IoDeleteSymbolicLink) { return STATUS_SUCCESS; }
K(IoInvalidDeviceRequest) { return STATUS_INVALID_DEVICE_REQUEST; }
K(IoStartNextPacket) { return 0; }
K(IoStartPacket) { return 0; }
K(IofCompleteRequest) { return 0; }         /* fastcall (Irp, PriorityBoost) */
K(IoMarkIrpMustComplete) { return 0; }

/* ---- time: the performance counter runs at the Xbox CPU clock (733.33 MHz) */
#define PERF_FREQ 733333333ull
K(KeQueryPerformanceCounter) {
    uint64_t t = sched_now_100ns();
    uint64_t v = (t / 10000000ull) * PERF_FREQ + (t % 10000000ull) * PERF_FREQ / 10000000ull;
    c->edx = (uint32_t)(v >> 32);
    return (uint32_t)v;
}
K(KeQueryPerformanceFrequency) { c->edx = 0; return (uint32_t)PERF_FREQ; }
K(RtlTimeFieldsToTime) {
    /* (TIME_FIELDS*, LARGE_INTEGER*) -> BOOLEAN */
    uint32_t f = ARG(0);
    SYSTEMTIME st = {RD16(f), RD16(f + 2), RD16(f + 14), RD16(f + 4), RD16(f + 6), RD16(f + 8), RD16(f + 10), RD16(f + 12)};
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return 0;
    WR32(ARG(1), ft.dwLowDateTime);
    WR32(ARG(1) + 4, ft.dwHighDateTime);
    return 1;
}

/* ---- memory manager */
K(MmQueryAddressProtect) { return PAGE_READWRITE; }
K(MmSetAddressProtect) { return 0; }
K(MmQueryStatistics) {
    /* MM_STATISTICS: Length, TotalPhysicalPages, AvailablePages, VirtualMemoryBytesCommitted,
     * VirtualMemoryBytesReserved, CachePagesCommitted, PoolPagesCommitted, StackPagesCommitted, ImagePagesCommitted */
    uint32_t s = ARG(0);
    if (RD32(s) != 36) return 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
    WR32(s + 4, RAM_SIZE / 4096);
    WR32(s + 8, (HEAP_END - HEAP_BASE) / 2 / 4096);
    for (int i = 3; i < 9; i++) WR32(s + 4 * i, 0);
    return STATUS_SUCCESS;
}

/* ---- mutants: DISPATCHER_HEADER {Type, Absolute, Size, Inserted; SignalState} + list (8) + OwnerThread at +16 */
K(NtCreateMutant) {
    /* (*MutantHandle, ObjectAttributes, InitialOwner) */
    uint32_t m = karea_alloc(32);
    WR8(m, MutantObject);
    WR8(m + 2, 8);
    WR32(m + 4, ARG(2) ? 0 : 1);
    WR32(m + 16, ARG(2) ? sched_thread_object(sched_current()) : 0);
    WR32(ARG(0), handle_new(H_OBJECT, m, NULL));
    return STATUS_SUCCESS;
}
K(NtReleaseMutant) {
    /* (Handle, *PreviousCount) */
    uint32_t m = handle_object(ARG(0));
    if (!m) return STATUS_INVALID_HANDLE;
    int32_t prev = (int32_t)RD32(m + 4);
    if (ARG(1)) WR32(ARG(1), (uint32_t)prev);
    if (prev > 0) return STATUS_MUTANT_NOT_OWNED;
    WR32(m + 4, (uint32_t)(prev + 1));
    if (prev + 1 > 0) WR32(m + 16, 0);
    return STATUS_SUCCESS;
}

/* ---- threads and waits */
K(NtResumeThread) { if (ARG(1)) WR32(ARG(1), 1); return STATUS_SUCCESS; }   /* threads never start suspended (sched.c) */
K(NtYieldExecution) { rc_sched_yield(); return STATUS_SUCCESS; }
K(NtWaitForMultipleObjectsEx) {
    /* (Count, Handles[], WaitType (0 = all, 1 = any), WaitMode, Alertable, *Timeout) */
    uint32_t objs[64], n = ARG(0) > 64 ? 64 : ARG(0);
    for (uint32_t i = 0; i < n; i++) {
        objs[i] = handle_object(RD32(ARG(1) + 4 * i));
        if (!objs[i]) return STATUS_INVALID_HANDLE;
    }
    int64_t t = 0;
    int ht = ARG(5) != 0;
    if (ht) t = (int64_t)RD64(ARG(5));
    return kernel_wait(objs, (int)n, ARG(2) == 1, t, ht);
}

/* ---- exceptions: guest SEH. RtlRaiseException walks the fs:[0] registration chain and calls each handler as the NT
 * dispatcher does: with its own marker node pushed on top of the chain (handler = EH_MARKER_VA, never called; the
 * VC7 CRT pops it in _JumpToContinuation and relinks it in _UnwindNestedFrames). A C++ catch never returns here:
 * the CRT jumps to the continuation (main.c x86_jmp_indirect longjmps to the owner's landing pad). */
#define EH_MARKER_VA   0x8FFFF010u
#define EH_CHAIN_END   0xFFFFFFFFu
static int valid_guest(uint32_t a) { return (a >= 0x10000 && a < RAM_SIZE) || mem_in_vr(a) || (a >= RAM_ALIAS && a < RAM_ALIAS + RAM_SIZE); }

static void eh_describe(uint32_t r, char *out, size_t cap) {
    uint32_t code = RD32(r);
    if (code == 0xE06D7363u && RD32(r + 16) >= 3) {
        /* MSVC C++ throw: info[1] = object, info[2] = ThrowInfo -> CatchableTypeArray -> [0] -> TypeDescriptor */
        uint32_t obj = RD32(r + 24), ti = RD32(r + 28), cta = valid_guest(ti) ? RD32(ti + 12) : 0;
        uint32_t ct = valid_guest(cta) ? RD32(cta + 4) : 0, td = valid_guest(ct) ? RD32(ct + 4) : 0;
        char type[96] = "?", text[160] = "";
        if (valid_guest(td)) snprintf(type, sizeof type, "%s", (char *)g_mem + td + 8);
        uint32_t s = valid_guest(obj) ? RD32(obj) : 0;   /* a thrown pointer: the object holds it */
        if (valid_guest(s) && type[0] == '.' && type[1] == 'P') {
            int wide = strstr(type, "_W") || strstr(type, "PBG") || strstr(type, "PAG");
            for (int i = 0; i < 159; i++) {
                uint32_t ch = wide ? RD16(s + 2 * i) : RD8(s + i);
                if (!ch) break;
                text[i] = ch >= 0x20 && ch < 0x80 ? (char)ch : '?';
            }
        }
        snprintf(out, cap, "C++ throw %s \"%s\" (obj %08X)", type, text, obj);
    } else {
        snprintf(out, cap, "exception %08X at %08X", code, RD32(r + 12));
    }
}

/* Call a guest handler (cdecl: ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext) on the real
 * context with esp at `sp`; the registers come back as they were. Returns the disposition. */
static uint32_t eh_call(X86Context *c, uint32_t sp, uint32_t handler, uint32_t rec, uint32_t frame, uint32_t ctx,
                        uint32_t dc) {
    uint32_t r[8] = {c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi};
    uint32_t args[4] = {rec, frame, ctx, dc};
    c->esp = sp;
    guest_call(c, handler, 4, args);
    uint32_t disp = c->eax;
    c->eax = r[0]; c->ecx = r[1]; c->edx = r[2]; c->ebx = r[3]; c->esp = r[4]; c->ebp = r[5]; c->esi = r[6]; c->edi = r[7];
    return disp;
}

/* Scratch below the caller's stack for the CONTEXT (zeroed; handlers here do not read it), marker node and
 * DISPATCHER_CONTEXT. */
static uint32_t eh_scratch(X86Context *c, uint32_t *ctx, uint32_t *marker, uint32_t *dc) {
    uint32_t base = (c->esp - 0x400) & ~15u;
    memset(g_mem + base, 0, 0x400);
    *ctx = base; *marker = base + 0x300; *dc = base + 0x310;
    return base - 16;
}

K(RtlRaiseException) {
    uint32_t rec = ARG(0), fs0 = c->fs_base, head = RD32(fs0);
    char what[300];
    eh_describe(rec, what, sizeof what);
    int log = getenv("RC_EHLOG") != NULL;
    if (log) LOG("[eh] raise %s (ret %08X)\n", what, RD32(c->esp));
    uint32_t ctx, marker, dc, sp = eh_scratch(c, &ctx, &marker, &dc);
    WR32(ctx + 0xB8 - 0x00, RD32(c->esp));   /* best effort: Eip slot of an x86 CONTEXT */
    for (uint32_t frame = head, n = 0; frame != EH_CHAIN_END && frame && n < 4096; frame = RD32(frame), n++) {
        if (!valid_guest(frame)) rt_fatal("%s: bad exception registration %08X", what, frame);
        uint32_t h = RD32(frame + 4);
        if (h == EH_MARKER_VA) continue;
        WR32(marker, RD32(fs0));
        WR32(marker + 4, EH_MARKER_VA);
        WR32(fs0, marker);
        if (log) LOG("[eh]   frame %08X handler %08X\n", frame, h);
        uint32_t disp = eh_call(c, sp, h, rec, frame, ctx, dc);
        WR32(fs0, head);
        if (disp == 0) {   /* ExceptionContinueExecution */
            if (RD32(rec + 4) & 1) rt_fatal("%s: handler %08X continued a noncontinuable exception", what, h);
            return 0;
        }
        if (disp != 1) rt_fatal("%s: handler %08X returned disposition %u", what, h, disp);
    }
    rt_fatal("unhandled %s (ret %08X)", what, RD32(c->esp));
}

K(RtlUnwind) {
    /* (TargetFrame, TargetIp, ExceptionRecord, ReturnValue): call each handler above TargetFrame with the
     * unwinding flags and unlink it; then return (the CRT continues right after its call). */
    uint32_t target = ARG(0), rec = ARG(2), fs0 = c->fs_base;
    uint32_t ctx, marker, dc, sp = eh_scratch(c, &ctx, &marker, &dc);
    (void)marker;
    if (!rec) {   /* STATUS_UNWIND record of our own */
        rec = dc + 16;
        WR32(rec, 0xC0000027u);
        WR32(rec + 12, RD32(c->esp));
    }
    WR32(rec + 4, RD32(rec + 4) | 2 | (target ? 0 : 4));   /* EXCEPTION_UNWINDING, EXCEPTION_EXIT_UNWIND */
    int log = getenv("RC_EHLOG") != NULL;
    for (uint32_t frame = RD32(fs0), n = 0; frame != EH_CHAIN_END && frame && frame != target && n < 4096; n++) {
        if (!valid_guest(frame)) rt_fatal("RtlUnwind: bad exception registration %08X", frame);
        uint32_t h = RD32(frame + 4), next = RD32(frame);
        if (h != EH_MARKER_VA) {
            if (log) LOG("[eh]   unwind frame %08X handler %08X\n", frame, h);
            eh_call(c, sp, h, rec, frame, ctx, dc);
        }
        WR32(fs0, next);
        frame = next;
    }
    c->eax = ARG(3);
    return ARG(3);
}

/* ---- HAL */
K(HalIsResetOrShutdownPending) { return 0; }

/* ---- Ethernet PHY: no network cable (XNET then reports no link) */
K(PhyGetLinkState) { return 0; }
K(PhyInitialize) { return STATUS_SUCCESS; }

/* ---- crypto used by XNET and save signing */
K(XcRC4Key) {
    /* (pbKeyStruct (258 bytes: i, j, S[256]), dwKeyLength, pbKey) */
    uint32_t ks = ARG(0), n = ARG(1), key = ARG(2);
    uint8_t *s = g_mem + ks + 2;
    for (int i = 0; i < 256; i++) s[i] = (uint8_t)i;
    for (int i = 0, j = 0; i < 256; i++) {
        j = (j + s[i] + g_mem[key + (n ? (uint32_t)i % n : 0)]) & 255;
        uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
    }
    WR8(ks, 0); WR8(ks + 1, 0);
    return 0;
}
K(XcRC4Crypt) {
    /* (pbKeyStruct, dwInputLength, pbInput): in place */
    uint32_t ks = ARG(0), n = ARG(1), p = ARG(2);
    uint8_t *s = g_mem + ks + 2, i = RD8(ks), j = RD8(ks + 1);
    for (uint32_t k = 0; k < n; k++) {
        i++; j += s[i];
        uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
        g_mem[p + k] ^= s[(uint8_t)(s[i] + s[j])];
    }
    WR8(ks, i); WR8(ks + 1, j);
    return 0;
}
K(XcDESKeyParity) {
    /* (pbKey, dwKeyLength): set odd parity in each byte */
    for (uint32_t k = 0; k < ARG(1); k++) {
        uint8_t b = RD8(ARG(0) + k) & 0xFE;
        WR8(ARG(0) + k, b | !(__builtin_popcount(b) & 1));
    }
    return 0;
}
K(XcKeyTable) { LOG("[kernel] XcKeyTable (DES) not implemented: ignored\n"); return 0; }
K(XcBlockCryptCBC) { LOG("[kernel] XcBlockCryptCBC (DES) not implemented: ignored\n"); return 0; }
K(XcModExp) { LOG("[kernel] XcModExp not implemented: ignored\n"); return 0; }
K(XcVerifyPKCS1Signature) { return 1; }

/* ---- exports Republic Commando adds (XDK 5849) */
#define STATUS_OBJECT_NAME_NOT_FOUND  0xC0000034u
#define STATUS_BUFFER_OVERFLOW        0x80000005u
K(FscSetCacheSize) { return STATUS_SUCCESS; }   /* (NumberOfCachePages): no file cache to size */
K(DbgBreakPoint) { LOG("[kernel] DbgBreakPoint (ret %08X): ignored\n", RD32(c->esp)); return 0; }
K(NtSetSystemTime) { return STATUS_SUCCESS; }   /* the host clock stays as it is */
K(MmAllocateSystemMemory) { return mem_alloc(ARG(0), 4096); }   /* (NumberOfBytes, Protect) */
K(MmFreeSystemMemory) { uint32_t n = mem_size(ARG(0)); mem_free(ARG(0)); return n; }   /* (BaseAddress, Bytes) */
K(MmCreateKernelStack) {
    /* (NumberOfBytes, DebuggerThread) -> top of the stack (it grows down from there) */
    uint32_t base = mem_alloc(ARG(0), 4096);
    return base ? base + ARG(0) : 0;
}
K(MmDeleteKernelStack) { mem_free(ARG(1)); return 0; }   /* (StackBase = top, StackLimit = bottom) */
K(NtDuplicateObject) {
    /* (SourceHandle, *TargetHandle, Options): DUPLICATE_CLOSE_SOURCE = 1. File handles own a host file,
     * so a copy would close it twice: those are refused (not seen yet). */
    Handle *h = handle_get(ARG(0));
    if (!h) {
        if (ARG(0) == 0xFFFFFFFE) { WR32(ARG(1), ARG(0)); return STATUS_SUCCESS; }   /* NtCurrentThread() */
        return STATUS_INVALID_HANDLE;
    }
    if (ARG(2) & 1) { WR32(ARG(1), ARG(0)); return STATUS_SUCCESS; }   /* close source: the same handle moves */
    if (h->kind == H_FILE) { LOG("[kernel] NtDuplicateObject on a file handle: refused\n"); return STATUS_NOT_IMPLEMENTED; }
    WR32(ARG(1), handle_new(h->kind, h->obj, h->host));
    return STATUS_SUCCESS;
}
K(RtlCompareString) {
    /* (STRING *a, STRING *b, BOOLEAN CaseInsensitive) -> <0, 0, >0 */
    uint32_t a = ARG(0), b = ARG(1);
    uint16_t la = RD16(a), lb = RD16(b), n = la < lb ? la : lb;
    for (uint16_t i = 0; i < n; i++) {
        int x = RD8(RD32(a + 4) + i), y = RD8(RD32(b + 4) + i);
        if (ARG(2) & 0xFF) { x = toupper(x); y = toupper(y); }
        if (x != y) return (uint32_t)(x - y);
    }
    return (uint32_t)(la - lb);
}
K(RtlAnsiStringToUnicodeString) {
    /* (UNICODE_STRING *dst, STRING *src, BOOLEAN Allocate): ASCII widening */
    uint32_t d = ARG(0), s = ARG(1), n = RD16(s);
    if (ARG(2) & 0xFF) {
        uint32_t buf = mem_alloc(n * 2 + 2, 4);
        if (!buf) return STATUS_NO_MEMORY;
        WR32(d + 4, buf);
        WR16(d + 2, (uint16_t)(n * 2 + 2));
    } else if (n * 2 > RD16(d + 2)) {
        return STATUS_BUFFER_OVERFLOW;
    }
    uint32_t buf = RD32(d + 4);
    for (uint32_t i = 0; i < n; i++) WR16(buf + 2 * i, RD8(RD32(s + 4) + i));
    if (n * 2 + 2 <= RD16(d + 2)) WR16(buf + 2 * n, 0);
    WR16(d, (uint16_t)(n * 2));
    return STATUS_SUCCESS;
}
K(RtlUnicodeStringToAnsiString) {
    /* (STRING *dst, UNICODE_STRING *src, BOOLEAN Allocate): non-ASCII becomes '?' */
    uint32_t d = ARG(0), s = ARG(1), n = RD16(s) / 2;
    if (ARG(2) & 0xFF) {
        uint32_t buf = mem_alloc(n + 1, 4);
        if (!buf) return STATUS_NO_MEMORY;
        WR32(d + 4, buf);
        WR16(d + 2, (uint16_t)(n + 1));
    } else if (n > RD16(d + 2)) {
        return STATUS_BUFFER_OVERFLOW;
    }
    uint32_t buf = RD32(d + 4);
    for (uint32_t i = 0; i < n; i++) {
        uint16_t ch = RD16(RD32(s + 4) + 2 * i);
        WR8(buf + i, ch < 0x80 ? (uint8_t)ch : '?');
    }
    if (n + 1 <= RD16(d + 2)) WR8(buf + n, 0);
    WR16(d, (uint16_t)n);
    return STATUS_SUCCESS;
}
/* Raw I/O manager requests (memory units, disk geometry): no devices behind them. */
K(ObReferenceObjectByName) {
    char name[128] = "";
    uint32_t s = ARG(0);
    if (s) for (uint32_t i = 0; i < RD16(s) && i < 127; i++) name[i] = (char)RD8(RD32(s + 4) + i);
    LOG("[kernel] ObReferenceObjectByName(%s): not found\n", name);
    return STATUS_OBJECT_NAME_NOT_FOUND;
}
K(IoBuildSynchronousFsdRequest) { LOG("[kernel] IoBuildSynchronousFsdRequest: no IRP\n"); return 0; }
K(IofCallDriver) { LOG("[kernel] IofCallDriver: no driver\n"); return STATUS_INVALID_DEVICE_REQUEST; }
K(IoSynchronousFsdRequest) { LOG("[kernel] IoSynchronousFsdRequest: no device\n"); return STATUS_INVALID_DEVICE_REQUEST; }
K(IoSynchronousDeviceIoControlRequest) {
    LOG("[kernel] IoSynchronousDeviceIoControlRequest(code %08X): no device\n", ARG(0));
    return STATUS_INVALID_DEVICE_REQUEST;
}

void kernel2_register(KHandler *h) {
    h[65] = k_IoCreateDevice;      h[69] = k_IoDeleteSymbolicLink; h[74] = k_IoInvalidDeviceRequest;
    h[81] = k_IoStartNextPacket;   h[83] = k_IoStartPacket;        h[87] = k_IofCompleteRequest;
    h[359] = k_IoMarkIrpMustComplete;
    h[126] = k_KeQueryPerformanceCounter; h[127] = k_KeQueryPerformanceFrequency; h[304] = k_RtlTimeFieldsToTime;
    h[179] = k_MmQueryAddressProtect; h[182] = k_MmSetAddressProtect; h[181] = k_MmQueryStatistics;
    h[192] = k_NtCreateMutant;     h[221] = k_NtReleaseMutant;
    h[224] = k_NtResumeThread;     h[238] = k_NtYieldExecution;    h[235] = k_NtWaitForMultipleObjectsEx;
    h[302] = k_RtlRaiseException;  h[312] = k_RtlUnwind;
    h[358] = k_HalIsResetOrShutdownPending;
    h[252] = k_PhyGetLinkState;    h[253] = k_PhyInitialize;
    h[338] = k_XcRC4Key;           h[339] = k_XcRC4Crypt;          h[346] = k_XcDESKeyParity;
    h[347] = k_XcKeyTable;         h[349] = k_XcBlockCryptCBC;     h[345] = k_XcModExp;
    h[344] = k_XcVerifyPKCS1Signature;
    h[37] = k_FscSetCacheSize;     h[5] = k_DbgBreakPoint;         h[228] = k_NtSetSystemTime;
    h[167] = k_MmAllocateSystemMemory; h[172] = k_MmFreeSystemMemory;
    h[169] = k_MmCreateKernelStack; h[170] = k_MmDeleteKernelStack; h[197] = k_NtDuplicateObject;
    h[270] = k_RtlCompareString;   h[260] = k_RtlAnsiStringToUnicodeString; h[308] = k_RtlUnicodeStringToAnsiString;
    h[247] = k_ObReferenceObjectByName; h[62] = k_IoBuildSynchronousFsdRequest; h[86] = k_IofCallDriver;
    h[85] = k_IoSynchronousFsdRequest; h[84] = k_IoSynchronousDeviceIoControlRequest;
}
