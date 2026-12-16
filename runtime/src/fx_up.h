/* Temporal upscaling (RC_UPSCALE=4..7: AMD FSR 3 at native size, Quality, Balanced, Performance; 11..15: NVIDIA DLAA, DLSS
 * Quality, Balanced, Performance, Ultra Performance, sl_up.cpp). Included by gpu_vulkan.c.
 *
 * The 3D scene is drawn small and shifted by a part of a pixel, a little different every frame; the library builds the
 * full-size picture from it and the frames before it. The HUD is drawn over that at full size. For this there are two sets
 * of surfaces (rt_set): 0 at the scene's size, 1 at full size. A frame starts in set 0 and goes over to set 1 where the
 * scene ends (fx_apply). Frames without a 3D scene (menus, movies) are drawn in set 1 from the start. A surface last drawn
 * in the other set is found there (find_rt), and brought over before it is drawn to (rt_bring).
 * amd_fidelityfx_vk.dll (FidelityFX SDK 1.1.4) lies next to the exe; without it FSR 1 does the job. */
static int up_failed;
#ifdef _WIN32
#include <wchar.h>
#include "ffx/ffx_upscale.h"
#include "ffx/ffx_api_vk.h"

typedef struct { PfnFfxCreateContext Create; PfnFfxDestroyContext Destroy; PfnFfxConfigure Configure; PfnFfxQuery Query; PfnFfxDispatch Dispatch; int state; } FfxLib;
static FfxLib ffx;
static int ffx_load(void) {
    if (ffx.state) return ffx.state > 0;
    ffx.state = -1;
    if (!has_memreq2) { LOG("[up] no VK_KHR_get_memory_requirements2: no FSR 3\n"); return 0; }
    wchar_t path[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    while (n && path[n - 1] != L'\\') n--;
    wcscpy(path + n, L"amd_fidelityfx_vk.dll");
    HMODULE m = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) { LOG("[up] amd_fidelityfx_vk.dll cannot be loaded (%lu): no FSR 3\n", GetLastError()); return 0; }
    ffx.Create = (PfnFfxCreateContext)(void *)GetProcAddress(m, "ffxCreateContext");
    ffx.Destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(m, "ffxDestroyContext");
    ffx.Configure = (PfnFfxConfigure)(void *)GetProcAddress(m, "ffxConfigure");
    ffx.Query = (PfnFfxQuery)(void *)GetProcAddress(m, "ffxQuery");
    ffx.Dispatch = (PfnFfxDispatch)(void *)GetProcAddress(m, "ffxDispatch");
    if (!ffx.Create || !ffx.Destroy || !ffx.Configure || !ffx.Query || !ffx.Dispatch) return 0;
    ffx.state = 1;
    return 1;
}
static void ffx_message(uint32_t type, const wchar_t *m) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 40) LOG("[up] library %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", m);
}

static ffxContext up_ctx;
static int up_wh[4], up_phases, up_fresh;
static Img up_out;

static struct FfxApiResource up_res(const Img *im, uint32_t fmt, int w, int h, int out) {
    struct FfxApiResource r;
    memset(&r, 0, sizeof r);
    r.resource = (void *)im->img; r.state = out ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D; r.description.format = fmt;
    r.description.width = (uint32_t)w; r.description.height = (uint32_t)h; r.description.depth = 1; r.description.mipCount = 1;
    r.description.usage = out ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
    return r;
}
/* the camera of this frame's scene for NVIDIA's library. p: FxView.proj, gw x gh: guest size of the scene */
static void up_camera(SlCamera *k, const float *p, float gw, float gh, int w, int h) {
    double A[4][4] = {{2 / gw, 0, 0, -1}, {0, -2 / gh, 0, 1}, {0, 0, 1, 0}, {0, 0, 0, 1}}, Ai[4][4], t[4][4], m[4][4], mi[4][4];
    memset(k, 0, sizeof *k);
    k->xs = 2 * p[0] / gw; k->ys = 2 * p[1] / gh; k->za = p[4]; k->zb = p[5];
    k->jx = mo_jx; k->jy = mo_jy; k->w = w; k->h = h;
    for (int i = 0; i < 4; i++) k->c2p[i * 5] = k->p2c[i * 5] = 1;
    k->reset = mo_reset;
    if (mo_reset || !mo_inv(A, Ai)) return;
    mo_mul(A, mo_c2p, t); mo_mul(t, Ai, m);
    if (!mo_inv(m, mi)) return;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { k->c2p[i * 4 + j] = (float)m[j][i]; k->p2c[i * 4 + j] = (float)mi[j][i]; }
}
#define UP_OUT_USE (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
static int up_image(int ow, int oh) {
    img_destroy_later(&up_out);
    return img_create(&up_out, (uint32_t)ow, (uint32_t)oh, 1, VK_FORMAT_R8G8B8A8_UNORM, UP_OUT_USE, VK_IMAGE_ASPECT_COLOR_BIT);
}
static int up_dlss(VkCommandBuffer cb, const Img *color, Img *depth, int w, int h, int ow, int oh, const float *p, float gw, float gh) {
    static int wh[5];
    const int now[5] = {w, h, ow, oh, up_mode};
    if (memcmp(wh, now, sizeof wh) || !up_out.img) {
        vkDeviceWaitIdle(dev);
        if (up_ctx) { ffx.Destroy(&up_ctx, NULL); up_ctx = NULL; }
        memset(up_wh, 0, sizeof up_wh); memset(wh, 0, sizeof wh);
        if (!up_image(ow, oh) || !(up_phases = sl_dlss_size(up_mode - 10, w, h, ow, oh))) return 0;
        memcpy(wh, now, sizeof wh);
    }
    barrier(cb, &up_out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    const uint32_t ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const SlImage im[4] = {
        {(void *)color->img, (void *)color->view, VK_FORMAT_R8G8B8A8_UNORM, ro, use, (uint32_t)w, (uint32_t)h},
        {(void *)mo_img.img, (void *)mo_img.view, VK_FORMAT_R16G16_SFLOAT, ro, use, (uint32_t)w, (uint32_t)h},
        {(void *)depth->img, (void *)depth->view, VK_FORMAT_R32_SFLOAT, ro, use, (uint32_t)w, (uint32_t)h},
        {(void *)up_out.img, (void *)up_out.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, UP_OUT_USE, (uint32_t)ow, (uint32_t)oh}};
    SlCamera k;
    up_camera(&k, p, gw, gh, w, h);
    if (!sl_dlss_run(cb, im, &k)) return 0;
    barrier(cb, &up_out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}
static int up_size(int w, int h, int ow, int oh) {
    if (up_failed || !ffx_load()) return 0;
    if (up_wh[0] == w && up_wh[1] == h && up_wh[2] == ow && up_wh[3] == oh) return 1;
    vkDeviceWaitIdle(dev);                /* the commands being recorded do not use it yet: it runs once a frame */
    if (up_ctx) { ffx.Destroy(&up_ctx, NULL); up_ctx = NULL; }
    memset(up_wh, 0, sizeof up_wh);
    if (!up_image(ow, oh)) { up_failed = 1; return 0; }
    struct ffxCreateBackendVKDesc b;
    memset(&b, 0, sizeof b);
    b.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    b.vkDevice = dev; b.vkPhysicalDevice = pdev; b.vkDeviceProcAddr = vkGetDeviceProcAddr;
    struct ffxCreateContextDescUpscale c;
    memset(&c, 0, sizeof c);
    c.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE; c.header.pNext = &b.header;
    c.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | (getenv("RC_VKDEBUG") ? FFX_UPSCALE_ENABLE_DEBUG_CHECKING : 0);
    c.maxRenderSize.width = (uint32_t)w; c.maxRenderSize.height = (uint32_t)h; c.maxUpscaleSize.width = (uint32_t)ow; c.maxUpscaleSize.height = (uint32_t)oh;
    c.fpMessage = ffx_message;
    ffxReturnCode_t r = ffx.Create(&up_ctx, &c.header, NULL);
    if (r != FFX_API_RETURN_OK) { up_ctx = NULL; up_failed = 1; LOG("[up] FSR 3 failed to start (%ld): off\n", (long)r); return 0; }
    int32_t n = 0;
    struct ffxQueryDescUpscaleGetJitterPhaseCount q;
    memset(&q, 0, sizeof q);
    q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT; q.renderWidth = (uint32_t)w; q.displayWidth = (uint32_t)ow; q.pOutPhaseCount = &n;
    up_phases = ffx.Query(&up_ctx, &q.header) == FFX_API_RETURN_OK && n > 0 ? n : 8;
    up_wh[0] = w; up_wh[1] = h; up_wh[2] = ow; up_wh[3] = oh; up_fresh = 1;
    LOG("[up] FSR 3, %dx%d to %dx%d, %d shifts\n", w, h, ow, oh, up_phases);
    return 1;
}
/* color: SHADER_READ_ONLY, the scene before the HUD; depth: R32F. p: FxView.proj, gw x gh: guest size. The result is in up_out. */
static int up_run(VkCommandBuffer cb, const Img *color, Img *depth, int w, int h, int ow, int oh, const float *p, float gw, float gh) {
    static uint64_t last;
    const float zA = p[4], zB = p[5], fov = 2 * atanf(gh * 0.5f / p[1]);
    if (up_mode >= 11) {
        if (up_dlss(cb, color, depth, w, h, ow, oh, p, gw, gh)) return 1;
        pic_gen = -1;                     /* broken: FSR 3 from the next frame on */
        return 0;
    }
    if (!up_size(w, h, ow, oh)) return 0;
    uint64_t now = sched_now_100ns();
    float ms = last ? (float)(now - last) / 1e4f : 16.7f;
    last = now;
    barrier(cb, &up_out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    struct ffxDispatchDescUpscale d;
    memset(&d, 0, sizeof d);
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = cb;
    d.color = up_res(color, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, w, h, 0);
    d.depth = up_res(depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, w, h, 0);
    d.motionVectors = up_res(&mo_img, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, w, h, 0);
    d.output = up_res(&up_out, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, ow, oh, 1);
    static float js;                      /* test: RC_UPJIT=-1 turns the sign round, 0.001 = none */
    if (js == 0) { const char *e = getenv("RC_UPJIT"); js = e ? (float)atof(e) : 1; if (js == 0) js = 1; }
    d.jitterOffset.x = mo_jx * js; d.jitterOffset.y = mo_jy * js;
    d.motionVectorScale.x = d.motionVectorScale.y = 1;
    d.renderSize.width = (uint32_t)w; d.renderSize.height = (uint32_t)h; d.upscaleSize.width = (uint32_t)ow; d.upscaleSize.height = (uint32_t)oh;
    d.frameTimeDelta = ms > 100 ? 100 : ms; d.preExposure = 1; d.reset = mo_reset || up_fresh;
    d.cameraNear = -zB / zA; d.cameraFar = zA > 1.000001f ? zB / (1 - zA) : 65536;
    d.cameraFovAngleVertical = fov; d.viewSpaceToMetersFactor = 0.0117f;
    d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB | (getenv("RC_UPVIEW") ? FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW : 0);
    ffxReturnCode_t r = ffx.Dispatch(&up_ctx, &d.header);
    if (r != FFX_API_RETURN_OK) { up_failed = 1; LOG("[up] FSR 3 failed (%ld): off\n", (long)r); return 0; }
    up_fresh = 0;
    barrier(cb, &up_out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}
static int up_available(void) { return (up_mode >= 11 && sl_can(SL_DLSS)) || (!up_failed && ffx_load()); }
#else
static Img up_out;
static int up_phases;
static int up_run(VkCommandBuffer cb, const Img *color, Img *depth, int w, int h, int ow, int oh, const float *p, float gw, float gh) { return 0; }
static int up_available(void) { return 0; }
#endif

static float up_halton(uint32_t i, uint32_t base) {
    float f = 1, r = 0;
    for (; i; i /= base) { f /= (float)base; r += f * (float)(i % base); }
    return r;
}

/* The end of the scene: over to the full-size set, with pic (the upscaled picture, or the small one) as the picture of the
 * same surface there, and the scene's depth. Returns the new surface or NULL. */
static Surface *up_switch(Surface *s, ZSurface *z, Img *pic) {
    static VkPipeline pipe;
    Frame *f = &frames[fi];
    if (!pipe) pipe = fx_pipeline_z(VK_FORMAT_R8G8B8A8_UNORM, spv_grow_frag, sizeof spv_grow_frag);
    VkDeviceSize o;
    FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o);
    float du = (float)HP(s->aw) / (float)HP(z->w), dv = (float)HP(s->ah) / (float)HP(z->h);
    if (!pipe || !u) return NULL;
    end_rendering();
    VkCommandBuffer cb = CMD();
    rt_set = 1; g_scale = scale_full;
    Surface *b = get_rt(s->addr, s->aw, s->ah);
    ZSurface *bz = get_zs(z->addr, z->w, z->h);
    if (!b || !bz) return NULL;
    end_rendering();
    b->w = s->w; b->h = s->h; b->hw = HP(b->w); b->hh = HP(b->h);
    int w = HP(s->aw), h = HP(s->ah);
    if (HP(bz->w) < w) w = HP(bz->w);
    if (HP(bz->h) < h) h = HP(bz->h);
    memset(u, 0, sizeof *u);
    u->rt[0] = (float)w; u->rt[1] = (float)h; u->rt[2] = 1.f / (float)HP(s->aw); u->rt[3] = 1.f / (float)HP(s->ah);
    u->opt[0] = u->opt[1] = 1; u->opt[2] = du; u->opt[3] = dv;
    barrier(cb, pic, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, &z->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, &b->color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    barrier(cb, &bz->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkDescriptorImageInfo c = {fx_linear, pic->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo t[3] = {{depth_sampler, z->dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, c, c};
    VkRect2D all = {{0, 0}, {(uint32_t)w, (uint32_t)h}};
    if (!fx_draw(pipe, b->color.view, w, h, all, o, t, bz->depth.view, 0)) return NULL;
    rt_drawn(b);
    bz->last_frame = frame_no; bz->serial = rt_serial;
    cur_rt = b; cur_zs = bz;
    dst_ok = 0;
    return b;
}
