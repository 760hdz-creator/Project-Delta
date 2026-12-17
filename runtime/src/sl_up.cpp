/* NVIDIA DLSS upscaling / DLAA, Reflex and DLSS Frame Generation through NVIDIA Streamline, on the renderer's Vulkan device
 * (interface: sl_up.h). Streamline is loaded at run time from <game>\nvidia\sl.interposer.dll (NVIDIA's signed files,
 * fetched by the launcher from NVIDIA's own release: they are not part of this project). Without them, or on a card
 * without DLSS, the renderer uses FSR 3.
 * The sl headers (runtime/src/sl, MIT) are C++, so is this one file: no exceptions, no RTTI, no C++ library calls, it
 * links with the C driver. RC_SLLOG=1: Streamline's own log lines too. */
#ifdef _WIN32
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "sl/sl.h"
#include "sl/sl_consts.h"
#include "sl/sl_dlss.h"
#include "sl/sl_reflex.h"
#include "sl/sl_pcl.h"
#include "sl/sl_dlss_g.h"
extern "C" {
#include "sl_up.h"
}
#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)

static struct {
    int state;                      /* 0 not tried, 1 Streamline loaded, 2 device there, -1 not available */
    int dlss, reflex, fg;           /* what the card and driver can do */
    int reflex_on, fg_on, fg_scenes; uint32_t fg_w, fg_h, fg_fmt, fg_frames;
    void *(*gipa)(void *, const char *); void *(*gdpa)(void *, const char *);   /* Streamline's vkGet...ProcAddr */
    sl::FrameToken *tok;            /* this frame's */
    HMODULE lib;
    decltype(&slInit) Init; decltype(&slShutdown) Shutdown;
    decltype(&slIsFeatureSupported) IsFeatureSupported; decltype(&slGetNewFrameToken) GetNewFrameToken;
    decltype(&slSetConstants) SetConstants; decltype(&slSetTagForFrame) SetTagForFrame;
    decltype(&slEvaluateFeature) EvaluateFeature; decltype(&slGetFeatureFunction) GetFeatureFunction;
    decltype(&slFreeResources) FreeResources;
    int w, h, ow, oh, mode, phases, log, fresh, want_fg, failed; uint32_t n;
    int consts;                     /* this frame's constants are set */
} S;

/* the sl headers' helpers call this one by name: sent on to the loaded library */
sl::Result slGetFeatureFunction(sl::Feature feature, const char *name, void *&function) {
    return S.GetFeatureFunction ? S.GetFeatureFunction(feature, name, function) : sl::Result::eErrorNotInitialized;
}

static int fail(const char *what, int code) {
    LOG("[dlss] %s failed (%d)\n", what, code);
    if (S.state < 2) S.state = -1;
    return 0;
}
static void on_log(sl::LogType type, const char *msg) {
    if (type == sl::LogType::eInfo && !S.log) return;
    static int n;
    if (!S.log && ++n > 60) return;
    size_t l = strlen(msg);
    LOG("[sl] %s%s", msg, l && msg[l - 1] == '\n' ? "" : "\n");
}
static int sl_path(wchar_t *dir, wchar_t *path) {       /* <game>\nvidia and its sl.interposer.dll; 0 = the file is not there */
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    while (n && dir[n - 1] != L'\\') n--;
    if (!n || n + 8 >= MAX_PATH) return 0;
    wcscpy(dir + n, L"nvidia");
    swprintf(path, MAX_PATH + 32, L"%ls\\sl.interposer.dll", dir);
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}
extern "C" int sl_installed(void) {
    wchar_t dir[MAX_PATH], path[MAX_PATH + 32];
    return sl_path(dir, path);
}

extern "C" int sl_load(int fg) {
    if (S.state) return S.state > 0;
    S.state = -1; S.want_fg = fg;
    S.log = getenv("RC_SLLOG") && *getenv("RC_SLLOG") == '1';
    static wchar_t dir[MAX_PATH], path[MAX_PATH + 32];
    if (!sl_path(dir, path)) return 0;
    S.lib = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!S.lib) return fail("loading sl.interposer.dll", (int)GetLastError());
#define GET(f) S.f = (decltype(S.f))(void *)GetProcAddress(S.lib, "sl" #f); if (!S.f) return fail("sl" #f, 0)
    GET(Init); GET(Shutdown); GET(IsFeatureSupported); GET(GetNewFrameToken); GET(SetConstants);
    GET(SetTagForFrame); GET(EvaluateFeature); GET(GetFeatureFunction); GET(FreeResources);
#undef GET
    S.gipa = (void *(*)(void *, const char *))(void *)GetProcAddress(S.lib, "vkGetInstanceProcAddr");
    S.gdpa = (void *(*)(void *, const char *))(void *)GetProcAddress(S.lib, "vkGetDeviceProcAddr");
    if (!S.gipa || !S.gdpa) return fail("Streamline's Vulkan entry points", 0);
    static sl::Feature features[4] = { sl::kFeatureDLSS, sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS_G };
    static const wchar_t *plugins[1]; plugins[0] = dir;
    sl::Preferences p;
    p.showConsole = false;
    p.logLevel = S.log ? sl::LogLevel::eDefault : sl::LogLevel::eOff;
    p.logMessageCallback = on_log;
    p.pathsToPlugins = plugins; p.numPathsToPlugins = 1;
    p.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;   /* no hooks, no downloads by Streamline */
    p.featuresToLoad = features; p.numFeaturesToLoad = fg ? 4 : 3;
    p.engine = sl::EngineType::eCustom;
    p.engineVersion = "1";
    p.projectId = "b1c2f0a7-5d3e-4e19-8a64-90d7f3c2be51";      /* ours: a custom engine names itself with a GUID */
    p.renderAPI = sl::RenderAPI::eVulkan;
    sl::Result r = S.Init(p, sl::kSDKVersion);
    if (r != sl::Result::eOk) return fail("slInit", (int)r);
    S.state = 1;
    return 1;
}

extern "C" void *sl_vk_proc(void *instance, void *device, const char *name) {
    /* vkEnumeratePhysicalDevices: the library notes there which instance a card belongs to; without it its vkCreateDevice
     * hands its plugins no instance and they call through empty function pointers */
    static const char *const inst_level[] = { "vkCreateInstance", "vkEnumeratePhysicalDevices", "vkCreateDevice", "vkCreateWin32SurfaceKHR", "vkDestroySurfaceKHR" };
    static const char *const dev_level[] = { "vkCreateSwapchainKHR", "vkDestroySwapchainKHR", "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR",
                                             "vkQueuePresentKHR", "vkDeviceWaitIdle" };
    if (S.state < 1) return NULL;
    if (!device) { for (const char *n : inst_level) if (!strcmp(n, name)) return S.gipa(instance, name); }
    else for (const char *n : dev_level) if (!strcmp(n, name)) return S.gdpa(device, name);
    return NULL;
}

extern "C" void sl_device(void *physical_device) {
    if (S.state != 1) return;
    S.state = 2;
    sl::AdapterInfo ai;
    ai.vkPhysicalDevice = physical_device;
    sl::Result r = S.IsFeatureSupported(sl::kFeatureDLSS, ai);
    S.dlss = r == sl::Result::eOk;
    if (S.dlss) LOG("[dlss] NVIDIA DLSS ready\n");
    else LOG("[dlss] not available on this card or driver (%d%s)\n", (int)r,
             r == sl::Result::eErrorDriverOutOfDate ? ", the driver is too old" : r == sl::Result::eErrorNoSupportedAdapterFound ? ", needs an RTX card" : "");
    r = S.IsFeatureSupported(sl::kFeatureReflex, ai);
    S.reflex = r == sl::Result::eOk;
    if (!S.reflex) LOG("[reflex] not available on this card or driver (%d)\n", (int)r);
    if (S.want_fg && S.reflex) {
        sl::DLSSGState st; sl::DLSSGOptions go; sl::ViewportHandle vp(0);
        r = slDLSSGGetState(vp, st, &go);
        S.fg = r == sl::Result::eOk;
        if (S.fg) LOG("[dlssg] NVIDIA DLSS frame generation ready\n");
        else LOG("[dlssg] DLSS frame generation is not available on this card or driver (%d)\n", (int)r);
    }
}
extern "C" int sl_can(int what) { return S.state == 2 && (what == SL_DLSS ? S.dlss && !S.failed : what == SL_REFLEX ? S.reflex : S.fg); }

/* ---- Reflex ---- */
extern "C" void sl_reflex(int mode) {
    if (S.state != 2 || !S.reflex) return;
    if (S.fg && !mode) mode = 1;                          /* DLSS frame generation works only with it */
    if (mode == S.reflex_on) return;
    sl::ReflexOptions o;
    o.mode = mode == 2 ? sl::ReflexMode::eLowLatencyWithBoost : mode ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
    sl::Result r = slReflexSetOptions(o);
    if (r != sl::Result::eOk) { LOG("[reflex] failed (%d): off\n", (int)r); S.reflex = 0; return; }
    S.reflex_on = mode;
    LOG("[reflex] NVIDIA Reflex %s\n", mode == 2 ? "on + boost" : mode ? "on" : "off");
}
extern "C" void sl_frame(void) {
    if (S.state != 2) return;
    uint32_t index = S.n++;
    S.tok = NULL; S.consts = 0;
    if (S.GetNewFrameToken(S.tok, &index) != sl::Result::eOk || !S.tok) { S.tok = NULL; return; }
    if (!S.reflex) return;
    if (S.reflex_on) {
        sl::Result r = slReflexSleep(*S.tok);
        if (r != sl::Result::eOk) { LOG("[reflex] sleep failed (%d): off\n", (int)r); S.reflex = S.fg = 0; return; }
    }
    slPCLSetMarker(sl::PCLMarker::eSimulationStart, *S.tok);
}
extern "C" void sl_mark(int what) {
    if (S.state != 2 || !S.reflex || !S.tok) return;
    if (what == 1) { slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *S.tok); slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *S.tok); }
    else if (what == 2) { slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *S.tok); slPCLSetMarker(sl::PCLMarker::ePresentStart, *S.tok); }
    else slPCLSetMarker(sl::PCLMarker::ePresentEnd, *S.tok);
}

/* ---- the camera ---- */
static void to_sl(const float *m, sl::float4x4 &o) { for (int i = 0; i < 4; i++) { o[i].x = m[i * 4]; o[i].y = m[i * 4 + 1]; o[i].z = m[i * 4 + 2]; o[i].w = m[i * 4 + 3]; } }
static int constants(const SlCamera *k) {
    if (S.consts) return 1;
    sl::Constants c;
    /* row vectors, x right, y up, z into the screen; depth = za + zb / z, 0 near to 1 far */
    float proj[16] = { k->xs, 0, 0, 0,  0, k->ys, 0, 0,  0, 0, k->za, 1,  0, 0, k->zb, 0 };
    float inv[16] = { 1 / k->xs, 0, 0, 0,  0, 1 / k->ys, 0, 0,  0, 0, 0, 1 / k->zb,  0, 0, 1, -k->za / k->zb };
    static const float one[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
    to_sl(proj, c.cameraViewToClip); to_sl(inv, c.clipToCameraView); to_sl(k->c2p, c.clipToPrevClip); to_sl(k->p2c, c.prevClipToClip); to_sl(one, c.clipToLensClip);
    c.jitterOffset = { k->jx, k->jy };
    c.mvecScale = { 1.0f / (float)k->w, 1.0f / (float)k->h };        /* ours are in pixels, from here to the last frame's place */
    c.cameraPinholeOffset = { 0, 0 };
    c.cameraPos = { 0, 0, 0 }; c.cameraUp = { 0, 1, 0 }; c.cameraRight = { 1, 0, 0 }; c.cameraFwd = { 0, 0, 1 };
    c.cameraNear = -k->zb / k->za; c.cameraFar = k->za > 1.000001f ? k->zb / (1 - k->za) : 65536.0f;
    c.cameraFOV = 2 * atanf(1 / k->ys); c.cameraAspectRatio = k->ys / k->xs;
    c.depthInverted = sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = k->reset || S.fresh ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sl::ViewportHandle vp(0);
    sl::Result r = S.SetConstants(c, *S.tok, vp);
    if (r != sl::Result::eOk) return fail("slSetConstants", (int)r);
    S.consts = 1;
    return 1;
}
static void image(sl::Resource &r, const SlImage *i) {
    r = sl::Resource(sl::ResourceType::eTex2d, i->img, NULL, i->view, i->layout);
    r.width = i->w; r.height = i->h; r.nativeFormat = i->fmt; r.mipLevels = 1; r.arrayLayers = 1; r.flags = 0; r.usage = i->usage;
}

/* ---- DLSS upscaling ---- */
extern "C" int sl_dlss_size(int mode, int w, int h, int ow, int oh) {
    static const sl::DLSSMode modes[6] = { sl::DLSSMode::eOff, sl::DLSSMode::eDLAA, sl::DLSSMode::eMaxQuality, sl::DLSSMode::eBalanced,
                                           sl::DLSSMode::eMaxPerformance, sl::DLSSMode::eUltraPerformance };
    if (!sl_can(SL_DLSS)) return 0;
    if (S.mode != mode || S.w != w || S.h != h || S.ow != ow || S.oh != oh) {
        sl::ViewportHandle vp(0);
        if (S.w) S.FreeResources(sl::kFeatureDLSS, vp);       /* the caller waited for the card */
        S.w = S.h = 0;
        sl::DLSSOptions o;
        o.mode = modes[mode >= 1 && mode <= 5 ? mode : 2];
        o.outputWidth = (uint32_t)ow; o.outputHeight = (uint32_t)oh;
        o.colorBuffersHDR = sl::Boolean::eFalse;              /* the scene is an 8-bit picture here */
        o.useAutoExposure = sl::Boolean::eFalse;
        sl::DLSSOptimalSettings best;
        if (slDLSSGetOptimalSettings(o, best) == sl::Result::eOk && S.log)
            LOG("[dlss] NVIDIA's own size for this mode: %ux%u (%ux%u to %ux%u)\n", best.optimalRenderWidth, best.optimalRenderHeight,
                best.renderWidthMin, best.renderHeightMin, best.renderWidthMax, best.renderHeightMax);
        sl::Result r = slDLSSSetOptions(vp, o);
        if (r != sl::Result::eOk) { S.failed = 1; return fail("slDLSSSetOptions", (int)r); }
        float k = (float)ow / (float)w;
        S.phases = (int)ceilf(8.0f * k * k); if (S.phases < 8) S.phases = 8;
        S.mode = mode; S.w = w; S.h = h; S.ow = ow; S.oh = oh; S.fresh = 1;
        LOG("[dlss] %s, %dx%d to %dx%d, %d shifts\n", mode == 1 ? "DLAA" : "DLSS", w, h, ow, oh, S.phases);
    }
    return S.phases;
}
extern "C" int sl_dlss_run(void *cb, const SlImage img[4], const SlCamera *k) {
    if (!sl_can(SL_DLSS) || !S.w || !S.tok) return 0;
    if (!constants(k)) { S.failed = 1; return 0; }
    static const sl::BufferType type[4] = { sl::kBufferTypeScalingInputColor, sl::kBufferTypeMotionVectors, sl::kBufferTypeDepth, sl::kBufferTypeScalingOutputColor };
    sl::ViewportHandle vp(0);
    sl::Resource res[4]; sl::ResourceTag tags[4]; sl::Extent ext[4];
    for (int i = 0; i < 4; i++) {
        image(res[i], &img[i]);
        ext[i].left = ext[i].top = 0; ext[i].width = img[i].w; ext[i].height = img[i].h;
        tags[i] = sl::ResourceTag(&res[i], type[i], sl::ResourceLifecycle::eOnlyValidNow, &ext[i]);
    }
    sl::Result r = S.SetTagForFrame(*S.tok, vp, tags, 4, (sl::CommandBuffer *)cb);
    if (r == sl::Result::eOk) {
        const sl::BaseStructure *in[1] = { &vp };
        r = S.EvaluateFeature(sl::kFeatureDLSS, *S.tok, in, 1, (sl::CommandBuffer *)cb);
    }
    if (r != sl::Result::eOk) { S.failed = 1; return fail("DLSS", (int)r); }
    S.fresh = 0;
    return 1;
}

/* ---- DLSS Frame Generation ---- */
extern "C" int sl_fg_frame(void *cb, const SlImage img[4], const SlCamera *k, int ok, int want, uint32_t w, uint32_t h, uint32_t fmt, uint32_t images) {
    if (!S.fg || !S.tok) return 0;
    sl::ViewportHandle vp(0);
    if (!ok || (k && k->reset)) S.fg_scenes = 0;
    if (ok) S.fg_scenes++;
    int on = want && ok && (S.fg_on || S.fg_scenes >= 4);   /* a few scene frames in a row before it starts */
    if (on != S.fg_on || w != S.fg_w || h != S.fg_h || fmt != S.fg_fmt) {
        sl::DLSSGOptions o;
        o.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        o.numFramesToGenerate = 1;
        o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        o.numBackBuffers = images; o.colorWidth = w; o.colorHeight = h;
        o.colorBufferFormat = fmt;
        if (ok) { o.mvecDepthWidth = img[1].w; o.mvecDepthHeight = img[1].h; o.hudLessBufferFormat = img[0].fmt; o.mvecBufferFormat = img[1].fmt; o.depthBufferFormat = img[2].fmt; }
        sl::Result r = slDLSSGSetOptions(vp, o);
        if (r != sl::Result::eOk) { LOG("[dlssg] options failed (%d): no frames in between\n", (int)r); S.fg = 0; return 0; }
        if (on != S.fg_on && S.log) LOG("[dlssg] %s\n", on ? "on" : "off");
        S.fg_on = on; S.fg_w = w; S.fg_h = h; S.fg_fmt = fmt;
    }
    if (++S.fg_frames % 300 == 0 && want) {
        sl::DLSSGState st;
        if (slDLSSGGetState(vp, st, NULL) == sl::Result::eOk)
            LOG("[dlssg] %s, %u pictures shown for the last real frame, status %u\n", S.fg_on ? "on" : "off", st.numFramesActuallyPresented, (unsigned)st.status);
    }
    if (!ok || !want) return 0;
    if (!constants(k)) { S.fg = 0; return 0; }
    static const sl::BufferType type[4] = { sl::kBufferTypeHUDLessColor, sl::kBufferTypeMotionVectors, sl::kBufferTypeDepth, sl::kBufferTypeUIColorAndAlpha };
    sl::Resource res[4]; sl::ResourceTag tags[4]; sl::Extent ext[4];
    for (int i = 0; i < 4; i++) {
        image(res[i], &img[i]);
        ext[i].left = ext[i].top = 0; ext[i].width = img[i].w; ext[i].height = img[i].h;
        tags[i] = sl::ResourceTag(&res[i], type[i], sl::ResourceLifecycle::eOnlyValidNow, &ext[i]);
    }
    sl::Result r = S.SetTagForFrame(*S.tok, vp, tags, 4, (sl::CommandBuffer *)cb);
    if (r != sl::Result::eOk) { LOG("[dlssg] slSetTagForFrame failed (%d): no frames in between\n", (int)r); S.fg = 0; return 0; }
    return on;
}
#endif
