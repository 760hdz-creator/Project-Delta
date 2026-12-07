/* Guest address space: 4 GB reserved; RAM mapped three times (0, 0x80000000 and the write-combined 0xF0000000) from one section. */
#ifndef _WIN32
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <windows.h>
#include <stdarg.h>
#include <stdlib.h>
#include "rt.h"

uint8_t *g_mem;

_Noreturn void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("FATAL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    fflush(stderr);
    ExitProcess(3);
}

#ifdef _WIN32
static void commit_fixed(uint32_t va, uint32_t size) {
    if (!VirtualAlloc(g_mem + va, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
        rt_fatal("commit %08X+%X failed (%lu)", va, size, GetLastError());
}

void mem_init(void) {
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, RAM_SIZE, NULL);
    if (!sec) rt_fatal("CreateFileMapping failed");
    for (int attempt = 0; attempt < 16 && !g_mem; attempt++) {
        uint8_t *base = VirtualAlloc(NULL, 1ull << 32, MEM_RESERVE, PAGE_NOACCESS);
        if (!base) rt_fatal("cannot reserve 4 GB");
        VirtualFree(base, 0, MEM_RELEASE);
        void *a = MapViewOfFileEx(sec, FILE_MAP_ALL_ACCESS, 0, 0, RAM_SIZE, base);
        void *b = MapViewOfFileEx(sec, FILE_MAP_ALL_ACCESS, 0, 0, RAM_SIZE, base + RAM_ALIAS);
        void *wc = MapViewOfFileEx(sec, FILE_MAP_ALL_ACCESS, 0, 0, RAM_SIZE, base + RAM_ALIAS_WC);
        if (a == base && b == base + RAM_ALIAS && wc == base + RAM_ALIAS_WC) {
            g_mem = base;
        } else {
            if (a) UnmapViewOfFile(a);
            if (b) UnmapViewOfFile(b);
            if (wc) UnmapViewOfFile(wc);
        }
    }
    if (!g_mem) rt_fatal("cannot map guest RAM");
    /* VR region: reserved now so host allocations cannot land in it; mem_reserve commits inside it */
    if (!VirtualAlloc(g_mem + VR_BASE, VR_END - VR_BASE, MEM_RESERVE, PAGE_READWRITE)) rt_fatal("cannot reserve VR region");
    commit_fixed(KAREA_BASE, KAREA_SIZE);
    commit_fixed(KSENTINEL_BASE, 0x00100000);
    commit_fixed(HW_BASE, HW_SIZE);
}
#else
static void commit_fixed(uint32_t va, uint32_t size) {
    if (mmap(g_mem + va, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        rt_fatal("commit %08X+%X failed (%d)", va, size, errno);
}

/* 4 GB reserved (PROT_NONE); RAM is one memfd mapped at guest 0 and at RAM_ALIAS, like the Windows section view. */
void mem_init(void) {
    int fd = memfd_create("delta-ram", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, RAM_SIZE)) rt_fatal("memfd_create failed (%d)", errno);
    uint8_t *base = mmap(NULL, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) rt_fatal("cannot reserve 4 GB");
    if (mmap(base, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(base + RAM_ALIAS, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(base + RAM_ALIAS_WC, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
        rt_fatal("cannot map guest RAM (%d)", errno);
    close(fd);
    g_mem = base;
    commit_fixed(KAREA_BASE, KAREA_SIZE);
    commit_fixed(KSENTINEL_BASE, 0x00100000);
    commit_fixed(HW_BASE, HW_SIZE);
}
#endif

/* ---- VR region: NtAllocateVirtualMemory reservations. UE2's FMallocXbox reserves 64 MB of address space and
 * commits pages as it goes; that does not fit the heap in emulated RAM. Bump allocation, never reused. ---- */
static struct { uint32_t va, size; } vr_tab[256];
static volatile LONG vr_next = (LONG)VR_BASE;

uint32_t mem_reserve(uint32_t size) {
    size = (size + 0xFFFF) & ~0xFFFFu;
    uint32_t va = (uint32_t)InterlockedExchangeAdd(&vr_next, (LONG)size);
    if (va + size > VR_END || va + size < va) return 0;
#ifdef _WIN32
    if (!VirtualAlloc(g_mem + va, size, MEM_COMMIT, PAGE_READWRITE)) return 0;
#else
    if (mmap(g_mem + va, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        return 0;
#endif
    for (int i = 0; i < 256; i++) {
        if (InterlockedCompareExchange((volatile LONG *)&vr_tab[i].va, (LONG)va, 0) == 0) {
            vr_tab[i].size = size;
            break;
        }
    }
    LOG("[mem] reserve %08X+%X\n", va, size);
    return va;
}

void mem_unreserve(uint32_t va) {
    for (int i = 0; i < 256; i++) {
        if (vr_tab[i].va == va) {
#ifdef _WIN32
            VirtualFree(g_mem + va, vr_tab[i].size, MEM_DECOMMIT);
#else
            mmap(g_mem + va, vr_tab[i].size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
#endif
            LOG("[mem] release %08X+%X\n", va, vr_tab[i].size);
            vr_tab[i].va = 0;
            return;
        }
    }
}

/* ---- guest heap: first-fit over [HEAP_BASE, HEAP_END), host-side block table ---- */
typedef struct { uint32_t va, size; } Block;
static Block *blocks;   /* sorted by va, allocated blocks only */
static int nblocks, capblocks;

/* first fit in [lo, hi] (physical: MmAllocateContiguousMemoryEx's acceptable range) */
uint32_t mem_alloc_range(uint32_t size, uint32_t align, uint32_t lo, uint32_t hi) {
    if (!size) size = 1;
    if (align < 16) align = 16;
    size = (size + 15) & ~15u;
    uint32_t cur = lo > HEAP_BASE ? lo : HEAP_BASE;
    uint64_t end = (uint64_t)hi + 1 < HEAP_END ? (uint64_t)hi + 1 : HEAP_END;
    int i = 0;
    while (i < nblocks && blocks[i].va + blocks[i].size <= cur) i++;
    if (i > 0 && blocks[i - 1].va + blocks[i - 1].size > cur) cur = blocks[i - 1].va + blocks[i - 1].size;
    for (;; i++) {
        uint32_t start = (cur + align - 1) & ~(align - 1);
        uint32_t limit = i < nblocks ? blocks[i].va : HEAP_END;
        if (start + size > end || start + size < start) return 0;
        if (start + size <= limit) {
            if (nblocks == capblocks) {
                capblocks = capblocks ? capblocks * 2 : 256;
                blocks = realloc(blocks, capblocks * sizeof(Block));
            }
            memmove(&blocks[i + 1], &blocks[i], (nblocks - i) * sizeof(Block));
            blocks[i].va = start;
            blocks[i].size = size;
            nblocks++;
            memset(g_mem + start, 0, size);
            return start;
        }
        if (i >= nblocks) return 0;
        if (blocks[i].va + blocks[i].size > cur) cur = blocks[i].va + blocks[i].size;
    }
}

/* Unrestricted allocations go above 16 MB first, as the Xbox kernel keeps low memory free: D3D asks for pages below
 * 16 MB (visibility tests: GET_REPORT's offset has 24 bits) and retried forever once first fit had used it up. */
uint32_t mem_alloc(uint32_t size, uint32_t align) {
    uint32_t a = mem_alloc_range(size, align, 0x01000000u, 0xFFFFFFFFu);
    return a ? a : mem_alloc_range(size, align, 0, 0xFFFFFFFFu);
}

static int find_block(uint32_t va) {
    if (va >= RAM_ALIAS && va < RAM_ALIAS + RAM_SIZE) va -= RAM_ALIAS;
    if (va >= RAM_ALIAS_WC && va < RAM_ALIAS_WC + RAM_SIZE) va -= RAM_ALIAS_WC;
    int lo = 0, hi = nblocks;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (blocks[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return (lo < nblocks && blocks[lo].va == va) ? lo : -1;
}

void mem_free(uint32_t va) {
    int i = find_block(va);
    if (i < 0) { LOG("[mem] free of unknown block %08X\n", va); return; }
    memmove(&blocks[i], &blocks[i + 1], (nblocks - i - 1) * sizeof(Block));
    nblocks--;
}

uint32_t mem_size(uint32_t va) {
    int i = find_block(va);
    return i < 0 ? 0 : blocks[i].size;
}

static uint32_t karea_next = KAREA_BASE + 0x1000;

uint32_t karea_alloc(uint32_t size) {
    uint32_t va = karea_next;
    karea_next += (size + 15) & ~15u;
    if (karea_next > KAREA_BASE + KAREA_SIZE) rt_fatal("kernel area exhausted");
    memset(g_mem + va, 0, size);
    return va;
}
