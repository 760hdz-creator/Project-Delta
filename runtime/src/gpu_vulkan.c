/* Host renderer for NV2A Kelvin state: native Vulkan 1.3 backend (Project Delta).
 *
 * - Guest color/zeta surfaces map to host images keyed by physical address (scaled by RC_SCALE).
 * - Vertices arrive decoded (float4 per array attribute, KLayout) with a triangle/line/point index list; the vertex shader pulls
 *   them from a storage buffer and either interprets the guest's NV2A vertex program or does the fixed-function
 *   composite transform (runtime/shaders/nv2a.vert). The fragment shader interprets the register combiners.
 *   Both are precompiled SPIR-V (shaders_spv.h), so no shader compiler is needed at run time.
 * - Textures are decoded on the CPU (unswizzle, palettes; DXT stays BC1-3) and cached by address, format and hash.
 * - Dynamic rendering + extended dynamic state; pipelines are keyed by blend state, write mask, topology and depth.
 * - gpu_flip() blits a surface into the swapchain (4:3 letterbox) and submits the frame (2 frames in flight).
 * All gpu_* calls are serialized (pusher thread and DPC thread).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifdef _WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include "volk.h"
#ifndef _WIN32
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#endif
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include "rt.h"
#include "hdtex.h"
#include "hdmovie.h"
#include "kelvin.h"
#include "shaders_spv.h"
#include "nis.h"
#define XXH_INLINE_ALL
#include "xxhash.h"

static int has_depth_clamp;
volatile float g_aniso;   /* max sampler anisotropy, 0 = off (RC_ANISO, menu.c) */
static int has_aniso;
static int has_bc = 1;   /* textureCompressionBC: most Mali and older Adreno GPUs lack it (RC_NOBC=1 forces the CPU path) */
static VkSurfaceTransformFlagBitsKHR sc_transform;
static float g_scale = 2;   /* host render-target scale over the guest resolution: RC_SCALE=1..8, or what RC_UPSCALE draws at */
#define HP(v) ((int)((float)(v) * g_scale + 0.5f))   /* guest pixels -> host pixels */
/* Ultrawide and other display shapes (RC_ASPECT): "" (default) fills the window. A window wider than the game's
 * aspect (16:9, or 4:3 with RC_WIDESCREEN=0) widens the game's horizontal field of view by g_wide_kx (main.c
 * rc_fptan, hor+); a taller one widens the vertical one by g_wide_ky. 2D draws (HUD, text) to the displayed surface
 * keep the game's aspect (nv2a.vert). RC_ASPECT=bars: the game's aspect with black bars; stretch: stretched. */
volatile float g_wide_kx = 1.f, g_wide_ky = 1.f;
static int g_disp_w, g_disp_h;   /* guest size of the last displayed surface: 2D on it is pulled back to the game's aspect */

static HWND g_hwnd;
static int gpu_ok;
static uint32_t frame_no;
static uint32_t g_draw_idx;
/* F9 (debug capture): logs every draw of the next frame ([draw] lines), saves it (out/shot_N.ppm), then saves the
 * frame after it painted with draw indices (RC_DBGCOLOR=10 colours, out/shot_N+1.ppm). 1 = requested. */
static volatile int g_cap;
static uint32_t g_cap_log_frame;   /* frame whose draws are logged */
static int g_cap_dbg, g_cap_shoot;   /* draw index in the current frame (RC_DBGCOLOR=10, RC_DRAWLOG) */

/* ================================================================ window */

#ifdef _WIN32

static volatile int g_creating;
static void toggle_fullscreen(HWND h) {
    static WINDOWPLACEMENT saved = {sizeof saved};
    LONG st = GetWindowLongW(h, GWL_STYLE);
    if (st & WS_OVERLAPPEDWINDOW) {
        MONITORINFO mi = {sizeof mi};
        GetWindowPlacement(h, &saved);
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongW(h, GWL_STYLE, (st & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongW(h, GWL_STYLE, (st & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(h, &saved);
        SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    extern int mouse_wndproc(HWND, UINT, WPARAM, LPARAM, LRESULT *);
    LRESULT mres;
    if (!g_creating && mouse_wndproc(h, m, w, l, &mres)) return mres;   /* mouse.c: raw input, cursor capture */
    switch (m) {
    case WM_CLOSE: LOG("[gpu] window closed\n"); ExitProcess(0);
    case WM_KEYDOWN: {
        extern volatile int g_menu_req;
        extern int menu_is_open(void);
        extern void menu_key(int);
        if (menu_is_open()) {   /* in-game menu (menu.c): arrows, Enter/Space = ok, Esc/F1/Backspace = back */
            int k = w == VK_UP ? 1 : w == VK_DOWN ? 2 : w == VK_LEFT ? 3 : w == VK_RIGHT ? 4
                  : w == VK_RETURN || w == VK_SPACE ? 5 : w == VK_ESCAPE || w == VK_F1 || w == VK_BACK ? 6 : 0;
            if (k && (!(l & (1 << 30)) || k <= 4)) menu_key(k);   /* only the arrows autorepeat */
            if (w != VK_F11) return 0;
        } else if ((w == VK_ESCAPE || w == VK_F1) && !(l & (1 << 30))) {   /* first press, not autorepeat */
            g_menu_req = 1;
            return 0;
        }
        if (w == VK_F9 && !g_cap) { g_cap = 1; LOG("[capture] F9\n"); return 0; }
        if (w == VK_F11) { toggle_fullscreen(h); return 0; }
        break;
    }
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN && (l & (1 << 29))) { toggle_fullscreen(h); return 0; }
        if (w == VK_F10) {   /* HD texture pack on/off (compare) */
            extern volatile int g_hd_hidden;
            g_hd_hidden = !g_hd_hidden;
            LOG("[hdtex] HD textures %s (F10)\n", g_hd_hidden ? "off" : "on");
            return 0;
        }
        break;
    case WM_SYSCHAR: if (w == VK_RETURN) return 0; break;
    case WM_APP + 1: toggle_fullscreen(h); return 0;   /* in-game menu (plat_fullscreen_toggle) */
    case WM_CHAR: { extern void kbd_text_push(int); if (getenv("RC_KBDLOG")) LOG("[input] WM_CHAR %02X\n", (unsigned)w); kbd_text_push((int)w); return 0; }
    case 0x02E0: {   /* WM_DPICHANGED (moved to a monitor with another scale): take Windows' suggested rect */
        const RECT *s = (const RECT *)l;
        if (!g_creating && !(GetWindowLongW(h, GWL_STYLE) & WS_POPUP))
            SetWindowPos(h, NULL, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    default: break;
    }
    return DefWindowProcW(h, m, w, l);
}

/* RC_MONITOR=N picks monitor N; default: console (dev/test) runs open on the first non-primary monitor without
 * taking focus, the installed game (no console) on the primary monitor. */
typedef struct { int want, idx; RECT pick; int found; } MonPick;
static BOOL CALLBACK mon_enum(HMONITOR m, HDC dc, LPRECT rc, LPARAM lp) {
    MonPick *mp = (MonPick *)lp;
    MONITORINFO mi = {sizeof mi};
    (void)dc; (void)rc;
    GetMonitorInfoW(m, &mi);
    int hit = mp->want >= 0 ? mp->idx == mp->want : !(mi.dwFlags & MONITORINFOF_PRIMARY);
    if (hit && !mp->found) { mp->pick = mi.rcWork; mp->found = 1; }
    mp->idx++;
    return TRUE;
}

static DWORD WINAPI window_thread(LPVOID ev) {
    {   /* per-monitor DPI aware: else Windows scales a smaller swapchain up (blurry at 125-200% display scaling) and
         * RC_WINDOW sizes would be in scaled units, not pixels */
        typedef BOOL(WINAPI * SetCtx)(HANDLE);
        SetCtx f = (SetCtx)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
        if (f && !f((HANDLE)-4)) LOG("[gpu] DPI awareness not set (error %lu)\n", GetLastError());   /* PER_MONITOR_AWARE_V2 */
        /* this thread already exists: it keeps the old context unless it is set for the thread too */
        typedef HANDLE(WINAPI * SetThr)(HANDLE);
        SetThr t = (SetThr)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext");
        if (t) t((HANDLE)-4);
    }
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"DeltaRecomp";
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));   /* delta.rc */
    RegisterClassW(&wc);
    const char *me = getenv("RC_MONITOR");
    int dev_run = GetConsoleWindow() != NULL || (me && *me);   /* RC_MONITOR set = a test run: no focus steal */
    const char *pd = getenv("RC_DISPLAY");   /* the player's monitor (launcher), by EnumDisplayMonitors index */
    MonPick mp = {me && *me ? atoi(me) : pd && *pd ? atoi(pd) : (dev_run ? -1 : -2), 0, {0}, 0};
    if (mp.want != -2) EnumDisplayMonitors(NULL, NULL, mon_enum, (LPARAM)&mp);
    POINT origin = {0, 0};
    HMONITOR hm = mp.found ? MonitorFromRect(&mp.pick, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(hm, &mi);
    /* client size: RC_WINDOW=WxH, else 2/3 of the monitor's height at the game's aspect; centred on the monitor */
    int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    int wh = mh * 2 / 3, ww = rc_widescreen() ? wh * 16 / 9 : wh * 4 / 3;
    const char *wsz = getenv("RC_WINDOW");
    int qw = 0, qh = 0;
    if (wsz && sscanf(wsz, "%dx%d", &qw, &qh) == 2 && qw >= 320 && qh >= 240) { ww = qw; wh = qh; } {   /* larger than the monitor: scaled down to fit, same aspect */
        int mw = (int)(mi.rcWork.right - mi.rcWork.left) - 16, mh = (int)(mi.rcWork.bottom - mi.rcWork.top) - 64;
        if (ww > mw) { wh = wh * mw / ww; ww = mw; }
        if (wh > mh) { ww = ww * mh / wh; wh = mh; }
    }
    /* the frame at the monitor's own DPI (per-monitor aware: sizes are physical pixels) */
    RECT r = {0, 0, ww, wh};
    typedef BOOL(WINAPI * AdjForDpi)(RECT *, DWORD, BOOL, DWORD, UINT);
    typedef HRESULT(WINAPI * MonDpi)(HMONITOR, int, UINT *, UINT *);
    AdjForDpi adj = (AdjForDpi)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi");
    HMODULE shc = LoadLibraryW(L"shcore.dll");
    MonDpi mdpi = shc ? (MonDpi)(void *)GetProcAddress(shc, "GetDpiForMonitor") : NULL;
    UINT dx = 96, dy = 96;
    if (adj && mdpi && mdpi(hm, 0, &dx, &dy) == 0) adj(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dx);
    else AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    int fw = r.right - r.left, fh = r.bottom - r.top;
    int fx = (int)(mi.rcWork.right - mi.rcWork.left - fw) / 2, fy = (int)(mi.rcWork.bottom - mi.rcWork.top - fh) / 2;
    int x = mi.rcWork.left + (fx > 0 ? fx : 0), y = mi.rcWork.top + (fy > 0 ? fy : 0);
    g_creating = 1;   /* the WM_DPICHANGED sent while the window lands on its monitor must not rescale it */
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Star Wars Republic Commando (recomp)", WS_OVERLAPPEDWINDOW,
                             x, y, fw, fh, NULL, NULL, wc.hInstance, NULL);
    SetWindowPos(g_hwnd, NULL, x, y, fw, fh, SWP_NOZORDER | SWP_NOACTIVATE);
    for (int big = 0; big < 2; big++) {   /* title bar, taskbar / Alt+Tab: their own sizes */
        HICON ic = (HICON)LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(big ? SM_CXICON : SM_CXSMICON),
                                     GetSystemMetrics(big ? SM_CYICON : SM_CYSMICON), LR_DEFAULTCOLOR);
        if (ic) SendMessageW(g_hwnd, WM_SETICON, big ? ICON_BIG : ICON_SMALL, (LPARAM)ic);
        else LOG("[gpu] no window icon in the exe\n");
    }
    g_creating = 0;
    if (getenv("RC_MINIMIZED") && *getenv("RC_MINIMIZED") == '1') ShowWindow(g_hwnd, SW_SHOWMINNOACTIVE);   /* test runs */
    else if (dev_run) ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    else { ShowWindow(g_hwnd, SW_SHOW); SetForegroundWindow(g_hwnd); }
    if (getenv("RC_FULLSCREEN") && *getenv("RC_FULLSCREEN") == '1') toggle_fullscreen(g_hwnd);
    SetEvent((HANDLE)ev);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
#endif   /* Linux: linux/sdl_plat.c makes the window; sched_run pumps its events on the main thread */

/* ================================================================ Vulkan core */

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { LOG("[gpu] %s failed: %d\n", #x, r_); return 0; } } while (0)
#define FRAMES 2

static VkInstance inst;
static VkSurfaceKHR surface;
static VkPhysicalDevice pdev;
static VkPhysicalDeviceProperties pprops;
static VkPhysicalDeviceMemoryProperties memprops;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
/* AMD's frame generation shows pictures from threads of its own: one lock for the queue they share with the renderer, and
 * three queues of their own (present, compute, image acquire) */
static VkQueue fg_queue[3]; static uint32_t fg_family[3]; static int fg_queues;
#ifdef _WIN32
static SRWLOCK q_lock = SRWLOCK_INIT;
static VkResult q_submit(uint32_t n, const VkSubmitInfo *si, VkFence f) {
    AcquireSRWLockExclusive(&q_lock);
    VkResult r = vkQueueSubmit(queue, n, si, f);
    ReleaseSRWLockExclusive(&q_lock);
    return r;
}
static void q_idle(void) { AcquireSRWLockExclusive(&q_lock); vkQueueWaitIdle(queue); ReleaseSRWLockExclusive(&q_lock); }
#else
static VkResult q_submit(uint32_t n, const VkSubmitInfo *si, VkFence f) { return vkQueueSubmit(queue, n, si, f); }
static void q_idle(void) { vkQueueWaitIdle(queue); }
#endif
static int fg_on_amd(void);
static void dev_idle(void) { if (fg_on_amd()) q_idle(); else vkDeviceWaitIdle(dev); }
static VkFormat depth_fmt;

static VkSwapchainKHR swapchain;
static VkFormat sc_fmt;
static VkExtent2D sc_ext;
static uint32_t sc_count;
static int shot_out;   /* RC_SHOTOUT=1: RC_SHOT saves the window's image, not the render target (debug) */
static VkImage sc_img[8];
static VkImageView sc_view[8];   /* for the touch overlay pass (the frame itself is blitted) */
static VkSemaphore sc_done[8];   /* render finished, per swapchain image */

static VkDescriptorSetLayout dsl;
static VkPipelineLayout plal;
static VkShaderModule vs_mod, fs_mod;

typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; VkDeviceSize size, pos; } Ring;
static int has_rt;               /* the card has ray queries (fx_rt.h) */
static uint32_t rt_align = 256;  /* of an acceleration structure's scratch memory */

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer cmd, up;
    VkFence fence;
    VkSemaphore acquired;
    VkDescriptorPool dpool;
    Ring vtx, idx, ubo, stage;
    VkImage gimg[512]; VkImageView gview[512]; VkDeviceMemory gmem[512]; int ngarbage;
    int up_used;
} Frame;
static Frame frames[FRAMES];
static int fi;   /* current frame slot */

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static int ring_create(Ring *r, VkDeviceSize size, VkBufferUsageFlags usage) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE};
    VKC(vkCreateBuffer(dev, &bi, 0, &r->buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, r->buf, &mr);
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, 0, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT ? &fl : 0, mr.size,
                               mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VKC(vkAllocateMemory(dev, &ai, 0, &r->mem));
    VKC(vkBindBufferMemory(dev, r->buf, r->mem, 0));
    VKC(vkMapMemory(dev, r->mem, 0, size, 0, (void **)&r->map));
    r->size = size;
    r->pos = 0;
    return 1;
}

/* bump allocation in a per-frame ring; NULL when full */
static void *ring_alloc(Ring *r, VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize *off) {
    VkDeviceSize p = (r->pos + align - 1) & ~(align - 1);
    if (p + bytes > r->size) return NULL;
    r->pos = p + bytes;
    *off = p;
    return r->map + p;
}

/* ---- device-local image memory: 64 MB blocks, first-fit free lists (stays under maxMemoryAllocationCount) ---- */
typedef struct { VkDeviceSize off, size; } Span;
typedef struct { VkDeviceMemory mem; uint32_t type; VkDeviceSize size; Span *free; int nfree, capfree; } Block;
static Block blocks[64];
static int nblocks;
#define BLOCK_SIZE (64ull << 20)

typedef struct { VkDeviceMemory mem; VkDeviceSize off, size; int block; } Alloc;

static int img_alloc(VkMemoryRequirements mr, Alloc *out) {
    uint32_t type = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    for (int pass = 0; pass < 2; pass++) {
        for (int b = 0; b < nblocks; b++) {
            Block *bl = &blocks[b];
            if (bl->type != type) continue;
            for (int i = 0; i < bl->nfree; i++) {
                Span *s = &bl->free[i];
                VkDeviceSize a = (s->off + mr.alignment - 1) & ~(mr.alignment - 1);
                if (a + mr.size > s->off + s->size) continue;
                VkDeviceSize end = s->off + s->size;
                out->mem = bl->mem; out->off = a; out->size = mr.size; out->block = b;
                /* split: [s->off, a) stays free (alignment gap), [a + size, end) stays free */
                VkDeviceSize head = a - s->off;
                if (head) { s->size = head; if (end > a + mr.size) { if (bl->nfree == bl->capfree) { bl->capfree *= 2; bl->free = realloc(bl->free, bl->capfree * sizeof(Span)); } bl->free[bl->nfree++] = (Span){a + mr.size, end - a - mr.size}; } }
                else if (end > a + mr.size) { s->off = a + mr.size; s->size = end - a - mr.size; }
                else { bl->free[i] = bl->free[--bl->nfree]; }
                return 1;
            }
        }
        if (pass == 0) {   /* new block */
            if (nblocks == 64) break;
            VkDeviceSize sz = mr.size > BLOCK_SIZE ? mr.size : BLOCK_SIZE;
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, sz, type};
            Block *bl = &blocks[nblocks];
            if (vkAllocateMemory(dev, &ai, 0, &bl->mem) != VK_SUCCESS) break;
            bl->type = type; bl->size = sz; bl->capfree = 64; bl->free = malloc(64 * sizeof(Span));
            bl->free[0] = (Span){0, sz}; bl->nfree = 1;
            nblocks++;
        }
    }
    LOG("[gpu] out of image memory\n");
    return 0;
}

static void img_free(Alloc a) {
    Block *bl = &blocks[a.block];
    if (bl->nfree == bl->capfree) { bl->capfree *= 2; bl->free = realloc(bl->free, bl->capfree * sizeof(Span)); }
    bl->free[bl->nfree++] = (Span){a.off, a.size};
    /* merge neighbours (small lists: quadratic is fine) */
    for (int i = 0; i < bl->nfree; i++)
        for (int j = 0; j < bl->nfree; j++)
            if (i != j && bl->free[i].off + bl->free[i].size == bl->free[j].off) {
                bl->free[i].size += bl->free[j].size;
                bl->free[j] = bl->free[--bl->nfree];
                j = -1;
                if (i >= bl->nfree) break;
            }
}

typedef struct { VkImage img; VkImageView view; Alloc mem; VkImageLayout layout; } Img;

static int img_create_n(Img *im, uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage,
                        VkImageAspectFlags aspect, int samples) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = (VkExtent3D){w, h, 1};
    ci.mipLevels = levels; ci.arrayLayers = 1; ci.samples = (VkSampleCountFlagBits)samples; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKC(vkCreateImage(dev, &ci, 0, &im->img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, im->img, &mr);
    if (!img_alloc(mr, &im->mem)) { vkDestroyImage(dev, im->img, 0); im->img = 0; return 0; }
    VKC(vkBindImageMemory(dev, im->img, im->mem.mem, im->mem.off));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, 0, 0, im->img, VK_IMAGE_VIEW_TYPE_2D, fmt,
                                {0}, {aspect, 0, levels, 0, 1}};
    VKC(vkCreateImageView(dev, &vi, 0, &im->view));
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 1;
}

static int img_create(Img *im, uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    return img_create_n(im, w, h, levels, fmt, usage, aspect, 1);
}

/* deferred destruction: the frame slot that used it may still be in flight */
static Alloc gallocs[FRAMES][512];
static void img_destroy_later(Img *im) {
    Frame *f = &frames[fi];
    if (!im->img) return;
    if (f->ngarbage == 512) {   /* flush: wait for the GPU (rare) */
        dev_idle();
        for (int i = 0; i < f->ngarbage; i++) {
            vkDestroyImageView(dev, f->gview[i], 0); vkDestroyImage(dev, f->gimg[i], 0); img_free(gallocs[fi][i]);
        }
        f->ngarbage = 0;
    }
    f->gimg[f->ngarbage] = im->img; f->gview[f->ngarbage] = im->view; gallocs[fi][f->ngarbage] = im->mem;
    f->ngarbage++;
    memset(im, 0, sizeof *im);
}

static void barrier(VkCommandBuffer cb, Img *im, VkImageAspectFlags aspect, VkImageLayout to) {
    if (im->layout == to) return;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = im->layout; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im->img;
    b.subresourceRange = (VkImageSubresourceRange){aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
    im->layout = to;
}

static void raw_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}

/* HDR (RC_HDR=1; 2 = also on a screen without HDR, for tests). Everything is drawn and put together in SDR as ever, then one
 * pass (hdr.frag) writes the window's scRGB image. RC_HDRWHITE: paper white in nits (unset: Windows' own SDR white level),
 * RC_HDRHL: highlights 0 off, 1 medium (default), 2 strong, RC_HDRPEAK: the screen's peak in nits. hdr_check follows the
 * settings and the screen the window is on. */
static struct {
    int want, force, hl, gen, tick;
    int on;                        /* the swapchain is scRGB */
    int refused;                   /* the surface has no such format */
    int disp_on; float disp_peak, disp_white;
    float paper, peak, knee, set_white, set_peak;
} hdr = {.gen = -1};
static int has_colorspace;         /* VK_EXT_swapchain_colorspace */
static int world_drawn;            /* this frame has a 3D scene: highlights only then, menus and movies stay at paper white */

volatile int g_vsync_paces;   /* read by nv2a.c (flip pacing) */
static int g_fg;                          /* RC_FG (fx_fg.h) */
static int pic_gen = -1;               /* settings (g_set_gen) the picture options were read from */
static int sc_fg;                      /* frame generation of the swap chain: 0 none, 1 AMD, 4 NVIDIA */
static int fg_kind(void);
static int fg_hz;
#ifdef _WIN32
static int fg_make(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc);
static void fg_free(void);
static VkResult fg_sc_images(uint32_t *n, VkImage *img);
#else
static int fg_make(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) { return 0; }
static void fg_free(void) {}
static VkResult fg_sc_images(uint32_t *n, VkImage *img) { return VK_ERROR_UNKNOWN; }
#endif
static int swapchain_create(void) {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pdev, surface, &caps);
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) return 0;   /* minimized */
    uint32_t n = 32;
    VkSurfaceFormatKHR fmts[32];
    vkGetPhysicalDeviceSurfaceFormatsKHR(pdev, surface, &n, fmts);
    VkSurfaceFormatKHR pick = fmts[0];
    for (uint32_t i = 0; i < n; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) { pick = fmts[i]; break; }
    if (hdr.on) {
        int ok = 0;
        for (uint32_t i = 0; i < n && !ok; i++)
            if (fmts[i].format == VK_FORMAT_R16G16B16A16_SFLOAT && fmts[i].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) { pick = fmts[i]; ok = 1; }
        if (!ok) { LOG("[hdr] this screen or driver takes no scRGB picture: SDR\n"); hdr.on = 0; hdr.refused = 1; }
    }
    sc_fmt = pick.format;
    sc_ext = caps.currentExtent;
    if (sc_ext.width == UINT32_MAX) {   /* Wayland: the surface takes the swapchain's size; use the window's */
        RECT cr;
        GetClientRect(g_hwnd, &cr);
        sc_ext.width = (uint32_t)(cr.right > 0 ? cr.right : 640);
        sc_ext.height = (uint32_t)(cr.bottom > 0 ? cr.bottom : 480);
    }
    uint32_t want = caps.minImageCount + 1;
    if (caps.maxImageCount && want > caps.maxImageCount) want = caps.maxImageCount;
    VkPresentModeKHR modes[8];
    uint32_t nm = 8;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pdev, surface, &nm, modes);
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;   /* the game paces itself on vblank; FIFO is always there */
    const char *vs = getenv("RC_VSYNC");
    if (vs && *vs == '0')
        for (uint32_t i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR || modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) pm = modes[i];
    {   /* FIFO on a ~60 Hz display: present already waits for the display, so nv2a.c's flip pacer stands down. Both
         * clocks pacing at once beat against each other (55.5 fps everywhere, 2026-12-07). */
        int hz = 0;
#ifdef _WIN32
        MONITORINFOEXW mi = {0};
        DEVMODEW dm = {0};
        mi.cbSize = sizeof mi; dm.dmSize = sizeof dm;
        if (g_hwnd && GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&mi) &&
            EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) hz = (int)dm.dmDisplayFrequency;
#endif
        fg_hz = hz;
        sc_fg = fg_kind();
        if (sc_fg)   /* twice the pictures: not held back by the screen */
            for (int k = 0; k < 2; k++) for (uint32_t i = 0; i < nm; i++) if (modes[i] == (k ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR)) pm = modes[i];
        g_vsync_paces = pm == VK_PRESENT_MODE_FIFO_KHR && hz >= 59 && hz <= 61;
        LOG("[gpu] present mode %d, display %d Hz%s\n", (int)pm, hz, g_vsync_paces ? ": vsync paces the flips" : "");
    }
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface; ci.minImageCount = want; ci.imageFormat = sc_fmt; ci.imageColorSpace = pick.colorSpace;
    ci.imageExtent = sc_ext; ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    shot_out = getenv("RC_SHOTOUT") && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (shot_out) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    /* the picture is drawn upright: on a phone held sideways (currentTransform = rotate 90 / 270) the compositor turns it */
    ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    sc_transform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; ci.presentMode = pm; ci.clipped = VK_TRUE;
    VkSwapchainKHR sc = 0;
    if (sc_fg == 1 || fg_on_amd()) {   /* AMD's swap chain: the old one goes first */
        for (uint32_t i = 0; i < 8; i++) if (sc_view[i]) { vkDestroyImageView(dev, sc_view[i], 0); sc_view[i] = 0; }
        if (fg_on_amd()) fg_free(); else if (swapchain) vkDestroySwapchainKHR(dev, swapchain, 0);
        swapchain = 0;
        if (ci.minImageCount < 3) ci.minImageCount = 3;
        if (sc_fg == 1 && !fg_make(&ci, &sc)) sc_fg = 0;
    }
    ci.oldSwapchain = swapchain;
    if (!sc) VKC(vkCreateSwapchainKHR(dev, &ci, 0, &sc));
    for (uint32_t i = 0; i < 8; i++) if (sc_view[i]) { vkDestroyImageView(dev, sc_view[i], 0); sc_view[i] = 0; }
    if (swapchain) vkDestroySwapchainKHR(dev, swapchain, 0);
    swapchain = sc;
    sc_count = 0;   /* the exact count first: frame generation's versions of this function do not take a larger one */
    if (sc_fg == 1) fg_sc_images(&sc_count, NULL); else vkGetSwapchainImagesKHR(dev, swapchain, &sc_count, NULL);
    if (sc_count > 8) { LOG("[gpu] %u swap chain images\n", sc_count); return 0; }
    if (sc_fg == 1) fg_sc_images(&sc_count, sc_img); else vkGetSwapchainImagesKHR(dev, swapchain, &sc_count, sc_img);
    for (uint32_t i = 0; i < sc_count; i++) {
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, 0, 0, sc_img[i], VK_IMAGE_VIEW_TYPE_2D, sc_fmt};
        vci.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(dev, &vci, 0, &sc_view[i]) != VK_SUCCESS) sc_view[i] = 0;
        if (!sc_done[i]) {
            VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vkCreateSemaphore(dev, &si, 0, &sc_done[i]);
        }
    }
    LOG("[gpu] swapchain %ux%u, %u images, format %d, present mode %d, transform %X (surface %X)\n", sc_ext.width, sc_ext.height,
        sc_count, sc_fmt, pm, (unsigned)ci.preTransform, (unsigned)sc_transform);
    return 1;
}

/* ================================================================ surfaces */

typedef struct {
    uint32_t addr; int w, h, hw, hh;   /* active guest size (clip) and its host size */
    int aw, ah;                        /* allocated guest size: grows only; a smaller clip renders into the top-left */
    Img color;
    uint32_t last_frame;               /* last drawn to or sampled */
    uint32_t drawn_frame, sum_frame;   /* guest_sum taken / checked in this frame */
    uint64_t guest_sum;                /* guest memory under it when it was drawn (rt_overwritten) */
    uint64_t serial;                   /* order of the last draw into it, over both sets */
} Surface;
typedef struct { uint32_t addr; int w, h; Img depth; VkImageView dview; uint32_t last_frame; uint64_t serial; } ZSurface;   /* w, h: allocated (grows only) */   /* dview: depth aspect only (shadow maps) */
/* Kamino (PRO) keeps 15 character shadow textures and 12 screen buffers, and redraws one shadow a frame. With 16 slots,
 * freed by the last draw, shadows still in use were dropped and came back black: floors and walls flickered. */
#define MAX_RTS 64
/* two sets, for temporal upscaling (fx_up.h): 0 at the scene's size, 1 at full size. Without it only set 0 is used */
static int rt_set;
static Surface rts_[2][MAX_RTS]; static int n_rts_[2];
static ZSurface zss_[2][8]; static int n_zss_[2];
#define rts rts_[rt_set]
#define n_rts n_rts_[rt_set]
#define zss zss_[rt_set]
#define n_zss n_zss_[rt_set]
static uint64_t rt_serial;
static int up_mode;                   /* RC_UPSCALE 4..7 (fx_up.h), 0 = no temporal upscaling */
static int up_go;                     /* the last 3D scene can be upscaled: the next frame starts in set 0 */
static float scale_small, scale_full; /* render scales of the two sets */
static float mo_jx, mo_jy;            /* this frame's shift of the scene, host pixels */
static int has_memreq2;
#include "sl_up.h"
static Surface *cur_rt;
static ZSurface *cur_zs;
static int rendering;                 /* inside vkCmdBeginRendering */
static Surface *r_rt; static ZSurface *r_zs;   /* what the active rendering pass targets */
static int r_hw, r_hh;                         /* and its render area */
static int clip_x, clip_y;                     /* surface clip origin (split screen: view 2 starts at x 320) */
static int r_cx, r_cy;                         /* origin of the scissor set in the active pass */

static VkCommandBuffer CMD(void) { return frames[fi].cmd; }

static void end_rendering(void) {
    if (rendering) { vkCmdEndRendering(CMD()); rendering = 0; }
}

/* the NV2A draws only inside the surface clip: scissor from its origin to the surface's size */
static void set_clip_scissor(void) {
    int x = HP(clip_x), y = HP(clip_y);
    if (x >= cur_rt->hw) x = 0;
    if (y >= cur_rt->hh) y = 0;
    VkRect2D sc = {{x, y}, {(uint32_t)(cur_rt->hw - x), (uint32_t)(cur_rt->hh - y)}};
    vkCmdSetScissor(CMD(), 0, 1, &sc);
    r_cx = clip_x; r_cy = clip_y;
}

/* RC_OPTAB=1: the draw caches (texture hash, descriptor sets, dynamic state) are off in odd frames; the "busy" log line
 * compares even and odd frames (debug) */
static int opt_off(void) {
    static int ab = -1;
    if (ab < 0) ab = getenv("RC_OPTAB") != NULL;
    return ab && (frame_no & 1);
}

/* dynamic state of the current rendering as last set by draw_impl (dst_ok = 0: unknown, set everything) */
typedef struct {
    uint32_t cull, front, ztest, zwrite, bias, zfunc, stest, sop[4], sfmask, smask, sref;
    float units, factor, bc[4];
} DynState;
static DynState dst;
static VkPipeline dst_pipe;
static int dst_ok;

/* MSAA (RC_MSAA=2, 4, 8). The 3D scene is drawn into multisampled images; whenever that stops, the result is resolved
 * into the surface's own images, so everything that reads a surface (textures, effects, the picture on screen) finds it
 * there as without MSAA. The scene ends where its effects run (fx_watch, fx_apply): the HUD after it is drawn straight
 * into the surface. Shadow maps and the game's small glow buffers are never multisampled. */
static int g_msaa = 1, ms_failed;     /* samples asked for, limited to what the card can do */
static Img ms_color, ms_depth;
static int ms_w, ms_h, ms_n;          /* size and samples of the two */
static Surface *ms_rt; static ZSurface *ms_zs;   /* whose content they hold in this frame, NULL: nobody's */
static int r_ms;                      /* samples of the active rendering */
static Surface *fx_rt;
static int fx_done;
static int ms_start(void);
static int ms_wanted(void) {
    return g_msaa > 1 && !up_mode && !ms_failed && !fx_done && cur_zs && cur_rt->w >= 320 && cur_rt->h >= 200 && (!fx_rt || fx_rt == cur_rt) ? g_msaa : 1;
}

static void begin_rendering(void) {
    int ms = ms_wanted();
    if (rendering && r_ms == ms && r_rt == cur_rt && r_zs == cur_zs && r_hw == cur_rt->hw && r_hh == cur_rt->hh) {
        if (r_cx != clip_x || r_cy != clip_y) set_clip_scissor();
        return;
    }
    end_rendering();
    if (ms > 1 && !ms_start()) { ms_failed = 1; ms = 1; LOG("[gpu] MSAA failed: off\n"); }
    r_ms = ms;
    if (ms == 1) {   /* drawn to without them: they are out of date */
        if (ms_rt == cur_rt) ms_rt = NULL;
        if (ms_zs == cur_zs) ms_zs = NULL;
    }
    static int pl = -1;   /* RC_DRAWLOG also lists the passes */
    if (pl < 0) { const char *e = getenv("RC_DRAWLOG"); pl = e ? atoi(e) : 0; }
    if (pl && (int)frame_no == pl) LOG("[pass] rt %08X %dx%d zs %08X ms %d fx_rt %08X done %d\n", cur_rt->addr, cur_rt->w, cur_rt->h,
        cur_zs ? cur_zs->addr : 0, ms, fx_rt ? fx_rt->addr : 0, fx_done);
    barrier(CMD(), &cur_rt->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (cur_zs) barrier(CMD(), &cur_zs->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = cur_rt->color.view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingAttachmentInfo za = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (cur_zs) {
        za.imageView = cur_zs->depth.view; za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (ms > 1) {
        ca.resolveImageView = ca.imageView; ca.resolveImageLayout = ca.imageLayout; ca.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        za.resolveImageView = za.imageView; za.resolveImageLayout = za.imageLayout; za.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        ca.imageView = ms_color.view; za.imageView = ms_depth.view;
    }
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = (VkRect2D){{0, 0}, {(uint32_t)cur_rt->hw, (uint32_t)cur_rt->hh}};
    ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    if (cur_zs) { ri.pDepthAttachment = &za; ri.pStencilAttachment = &za; }
    vkCmdBeginRendering(CMD(), &ri);
    dst_ok = 0;
    rendering = 1; r_rt = cur_rt; r_zs = cur_zs; r_hw = cur_rt->hw; r_hh = cur_rt->hh;
    VkViewport vp = {0, 0, (float)cur_rt->hw, (float)cur_rt->hh, 0, 1};
    if ((mo_jx != 0 || mo_jy != 0) && rt_set == 0 && !fx_done && cur_zs && cur_rt->w >= 320 && cur_rt->h >= 200 && (!fx_rt || fx_rt == cur_rt)) { vp.x = mo_jx; vp.y = mo_jy; }
    vkCmdSetViewport(CMD(), 0, 1, &vp);
    set_clip_scissor();
}

static Surface *find_rt_in(int set, uint32_t addr) {
    for (int i = 0; i < n_rts_[set]; i++) if (rts_[set][i].addr == addr && rts_[set][i].color.img) return &rts_[set][i];
    return NULL;
}
static Surface *find_rt(uint32_t addr) {   /* the one drawn to last, of either set */
    Surface *a = find_rt_in(rt_set, addr), *b = find_rt_in(!rt_set, addr);
    return !a ? b : b && b->serial > a->serial ? b : a;
}
/* the surface was last drawn to in the other set: its picture, at this one's size, before more is drawn over it */
static void rt_bring(Surface *s) {
    Surface *o = find_rt_in(!rt_set, s->addr);
    if (!o || o->serial <= s->serial) return;
    end_rendering();
    barrier(CMD(), &o->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(CMD(), &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const float so = rt_set ? scale_small : scale_full;
    int gw = o->aw < s->aw ? o->aw : s->aw, gh = o->ah < s->ah ? o->ah : s->ah;
    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int)((float)gw * so + 0.5f), (int)((float)gh * so + 0.5f), 1}},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {HP(gw), HP(gh), 1}}};
    vkCmdBlitImage(CMD(), o->color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
}

static void clear_image(Img *im, VkImageAspectFlags aspect) {
    barrier(CMD(), im, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageSubresourceRange rg = {aspect, 0, 1, 0, 1};
    if (aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
        VkClearColorValue cc = {{0, 0, 0, 1}};
        vkCmdClearColorImage(CMD(), im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rg);
    } else {
        VkClearDepthStencilValue dz = {1.0f, 0};
        vkCmdClearDepthStencilImage(CMD(), im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dz, 1, &rg);
    }
}

static Surface *get_rt(uint32_t addr, int w, int h) {
    Surface *s = find_rt_in(rt_set, addr);
    if (s && s->w == w && s->h == h) return s;
    if (s && w <= s->aw && h <= s->ah) {   /* clip changed within the allocation (cutscene letterbox 640x420/480) */
        s->w = w; s->h = h; s->hw = HP(w); s->hh = HP(h);
        return s;
    }
    end_rendering();
    if (s) { if (w < s->aw) w = s->aw; if (h < s->ah) h = s->ah; }
    if (!s) {
        if (n_rts == MAX_RTS) {
            int o = 0;
            for (int i = 1; i < n_rts; i++) if (rts[i].last_frame < rts[o].last_frame) o = i;
            s = &rts[o];
        } else s = &rts[n_rts++];
    }
    img_destroy_later(&s->color);
    s->drawn_frame = s->sum_frame = 0; s->serial = 0;
    s->addr = addr; s->w = s->aw = w; s->h = s->ah = h; s->hw = HP(w); s->hh = HP(h);
    if (!img_create(&s->color, s->hw, s->hh, 1, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return NULL;
    clear_image(&s->color, VK_IMAGE_ASPECT_COLOR_BIT);
    LOG("[gpu] render target %08X %dx%d\n", addr, w, h);
    return s;
}

static ZSurface *get_zs(uint32_t addr, int w, int h) {
    for (int i = 0; i < n_zss; i++) if (zss[i].addr == addr && w <= zss[i].w && h <= zss[i].h && zss[i].depth.img) return &zss[i];
    end_rendering();
    ZSurface *z = NULL;
    for (int i = 0; i < n_zss; i++) if (zss[i].addr == addr) z = &zss[i];
    if (z) { if (w < z->w) w = z->w; if (h < z->h) h = z->h; }
    if (!z && n_zss < 8) z = &zss[n_zss++];
    if (!z) {   /* full: the one bound longest ago */
        z = &zss[0];
        for (int i = 1; i < n_zss; i++) if (zss[i].last_frame < z->last_frame) z = &zss[i];
    }
    if (z->dview) { dev_idle(); vkDestroyImageView(dev, z->dview, 0); z->dview = 0; }   /* rare: grows only */
    img_destroy_later(&z->depth);
    z->addr = addr; z->w = w; z->h = h;
    if (!img_create(&z->depth, HP(w), HP(h), 1, depth_fmt,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return NULL;
    VkImageViewCreateInfo dvi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, 0, 0, z->depth.img, VK_IMAGE_VIEW_TYPE_2D, depth_fmt,
                                 {0}, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
    VKC(vkCreateImageView(dev, &dvi, 0, &z->dview));
    clear_image(&z->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    LOG("[gpu] depth surface %08X %dx%d\n", addr, w, h);
    return z;
}

/* The renderer never writes guest memory, so once the bytes under a surface change the game has loaded something else
 * there, and the surface is stale. */
static uint64_t rt_sum(const Surface *s) {
    uint32_t n = (uint32_t)s->aw * (uint32_t)s->ah * 2;   /* 2: the smallest pixel */
    if (n > 16384) n = 16384;
    if (s->addr + n > RAM_SIZE) return 0;
    return XXH3_64bits(g_mem + s->addr, n);
}
static void rt_drawn(Surface *s) {
    s->last_frame = frame_no;
    s->serial = ++rt_serial;
    if (s->drawn_frame != frame_no) { s->drawn_frame = s->sum_frame = frame_no; s->guest_sum = rt_sum(s); }
}
static int rt_overwritten(Surface *s) {
    s->last_frame = frame_no;
    if (s->sum_frame == frame_no) return 0;
    s->sum_frame = frame_no;
    return rt_sum(s) != s->guest_sum;
}

int gpu_rendered(uint32_t addr) { Surface *s = find_rt(addr); return s && !rt_overwritten(s); }

static void surface_size(int *w, int *h) {
    uint32_t ch = KREG(K_CLIP_H), cv = KREG(K_CLIP_V);
    *w = (int)((ch & 0xFFFF) + (ch >> 16));
    *h = (int)((cv & 0xFFFF) + (cv >> 16));
    clip_x = (int)(ch & 0xFFFF); clip_y = (int)(cv & 0xFFFF);
    if (*w <= 0 || *w > 4096) *w = 640;
    if (*h <= 0 || *h > 4096) *h = 480;
}

/* Front buffers: the surfaces PCRTC_START has scanned out. XDK 5849 Swap leaves no surface in 1D8C, so a flip
 * presents the one of them drawn last; the last color target would be a shadow map (Prologue: 256x256). */
static uint32_t fb_addrs[4];
static Surface *last_fb;
static int is_front_buffer(uint32_t a) {
    for (int i = 0; i < 4; i++) if (fb_addrs[i] && fb_addrs[i] == a) return 1;
    return 0;
}
static void note_front_buffer(void) {
    extern volatile uint32_t g_crtc_start;
    uint32_t a = g_crtc_start & 0x03FFFFFF;
    if (!a || is_front_buffer(a)) return;
    for (int i = 0; i < 4; i++) if (!fb_addrs[i]) { fb_addrs[i] = a; return; }
}

/* select the guest's current color/zeta surfaces (does not begin rendering) */
static int select_targets(void) {
    int w, h;
    surface_size(&w, &h);
    uint32_t caddr = (nv2a_dma_base(KREG(K_DMA_COLOR)) + KREG(K_COLOR_OFFSET)) & 0x03FFFFFF;
    cur_rt = get_rt(caddr, w, h);
    if (!cur_rt) return 0;
    if (up_mode) rt_bring(cur_rt);
    rt_drawn(cur_rt);
    if (is_front_buffer(caddr)) last_fb = cur_rt;
    uint32_t zfmt = (KREG(K_SURF_FORMAT) >> 4) & 0xF;
    cur_zs = NULL;
    if (zfmt) {
        uint32_t zaddr = (nv2a_dma_base(KREG(K_DMA_ZETA)) + KREG(K_ZETA_OFFSET)) & 0x03FFFFFF;
        cur_zs = get_zs(zaddr, w, h);
        if (cur_zs) { cur_zs->last_frame = frame_no; cur_zs->serial = rt_serial; }
    }
    return 1;
}

/* ================================================================ textures */

static uint64_t hash_mem(uint32_t a, uint32_t n, uint64_t h) {
    a &= 0x03FFFFFF;
    if (a + n > RAM_SIZE) n = a < RAM_SIZE ? RAM_SIZE - a : 0;
    return XXH3_64bits_withSeed(g_mem + a, n, h);
}

static void swizzle_tables(int w, int h, uint32_t *xs, uint32_t *ys) {
    for (int x = 0; x < w; x++) {
        uint32_t o = 0, bit = 1;
        for (int i = 0; (1 << i) < w || (1 << i) < h; i++) {
            if ((1 << i) < w) { if (x & (1 << i)) o |= bit; bit <<= 1; }
            if ((1 << i) < h) bit <<= 1;
        }
        xs[x] = o;
    }
    for (int y = 0; y < h; y++) {
        uint32_t o = 0, bit = 1;
        for (int i = 0; (1 << i) < w || (1 << i) < h; i++) {
            if ((1 << i) < w) bit <<= 1;
            if ((1 << i) < h) { if (y & (1 << i)) o |= bit; bit <<= 1; }
        }
        ys[y] = o;
    }
}

enum { TF_NONE, TF_Y8, TF_AY8, TF_A8, TF_A8Y8, TF_1555, TF_X555, TF_4444, TF_565, TF_8888, TF_X888, TF_I8,
       TF_ABGR, TF_BGRA, TF_RGBA, TF_DXT1, TF_DXT3, TF_DXT5, TF_DEPTH, TF_R6G5B5, TF_G8B8 };
/* block-compressed kinds. A range test (kind >= TF_DXT1) also caught TF_R6G5B5 / TF_G8B8, listed after them: the
 * squad's L6V5U5 bump maps were sized and decoded as DXT blocks, and the env-bump stages sampled noise (marbled
 * armor and weapons) */
static int is_dxt(int kind) { return kind == TF_DXT1 || kind == TF_DXT3 || kind == TF_DXT5; }
typedef struct { int kind, bpp, swizzled; } TexFmt;

static TexFmt tex_format(uint32_t c) {
    TexFmt f = {TF_NONE, 0, 1};
    switch (c) {
    case 0x00: f.kind = TF_Y8; f.bpp = 1; break;
    case 0x01: f.kind = TF_AY8; f.bpp = 1; break;
    case 0x02: f.kind = TF_1555; f.bpp = 2; break;
    case 0x03: f.kind = TF_X555; f.bpp = 2; break;
    case 0x04: f.kind = TF_4444; f.bpp = 2; break;
    case 0x05: f.kind = TF_565; f.bpp = 2; break;
    case 0x06: f.kind = TF_8888; f.bpp = 4; break;
    case 0x07: f.kind = TF_X888; f.bpp = 4; break;
    case 0x0B: f.kind = TF_I8; f.bpp = 1; break;
    case 0x0C: f.kind = TF_DXT1; f.swizzled = 0; break;
    case 0x0E: f.kind = TF_DXT3; f.swizzled = 0; break;
    case 0x0F: f.kind = TF_DXT5; f.swizzled = 0; break;
    case 0x10: f.kind = TF_1555; f.bpp = 2; f.swizzled = 0; break;
    case 0x11: f.kind = TF_565; f.bpp = 2; f.swizzled = 0; break;
    case 0x12: f.kind = TF_8888; f.bpp = 4; f.swizzled = 0; break;
    case 0x13: f.kind = TF_Y8; f.bpp = 1; f.swizzled = 0; break;
    case 0x19: f.kind = TF_A8; f.bpp = 1; break;
    case 0x1A: f.kind = TF_A8Y8; f.bpp = 2; break;
    case 0x1B: f.kind = TF_AY8; f.bpp = 1; f.swizzled = 0; break;
    case 0x1C: f.kind = TF_X555; f.bpp = 2; f.swizzled = 0; break;
    case 0x1D: f.kind = TF_4444; f.bpp = 2; f.swizzled = 0; break;
    case 0x1E: f.kind = TF_X888; f.bpp = 4; f.swizzled = 0; break;
    case 0x1F: f.kind = TF_A8; f.bpp = 1; f.swizzled = 0; break;
    case 0x20: f.kind = TF_A8Y8; f.bpp = 2; f.swizzled = 0; break;
    case 0x27: f.kind = TF_R6G5B5; f.bpp = 2; break;                  /* D3DFMT_L6V5U5 (bump luminance) */
    case 0x28: f.kind = TF_G8B8; f.bpp = 2; break;                    /* D3DFMT_V8U8 (bump du/dv) */
    case 0x2A: f.kind = TF_DEPTH; f.bpp = 4; break;                   /* depth X8_Y24 fixed (shadow maps) */
    case 0x2C: f.kind = TF_DEPTH; f.bpp = 2; break;                   /* depth Y16 fixed */
    case 0x2E: f.kind = TF_DEPTH; f.bpp = 4; f.swizzled = 0; break;
    case 0x30: f.kind = TF_DEPTH; f.bpp = 2; f.swizzled = 0; break;
    case 0x3A: f.kind = TF_ABGR; f.bpp = 4; break;
    case 0x3B: f.kind = TF_BGRA; f.bpp = 4; break;
    case 0x3C: f.kind = TF_RGBA; f.bpp = 4; break;
    case 0x3F: f.kind = TF_ABGR; f.bpp = 4; f.swizzled = 0; break;
    case 0x40: f.kind = TF_BGRA; f.bpp = 4; f.swizzled = 0; break;
    case 0x41: f.kind = TF_RGBA; f.bpp = 4; f.swizzled = 0; break;
    default: break;
    }
    return f;
}

static uint32_t c5(uint32_t v) { return (v << 3) | (v >> 2); }
static uint32_t c6(uint32_t v) { return (v << 2) | (v >> 4); }

/* one texel -> RGBA8 (R in the low byte) */
/* DXT1/3/5 block -> 4x4 RGBA8 texels (texel() byte order: r | g << 8 | b << 16 | a << 24), for GPUs without BC */
static uint32_t rgb565(uint16_t v) { return c5(v >> 11) | c6((v >> 5) & 63) << 8 | c5(v & 31) << 16; }
static void dxt_block(int kind, const uint8_t *b, uint32_t out[16]) {
    const uint8_t *cb = kind == TF_DXT1 ? b : b + 8;
    uint16_t c0 = (uint16_t)(cb[0] | cb[1] << 8), c1 = (uint16_t)(cb[2] | cb[3] << 8);
    uint32_t p[4];
    p[0] = rgb565(c0) | 0xFF000000u;
    p[1] = rgb565(c1) | 0xFF000000u;
    uint32_t r0 = p[0] & 255, g0 = (p[0] >> 8) & 255, b0 = (p[0] >> 16) & 255;
    uint32_t r1 = p[1] & 255, g1 = (p[1] >> 8) & 255, b1 = (p[1] >> 16) & 255;
    if (kind != TF_DXT1 || c0 > c1) {
        p[2] = (2 * r0 + r1) / 3 | (2 * g0 + g1) / 3 << 8 | (2 * b0 + b1) / 3 << 16 | 0xFF000000u;
        p[3] = (r0 + 2 * r1) / 3 | (g0 + 2 * g1) / 3 << 8 | (b0 + 2 * b1) / 3 << 16 | 0xFF000000u;
    } else {
        p[2] = (r0 + r1) / 2 | (g0 + g1) / 2 << 8 | (b0 + b1) / 2 << 16 | 0xFF000000u;
        p[3] = 0;   /* transparent black */
    }
    uint32_t idx = (uint32_t)(cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24);
    for (int i = 0; i < 16; i++) out[i] = p[(idx >> (2 * i)) & 3];
    if (kind == TF_DXT3) {
        for (int i = 0; i < 16; i++) {
            uint32_t a = (b[i / 2] >> (4 * (i & 1))) & 15;
            out[i] = (out[i] & 0x00FFFFFFu) | (a * 17) << 24;
        }
    } else if (kind == TF_DXT5) {
        uint32_t a[8], a0 = b[0], a1 = b[1];
        a[0] = a0; a[1] = a1;
        if (a0 > a1) for (int k = 1; k < 7; k++) a[k + 1] = ((7 - k) * a0 + k * a1) / 7;
        else { for (int k = 1; k < 5; k++) a[k + 1] = ((5 - k) * a0 + k * a1) / 5; a[6] = 0; a[7] = 255; }
        uint64_t bits = 0;
        for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
        for (int i = 0; i < 16; i++) out[i] = (out[i] & 0x00FFFFFFu) | a[(bits >> (3 * i)) & 7] << 24;
    }
}

static uint32_t texel(int kind, const uint8_t *p, const uint32_t *pal) {
    uint32_t v, r, g, b, a;
    switch (kind) {
    case TF_Y8: v = p[0]; return v | v << 8 | v << 16 | 0xFF000000u;
    case TF_AY8: v = p[0]; return v | v << 8 | v << 16 | v << 24;
    case TF_A8: return (uint32_t)p[0] << 24;
    case TF_A8Y8: v = p[0]; return v | v << 8 | v << 16 | (uint32_t)p[1] << 24;
    case TF_1555: case TF_X555:
        v = p[0] | p[1] << 8;
        r = c5((v >> 10) & 31); g = c5((v >> 5) & 31); b = c5(v & 31);
        a = kind == TF_X555 ? 255 : (v & 0x8000) ? 255 : 0;
        return r | g << 8 | b << 16 | a << 24;
    case TF_4444:
        v = p[0] | p[1] << 8;
        r = ((v >> 8) & 15) * 17; g = ((v >> 4) & 15) * 17; b = (v & 15) * 17; a = (v >> 12) * 17;
        return r | g << 8 | b << 16 | a << 24;
    case TF_565:
        v = p[0] | p[1] << 8;
        return c5(v >> 11) | c6((v >> 5) & 63) << 8 | c5(v & 31) << 16 | 0xFF000000u;
    case TF_R6G5B5:   /* L6V5U5: r = L, g = V, b = U (xemu's channel layout); the signed V and U are stored offset-binary
                       * (sign bit flipped) so linear filtering stays monotonic; nv2a.frag bump_s() undoes it */
        v = p[0] | p[1] << 8;
        return c6(v >> 10) | c5(((v >> 5) & 31) ^ 16) << 8 | c5((v & 31) ^ 16) << 16 | 0xFF000000u;
    case TF_G8B8: return (uint32_t)(p[1] ^ 0x80) << 8 | (uint32_t)(p[0] ^ 0x80) << 16 | 0xFF000000u;   /* V8U8, offset-binary */
    case TF_8888: return p[2] | p[1] << 8 | p[0] << 16 | (uint32_t)p[3] << 24;
    case TF_X888: return p[2] | p[1] << 8 | p[0] << 16 | 0xFF000000u;
    case TF_ABGR: return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
    case TF_BGRA: return p[1] | p[2] << 8 | p[3] << 16 | (uint32_t)p[0] << 24;
    case TF_RGBA: return p[3] | p[2] << 8 | p[1] << 16 | (uint32_t)p[0] << 24;
    case TF_I8: return pal[p[0]];
    default: return 0;
    }
}

typedef struct {
    uint32_t addr, fmt, pitch, pal_addr, pal_len;
    uint64_t hash;
    uint32_t last_frame, born;   /* born: frame of the last upload */
    int w, h, levels;
    int hd;           /* HD pack texture: 1 + pack index once loaded, -(1 + index) while waiting for upload budget */
    int glyph;        /* one of the game's button icons: 1 + index in g_glyph (A B X Y Black White), else 0 */
    Img im;
} TexEntry;
#define TEX_CACHE 4096
static TexEntry tcache[TEX_CACHE];
#define ADDR_SLOTS 4096
static TexEntry *addr_slot[ADDR_SLOTS];   /* latest entry per texture address (in-place re-upload) */
static Img white_tex;
static uint32_t st_draws, st_verts, st_newtex, st_worst, st_slow;   /* st_worst: 0.1 ms */

static uint32_t tex_bytes(TexFmt f, int w, int h, int levels, uint32_t pitch) {
    if (!f.swizzled && !is_dxt(f.kind)) return (pitch ? pitch : (uint32_t)w * f.bpp) * h;
    uint32_t n = 0;
    for (int l = 0; l < levels; l++) {
        int lw = w >> l, lh = h >> l;
        if (lw < 1) lw = 1;
        if (lh < 1) lh = 1;
        if (is_dxt(f.kind)) n += ((lw + 3) / 4) * ((lh + 3) / 4) * (f.kind == TF_DXT1 ? 8 : 16);
        else n += (uint32_t)lw * lh * f.bpp;
    }
    return n;
}

/* one mip level of guest texture data at src -> staging ring (*off); returns the guest bytes it used, 0 on failure */
static uint32_t stage_level(Frame *fr, TexFmt f, uint32_t src, int lw, int lh, uint32_t epitch, const uint32_t *pal,
                            VkDeviceSize *off_out) {
    int dxt = is_dxt(f.kind);
    VkDeviceSize off;
    uint32_t used;
    {
        if (dxt) {
            uint32_t bsz = f.kind == TF_DXT1 ? 8 : 16, bw = (lw + 3) / 4, bh = (lh + 3) / 4, sz = bw * bh * bsz;
            if (has_bc) {
                uint8_t *p = ring_alloc(&fr->stage, sz, 16, &off);
                if (!p) return 0;
                memcpy(p, g_mem + (src & 0x03FFFFFF), sz);
            } else {   /* no BC on this GPU: decode to RGBA8 */
                uint32_t *out = ring_alloc(&fr->stage, (VkDeviceSize)lw * lh * 4, 16, &off), blk[16];
                if (!out) return 0;
                const uint8_t *base = g_mem + (src & 0x03FFFFFF);
                for (uint32_t by = 0; by < bh; by++)
                    for (uint32_t bx = 0; bx < bw; bx++) {
                        dxt_block(f.kind, base + (by * bw + bx) * bsz, blk);
                        for (int y = 0; y < 4 && (int)(by * 4) + y < lh; y++)
                            for (int x = 0; x < 4 && (int)(bx * 4) + x < lw; x++)
                                out[(by * 4 + y) * lw + bx * 4 + x] = blk[y * 4 + x];
                    }
            }
            used = sz;
        } else {
            uint32_t *out = ring_alloc(&fr->stage, (VkDeviceSize)lw * lh * 4, 16, &off);
            if (!out) return 0;
            const uint8_t *base = g_mem + (src & 0x03FFFFFF);
            if (f.swizzled) {
                uint32_t *xs = malloc(lw * 4), *ys = malloc(lh * 4);
                swizzle_tables(lw, lh, xs, ys);
                for (int y = 0; y < lh; y++)
                    for (int x = 0; x < lw; x++) out[y * lw + x] = texel(f.kind, base + (xs[x] | ys[y]) * f.bpp, pal);
                free(xs); free(ys);
                used = (uint32_t)lw * lh * f.bpp;
            } else {
                uint32_t pitch = epitch ? epitch : (uint32_t)lw * f.bpp;
                for (int y = 0; y < lh; y++)
                    for (int x = 0; x < lw; x++) out[y * lw + x] = texel(f.kind, base + y * pitch + x * f.bpp, pal);
                used = pitch * lh;
            }
        }
    }
    *off_out = off;
    return used;
}

static VkFormat tex_vkformat(TexFmt f) {
    int dxt = is_dxt(f.kind);
    return dxt && !has_bc ? VK_FORMAT_R8G8B8A8_UNORM : f.kind == TF_DXT1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK :
           f.kind == TF_DXT3 ? VK_FORMAT_BC2_UNORM_BLOCK : f.kind == TF_DXT5 ? VK_FORMAT_BC3_UNORM_BLOCK :
           VK_FORMAT_R8G8B8A8_UNORM;
}

/* decode into the staging ring and record the upload into the frame's upload command buffer */
static int create_texture(TexEntry *e, TexFmt f, int levels, const uint32_t *pal) {
    int w = e->w, h = e->h, dxt = is_dxt(f.kind);
    if (dxt && ((w & 3) || (h & 3))) return 0;
    if (!f.swizzled && !dxt) levels = 1;
    int nl = 0;
    VkBufferImageCopy regions[16];
    Frame *fr = &frames[fi];
    uint32_t src = e->addr;
    for (int l = 0; l < levels && l < 16; l++) {
        int lw = w >> l, lh = h >> l;
        if (lw < 1) lw = 1;
        if (lh < 1) lh = 1;
        if (dxt && l > 0 && (lw < 4 || lh < 4)) break;
        VkDeviceSize off;
        uint32_t used = stage_level(fr, f, src, lw, lh, e->pitch, pal, &off);
        if (!used) return 0;
        src += used;
        regions[nl] = (VkBufferImageCopy){off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l, 0, 1}, {0, 0, 0},
                                          {(uint32_t)lw, (uint32_t)lh, 1}};
        nl++;
    }
    VkFormat vf = tex_vkformat(f);
    if (!e->im.img && !img_create(&e->im, w, h, nl, vf, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                  VK_IMAGE_ASPECT_COLOR_BIT)) return 0;   /* an existing image is re-uploaded in place */
    barrier(fr->up, &e->im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(fr->up, fr->stage.buf, e->im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nl, regions);
    barrier(fr->up, &e->im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fr->up_used = 1;
    st_newtex++;
    return 1;
}

/* ---- HD texture packs (hdtex.c): the guest texture's level 0 as RGBA8 is matched by picture; results are kept per
 * content hash, so a texture seen again (other level, re-upload) costs nothing ---- */
/* worker thread (hdtex.c): level 0 of a guest texture -> RGBA8 (R low), plus the unswizzled indices for I8 */
static void hd_decode(const uint8_t *raw, int kind, int bpp, int w, int h, const uint32_t *pal, uint32_t *rgba, uint8_t *idx) {
    if (is_dxt(kind)) {
        uint32_t bsz = kind == TF_DXT1 ? 8 : 16, bw = (uint32_t)w / 4, blk[16];
        for (int by = 0; by < h / 4; by++)
            for (int bx = 0; bx < w / 4; bx++) {
                dxt_block(kind, raw + (by * bw + bx) * bsz, blk);
                for (int k = 0; k < 16; k++) rgba[(by * 4 + k / 4) * w + bx * 4 + k % 4] = blk[k];
            }
        return;
    }
    uint32_t *xs = malloc(w * 4), *ys = malloc(h * 4);
    if (!xs || !ys) { free(xs); free(ys); memset(rgba, 0, (size_t)w * h * 4); return; }
    swizzle_tables(w, h, xs, ys);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            if (idx) {   /* I8 with the guest palette (A8R8G8B8) */
                uint8_t v = raw[xs[x] | ys[y]];
                uint32_t c = pal[v];
                idx[y * w + x] = v;
                rgba[y * w + x] = (c >> 16 & 255) | (c & 0xFF00) | (c & 255) << 16 | (c & 0xFF000000u);
            } else rgba[y * w + x] = texel(kind, raw + (xs[x] | ys[y]) * bpp, NULL);
        }
    free(xs); free(ys);
}
typedef struct { uint64_t hash; int idx; } HdMemo;   /* idx: pack index, -1 no match; hash 0 = empty slot */
static HdMemo hd_memo[1 << 14];
#define HD_WAIT (-2)   /* hd_match: still being matched */
static int hd_match(const TexEntry *e, TexFmt f, uint64_t hsh) {
    int i8 = f.kind == TF_I8;   /* palettized: the exact PS2 hashes (hdtex_find_indexed); others: by picture */
    hdtex_kind_dxt5 = TF_DXT5;
    if (!hdtex_enabled() || (!f.swizzled && !is_dxt(f.kind)) || e->w > 4096 || e->h > 4096 ||
        (i8 ? (e->w < 4 || e->h < 4 || !e->pal_len) : (e->w < 32 || e->h < 32)))
        return -1;
    uint32_t s = (uint32_t)(hsh ^ hsh >> 29) & ((1 << 14) - 1);
    for (int p = 0; p < 16; p++) {
        HdMemo *m = &hd_memo[(s + p) & ((1 << 14) - 1)];
        if (m->hash == hsh) return m->idx;
        if (!m->hash) break;
    }
    int r = hdtex_result(hsh);   /* the match runs on hdtex.c's worker thread */
    if (r >= -1) {
        for (int p = 0; p < 16; p++) {
            HdMemo *m = &hd_memo[(s + p) & ((1 << 14) - 1)];
            if (!m->hash || p == 15) { m->hash = hsh; m->idx = r; break; }
        }
        return r;
    }
    if (r == -2) return HD_WAIT;
    /* copy level 0 (a memcpy) and let the worker decode and match it */
    int w = e->w, h = e->h;
    size_t n = is_dxt(f.kind) ? (size_t)(w / 4) * (h / 4) * (f.kind == TF_DXT1 ? 8 : 16) : (size_t)w * h * f.bpp;
    uint8_t *raw = malloc(n);
    if (!raw) return -1;
    memcpy(raw, g_mem + (e->addr & 0x03FFFFFF), n);
    uint32_t pal[256] = {0};
    if (i8) for (uint32_t k = 0; k < e->pal_len && k < 256; k++) pal[k] = RD32(e->pal_addr + k * 4);
    hdtex_submit_raw(hsh, raw, n, f.kind, f.bpp, i8, w, h, i8 ? pal : NULL, i8 ? e->pal_len : 0, hd_decode);
    return HD_WAIT;
}

/* Replaces e's image with pack texture idx (all its levels down to 4x4). 0 = not now (this frame's HD upload budget
 * is spent, or the file is unusable): the caller keeps the original texture. */
static uint32_t hd_budget_frame, hd_budget_bytes;
static uint64_t hd_vram;   /* bytes of HD images created (budget: RC_HDVRAM MB, default 2048) */
/* HD images, one per pack texture, shared by every cache entry that shows it (a texture seen again costs nothing);
 * freed after 30 s unused. Slots keep their key (no deletion), so the table only grows to the pack textures used. */
typedef struct { int key; Img im; uint32_t bytes, last; } HdImg;   /* key = pack index + 1, 0 = empty */
#define HD_CACHE (1 << 14)
static HdImg hd_imgs[HD_CACHE];
static HdImg *hd_img(int idx, int add) {
    uint32_t i = (uint32_t)idx * 2654435761u & (HD_CACHE - 1);
    for (int n = 0; n < HD_CACHE; n++, i = (i + 1) & (HD_CACHE - 1)) {
        if (hd_imgs[i].key == idx + 1) return &hd_imgs[i];
        if (!hd_imgs[i].key) {
            if (!add) return NULL;
            hd_imgs[i].key = idx + 1;
            return &hd_imgs[i];
        }
    }
    return NULL;
}
static int create_hd(TexEntry *e, int idx) {
    HdImg *hc = hd_img(idx, 1);
    if (!hc) return 0;
    if (hc->im.img) { hc->last = frame_no; e->hd = 1 + idx; return 1; }   /* already on the GPU */
    int w, h, levels;
    uint32_t fourcc;
    if (!hdtex_info(idx, &w, &h, &levels, &fourcc)) return 0;
    int kind = fourcc == 0x31545844u ? TF_DXT1 : fourcc == 0x33545844u ? TF_DXT3 : TF_DXT5;
    uint32_t bsz = kind == TF_DXT1 ? 8 : 16;
    uint64_t total = 0;
    for (int l = 0; l < levels && l < 16; l++) {
        int lw = w >> l, lh = h >> l;
        if (lw < 4 || lh < 4) break;
        total += (uint64_t)(lw / 4) * (lh / 4) * (has_bc ? bsz : 64);
    }
    static uint64_t vram_cap;
    if (!vram_cap) { const char *v = getenv("RC_HDVRAM"); vram_cap = (uint64_t)(v ? atoi(v) : 2048) << 20; }
    if (hd_vram + total > vram_cap) return 0;
    if (hd_budget_frame != frame_no) { hd_budget_frame = frame_no; hd_budget_bytes = 0; }
    if (hd_budget_bytes && hd_budget_bytes + total > (4u << 20)) return 0;   /* rest on later frames: no hitch */
    size_t len;
    uint8_t *file;
    if (!hdtex_file(idx, &file, &len)) return 0;   /* read ahead on the worker thread; ask again next frame */
    Frame *fr = &frames[fi];
    VkBufferImageCopy regions[16];
    int nl = 0;
    size_t src = 128;
    for (int l = 0; l < levels && l < 16; l++) {
        int lw = w >> l, lh = h >> l;
        if (lw < 4 || lh < 4) break;
        uint32_t bw = (uint32_t)lw / 4, bh = (uint32_t)lh / 4, sz = bw * bh * bsz;
        if (src + sz > len) break;
        if (kind == TF_DXT5 && !hdtex_exact())   /* PS2 packs keep GS alpha (0x80 = opaque): double the endpoints of each alpha block */
            for (uint32_t k = 0; k < bw * bh; k++) {
                uint8_t *b = file + src + k * 16;
                int a0 = b[0] * 2, a1 = b[1] * 2, eight = b[0] > b[1];
                if (a0 > 255) a0 = 255;
                if (a1 > 255) a1 = 255;
                if (eight && a0 <= a1) a1 = a0 - 1;   /* keep the 8-value mode (6-value mode codes 6/7 as 0/255) */
                b[0] = (uint8_t)a0; b[1] = (uint8_t)a1;
            }
        VkDeviceSize off;
        if (has_bc) {
            uint8_t *p = ring_alloc(&fr->stage, sz, 16, &off);
            if (!p) break;
            memcpy(p, file + src, sz);
        } else {
            uint32_t *out = ring_alloc(&fr->stage, (VkDeviceSize)lw * lh * 4, 16, &off), blk[16];
            if (!out) break;
            for (uint32_t by = 0; by < bh; by++)
                for (uint32_t bx = 0; bx < bw; bx++) {
                    dxt_block(kind, file + src + (by * bw + bx) * bsz, blk);
                    for (int k = 0; k < 16; k++) out[(by * 4 + k / 4) * lw + bx * 4 + k % 4] = blk[k];
                }
        }
        regions[nl] = (VkBufferImageCopy){off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l, 0, 1}, {0, 0, 0},
                                          {(uint32_t)lw, (uint32_t)lh, 1}};
        nl++;
        src += sz;
    }
    free(file);
    if (!nl) return 0;
    VkFormat vf = !has_bc ? VK_FORMAT_R8G8B8A8_UNORM : kind == TF_DXT1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK :
                  kind == TF_DXT3 ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    Img im = {0};
    if (!img_create(&im, w, h, nl, vf, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    barrier(fr->up, &im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(fr->up, fr->stage.buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nl, regions);
    barrier(fr->up, &im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fr->up_used = 1;
    hc->im = im;
    hc->bytes = (uint32_t)total;
    hc->last = frame_no;
    e->hd = 1 + idx;
    hd_vram += total;
    hd_budget_bytes += (uint32_t)total;
    static int n_hd;
    if (++n_hd % 100 == 1) LOG("[hdtex] %d HD textures loaded (%.0f MB)\n", n_hd, hd_vram / 1048576.0);
    return 1;
}
/* F10 toggles the HD pack on and off; RC_SHOTAB=1 renders the frame after each RC_SHOT frame without it */
volatile int g_hd_hidden;
static int hd_shot_ab = -1, shot_every = -1;
/* ---- button icons for other controllers (rt.h GLY_*, hle.c picks them). The game's six icon textures
 * (HUDTextures.utx Icons.AButton ..., DXT5 32 x 32 and its 16 x 16 level) are known by the CRC32 of their level 0. */
#include "glyphs.h"
static const struct { uint32_t crc; int icon; } glyph_crcs[] = {
    {0xd9c3d815, 0}, {0x0c0c1138, 0}, {0x819b1533, 1}, {0xd6eeb6c8, 1}, {0x151073c6, 2}, {0xb3065720, 2},
    {0xe2c38e51, 3}, {0x2eb1135d, 3}, {0x02d34beb, 4}, {0xaccc59b4, 4}, {0xacdfc37f, 5}, {0x6765345c, 5},
};
static uint32_t crc32_buf(const uint8_t *p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}
static int glyph_icon(TexFmt f, int w, int h, uint32_t addr) {
    if (f.kind != TF_DXT5 || w != h || (w != 32 && w != 16)) return 0;
    uint32_t crc = crc32_buf(g_mem + addr, (uint32_t)(w / 4) * (h / 4) * 16);
    for (size_t i = 0; i < sizeof glyph_crcs / sizeof glyph_crcs[0]; i++)
        if (glyph_crcs[i].crc == crc) return 1 + glyph_crcs[i].icon;
    return 0;
}
static Img glyph_imgs[GLYPH_COUNT + 1];
static VkImageView glyph_view(int g) {
    if (g <= 0 || g > GLYPH_COUNT) return 0;
    Img *im = &glyph_imgs[g];
    if (im->img) return im->view;
    Frame *fr = &frames[fi];
    VkBufferImageCopy regions[8];
    int nl = 0;
    static uint32_t lvl[GLYPH_SIZE * GLYPH_SIZE], half[GLYPH_SIZE * GLYPH_SIZE / 4];
    memcpy(lvl, glyph_rgba[g - 1], sizeof lvl);
    for (int s = GLYPH_SIZE; s >= 1 && nl < 8; s /= 2) {   /* full mip chain, box filtered */
        VkDeviceSize off;
        uint32_t *p = ring_alloc(&fr->stage, (VkDeviceSize)s * s * 4, 16, &off);
        if (!p) return 0;
        memcpy(p, lvl, (size_t)s * s * 4);
        regions[nl] = (VkBufferImageCopy){off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)nl, 0, 1}, {0, 0, 0},
                                          {(uint32_t)s, (uint32_t)s, 1}};
        nl++;
        int t = s / 2;
        for (int y = 0; y < t; y++)
            for (int x = 0; x < t; x++) {
                uint32_t a = lvl[2 * y * s + 2 * x], b = lvl[2 * y * s + 2 * x + 1], c = lvl[(2 * y + 1) * s + 2 * x],
                         d = lvl[(2 * y + 1) * s + 2 * x + 1], o = 0;
                for (int ch = 0; ch < 32; ch += 8)
                    o |= (((a >> ch & 255) + (b >> ch & 255) + (c >> ch & 255) + (d >> ch & 255) + 2) / 4) << ch;
                half[y * t + x] = o;
            }
        memcpy(lvl, half, (size_t)t * t * 4);
    }
    if (!img_create(im, GLYPH_SIZE, GLYPH_SIZE, (uint32_t)nl, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    barrier(fr->up, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(fr->up, fr->stage.buf, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)nl, regions);
    barrier(fr->up, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fr->up_used = 1;
    return im->view;
}

static VkImageView tex_view(TexEntry *e) {
    if (e->glyph && g_glyph[e->glyph - 1]) {
        VkImageView gv = glyph_view(g_glyph[e->glyph - 1]);
        if (gv) return gv;
    }
    if (hd_shot_ab < 0) { const char *a = getenv("RC_SHOTAB"); hd_shot_ab = a && *a == '1'; }
    /* frame_no counts flips: while frame N+1 is drawn, frame_no is still N */
    int off = g_hd_hidden || (hd_shot_ab && shot_every > 0 && frame_no % (uint32_t)shot_every == 0);
    if (e->hd > 0 && !off) {
        HdImg *hc = hd_img(e->hd - 1, 0);
        if (hc && hc->im.img) { hc->last = frame_no; return hc->im.view; }
        e->hd = -e->hd;   /* freed while unused: loaded again on a later frame */
    }
    return e->im.view;
}

/* stage i -> image view (or 0); *rect = linear texture (unnormalized coordinates) */
static ZSurface *find_zs(uint32_t addr) {
    ZSurface *z = NULL;
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < n_zss_[k]; i++) if (zss_[k][i].addr == addr && zss_[k][i].depth.img && (!z || zss_[k][i].serial > z->serial)) z = &zss_[k][i];
    return z;
}

/* ---- cube maps (texture format bit 2): 6 faces, each a swizzled (or DXT) mip chain; faces 128-byte aligned (as
 * xemu). Order +X -X +Y -Y +Z -Z = Vulkan's layer order. The characters' lighting (normalization / environment cubes
 * in the register combiners) read black without them. ---- */
static Img white_cube;
#define CUBE_CACHE 64
static struct { Img im; uint32_t addr, fmt, last_frame, hashed_frame; uint64_t hash; } cubes[CUBE_CACHE];

static int img_create_cube(Img *im, uint32_t w, uint32_t levels, VkFormat fmt) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = (VkExtent3D){w, w, 1};
    ci.mipLevels = levels; ci.arrayLayers = 6; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKC(vkCreateImage(dev, &ci, 0, &im->img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, im->img, &mr);
    if (!img_alloc(mr, &im->mem)) { vkDestroyImage(dev, im->img, 0); im->img = 0; return 0; }
    VKC(vkBindImageMemory(dev, im->img, im->mem.mem, im->mem.off));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, 0, 0, im->img, VK_IMAGE_VIEW_TYPE_CUBE, fmt,
                                {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 6}};
    VKC(vkCreateImageView(dev, &vi, 0, &im->view));
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 1;
}

static VkImageView get_cube(int i) {
    uint32_t fmtw = KREG(K_TEX_FORMAT(i));
    uint32_t dma = KREG((fmtw & 3) == 2 ? K_DMA_B : K_DMA_A);
    uint32_t addr = (nv2a_dma_base(dma) + KREG(K_TEX_OFFSET(i))) & 0x03FFFFFF;
    TexFmt f = tex_format((fmtw >> 8) & 0xFF);
    int dxt = is_dxt(f.kind);
    if (f.kind == TF_NONE || f.kind == TF_DEPTH || f.kind == TF_I8 || (!f.swizzled && !dxt)) {
        static int warned;
        if (!warned++) LOG("[gpu] cube map format %08X not supported\n", fmtw);
        return 0;
    }
    int w = 1 << ((fmtw >> 20) & 15), levels = (fmtw >> 16) & 15;
    if (levels < 1) levels = 1;
    if (w > 2048) return 0;
    int nlev = 0;   /* levels uploaded: DXT stops below 4x4 */
    for (int l = 0; l < levels && l < 16; l++) { if (dxt && l > 0 && (w >> l) < 4) break; nlev++; }
    uint32_t face = (tex_bytes(f, w, w, levels, 0) + 127) & ~127u;
    for (int k = 0; k < CUBE_CACHE; k++)   /* already hashed this frame: memory changes are seen next frame */
        if (cubes[k].im.img && cubes[k].addr == addr && cubes[k].fmt == fmtw && cubes[k].hashed_frame == frame_no)
            return cubes[k].im.view;
    uint64_t hsh = hash_mem(addr, face * 6, 0xCBF29CE484222325ull);
    int slot = -1, lru = 0;
    for (int k = 0; k < CUBE_CACHE; k++) {
        if (cubes[k].im.img && cubes[k].addr == addr && cubes[k].fmt == fmtw && cubes[k].hash == hsh) {
            cubes[k].last_frame = cubes[k].hashed_frame = frame_no;
            return cubes[k].im.view;
        }
        if (!cubes[k].im.img) { if (slot < 0) slot = k; }
        else if (cubes[k].last_frame < cubes[lru].last_frame || !cubes[lru].im.img) lru = k;
    }
    if (slot < 0) slot = lru;
    if (cubes[slot].im.img && cubes[slot].last_frame == frame_no) return 0;   /* all in use this frame */
    img_destroy_later(&cubes[slot].im);
    Frame *fr = &frames[fi];
    VkBufferImageCopy regions[6 * 16];
    int nr = 0;
    for (int fc = 0; fc < 6; fc++) {
        uint32_t src = addr + face * (uint32_t)fc;
        for (int l = 0; l < nlev; l++) {
            int lw = w >> l;
            if (lw < 1) lw = 1;
            VkDeviceSize off;
            uint32_t used = stage_level(fr, f, src, lw, lw, 0, NULL, &off);
            if (!used) return 0;
            src += used;
            regions[nr++] = (VkBufferImageCopy){off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l, (uint32_t)fc, 1},
                                                {0, 0, 0}, {(uint32_t)lw, (uint32_t)lw, 1}};
        }
    }
    if (!img_create_cube(&cubes[slot].im, (uint32_t)w, (uint32_t)nlev, tex_vkformat(f))) return 0;
    Img *im = &cubes[slot].im;
    barrier(fr->up, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(fr->up, fr->stage.buf, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)nr, regions);
    barrier(fr->up, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fr->up_used = 1;
    st_newtex++;
    cubes[slot].addr = addr; cubes[slot].fmt = fmtw; cubes[slot].hash = hsh; cubes[slot].last_frame = cubes[slot].hashed_frame = frame_no;
    {
        static int n;
        if (n++ < 8) LOG("[gpu] cube map %08X fmt %08X %dx%d levels %d\n", addr, fmtw, w, w, nlev);
    }
    return im->view;
}

/* HD movie (hdmovie.c): the upscaled picture for the movie surface at addr, in that layout; NULL = show the game's own */
static Img mv_img;
static uint32_t mv_w, mv_h;
static Img *hd_movie(VkCommandBuffer cb, uint32_t addr, VkImageLayout layout, const NvOverlay *o, uint32_t tw, uint32_t th, uint32_t pitch) {
    static uint32_t held;   /* the picture mv_img holds */
    uint32_t w, h, index;
    const uint8_t *px = hdmovie_frame(addr, &w, &h, &index);
    if (!px) return NULL;
    if (!o) { static uint32_t said = ~0u; if (said != index >> 20) { said = index >> 20; LOG("[hdmovie] shown as a texture\n"); } }
    if (mv_w != w || mv_h != h || !mv_img.img) {
        if (mv_img.img) img_destroy_later(&mv_img);
        memset(&mv_img, 0, sizeof mv_img);
        mv_w = mv_h = 0;
        if (!img_create(&mv_img, w, h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
            return NULL;
        mv_w = w; mv_h = h;
        held = ~index;
    }
    if (held != index) {
        Frame *f = &frames[fi];
        VkDeviceSize off;
        uint8_t *p = ring_alloc(&f->stage, (VkDeviceSize)w * h * 4, 16, &off);
        if (!p) return NULL;
        memcpy(p, px, (size_t)w * h * 4);
        if (o) hdmovie_check(px, w, h, index, g_mem + o->addr, o->w, o->h, o->pitch, 2);
        else hdmovie_check(px, w, h, index, g_mem + addr, tw, th, pitch, 4);
        barrier(cb, &mv_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy rg = {off, w, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
        vkCmdCopyBufferToImage(cb, f->stage.buf, mv_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        held = index;
    }
    barrier(cb, &mv_img, VK_IMAGE_ASPECT_COLOR_BIT, layout);
    return &mv_img;
}

/* stage i -> image view (or 0); *rect = linear texture (unnormalized coordinates); *zmax > 0: depth texture */
static VkImageView get_texture(int i, int *rect, int *tw, int *th, float *zmax) {
    uint32_t fmtw = KREG(K_TEX_FORMAT(i));
    uint32_t dma = KREG((fmtw & 3) == 2 ? K_DMA_B : K_DMA_A);
    uint32_t addr = (nv2a_dma_base(dma) + KREG(K_TEX_OFFSET(i))) & 0x03FFFFFF;
    uint32_t color = (fmtw >> 8) & 0xFF;
    TexFmt f = tex_format(color);
    *rect = 0;
    if (fmtw & 4) {   /* a cube map in a 2D stage: the +X face, which comes first in memory (was: not drawn, white) */
        static int warned;
        if (!warned++) LOG("[gpu] cube map %08X in a 2D stage: face +X\n", fmtw);
    }
    if (f.kind == TF_NONE) {
        static uint32_t warned[8]; static int nw;
        int seen = 0;
        for (int k = 0; k < nw; k++) seen |= warned[k] == color;
        if (!seen && nw < 8) { warned[nw++] = color; LOG("[gpu] unsupported texture format %02X\n", color); }
        return 0;
    }
    int w, h, levels;
    uint32_t pitch = 0;
    if (f.swizzled || (is_dxt(f.kind))) {
        w = 1 << ((fmtw >> 20) & 15); h = 1 << ((fmtw >> 24) & 15);
        levels = (fmtw >> 16) & 15;
        if (levels < 1) levels = 1;
    } else {
        uint32_t r = KREG(K_TEX_RECT(i));
        w = r >> 16; h = r & 0xFFFF; levels = 1;
        pitch = KREG(K_TEX_CONTROL1(i)) >> 16;
        *rect = 1;
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return 0;
    *tw = w; *th = h;
    if (w == h && w >= 256 && f.bpp == 4 && pitch) {   /* the menu's background movie */
        Frame *fr = &frames[fi];
        Img *mv = hd_movie(fr->up, addr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, NULL, (uint32_t)w, (uint32_t)h, pitch);
        if (mv) { fr->up_used = 1; return mv->view; }
    }
    if (f.kind == TF_DEPTH) {   /* shadow map: sample the host depth surface at this address */
        ZSurface *z = find_zs(addr);
        {
            static uint32_t seen[8]; static int ns;
            int k = 0;
            while (k < ns && seen[k] != addr) k++;
            if (k == ns && ns < 8) { seen[ns++] = addr; LOG("[gpu] depth texture %08X -> %s\n", addr, z ? "host depth surface" : "none"); }
        }
        if (!z || z == cur_zs) {
            static int warned;
            if (!warned++) LOG("[gpu] depth texture %08X has no host depth surface (or is bound)\n", addr);
            return 0;
        }
        end_rendering();
        barrier(CMD(), &z->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        *zmax = f.bpp == 2 ? 65535.0f : 16777215.0f;
        return z->dview;
    }
    /* render-to-texture: sample the host surface (not while it is the bound target) */
    Surface *s = find_rt(addr);
    if (s && s != cur_rt && !is_front_buffer(addr) && rt_overwritten(s)) {
        static int said;
        if (said++ < 20) LOG("[gpu] render target %08X %dx%d overwritten by the game: dropped\n", addr, s->aw, s->ah);
        s->addr = 0xFFFFFFFFu; s->last_frame = 0;   /* found by no address; its slot is the next one reused */
        s = NULL;
    }
    if (s) {
        if (s == cur_rt) return 0;
        if (*rect) { *tw = s->aw; *th = s->ah; }   /* texel coordinates over the whole (possibly larger) allocation */
        end_rendering();
        barrier(CMD(), &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return s->color.view;
    }
    uint32_t pal_addr = 0, pal_len = 0, palette[256];
    if (f.kind == TF_I8) {
        uint32_t pw = KREG(K_TEX_PALETTE(i));
        pal_len = 256u >> ((pw >> 2) & 3);
        pal_addr = (nv2a_dma_base(KREG((pw & 1) ? K_DMA_B : K_DMA_A)) + (pw & ~0x3Fu)) & 0x03FFFFFF;
    }
    /* a texture unchanged for 8 frames is hashed once per frame, not at every draw (Vancouver: thousands of draws);
     * changed memory is then seen one frame later at most */
    static struct { uint32_t addr, fmt, pitch, pal_addr, pal_len, frame; int w, h; TexEntry *e; uint64_t hash; } quick[4096], *qk;
    qk = &quick[((addr >> 7) * 0x9E3779B1u ^ fmtw * 0x85EBCA77u) >> 20];
    static int noquick = -1;   /* RC_TEXHASH=1: hash at every draw (debug) */
    if (noquick < 0) noquick = getenv("RC_TEXHASH") != NULL;
    if (qk->frame == frame_no && qk->e && qk->addr == addr && qk->fmt == fmtw && qk->pitch == pitch && qk->w == w && qk->h == h &&
        qk->pal_addr == pal_addr && qk->pal_len == pal_len && !noquick && !opt_off()) {
        TexEntry *e = qk->e;
        if (e->im.img && e->hash == qk->hash && e->addr == addr && e->fmt == fmtw && frame_no - e->born >= 8 && e->hd >= 0) {
            e->last_frame = frame_no;
            return tex_view(e);
        }
    }
    uint32_t nbytes = tex_bytes(f, w, h, levels, pitch);
    uint64_t hsh = hash_mem(addr, nbytes, 0xCBF29CE484222325ull);
    if (pal_len) hsh = hash_mem(pal_addr, pal_len * 4, hsh);
    uint32_t slot = (uint32_t)((hsh ^ addr * 0x9E3779B1u ^ fmtw) % TEX_CACHE);
    for (int probe = 0; probe < 8; probe++) {
        TexEntry *e = &tcache[(slot + probe) % TEX_CACHE];
        if (e->im.img && e->hash == hsh && e->addr == addr && e->fmt == fmtw && e->pitch == pitch && e->w == w &&
            e->h == h && e->pal_addr == pal_addr && e->pal_len == pal_len) {
            e->last_frame = frame_no;
            if (e->hd == INT_MIN) {   /* still being matched */
                int r = hd_match(e, f, hsh);
                e->hd = r >= 0 ? -(1 + r) : r == HD_WAIT ? INT_MIN : 0;
            }
            if (e->hd < 0 && e->hd != INT_MIN) create_hd(e, -e->hd - 1);   /* file read / upload budget */
            qk->addr = addr; qk->fmt = fmtw; qk->pitch = pitch; qk->pal_addr = pal_addr; qk->pal_len = pal_len;
            qk->frame = frame_no; qk->w = w; qk->h = h; qk->e = e; qk->hash = hsh;
            return tex_view(e);
        }
    }
    /* same texture slot rewritten (movie frames, render-to-memory): re-upload into the previous image, unless that
     * image was already sampled this frame (the upload command buffer runs before this frame's draws) */
    uint32_t aslot = ((addr * 0x9E3779B1u) ^ (fmtw * 0x85EBCA77u)) >> 20 & (ADDR_SLOTS - 1);
    TexEntry *old_e = addr_slot[aslot];
    if (old_e && old_e->im.img && old_e->addr == addr && old_e->fmt == fmtw && old_e->pitch == pitch && old_e->w == w &&
        old_e->h == h && old_e->pal_addr == pal_addr && old_e->pal_len == pal_len && old_e->last_frame != frame_no &&
        old_e->levels == levels && !old_e->hd) {   /* an HD image has another size: take the new-entry path */
        if (pal_len)
            for (uint32_t k = 0; k < 256; k++) {
                uint32_t c = k < pal_len ? RD32(pal_addr + k * 4) : 0;
                palette[k] = ((c >> 16) & 0xFF) | (c & 0xFF00) | ((c & 0xFF) << 16) | (c & 0xFF000000u);
            }
        old_e->hash = hsh; old_e->last_frame = old_e->born = frame_no;
        if (!create_texture(old_e, f, levels, palette)) return 0;
        old_e->glyph = glyph_icon(f, w, h, addr);
        return old_e->im.view;
    }
    TexEntry *v = &tcache[slot];
    for (int probe = 0; probe < 8; probe++) {
        TexEntry *e = &tcache[(slot + probe) % TEX_CACHE];
        if (!e->im.img) { v = e; break; }
        if (e->last_frame < v->last_frame) v = e;
    }
    img_destroy_later(&v->im);
    v->hd = 0;
    {   /* RC_TEXDUMP=<format word, hex>: write each new texture of that format to out/tex_<addr>_<fmt>.bin (raw guest
         * bytes, all levels; debug) */
        static int td = -1;
        static uint32_t td_fmt;
        if (td < 0) { const char *e = getenv("RC_TEXDUMP"); td = e != NULL; if (e) td_fmt = (uint32_t)strtoul(e, NULL, 16); }
        if (td && (td_fmt <= 0xFFFFu ? (fmtw & 0xFFFFu) == td_fmt : fmtw == td_fmt)) {   /* <= 4 digits: low bits */
            char fn[64];
            snprintf(fn, sizeof fn, "out/tex_%08X_%08X.bin", addr, fmtw);
            FILE *fo = fopen(fn, "wb");
            if (fo) { fwrite(g_mem + addr, 1, nbytes, fo); fclose(fo); }
        }
    }
    if (pal_len)
        for (uint32_t k = 0; k < 256; k++) {
            uint32_t c = k < pal_len ? RD32(pal_addr + k * 4) : 0;   /* A8R8G8B8 */
            palette[k] = ((c >> 16) & 0xFF) | (c & 0xFF00) | ((c & 0xFF) << 16) | (c & 0xFF000000u);
        }
    v->addr = addr; v->fmt = fmtw; v->pitch = pitch; v->w = w; v->h = h; v->pal_addr = pal_addr; v->pal_len = pal_len;
    v->hash = hsh; v->last_frame = v->born = frame_no; v->levels = levels;
    v->hd = 0;
    if (!create_texture(v, f, levels, palette)) return 0;
    v->glyph = glyph_icon(f, w, h, addr);
    addr_slot[aslot] = v;
    int hdi = hd_match(v, f, hsh);   /* HD pack (RC_HDTEX): replaces the image now, or on a later frame */
    if (hdi == HD_WAIT) v->hd = INT_MIN;
    else if (hdi >= 0 && !create_hd(v, hdi)) v->hd = -(1 + hdi);
    return tex_view(v);
}

/* ---- samplers ---- */
static void picture_read(void);
static float up_ratio;   /* RC_UPSCALE: lines shown / lines drawn, 0 = off (picture_read) */
static int up_bias;      /* 1 to 3: the ratio's mip bias */
typedef struct { uint32_t address, filter, border; VkSampler s; } SamplerEntry;
static SamplerEntry samplers[512]; static int n_samplers;
static VkSampler blit_sampler, depth_sampler;

static VkSamplerAddressMode addr_mode(uint32_t m) {
    switch (m) {
    case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

static VkSampler get_sampler(int i, int rect) {
    uint32_t a = KREG(K_TEX_ADDRESS(i)), f = (KREG(K_TEX_FILTER(i)) & 0x0FFF0000u) | (uint32_t)g_aniso << 8 | (uint32_t)up_bias << 1 | (uint32_t)rect, b = KREG(K_TEX_BORDER(i));
    for (int k = 0; k < n_samplers; k++)
        if (samplers[k].address == a && samplers[k].filter == f && samplers[k].border == b) return samplers[k].s;
    uint32_t mn = (f >> 16) & 0xFF, mg = (f >> 24) & 0xF;
    int min_lin = mn == 2 || mn == 4 || mn == 6 || mn == 7, mag_lin = mg != 1, mip_lin = mn == 5 || mn == 6, mips = mn >= 3 && mn <= 6;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = mag_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = min_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = mip_lin ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = addr_mode(a & 0xF); ci.addressModeV = addr_mode((a >> 8) & 0xF); ci.addressModeW = addr_mode((a >> 16) & 0xF);
    ci.maxLod = mips && !rect ? 16.0f : 0.0f;
    static const float bias[4] = {0, -0.585f, -0.766f, -1.0f};   /* upscaling: the mip level of the size shown, -log2(ratio) */
    if (mips && !rect) ci.mipLodBias = bias[up_bias];
    if (g_aniso > 0 && mips && min_lin && !rect) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = g_aniso < pprops.limits.maxSamplerAnisotropy ? g_aniso : pprops.limits.maxSamplerAnisotropy;
    }
    ci.borderColor = (b >> 24) < 0x80 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK :
                     (b & 0xFFFFFF) > 0x808080 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    VkSampler s = 0;
    vkCreateSampler(dev, &ci, 0, &s);
    if (n_samplers < 512) { samplers[n_samplers].address = a; samplers[n_samplers].filter = f; samplers[n_samplers].border = b; samplers[n_samplers++].s = s; }
    return s;
}

/* ================================================================ pipelines */

typedef struct {
    uint32_t blend_en, sf, df, eq, cmask, topo, has_z, zclamp, spec, samples, fx;   /* spec: index + 1 in fspecs, 0 = the interpreter; fx: nv2a.frag FX */
} PipeKey;
enum { FX_HUD_SOLID = 16, FX_HUD_OVER = 32, FX_HUD_ADD = 64, FX_HUD = 112 };   /* PipeKey.fx: a HUD draw, frame generation */
typedef struct { PipeKey key; VkPipeline p; } PipeEntry;
static PipeEntry pipes[1024]; static int n_pipes;
/* One combiner setup baked into pipelines (nv2a.frag SPEC): control, final cw0/1, texture modes, alpha test, 4 stages. */
typedef struct { uint32_t w[24]; } FSpec;
static FSpec fspecs[256]; static int n_fspecs;
static VkPipelineCache pipe_cache;

static VkBlendFactor blend_factor(uint32_t v, int alpha) {
    switch (v) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return alpha ? VK_BLEND_FACTOR_CONSTANT_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp blend_op(uint32_t v) {
    switch (v) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp cmp_op(uint32_t v) { return (VkCompareOp)((v - 0x200) & 7); }

static VkStencilOp stencil_op(uint32_t v) {
    switch (v) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

/* ZMIN_MAX_CONTROL (0x1D78): bits 7:4 = 1 clamp, 0 cull what is outside the near and far planes. As xemu. THUG
 * clamps blended meshes only. RC_ZCLAMP=1: always clamp, 2: in odd frames (debug). */
static uint32_t depth_clamp(void) {
    static int zc = -1;
    if (zc < 0) { const char *e = getenv("RC_ZCLAMP"); zc = e ? atoi(e) : 0; }
    return (KREG(0x1D78) & 0xF0) != 0 || zc == 1 || (zc == 2 && (frame_no & 1));
}

static VkPipeline make_pipeline(const PipeKey *k) {
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_mod, "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs_mod, "main"}};
    uint32_t sdata[26] = {0};
    VkSpecializationMapEntry sme[26];
    VkSpecializationInfo si = {25, sme, sizeof sdata, sdata}, sv = {1, &sme[25], sizeof sdata, sdata};
    for (uint32_t i = 0; i < 26; i++) sme[i] = (VkSpecializationMapEntry){i < 9 ? i : i + 1, i * 4, 4};
    if (k->spec) {
        sdata[0] = 1;
        memcpy(sdata + 1, fspecs[k->spec - 1].w, sizeof fspecs[0].w);
        st[1].pSpecializationInfo = &si;
    }
    if (k->fx) {
        sdata[25] = k->fx;
        if (k->spec) si.mapEntryCount = 26; else st[1].pSpecializationInfo = &sv;
        st[0].pSpecializationInfo = &sv;
    }
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = k->topo == KTOPO_TRIS ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST :
                  k->topo == KTOPO_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, 0, 0, 1, 0, 1, 0};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; rs.depthClampEnable = has_depth_clamp && k->zclamp;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = (VkSampleCountFlagBits)k->samples;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {0};
    ba.blendEnable = k->blend_en;
    ba.srcColorBlendFactor = blend_factor(k->sf, 0); ba.dstColorBlendFactor = blend_factor(k->df, 0);
    ba.srcAlphaBlendFactor = blend_factor(k->sf, 1); ba.dstAlphaBlendFactor = blend_factor(k->df, 1);
    ba.colorBlendOp = ba.alphaBlendOp = blend_op(k->eq);
    uint32_t hud = k->fx & FX_HUD;   /* alpha: how much of the scene the HUD covers (fx_fg.h) */
    if (hud) {
        ba.srcAlphaBlendFactor = hud == FX_HUD_ADD ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
        ba.dstAlphaBlendFactor = hud == FX_HUD_ADD ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    uint32_t m = k->cmask | (hud ? 0x01000000 : 0);   /* NV097 color mask: A 0x01000000, R 0x00010000, G 0x00000100, B 0x00000001 */
    ba.colorWriteMask = ((m >> 16) & 1 ? VK_COLOR_COMPONENT_R_BIT : 0) | ((m >> 8) & 1 ? VK_COLOR_COMPONENT_G_BIT : 0) |
                        (m & 1 ? VK_COLOR_COMPONENT_B_BIT : 0) | ((m >> 24) & 1 ? VK_COLOR_COMPONENT_A_BIT : 0);
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
                            VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
                            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                            VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                            VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, 0, 0,
                                           sizeof dyn / sizeof dyn[0], dyn};
    VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = 1; pr.pColorAttachmentFormats = &cf;
    pr.depthAttachmentFormat = k->has_z ? depth_fmt : VK_FORMAT_UNDEFINED;
    pr.stencilAttachmentFormat = k->has_z ? depth_fmt : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
    ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy; ci.layout = plal;
    VkPipeline p = 0;
    if (vkCreateGraphicsPipelines(dev, pipe_cache, 1, &ci, 0, &p) != VK_SUCCESS) { LOG("[gpu] pipeline creation failed\n"); return 0; }
    return p;
}

/* Baked pipelines are compiled on a worker thread; the interpreter draws until they are ready. The driver's cache is kept in
 * out/pipelines.cache, so that later starts have them at once. */
static volatile int spec_work, spec_started;
static const char *const pipe_cache_file = "out/pipelines.cache";
static void pipe_cache_open(void) {
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    void *data = NULL;
    FILE *f = fopen(pipe_cache_file, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && n < (64 << 20) && (data = malloc((size_t)n)) && fread(data, 1, (size_t)n, f) == (size_t)n) {
            ci.pInitialData = data; ci.initialDataSize = (size_t)n;   /* the driver checks that it is its own */
        }
        fclose(f);
    }
    if (vkCreatePipelineCache(dev, &ci, 0, &pipe_cache) != VK_SUCCESS) {
        ci.initialDataSize = 0; ci.pInitialData = NULL;
        if (vkCreatePipelineCache(dev, &ci, 0, &pipe_cache) != VK_SUCCESS) pipe_cache = 0;
    }
    free(data);
}
static void pipe_cache_save(void) {
    size_t n = 0;
    if (!pipe_cache || vkGetPipelineCacheData(dev, pipe_cache, &n, NULL) != VK_SUCCESS || !n) return;
    void *data = malloc(n);
    if (data && vkGetPipelineCacheData(dev, pipe_cache, &n, data) == VK_SUCCESS) {
        FILE *f = fopen("out/pipelines.tmp", "wb");
        if (f) {
            size_t w = fwrite(data, 1, n, f);
            fclose(f);
            if (w == n) { remove(pipe_cache_file); rename("out/pipelines.tmp", pipe_cache_file); }
        }
    }
    free(data);
}
static DWORD WINAPI spec_thread(void *arg) {
    (void)arg;
    int done = 0, dirty = 0;
    for (;;) {
        int n = __atomic_load_n(&spec_work, __ATOMIC_ACQUIRE);
        if (done == n) {
            if (dirty) { pipe_cache_save(); dirty = 0; }
            Sleep(20);
            continue;
        }
        if (pipes[done].key.spec || pipes[done].key.fx) {
            uint64_t t = sched_now_100ns();
            VkPipeline p = make_pipeline(&pipes[done].key);
            __atomic_store_n(&pipes[done].p, p, __ATOMIC_RELEASE);
            dirty = 1;
            LOG("[gpu] baked pipeline %d: %.1f ms\n", done, (double)(sched_now_100ns() - t) / 1e4);
        }
        done++;
    }
    return 0;
}

static VkPipeline get_pipeline(const PipeKey *k) {
    int i, later = k->spec || k->fx;   /* built on the thread; until then the plain shader draws */
    static int last;   /* most draws repeat the last key */
    if (last < n_pipes && !memcmp(&pipes[last].key, k, sizeof *k)) i = last;
    else for (i = 0; i < n_pipes; i++) if (!memcmp(&pipes[i].key, k, sizeof *k)) break;
    if (i < n_pipes) {
        VkPipeline p = __atomic_load_n(&pipes[i].p, __ATOMIC_ACQUIRE);
        if (p) { last = i; return p; }
    } else if (n_pipes < 1024) {
        pipes[n_pipes].key = *k;
        pipes[n_pipes].p = later ? 0 : make_pipeline(k);
        n_pipes++;
        __atomic_store_n(&spec_work, n_pipes, __ATOMIC_RELEASE);
        if (!later) return pipes[n_pipes - 1].p;
        if (!spec_started) { spec_started = 1; CreateThread(NULL, 8 << 20, spec_thread, NULL, 0, NULL); }
    } else if (!later) return 0;
    if (!later) return 0;
    PipeKey g = *k;   /* not compiled yet */
    if (g.fx) g.fx = 0; else g.spec = 0;
    return get_pipeline(&g);
}

/* the baked setup of this draw's combiners (0: none, interpret) */
static uint32_t fspec_index(const uint32_t comb[9][4], const uint32_t *tmode, uint32_t af) {
    static int on = -1;   /* RC_SPEC=0: always interpret, 2: interpret in odd frames (debug) */
    if (on < 0) { const char *e = getenv("RC_SPEC"); on = e ? atoi(e) : 1; }
    if (!on || (on == 2 && (frame_no & 1)) || (comb[0][0] & 0xFF) > 4) return 0;
    FSpec s = {{comb[0][0], comb[0][1], comb[0][2], tmode[0], tmode[1], tmode[2], tmode[3], af}};
    uint32_t n = comb[0][0] & 0xFF;
    for (uint32_t i = 0; i < n; i++) memcpy(&s.w[8 + i * 4], comb[1 + i], 16);
    static int last;
    if (last < n_fspecs && !memcmp(&fspecs[last], &s, sizeof s)) return (uint32_t)last + 1;
    for (int i = 0; i < n_fspecs; i++) if (!memcmp(&fspecs[i], &s, sizeof s)) { last = i; return (uint32_t)i + 1; }
    if (n_fspecs == 256) return 0;
    fspecs[n_fspecs] = s;
    return (uint32_t)++n_fspecs;
}

/* ================================================================ init / frames */

typedef struct {
    float comp[4][4];
    float texm[16][4];
    float vpo[4], surf[4], zr[4];
    uint32_t mode[4];
    uint32_t comb[9][4];
    float cfac[16][4];
    float fogc[4], alpha[4];
    float tsz[4][4];
    uint32_t tmode[4];
    float sfac[2][4];            /* final combiner c0, c1 (SET_SPECULAR_FOG_FACTOR) */
    float fogp[4];               /* fog params 0, 1; function (0 off, 1 linear, 2 exp, 3 exp2); abs */
    float bump[4][4];            /* per stage: bump environment matrix registers m00 m01 m11 m10 (BUMPENVMAP stages) */
    float bumpl[4][4];           /* per stage: luminance scale, offset; du/dv encoding of the previous stage (1 5-bit,
                                  * 2 8-bit); 1 = linear (rect) texture */
    uint32_t vmap[4];            /* per vertex attribute a byte: its place in the vertex, 0xFF = constant */
    float mv[4][4], imv[4][4];   /* fixed function: model-view 0 and its inverse (texgen) */
    uint32_t tgen[4];            /* texgen per stage, 8 bits per s/t/r/q: 0 off, 4 normal map, 5 reflection map */
    uint32_t lctl[4];            /* fixed-function lighting: on, color material, light types, normalize */
    float tplane[16][4];         /* texgen planes, [stage * 4 + s/t/r/q] (eye / object linear); before pparm, as nv2a.vert */
    float pparm[2][4];           /* fixed-function point attenuation (SET_POINT_PARAMS) when enabled, else all 0 */
    float fogpl[4];              /* fixed function: fog plane (SET_FOG_PLANE 0x9D0), eye space */
    uint32_t fogm[4];            /* fixed function: x = fog gen mode (0 specular alpha, 1 radial, 2 planar, 3 abs planar,
                                  * 6 fog coordinate) */
    float fxk[4];                /* nv2a.frag FX: direction to the key light, strength of the hero light */
    float lamb[4], lemi[4];      /* from here to prog only for lit draws: the others upload DRAW_UNLIT bytes */
    float lgt[32][4];            /* per light: ambient; diffuse, range; direction or position; attenuation */
    float lspot[16][4];          /* per light: spot falloff L, M, N; spot direction xyz, w */
    uint32_t prog[136][4];       /* from here on only for vertex-program draws: the others upload DRAW_HEAD bytes */
    float cst[192][4];
} DrawUBO;
#define DRAW_HEAD offsetof(DrawUBO, prog)
#define DRAW_UNLIT offsetof(DrawUBO, lamb)

#define VTX_RING (256ull << 20)
static uint32_t pool_serial;     /* descriptor pool resets */
#define VTX_PAD (1ull << 20)     /* fixed vertex range of the shared descriptor sets */
#define IDX_RING (16ull << 20)
#define UBO_RING (64ull << 20)
#define STAGE_RING (64ull << 20)

static double st_wait[3];   /* ms: GPU fence, image acquire, present ("[gpu] busy" line) */
static void frame_begin(void) {
    Frame *f = &frames[fi];
    uint64_t t0 = sched_now_100ns();
    vkWaitForFences(dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
    st_wait[0] += (double)(sched_now_100ns() - t0) / 1e4;
    vkResetFences(dev, 1, &f->fence);
    for (int i = 0; i < f->ngarbage; i++) {
        vkDestroyImageView(dev, f->gview[i], 0); vkDestroyImage(dev, f->gimg[i], 0); img_free(gallocs[fi][i]);
    }
    f->ngarbage = 0;
    vkResetCommandPool(dev, f->pool, 0);
    vkResetDescriptorPool(dev, f->dpool, 0);
    pool_serial++;
    f->vtx.pos = f->idx.pos = f->ubo.pos = f->stage.pos = 0;
    f->up_used = 0;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(f->cmd, &bi);
    vkBeginCommandBuffer(f->up, &bi);
}

static int vk_init(void) {
#ifdef _WIN32
    if (volkInitialize() != VK_SUCCESS) { LOG("[gpu] no Vulkan loader (vulkan-1.dll): install a GPU driver with Vulkan\n"); return 0; }
    const char *exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    uint32_t n_exts = 2;
#else
    if (volkInitialize() != VK_SUCCESS) { LOG("[gpu] no Vulkan loader (libvulkan.so.1): install your GPU's Vulkan driver\n"); return 0; }
    Uint32 n_exts = 0;
    const char *const *exts = SDL_Vulkan_GetInstanceExtensions(&n_exts);
    if (!exts) { LOG("[gpu] SDL_Vulkan_GetInstanceExtensions: %s\n", SDL_GetError()); return 0; }
#endif
    const char *iexts[16];
    for (uint32_t i = 0; i < n_exts && i < 15; i++) iexts[i] = exts[i];
    if (n_exts > 15) n_exts = 15;
    {
        uint32_t ne = 0;
        vkEnumerateInstanceExtensionProperties(NULL, &ne, NULL);
        VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
        if (ep && vkEnumerateInstanceExtensionProperties(NULL, &ne, ep) >= 0)
            for (uint32_t i = 0; i < ne && !has_colorspace; i++)
                if (!strcmp(ep[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) has_colorspace = 1;
        free(ep);
        if (has_colorspace) iexts[n_exts++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
    }
#ifdef _WIN32
    {   /* NVIDIA's files are there (the launcher fetched them for DLSS or Reflex): some calls go through NVIDIA's library */
        const char *off = getenv("RC_SL"), *fg = getenv("RC_FG");
        if (!(off && *off == '0') && sl_load(fg && *fg == '4')) vkCreateInstance = (PFN_vkCreateInstance)sl_vk_proc(NULL, NULL, "vkCreateInstance");
    }
#endif
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "Project Delta", 1, "delta", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, n_exts, iexts};
    const char *layer = "VK_LAYER_KHRONOS_validation";
    if (getenv("RC_VKDEBUG")) { ici.enabledLayerCount = 1; ici.ppEnabledLayerNames = &layer; }
    VKC(vkCreateInstance(&ici, 0, &inst));
    volkLoadInstance(inst);
#ifdef _WIN32
#define SLF(n) { void *p_ = sl_vk_proc(inst, dev, #n); if (p_) n = (PFN_##n)p_; }
    SLF(vkEnumeratePhysicalDevices) SLF(vkCreateDevice) SLF(vkCreateWin32SurfaceKHR) SLF(vkDestroySurfaceKHR)
#endif
#ifdef _WIN32
    VkWin32SurfaceCreateInfoKHR sci = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, 0, 0, GetModuleHandleW(NULL), g_hwnd};
    VKC(vkCreateWin32SurfaceKHR(inst, &sci, 0, &surface));
#else
    if (!SDL_Vulkan_CreateSurface((SDL_Window *)g_hwnd, inst, NULL, &surface)) {
        LOG("[gpu] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return 0;
    }
#endif
    /* device: prefer discrete GPUs with Vulkan 1.3 and a graphics queue that can present */
    uint32_t n = 8;
    VkPhysicalDevice pds[8];
    vkEnumeratePhysicalDevices(inst, &n, pds);
    int best = -1, best_score = -1;
    const char *card = getenv("RC_GPU");   /* RC_GPU=<part of the card's name> (launcher): that one, else the best */
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pds[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        uint32_t nq = 16;
        VkQueueFamilyProperties qp[16];
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, qp);
        for (uint32_t q = 0; q < nq; q++) {
            VkBool32 pres = 0;
            vkGetPhysicalDeviceSurfaceSupportKHR(pds[i], q, surface, &pres);
            if ((qp[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) {
                int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
                if (card && *card && strstr(p.deviceName, card)) score += 100;
                if (score > best_score) { best_score = score; best = (int)i; qfam = q; }
                break;
            }
        }
    }
    if (best < 0) { LOG("[gpu] no Vulkan 1.3 GPU that can present to the window\n"); return 0; }
    pdev = pds[best];
    vkGetPhysicalDeviceProperties(pdev, &pprops);
    vkGetPhysicalDeviceMemoryProperties(pdev, &memprops);
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE; f13.synchronization2 = VK_TRUE;
    f13.shaderDemoteToHelperInvocation = VK_TRUE;   /* discard in SPIR-V 1.6; every 1.3 device has it */
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    {   /* what AMD's and NVIDIA's libraries use where the card has it: they look at the card, not at what was turned on */
        VkPhysicalDeviceVulkan13Features h13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features h12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &h13};
        VkPhysicalDeviceVulkan11Features h11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &h12};
        VkPhysicalDeviceFeatures2 h2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &h11};
        vkGetPhysicalDeviceFeatures2(pdev, &h2);
        f13.subgroupSizeControl = h13.subgroupSizeControl; f13.computeFullSubgroups = h13.computeFullSubgroups; f13.maintenance4 = h13.maintenance4;
        f12.bufferDeviceAddress = h12.bufferDeviceAddress; f12.timelineSemaphore = h12.timelineSemaphore; f12.shaderFloat16 = h12.shaderFloat16;
        f12.descriptorIndexing = h12.descriptorIndexing; f12.shaderSubgroupExtendedTypes = h12.shaderSubgroupExtendedTypes;
        f12.shaderStorageBufferArrayNonUniformIndexing = h12.shaderStorageBufferArrayNonUniformIndexing;
        f12.descriptorBindingPartiallyBound = h12.descriptorBindingPartiallyBound;
        f11.storageBuffer16BitAccess = h11.storageBuffer16BitAccess;
        f2.features.shaderInt16 = h2.features.shaderInt16;
        f2.features.shaderStorageImageExtendedFormats = h2.features.shaderStorageImageExtendedFormats;
        f2.features.shaderStorageImageReadWithoutFormat = h2.features.shaderStorageImageReadWithoutFormat;
        f2.features.shaderStorageImageWriteWithoutFormat = h2.features.shaderStorageImageWriteWithoutFormat;
    }
    {   /* NV2A does not clip against the depth range (xemu enables depth clamp too) */
        VkPhysicalDeviceFeatures have;
        vkGetPhysicalDeviceFeatures(pdev, &have);
        f2.features.depthClamp = have.depthClamp;
        has_depth_clamp = have.depthClamp;
        f2.features.largePoints = have.largePoints;   /* point sprites (snow, particles) are larger than 1 pixel */
        if (!have.largePoints) LOG("[gpu] no largePoints: point sprites draw as 1 pixel\n");
        /* anisotropic filtering (RC_ANISO=1..16, default 16; 0/1 = off): ground and walls seen at an angle keep their
         * detail instead of falling to small mips (the NV2A had none; matters most with RC_SCALE > 1 and HD packs) */
        const char *an = getenv("RC_ANISO");
        g_aniso = an ? (float)atof(an) : 16.0f;
        has_aniso = have.samplerAnisotropy;
        if (!has_aniso || g_aniso < 1.5f) g_aniso = 0;
        f2.features.samplerAnisotropy = have.samplerAnisotropy;
        const char *nobc = getenv("RC_NOBC");
        has_bc = have.textureCompressionBC && !(nobc && *nobc == '1');
        f2.features.textureCompressionBC = (VkBool32)has_bc;
        if (!has_bc) LOG("[gpu] no BC texture compression: DXT textures are decoded on the CPU\n");
    }
    static const float prio[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    VkDeviceQueueCreateInfo qci[16];
    uint32_t n_qci = 0, qused[16] = {0}, qidx[3];
    {   /* the renderer's queue, and for AMD's frame generation three more that must all be different */
        uint32_t nq = 16;
        VkQueueFamilyProperties qp[16];
        vkGetPhysicalDeviceQueueFamilyProperties(pdev, &nq, qp);
        qused[qfam] = 1;
        fg_queues = 1;
        for (int role = 0; role < 3 && fg_queues; role++) {       /* 0 present, 1 compute, 2 image acquire */
            int pick = -1, score = -1;
            for (uint32_t i = 0; i < nq; i++) {
                if (qused[i] >= qp[i].queueCount || qused[i] >= 16) continue;
                int comp = (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0, gfx = (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0, sc;
                VkBool32 pres = 0;
                if (role == 0) {
                    vkGetPhysicalDeviceSurfaceSupportKHR(pdev, i, surface, &pres);
                    if ((!comp && !gfx) || !pres) continue;
                    sc = i == qfam ? 2 : 1;
                } else if (role == 1) { if (!comp) continue; sc = gfx ? 1 : 2; }
                else sc = i == qfam ? 2 : 1;
                if (sc > score) { score = sc; pick = (int)i; }
            }
            if (pick < 0) { fg_queues = 0; break; }
            fg_family[role] = (uint32_t)pick; qidx[role] = qused[pick]++;
        }
        memset(qci, 0, sizeof qci);
        for (uint32_t i = 0; i < nq; i++) if (qused[i]) {
            qci[n_qci].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            qci[n_qci].queueFamilyIndex = i; qci[n_qci].queueCount = qused[i]; qci[n_qci++].pQueuePriorities = prio;
        }
    }
    const char *dexts[16] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    uint32_t n_dexts = 1;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR f_as = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR f_rq = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, &f_as};
    {   /* parts of Vulkan 1.1 to 1.3 that AMD's library calls by their older names */
        static const char *const want[] = {"VK_KHR_get_memory_requirements2", "VK_KHR_dedicated_allocation", "VK_EXT_subgroup_size_control", "VK_KHR_synchronization2"};
        uint32_t ne = 0;
        vkEnumerateDeviceExtensionProperties(pdev, NULL, &ne, NULL);
        VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
        if (ep && vkEnumerateDeviceExtensionProperties(pdev, NULL, &ne, ep) >= 0)
            for (int k = 0; k < 4; k++)
                for (uint32_t i = 0; i < ne; i++)
                    if (!strcmp(ep[i].extensionName, want[k])) { dexts[n_dexts++] = want[k]; if (!k) has_memreq2 = 1; break; }
        /* ray queries, for the ray traced lighting (fx_rt.h); RC_NORT=1: as a card without them */
        static const char *const ray[3] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
        int got = 0;
        for (int k = 0; ep && k < 3; k++)
            for (uint32_t i = 0; i < ne; i++) if (!strcmp(ep[i].extensionName, ray[k])) { got++; break; }
        if (got == 3 && !getenv("RC_NORT")) {
            VkPhysicalDeviceVulkan12Features h12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f_rq};
            VkPhysicalDeviceFeatures2 h2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &h12};
            vkGetPhysicalDeviceFeatures2(pdev, &h2);
            has_rt = f_as.accelerationStructure && f_rq.rayQuery && h12.bufferDeviceAddress && h12.descriptorBindingPartiallyBound &&
                     h12.shaderSampledImageArrayNonUniformIndexing && pprops.limits.maxPerStageDescriptorSamplers > 600 &&
                     pprops.limits.maxPerStageDescriptorSampledImages > 600 && pprops.limits.maxPerStageResources > 700;
        }
        if (has_rt) {
            for (int k = 0; k < 3; k++) dexts[n_dexts++] = ray[k];
            f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            f_as.accelerationStructureCaptureReplay = f_as.accelerationStructureIndirectBuild = f_as.accelerationStructureHostCommands =
                f_as.descriptorBindingAccelerationStructureUpdateAfterBind = VK_FALSE;
            f13.pNext = &f_rq;
            VkPhysicalDeviceAccelerationStructurePropertiesKHR ap = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
            VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ap};
            vkGetPhysicalDeviceProperties2(pdev, &p2);
            rt_align = ap.minAccelerationStructureScratchOffsetAlignment ? ap.minAccelerationStructureScratchOffsetAlignment : 256;
        }
        free(ep);
    }
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, n_qci, qci, 0, 0, n_dexts, dexts, 0};
    VKC(vkCreateDevice(pdev, &dci, 0, &dev));
    volkLoadDevice(dev);
#ifdef _WIN32
    SLF(vkCreateSwapchainKHR) SLF(vkDestroySwapchainKHR) SLF(vkGetSwapchainImagesKHR) SLF(vkAcquireNextImageKHR) SLF(vkQueuePresentKHR) SLF(vkDeviceWaitIdle)
    sl_device(pdev);
    sl_frame();
#endif
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    for (int i = 0; i < 3 && fg_queues; i++) vkGetDeviceQueue(dev, fg_family[i], qidx[i], &fg_queue[i]);
    /* depth: D24S8 is not on every GPU (AMD, many Mali); D32S8 is on most. Shadow maps also sample it. */
    {
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        const VkFormat cand[2] = {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        depth_fmt = VK_FORMAT_UNDEFINED;
        for (int i = 0; i < 2 && depth_fmt == VK_FORMAT_UNDEFINED; i++) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(pdev, cand[i], &fp);
            if ((fp.optimalTilingFeatures & need) == need) depth_fmt = cand[i];
        }
        if (depth_fmt == VK_FORMAT_UNDEFINED) {
            LOG("[gpu] no sampleable depth-stencil format (D24S8 or D32S8): shadows may be wrong\n");
            depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
        }
    }
    if (!swapchain_create()) return 0;

    /* descriptors: 0 draw UBO (dynamic), 1 vertices SSBO (dynamic), 2..5 textures, 6..9 cube textures */
    VkDescriptorSetLayoutBinding b[10] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, 0},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {8, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0}};
    VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 10, b};
    VKC(vkCreateDescriptorSetLayout(dev, &dli, 0, &dsl));
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &dsl};
    VKC(vkCreatePipelineLayout(dev, &pli, 0, &plal));
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, sizeof spv_nv2a_vert, spv_nv2a_vert};
    VKC(vkCreateShaderModule(dev, &smi, 0, &vs_mod));
    smi.codeSize = sizeof spv_nv2a_frag; smi.pCode = spv_nv2a_frag;
    VKC(vkCreateShaderModule(dev, &smi, 0, &fs_mod));
    pipe_cache_open();

    for (int i = 0; i < FRAMES; i++) {
        Frame *f = &frames[i];
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, qfam};
        VKC(vkCreateCommandPool(dev, &pci, 0, &f->pool));
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, f->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        VKC(vkAllocateCommandBuffers(dev, &cai, cbs));
        f->cmd = cbs[0]; f->up = cbs[1];
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, VK_FENCE_CREATE_SIGNALED_BIT};
        VKC(vkCreateFence(dev, &fci, 0, &f->fence));
        VkSemaphoreCreateInfo sei = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VKC(vkCreateSemaphore(dev, &sei, 0, &f->acquired));
        VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16384}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 16384},
                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 131072}};
        VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, 0, 16384, 3, ps};
        VKC(vkCreateDescriptorPool(dev, &dpi, 0, &f->dpool));
        const VkBufferUsageFlags ray = has_rt ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
        if (!ring_create(&f->vtx, VTX_RING + VTX_PAD, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | ray)) return 0;
        f->vtx.size = VTX_RING;
        if (!ring_create(&f->idx, IDX_RING, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | ray)) return 0;
        /* one block of slack: a head-only upload still binds sizeof(DrawUBO) */
        if (!ring_create(&f->ubo, UBO_RING + sizeof(DrawUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) return 0;
        f->ubo.size = UBO_RING;
        if (!ring_create(&f->stage, STAGE_RING, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return 0;
    }
    VkSamplerCreateInfo sci2 = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci2.magFilter = sci2.minFilter = VK_FILTER_NEAREST;
    sci2.addressModeU = sci2.addressModeV = sci2.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKC(vkCreateSampler(dev, &sci2, 0, &blit_sampler));
    VKC(vkCreateSampler(dev, &sci2, 0, &depth_sampler));   /* nearest: the shadow compare runs in the shader */
    fi = 0;
    frame_begin();
    /* 1x1 white texture for unused stages */
    if (!img_create(&white_tex, 1, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    barrier(CMD(), &white_tex, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue one = {{1, 1, 1, 1}};
    VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(CMD(), white_tex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &one, 1, &rg);
    barrier(CMD(), &white_tex, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!img_create_cube(&white_cube, 1, 1, VK_FORMAT_R8G8B8A8_UNORM)) return 0;
    barrier(CMD(), &white_cube, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    {
        VkImageSubresourceRange crg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};
        vkCmdClearColorImage(CMD(), white_cube.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &one, 1, &crg);
    }
    barrier(CMD(), &white_cube, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    LOG("[gpu] Vulkan ready: %s (API %u.%u), depth %s, scale %.2f\n", pprops.deviceName, VK_API_VERSION_MAJOR(pprops.apiVersion),
        VK_API_VERSION_MINOR(pprops.apiVersion), depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8", (double)g_scale);
    return 1;
}

volatile int g_fxaa, g_ao;      /* RC_FXAA, RC_AO: also the in-game menu (menu.c) */
static float scale_user = 2;    /* RC_SCALE */
volatile int g_scale_req;       /* new RC_SCALE asked for by the in-game menu, applied at the next flip */
int gpu_scale(void) { return g_scale_req ? g_scale_req : (int)scale_user; }
uint32_t gpu_frame(void) { return frame_no; }
int gpu_has_aniso(void) { return has_aniso; }

void gpu_init(void) {
    if (gpu_ok) return;
    gpu_ok = -1;
    if (getenv("RC_HEADLESS") && *getenv("RC_HEADLESS") == '1') { LOG("[gpu] headless: no window, nothing drawn\n"); return; }
    g_fxaa = getenv("RC_FXAA") && *getenv("RC_FXAA") == '1';
    g_ao = getenv("RC_AO") && *getenv("RC_AO") == '1';
    if (getenv("RC_SCALE") && *getenv("RC_SCALE")) { scale_user = (float)atoi(getenv("RC_SCALE")); if (scale_user < 1) scale_user = 1; if (scale_user > 8) scale_user = 8; }
    g_scale = scale_small = scale_full = scale_user;
    picture_read();
#ifdef _WIN32
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    CreateThread(NULL, 0, window_thread, ev, 0, NULL);
    WaitForSingleObject(ev, INFINITE);
    CloseHandle(ev);
#else
    g_hwnd = linux_create_window();
    if (!g_hwnd) return;
#endif
    if (vk_init()) { gpu_ok = 1; pic_gen = -1; }   /* the settings again: now it is known what the card can do */
}

static int ready(void) {
    if (!gpu_ok) gpu_init();
    return gpu_ok == 1;
}

/* ================================================================ draw */

static void argb_to_f4(uint32_t c, float *o) {
    o[0] = ((c >> 16) & 0xFF) / 255.f; o[1] = ((c >> 8) & 0xFF) / 255.f; o[2] = (c & 0xFF) / 255.f; o[3] = (c >> 24) / 255.f;
}

/* ================================================================ settings of the whole picture
 * RC_UPSCALE=1..3: AMD FSR 1 at Quality, Balanced, Performance; 8..10: NVIDIA Image Scaling at the same sizes (the
 * numbers of Project Gauntlet's GT_FSR). RC_SCALE then has no effect: the game draws 1 / ratio of the lines shown.
 * RC_SHARPEN=0..100, RC_CRT=1, RC_CONTRAST and RC_COLOR=-50..50, RC_MOOD=1 warm, 2 cold, 3 grim, 4 vivid.
 * Read again when a setting changes (g_set_gen, rc_setting in menu.c). */
extern volatile int g_set_gen;
void rc_setseq(uint32_t frame);
static int up_applied;               /* the mode the two sets were made for */
static int up_seen;                  /* this frame had a 3D scene that can be upscaled */
static int up_available(void);
#ifdef _WIN32
static int dlss_can(void) { return sl_can(SL_DLSS); }
#else
static int dlss_can(void) { return 0; }
#endif
static int pic_cols;                 /* host columns, as pic_lines */
static int up_nis, pic_lines;   /* pic_lines: host lines the game's picture fills in the window */
static float pic_pp[8];
static float env_pct(const char *name, float lo, float hi) {
    const char *e = getenv(name);
    float v = e ? (float)atof(e) / 100.f : 0.f;
    return v < lo ? lo : v > hi ? hi : v;
}
static void picture_read(void) {
    static const float k[4] = {0, 1.5f, 1.7f, 2.0f};
    const char *e = getenv("RC_UPSCALE");
    int m = e ? atoi(e) : 0, nis = m >= 8 && m <= 10;
    if (nis) m -= 7;
    static const float kd[5] = {1, 1.5f, 1.724f, 2.0f, 3.0f};
    int t = (m >= 4 && m <= 7) || (m >= 11 && m <= 15) ? m : 0;     /* FSR 3, DLSS */
    float ratio = t >= 11 ? kd[t - 11] : t > 4 ? k[t - 4] : 1;
    if (gpu_ok == 1 && t >= 11 && !dlss_can()) t = t == 15 ? 7 : t - 7;      /* then FSR 3 at that size */
    if (gpu_ok == 1 && t && t < 11 && !up_available()) { m = t - 4; t = 0; }   /* then FSR 1 */
    up_mode = t;
    if (t) m = ratio >= 2 ? 3 : ratio > 1.6f ? 2 : ratio > 1 ? 1 : 0;
    if (m < 1 || m > 3) m = 0;
    up_nis = nis; up_ratio = t ? ratio : k[m]; up_bias = m;
    g_fg = (e = getenv("RC_FG")) ? atoi(e) : 0;
    if (g_fg != 0 && g_fg != 4) g_fg = 1;
#ifdef _WIN32
    { const char *rf = getenv("RC_REFLEX"); sl_reflex(rf ? atoi(rf) : 0); }
#endif
    pic_pp[0] = env_pct("RC_SHARPEN", 0, 1);
    pic_pp[2] = (e = getenv("RC_CRT")) && *e == '1';
    pic_pp[3] = 480;
    pic_pp[5] = env_pct("RC_CONTRAST", -0.5f, 0.5f);
    pic_pp[6] = env_pct("RC_COLOR", -0.5f, 0.5f);
    m = (e = getenv("RC_MOOD")) ? atoi(e) : 0;
    pic_pp[7] = m > 0 && m < 5 ? (float)m : 0;
    pic_gen = g_set_gen;
}
/* the full size of temporal upscaling: every line and column of the window (the game's picture is 4:3, stretched) */
static float up_full(void) {
    float a = (float)pic_lines / 480.f, b = (float)pic_cols / (float)(g_disp_w ? g_disp_w : 640);
    if (b > a) a = b;
    return !pic_lines ? scale_user : a < 1 ? 1 : a > 8 ? 8 : a;
}
static float scale_wanted(void) {
    if (pic_gen != g_set_gen) picture_read();
    if (!up_ratio || !pic_lines) return scale_user;
    if (up_mode && up_ratio == 1) return up_full();
    int lines = (int)((up_mode ? up_full() * 480.f : (float)pic_lines) / up_ratio / 2.f + 0.5f) * 2;   /* even */
    if (lines < 240) lines = 240;
    if (lines > 480 * 8) lines = 480 * 8;
    return (float)lines / 480.f;
}

/* ================================================================ world post-processing (RC_FXAA, RC_AO, RC_FX, RC_FOG)
 * One pass over the 3D scene, before the HUD is drawn so that text stays sharp. The game ends the scene by drawing it
 * into another surface (its glow and colour filters), or with the first flat (orthographic) blended draw on top of it:
 * the passes run just before either (fx_watch), else at the flip. The depth range and focal length come from the composite matrix of the frame's own
 * perspective draws, so any camera works. RC_FXDEBUG=1 shows the occlusion alone, 2 logs the projections. */
typedef struct {
    float proj[4], zp[4], rt[4], opt[4], area[4];
    float up[4], fog[4], fogc[4], par[4], lp[24][4], lc[24][4];   /* fxlight.frag */
} FxUBO;
static Surface *fx_rt;          /* world target of this frame, NULL until a 3D draw */
static ZSurface *fx_zs;
/* one per surface clip rectangle drawn to this frame: split screen has two, each with its own camera */
typedef struct {
    int x, y, w, h, ok;         /* guest pixels; ok: proj known */
    float proj[6];              /* fx, fy, cx, cy (guest pixels), depth = [4] + [5] / w */
    struct { float p[6]; double n; } cand[4];   /* the weapon has its own lens: the one most vertices used is the world's */
    int ncand;
} FxView;
static int fx_debug(void);
static void rt_flat(void);
#include "fx_light.h"
static int g_blur, g_mo_set;              /* RC_BLUR; a setting read with g_set_gen needs motion vectors */
#define g_motion (g_mo_set || up_mode || g_fg)
static volatile int g_fx_lit, g_fx_fog;   /* RC_FX, RC_FOG, read with g_set_gen */
static int g_fx_rt;                       /* RC_FX: 2 ray traced, 3 path traced, 0 neither (or the card cannot) */
static float fx_fogc[3];                  /* the game's own fog colour in the last fogged draw */
static VkPipeline fx_pipe_light, fx_pipe_keep;
static int g_mat, g_smooth; static float g_rim;   /* RC_PBR materials, RC_SMOOTH smooth characters, RC_RIM hero light in percent */
static void fx_settings(void) {
    static int gen = -1;
    if (gen == g_set_gen) return;
    gen = g_set_gen;
    const char *a = getenv("RC_FX"), *b = getenv("RC_FOG");
    g_fx_lit = a && *a >= '1' && *a <= '3';
    g_fx_rt = a && has_rt && (*a == '2' || *a == '3') ? *a - '0' : 0;
    g_fx_fog = b ? atoi(b) : 0;
    if (g_fx_fog < 0 || g_fx_fog > 2) g_fx_fog = 0;
    const char *e = getenv("RC_PBR"); g_mat = e && *e == '1';
    e = getenv("RC_SMOOTH"); g_smooth = e && *e == '1';
    e = getenv("RC_RIM"); g_rim = e ? (float)atof(e) / 100 : 0;
    const char *bl = getenv("RC_BLUR");
    g_blur = bl ? atoi(bl) : 0;
    if (g_blur < 0 || g_blur > 2) g_blur = 0;
    g_mo_set = g_blur || g_fx_rt || (fx_debug() >= 8 && fx_debug() <= 10);
    const char *m = getenv("RC_MSAA");
    int n = m ? atoi(m) : 1;
    VkSampleCountFlags can = pprops.limits.framebufferColorSampleCounts & pprops.limits.framebufferDepthSampleCounts & pprops.limits.framebufferStencilSampleCounts;
    n = n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 1;
    while (n > 1 && !(can & (VkSampleCountFlags)n)) n >>= 1;
    if (n != g_msaa) ms_failed = 0;
    g_msaa = n;
}
/* Which of nv2a.frag's FX bits a draw of the scene gets, and the light its materials are seen by: the game's sun, or from above. */
static int fx_kz_on;       /* the depth from before the game cleared it for the weapon is kept */
static int fx_hand;        /* it cleared it: what follows is the weapon */
static int fx_scene_sky;   /* between the two flat quads the sky is drawn with */
static uint32_t fx_kind(int lit, float k[4]) {
    static float sun[3], up[3] = {0, 1, 0}; static uint32_t sun_at;
    k[3] = g_rim;
    if (!lit && g_vl.slot[10] != 255) {   /* the level itself: its z axis is up */
        float z[3] = {kf(K_MODELVIEW + 8), kf(K_MODELVIEW + 24), kf(K_MODELVIEW + 40)}, l = sqrtf(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
        if (l > 1e-6f) for (int i = 0; i < 3; i++) up[i] = z[i] / l;
    }
    uint32_t mask = lit ? g_kreg[0x3BC >> 2] & 0xFFFF : 0;
    for (uint32_t i = 0; i < 8; i++)
        if ((mask >> (i * 2) & 3) == 1) { for (uint32_t j = 0; j < 3; j++) sun[j] = kf(0x1034 + i * 0x80 + j * 4); sun_at = frame_no; break; }
    const float a[3] = {up[0] * 0.8f - 0.35f, up[1] * 0.8f, up[2] * 0.8f - 0.45f}, *s = sun_at && frame_no - sun_at < 120 ? sun : a;
    float l = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    for (int i = 0; i < 3; i++) k[i] = l > 1e-6f ? s[i] / l : up[i];
    if (g_vl.slot[2] == 255 || fx_scene_sky || ((KREG(K_BLEND_EN) & 1) && !(KREG(K_ALPHA_TEST_EN) & 1))) return 0;
    int body = lit && !(g_kreg[0x298 >> 2] & 0x3F) && mask;
    uint32_t b = (uint32_t)(g_mat ? 2 : 0) | (uint32_t)(body && g_smooth ? 1 : 0) | (uint32_t)(body && g_rim > 0 && !fx_hand ? 4 : 0);
    return b ? b | (body ? 8 : 0) : 0;
}
static FxView fx_views[4];
static int fx_nviews, fx_done, fx_failed;
static VkDescriptorSetLayout fx_dsl;
static VkPipelineLayout fx_pl;
static VkPipeline fx_pipe_ao, fx_pipe_post, pic_easu, pic_nis, pic_last;
static VkSampler fx_linear;
static Img fx_color, fx_ao;
static int fx_w, fx_h, fx_aw, fx_ah;

static int fx_debug(void) {
    static int d, gen = -1;
    if (gen != g_set_gen) { gen = g_set_gen; const char *e = getenv("RC_FXDEBUG"); d = e ? atoi(e) : 0; }
    return d;
}

static VkPipeline fx_pipeline_n(VkFormat fmt, const uint32_t *code, size_t size, int samples) {   /* samples > 1: with depth (ms_start); -1: one sample, with depth */
    const int deep = samples != 1;
    if (samples < 1) samples = 1;
    VkShaderModule vs = 0, fs = 0;
    VkPipeline p = 0;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, sizeof spv_touch_vert, spv_touch_vert};
    vkCreateShaderModule(dev, &smi, 0, &vs);
    smi.codeSize = size; smi.pCode = code;
    vkCreateShaderModule(dev, &smi, 0, &fs);
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, 0, 0, 1, 0, 1, 0};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; rs.cullMode = VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = (VkSampleCountFlagBits)samples;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (deep) { ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE; ds.depthCompareOp = VK_COMPARE_OP_ALWAYS; }
    VkPipelineColorBlendAttachmentState ba = {0};
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, 0, 0, 2, dyn};
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = 1; pr.pColorAttachmentFormats = &fmt;
    if (deep) pr.depthAttachmentFormat = pr.stencilAttachmentFormat = depth_fmt;
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
    ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy; ci.layout = fx_pl;
    if (!vs || !fs || vkCreateGraphicsPipelines(dev, 0, 1, &ci, 0, &p) != VK_SUCCESS) p = 0;
    if (vs) vkDestroyShaderModule(dev, vs, 0);
    if (fs) vkDestroyShaderModule(dev, fs, 0);
    return p;
}

static VkPipeline fx_pipeline(VkFormat fmt, const uint32_t *code, size_t size) { return fx_pipeline_n(fmt, code, size, 1); }
static VkPipeline fx_pipeline_z(VkFormat fmt, const uint32_t *code, size_t size) { return fx_pipeline_n(fmt, code, size, -1); }

static int fx_init(void) {
    VkDescriptorSetLayoutBinding b[7] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0}};
    VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 7, b};
    VKC(vkCreateDescriptorSetLayout(dev, &dli, 0, &fx_dsl));
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &fx_dsl};
    VKC(vkCreatePipelineLayout(dev, &pli, 0, &fx_pl));
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKC(vkCreateSampler(dev, &sci, 0, &fx_linear));
    fx_pipe_ao = fx_pipeline(VK_FORMAT_R8_UNORM, spv_ao_frag, sizeof spv_ao_frag);
    fx_pipe_post = fx_pipeline(VK_FORMAT_R8G8B8A8_UNORM, spv_post_frag, sizeof spv_post_frag);
    fx_pipe_light = fx_pipeline(VK_FORMAT_R16G16B16A16_SFLOAT, spv_fxlight_frag, sizeof spv_fxlight_frag);
    fx_pipe_keep = fx_pipeline(VK_FORMAT_R32_SFLOAT, spv_fxlight_frag, sizeof spv_fxlight_frag);
    return fx_pipe_ao && fx_pipe_post && fx_pipe_light && fx_pipe_keep;
}

/* the multisampled images as attachments; also what one rendering must wait for from the one before */
static void raw_barrier_ms(VkCommandBuffer cb) {
    for (int i = 0; i < 2; i++) {
        Img *im = i ? &ms_depth : &ms_color;
        VkImageLayout to = i ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = im->layout; b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im->img;
        b.subresourceRange = (VkImageSubresourceRange){i ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
        im->layout = to;
    }
}

/* full-screen triangle into view (w x h), limited to area; t = depth, color, ao; fx_more: light, bloom, fog (post.frag) */
static const VkDescriptorImageInfo *fx_more;
static int fx_draw(VkPipeline p, VkImageView view, int w, int h, VkRect2D area, VkDeviceSize uoff, const VkDescriptorImageInfo t[3], VkImageView zview, int keep) {
    Frame *f = &frames[fi];
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, f->dpool, 1, &fx_dsl};
    if (vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) return 0;
    VkDescriptorBufferInfo ub = {f->ubo.buf, 0, sizeof(FxUBO)};
    VkWriteDescriptorSet wr[7];
    memset(wr, 0, sizeof wr);
    for (int i = 0; i < 7; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = set; wr[i].dstBinding = (uint32_t)i; wr[i].descriptorCount = 1;
        wr[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        if (!i) wr[i].pBufferInfo = &ub; else wr[i].pImageInfo = i < 4 ? &t[i - 1] : fx_more ? &fx_more[i - 4] : &t[1];
    }
    vkUpdateDescriptorSets(dev, 7, wr, 0, 0);
    VkCommandBuffer cb = CMD();
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = (VkRect2D){{0, 0}, {(uint32_t)w, (uint32_t)h}};
    ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    VkRenderingAttachmentInfo za = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, sa;
    if (zview) {
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        za.imageView = zview; za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        sa = za; sa.loadOp = keep ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        ri.pDepthAttachment = &za; ri.pStencilAttachment = &sa;
    }
    vkCmdBeginRendering(cb, &ri);
    VkViewport vpt = {0, 0, (float)w, (float)h, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vpt);
    vkCmdSetScissor(cb, 0, 1, &area);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    uint32_t dof = (uint32_t)uoff;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, fx_pl, 0, 1, &set, 1, &dof);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    return 1;
}
static int fx_pass(VkPipeline p, VkImageView view, int w, int h, VkRect2D area, VkDeviceSize uoff, const VkDescriptorImageInfo t[3]) {
    return fx_draw(p, view, w, h, area, uoff, t, 0, 0);
}

/* Gets the multisampled images ready for cur_rt / cur_zs, outside a rendering: at the size and sample count asked for, and
 * holding what the surface holds. Stencil starts at 0, or stays when only the colour surface changed: the game clears depth
 * and stencil with one screen buffer bound, then draws the scene into another. */
static int ms_start(void) {
    static VkPipeline pipes_n[4];   /* 2, 4, 8 samples; kept: one may be in use in this frame */
    int w = HP(cur_rt->aw), h = HP(cur_rt->ah);
    Frame *f = &frames[fi];
    if (!fx_pl && !fx_init()) return 0;
    if (ms_n != g_msaa || ms_w < w || ms_h < h) {
        img_destroy_later(&ms_color); img_destroy_later(&ms_depth);
        ms_rt = NULL; ms_zs = NULL; ms_n = 0;
        if (!img_create_n(&ms_color, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, g_msaa) ||
            !img_create_n(&ms_depth, (uint32_t)w, (uint32_t)h, 1, depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                          VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, g_msaa)) return 0;
        ms_w = w; ms_h = h; ms_n = g_msaa;
        LOG("[gpu] MSAA %dx, %dx%d\n", ms_n, w, h);
    }
    if (ms_rt == cur_rt && ms_zs == cur_zs) { raw_barrier_ms(CMD()); return 1; }
    VkPipeline *pipe = &pipes_n[ms_n >= 8 ? 3 : ms_n >= 4 ? 2 : 1];
    if (!*pipe) *pipe = fx_pipeline_n(VK_FORMAT_R8G8B8A8_UNORM, spv_msinit_frag, sizeof spv_msinit_frag, ms_n);
    if (!*pipe) return 0;
    VkDeviceSize o;
    if (!ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o)) return 0;
    VkCommandBuffer cb = CMD();
    barrier(cb, &cur_rt->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, &cur_zs->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    raw_barrier_ms(cb);
    VkDescriptorImageInfo c = {blit_sampler, cur_rt->color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo t[3] = {{depth_sampler, cur_zs->dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, c, c};
    int aw = HP(cur_zs->w) < w ? HP(cur_zs->w) : w, ah = HP(cur_zs->h) < h ? HP(cur_zs->h) : h;
    VkRect2D all = {{0, 0}, {(uint32_t)aw, (uint32_t)ah}};
    if (!fx_draw(*pipe, ms_color.view, aw, ah, all, o, t, ms_depth.view, ms_zs == cur_zs)) return 0;
    raw_barrier_ms(cb);
    ms_rt = cur_rt; ms_zs = cur_zs;
    return 1;
}

/* Light, bloom and fog pictures for post.frag (fxlight.frag); u: the constants post.frag will get, filled in here */
static int fx_target(VkCommandBuffer cb, Img *im, int wh[2], int w, int h) {
    if (!im->img || wh[0] != w || wh[1] != h) {
        img_destroy_later(im);
        wh[0] = wh[1] = 0;
        if (!img_create(im, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
        wh[0] = w; wh[1] = h;
    }
    barrier(cb, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    return 1;
}
static Img *rt_run(VkCommandBuffer cb, Frame *f, const FxUBO *c, int n, int w, int h, const float *pj, VkDescriptorImageInfo depth, VkImageView weapon, VkImageView color);
static VkImageView fx_weapon;   /* the depth buffer after the game cleared it for the weapon, 0: it did not */
static Img fl_im[7];   /* light, bloom a, bloom b, wide a, wide b, fog, quarter of the scene */
static int fl_wh[7][2];
/* one pass of fxlight.frag: mode and constants into fl_im[to], reading color (and the depth) */
static int fl_pass(VkCommandBuffer cb, Frame *f, const FxUBO *base, int mode, float a, float b, float c, int to, int w, int h,
                   VkDescriptorImageInfo depth, VkImageView color) {
    VkDeviceSize o;
    FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o);
    if (!u || !fx_target(cb, &fl_im[to], fl_wh[to], w, h)) return 0;
    memcpy(u, base, sizeof *u);
    u->opt[0] = a; u->opt[1] = b; u->opt[2] = c; u->opt[3] = (float)mode;
    VkDescriptorImageInfo col = {fx_linear, color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, t[3] = {depth, col, col};
    VkRect2D all = {{0, 0}, {(uint32_t)w, (uint32_t)h}};
    if (!fx_pass(fx_pipe_light, fl_im[to].view, w, h, all, o, t)) return 0;
    barrier(cb, &fl_im[to], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}
static int fxl_carry(const float *pj);   /* below, with the motion vectors */
static int fx_light(VkCommandBuffer cb, Frame *f, FxUBO *u, VkRect2D area, VkDescriptorImageInfo depth, int lit, int foggy, VkDescriptorImageInfo more[3]) {
    static float k_light = -1, k_bloom, k_haze, k_mist, k_eye;   /* tuning in percent (debug) */
    if (k_light < 0) {
        const char *e;
        k_bloom = (e = getenv("RC_FXBLOOM")) ? (float)atof(e) / 100 : 1;
        k_haze = (e = getenv("RC_FOGHAZE")) ? (float)atof(e) / 100 : 1;
        k_mist = (e = getenv("RC_FOGMIST")) ? (float)atof(e) / 100 : 1;
        k_eye = (e = getenv("RC_FOGEYE")) ? (float)atof(e) : 147;   /* measured: standing on the floor */
        k_light = (e = getenv("RC_FXLIGHT")) ? (float)atof(e) / 100 : 1;
    }
    (void)area;
    int w = (int)u->rt[0], h = (int)u->rt[1], lines = 480;
    int d = h / lines < 1 ? 1 : h / lines, lw = w / d, lh = h / d;   /* light and fog at the game's own size: they are smooth */
    FxUBO c = *u;   /* passes read this copy, u lies in write-combined memory: only written from here on */
    int n = fxl_finish(c.lp, c.lc, fxl_carry(fx_views[0].proj));
    fxl_upward(c.up);
    c.up[3] = k_eye;
    c.fog[0] = 0.00009f * k_haze * (float)g_fx_fog; c.fog[1] = 0.0009f * k_mist * (float)g_fx_fog; c.fog[2] = 60; c.fog[3] = 5000;
    memcpy(c.fogc, fx_fogc, 12);
    c.fogc[3] = (float)n;
    if (fx_debug() && frame_no % 120 == 0) {
        LOG("[fx] f%u: %d lights, up %.2f %.2f %.2f (%d directions), fog colour %.2f %.2f %.2f\n", frame_no, n, c.up[0], c.up[1], c.up[2], fxl_nup,
            c.fogc[0], c.fogc[1], c.fogc[2]);
        for (int i = 0; i < n && i < 6; i++)
            LOG("[fx]   at %.0f %.0f %.0f radius %.0f colour %.2f %.2f %.2f\n", c.lp[i][0], c.lp[i][1], c.lp[i][2], c.lp[i][3], c.lc[i][0], c.lc[i][1], c.lc[i][2]);
    }
    VkImageView scene = fx_color.view;
    barrier(cb, &fx_color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    int qw = w / 4 < 1 ? 1 : w / 4, qh = h / 4 < 1 ? 1 : h / 4;
#define VIEW(i) (VkDescriptorImageInfo){fx_linear, fl_im[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
    if (lit) {
        Img *ray = g_fx_rt ? rt_run(cb, f, &c, n, w, h, fx_views[0].proj, depth, fx_weapon, scene) : NULL;
        if (ray) { c.par[0] = fx_debug() == 11 ? 1 : k_light; c.opt[2] = 2; more[0] = (VkDescriptorImageInfo){fx_linear, ray->view, VK_IMAGE_LAYOUT_GENERAL}; }
        else if (n && fl_pass(cb, f, &c, 1, (float)w / (float)lw, 0, 0, 0, lw, lh, depth, scene)) { c.par[0] = k_light; more[0] = VIEW(0); }
        if (k_bloom > 0) {   /* quarter size, then 1/4 of the game's lines at any render scale, so the halo keeps its width */
            int bw = 180, bh = 120;
            if (fl_pass(cb, f, &c, 2, 1.f / (float)qw, 1.f / (float)qh, 0.7f, 6, qw, qh, depth, scene) &&
                fl_pass(cb, f, &c, 2, 1.f / (float)bw, 1.f / (float)bh, -1, 1, bw, bh, depth, fl_im[6].view) &&
                fl_pass(cb, f, &c, 3, 1.f / (float)bw, 0, 0, 2, bw, bh, depth, fl_im[1].view) &&
                fl_pass(cb, f, &c, 3, 0, 1.f / (float)bh, 0, 1, bw, bh, depth, fl_im[2].view)) { c.par[1] = 0.6f * k_bloom; more[1] = VIEW(1); }
        }
    }
    if (foggy) {
        int bw = 45, bh = 30;
        if (fl_pass(cb, f, &c, 2, 1.f / (float)qw, 1.f / (float)qh, -1, 6, qw, qh, depth, scene) &&
            fl_pass(cb, f, &c, 2, 1.f / 180, 1.f / 120, -1, 1 + 1, 180, 120, depth, fl_im[6].view) &&
            fl_pass(cb, f, &c, 2, 1.f / (float)bw, 1.f / (float)bh, -1, 3, bw, bh, depth, fl_im[2].view) &&
            fl_pass(cb, f, &c, 3, 1.f / (float)bw, 0, 0, 4, bw, bh, depth, fl_im[3].view) &&
            fl_pass(cb, f, &c, 3, 0, 1.f / (float)bh, 0, 3, bw, bh, depth, fl_im[4].view) &&
            fl_pass(cb, f, &c, 4, (float)w / (float)lw, 0, 0, 5, lw, lh, depth, fl_im[3].view)) { c.par[2] = 1; more[2] = VIEW(5); }
    }
#undef VIEW
    c.par[3] = (float)fx_debug();
    memcpy(u, &c, sizeof c);
    return c.opt[2] == 2;
}

/* The game clears the depth buffer between the world and the weapon in your hands, so at the end of the scene it knows
 * the weapon only. Before each such clear what it holds goes into fx_kz; the passes read the last picture of the two:
 * the current depth where something was drawn since, the kept one elsewhere. */
static Img fx_kz[2];
static int fx_kz_wh[2][2], fx_kz_at;
static int fx_merge_depth(void) {
    Frame *f = &frames[fi];
    int w = HP(fx_rt->aw), h = HP(fx_rt->ah), to = fx_kz_on ? !fx_kz_at : 0;
    if (HP(fx_zs->w) < w) w = HP(fx_zs->w);
    if (HP(fx_zs->h) < h) h = HP(fx_zs->h);
    if (!fx_pl && !fx_init()) { fx_failed = 1; return 0; }
    end_rendering();
    VkCommandBuffer cb = CMD();
    Img *im = &fx_kz[to];
    if (!im->img || fx_kz_wh[to][0] != w || fx_kz_wh[to][1] != h) {
        img_destroy_later(im);
        fx_kz_wh[to][0] = fx_kz_wh[to][1] = 0;
        if (!img_create(im, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
        fx_kz_wh[to][0] = w; fx_kz_wh[to][1] = h;
    }
    VkDeviceSize o;
    FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o);
    if (!u) return 0;
    memset(u, 0, sizeof *u);
    u->opt[3] = 5;
    barrier(cb, &fx_zs->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkDescriptorImageInfo old = {depth_sampler, fx_kz_on ? fx_kz[fx_kz_at].view : white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo t[3] = {{depth_sampler, fx_zs->dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, old, old};
    VkRect2D all = {{0, 0}, {(uint32_t)w, (uint32_t)h}};
    if (!fx_pass(fx_pipe_keep, im->view, w, h, all, o, t)) return 0;
    barrier(cb, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (fx_debug() && frame_no % 120 == 0) LOG("[fx] f%u: depth kept, %dx%d\n", frame_no, w, h);
    fx_kz_at = to; fx_kz_on = 1;
    return 1;
}
static void fx_before_clear(uint32_t flags) {
    if (!(flags & 1) || fx_done || fx_failed || !fx_rt || fx_rt != cur_rt || fx_zs != cur_zs || !fx_zs || !fx_zs->dview) return;
    fx_hand = 1;
    if (!g_ao && !g_fx_lit && !g_fx_fog && !g_motion) return;
    fx_merge_depth();
}

#include "fx_motion.h"
/* The lights kept from the last frame are where they were seen then: into this frame's view, or turning the head would lose
 * them all. Returns 1 when the camera jumped, -1 when its move is not known. */
static int fxl_carry(const float *pj) {
    static float was[6];
    static uint32_t frame;
    int known = g_motion && mo_ok, cut = known ? mo_reset : -1;
    double inv[4][4];
    if (known && !mo_reset && frame == frame_no - 1 && mo_inv(mo_c2p, inv)) {
        for (int i = 0; i < fxl_np; i++) {
            float *p = fxl_prev[i].p;
            double q[4] = {p[0] * was[0] + was[2] * p[2], p[1] * was[1] + was[3] * p[2], was[4] * p[2] + was[5], p[2]}, o[4];
            mo_at(inv, q, o);
            p[0] = (float)((o[0] - pj[2] * o[3]) / pj[0]); p[1] = (float)((o[1] - pj[3] * o[3]) / pj[1]); p[2] = (float)o[3];
        }
    }
    memcpy(was, pj, sizeof was);
    frame = frame_no;
    return cut;
}
#include "fx_rt.h"
#include "fx_up.h"
static void color_copy(VkCommandBuffer cb, Img *from, Img *to, int w, int h);
static int pic_img(Img *im, int *iw, int *ih, int w, int h);
static void fx_blur(VkCommandBuffer cb, Frame *f, Surface *s, int w, int h, VkDescriptorImageInfo depth, float zA, float zB);
#include "fx_fg.h"

static void color_copy(VkCommandBuffer cb, Img *from, Img *to, int w, int h) {
    barrier(cb, from, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(cb, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)w, (uint32_t)h, 1}};
    vkCmdCopyImage(cb, from->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(cb, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, from, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

/* RC_BLUR, and the views of the motion vectors (RC_FXDEBUG=8 vectors, 9 this frame against the last one moved by them, 10
 * the same without moving: 9 must be much darker than 10) */
static int pic_img(Img *im, int *iw, int *ih, int w, int h);
static void fx_blur(VkCommandBuffer cb, Frame *f, Surface *s, int w, int h, VkDescriptorImageInfo depth, float zA, float zB) {
    int view = fx_debug() >= 8 ? fx_debug() : 0;
    VkDeviceSize o;
    FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o);
    if (!u || (mo_reset && !view)) return;
    memset(u, 0, sizeof *u);
    u->zp[0] = zA; u->zp[1] = zB;
    u->rt[0] = (float)w; u->rt[1] = (float)h; u->rt[2] = 1.f / (float)w; u->rt[3] = 1.f / (float)h;
    u->opt[0] = g_blur == 2 ? 0.5f : 0.25f; u->opt[1] = (float)view; u->opt[2] = (float)w * 0.05f;
    static Img own; static int own_w, own_h;          /* after upscaling: the picture is larger than fx_color */
    Img *col = &fx_color;
    if (fx_w != w || fx_h != h) {
        if (!pic_img(&own, &own_w, &own_h, w, h)) return;
        col = &own;
    }
    color_copy(cb, &s->color, col, w, h);
    VkImageView hist = col->view;
    if (view >= 9) {
        if (mo_hwh[0] != w || mo_hwh[1] != h) {
            img_destroy_later(&mo_hist);
            if (!img_create(&mo_hist, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { mo_hwh[0] = 0; return; }
            mo_hwh[0] = w; mo_hwh[1] = h;
        }
        barrier(cb, &mo_hist, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        hist = mo_hist.view;
    }
    VkDescriptorImageInfo t[3] = {{fx_linear, mo_img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                  {fx_linear, col->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {fx_linear, hist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkDescriptorImageInfo more[3] = {depth, t[1], t[1]};
    VkRect2D all = {{0, 0}, {(uint32_t)w, (uint32_t)h}};
    fx_more = more;
    fx_pass(mo_blur, s->color.view, w, h, all, o, t);
    fx_more = NULL;
    if (view >= 9) {
        barrier(cb, col, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(cb, &mo_hist, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)w, (uint32_t)h, 1}};
        vkCmdCopyImage(cb, col->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mo_hist.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    }
}

static void fx_apply(void) {
    Surface *s = fx_rt;
    ZSurface *z = fx_zs;
    fx_done = 1;
    /* RC_FXAB=1: off in odd frames, so shots N and N + 1 compare the two (debug) */
    static int ab = -1;
    if (ab < 0) ab = getenv("RC_FXAB") != NULL;
    if (fx_failed || (ab && (frame_no & 1))) return;
    if (fx_debug() == 2) {   /* scenes with no fixed-function perspective draw: no projection, no occlusion */
        static uint32_t n, none;
        int ok = 0;
        for (int i = 0; i < fx_nviews; i++) ok |= fx_views[i].ok;
        n++; none += !ok;
        if (n % 300 == 0) { LOG("[fx] frame %u: %u of 300 passes without a projection\n", frame_no, none); none = 0; }
    }
    for (int i = 0; i < fx_nviews; i++) {
        FxView *v = &fx_views[i];
        int b = 0;
        for (int k = 1; k < v->ncand; k++) if (v->cand[k].n > v->cand[b].n) b = k;
        if (v->ncand) { memcpy(v->proj, v->cand[b].p, sizeof v->proj); v->ok = 1; }
    }
    int fxaa = g_fxaa != 0 && !up_mode, ao = 0, deep = 0;
    for (int i = 0; i < fx_nviews; i++) deep |= fx_views[i].ok && z && z->dview;
    ao = g_ao != 0 && deep;
    int one = fx_nviews == 1 && deep, lit = g_fx_lit && one, foggy = g_fx_fog && one;   /* split screen: without light and fog */
    int moving = g_motion && one;
    if (getenv("RC_MOLOG") && frame_no % 50 == 0) LOG("[motion] f%u views %d ok %d dview %d\n", frame_no, fx_nviews, fx_views[0].ok, z && z->dview);
    if (up_mode && one) { up_go = up_seen = up_available(); if (!up_go) pic_gen = -1; }
    if (!fxaa && !ao && !lit && !foggy && !moving) { fxl_reset(); return; }
    if (!fx_pl && !fx_init()) { fx_failed = 1; LOG("[gpu] post-processing pipelines failed: off\n"); return; }
    Frame *f = &frames[fi];
    int d = g_scale >= 4 ? (int)g_scale / 2 : 1;   /* occlusion at about 960 lines whatever the render scale */
    int w = HP(s->aw), h = HP(s->ah), aw = (w + d - 1) / d, ah = (h + d - 1) / d;
    end_rendering();
    if (!fx_color.img || fx_w != w || fx_h != h) {
        img_destroy_later(&fx_color);
        if (!img_create(&fx_color, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { fx_failed = 1; return; }
        fx_w = w; fx_h = h;
    }
    if (ao && (!fx_ao.img || fx_aw != aw || fx_ah != ah)) {
        img_destroy_later(&fx_ao);
        if (!img_create(&fx_ao, (uint32_t)aw, (uint32_t)ah, 1, VK_FORMAT_R8_UNORM,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) { fx_failed = 1; return; }
        fx_aw = aw; fx_ah = ah;
    }
    static float radius = -1, strength = -1;   /* tuning (debug): RC_AORADIUS world units, RC_AOSTRENGTH */
    if (radius < 0) {
        const char *r = getenv("RC_AORADIUS"), *st = getenv("RC_AOSTRENGTH");
        radius = r ? (float)atof(r) : 30.0f;
        strength = st ? (float)atof(st) : 3.0f;
    }
    VkDeviceSize uoff[4];
    VkRect2D area[4];
    FxUBO *ub0 = NULL;
    for (int k = 0; k < fx_nviews; k++) {
        const FxView *v = &fx_views[k];
        FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &uoff[k]);
        if (!u) return;
        memset(u, 0, sizeof *u);
        for (int i = 0; i < 4; i++) u->proj[i] = v->proj[i] * (float)g_scale;
        u->zp[0] = v->proj[4]; u->zp[1] = v->proj[5]; u->zp[2] = radius; u->zp[3] = strength;
        area[k] = (VkRect2D){{HP(v->x), HP(v->y)}, {(uint32_t)(HP(v->x + v->w) - HP(v->x)), (uint32_t)(HP(v->y + v->h) - HP(v->y))}};
        u->area[0] = (float)area[k].offset.x; u->area[1] = (float)area[k].offset.y;
        u->area[2] = u->area[0] + (float)area[k].extent.width; u->area[3] = u->area[1] + (float)area[k].extent.height;
        u->rt[0] = (float)w; u->rt[1] = (float)h; u->rt[2] = 1.0f / (float)w; u->rt[3] = 1.0f / (float)h;
        ub0 = u;
        u->opt[0] = (float)d; u->opt[1] = (float)fxaa; u->opt[2] = (float)(ao && v->ok); u->opt[3] = fx_debug() == 1;
    }

    VkCommandBuffer cb = CMD();
    barrier(cb, &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(cb, &fx_color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
                      {(uint32_t)w, (uint32_t)h, 1}};
    vkCmdCopyImage(cb, s->color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fx_color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(cb, &fx_color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkDescriptorImageInfo white = {blit_sampler, white_tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo t[3] = {white, white, white};
    VkDescriptorImageInfo more[3] = {white, white, white};
    VkDescriptorImageInfo dt = {depth_sampler, z ? z->dview : 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const float *pj = fx_views[0].proj;
    fx_weapon = fx_kz_on && z ? z->dview : 0;
    if (deep && (fx_kz_on || up_mode || g_fg) && fx_merge_depth()) dt.imageView = fx_kz[fx_kz_at].view;
    if (deep) t[0] = dt;
    if (deep) barrier(cb, &z->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    int mv = moving && mo_run(cb, dt, w, h, g_scale, pj[4], pj[5]);
    if (ub0 && (lit || foggy) && fx_light(cb, f, ub0, area[0], t[0], lit, foggy, more)) ao = 0;   /* the rays bring the occlusion as well */
    if (ao) {
        barrier(cb, &fx_ao, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        for (int k = 0; k < fx_nviews; k++) {
            if (!fx_views[k].ok) continue;
            int x0 = area[k].offset.x / d, y0 = area[k].offset.y / d;
            int x1 = (area[k].offset.x + (int)area[k].extent.width + d - 1) / d, y1 = (area[k].offset.y + (int)area[k].extent.height + d - 1) / d;
            VkRect2D aa = {{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
            if (!fx_pass(fx_pipe_ao, fx_ao.view, aw, ah, aa, uoff[k], t)) return;
        }
        barrier(cb, &fx_ao, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t[2] = (VkDescriptorImageInfo){blit_sampler, fx_ao.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    t[1] = (VkDescriptorImageInfo){fx_linear, fx_color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    fx_more = more;
    for (int k = 0; k < fx_nviews; k++) fx_pass(fx_pipe_post, s->color.view, w, h, area[k], uoff[k], t);
    fx_more = NULL;
    fxl_reset();
    if (up_mode && rt_set == 0 && z && z->dview) {
        int ow = (int)((float)s->aw * scale_full + 0.5f), oh = (int)((float)s->ah * scale_full + 0.5f);
        barrier(cb, &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        int up = mv && fx_kz_on && up_mode == up_applied && up_run(cb, &s->color, &fx_kz[fx_kz_at], w, h, ow, oh, pj, (float)s->aw, (float)s->ah);
        Surface *b = up_switch(s, z, up ? &up_out : &s->color);
        if (!b) { LOG("[up] full-size surface failed\n"); up_failed = 1; pic_gen = -1; return; }
        s = b; w = ow; h = oh;
    }
    if (mv && (g_blur || fx_debug() >= 8)) fx_blur(cb, f, s, w, h, dt, pj[4], pj[5]);
    if (mv && fx_kz_on && sc_fg) {
        fg_scene_ok = 1; fg_chain[0] = s->addr; fg_nchain = 1; fg_taken = 0; fg_gw = s->aw; fg_gh = s->ah; fg_depth = &fx_kz[fx_kz_at];
        memcpy(fg_proj, pj, sizeof fg_proj);
    }
}

/* the view being drawn (the current surface clip) */
static FxView *fx_view(void) {
    int x = clip_x < cur_rt->w ? clip_x : 0, y = clip_y < cur_rt->h ? clip_y : 0, w = cur_rt->w - x, h = cur_rt->h - y;
    if (fx_rt != cur_rt) fx_nviews = 0;
    fx_rt = cur_rt; fx_zs = cur_zs;
    for (int i = 0; i < fx_nviews; i++)
        if (fx_views[i].x == x && fx_views[i].y == y && fx_views[i].w == w && fx_views[i].h == h) return &fx_views[i];
    if (fx_nviews == 4) return NULL;
    FxView *v = &fx_views[fx_nviews++];
    memset(v, 0, sizeof *v);
    v->x = x; v->y = y; v->w = w; v->h = h;
    return v;
}

/* called for each draw with its targets selected */
static void fx_watch(const float (*v)[4], uint32_t nv, uint32_t ni) {
    fx_settings();
    if ((!g_fxaa && !g_ao && !g_fx_lit && !g_fx_fog && !g_motion && g_msaa < 2 && !g_mat && !g_smooth && g_rim <= 0) || fx_done) return;
    if (fx_rt && fx_rt != cur_rt) {   /* the scene is read into another surface: it is finished */
        for (int i = 0; i < 4; i++) {
            if (!(KREG(K_TEX_CONTROL0(i)) >> 30 & 1)) continue;
            uint32_t fw = KREG(K_TEX_FORMAT(i));
            if (((nv2a_dma_base(KREG((fw & 3) == 2 ? K_DMA_B : K_DMA_A)) + KREG(K_TEX_OFFSET(i))) & 0x03FFFFFF) == fx_rt->addr) { fx_apply(); return; }
        }
    }
    if (!cur_zs || cur_rt->w < 320 || cur_rt->h < 200) return;   /* not the shadow maps */
    int vprog = (KREG(K_TRANSFORM_MODE) & 3) == 2, zwrite = KREG(K_DEPTH_MASK) & 1;
    if (vprog) return;
    /* composite rows: x, y = screen (guest pixels) times w, z = depth (Z-buffer units) times w, w = view distance */
    double r[4][4], rr = 0, dz = 0, dx = 0, dy = 0, fx = 0, fy = 0;
    for (int i = 0; i < 16; i++) r[i / 4][i % 4] = kf(K_COMPOSITE + i * 4);
    for (int j = 0; j < 3; j++) { rr += r[3][j] * r[3][j]; dz += r[2][j] * r[3][j]; dx += r[0][j] * r[3][j]; dy += r[1][j] * r[3][j]; }
    if (rr < 1e-12) {   /* flat: the HUD, or a fade. The sky's quads blend 0 / 1: they only write depth */
        int b = KREG(K_BLEND_EN) & 1;
        if (fx_rt == cur_rt) rt_flat();
        if (fx_rt == cur_rt && b && (KREG(K_COLOR_MASK) & 0x010101) && !((KREG(K_BLEND_SFACTOR) & 0xFFFF) == 0 && (KREG(K_BLEND_DFACTOR) & 0xFFFF) == 1)) fx_apply();
        return;
    }
    if (KREG(K_FOG_ENABLE) & 1) { uint32_t c = KREG(K_FOG_COLOR); fx_fogc[0] = (c & 255) / 255.f; fx_fogc[1] = (c >> 8 & 255) / 255.f; fx_fogc[2] = (c >> 16 & 255) / 255.f; }
    if (!zwrite && !fx_rt) return;
    FxView *vw = fx_view();
    if (!vw) return;
    for (int j = 0; j < 3; j++) {
        double a = r[0][j] - dx / rr * r[3][j], b = r[1][j] - dy / rr * r[3][j];
        fx += a * a; fy += b * b;
    }
    double zmax = ((KREG(K_SURF_FORMAT) >> 4) & 0xF) == 1 ? 65535.0 : 16777215.0;
    /* a scaled object scales all rows alike (w too): the ratios are those of the camera */
    double len = sqrt(rr), p[6] = {sqrt(fx) / len, sqrt(fy) / len, dx / rr + kf(K_VIEWPORT_OFFSET), dy / rr + kf(K_VIEWPORT_OFFSET + 4),
                                   dz / rr / zmax, (r[2][3] - dz / rr * r[3][3]) / zmax};
    if (fx_debug() == 2 && frame_no % 300 == 0)
        LOG("[fx] f%u rt %08X %dx%d focal %.1f %.1f centre %.1f %.1f depth %.7f %+.4f / w, far %.0f\n", frame_no, cur_rt->addr, cur_rt->w,
            cur_rt->h, p[0], p[1], p[2], p[3], p[4], p[5], p[4] != 1 ? p[5] / (1 - p[4]) : 0.0);
    if (!(p[5] < 0) || !(p[4] > 0.5) || !(p[0] > 1) || !(p[1] > 1)) return;
    int k = 0;
    while (k < vw->ncand && !(fabs(vw->cand[k].p[0] / p[0] - 1) < 0.004 && fabs(vw->cand[k].p[1] / p[1] - 1) < 0.004)) k++;
    if (k < 4) {
        if (k == vw->ncand) { vw->ncand++; vw->cand[k].n = 0; for (int i = 0; i < 6; i++) vw->cand[k].p[i] = (float)p[i]; }
        if (zwrite) vw->cand[k].n += nv;
    }
    if (g_fx_lit || g_fx_fog) fxl_draw(v, nv, ni, r, dx / rr, dy / rr, p[0], p[1]);
}

static void draw_impl(int topo, const float (*v)[4], uint32_t nv, const uint32_t *idx, uint32_t ni) {
    st_draws++; st_verts += nv;
    if (!ready() || !ni) return;
    {   /* RC_SKIPFMT=<hex>: drop draws whose texture 0 has this colour format (debug) */
        static int skip = -2;
        if (skip == -2) { const char *e = getenv("RC_SKIPFMT"); skip = e ? (int)strtol(e, NULL, 16) : -1; }
        if (skip >= 0 && (KREG(K_TEX_CONTROL0(0)) >> 30 & 1) && (int)(KREG(K_TEX_FORMAT(0)) >> 8 & 0xFF) == skip) return;
        /* RC_SKIPMODE=<transform mode>: drop those draws in odd 300-frame windows (A/B shots in one run, debug) */
        static int skipm = -2;
        if (skipm == -2) { const char *e = getenv("RC_SKIPMODE"); skipm = e ? atoi(e) : -1; }
        if (skipm >= 0 && ((frame_no + 150) / 300 & 1) && (int)(KREG(K_TRANSFORM_MODE) & 3) == skipm) return;
        /* RC_SKIPTEXMAT=1: same windows, drop draws with any texture matrix enabled (projected textures) */
        static int skipt = -1;
        if (skipt < 0) skipt = getenv("RC_SKIPTEXMAT") != NULL;
        if (skipt && ((frame_no + 150) / 300 & 1) && (KREG(K_TEXMAT_EN) & 1 || KREG(K_TEXMAT_EN + 4) & 1 ||
                                                       KREG(K_TEXMAT_EN + 8) & 1 || KREG(K_TEXMAT_EN + 12) & 1)) return;
    }
    static uint32_t ph_idx[117];
    if (nv == 41 && ni == 117) {
        /* Philadelphia: the fence at x = 1291.5625 (sector 3FF46E4E) holds one giant quad in the same plane as its panels and as
         * the pillars, and the two-player blocker (sector 046E358B) repeats all of it: they flickered through each other. The
         * quad and the repeat are dropped by their exact shape (drawing only, not collision); RC_PHFIX=0 keeps them. */
        static int pf = -1;
        if (pf < 0) { const char *e = getenv("RC_PHFIX"); pf = !(e && *e == '0'); }
        float lo = 1e30f;
        int in = pf;
        for (uint32_t i = 0; in && i < nv; i++) { if (VA(v, i, 0)[0] != 1291.5625f) in = 0; if (VA(v, i, 0)[1] < lo) lo = VA(v, i, 0)[1]; }
        if (in && lo == -1791.875f) return;
        if (in && lo == -1763.125f) {
            uint32_t n = 0;
            for (uint32_t i = 0; i + 2 < ni; i += 3) {
                int big = 0;
                for (uint32_t j = 0; j < 3; j++) {
                    float y = VA(v, idx[i + j], 0)[1];
                    if (y == -1763.125f || y == -1723.9375f || y == -1067.75f || y == -1063.625f) big = 1;
                }
                if (!big) { memcpy(&ph_idx[n], &idx[i], 12); n += 3; }
            }
            if (!n) return;
            idx = ph_idx; ni = n;
        }
    }
    if ((nv == 15 || nv == 57) && !(KREG(K_DEPTH_MASK) & 1) && (KREG(K_TRANSFORM_MODE) & 3) != 2) {
        /* Santa Cruz: the sky scene holds a second, misplaced upper dome (sector 6D10C4BB, center -63 -85) drawn over the
         * seamless one (its 8 panels and cap join to within 4/255). Dropped by its exact shape; RC_SKYFIX=0 keeps it. */
        static int sf = -1;
        if (sf < 0) { const char *e = getenv("RC_SKYFIX"); sf = !(e && *e == '0'); }
        uint32_t fm = KREG(K_TEX_FORMAT(0));
        if (sf && (fm == 0x06710C29 || fm == 0x07710C29)) {
            float lo = 1e30f, hi = -1e30f;
            for (uint32_t i = 0; i < nv; i++) { if (VA(v, i, 0)[1] < lo) lo = VA(v, i, 0)[1]; if (VA(v, i, 0)[1] > hi) hi = VA(v, i, 0)[1]; }
            if (nv == 15 ? lo == 54.5f && hi > 476.9f && hi < 477.2f : lo == 411.25f && hi > 696.0f && hi < 696.2f) return;
        }
    }
    if (!select_targets()) return;
    if ((KREG(K_TRANSFORM_MODE) & 3) != 2 && (KREG(K_DEPTH_MASK) & 1) && cur_zs && cur_rt->w >= 320) world_drawn = 1;
    {
        int set = rt_set;
        fx_watch(v, nv, ni);
        if (set != rt_set && !select_targets()) return;   /* the scene ended here: this draw goes to the full-size set */
        if (fx_done && fg_scene_ok) fg_hud_watch();
    }
    Frame *f = &frames[fi];

    /* uniforms */
    VkDeviceSize uoff, voff, ioff;
    int vprog = (KREG(K_TRANSFORM_MODE) & 3) == 2;
    /* filled in normal memory and copied once: the ring is write-combined, reading it back costs a lot */
    static DrawUBO ubo_tmp;
    DrawUBO *u = &ubo_tmp;
    static int light = -1;   /* RC_LIGHT=0: no fixed-function lighting, 2: off in odd frames (A/B shots, debug) */
    if (light < 0) { const char *e = getenv("RC_LIGHT"); light = e ? atoi(e) : 1; }
    int lit = !vprog && (g_kreg[0x314 >> 2] & 1) && light && !(light == 2 && (frame_no & 1));
    VkDeviceSize vsize = (16 + (VkDeviceSize)nv * g_vl.stride) * 16;   /* the 16 constants, then the vertices */
    size_t usize = vprog ? sizeof(DrawUBO) : lit ? DRAW_HEAD : DRAW_UNLIT;
    void *udst = ring_alloc(&f->ubo, usize, pprops.limits.minUniformBufferOffsetAlignment, &uoff);
    void *vp = ring_alloc(&f->vtx, vsize, pprops.limits.minStorageBufferOffsetAlignment, &voff);
    void *ip = ring_alloc(&f->idx, (VkDeviceSize)ni * 4, 4, &ioff);
    if (!udst || !vp || !ip) {
        static int warned;
        if (!warned++) LOG("[gpu] per-frame buffers full: draws dropped (frame %u draw %u, vtx %llu idx %llu ubo %llu MB)\n", frame_no,
                           g_draw_idx, (unsigned long long)f->vtx.pos >> 20, (unsigned long long)f->idx.pos >> 20,
                           (unsigned long long)f->ubo.pos >> 20);
        return;
    }
    memcpy(vp, g_vl.cur, sizeof g_vl.cur);
    memcpy((char *)vp + sizeof g_vl.cur, v, (size_t)nv * g_vl.stride * 16);
    memcpy(u->vmap, g_vl.slot, 16);
    memcpy(ip, idx, (size_t)ni * 4);
    if (vprog) {
        memcpy(u->prog, g_vp_prog, sizeof u->prog);
        memcpy(u->cst, g_vp_const, sizeof u->cst);
    }
    for (int i = 0; i < 16; i++) u->comp[i / 4][i % 4] = kf(K_COMPOSITE + i * 4);
    for (int s = 0; s < 4; s++)
        for (int j = 0; j < 16; j++) u->texm[s * 4 + j / 4][j % 4] = kf(K_TEXTURE_MATRIX + s * 64 + j * 4);
    u->vpo[0] = kf(K_VIEWPORT_OFFSET); u->vpo[1] = kf(K_VIEWPORT_OFFSET + 4); u->vpo[2] = 0; u->vpo[3] = (float)g_vl.stride;
    u->surf[0] = (float)cur_rt->w; u->surf[1] = (float)cur_rt->h; u->surf[2] = 1.0f / cur_rt->w; u->surf[3] = 1.0f / cur_rt->h;
    uint32_t zfmt = (KREG(K_SURF_FORMAT) >> 4) & 0xF;
    u->zr[0] = kf(K_CLIP_MIN); u->zr[1] = kf(K_CLIP_MAX); u->zr[2] = 1.0f / (zfmt == 1 ? 65535.0f : 16777215.0f); u->zr[3] = 0;
    u->mode[0] = KREG(K_TRANSFORM_MODE) & 3; u->mode[1] = g_vp_start < 136 ? g_vp_start : 0;
    u->mode[2] = 0;
    if (topo == KTOPO_POINTS) {
        /* zr.w: point size (vertex program: the factor applied to its oPts.x) in host pixels; negative = point sprite
         * (SET_POINT_SMOOTH_ENABLE: stage 3 samples at the position in the point). THUG's snow and other particles
         * are point sprites sized by the vertex program. Fixed-function point attenuation is not modeled. */
        /* as xemu: with point params on, the size is the vertex program's oPts or the attenuation below; off: POINT_SIZE */
        int factor = KREG(K_POINT_PARAMS_EN) & 1;
        float ps = factor ? (float)g_scale : (float)(KREG(K_POINT_SIZE) & 0x1FF) / 8.0f * (float)g_scale;
        if (ps < 1.0f) ps = 1.0f;
        u->zr[3] = (KREG(K_POINT_SMOOTH_EN) & 1) ? -ps : ps;
    }
    /* fixed-function point attenuation (xemu vsh-ff.c): size = clamp((1 / sqrt(p0 + p1 d + p2 d^2) + p6) * p3 + p7,
     * min(p7, 63.875), min(p3 + that, 63.875)) * scale, d = eye-space distance. THUG's Moscow snow (chapters 20-22). */
    memset(u->pparm, 0, sizeof u->pparm);
    if (topo == KTOPO_POINTS && (KREG(K_POINT_PARAMS_EN) & 1)) {
        if (u->mode[0] != 2) for (int i = 0; i < 8; i++) u->pparm[i / 4][i % 4] = kf(K_POINT_PARAMS + i * 4);
        else u->pparm[1][0] = 1;   /* vertex program: size = its oPts.x (p4 is unused by the formula above) */
    }
    {   /* RC_DBGCOLOR=10: every draw painted with its index in the frame (r = low byte, g = high byte; matches the
         * order of the RC_DRAWLOG lines, "#n") */
        static int dbg = -1;
        static uint32_t idx_frame = ~0u, idx;
        if (dbg < 0) { const char *e = getenv("RC_DBGCOLOR"); dbg = e ? atoi(e) : 0; }
        if (idx_frame != frame_no) { idx_frame = frame_no; idx = 0; }
        g_draw_idx = idx++;
        int d = g_cap_dbg ? 10 : dbg;
        if (d == 11) d = topo == KTOPO_POINTS ? 1 : 0;   /* RC_DBGCOLOR=11: only point draws, magenta */
        if (d == 12 && (KREG(K_COMB_CONTROL) & 0xFF) < 5) d = 0;   /* RC_DBGCOLOR=12: only draws with 5+ combiner stages */
        u->mode[3] = (uint32_t)d | (d == 10 ? g_draw_idx << 8 : 0);
    }
    for (int s = 0; s < 4; s++) if (KREG(K_TEXMAT_EN + s * 4) & 1) u->mode[2] |= 1u << s;
    uint32_t ctl = KREG(K_COMB_CONTROL);
    u->comb[0][0] = ctl; u->comb[0][1] = KREG(K_COMB_SPECFOG_CW0); u->comb[0][2] = KREG(K_COMB_SPECFOG_CW1); u->comb[0][3] = 0;
    if ((g_wide_kx != 1.f || g_wide_ky != 1.f) && cur_rt && cur_rt->w == g_disp_w && cur_rt->h == g_disp_h) {
        float f = g_wide_kx != 1.f ? 1.f / g_wide_kx : -1.f / g_wide_ky;   /* nv2a.vert: > 0 on x, < 0 on y */
        memcpy(&u->comb[0][3], &f, 4);
    }
    for (int st = 0; st < 8; st++) {
        u->comb[1 + st][0] = KREG(K_COMB_COLOR_ICW + st * 4); u->comb[1 + st][1] = KREG(K_COMB_COLOR_OCW + st * 4);
        u->comb[1 + st][2] = KREG(K_COMB_ALPHA_ICW + st * 4); u->comb[1 + st][3] = KREG(K_COMB_ALPHA_OCW + st * 4);
        argb_to_f4(KREG(K_COMB_FACTOR0 + st * 4), u->cfac[st]);
        argb_to_f4(KREG(K_COMB_FACTOR1 + st * 4), u->cfac[8 + st]);
    }
    argb_to_f4(KREG(K_SPECFOG_FACTOR0), u->sfac[0]);
    argb_to_f4(KREG(K_SPECFOG_FACTOR1), u->sfac[1]);
    for (int i = 0; i < 16; i++) {
        u->mv[i / 4][i % 4] = kf(K_MODELVIEW + i * 4);
        u->imv[i / 4][i % 4] = kf(K_INV_MODELVIEW + i * 4);
    }
    for (int st = 0; st < 4; st++) {
        u->tgen[st] = 0;
        if (u->mode[0] == 2) continue;
        for (int c = 0; c < 4; c++) {
            uint32_t g = KREG(K_TEXGEN(st, c)), code = 0;
            if (g == 0x8512) code = 5;
            else if (g == 0x8511) code = 4;
            else if (g == 0x2400) code = 1;   /* eye linear */
            else if (g == 0x2401) code = 2;   /* object linear */
            else if (g == 0x2402 && c < 2) code = 3;   /* sphere map */
            else if (g) { static uint32_t seen; if (!(seen & (1u << (g & 31)))) { seen |= 1u << (g & 31); LOG("[gpu] texgen mode %X not implemented\n", g); } }
            if (code == 1 || code == 2)
                for (int k = 0; k < 4; k++) u->tplane[st * 4 + c][k] = kf(0x840 + st * 64 + c * 16 + k * 4);
            u->tgen[st] |= code << (c * 8);
        }
    }
    u->lctl[0] = (uint32_t)lit;
    if (lit) {
        u->lctl[1] = g_kreg[0x298 >> 2]; u->lctl[2] = g_kreg[0x3BC >> 2]; u->lctl[3] = g_kreg[0x3A4 >> 2] & 1;
        for (int i = 0; i < 3; i++) { u->lamb[i] = kf(0xA10 + i * 4); u->lemi[i] = kf(0x3A8 + i * 4); }
        u->lamb[3] = kf(0x3B4); u->lemi[3] = 0;
        static uint32_t seen;
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t t = u->lctl[2] >> (i * 2) & 3, L = 0x1000 + i * 0x80;
            if (!t) continue;
            for (uint32_t k = 0; k < 3; k++) {
                u->lgt[i * 4][k] = kf(L + k * 4); u->lgt[i * 4 + 1][k] = kf(L + 0xC + k * 4);
                u->lgt[i * 4 + 2][k] = kf(L + (t == 1 ? 0x34 : 0x5C) + k * 4); u->lgt[i * 4 + 3][k] = kf(L + 0x68 + k * 4);
            }
            u->lgt[i * 4 + 1][3] = kf(L + 0x24);
            if (t == 3)   /* spot: falloff (L, M, N), direction (xyz, w) as xemu's vsh-ff */
                for (uint32_t k = 0; k < 4; k++) {
                    u->lspot[i * 2][k] = k < 3 ? kf(L + 0x40 + k * 4) : 0;
                    u->lspot[i * 2 + 1][k] = kf(L + 0x4C + k * 4);
                }
            if ((KREG(0x3B8) & 1) && (kf(L + 0x18) != 0 || kf(L + 0x1C) != 0 || kf(L + 0x20) != 0) && !(seen & 2)) {
                seen |= 2; LOG("[gpu] fixed-function specular light not implemented\n");
            }
        }
    }
    if (u->mode[0] != 2 && (KREG(K_SKIN_MODE) & 0xF)) { static int w; if (!w++) LOG("[gpu] fixed-function skinning (mode %X) not implemented\n", KREG(K_SKIN_MODE)); }
    {   /* fog function (as xemu): FOG_MODE 0x2601 linear, 0x800 exp, 0x801 exp2, 0x802/0x803 abs, 0x804 linear abs */
        uint32_t fm = KREG(K_FOG_MODE);
        memcpy(&u->fogp[0], &g_kreg[(K_FOG_PARAMS >> 2) + 0], 4);
        memcpy(&u->fogp[1], &g_kreg[(K_FOG_PARAMS >> 2) + 1], 4);
        u->fogp[2] = !(KREG(K_FOG_ENABLE) & 1) ? 0.f : fm == 0x800 || fm == 0x802 ? 2.f : fm == 0x801 || fm == 0x803 ? 3.f : 1.f;
        u->fogp[3] = (fm == 0x802 || fm == 0x803 || fm == 0x804) ? 1.f : 0.f;
        u->fogm[0] = KREG(K_FOG_GEN_MODE);   /* fixed function: where the fog distance comes from (nv2a.vert) */
        for (int k = 0; k < 4; k++) u->fogpl[k] = kf(0x9D0 + k * 4);
    }
    uint32_t fx = 0;
    if ((g_mat || g_smooth || g_rim > 0) && !vprog && topo == KTOPO_TRIS && !fx_done && fx_rt == cur_rt && (KREG(K_DEPTH_MASK) & 1)) fx = fx_kind(lit, u->fxk);
    { uint32_t fc = KREG(K_FOG_COLOR); u->fogc[0] = (fc & 0xFF) / 255.f; u->fogc[1] = ((fc >> 8) & 0xFF) / 255.f; u->fogc[2] = ((fc >> 16) & 0xFF) / 255.f; u->fogc[3] = 1; }
    u->alpha[0] = (float)(KREG(K_ALPHA_REF) & 0xFF);
    u->alpha[1] = (float)((KREG(K_ALPHA_FUNC) - 0x200) & 7);
    u->alpha[2] = (KREG(K_ALPHA_TEST_EN) & 1) ? 1.f : 0.f;
    u->alpha[3] = 1.f;

    /* textures (may end rendering for render-target-to-texture transitions) */
    VkDescriptorImageInfo ii[8];   /* 0..3 2D, 4..7 cube */
    memset(ii, 0, sizeof ii);   /* padding too: compared bytewise */
    for (int t = 0; t < 4; t++) {
        ii[4 + t].sampler = blit_sampler; ii[4 + t].imageView = white_cube.view;
        ii[4 + t].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    uint32_t prog = KREG(K_SHADER_STAGE_PROG);
    for (int t = 0; t < 4; t++) {
        ii[t].sampler = blit_sampler; ii[t].imageView = white_tex.view; ii[t].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        u->tmode[t] = 0;
        u->tsz[t][0] = u->tsz[t][1] = 1; u->tsz[t][2] = u->tsz[t][3] = 0;
        uint32_t mode = (prog >> (t * 5)) & 31;
        if (!(KREG(K_TEX_CONTROL0(t)) & 0x40000000u) || mode == 0) continue;
        if (mode == 4) { u->tmode[t] = 3; continue; }
        if (mode == 3) {   /* CUBE_MAP */
            VkImageView cv = (KREG(K_TEX_FORMAT(t)) & 4) ? get_cube(t) : 0;
            if (!cv) continue;
            ii[4 + t].imageView = cv;
            ii[4 + t].sampler = get_sampler(t, 0);
            u->tmode[t] = 5;
            continue;
        }
        /* mode 2 (3D projective) on a depth format = shadow map; volume textures are not supported yet */
        int depth_fmt_tex = tex_format((KREG(K_TEX_FORMAT(t)) >> 8) & 0xFF).kind == TF_DEPTH;
        /* 6 BUMPENVMAP, 7 BUMPENVMAP_LUMINANCE: a 2D fetch offset by the previous stage's du/dv texel (the squad's
         * fixed-function material multiplies by it: unimplemented, the characters were black) */
        int bump = (mode == 6 || mode == 7) && t > 0;
        if (bump) {
            static float bscale = -1;
            if (bscale < 0) { const char *e = getenv("RC_BUMPSCALE"); bscale = e ? (float)atof(e) : 1.f; }
            for (int k = 0; k < 4; k++) u->bump[t][k] = kf(0x1B28 + t * 0x40 + k * 4) * bscale;
            if (g_cap_log_frame && frame_no == g_cap_log_frame) LOG("[draw]   bump%d mat %g %g %g %g lum %g %g prevfmt %02X\n", t, kf(0x1B28 + t * 0x40),
                                 kf(0x1B2C + t * 0x40), kf(0x1B30 + t * 0x40), kf(0x1B34 + t * 0x40), kf(0x1B38 + t * 0x40),
                                 kf(0x1B3C + t * 0x40), (KREG(K_TEX_FORMAT(t - 1)) >> 8) & 0xFF);
            u->bumpl[t][0] = kf(0x1B38 + t * 0x40); u->bumpl[t][1] = kf(0x1B3C + t * 0x40);
            int pk = tex_format((KREG(K_TEX_FORMAT(t - 1)) >> 8) & 0xFF).kind;
            u->bumpl[t][2] = pk == TF_R6G5B5 ? 1.f : 2.f;
        }
        if (mode != 1 && !bump && !(mode == 2 && depth_fmt_tex)) {
            static uint32_t warned;
            if (!(warned & (1u << mode))) { warned |= 1u << mode; LOG("[gpu] shader stage mode %u not implemented\n", mode); }
            continue;
        }
        int rect = 0, tw = 1, th = 1;
        float zmax = 0;
        VkImageView view = get_texture(t, &rect, &tw, &th, &zmax);
        if (!view) continue;
        ii[t].imageView = view;
        ii[t].sampler = zmax > 0 ? depth_sampler : get_sampler(t, rect);
        if (bump) u->bumpl[t][3] = rect ? 1.f : 0.f;   /* linear texture: texel coordinates, scaled in nv2a.frag */
        u->tmode[t] = zmax > 0 ? 4 : bump ? mode : rect ? 2 : 1;   /* 6/7: bump (normalized coordinates only) */
        u->tsz[t][0] = 1.0f / tw; u->tsz[t][1] = 1.0f / th;
        if (zmax > 0) {   /* shadow compare: tsz.z = 1/zmax (texcoord z is in Z-buffer units), tsz.w = compare func,
                           * + 8 when the stage's mag filter is linear: the NV2A then filters the 2x2 compare results
                           * (percentage-closer, as xemu's linear shadow sampler); nearest gave the skater's self-shadow
                           * jagged dark edges at shadow-map texel size. RC_SHADOWPCF=0: always one tap, 2: one tap in odd
                           * frames (debug A/B). */
            static int pcf = -1;
            if (pcf < 0) { const char *e = getenv("RC_SHADOWPCF"); pcf = e ? atoi(e) : 1; }
            int lin = ((KREG(K_TEX_FILTER(t)) >> 24) & 0xF) != 1, on = pcf == 1 || (pcf == 2 && !(frame_no & 1));
            u->tsz[t][2] = 1.0f / zmax; u->tsz[t][3] = (float)((KREG(K_SHADOW_FUNC) & 7) + (on && lin ? 8 : 0));
            if (!rect) u->tsz[t][0] = u->tsz[t][1] = 1.0f;
            static int logged;
            if (logged++ < 4)
                LOG("[gpu] shadow map stage %d: fmt %08X %dx%d rect %d zmax %g func %08X ctl0 %08X filter %08X\n", t,
                    KREG(K_TEX_FORMAT(t)), tw, th, rect, zmax, KREG(K_SHADOW_FUNC), KREG(K_TEX_CONTROL0(t)), KREG(K_TEX_FILTER(t)));
        }
    }

    {   /* RC_MESHDUMP=N: the vertices, matrix and texture of every draw of frame N to out/mesh.bin (debug) */
        static int md = -1; static FILE *mf;
        if (md < 0) { const char *e = getenv("RC_MESHDUMP"); md = e ? atoi(e) : 0; }
        if (md && (int)frame_no == md) {
            if (!mf) mf = fopen("out/mesh.bin", "wb");
            uint32_t tf = KREG(K_TEX_FORMAT(0)), tc = tf >> 8 & 0xFF, n_px = (1u << (tf >> 20 & 15)) << (tf >> 24 & 15);
            uint32_t ta = (nv2a_dma_base(KREG((tf & 3) == 2 ? K_DMA_B : K_DMA_A)) + KREG(K_TEX_OFFSET(0))) & 0x03FFFFFF;
            uint32_t tl = tc == 0x0C ? n_px / 2 : tc == 0x0E || tc == 0x0F ? n_px : 0;
            uint32_t h[10] = {g_draw_idx, nv, ni, u->mode[0], tf, tl, KREG(K_CULL_EN) | KREG(K_CULL_FACE) << 16, KREG(K_DEPTH_FUNC), KREG(K_BLEND_EN), KREG(K_ALPHA_TEST_EN)};
            if (mf) {
                fwrite(h, 4, 10, mf); fwrite(u->comp, 4, 16, mf); fwrite(g_mem + ta, 1, tl, mf);
                for (uint32_t i = 0; i < nv; i++) { fwrite(VA(v, i, 0), 4, 4, mf); fwrite(VA(v, i, 9), 4, 4, mf); fwrite(VA(v, i, 3), 4, 4, mf); }
                fwrite(idx, 4, ni, mf); fflush(mf);
            }
        }
    }
    {   /* RC_DRAWLOG=N: log every draw of frame N (state, first vertices, vertex program) */
        static int dl = -1;
        static int dn = 1;   /* RC_DRAWLOGN=<count>: that many frames from N on */
        if (dl < 0) { const char *e = getenv("RC_DRAWLOG"); dl = e ? atoi(e) : 0; if ((e = getenv("RC_DRAWLOGN")) && atoi(e) > 0) dn = atoi(e); }
        if ((dl && (int)frame_no >= dl && (int)frame_no < dl + dn) || (g_cap_log_frame && frame_no == g_cap_log_frame)) {
            LOG("[draw] #%u f%u topo %d nv %u ni %u mode %u start %u surf %dx%d clip %g..%g comb %X fcw %08X %08X tm %u/%u/%u/%u prog %05X\n",
                g_draw_idx, frame_no, topo, nv, ni, u->mode[0], u->mode[1], cur_rt->w, cur_rt->h, u->zr[0], u->zr[1], ctl,
                u->comb[0][1], u->comb[0][2], u->tmode[0], u->tmode[1], u->tmode[2], u->tmode[3], prog);
            LOG("[draw]   zfunc %X zclamp %X polyoff fill %X factor %g units %g cull %X/%X tex0 off %08X addr %08X\n", KREG(K_DEPTH_FUNC), KREG(0x1D78),
                KREG(K_POLY_OFFSET_FILL), kf(K_POLY_OFFSET_FACTOR), kf(K_POLY_OFFSET_UNITS), KREG(K_CULL_EN), KREG(K_CULL_FACE),
                KREG(K_TEX_OFFSET(0)), KREG(K_TEX_ADDRESS(0)));
            LOG("[draw]   blend %X %X/%X eq %X cmask %08X ztest %X zmask %X atest %X func %X ref %X tex0 fmt %08X ctl0 %08X filter %08X\n",
                KREG(K_BLEND_EN), KREG(K_BLEND_SFACTOR), KREG(K_BLEND_DFACTOR), KREG(K_BLEND_EQUATION), KREG(K_COLOR_MASK),
                KREG(K_DEPTH_TEST_EN), KREG(K_DEPTH_MASK), KREG(K_ALPHA_TEST_EN), KREG(K_ALPHA_FUNC), KREG(K_ALPHA_REF),
                KREG(K_TEX_FORMAT(0)), KREG(K_TEX_CONTROL0(0)), KREG(K_TEX_FILTER(0)));
            {
                float lo[4] = {1e30f, 1e30f, 1e30f, 1e30f}, hi[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
                for (uint32_t i = 0; i < nv; i++)
                    for (int k = 0; k < 4; k++) {
                        if (VA(v, i, 0)[k] < lo[k]) lo[k] = VA(v, i, 0)[k];
                        if (VA(v, i, 0)[k] > hi[k]) hi[k] = VA(v, i, 0)[k];
                    }
                if (topo == KTOPO_POINTS)
                    LOG("[draw]   point size %X params en %X smooth %X params %g %g %g %g %g %g %g %g\n", KREG(K_POINT_SIZE),
                        KREG(K_POINT_PARAMS_EN), KREG(K_POINT_SMOOTH_EN), kf(K_POINT_PARAMS), kf(K_POINT_PARAMS + 4),
                        kf(K_POINT_PARAMS + 8), kf(K_POINT_PARAMS + 12), kf(K_POINT_PARAMS + 16), kf(K_POINT_PARAMS + 20),
                        kf(K_POINT_PARAMS + 24), kf(K_POINT_PARAMS + 28));
                LOG("[draw]   fog en %X mode %X gen %X color %08X params %g %g sfac %08X %08X fogp.z %g\n", KREG(K_FOG_ENABLE),
                    KREG(K_FOG_MODE), KREG(K_FOG_GEN_MODE), KREG(K_FOG_COLOR), u->fogp[0], u->fogp[1],
                    KREG(K_SPECFOG_FACTOR0), KREG(K_SPECFOG_FACTOR1), u->fogp[2]);
                LOG("[draw]   texgen0 %X %X %X %X texgen1 %X %X %X %X tex en %X %X %X %X texmat en %u light %X\n",
                    g_kreg[0x3C0 >> 2], g_kreg[0x3C4 >> 2], g_kreg[0x3C8 >> 2], g_kreg[0x3CC >> 2], g_kreg[0x3D0 >> 2],
                    g_kreg[0x3D4 >> 2], g_kreg[0x3D8 >> 2], g_kreg[0x3DC >> 2], KREG(K_TEX_CONTROL0(0)) >> 30 & 1,
                    KREG(K_TEX_CONTROL0(1)) >> 30 & 1, KREG(K_TEX_CONTROL0(2)) >> 30 & 1, KREG(K_TEX_CONTROL0(3)) >> 30 & 1,
                    u->mode[2], g_kreg[0x314 >> 2]);
                if (u->tgen[0] | u->tgen[1] | u->tgen[2] | u->tgen[3]) {
                    /* the driver writes the inverse-transpose 3x3 of MV into IMV (translation row/col zero), same
                     * row layout as MV: eye normal j = dot(imv[j], n) */
                    LOG("[draw]   texgen %08X %08X %08X %08X vfmt2 %08X n0 %g %g %g light ctl %08X\n", u->tgen[0], u->tgen[1],
                        u->tgen[2], u->tgen[3], KREG(K_VTX_FORMAT + 8), VA(v, 0, 2)[0], VA(v, 0, 2)[1], VA(v, 0, 2)[2],
                        g_kreg[0x294 >> 2]);
                    for (int i = 0; i < 4; i++)
                        LOG("[draw]   mv %g %g %g %g | imv %g %g %g %g | comp %g %g %g %g\n", u->mv[i][0], u->mv[i][1], u->mv[i][2],
                            u->mv[i][3], u->imv[i][0], u->imv[i][1], u->imv[i][2], u->imv[i][3], u->comp[i][0], u->comp[i][1],
                            u->comp[i][2], u->comp[i][3]);
                }
                if (u->mode[0] != 2 && (g_kreg[0x314 >> 2] & 1)) {
                    uint32_t lm = g_kreg[0x3BC >> 2];
                    LOG("[draw]   lit: ctl %X colmat %X mask %X spec %X normalize %X emission %g %g %g alpha %g ambient %g %g %g\n", g_kreg[0x294 >> 2],
                        g_kreg[0x298 >> 2], lm, g_kreg[0x3B8 >> 2], g_kreg[0x3A4 >> 2], kf(0x3A8), kf(0x3AC), kf(0x3B0), kf(0x3B4), kf(0xA10), kf(0xA14), kf(0xA18));
                    for (uint32_t i = 0; i < 8; i++)
                        if (lm >> (i * 2) & 3) {
                            uint32_t L = 0x1000 + i * 0x80;
                            LOG("[draw]   light %u type %u amb %g %g %g dif %g %g %g spec %g %g %g range %g half %g %g %g dir %g %g %g pos %g %g %g att %g %g %g\n", i,
                                lm >> (i * 2) & 3, kf(L), kf(L + 4), kf(L + 8), kf(L + 12), kf(L + 16), kf(L + 20), kf(L + 24), kf(L + 28), kf(L + 32),
                                kf(L + 0x24), kf(L + 0x28), kf(L + 0x2C), kf(L + 0x30), kf(L + 0x34), kf(L + 0x38), kf(L + 0x3C), kf(L + 0x5C),
                                kf(L + 0x60), kf(L + 0x64), kf(L + 0x68), kf(L + 0x6C), kf(L + 0x70));
                        }
                }
                if (u->mode[2])
                    LOG("[draw]   texmat draw: tex fmt %08X %08X %08X %08X\n", KREG(K_TEX_FORMAT(0)), KREG(K_TEX_FORMAT(1)),
                        KREG(K_TEX_FORMAT(2)), KREG(K_TEX_FORMAT(3)));
                for (int a = 0; a < 16; a++) {   /* vertex arrays: type/size/stride and offset */
                    uint32_t vf = KREG(K_VTX_FORMAT + a * 4);
                    if ((vf >> 4) & 0xF) LOG("[draw]   attr %d fmt %08X off %08X\n", a, vf, KREG(0x1720 + a * 4));
                }
                if (u->mode[0] != 2)
                    for (int i = 0; i < 4; i++)
                        LOG("[draw]   comp %.9g %.9g %.9g %.9g\n", u->comp[i][0], u->comp[i][1], u->comp[i][2], u->comp[i][3]);
                {   /* per attribute: a hash of every vertex, and the mean: the same draw in two frames, did its data change? */
                    static const int at[] = {0, 2, 3, 4, 9, 10};
                    for (size_t q = 0; q < sizeof at / sizeof *at; q++) {
                        uint32_t hs = 2166136261u; double sum[4] = {0};
                        for (uint32_t i = 0; i < nv; i++)
                            for (int k = 0; k < 4; k++) {
                                uint32_t w; memcpy(&w, &VA(v, i, at[q])[k], 4);
                                hs = (hs ^ w) * 16777619u; sum[k] += VA(v, i, at[q])[k];
                            }
                        LOG("[draw]   data %d %08X mean %.4g %.4g %.4g %.4g\n", at[q], hs, sum[0] / nv, sum[1] / nv, sum[2] / nv, sum[3] / nv);
                    }
                    LOG("[draw]   tex off %08X %08X %08X %08X\n", KREG(K_TEX_OFFSET(0)), KREG(K_TEX_OFFSET(1)), KREG(K_TEX_OFFSET(2)), KREG(K_TEX_OFFSET(3)));
                }
                LOG("[draw]   pos range x %g..%g y %g..%g z %g..%g w %g..%g\n", lo[0], hi[0], lo[1], hi[1], lo[2], hi[2],
                    lo[3], hi[3]);
            }
            for (uint32_t i = 0; i < nv && i < 4; i++)
                LOG("[draw]   v%u pos %g %g %g %g d %g %g %g %g t0 %g %g %g %g\n", i, VA(v, i, 0)[0], VA(v, i, 0)[1], VA(v, i, 0)[2],
                    VA(v, i, 0)[3], VA(v, i, 3)[0], VA(v, i, 3)[1], VA(v, i, 3)[2], VA(v, i, 3)[3], VA(v, i, 9)[0], VA(v, i, 9)[1],
                    VA(v, i, 9)[2], VA(v, i, 9)[3]);
            for (int st = 0; st < (int)(ctl & 0xFF) && st < 8; st++)
                LOG("[draw]   st%d %08X %08X %08X %08X f0 %08X f1 %08X\n", st, u->comb[1 + st][0], u->comb[1 + st][1],
                    u->comb[1 + st][2], u->comb[1 + st][3], KREG(K_COMB_FACTOR0 + st * 4), KREG(K_COMB_FACTOR1 + st * 4));
            if (u->mode[0] == 2)
                for (uint32_t pc = u->mode[1]; pc < 136; pc++) {
                    LOG("[draw]   vp%03u %08X %08X %08X %08X\n", pc, g_vp_prog[pc][0], g_vp_prog[pc][1], g_vp_prog[pc][2], g_vp_prog[pc][3]);
                    if (g_vp_prog[pc][3] & 1) break;
                }
            for (int c = 0; c < 192; c++)
                if (g_vp_const[c][0] != 0 || g_vp_const[c][1] != 0 || g_vp_const[c][2] != 0 || g_vp_const[c][3] != 0)
                    LOG("[draw]   c%d %g %g %g %g\n", c, g_vp_const[c][0], g_vp_const[c][1], g_vp_const[c][2], g_vp_const[c][3]);
        }
    }

    memcpy(udst, u, usize);
    begin_rendering();

    /* descriptor set */
    /* shared by the draws of a frame with the same four images (buffers are bound with dynamic offsets and a fixed
     * range); 256-entry cache, dropped with the frame's pool. A destroyed view cannot come back within the frame:
     * img_destroy_later keeps it until the frame is done. */
    VkDescriptorSet set = 0;
    VkDeviceSize vrange = vsize;
    static struct { uint32_t serial; VkDescriptorSet set; VkDescriptorImageInfo ii[8]; } dcache[256], *dc;
    dc = &dcache[XXH3_64bits(ii, sizeof ii) & 255];
    if (!opt_off() && vrange <= VTX_PAD && dc->serial == pool_serial && dc->set && !memcmp(dc->ii, ii, sizeof ii)) set = dc->set;
    else {
        VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, f->dpool, 1, &dsl};
        if (vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) {
            static int warned;
            if (!warned++) LOG("[gpu] descriptor pool exhausted: draws dropped\n");
            return;
        }
        VkDescriptorBufferInfo ub = {f->ubo.buf, 0, sizeof(DrawUBO)}, sb = {f->vtx.buf, 0, vrange <= VTX_PAD ? VTX_PAD : vrange};
        VkWriteDescriptorSet w[10];
        memset(w, 0, sizeof w);
        for (int i = 0; i < 10; i++) { w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet = set; w[i].dstBinding = i; w[i].descriptorCount = 1; }
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; w[0].pBufferInfo = &ub;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC; w[1].pBufferInfo = &sb;
        for (int t = 0; t < 8; t++) { w[2 + t].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[2 + t].pImageInfo = &ii[t]; }
        vkUpdateDescriptorSets(dev, 10, w, 0, 0);
        if (vrange <= VTX_PAD) { dc->serial = pool_serial; dc->set = set; memcpy(dc->ii, ii, sizeof ii); }
    }

    /* pipeline + dynamic state */
    int has_z = cur_zs != NULL;
    PipeKey k = {KREG(K_BLEND_EN) & 1, KREG(K_BLEND_SFACTOR), KREG(K_BLEND_DFACTOR), KREG(K_BLEND_EQUATION),
                 KREG(K_COLOR_MASK), (uint32_t)topo, (uint32_t)has_z, depth_clamp(), 0, (uint32_t)r_ms};
    k.fx = fx;
    if (!u->mode[3]) k.spec = fspec_index(u->comb, u->tmode, u->alpha[2] > 0 ? 1 + (uint32_t)u->alpha[1] : 0);
    if (g_cap_dbg) k.blend_en = 0;   /* draw ids: the last draw wins */
    if (!k.blend_en) k.sf = k.df = k.eq = 0;
    if (fg_hud_on()) k.fx |= !k.blend_en || !k.df ? FX_HUD_SOLID : k.df == 1 || k.eq != 0x8006 ? FX_HUD_ADD : FX_HUD_OVER;
    VkPipeline p = get_pipeline(&k);
    if (!p) return;
    VkCommandBuffer cb = CMD();
    if (!dst_ok || p != dst_pipe) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    dst_pipe = p;
    uint32_t dyn[2] = {(uint32_t)uoff, (uint32_t)voff};
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, plal, 0, 1, &set, 2, dyn);
    vkCmdBindIndexBuffer(cb, f->idx.buf, ioff, VK_INDEX_TYPE_UINT32);
    uint32_t ff = KREG(K_FRONT_FACE) ? KREG(K_FRONT_FACE) : 0x900;
    DynState d;
    memset(&d, 0, sizeof d);
    d.cull = !(KREG(K_CULL_EN) & 1) ? VK_CULL_MODE_NONE : KREG(K_CULL_FACE) == 0x404 ? VK_CULL_MODE_FRONT_BIT :
             KREG(K_CULL_FACE) == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT;
    /* NV097 front face 0x900 = CW, 0x901 = CCW in screen space (y down); Vulkan's winding is in framebuffer space,
     * which is the same orientation here */
    d.front = ff == 0x901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    d.ztest = has_z && (KREG(K_DEPTH_TEST_EN) & 1);
    {   /* RC_SHADOWNOZ=1: shadow-map draws without depth test or culling (debug) */
        static int snz = -1;
        if (snz < 0) snz = getenv("RC_SHADOWNOZ") != NULL;
        if (snz && (u->tmode[0] == 4 || u->tmode[1] == 4 || u->tmode[2] == 4 || u->tmode[3] == 4)) { d.ztest = 0; d.cull = VK_CULL_MODE_NONE; }
    }
    d.zwrite = has_z && (KREG(K_DEPTH_MASK) & 1);
    /* polygon offset (fill only; triangles are all the game draws with it): units are Z-buffer units, which match
     * Vulkan's minimum resolvable difference for D24. The slope term multiplies the depth slope per pixel, and a host
     * pixel covers 1/RC_SCALE of a guest pixel, so the factor is scaled UP by g_scale to give the guest's offset (it was
     * divided: at scale 2 the skater's shadow-map caster got a quarter of its slope bias, and its self-shadow receiver
     * pass showed acne on the player's body and face, forge issue #1 follow-up). RC_BIASOLD=1: old division, 2: old
     * division in odd frames (debug A/B). */
    d.bias = has_z && (KREG(K_POLY_OFFSET_FILL) & 1);
    if (d.bias) {
        static int bo = -1;
        if (bo < 0) { const char *e = getenv("RC_BIASOLD"); bo = e ? atoi(e) : 0; }
        int old = bo == 1 || (bo == 2 && (frame_no & 1));
        d.units = kf(K_POLY_OFFSET_UNITS);
        d.factor = old ? kf(K_POLY_OFFSET_FACTOR) / (float)g_scale : kf(K_POLY_OFFSET_FACTOR) * (float)g_scale;
    }
    d.zfunc = cmp_op(KREG(K_DEPTH_FUNC));
    d.stest = has_z && (KREG(K_STENCIL_TEST_EN) & 1);
    d.sop[0] = stencil_op(KREG(K_STENCIL_OP_FAIL)); d.sop[1] = stencil_op(KREG(K_STENCIL_OP_ZPASS));
    d.sop[2] = stencil_op(KREG(K_STENCIL_OP_ZFAIL)); d.sop[3] = cmp_op(KREG(K_STENCIL_FUNC));
    d.sfmask = KREG(K_STENCIL_FMASK) & 0xFF; d.smask = KREG(K_STENCIL_MASK) & 0xFF; d.sref = KREG(K_STENCIL_REF) & 0xFF;
    argb_to_f4(KREG(K_BLEND_COLOR), d.bc);
    if (opt_off()) dst_ok = 0;
    int all = !dst_ok;   /* only what changed since the last draw of this rendering */
    if (all || d.cull != dst.cull) vkCmdSetCullMode(cb, d.cull);
    if (all || d.front != dst.front) vkCmdSetFrontFace(cb, d.front);
    if (all || d.ztest != dst.ztest) vkCmdSetDepthTestEnable(cb, d.ztest);
    if (all || d.zwrite != dst.zwrite) vkCmdSetDepthWriteEnable(cb, d.zwrite);
    if (all || d.bias != dst.bias) vkCmdSetDepthBiasEnable(cb, d.bias);
    if (d.bias && (all || !dst.bias || d.units != dst.units || d.factor != dst.factor)) vkCmdSetDepthBias(cb, d.units, 0.0f, d.factor);
    if (all || d.zfunc != dst.zfunc) vkCmdSetDepthCompareOp(cb, d.zfunc);
    if (all || d.stest != dst.stest) vkCmdSetStencilTestEnable(cb, d.stest);
    if (all || memcmp(d.sop, dst.sop, sizeof d.sop)) vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.sop[0], d.sop[1], d.sop[2], d.sop[3]);
    if (all || d.sfmask != dst.sfmask) vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.sfmask);
    if (all || d.smask != dst.smask) vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.smask);
    if (all || d.sref != dst.sref) vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.sref);
    if (all || memcmp(d.bc, dst.bc, sizeof d.bc)) vkCmdSetBlendConstants(cb, d.bc);
    dst = d;
    dst_ok = 1;
    {   /* RC_SHADOWSKIP=1: drop shadow-receiver draws, 2: in odd frames (debug) */
        static int ss = -1;
        if (ss < 0) { const char *e = getenv("RC_SHADOWSKIP"); ss = e ? atoi(e) : 0; }
        if ((ss == 1 || (ss == 2 && (frame_no & 1))) && (u->tmode[0] == 4 || u->tmode[1] == 4 || u->tmode[2] == 4 || u->tmode[3] == 4)) return;
    }
    vkCmdDrawIndexed(cb, ni, 1, 0, 0, 0);
    if (g_motion && !fx_done && fx_rt == cur_rt && !vprog && topo == KTOPO_TRIS && (KREG(K_DEPTH_MASK) & 1) && (KREG(K_COLOR_MASK) & 0x010101))
        mo_note(v, nv, idx, ni, voff, ioff);
    if (g_fx_rt && !fx_done && fx_rt == cur_rt && topo == KTOPO_TRIS && (KREG(K_DEPTH_MASK) & 1) && (KREG(K_COLOR_MASK) & 0x010101))
        rt_add(v, vprog, nv, ni, voff, ioff, ii, u->tmode, lit);
}

/* ================================================================ clear / flip */

static void clear_impl(uint32_t flags) {
    if (!ready()) return;
    if (!select_targets()) return;
    if (flags & 0xF0) fg_cleared();
    fx_before_clear(flags);
    begin_rendering();
    uint32_t h = KREG(K_CLEAR_RECT_H), v = KREG(K_CLEAR_RECT_V);
    int x0 = h & 0xFFF, x1 = (h >> 16) & 0xFFF, y0 = v & 0xFFF, y1 = (v >> 16) & 0xFFF;
    if (x1 >= cur_rt->w) x1 = cur_rt->w - 1;
    if (y1 >= cur_rt->h) y1 = cur_rt->h - 1;
    if (x1 < x0 || y1 < y0) return;
    VkClearRect rect = {{{HP(x0), HP(y0)}, {(uint32_t)(HP(x1 + 1) - HP(x0)), (uint32_t)(HP(y1 + 1) - HP(y0))}}, 0, 1};
    VkClearAttachment ca[2];
    int n = 0;
    if (flags & 0xF0) {
        float c[4];
        argb_to_f4(KREG(K_COLOR_CLEAR), c);
        ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ca[n].colorAttachment = 0;
        memcpy(ca[n].clearValue.color.float32, c, 16);
        n++;
    }
    if ((flags & 3) && cur_zs) {
        uint32_t zv = KREG(K_ZSTENCIL_CLEAR);
        uint32_t zfmt = (KREG(K_SURF_FORMAT) >> 4) & 0xF;
        ca[n].aspectMask = ((flags & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((flags & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        ca[n].colorAttachment = 0;
        ca[n].clearValue.depthStencil.depth = zfmt == 1 ? (zv & 0xFFFF) / 65535.f : (zv >> 8) / 16777215.f;
        ca[n].clearValue.depthStencil.stencil = zv & 0xFF;
        n++;
    }
    if (n) vkCmdClearAttachments(CMD(), (uint32_t)n, ca, 1, &rect);
}

/* ================================================================ touch controls overlay
 * Android: the on-screen controls of linux/touch.c, drawn over the presented frame (touch.vert / touch.frag).
 * Desktop test: RC_TOUCHDEMO=1 draws sample shapes. */
typedef struct { float shape[24][4], color[24][4], info[4]; } TouchUBO;
static VkDescriptorSetLayout touch_dsl;
static VkPipelineLayout touch_pl;
static VkPipeline touch_pipe;
static VkFormat touch_fmt;

static int touch_shapes_get(float (*sh)[8], int max) {
#ifdef __ANDROID__
    return touch_shapes(sh, max, (int)sc_ext.width, (int)sc_ext.height);
#else
    static int demo = -1;
    if (demo < 0) { const char *e = getenv("RC_TOUCHDEMO"); demo = e && *e == '1'; }
    if (!demo) return 0;
    float H = (float)sc_ext.height, W = (float)sc_ext.width;
    float d[4][8] = {{W - 0.26f * H, 0.835f * H, 0.075f * H, 0, 0.25f, 0.80f, 0.30f, 0.30f},
                     {W - 0.125f * H, 0.70f * H, 0.075f * H, 0, 0.90f, 0.25f, 0.25f, 0.60f},
                     {0.28f * H, 0.72f * H, 0.16f * H, 0.012f * H, 0.85f, 0.85f, 0.90f, 0.30f},
                     {0.28f * H, 0.72f * H, 0.07f * H, 0, 0.85f, 0.85f, 0.90f, 0.30f}};
    int n = max < 4 ? max : 4;
    memcpy(sh, d, sizeof(float) * 8 * (size_t)n);
    return n;
#endif
}

static int touch_pipeline(void) {
    if (touch_pipe && touch_fmt == sc_fmt) return 1;
    if (touch_pipe) { vkDestroyPipeline(dev, touch_pipe, 0); touch_pipe = 0; }
    if (!touch_pl) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0};
        VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 1, &b};
        if (vkCreateDescriptorSetLayout(dev, &dli, 0, &touch_dsl) != VK_SUCCESS) return 0;
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &touch_dsl};
        if (vkCreatePipelineLayout(dev, &pli, 0, &touch_pl) != VK_SUCCESS) return 0;
    }
    VkShaderModule vs = 0, fs = 0;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, sizeof spv_touch_vert, spv_touch_vert};
    vkCreateShaderModule(dev, &smi, 0, &vs);
    smi.codeSize = sizeof spv_touch_frag; smi.pCode = spv_touch_frag;
    vkCreateShaderModule(dev, &smi, 0, &fs);
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, 0, 0, 1, 0, 1, 0};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; rs.cullMode = VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {0};
    ba.blendEnable = VK_TRUE;
    ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, 0, 0, 2, dyn};
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = 1; pr.pColorAttachmentFormats = &sc_fmt;
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
    ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy; ci.layout = touch_pl;
    VkResult r = vs && fs ? vkCreateGraphicsPipelines(dev, 0, 1, &ci, 0, &touch_pipe) : VK_ERROR_INITIALIZATION_FAILED;
    if (vs) vkDestroyShaderModule(dev, vs, 0);
    if (fs) vkDestroyShaderModule(dev, fs, 0);
    if (r != VK_SUCCESS) { touch_pipe = 0; return 0; }
    touch_fmt = sc_fmt;
    return 1;
}

/* swapchain image in TRANSFER_DST: draws the controls; returns 1 if it left the image in COLOR_ATTACHMENT */
static int touch_draw(VkCommandBuffer cb, uint32_t img) {
    static int failed, logged;
    if (failed || !sc_view[img]) return 0;
    float sh[24][8];
    int n = touch_shapes_get(sh, 24);
    if (!logged++) LOG("[touch] overlay: %d shapes on %ux%u\n", n, sc_ext.width, sc_ext.height);
    if (n <= 0) return 0;
    if (!touch_pipeline()) { failed = 1; LOG("[touch] overlay pipeline failed\n"); return 0; }
    Frame *f = &frames[fi];
    VkDeviceSize uoff;
    TouchUBO *u = ring_alloc(&f->ubo, sizeof(TouchUBO), pprops.limits.minUniformBufferOffsetAlignment, &uoff);
    if (!u) return 0;
    memset(u, 0, sizeof *u);
    for (int i = 0; i < n; i++) { memcpy(u->shape[i], sh[i], 16); memcpy(u->color[i], sh[i] + 4, 16); }
    u->info[0] = (float)n; u->info[2] = (float)sc_ext.width; u->info[3] = (float)sc_ext.height;
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, f->dpool, 1, &touch_dsl};
    if (vkAllocateDescriptorSets(dev, &dai, &set) != VK_SUCCESS) return 0;
    VkDescriptorBufferInfo ub = {f->ubo.buf, 0, sizeof(TouchUBO)};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0, &ub, 0};
    vkUpdateDescriptorSets(dev, 1, &w, 0, 0);
    raw_barrier(cb, sc_img[img], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = sc_view[img]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = (VkRect2D){{0, 0}, sc_ext};
    ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    VkViewport vpt = {0, 0, (float)sc_ext.width, (float)sc_ext.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vpt);
    VkRect2D sci = {{0, 0}, sc_ext};
    vkCmdSetScissor(cb, 0, 1, &sci);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, touch_pipe);
    uint32_t dof = (uint32_t)uoff;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, touch_pl, 0, 1, &set, 1, &dof);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    return 1;
}

/* SUBOPTIMAL: recreate only when the surface really changed (Android reports it every frame for a rotated
 * display, and a recreate per frame would stall) */
static int surface_changed(void) {
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pdev, surface, &caps) != VK_SUCCESS) return 0;
    if (caps.currentTransform != sc_transform) return 1;
    return caps.currentExtent.width != UINT32_MAX &&
           (caps.currentExtent.width != sc_ext.width || caps.currentExtent.height != sc_ext.height);
}

#ifndef _WIN32
/* the window's surface went away (Android: app in the background, a new native window on resume) */
static void surface_recreate(void) {
    dev_idle();
    for (uint32_t i = 0; i < 8; i++) if (sc_view[i]) { vkDestroyImageView(dev, sc_view[i], 0); sc_view[i] = 0; }
    if (swapchain) { vkDestroySwapchainKHR(dev, swapchain, 0); swapchain = 0; }
    if (surface) vkDestroySurfaceKHR(inst, surface, 0);
    surface = 0;
    if (!SDL_Vulkan_CreateSurface((SDL_Window *)g_hwnd, inst, NULL, &surface)) {
        LOG("[gpu] SDL_Vulkan_CreateSurface (recreate): %s\n", SDL_GetError());
        surface = 0;
        return;
    }
    swapchain_create();
    LOG("[gpu] surface recreated\n");
}
#endif

static Surface *last_present;   /* the in-game menu re-presents it (gpu_menu_present) */
static const uint8_t *menu_px;  /* menu panel to copy over the frame, RGBA */
static int menu_w, menu_h;

/* Supersampling: one linear blit reads 2x2 texels per pixel, so above 2x it would skip some. Halves the frame (each
 * axis on its own) until it is at most twice the output; returns the image to blit (TRANSFER_SRC) and its size. */
static Img *downsample(VkCommandBuffer cb, Surface *s, int dw, int dh, int *cw, int *ch);

/* Display gamma (gamma.frag): the image about to be shown goes through the guest's gamma ramp (nv2a.c g_gamma, the
 * DAC palette D3D SetGammaRamp writes; RC's Brightness option). Identity ramps cost nothing. RC_GAMMA=0 turns it off. */
extern uint8_t g_gamma[768];
extern volatile uint32_t g_gamma_gen;
volatile float g_brightness = -1;   /* RC_BRIGHTNESS (read once), the F1 menu changes it */
float gpu_brightness(void) {
    if (g_brightness < 0) { const char *e = getenv("RC_BRIGHTNESS"); float v = e ? (float)atof(e) : 1.f; g_brightness = v < 0.3f || v > 3.f ? 1.f : v; }
    return g_brightness;
}
static Img gm_img, gm_lut;
static int gm_w, gm_h, gm_failed;
static uint32_t gm_gen;
static VkPipeline gm_pipe;
static Img *gamma_pass(VkCommandBuffer cb, Frame *f, Img *src, int w, int h) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("RC_GAMMA"); off = e && *e == '0'; }
    /* RC_BRIGHTNESS=<0.5..1.5> (launcher, F1 menu): a display gamma on top of the game's ramp (1 = as the Xbox showed it) */
    float bright = gpu_brightness();
    if (off || gm_failed || (!g_gamma_gen && bright == 1.f)) return src;
    end_rendering();
    if (!fx_pl && !fx_init()) { gm_failed = 1; return src; }
    if (!gm_pipe) {
        gm_pipe = fx_pipeline(VK_FORMAT_R8G8B8A8_UNORM, spv_gamma_frag, sizeof spv_gamma_frag);
        if (!gm_pipe || !img_create(&gm_lut, 256, 1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            gm_failed = 1;
            LOG("[gpu] gamma pass unavailable\n");
            return src;
        }
    }
    if (!gm_img.img || gm_w != w || gm_h != h) {
        img_destroy_later(&gm_img);
        if (!img_create(&gm_img, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            gm_failed = 1;
            return src;
        }
        gm_w = w; gm_h = h;
    }
    static float gm_bright = -1;
    uint32_t gen = g_gamma_gen + 1;   /* never 0: a brightness-only LUT uploads too */
    if (gen != gm_gen || bright != gm_bright) {
        gm_bright = bright;
        VkDeviceSize o;
        uint8_t *p = ring_alloc(&f->stage, 1024, 16, &o);
        if (!p) return src;
        for (int i = 0; i < 256; i++)
            for (int ch = 0; ch < 3; ch++) {
                float v = g_gamma[i * 3 + ch] / 255.f;
                if (bright != 1.f) v = powf(v, 1.f / bright);
                p[i * 4 + ch] = (uint8_t)(v * 255.f + 0.5f);
            }
        for (int i = 0; i < 256; i++) p[i * 4 + 3] = 255;
        barrier(cb, &gm_lut, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy rg = {o, 256, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {256, 1, 1}};
        vkCmdCopyBufferToImage(cb, f->stage.buf, gm_lut.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        static int logged;
        if (logged++ < 4)
            LOG("[gpu] gamma ramp: R %u %u %u %u %u  G %u %u %u  B %u %u %u (0, 64, 128, 192, 255)\n", g_gamma[0], g_gamma[64 * 3],
                g_gamma[128 * 3], g_gamma[192 * 3], g_gamma[255 * 3], g_gamma[64 * 3 + 1], g_gamma[128 * 3 + 1], g_gamma[255 * 3 + 1],
                g_gamma[64 * 3 + 2], g_gamma[128 * 3 + 2], g_gamma[255 * 3 + 2]);
        gm_gen = gen;
    }
    barrier(cb, &gm_lut, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, &gm_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkDescriptorImageInfo t[3] = {{fx_linear, src->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                  {fx_linear, gm_lut.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                  {fx_linear, gm_lut.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkRect2D area = {{0, 0}, {(uint32_t)w, (uint32_t)h}};
    if (!fx_pass(gm_pipe, gm_img.view, w, h, area, 0, t)) return src;
    barrier(cb, &gm_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(cb, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    return &gm_img;
}

static Img *downsample(VkCommandBuffer cb, Surface *s, int dw, int dh, int *cw, int *ch) {
    static struct { Img im; int w, h; } ds[4];
    Img *src = &s->color;
    *cw = s->hw; *ch = s->hh;
    for (int i = 0; i < 4 && (*cw > 2 * dw || *ch > 2 * dh); i++) {
        int w = *cw > 2 * dw ? (*cw + 1) / 2 : *cw, h = *ch > 2 * dh ? (*ch + 1) / 2 : *ch;
        if (!ds[i].im.img || ds[i].w != w || ds[i].h != h) {
            img_destroy_later(&ds[i].im);
            if (!img_create(&ds[i].im, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) break;
            ds[i].w = w; ds[i].h = h;
            LOG("[gpu] downsample step %d: %dx%d to %dx%d (shown at %dx%d)\n", i, *cw, *ch, w, h, dw, dh);
        }
        barrier(cb, &ds[i].im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {*cw, *ch, 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {w, h, 1}}};
        vkCmdBlitImage(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ds[i].im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &bl, VK_FILTER_LINEAR);
        barrier(cb, &ds[i].im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        src = &ds[i].im;
        *cw = w; *ch = h;
    }
    return src;
}

/* The whole picture's last passes: src (w x h) -> dw x dh, upscaled (easu.frag or nis.frag, RC_UPSCALE) and through
 * picture.frag. Returns an image of dw x dh in TRANSFER_SRC, or src when there is nothing to do or a step failed. */
static int pic_img(Img *im, int *iw, int *ih, int w, int h) {
    if (im->img && *iw == w && *ih == h) return 1;
    img_destroy_later(im);
    memset(im, 0, sizeof *im);
    *iw = *ih = 0;
    if (!img_create(im, (uint32_t)w, (uint32_t)h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    *iw = w; *ih = h;
    return 1;
}
static int nis_lut(VkCommandBuffer cb, Frame *f, Img *lut) {   /* nis.h's two filter tables, 4 x 64 texels */
    VkDeviceSize o;
    float *p = ring_alloc(&f->stage, 64 * 64, 16, &o);
    if (!p || !img_create(lut, 4, 64, 1, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    for (int i = 0; i < 64; i++) { memcpy(p + i * 16, kNisCoefScale[i], 32); memcpy(p + i * 16 + 8, kNisCoefUsm[i], 32); }
    barrier(cb, lut, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy rg = {o, 4, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {4, 64, 1}};
    vkCmdCopyBufferToImage(cb, f->stage.buf, lut->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    barrier(cb, lut, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}
static int pic_run(VkCommandBuffer cb, Frame *f, VkPipeline pipe, Img *src, VkImageView lut, Img *dst, int w, int h, const float k[12]) {
    VkDeviceSize uoff;
    FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &uoff);
    if (!u) return 0;
    float ub[20] = {0};
    memcpy(ub, k, 12 * sizeof(float));
    float *rt = pipe == pic_nis ? ub + 12 : ub + 8;   /* nis.frag has one more vec4 of constants */
    rt[0] = (float)w; rt[1] = (float)h; rt[2] = 1.f / (float)w; rt[3] = 1.f / (float)h;
    memcpy(u, ub, sizeof ub);
    barrier(cb, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkDescriptorImageInfo t[3] = {{fx_linear, src->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                  {blit_sampler, lut ? lut : src->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                  {blit_sampler, lut ? lut : src->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkRect2D area = {{0, 0}, {(uint32_t)w, (uint32_t)h}};
    return fx_pass(pipe, dst->view, w, h, area, uoff, t);
}
static Img *picture_pass(VkCommandBuffer cb, Frame *f, Img *src, int w, int h, int dw, int dh, int *cw, int *ch) {
    static Img big, fin, lut;
    static int bw, bh, fw, fh, failed, said = -1;
    *cw = w; *ch = h;
    if (pic_gen != g_set_gen) picture_read();
    int up = up_ratio > 0 && !up_mode && (float)dh > (float)h * 1.02f, look = pic_pp[0] > 0 || pic_pp[2] > 0 || pic_pp[5] != 0 || pic_pp[6] != 0 || pic_pp[7] > 0;
    if (failed || (!up && !look) || dw < 16 || dh < 16) return src;
    end_rendering();
    if (!fx_pl && !fx_init()) { failed = 1; return src; }
    if (!pic_last) {
        pic_last = fx_pipeline(VK_FORMAT_R8G8B8A8_UNORM, spv_picture_frag, sizeof spv_picture_frag);
        pic_easu = fx_pipeline(VK_FORMAT_R8G8B8A8_UNORM, spv_easu_frag, sizeof spv_easu_frag);
        pic_nis = fx_pipeline(VK_FORMAT_R8G8B8A8_UNORM, spv_nis_frag, sizeof spv_nis_frag);
        if (!pic_last || !pic_easu || !pic_nis) { failed = 1; LOG("[gpu] picture filters unavailable\n"); return src; }
    }
    if (!pic_img(&fin, &fw, &fh, dw, dh)) { failed = 1; return src; }
    float k[12] = {0};
    Img *in = src;
    if (up) {
        if (!pic_img(&big, &bw, &bh, dw, dh) || (up_nis && !lut.img && !nis_lut(cb, f, &lut))) { failed = 1; return src; }
        if (up_nis) nis_config(0.4f + 0.4f * pic_pp[0], k);   /* 0.4 with sharpening off, up to 0.8 (NVIDIA's default: 0.5) */
        if (!pic_run(cb, f, up_nis ? pic_nis : pic_easu, src, up_nis ? lut.view : 0, &big, dw, dh, k)) return src;
        in = &big;
    }
    if (said != (up ? 1 + up_nis : 0)) {
        said = up ? 1 + up_nis : 0;
        LOG("[gpu] picture: %s, %dx%d shown at %dx%d\n", !up ? "filters only" : up_nis ? "NIS" : "FSR 1", w, h, dw, dh);
    }
    memcpy(k, pic_pp, sizeof pic_pp);
    k[1] = up ? 1.f + (float)up_nis : 0.f;
    k[8] = k[9] = k[10] = k[11] = 0;
    if (!pic_run(cb, f, pic_last, in, 0, &fin, dw, dh, k)) return src;
    barrier(cb, &fin, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    *cw = dw; *ch = dh;
    return &fin;
}

/* PVIDEO overlay (XMV movies): the YUY2 frame the guest queued, converted on the CPU and blitted over the presented
 * surface at the overlay's output rectangle (guest pixels, scaled to the surface's host size). */
static Img ov_img;
static uint32_t ov_w, ov_h;
static void overlay_draw(VkCommandBuffer cb, Frame *f, Surface *s) {
    NvOverlay o;
    if (!s || !nv2a_overlay(&o)) return;
    if (o.w > 2048 || o.h > 2048 || o.pitch < o.w * 2) return;
    Img *pic = hd_movie(cb, o.addr, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &o, 0, 0, 0);
    uint32_t pw = pic ? mv_w : o.w, ph = pic ? mv_h : o.h;
    if (!pic) {
        if (ov_w != o.w || ov_h != o.h) {
            if (ov_img.img) img_destroy_later(&ov_img);
            memset(&ov_img, 0, sizeof ov_img);
            if (!img_create(&ov_img, o.w, o.h, 1, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
                ov_w = ov_h = 0;
                return;
            }
            ov_w = o.w; ov_h = o.h;
        }
        VkDeviceSize off;
        uint8_t *p = ring_alloc(&f->stage, (VkDeviceSize)o.w * o.h * 4, 16, &off);
        if (!p) return;
        for (uint32_t y = 0; y < o.h; y++) {   /* YUY2 (BT.601 video range): Y0 U Y1 V per pixel pair */
            const uint8_t *q = g_mem + o.addr + (size_t)y * o.pitch;
            uint8_t *d = p + (size_t)y * o.w * 4;
            for (uint32_t x = 0; x < o.w; x += 2, q += 4) {
                int u = q[1] - 128, v = q[3] - 128;
                int rr = 409 * v, gg = -100 * u - 208 * v, bb = 516 * u;
                for (int k = 0; k < 2 && x + k < o.w; k++) {
                    int c = 298 * ((k ? q[2] : q[0]) - 16) + 128;
                    int r = (c + rr) >> 8, g = (c + gg) >> 8, b = (c + bb) >> 8;
                    uint8_t *e = d + (x + k) * 4;
                    e[0] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
                    e[1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
                    e[2] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
                    e[3] = 255;
                }
            }
        }
        barrier(cb, &ov_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy rg = {off, o.w, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {o.w, o.h, 1}};
        vkCmdCopyBufferToImage(cb, f->stage.buf, ov_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        barrier(cb, &ov_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        pic = &ov_img;
    }
    barrier(cb, &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    uint32_t ow = o.ow ? o.ow : (uint32_t)s->w, oh = o.oh ? o.oh : (uint32_t)s->h;
    float sx = (float)s->hw / s->w, sy = (float)s->hh / s->h;
    int x0 = (int)(o.ox * sx), y0 = (int)(o.oy * sy), x1 = (int)((o.ox + ow) * sx), y1 = (int)((o.oy + oh) * sy);
    if (x1 > s->hw) x1 = s->hw;
    if (y1 > s->hh) y1 = s->hh;
    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int)pw, (int)ph, 1}},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{x0, y0, 0}, {x1, y1, 1}}};
    vkCmdBlitImage(cb, pic->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &bl, VK_FILTER_LINEAR);
}

/* ---- HDR ---- */
static void hdr_levels(void) {
    if (hdr.gen != g_set_gen) {
        const char *e = getenv("RC_HDR"), *w = getenv("RC_HDRWHITE"), *h = getenv("RC_HDRHL"), *pk = getenv("RC_HDRPEAK");
        hdr.want = e && (*e == '1' || *e == '2'); hdr.force = e && *e == '2';
        hdr.set_white = w ? (float)atof(w) : 0; hdr.set_peak = pk ? (float)atof(pk) : 0;
        hdr.hl = h && *h ? atoi(h) : 1;
        hdr.gen = g_set_gen; hdr.tick = 0; hdr.refused = 0;
    }
    float white = hdr.set_white >= 40 ? hdr.set_white : hdr.disp_on && hdr.disp_white >= 40 ? hdr.disp_white : 200;
    float peak = hdr.set_peak >= 80 ? hdr.set_peak : hdr.disp_on && hdr.disp_peak >= 80 ? hdr.disp_peak : 400;
    if (peak < white) peak = white;
    hdr.paper = white;
    hdr.peak = hdr.hl <= 0 ? white : hdr.hl == 1 ? white + 0.5f * (peak - white) : peak;
    hdr.knee = hdr.hl >= 2 ? 0.55f : 0.65f;
}
/* before a frame is presented: HDR on or off as the setting and the screen say */
static void hdr_check(void) {
#ifndef __ANDROID__
    hdr_levels();
    if ((!hdr.want && !hdr.on) || !has_colorspace) return;   /* off (the default): the screen is not asked */
    if (hdr.want && hdr.tick++ % 120 == 0) {
        int was = hdr.disp_on;
#ifdef _WIN32
        extern int hdr_screen(HWND wnd, float *peak, float *white);
        hdr.disp_on = hdr_screen(g_hwnd, &hdr.disp_peak, &hdr.disp_white);
#else
        hdr.disp_on = 1;   /* not asked here: the surface offers scRGB or it does not */
#endif
        if (was != hdr.disp_on) hdr.refused = 0;
        hdr_levels();
    }
    int on = hdr.want && !hdr.refused && (hdr.disp_on || hdr.force);
    if (on == hdr.on || !surface) return;
    hdr.on = on;
    dev_idle();
    swapchain_create();   /* clears hdr.on when the surface has no such format */
    if (hdr.on == on)
        LOG("[hdr] %s: paper white %.0f nits, highlights up to %.0f (screen: HDR %d, peak %.0f, SDR white %.0f)\n", on ? "on" : "off", hdr.paper, hdr.peak,
            hdr.disp_on, hdr.disp_peak, hdr.disp_white);
#endif
}
static Img hdr_sdr;   /* the window's picture before the conversion */
static int hdr_w, hdr_h;
/* hdr_sdr (TRANSFER_DST) -> the window's image (TRANSFER_DST), which is left in COLOR_ATTACHMENT; 0 = failed */
static int hdr_pass(VkCommandBuffer cb, Frame *f, uint32_t img) {
    static VkPipeline pipe;
    if (!fx_pl && !fx_init()) return 0;
    if (!pipe && !(pipe = fx_pipeline(VK_FORMAT_R16G16B16A16_SFLOAT, spv_hdr_frag, sizeof spv_hdr_frag))) return 0;
    VkDeviceSize uoff;
    FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &uoff);
    if (!u || !sc_view[img]) return 0;
    memset(u, 0, sizeof *u);
    u->proj[0] = hdr.paper / 80; u->proj[1] = world_drawn ? hdr.peak / hdr.paper - 1 : 0; u->proj[2] = hdr.knee;
    barrier(cb, &hdr_sdr, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    raw_barrier(cb, sc_img[img], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkDescriptorImageInfo d = {blit_sampler, hdr_sdr.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, t[3] = {d, d, d};
    VkRect2D area = {{0, 0}, sc_ext};
    fx_pass(pipe, sc_view[img], (int)sc_ext.width, (int)sc_ext.height, area, uoff, t);
    return 1;
}
static float half_float(uint16_t h) {
    int e = (h >> 10) & 31;
    float m = (float)(h & 1023), v = e == 0 ? ldexpf(m, -24) : e == 31 ? 65504.0f : ldexpf(m + 1024, e - 25);
    return h & 0x8000 ? -v : v;
}

static VkResult sc_acquire(VkSemaphore s, uint32_t *img) {
#ifdef _WIN32
    if (fg_on_amd()) return FG.fn.pOutAcquireNextImageKHR(dev, swapchain, 1000000000ull, s, 0, img);
#endif
    return vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, s, 0, img);
}
static VkResult sc_present(const VkPresentInfoKHR *pi) {
#ifdef _WIN32
    if (fg_on_amd()) return fg_present(pi);
#endif
    return vkQueuePresentKHR(queue, pi);
}
static int fg_kind(void) {
#ifdef _WIN32
    if (g_fg == 4 && sl_can(SL_FG)) return 4;
    return fg_wanted();
#else
    return 0;
#endif
}
/* the surface, through the filters of the whole picture, into the window's picture win (TRANSFER_DST) at dx, dy, dw x dh */
static void picture_to(VkCommandBuffer cb, Frame *f, Surface *s, VkImage win, int dx, int dy, int dw, int dh) {
    int cw, ch;
    Img *pic = gamma_pass(cb, f, downsample(cb, s, dw, dh, &cw, &ch), cw, ch), *shown = picture_pass(cb, f, pic, cw, ch, dw, dh, &cw, &ch);
    barrier(cb, shown, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {cw, ch, 1}},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{dx, dy, 0}, {dx + dw, dy + dh, 1}}};
    vkCmdBlitImage(cb, shown->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, win, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
}
/* frame generation: the same picture without the HUD in fg_hud, the HUD in fg_ui, vectors and depth in the window's size */
static int fg_picture(VkCommandBuffer cb, Frame *f, Surface *s, int dx, int dy, int dw, int dh) {
    if (!fg_images((int)sc_ext.width, (int)sc_ext.height)) return 0;
    barrier(cb, &fg_hud, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = {{0, 0, 0, 1}};
    VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, fg_hud.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
    raw_barrier(cb, fg_hud.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    Surface t = *s;
    t.color = fg_scene;
    barrier(cb, &t.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    picture_to(cb, f, &t, fg_hud.img, dx, dy, dw, dh);
    fg_scene = t.color;
    barrier(cb, &fg_hud, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return fg_layer(cb, f, s, dx, dy, dw, dh) && fg_map(cb, f, dx, dy, dw, dh);
}

/* for the in-game menu: what works here. 0 = AMD FSR 3, 1 = NVIDIA DLSS, 2 = NVIDIA Reflex, 3 = frame generation, 4 = NVIDIA's frame
 * generation (only when the game was started with it), 5 = now smoothing edges over several frames (no MSAA and FXAA then) */
int gpu_can(int what) {
#ifdef _WIN32
    switch (what) {
    case 0: return ffx_load();
    case 1: return sl_can(SL_DLSS);
    case 2: return sl_can(SL_REFLEX);
    case 3: return fg_queues && !fg_failed && !hdr.on && (!fg_hz || fg_hz >= 100);
    case 4: return sl_can(SL_FG);
    }
#endif
    if (what == 6) return has_rt && !rt_failed;
    return what == 5 && up_mode != 0;
}

static void submit_and_present(Surface *s) {
    Frame *f = &frames[fi];
    int fg_ok = 0; float fg_jx = 0, fg_jy = 0;
    end_rendering();
#ifdef _WIN32
    sl_mark(1);
#endif
    hdr_check();
    if (fg_kind() != sc_fg && surface) { dev_idle(); swapchain_create(); }
    uint32_t img = UINT32_MAX;
#ifndef _WIN32
    if (linux_surface_lost) { linux_surface_lost = 0; linux_window_resized = 0; surface_recreate(); }
    if (linux_window_resized) {   /* Wayland may never report OUT_OF_DATE after a resize or fullscreen toggle */
        linux_window_resized = 0;
        dev_idle();
        swapchain_create();
    }
#endif
    uint64_t ta = sched_now_100ns();
    VkResult ar = swapchain && surface ? sc_acquire(f->acquired, &img) : VK_ERROR_OUT_OF_DATE_KHR;
    st_wait[1] += (double)(sched_now_100ns() - ta) / 1e4;
#ifndef _WIN32
    if (ar == VK_ERROR_SURFACE_LOST_KHR) { linux_surface_lost = 1; img = UINT32_MAX; } else
#endif
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) { if (surface) { dev_idle(); swapchain_create(); } img = UINT32_MAX; }
    else if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) img = UINT32_MAX;
    VkCommandBuffer cb = f->cmd;
    overlay_draw(cb, f, s);
    VkImage win = img != UINT32_MAX ? sc_img[img] : 0;   /* the image the picture is put together in: the window's own, or hdr_sdr */
    if (img != UINT32_MAX && hdr.on && pic_img(&hdr_sdr, &hdr_w, &hdr_h, (int)sc_ext.width, (int)sc_ext.height)) win = hdr_sdr.img;
    int conv = img != UINT32_MAX && win == hdr_sdr.img;
    if (img != UINT32_MAX) {
        raw_barrier(cb, sc_img[img], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (conv) barrier(cb, &hdr_sdr, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue black = {{0, 0, 0, 1}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, win, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
        if (s) {
            barrier(cb, &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            /* letterbox the guest surface's aspect into the window; widescreen frames are 16:9 anamorphic (4/3 wider
             * than their pixels); RC_ASPECT=stretch fills the window */
            static int stretch = -1, bars;
            if (stretch < 0) {
                const char *e = getenv("RC_ASPECT");
                stretch = e && !strcmp(e, "stretch");
                bars = e && !strcmp(e, "bars");
            }
            /* a 720 pixel wide surface covers the same screen as a 640 one (narrower pixels) */
            float sa = (float)(s->w == 720 ? 640 : s->w) / s->h * (rc_widescreen() ? 4.0f / 3.0f : 1.0f), wa = (float)sc_ext.width / sc_ext.height;
            {   /* fill the window: the next frames are rendered for its shape (g_wide_kx / ky) */
                float base = rc_widescreen() ? 16.f / 9.f : 4.f / 3.f, kx = 1.f, ky = 1.f;
                if (!stretch && !bars && sc_ext.width && sc_ext.height) {
                    if (wa > base * 1.01f) kx = wa / base > 4.f ? 4.f : wa / base;
                    else if (wa < base / 1.01f) ky = base / wa > 2.f ? 2.f : base / wa;
                }
                if (kx != g_wide_kx || ky != g_wide_ky) LOG("[gpu] display %ux%u: field of view x%.3f horizontal, x%.3f vertical\n", sc_ext.width, sc_ext.height, kx, ky);
                sa *= g_wide_kx / g_wide_ky;   /* this frame was rendered with the previous factors */
                g_wide_kx = kx; g_wide_ky = ky;
                g_disp_w = s->w; g_disp_h = s->h;
            }
            int dw = (int)sc_ext.width, dh = (int)sc_ext.height;
            if (stretch) {}
            else if (wa > sa) dw = (int)(dh * sa + 0.5f); else dh = (int)(dw / sa + 0.5f);
            int dx = ((int)sc_ext.width - dw) / 2, dy = ((int)sc_ext.height - dh) / 2;
            pic_lines = dh; pic_cols = dw;
            int ok = sc_fg && fg_scene_ok && !menu_px && fg_in_chain(s->addr) && !conv;
            if (ok && fg_taken != (int)s->addr) fg_take(s);   /* no HUD in this frame */
            barrier(cb, &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            if (ok && fg_images((int)sc_ext.width, (int)sc_ext.height)) {   /* fg_layer reads it again: the window's own image may not allow that */
                barrier(cb, &fg_full, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                vkCmdClearColorImage(cb, fg_full.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
                raw_barrier(cb, fg_full.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                picture_to(cb, f, s, fg_full.img, dx, dy, dw, dh);
                barrier(cb, &fg_full, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {sc_ext.width, sc_ext.height, 1}};
                vkCmdCopyImage(cb, fg_full.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, win, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
            } else { ok = 0; picture_to(cb, f, s, win, dx, dy, dw, dh); }
            fg_ok = ok && fg_scene_ok && fg_picture(cb, f, s, dx, dy, dw, dh);
            fg_jx = mo_jx * (float)dw / (float)(mo_wh[0] ? mo_wh[0] : 1); fg_jy = mo_jy * (float)dh / (float)(mo_wh[1] ? mo_wh[1] : 1);
            static int view = -1;
            if (view < 0) { const char *e = getenv("RC_FGVIEW"); view = e ? atoi(e) : 0; }
            if (view >= 2 && fg_ok) {
                Img *vi = view == 3 ? &fg_ui : &fg_hud;
                barrier(cb, vi, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {sc_ext.width, sc_ext.height, 1}};
                vkCmdCopyImage(cb, vi->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, win, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
                barrier(cb, vi, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
        if (menu_px) {   /* in-game menu panel (menu.c), centered, opaque */
            int w = menu_w < (int)sc_ext.width ? menu_w : (int)sc_ext.width;
            int h = menu_h < (int)sc_ext.height ? menu_h : (int)sc_ext.height;
            VkDeviceSize off;
            uint8_t *p = ring_alloc(&f->stage, (VkDeviceSize)menu_w * menu_h * 4, 16, &off);
            if (p) {
                int bgr = sc_fmt == VK_FORMAT_B8G8R8A8_UNORM || sc_fmt == VK_FORMAT_B8G8R8A8_SRGB;
                for (int i = 0; i < menu_w * menu_h; i++) {
                    const uint8_t *q = menu_px + (size_t)i * 4;
                    uint8_t *d = p + (size_t)i * 4;
                    d[0] = bgr ? q[2] : q[0]; d[1] = q[1]; d[2] = bgr ? q[0] : q[2]; d[3] = 255;
                }
                VkBufferImageCopy rg = {off, (uint32_t)menu_w, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                        {((int)sc_ext.width - w) / 2, ((int)sc_ext.height - h) / 2, 0}, {(uint32_t)w, (uint32_t)h, 1}};
                vkCmdCopyBufferToImage(cb, f->stage.buf, win, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            }
        }
    }
    /* RC_SHOT=N: every N frames, read the presented surface back and write out/shot_<frame>.ppm (debug) */
    static Ring shot;
    if (shot_every < 0) { const char *e = getenv("RC_SHOT"); shot_every = e ? atoi(e) : 0; }
    static uint32_t shot_from, shot_to = UINT32_MAX;   /* RC_SHOTRANGE=<first>,<last> frame (debug) */
    static int range_init;
    if (!range_init++) { const char *r = getenv("RC_SHOTRANGE"); if (r) sscanf(r, "%u,%u", &shot_from, &shot_to); }
    int shoot = (s && g_cap_shoot) || (s && shot_every > 0 && frame_no >= shot_from && frame_no <= shot_to &&
                (frame_no % (uint32_t)shot_every == 0 || (hd_shot_ab > 0 && frame_no % (uint32_t)shot_every == 1)));
    int out = shot_out && img != UINT32_MAX, shw = out ? (int)sc_ext.width : s ? s->hw : 0;
    int shh = out ? (int)sc_ext.height : s ? s->hh : 0;
    int deep = out && sc_fmt == VK_FORMAT_R16G16B16A16_SFLOAT;   /* 16-bit float pixels */
    if (shoot) {
        VkDeviceSize need = (VkDeviceSize)shw * shh * (deep ? 12 : 4);   /* deep: the SDR picture behind it, to compare */
        if (shot.size < need) {
            if (shot.buf) { vkDestroyBuffer(dev, shot.buf, 0); vkFreeMemory(dev, shot.mem, 0); memset(&shot, 0, sizeof shot); }
            if (!ring_create(&shot, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) shoot = 0;
        }
        if (shoot) {
            VkBufferImageCopy rg = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)shw, (uint32_t)shh, 1}};
            if (!out) {   /* the window's image: below, with the touch controls */
                barrier(cb, &s->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                vkCmdCopyImageToBuffer(cb, s->color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.buf, 1, &rg);
            }
        }
    }
    if (img != UINT32_MAX) {
        int drawn = conv ? hdr_pass(cb, f, img) : 0;
        if (!drawn) drawn = touch_draw(cb, img);
        VkImageLayout lay = drawn ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        if (shoot && out) {
            VkBufferImageCopy rg = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)shw, (uint32_t)shh, 1}};
            raw_barrier(cb, sc_img[img], lay, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vkCmdCopyImageToBuffer(cb, sc_img[img], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.buf, 1, &rg);
            if (deep && conv) {
                rg.bufferOffset = (VkDeviceSize)shw * shh * 8;
                barrier(cb, &hdr_sdr, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                vkCmdCopyImageToBuffer(cb, hdr_sdr.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.buf, 1, &rg);
            }
            lay = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
#ifdef _WIN32
        if (sc_fg == 1) fg_prepare(cb, fg_ok, fg_jx, fg_jy);
        else if (sc_fg == 4) {
            const uint32_t ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            SlImage im[4]; SlCamera k;
            memset(im, 0, sizeof im); memset(&k, 0, sizeof k);
            if (fg_ok) {
                im[0] = (SlImage){(void *)fg_hud.img, (void *)fg_hud.view, (uint32_t)sc_fmt, ro, use, sc_ext.width, sc_ext.height};
                im[1] = (SlImage){(void *)mo_img.img, (void *)mo_img.view, VK_FORMAT_R16G16_SFLOAT, ro, use, (uint32_t)mo_wh[0], (uint32_t)mo_wh[1]};
                im[2] = (SlImage){(void *)fg_depth->img, (void *)fg_depth->view, VK_FORMAT_R32_SFLOAT, ro, use, (uint32_t)mo_wh[0], (uint32_t)mo_wh[1]};
                im[3] = (SlImage){(void *)fg_ui.img, (void *)fg_ui.view, (uint32_t)sc_fmt, ro, use, sc_ext.width, sc_ext.height};
                up_camera(&k, fg_proj, (float)fg_gw, (float)fg_gh, mo_wh[0], mo_wh[1]);
            }
            sl_fg_frame(cb, im, &k, fg_ok, 1, sc_ext.width, sc_ext.height, (uint32_t)sc_fmt, sc_count);
        }
#endif
        /* AMD's swap chain hands out plain images and wants them readable by shaders */
        raw_barrier(cb, sc_img[img], lay, sc_fg == 1 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    vkEndCommandBuffer(f->up);
    vkEndCommandBuffer(cb);
    VkCommandBuffer cbs[2] = {f->up, cb};
    VkPipelineStageFlags wst = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 2; si.pCommandBuffers = cbs;
    if (img != UINT32_MAX) {
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &f->acquired; si.pWaitDstStageMask = &wst;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &sc_done[img];
    }
    VkResult sr = q_submit(1, &si, f->fence);
    if (sr != VK_SUCCESS) { LOG("[gpu] vkQueueSubmit failed %d\n", sr); gpu_ok = -1; return; }
    if (shoot) {
        uint64_t t_shot = sched_now_100ns();
        q_idle();
        char path[192];
        const char *pre = getenv("RC_SHOTPREFIX");   /* RC_SHOTPREFIX=<path prefix>: default out/shot_ */
        snprintf(path, sizeof path, "%s%05u.ppm", pre && *pre && strlen(pre) < 160 ? pre : "out/shot_", frame_no);
        FILE *fp = fopen(path, "wb");
        if (fp) {
            int bgr = out && sc_fmt == VK_FORMAT_B8G8R8A8_UNORM;
            fprintf(fp, "P6 %d %d 255\n", shw, shh);
            /* HDR: back to SDR at paper white (what is brighter clips), so it compares with the SDR picture; levels to the log */
            if (deep) {
                float top = 0; double sum = 0; int above = 0, off = 0;
                const uint8_t *sdr = shot.map + (size_t)shw * shh * 8;
                for (int i = 0; i < shw * shh; i++) {
                    uint16_t q[4]; memcpy(q, shot.map + (size_t)i * 8, 8);
                    uint8_t rgb[3];
                    float m = 0;
                    for (int c = 0; c < 3; c++) {
                        float v = half_float(q[c]) * 80;
                        if (v > m) m = v;
                        v = powf(v / hdr.paper, 1 / 2.2f);
                        rgb[c] = (uint8_t)((v < 0 ? 0 : v > 1 ? 1 : v) * 255 + 0.5f);
                        int d = abs((int)rgb[c] - (int)sdr[(size_t)i * 4 + c]);
                        if (conv && d > off) off = d;
                    }
                    if (m > top) top = m;
                    sum += m; above += m > hdr.paper * 1.01f;
                    fwrite(rgb, 1, 3, fp);
                }
                LOG("[hdr] frame %u: brightest %.0f nits, mean %.1f, above paper white %.2f%%, furthest from the SDR picture %d of 255\n",
                    frame_no, top, sum / (shw * shh), above * 100.0 / (shw * shh), off);
            } else
            for (int i = 0; i < shw * shh; i++) {
                const uint8_t *q = shot.map + i * 4;
                uint8_t rgb[3] = {q[bgr ? 2 : 0], q[1], q[bgr ? 0 : 2]};
                fwrite(rgb, 1, 3, fp);
            }
            fclose(fp);
            LOG("[gpu] screenshot %s (%u draws)\n", path, g_draw_idx);
        }
        sched_pause_add(sched_now_100ns() - t_shot);   /* the game does not see it: shots of frames in a row are neighbours */
    }
    if (img != UINT32_MAX) {
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, 0, 1, &sc_done[img], 1, &swapchain, &img, 0};
        uint64_t tp = sched_now_100ns();
#ifdef _WIN32
        sl_mark(2);
#endif
        VkResult pr = sc_present(&pi);
#ifdef _WIN32
        sl_mark(3);
#endif
        st_wait[2] += (double)(sched_now_100ns() - tp) / 1e4;
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || (pr == VK_SUBOPTIMAL_KHR && surface_changed())) {
            dev_idle();
            swapchain_create();
        }
#ifndef _WIN32
        if (pr == VK_ERROR_SURFACE_LOST_KHR) linux_surface_lost = 1;
#endif
    }
    if (!menu_px) world_drawn = 0;   /* the in-game menu shows the last frame again */
    fi = (fi + 1) % FRAMES;
    frame_begin();
#ifdef _WIN32
    sl_frame();
#endif
}

/* the in-game menu changed the render scale: drop every surface, the next frame makes them again (the game redraws
 * all of them each frame). Called right after a submit, so the new command buffer uses none of them yet. */
static void scale_apply(float want) {
    dev_idle();
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < n_rts_[k]; i++) img_destroy_later(&rts_[k][i].color);
        for (int i = 0; i < n_zss_[k]; i++) {
            if (zss_[k][i].dview) vkDestroyImageView(dev, zss_[k][i].dview, 0);
            img_destroy_later(&zss_[k][i].depth);
        }
        n_rts_[k] = n_zss_[k] = 0;
    }
    memset(rts_, 0, sizeof rts_);
    memset(zss_, 0, sizeof zss_);
    cur_rt = r_rt = fx_rt = ms_rt = last_present = last_fb = NULL;
    cur_zs = r_zs = fx_zs = NULL;
    LOG("[gpu] render scale %.3f -> %.3f\n", (double)scale_small, (double)want);
    g_scale = scale_small = want;
    scale_full = up_mode ? up_full() : want;
    if (up_mode) LOG("[up] full size: render scale %.3f\n", (double)scale_full);
    rt_set = up_go = 0;
}

static double st_busy[2]; static uint32_t st_busy_n[2];
static void flip_impl(uint32_t addr) {
    if (!ready()) return;
    extern uint64_t g_flip_exit;
    if (g_flip_exit) { st_busy[frame_no & 1] += (double)(sched_now_100ns() - g_flip_exit) / 1e4; st_busy_n[frame_no & 1]++; }
#ifdef __ANDROID__
    {   /* the whole frame's CPU work must fit with room to spare: aim below the deadline */
        extern void android_frame_hint(int64_t busy_ns, int64_t target_ns);
        extern volatile int g_fps;
        if (g_flip_exit) android_frame_hint((int64_t)(sched_now_100ns() - g_flip_exit) * 100, 1000000000ll / (g_fps == 30 ? 30 : 60) * 3 / 4);
    }
#endif
    frame_no++;
    rc_setseq(frame_no);
    g_cap_shoot = 0;
    {   /* RC_CAPTURE=N: the F9 capture at frame N (scripted) */
        static int at = -1;
        if (at < 0) { const char *e = getenv("RC_CAPTURE"); at = e ? atoi(e) : 0; }
        if (at && (int)frame_no == at && !g_cap) g_cap = 1;
        static int every = -1;   /* RC_CAPTUREEVERY=N: one every N frames (from frame RC_CAPTURE on) */
        if (every < 0) { const char *e = getenv("RC_CAPTUREEVERY"); every = e ? atoi(e) : 0; }
        if (every > 0 && (int)frame_no >= at && frame_no % (uint32_t)every == 0 && !g_cap) g_cap = 1;
    }
    if (g_cap == 1) {   /* log the frame drawn next; the rest of the session's log goes to out/capture.log */
        g_cap_log_frame = frame_no;
        g_cap = 2;
        if (freopen("out/capture.log", "a", stderr)) LOG("[capture] frame %u\n", frame_no);
    }
    else if (g_cap == 2) { g_cap_shoot = 1; g_cap_log_frame = frame_no; g_cap_dbg = 1; g_cap = 3; }   /* save it; ids next */
    else if (g_cap == 3) { g_cap_shoot = 1; g_cap_log_frame = 0; g_cap_dbg = 0; g_cap = 4; }               /* save the id frame */
    else if (g_cap == 4) { g_cap = 0; LOG("[capture] done: frame %u logged, shots %u and %u\n", frame_no - 2, frame_no - 2, frame_no - 1); }
    if (frame_no % 60 == 30)   /* HD images unused for 30 s */
        for (int i = 0; i < HD_CACHE; i++)
            if (hd_imgs[i].im.img && frame_no - hd_imgs[i].last > 1800) {
                img_destroy_later(&hd_imgs[i].im);
                hd_vram -= hd_imgs[i].bytes;
            }
    if (frame_no % 60 == 0)   /* evict textures idle for 10 s */
        for (int i = 0; i < TEX_CACHE; i++)
            if (tcache[i].im.img && frame_no - tcache[i].last_frame > 600) {
                img_destroy_later(&tcache[i].im);
                tcache[i].hd = 0;
            }
    /* XDK 5659 swaps without naming the front buffer (4242 left it in 1D8C): present the surface just rendered */
    /* 1D8C = 0 (movies swap without it) is no surface: the shadow maps render to a dummy color surface at 0, so after any
     * 3D scene that one (black) was shown instead of the movie */
    note_front_buffer();
    Surface *s = addr ? find_rt(addr) : NULL;
    if (!s) s = last_fb ? last_fb : cur_rt;
    {   /* RC_FLIPLOG=1: what each flip presents (debug) */
        static int fl = -1;
        if (fl < 0) fl = getenv("RC_FLIPLOG") != NULL;
        if (fl && frame_no % 120 == 0) {
            extern volatile uint32_t g_crtc_start;
            LOG("[flip] crtc %08X frame %u addr %08X found %d cur_rt %08X %dx%d; targets:", g_crtc_start, frame_no, addr, find_rt(addr) != NULL,
                cur_rt ? cur_rt->addr : 0, cur_rt ? cur_rt->hw : 0, cur_rt ? cur_rt->hh : 0);
            for (int i = 0; i < n_rts; i++) LOG(" %08X %dx%d", rts[i].addr, rts[i].hw, rts[i].hh);
            LOG("\n");
        }
    }
    last_present = s;
    {   /* RC_FXAB=1: draws per frame, on (even) against off (odd) */
        static int ab = -1;
        static uint32_t sum[2], cnt[2];
        if (ab < 0) ab = getenv("RC_FXAB") != NULL;
        /* frame_no has just advanced: the frame drawn is frame_no - 1 */
        if (ab) { int o = (frame_no - 1) & 1; sum[o] += g_draw_idx; cnt[o]++; }
        if (ab && frame_no % 300 == 0 && cnt[0] && cnt[1]) {
            LOG("[ab] draws per frame: even (on) %.1f, odd (off) %.1f\n", sum[0] / (double)cnt[0], sum[1] / (double)cnt[1]);
            sum[0] = sum[1] = cnt[0] = cnt[1] = 0;
        }
    }
    if (fx_rt && fx_rt == s && !fx_done) {   /* no HUD this frame */
        int set = rt_set;
        fx_apply();
        if (set != rt_set) { s = cur_rt; last_present = s; }
    }
    fxl_reset();
    rt_reset();
    fx_rt = NULL; fx_zs = NULL;
    fx_nviews = fx_done = fx_kz_on = fx_hand = 0;
    ms_rt = NULL; ms_zs = NULL;
    submit_and_present(s);
    fg_scene_ok = fg_taken = 0;
    if (g_scale_req) { scale_user = (float)g_scale_req; g_scale_req = 0; }
    {
        static float seen; static int held;   /* a window being resized: wait until its size holds for 8 frames */
        float want = scale_wanted();
        held = want == seen ? held + 1 : 0;
        seen = want;
        if ((want != scale_small || up_applied != up_mode || (up_mode && scale_full != up_full())) && (held >= 8 || !up_ratio)) { up_applied = up_mode; scale_apply(want); }
        /* temporal upscaling: which set the next frame starts in, and how far its scene is shifted */
        if (!up_seen) up_go = 0;
        up_seen = 0;
        rt_set = up_mode && !up_go;
        g_scale = rt_set ? scale_full : scale_small;
        mo_jx = mo_jy = 0;
        if (up_mode && up_go) {
            static uint32_t nj;
            uint32_t k = nj++ % (uint32_t)(up_phases ? up_phases : 8) + 1;
            mo_jx = up_halton(k, 2) - 0.5f; mo_jy = up_halton(k, 3) - 0.5f;
        }
    }
    {   /* worst frame time (flip to flip) and frames over 25 ms since the last log line: stutter */
        static uint64_t last;
        uint64_t now = sched_now_100ns();
        if (last) {
            uint32_t ms10 = (uint32_t)((now - last) / 1000);   /* 0.1 ms */
            if (ms10 > st_worst) st_worst = ms10;
            if (ms10 > 250) st_slow++;
            static int hl = -1;   /* RC_HITCHLOG=1: every frame over 25 ms, with what it did (debug) */
            if (hl < 0) hl = getenv("RC_HITCHLOG") != NULL;
            if (hl && ms10 > 250)
                LOG("[hitch] frame %u: %.1f ms, new textures so far %u, pipelines %d\n", frame_no, ms10 / 10.0, st_newtex,
                    n_pipes);
        }
        last = now;
    }
    if (frame_no % 300 == 0) {
        static DWORD t0;
        DWORD t = GetTickCount();
        LOG("[gpu] busy %.2f ms per frame (even %.2f odd %.2f), waits: GPU %.2f acquire %.2f present %.2f\n", (st_busy[0] + st_busy[1]) / (st_busy_n[0] + st_busy_n[1] + 1e-9),
            st_busy[0] / (st_busy_n[0] + 1e-9), st_busy[1] / (st_busy_n[1] + 1e-9), st_wait[0] / (st_busy_n[0] + st_busy_n[1] + 1e-9),
            st_wait[1] / (st_busy_n[0] + st_busy_n[1] + 1e-9), st_wait[2] / (st_busy_n[0] + st_busy_n[1] + 1e-9));
        st_wait[0] = st_wait[1] = st_wait[2] = 0;
        st_busy[0] = st_busy[1] = 0; st_busy_n[0] = st_busy_n[1] = 0;
        LOG("[gpu] frame %u: %.1f fps, worst %.1f ms, %u slow, per frame: draws %u verts %u new textures %u, %d pipelines, "
            "%d targets\n", frame_no, t0 ? 300000.0 / (double)(t - t0) : 0.0, st_worst / 10.0, st_slow, st_draws / 300,
            st_verts / 300, st_newtex / 300, n_pipes, n_rts);
        st_draws = st_verts = st_newtex = 0;
        st_worst = st_slow = 0;
        t0 = t;
    }
}

/* ================================================================ public entry points */

static SRWLOCK gpu_lock = SRWLOCK_INIT;

void gpu_draw(int topo, const float (*v)[4], uint32_t nv, const uint32_t *idx, uint32_t ni) {
    AcquireSRWLockExclusive(&gpu_lock); draw_impl(topo, v, nv, idx, ni); ReleaseSRWLockExclusive(&gpu_lock);
}
void gpu_clear(uint32_t flags) {
    AcquireSRWLockExclusive(&gpu_lock); clear_impl(flags); ReleaseSRWLockExclusive(&gpu_lock);
}
void gpu_flip(uint32_t addr) {
    AcquireSRWLockExclusive(&gpu_lock); flip_impl(addr); ReleaseSRWLockExclusive(&gpu_lock);
}
void gpu_vblank(void) {}

/* in-game menu (menu.c): present the frozen frame with the panel (RGBA) over it */
void gpu_menu_present(const uint8_t *rgba, int w, int h) {
    AcquireSRWLockExclusive(&gpu_lock);
    if (ready() && rgba && w > 0 && h > 0) {
        menu_px = rgba; menu_w = w; menu_h = h;
        submit_and_present(last_present);
        menu_px = NULL;
    }
    ReleaseSRWLockExclusive(&gpu_lock);
}
int gpu_window_height(void) { return sc_ext.height ? (int)sc_ext.height : 720; }
#ifdef _WIN32
int plat_fullscreen_get(void) { return g_hwnd && (GetWindowLongW(g_hwnd, GWL_STYLE) & WS_POPUP) != 0; }
/* the in-game menu runs on the guest thread: the window thread does the toggle, as for F11 */
void plat_fullscreen_toggle(void) { if (g_hwnd) PostMessageW(g_hwnd, WM_APP + 1, 0, 0); }
#endif
