/* HD movies: pictures of an upscaled movie shown in place of the game's own 512x512 movie pictures.
 *
 * The game keeps decoding its XMV (sound and timing come from there). Each time its decoder writes a picture into a surface
 * (hook on XMV 0x2D4715, hle.c), hdmovie_show() gets the file, the picture's time and the surface's address. When the folder
 * of HD movies holds <name>.gtm (tools/hdtex/movies.py), the renderer then finds the HD picture of that time wherever that
 * address is shown: on the video overlay (intro, trailer, extras) or as a texture (the background of the menus, which the game
 * copies to the texture first: hdmovie_copied). A thread decodes
 * the next few pictures ahead, so that the renderer normally finds its picture ready.
 *
 * .gtm, little endian: "GTMV", u32 version (2), u32 width, u32 height, u32 count, count pairs (u32 offset, u32 size), the
 * JPEG files, and at the very end count u32 times in ms (version 1, Project Gauntlet, has none).
 *
 * RC_HDMOVIES=<dir> picks the folder (default "movies" next to the exe), RC_HDMOVIES=0 turns it off.
 * RC_HDMLOG=1 logs pictures with their difference to the game's picture (hdmovie_check) and every wait. */
#ifdef _WIN32
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#define LOCK() AcquireSRWLockExclusive(&lock)
#define UNLOCK() ReleaseSRWLockExclusive(&lock)
#define WAIT() SleepConditionVariableSRW(&cv, &lock, INFINITE, 0)
#define WAKE() WakeAllConditionVariable(&cv)
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE cv;
#else
#include <pthread.h>
#include <strings.h>
#include "linux/stb_image.h"   /* JPEG decoding (linux/stb_image.c) */
#define LOCK() pthread_mutex_lock(&lock)
#define UNLOCK() pthread_mutex_unlock(&lock)
#define WAIT() pthread_cond_wait(&cv, &lock)
#define WAKE() pthread_cond_broadcast(&cv)
#define _stricmp strcasecmp
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hdmovie.h"

#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)
#define SLOTS 8    /* pictures in memory: the last RECENT the game decoded, and at least AHEAD after them */
#define RECENT 3
#define AHEAD 4

/* everything below is under the lock, except that the thread decodes into its slot (busy) without it */
static FILE *g_f;                    /* the open .gtm, NULL = the game's own pictures are shown */
static uint32_t g_w, g_h, g_count, g_gen;
static uint32_t *g_table, *g_time;   /* count pairs: offset, size; count times in ms */
static char g_name[64];
static struct { uint8_t *px; uint32_t cap, gen; int index, busy, bad; } slot[SLOTS];
static struct { uint32_t addr; int index; } recent[RECENT];   /* what the game decoded last, newest first; index -1 = none */
static struct { uint32_t addr; int index; } copied = {0, -1};   /* the picture last copied to another surface */
static int g_shown = -1, g_thread;   /* the slot the renderer was last given */

static void close_locked(void) {
    if (g_f) fclose(g_f);
    g_f = NULL;
    free(g_table); free(g_time); g_table = g_time = NULL;
    g_name[0] = 0;
    for (int k = 0; k < RECENT; k++) recent[k].index = -1;
    copied.index = -1;
    g_gen++;
}

#ifdef _WIN32
static int decode(const uint8_t *jpg, uint32_t size, uint8_t *px, uint32_t w0, uint32_t h0) {
    static IWICImagingFactory *wic;   /* one thread only */
    if (!wic) {
        CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&wic))) {
            wic = NULL;
            return 0;
        }
    }
    IWICStream *st = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    UINT w = 0, h = 0;
    int ok = 0;
    if (FAILED(IWICImagingFactory_CreateStream(wic, &st))) goto out;
    if (FAILED(IWICStream_InitializeFromMemory(st, (BYTE *)jpg, size))) goto out;
    if (FAILED(IWICImagingFactory_CreateDecoderFromStream(wic, (IStream *)st, NULL, WICDecodeMetadataCacheOnDemand, &dec))) goto out;
    if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &frame))) goto out;
    if (FAILED(IWICImagingFactory_CreateFormatConverter(wic, &conv))) goto out;
    if (FAILED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                              NULL, 0, WICBitmapPaletteTypeCustom))) goto out;
    IWICFormatConverter_GetSize(conv, &w, &h);
    if (w == w0 && h == h0) ok = SUCCEEDED(IWICFormatConverter_CopyPixels(conv, NULL, w * 4, w * h * 4, px));
out:
    if (conv) IWICFormatConverter_Release(conv);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (st) IWICStream_Release(st);
    return ok;
}
#else
static int decode(const uint8_t *jpg, uint32_t size, uint8_t *px, uint32_t w0, uint32_t h0) {
    int w, h, n;
    uint8_t *p = stbi_load_from_memory(jpg, (int)size, &w, &h, &n, 4);
    int ok = p && (uint32_t)w == w0 && (uint32_t)h == h0;
    if (ok) memcpy(px, p, (size_t)w * h * 4);
    stbi_image_free(p);
    return ok;
}
#endif

static int find(int index) {
    for (int s = 0; s < SLOTS; s++) if (slot[s].gen == g_gen && slot[s].index == index) return s;
    return -1;
}

/* is this picture still of use: one the game decoded last, or one of the next few */
static int wanted(int index) {
    for (int k = 0; k < RECENT; k++) if (recent[k].index == index) return 1;
    if (copied.index == index) return 1;
    return (index + g_count - recent[0].index) % g_count <= AHEAD;
}

static void run(void) {
    static uint8_t *jpg; static uint32_t cap;
    LOCK();
    for (;;) {
        int i = -1, s = -1;
        if (g_f && recent[0].index >= 0) {
            for (int k = 0; k <= AHEAD && i < 0; k++) {   /* the menu's movie runs in a loop */
                int n = (int)((recent[0].index + k) % g_count);
                if (find(n) < 0) i = n;
            }
            for (int k = 1; k < RECENT && i < 0; k++) if (recent[k].index >= 0 && find(recent[k].index) < 0) i = recent[k].index;
            if (i < 0 && copied.index >= 0 && find(copied.index) < 0) i = copied.index;
        }
        for (int k = 0; k < SLOTS && i >= 0 && s < 0; k++)
            if (k != g_shown && (slot[k].gen != g_gen || !wanted(slot[k].index))) s = k;
        if (s < 0) { WAIT(); continue; }
        uint32_t off = g_table[i * 2], size = g_table[i * 2 + 1], w = g_w, h = g_h, bytes = w * h * 4;
        if (size > cap) { uint8_t *p = realloc(jpg, size + 65536); if (p) { jpg = p; cap = size + 65536; } }
        if (slot[s].cap < bytes) { free(slot[s].px); slot[s].px = malloc(bytes); slot[s].cap = slot[s].px ? bytes : 0; }
        int ok = size && size <= cap && slot[s].px && !fseek(g_f, (long)off, SEEK_SET) && fread(jpg, 1, size, g_f) == size;
        slot[s].gen = g_gen; slot[s].index = i; slot[s].busy = 1;
        UNLOCK();
        if (ok) ok = decode(jpg, size, slot[s].px, w, h);
        LOCK();
        slot[s].busy = 0; slot[s].bad = !ok;
        WAKE();
    }
}
#ifdef _WIN32
static DWORD WINAPI thread(void *a) { (void)a; run(); return 0; }
#else
static void *thread(void *a) { (void)a; run(); return NULL; }
#endif

static void open_locked(const char *name) {
    const char *env = getenv("RC_HDMOVIES");
    char path[512], dir[300] = "movies";
#ifdef _WIN32   /* next to the exe, whatever the working folder is (Linux: it is the exe's folder when installed) */
    DWORD n_dir = GetModuleFileNameA(NULL, dir, sizeof dir - 8);
    while (n_dir && dir[n_dir - 1] != '\\') n_dir--;
    strcpy(dir + n_dir, "movies");
#endif
    close_locked();
    snprintf(g_name, sizeof g_name, "%s", name);
    if (env && !strcmp(env, "0")) return;
    snprintf(path, sizeof path, "%s/%s.gtm", env && *env ? env : dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint32_t hd[5], n = 0, *t = NULL, *ms = NULL;
    int ok = fread(hd, 4, 5, f) == 5 && !memcmp(hd, "GTMV", 4) && hd[1] == 2 && hd[2] && hd[3] && hd[2] <= 4096 && hd[3] <= 4096 &&
             hd[4] > SLOTS && hd[4] < 1000000;
    if (ok) {
        n = hd[4];
        t = malloc(n * 8); ms = malloc(n * 4);
        ok = t && ms && fread(t, 8, n, f) == n && !fseek(f, -(long)(n * 4), SEEK_END) && fread(ms, 4, n, f) == n;
    }
    if (ok && !g_thread) {
#ifdef _WIN32
        HANDLE h = CreateThread(NULL, 0, thread, NULL, 0, NULL);
        if (h) { CloseHandle(h); g_thread = 1; }
#else
        pthread_t h;
        if (!pthread_create(&h, NULL, thread, NULL)) { pthread_detach(h); g_thread = 1; }
#endif
    }
    if (ok && g_thread) {
        g_f = f; g_table = t; g_time = ms;
        g_w = hd[2]; g_h = hd[3]; g_count = n;
        LOG("[hdmovie] %s: %ux%u, %u pictures\n", path, g_w, g_h, g_count);
        return;
    }
    LOG("[hdmovie] %s: not usable\n", path);
    free(t); free(ms); fclose(f);
}

/* "D:\\Movies\\Attract.xmv" -> "attract"; 0 if not a movie */
static int movie_name(const char *path, char name[64]) {
    size_t n = strlen(path);
    if (n < 5 || _stricmp(path + n - 4, ".xmv")) return 0;
    const char *base = path + n - 4;
    while (base > path && base[-1] != '\\' && base[-1] != '/') base--;
    size_t len = (size_t)(path + n - 4 - base);
    if (len >= 64) return 0;
    for (size_t i = 0; i < len; i++) name[i] = (char)tolower((unsigned char)base[i]);
    name[len] = 0;
    return 1;
}

void hdmovie_show(const char *guest_path, uint32_t ms, uint32_t addr) {
    char name[64];
    if (!movie_name(guest_path, name)) return;
    LOCK();
    if (strcmp(name, g_name)) open_locked(name);
    if (g_f) {
        uint32_t a = 0, b = g_count - 1;   /* the last picture whose time is not after ms */
        while (a < b) { uint32_t m = (a + b + 1) / 2; if (g_time[m] <= ms) a = m; else b = m - 1; }
        if (recent[0].index != (int)a || recent[0].addr != addr) {
            memmove(recent + 1, recent, sizeof recent - sizeof recent[0]);
            recent[0].index = (int)a; recent[0].addr = addr;
            WAKE();
        }
    }
    UNLOCK();
}

void hdmovie_copied(uint32_t src, uint32_t dst) {
    LOCK();
    if (copied.addr == dst) copied.index = -1;
    for (int k = 0; k < RECENT; k++)
        if (recent[k].index >= 0 && recent[k].addr == src) {
            copied.addr = dst; copied.index = recent[k].index;
            break;
        }
    UNLOCK();
}

void hdmovie_close(const char *guest_path) {
    char name[64];
    if (!movie_name(guest_path, name)) return;
    LOCK();
    if (!strcmp(name, g_name)) close_locked();
    UNLOCK();
}

static int logging(void) { static int on = -1; if (on < 0) on = getenv("RC_HDMLOG") != NULL; return on; }

const uint8_t *hdmovie_frame(uint32_t addr, uint32_t *w, uint32_t *h, uint32_t *index) {
    const uint8_t *ret = NULL;
    LOCK();
    g_shown = -1;
    int i = -1;
    for (int k = 0; k < RECENT && i < 0; k++) if (recent[k].index >= 0 && recent[k].addr == addr) i = recent[k].index;
    if (i < 0 && copied.index >= 0 && copied.addr == addr) i = copied.index;
    if (g_f && i >= 0) {
        uint32_t gen = g_gen;
        int s, waited = 0;
        while ((s = find(i)) < 0 || slot[s].busy) {
            waited = 1;
            WAIT();
            if (g_gen != gen || !wanted(i)) { s = -1; break; }   /* the game went on meanwhile */
        }
        if (waited && logging()) LOG("[hdmovie] waited for picture %d\n", i);
        if (s >= 0 && slot[s].bad) {
            LOG("[hdmovie] %s: picture %d unreadable, back to the game's own pictures\n", g_name, i);
            fclose(g_f); g_f = NULL; g_gen++;   /* the name stays: not opened again */
        } else if (s >= 0) { ret = slot[s].px; g_shown = s; *w = g_w; *h = g_h; *index = (uint32_t)i | gen << 20; }
    }
    UNLOCK();
    return ret;
}

/* The mean brightness difference over a 32 x 24 grid, and the same for the HD picture before it. "previous" clearly below the
 * first number for many pictures in a row would mean that the two movies are a picture apart. */
void hdmovie_check(const uint8_t *hd, uint32_t hd_w, uint32_t hd_h, uint32_t index, const uint8_t *own, uint32_t w, uint32_t h,
                   uint32_t pitch, int bpp) {
    static uint8_t prev[32 * 24];
    if (!logging()) return;
    uint32_t d_cur = 0, d_prev = 0;
    for (uint32_t gy = 0; gy < 24; gy++)
        for (uint32_t gx = 0; gx < 32; gx++) {
            uint32_t sx = (gx * 2 + 1) * w / 64, sy = (gy * 2 + 1) * h / 48, hx = (gx * 2 + 1) * hd_w / 64, hy = (gy * 2 + 1) * hd_h / 48;
            const uint8_t *q = own + sy * pitch + sx * bpp;
            int y = bpp == 2 ? (q[0] - 16) * 255 / 219 : (q[2] * 77 + q[1] * 150 + q[0] * 29) >> 8;
            const uint8_t *p = hd + ((size_t)hy * hd_w + hx) * 4;
            int l = (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
            d_cur += (uint32_t)abs(l - y);
            d_prev += (uint32_t)abs(prev[gy * 32 + gx] - y);
            prev[gy * 32 + gx] = (uint8_t)l;
        }
    if ((index & 0xFFFFF) % 30 == 0 || d_cur > 20 * 768)
        LOG("[hdmovie] %s picture %u: difference %.1f (previous HD picture %.1f)\n", g_name, index & 0xFFFFF, d_cur / 768.0, d_prev / 768.0);
}
