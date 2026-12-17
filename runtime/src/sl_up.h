/* NVIDIA DLSS, Reflex and DLSS Frame Generation (sl_up.cpp, through NVIDIA Streamline). Windows only. */
#pragma once
#ifdef _WIN32
#include <stdint.h>
enum { SL_DLSS, SL_REFLEX, SL_FG };
typedef struct { void *img, *view; uint32_t fmt, layout, usage, w, h; } SlImage;       /* Vulkan handles and values */
typedef struct {
    float xs, ys, za, zb;          /* clip x = xs * x, y = ys * y (y up), depth = za + zb / view distance */
    float c2p[16], p2c[16];        /* this frame's clip space to the last one's and back, row vectors */
    float jx, jy;                  /* shift of the scene, pixels right and down */
    int w, h;                      /* size of the motion vectors' picture */
    int reset;
} SlCamera;
int sl_installed(void);            /* NVIDIA's files are in <game>\nvidia */
int sl_load(int fg);               /* before vkCreateInstance. fg: with frame generation. 0 = not there or broken */
void *sl_vk_proc(void *instance, void *device, const char *name);   /* Streamline's version of a Vulkan function, or NULL */
void sl_device(void *physical_device);                              /* the device was made */
int sl_can(int what);              /* SL_... works on this card */
void sl_reflex(int mode);          /* 0 off, 1 on, 2 on + boost */
void sl_frame(void);               /* after Present, before the game goes on: a new frame (Reflex holds it back here) */
void sl_mark(int what);            /* 1 the game's part of the frame is done, 2 before Present, 3 after it */
int sl_dlss_size(int mode, int w, int h, int ow, int oh);           /* mode 1 DLAA, 2 Quality .. 5 Ultra Performance. Number of shifts, 0 = failed */
int sl_dlss_run(void *cb, const SlImage img[4], const SlCamera *k); /* colour, vectors, depth, output */
int sl_fg_frame(void *cb, const SlImage img[4], const SlCamera *k, int ok, int want, uint32_t w, uint32_t h, uint32_t fmt, uint32_t images);   /* HUD-less colour, vectors, depth, HUD */
#endif
