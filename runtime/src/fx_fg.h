/* Frame generation (RC_FG): one made-up frame between every two real ones. 1 = AMD FSR 3 (FidelityFX SDK 1.1.4, any
 * card), 4 = NVIDIA DLSS (sl_up.cpp). Included by gpu_vulkan.c.
 *
 * AMD: the library's swap chain replaces the normal one. Each frame: configure, prepare (reads depth and motion vectors in
 * our command buffer), present. In the present call the library asks back (fg_make_frame) for the in-between frame, and a
 * thread of its own shows it and then the real one, evenly spaced. The HUD
 * is see-through (the helmet's visor), and finding it by comparing the picture with the one without HUD left dark doubles of it
 * and tore what moved behind it. So it is a layer of its own (fg_ui): what it covers is kept in the alpha of the surface
 * while it is drawn. The frame in between is made from the picture without HUD, and the HUD goes over it (NVIDIA: it gets
 * the layer and does that itself). Screens without a 3D scene (menus, movies, loading) go through as they are.
 * RC_FGVIEW=1: AMD's debug view instead of the made-up frames, 2: the picture without HUD, 3: the HUD. RC_FGSHOT=<first>,<last>[,<step>]:
 * made-up frames to out/fg_<frame>.ppm. */
static Img fg_scene, fg_hud, fg_mv, fg_z, fg_ui, fg_full, fg_mix[2];   /* the scene when the HUD starts; in window size: with the picture's filters, vectors, depth, the HUD (premultiplied), the whole picture */
static int fg_scene_w, fg_scene_h, fg_wh[2];
static int fg_taken;                      /* fg_scene holds this frame's scene: address of the surface it is from */
static uint32_t fg_chain[8]; static int fg_nchain;   /* the scene's surface and those it was copied to */
static int fg_scene_ok;                   /* this frame has vectors, depth and camera */
static float fg_proj[6]; static int fg_gw, fg_gh;
static Img *fg_depth;                     /* R32F, scene's size */

#ifdef _WIN32
#include "ffx/ffx_framegeneration.h"
static struct {
    ffxContext sc_ctx, ctx; VkSwapchainKHR sc; uint32_t w, h;
    struct ffxQueryDescSwapchainReplacementFunctionsVK fn;
    uint64_t id, shown, last, t0; int scenes, reset, on, errors; uint32_t frames, made, resets;
    VkBuffer b; VkDeviceMemory bm; uint8_t *map; int shot;
} FG;
static int fg_failed;

static int fg_fail(const char *what, long code) { LOG("[fg] %s failed (%ld)\n", what, code); return 0; }
#define FX(call) do { ffxReturnCode_t r_ = (call); if (r_ != FFX_API_RETURN_OK) return fg_fail(#call, (long)r_); } while (0)

/* The library's threads wake each other through events it creates with plain names ("PresentEvent", "PacerEvent", ...).
 * Named events are shared by every program of the session: with a second one (another game with FSR 3, a second copy of
 * this one) they take each other's signals and both wait forever. So its CreateEvent import goes to these, without names. */
static HANDLE ev_present, ev_pacer;       /* of the newest swap chain */
static HANDLE WINAPI fg_event(LPSECURITY_ATTRIBUTES a, BOOL manual, BOOL set, LPCWSTR name) {
    HANDLE h = CreateEventW(a, manual, set, NULL);
    if (name && !wcscmp(name, L"PresentEvent")) ev_present = h;
    if (name && !wcscmp(name, L"PacerEvent")) ev_pacer = h;
    return h;
}
static int fg_private_events(HMODULE m) {
    uint8_t *b = (uint8_t *)m;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    IMAGE_DATA_DIRECTORY *dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int n = 0;
    if (!dir->VirtualAddress) return 0;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(b + dir->VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        IMAGE_THUNK_DATA *name = (IMAGE_THUNK_DATA *)(b + d->OriginalFirstThunk), *at = (IMAGE_THUNK_DATA *)(b + d->FirstThunk);
        for (; name->u1.AddressOfData; name++, at++) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) continue;
            const char *f = (const char *)((IMAGE_IMPORT_BY_NAME *)(b + name->u1.AddressOfData))->Name;
            DWORD old;
            if (strcmp(f, "CreateEventW") || !VirtualProtect(&at->u1.Function, sizeof at->u1.Function, PAGE_READWRITE, &old)) continue;
            at->u1.Function = (ULONGLONG)(uintptr_t)fg_event;
            VirtualProtect(&at->u1.Function, sizeof at->u1.Function, old, &old);
            n++;
        }
    }
    return n;
}

static struct FfxApiResource fg_res(VkImage img, uint32_t fmt, uint32_t state) {
    struct FfxApiResource r;
    memset(&r, 0, sizeof r);
    r.resource = (void *)img; r.state = state;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D; r.description.format = fmt;
    r.description.width = FG.w; r.description.height = FG.h; r.description.depth = 1; r.description.mipCount = 1;
    return r;
}
static uint32_t fg_fmt(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_UNORM ? FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM : FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM; }

static void fg_over(VkCommandBuffer cb, VkImage to);
/* The library wants the in-between frame (inside the present call, on our thread). */
static ffxReturnCode_t fg_make_frame(ffxDispatchDescFrameGeneration *d, void *u) {
    (void)u;
    if (FG.reset) d->reset = true;
    d->presentColor = fg_res(fg_hud.img, fg_fmt(sc_fmt), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    ffxReturnCode_t r = ffx.Dispatch(&FG.ctx, &d->header);
    if (r == FFX_API_RETURN_OK) fg_over((VkCommandBuffer)d->commandList, (VkImage)d->outputs[0].resource);
    if (r != FFX_API_RETURN_OK) { if (FG.errors++ < 5) LOG("[fg] making a frame failed (%u)\n", r); return r; }
    FG.made++; FG.resets += d->reset;
    if (FG.shot && FG.map) {
        VkImage img = (VkImage)d->outputs[0].resource;
        raw_barrier((VkCommandBuffer)d->commandList, img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {FG.w, FG.h, 1}};
        vkCmdCopyImageToBuffer((VkCommandBuffer)d->commandList, img, VK_IMAGE_LAYOUT_GENERAL, FG.b, 1, &c);
        FG.shot = 2;
    }
    return r;
}

static int fg_configure(int on) {
    const char *v = getenv("RC_FGVIEW");
    struct ffxConfigureDescFrameGeneration c;
    memset(&c, 0, sizeof c);
    c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    c.swapChain = (void *)FG.sc; c.frameGenerationCallback = fg_make_frame; c.frameGenerationEnabled = on;
    if (v && *v == '1') c.flags = FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;
    c.generationRect.width = (int)FG.w; c.generationRect.height = (int)FG.h; c.frameID = FG.id;
    FX(ffx.Configure(&FG.ctx, &c.header));
    return 1;
}

static int fg_create(const VkSwapchainCreateInfoKHR *ci) {
    FG.w = ci->imageExtent.width; FG.h = ci->imageExtent.height;
    struct ffxCreateContextDescFrameGenerationSwapChainVK d;
    memset(&d, 0, sizeof d);
    d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;
    d.physicalDevice = pdev; d.device = dev; d.swapchain = &FG.sc; d.createInfo = *ci;
    d.gameQueue.queue = queue; d.gameQueue.familyIndex = qfam; d.gameQueue.submitFunc = q_submit;
    d.asyncComputeQueue.queue = fg_queue[1]; d.asyncComputeQueue.familyIndex = fg_family[1];
    d.presentQueue.queue = fg_queue[0]; d.presentQueue.familyIndex = fg_family[0];
    d.imageAcquireQueue.queue = fg_queue[2]; d.imageAcquireQueue.familyIndex = fg_family[2];
    FX(ffx.Create(&FG.sc_ctx, &d.header, NULL));
    FG.fn.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
    FX(ffx.Query(&FG.sc_ctx, &FG.fn.header));
    if (!FG.fn.pOutGetSwapchainImagesKHR || !FG.fn.pOutAcquireNextImageKHR || !FG.fn.pOutQueuePresentKHR) return fg_fail("swap chain functions", 0);

    const int debug = getenv("RC_VKDEBUG") != NULL;
    struct ffxCreateBackendVKDesc b;
    memset(&b, 0, sizeof b);
    b.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    b.vkDevice = dev; b.vkPhysicalDevice = pdev; b.vkDeviceProcAddr = vkGetDeviceProcAddr;
    struct ffxCreateContextDescFrameGeneration c;
    memset(&c, 0, sizeof c);
    c.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION; c.header.pNext = &b.header;
    c.flags = FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS | (debug ? FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING : 0);
    c.displaySize.width = c.maxRenderSize.width = FG.w; c.displaySize.height = c.maxRenderSize.height = FG.h;
    c.backBufferFormat = fg_fmt(ci->imageFormat);
    FX(ffx.Create(&FG.ctx, &c.header, NULL));
    if (debug) {
        struct ffxConfigureDescGlobalDebug1 g;
        memset(&g, 0, sizeof g);
        g.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1; g.fpMessage = ffx_message; g.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
        ffx.Configure(&FG.ctx, &g.header);
    }
    if (getenv("RC_FGSHOT")) {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, (VkDeviceSize)FG.w * FG.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VkMemoryRequirements mr;
        if (vkCreateBuffer(dev, &bi, 0, &FG.b) == VK_SUCCESS) {
            vkGetBufferMemoryRequirements(dev, FG.b, &mr);
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size,
                                       mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
            if (vkAllocateMemory(dev, &ai, 0, &FG.bm) == VK_SUCCESS) { vkBindBufferMemory(dev, FG.b, FG.bm, 0); vkMapMemory(dev, FG.bm, 0, VK_WHOLE_SIZE, 0, (void **)&FG.map); }
        }
    }
    return 1;
}
static void fg_free(void) {
    if (FG.ctx && FG.on) fg_configure(0);         /* ends the library's present thread */
    if (FG.sc_ctx) {
        struct ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK w;
        memset(&w, 0, sizeof w);
        w.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
        ffx.Dispatch(&FG.sc_ctx, &w.header);
    }
    q_idle();
    for (int i = 0; i < 3; i++) vkQueueWaitIdle(fg_queue[i]);
    if (FG.ctx) ffx.Destroy(&FG.ctx, NULL);
    if (FG.sc_ctx) ffx.Destroy(&FG.sc_ctx, NULL);
    ev_present = ev_pacer = NULL;
    if (FG.b) vkDestroyBuffer(dev, FG.b, 0);
    if (FG.bm) vkFreeMemory(dev, FG.bm, 0);
    memset(&FG, 0, sizeof FG);
}
/* is frame generation wanted and possible for the next swap chain? */
static int fg_wanted(void) {
    static int said;
    if (!g_fg || fg_failed) return 0;
    const char *why = fg_hz && fg_hz < 100 ? "the screen shows fewer than 100 pictures a second" : hdr.on ? "HDR is on" : !fg_queues ? "this card has too few queues" : NULL;
    if (why) { if (said != 1) { said = 1; LOG("[fg] frame generation is off: %s\n", why); } return 0; }
    said = 0;
    if (!ffx_load()) { fg_failed = 1; return 0; }
    static int patched;
    if (!patched) { patched = 1; if (!fg_private_events(GetModuleHandleW(L"amd_fidelityfx_vk.dll"))) { fg_failed = 1; return fg_fail("making the library's events private", 0); } }
    return 1;
}
static int fg_make(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) {
    memset(&FG, 0, sizeof FG);
    if (!fg_create(ci)) { fg_free(); fg_failed = 1; return 0; }
    LOG("[fg] AMD FSR 3 frame generation ready, %ux%u\n", FG.w, FG.h);
    *sc = FG.sc;
    return 1;
}
static VkResult fg_present(const VkPresentInfoKHR *pi) {
    VkResult r = FG.fn.pOutQueuePresentKHR(queue, pi);           /* not under the queue lock: it submits through q_submit */
    uint64_t t = sched_now_100ns();
    if (++FG.frames % 300 == 0 && FG.fn.pOutGetLastPresentCountFFXAPI) {
        uint64_t n = FG.fn.pOutGetLastPresentCountFFXAPI(FG.sc);
        double s = (double)(t - FG.t0) / 1e7;
        if (FG.t0) LOG("[fg] %.1f drawn, %.1f shown per second; of the last 300 frames %u got one made in between, %u resets, %d errors\n", 300 / s,
            (double)(n - FG.shown) / s, FG.made, FG.resets, FG.errors);
        FG.shown = n; FG.t0 = t; FG.made = FG.resets = 0;
    }
    if (FG.shot == 2) {
        q_idle();
        for (int i = 0; i < 3; i++) if (i != 0) vkQueueWaitIdle(fg_queue[i]);
        char path[64];
        snprintf(path, sizeof path, "out/fg_%05u.ppm", frame_no);
        FILE *fp = fopen(path, "wb");
        if (fp) {
            const int bgr = sc_fmt == VK_FORMAT_B8G8R8A8_UNORM;
            fprintf(fp, "P6 %u %u 255\n", FG.w, FG.h);
            for (size_t i = 0; i < (size_t)FG.w * FG.h; i++) { const uint8_t *q = FG.map + i * 4, c[3] = {q[bgr ? 2 : 0], q[1], q[bgr ? 0 : 2]}; fwrite(c, 1, 3, fp); }
            fclose(fp);
        }
    }
    FG.shot = 0;
    return r;
}
/* in the frame's command buffer, after the window's picture is put together. ok: fg_hud, fg_mv, fg_z are this frame's */
static int fg_prepare(VkCommandBuffer cb, int ok, float jx, float jy) {
    FG.id++;
    uint64_t t = sched_now_100ns();
    float ms = FG.last ? (float)(t - FG.last) / 1e4f : 16.7f;
    FG.last = t;
    if (!ok || mo_reset) FG.scenes = 0;
    if (ok) FG.scenes++;
    int on = ok && (FG.on || FG.scenes >= 4);     /* a few scene frames in a row before it starts: turning it on and off waits for the card */
    FG.reset = !FG.on || mo_reset;
    if (on && !FG.on) {   /* Turned off, the library's threads may leave one wake-up unread. Turned on again, an empty frame
                           * would replace a real one, and the game waits for that one forever. */
        if (ev_present) ResetEvent(ev_present);
        if (ev_pacer) ResetEvent(ev_pacer);
    }
    FG.on = on;
    if (!fg_configure(on)) return 0;
    if (!on) return 1;
    static unsigned s0 = 1, s1, sn = 1;
    if (s0 > s1) { const char *e = getenv("RC_FGSHOT"); s0 = 0; s1 = 0; if (e) sscanf(e, "%u,%u,%u", &s0, &s1, &sn); if (!sn) sn = 1; }
    FG.shot = s1 && frame_no >= s0 && frame_no <= s1 && (frame_no - s0) % sn == 0;
    const float zA = fg_proj[4], zB = fg_proj[5];
    /* The game sends vertices in camera space, so there is no camera in the world here: one that stands still. What moves
     * is in the vectors. */
    struct ffxDispatchDescFrameGenerationPrepareCameraInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
    ci.cameraRight[0] = ci.cameraUp[1] = ci.cameraForward[2] = 1;
    struct ffxDispatchDescFrameGenerationPrepare p;
    memset(&p, 0, sizeof p);
    p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE; p.header.pNext = &ci.header;
    p.frameID = FG.id; p.commandList = cb; p.renderSize.width = FG.w; p.renderSize.height = FG.h;
    p.jitterOffset.x = jx; p.jitterOffset.y = jy;
    p.motionVectorScale.x = p.motionVectorScale.y = 1;            /* they are in pixels, from here to the last frame's place */
    p.frameTimeDelta = ms > 100 ? 100 : ms; p.cameraNear = -zB / zA; p.cameraFar = zA > 1.000001f ? zB / (1 - zA) : 65536;
    p.cameraFovAngleVertical = 2 * atanf((float)fg_gh * 0.5f / fg_proj[1]); p.viewSpaceToMetersFactor = 0.0117f;
    p.depth = fg_res(fg_z.img, FFX_API_SURFACE_FORMAT_R32_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    p.motionVectors = fg_res(fg_mv.img, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    FX(ffx.Dispatch(&FG.ctx, &p.header));
    return 1;
}
static int fg_on_amd(void) { return FG.sc != 0; }
static VkResult fg_sc_images(uint32_t *n, VkImage *img) { return FG.fn.pOutGetSwapchainImagesKHR(dev, FG.sc, n, img); }
#else
static int fg_on_amd(void) { return 0; }
#endif

static VkPipeline fg_pipe[4];             /* fgmap.frag: to a surface, vectors, depth, to the window's format */
static int fg_pipes(void) {
    static VkFormat fmt;
    if (!fx_pl && !fx_init()) return 0;
    if (!fg_pipe[0]) fg_pipe[0] = fx_pipeline(VK_FORMAT_R8G8B8A8_UNORM, spv_fgmap_frag, sizeof spv_fgmap_frag);
    if (!fg_pipe[1]) fg_pipe[1] = fx_pipeline(VK_FORMAT_R16G16_SFLOAT, spv_fgmap_frag, sizeof spv_fgmap_frag);
    if (!fg_pipe[2]) fg_pipe[2] = fx_pipeline(VK_FORMAT_R32_SFLOAT, spv_fgmap_frag, sizeof spv_fgmap_frag);
    if (!fg_pipe[3] || fmt != sc_fmt) { fg_pipe[3] = fx_pipeline(sc_fmt, spv_fgmap_frag, sizeof spv_fgmap_frag); fmt = sc_fmt; }
    return fg_pipe[0] && fg_pipe[1] && fg_pipe[2] && fg_pipe[3];
}
/* is this draw part of the HUD over the scene? */
static int fg_hud_on(void) { return sc_fg && fx_done && fg_scene_ok && cur_rt && fg_taken == (int)cur_rt->addr; }
/* a surface of the chain that the game clears after the scene is used for something else: the HUD's own layer */
static void fg_cleared(void) {
    if (!fx_done || !cur_rt || !sc_fg) return;
    for (int i = 0; i < fg_nchain; i++) if (fg_chain[i] == cur_rt->addr) fg_chain[i] = 0;
    if (fg_taken == (int)cur_rt->addr) fg_taken = 0;
}
/* the surface as it is now is the scene without HUD */
static void fg_take(Surface *s) {
    fg_taken = (int)s->addr;
    end_rendering();
    int w = HP(s->aw), h = HP(s->ah);
    if (!pic_img(&fg_scene, &fg_scene_w, &fg_scene_h, w, h)) { fg_scene_ok = 0; return; }
    color_copy(CMD(), &s->color, &fg_scene, w, h);
    VkDeviceSize o;
    FxUBO *u = fg_pipes() ? ring_alloc(&frames[fi].ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o) : NULL;
    if (!u) { fg_scene_ok = 0; return; }
    memset(u, 0, sizeof *u);
    u->opt[0] = 2;
    VkDescriptorImageInfo t = {depth_sampler, fg_scene.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, ts[3] = {t, t, t};
    if (!fx_pass(fg_pipe[0], s->color.view, w, h, (VkRect2D){{0, 0}, {(uint32_t)w, (uint32_t)h}}, o, ts)) fg_scene_ok = 0;
    dst_ok = 0;
}
static int fg_in_chain(uint32_t addr) {
    for (int i = 0; i < fg_nchain; i++) if (fg_chain[i] == addr) return 1;
    return 0;
}
/* For each draw after the end of the scene. In play the game copies the scene with its glow through other surfaces to the
 * back buffer, draws a HUD layer into the first surface, and then the helmet and that layer into the back buffer. Menus draw
 * over the scene's surface directly. So: follow the copies; the HUD starts with the first draw into one of these surfaces
 * that does not read another one. The last surface that happens to is the one shown. */
static void fg_hud_watch(void) {
    if (fg_taken == (int)cur_rt->addr) return;
    int in = fg_in_chain(cur_rt->addr);
    for (int i = 0; i < 4; i++) {
        if (!(KREG(K_TEX_CONTROL0(i)) >> 30 & 1)) continue;
        uint32_t fw = KREG(K_TEX_FORMAT(i)), a = (nv2a_dma_base(KREG((fw & 3) == 2 ? K_DMA_B : K_DMA_A)) + KREG(K_TEX_OFFSET(i))) & 0x03FFFFFF;
        if (!find_rt(a)) continue;
        if (!in && fg_in_chain(a) && fg_nchain < 8 && cur_rt->w == fg_gw && cur_rt->h == fg_gh) fg_chain[fg_nchain++] = cur_rt->addr;
        return;
    }
    if (in) fg_take(cur_rt);
}
static int fg_image(Img *im, VkFormat fmt, int w, int h) {
    img_destroy_later(im);
    return img_create(im, (uint32_t)w, (uint32_t)h, 1, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
}
static int fg_set_ok;                     /* fg_over's descriptors are for these images */
static int fg_images(int w, int h) {
    static VkFormat fmt;
    if (fg_wh[0] == w && fg_wh[1] == h && fmt == sc_fmt) return 1;
    fg_wh[0] = fg_wh[1] = 0;
    if (!fg_image(&fg_hud, sc_fmt, w, h) || !fg_image(&fg_mv, VK_FORMAT_R16G16_SFLOAT, w, h) || !fg_image(&fg_z, VK_FORMAT_R32_SFLOAT, w, h)) return 0;
    if (!fg_image(&fg_ui, sc_fmt, w, h) || !fg_image(&fg_full, sc_fmt, w, h) || !fg_image(&fg_mix[0], sc_fmt, w, h) || !fg_image(&fg_mix[1], sc_fmt, w, h)) return 0;
    fg_set_ok = 0;
    fg_wh[0] = w; fg_wh[1] = h; fmt = sc_fmt;
    return 1;
}
/* vectors and depth in window pixels; the game's picture is at x, y, w, h of it */
static int fg_map(VkCommandBuffer cb, Frame *f, int x, int y, int w, int h) {
    if (!fg_pipes()) return 0;
    for (int i = 0; i < 2; i++) {
        VkDeviceSize o;
        FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o);
        if (!u) return 0;
        memset(u, 0, sizeof *u);
        u->opt[0] = (float)i; u->area[0] = (float)x; u->area[1] = (float)y; u->area[2] = (float)w; u->area[3] = (float)h;
        Img *to = i ? &fg_z : &fg_mv, *from = i ? fg_depth : &mo_img;
        barrier(cb, from, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        barrier(cb, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkDescriptorImageInfo s = {depth_sampler, from->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, t[3] = {s, s, s};
        VkRect2D all = {{0, 0}, {(uint32_t)fg_wh[0], (uint32_t)fg_wh[1]}};
        if (!fx_pass(fg_pipe[1 + i], to->view, fg_wh[0], fg_wh[1], all, o, t)) return 0;
        barrier(cb, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    return 1;
}
/* the HUD alone into fg_ui: s is the finished surface, its alpha what the HUD covers; fg_full and fg_hud: with and without HUD */
static int fg_layer(VkCommandBuffer cb, Frame *f, Surface *s, int x, int y, int w, int h) {
    VkDeviceSize o;
    if (!fg_pipes()) return 0;
    FxUBO *u = ring_alloc(&f->ubo, sizeof(FxUBO), pprops.limits.minUniformBufferOffsetAlignment, &o);
    if (!u) return 0;
    memset(u, 0, sizeof *u);
    u->opt[0] = 3; u->opt[2] = (float)s->hw; u->opt[3] = (float)s->hh;
    u->area[0] = (float)x; u->area[1] = (float)y; u->area[2] = (float)w; u->area[3] = (float)h;
    Img *from[3] = {&s->color, &fg_full, &fg_hud};
    VkDescriptorImageInfo t[3];
    for (int i = 0; i < 3; i++) {
        barrier(cb, from[i], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t[i] = (VkDescriptorImageInfo){depth_sampler, from[i]->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    barrier(cb, &fg_ui, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (!fx_pass(fg_pipe[3], fg_ui.view, fg_wh[0], fg_wh[1], (VkRect2D){{0, 0}, {(uint32_t)fg_wh[0], (uint32_t)fg_wh[1]}}, o, t)) return 0;
    barrier(cb, &fg_ui, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}
#ifdef _WIN32
/* fg_ui over a frame in between (GENERAL), in the library's command buffer. That one is recorded inside the present call, after
 * this frame's fence: its descriptors and constants are its own, and only written again with new images. */
static void fg_over(VkCommandBuffer cb, VkImage to) {
    static Ring ub; static VkDescriptorPool pool; static VkDescriptorSet set;
    static int failed;
    const uint32_t w = (uint32_t)fg_wh[0], h = (uint32_t)fg_wh[1];
    if (failed) return;
    if (!pool) {
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6}};
        VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, 0, 1, 2, ps};
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, 0, 1, &fx_dsl};
        if (vkCreateDescriptorPool(dev, &pi, 0, &pool) != VK_SUCCESS) { failed = 1; return; }
        ai.descriptorPool = pool;
        if (vkAllocateDescriptorSets(dev, &ai, &set) != VK_SUCCESS || !ring_create(&ub, sizeof(FxUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) { failed = 1; return; }
        FxUBO *u = (FxUBO *)ub.map;
        memset(u, 0, sizeof *u);
        u->opt[0] = 4; u->area[2] = u->area[3] = 1;
    }
    if (!fg_set_ok) {
        q_idle();
        VkDescriptorBufferInfo bi = {ub.buf, 0, sizeof(FxUBO)};
        VkDescriptorImageInfo a = {depth_sampler, fg_mix[0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, b = {depth_sampler, fg_ui.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr[7];
        memset(wr, 0, sizeof wr);
        for (uint32_t i = 0; i < 7; i++) {
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = set; wr[i].dstBinding = i; wr[i].descriptorCount = 1;
            wr[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            if (i) wr[i].pImageInfo = i == 1 ? &a : &b; else wr[i].pBufferInfo = &bi;
        }
        vkUpdateDescriptorSets(dev, 7, wr, 0, 0);
        fg_set_ok = 1;
    }
    VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    raw_barrier(cb, to, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    raw_barrier(cb, fg_mix[0].img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(cb, to, VK_IMAGE_LAYOUT_GENERAL, fg_mix[0].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    raw_barrier(cb, fg_mix[0].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    raw_barrier(cb, fg_mix[1].img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = fg_mix[1].view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = (VkRect2D){{0, 0}, {w, h}}; ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    uint32_t dof = 0;
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, fg_pipe[3]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, fx_pl, 0, 1, &set, 1, &dof);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    raw_barrier(cb, fg_mix[1].img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImage(cb, fg_mix[1].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    raw_barrier(cb, to, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
}
#endif
