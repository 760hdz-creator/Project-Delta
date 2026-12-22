/* In-game menu (F1, Esc, or L3+R3 on a pad): pauses the game and changes settings while playing.
 *
 * It runs as a modal loop at the NV2A flip (nv2a.c): guest threads are fibers on one host thread, so while the loop
 * runs no guest code does, the whole game is paused. Every guest clock comes from sched_now_100ns, which leaves the
 * paused time out (sched_pause_add); the mixer holds (dsound.c g_audio_hold), so sounds and streams resume where
 * they stopped. The renderer re-presents the frozen frame with the menu panel copied over it (gpu_menu_present).
 *
 * Input while open: keys queued from the window thread (menu_key: arrows, Enter/Space, Esc/F1/Backspace) and pad 0
 * read directly (menu_pad_buttons, hle.c). Before the game resumes, every key and button must be released, so the
 * press that closed the menu never reaches the game. Changes are written to settings.ini (the launcher's keys) when
 * that file exists, i.e. in an installed game.
 *
 * Text: font8x8_basic.h (public domain, Daniel Hepper / IBM VGA), scaled to the window.
 * Debug: RC_INPUT "<s>:MENU" opens it; RC_MENUKEYS=down,right,ok,... feeds keys (one every 300 ms; any other word
 * just waits) once open;
 * RC_MENUSHOT=1 writes each drawn panel to out/menu.ppm. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "font8x8_basic.h"
#ifndef _WIN32
#define _strdup strdup
#endif

enum { MK_UP = 1, MK_DOWN, MK_LEFT, MK_RIGHT, MK_OK, MK_BACK };

volatile int g_menu_req;                 /* set by F1 / Esc / L3+R3 / RC_INPUT MENU: open at the next flip */
static volatile int g_menu_open;
static volatile LONG mkq[32];
static volatile LONG mk_head, mk_tail;   /* window thread writes head, the menu loop reads tail */

int menu_is_open(void) { return g_menu_open; }
void menu_key(int k) {
    if (!g_menu_open || mk_head - mk_tail >= 32) return;
    mkq[mk_head % 32] = k;
    InterlockedIncrement(&mk_head);
}
static int panel_tap(int x, int y, int w, int h);
void menu_tap(int x, int y, int w, int h) {   /* a finger on a w x h window (linux/touch.c) */
    int k = panel_tap(x, y, w, h);
    if (k) menu_key(k);
}
static int menu_key_next(void) {
    if (mk_tail == mk_head) return 0;
    int k = (int)mkq[mk_tail % 32];
    InterlockedIncrement(&mk_tail);
    return k;
}

/* settings (hle.c, gpu_vulkan.c, nv2a.c, sdl_plat.c) */
extern volatile int g_invert_x, g_invert_y, g_hd_hidden, g_fps;
extern int hdtex_enabled(void);
extern volatile int g_fxaa, g_ao;
extern volatile float g_aniso;
extern volatile float g_brightness;
extern volatile int g_volume;
int dsound_volume(void);
float gpu_brightness(void);
int gpu_has_aniso(void);
extern volatile int g_scale_req;
int gpu_scale(void);
int plat_fullscreen_get(void);
void plat_fullscreen_toggle(void);
uint32_t menu_pad_buttons(void);         /* pad 0, XInput layout, stick folded into the D-pad bits (hle.c) */
int menu_keys_down(void);                /* any menu key still held (hle.c) */
void gpu_menu_present(const uint8_t *rgba, int w, int h);
int gpu_window_height(void);
extern volatile int g_audio_hold;

/* settings.ini [settings] key=value, written only when the file exists (installed game; the launcher made it) */
static void ini_set(const char *key, const char *val) {
    FILE *f = fopen("settings.ini", "rb");
    if (!f) return;
    static char in[65536], out[65536 + 256];
    size_t n = fread(in, 1, sizeof in - 1, f);
    fclose(f);
    in[n] = 0;
    size_t o = 0, klen = strlen(key);
    int section = 0, done = 0;
    for (char *line = in; *line;) {
        char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line + 1) : strlen(line);
        int header = line[0] == '[';
        if (header && section && !done) {   /* leaving [settings]: add the key */
            if (*val) o += (size_t)snprintf(out + o, sizeof out - o, "%s=%s\r\n", key, val);
            done = 1;
        }
        if (header) section = !strncmp(line, "[settings]", 10);
        if (section && !header && !strncmp(line, key, klen) && line[klen] == '=') {
            if (*val && !done) o += (size_t)snprintf(out + o, sizeof out - o, "%s=%s\r\n", key, val);
            done = 1;
        } else if (o + len < sizeof out) {
            memcpy(out + o, line, len);
            o += len;
        }
        line += len;
    }
    if (!done && *val) {
        if (!section) o += (size_t)snprintf(out + o, sizeof out - o, "%s[settings]\r\n", o && out[o - 1] != '\n' ? "\r\n" : "");
        else if (o && out[o - 1] != '\n') o += (size_t)snprintf(out + o, sizeof out - o, "\r\n");
        o += (size_t)snprintf(out + o, sizeof out - o, "%s=%s\r\n", key, val);
    }
    f = fopen("settings.ini", "wb");
    if (!f) return;
    fwrite(out, 1, o, f);
    fclose(f);
}

/* A setting the runtime reads from its environment variable: changed here, saved, and read again by whoever watches
 * g_set_gen (gpu_vulkan.c picture_read). "" = the default. */
volatile int g_set_gen;
static void env_set(const char *key, const char *val) {
#ifdef _WIN32
    _putenv_s(key, val);   /* "" removes it */
#else
    if (*val) setenv(key, val, 1); else unsetenv(key);
#endif
    g_set_gen++;
}
static void rc_setting(const char *key, const char *val) { env_set(key, val); ini_set(key, val); }
/* RC_SETSEQ=<frame>:<key>=<value>,... (debug): the same change at a frame, not saved. Several settings compared in one run. */
void rc_setseq(uint32_t frame) {
    static const char *p;
    static int init;
    if (!init) { init = 1; p = getenv("RC_SETSEQ"); if (p) p = _strdup(p); }
    while (p && *p) {
        char key[32], val[32] = "";
        unsigned at = 0;
        if (sscanf(p, "%u:%31[^=]=%31[^,]", &at, key, val) < 2) { p = NULL; return; }
        if (frame < at) return;
        env_set(key, val);
        LOG("[set] frame %u: %s=%s\n", frame, key, val);
        p = strchr(p, ',');
        if (p) p++;
    }
}

/* ------------------------------------------------------------------ drawing */
static uint8_t *px;
static int pw, ph, sc;   /* panel size, font scale */

static void fill(int x, int y, int w, int h, uint32_t rgb) {
    for (int j = y < 0 ? 0 : y; j < y + h && j < ph; j++)
        for (int i = x < 0 ? 0 : x; i < x + w && i < pw; i++) {
            uint8_t *p = px + ((size_t)j * pw + i) * 4;
            p[0] = (uint8_t)(rgb >> 16); p[1] = (uint8_t)(rgb >> 8); p[2] = (uint8_t)rgb; p[3] = 255;
        }
}
static void text(int x, int y, const char *s, uint32_t rgb) {
    for (; *s; s++, x += 8 * sc) {
        const unsigned char *g = (const unsigned char *)font8x8_basic[(unsigned char)*s & 127];
        for (int r = 0; r < 8; r++)
            for (int b = 0; b < 8; b++)
                if (g[r] >> b & 1) {
                    fill(x + b * sc + sc / 2, y + r * sc + sc / 2, sc, sc, 0x000000);   /* drop shadow */
                    fill(x + b * sc, y + r * sc, sc, sc, rgb);
                }
    }
}

/* ------------------------------------------------------------------ items */
enum { IT_RESUME, IT_FULLSCREEN, IT_FPS, IT_VOLUME, IT_INVX, IT_INVY, IT_MLOOK, IT_MSENS, IT_MINV, IT_FOV, IT_QUALITY, IT_UPSCALE, IT_SCALE, IT_FG, IT_REFLEX, IT_MSAA, IT_FXAA, IT_AO, IT_FX, IT_PBR, IT_SMOOTH, IT_RIM, IT_FOG, IT_BLUR, IT_ANISO,
       IT_SHARPEN, IT_CRT, IT_BRIGHT, IT_CONTRAST, IT_COLOR, IT_MOOD, IT_HDR, IT_HDRWHITE, IT_HDRHL, IT_HD, IT_QUIT, IT_COUNT };
/* rows that are only a list of values for one variable; the launcher (installer/ui.cpp) has the same lists */
typedef struct { int it; const char *label, *key; int n, def; const char *name[16], *val[16]; } Choice;
static const Choice choices[] = {
    /* mouse.c: direct mouse look (the view turns exactly as far as the mouse moves) */
    {IT_MLOOK, "Mouse look", "RC_MOUSELOOK", 2, 0, {"On", "Off"}, {"", "0"}},
    {IT_MSENS, "Mouse sensitivity", "RC_MOUSESENS", 10, 3, {"0.25", "0.5", "0.75", "1", "1.25", "1.5", "2", "3", "4", "5"},
     {"0.25", "0.5", "0.75", "", "1.25", "1.5", "2", "3", "4", "5"}},
    {IT_MINV, "Mouse up/down", "RC_INVERTMOUSE", 2, 0, {"Normal", "Inverted"}, {"", "1"}},
    {IT_FOV, "Field of view", "RC_FOV", 6, 0, {"Original", "100", "105", "110", "115", "120"}, {"", "100", "105", "110", "115", "120"}},
    {IT_UPSCALE, "Upscaling", "RC_UPSCALE", 16, 0,
     {"Off", "FSR 3 Native", "FSR 3 Quality", "FSR 3 Balanced", "FSR 3 Perform.", "DLAA", "DLSS Quality", "DLSS Balanced", "DLSS Perform.", "DLSS Ultra",
      "FSR 1 Quality", "FSR 1 Balanced", "FSR 1 Perform.", "NIS Quality", "NIS Balanced", "NIS Perform."},
     {"", "4", "5", "6", "7", "11", "12", "13", "14", "15", "1", "2", "3", "8", "9", "10"}},
    {IT_FG, "Frame generation", "RC_FG", 3, 0, {"Off", "AMD FSR 3", "NVIDIA DLSS"}, {"", "1", "4"}},
    {IT_REFLEX, "NVIDIA Reflex", "RC_REFLEX", 3, 0, {"Off", "On", "On + Boost"}, {"", "1", "2"}},
    {IT_MSAA, "MSAA", "RC_MSAA", 4, 0, {"Off", "2x", "4x", "8x"}, {"", "2", "4", "8"}},
    {IT_FX, "Lighting", "RC_FX", 4, 0, {"Original", "Enhanced", "Ray traced", "Path traced"}, {"", "1", "2", "3"}},
    {IT_PBR, "Materials", "RC_PBR", 2, 0, {"Original", "Enhanced"}, {"", "1"}},
    {IT_SMOOTH, "Smooth characters", "RC_SMOOTH", 2, 0, {"Off", "On"}, {"", "1"}},
    {IT_RIM, "Hero light", "RC_RIM", 4, 0, {"Off", "Soft", "Normal", "Strong"}, {"", "50", "100", "160"}},
    {IT_FOG, "Fog", "RC_FOG", 3, 0, {"Original", "Light", "Strong"}, {"", "1", "2"}},
    {IT_BLUR, "Motion blur", "RC_BLUR", 3, 0, {"Off", "Light", "Strong"}, {"", "1", "2"}},
    {IT_SHARPEN, "Sharpening", "RC_SHARPEN", 4, 0, {"Off", "Low", "Medium", "High"}, {"", "30", "60", "100"}},
    {IT_CRT, "CRT look", "RC_CRT", 2, 0, {"Off", "On"}, {"", "1"}},
    {IT_CONTRAST, "Contrast", "RC_CONTRAST", 7, 3, {"-30%", "-20%", "-10%", "0", "+10%", "+20%", "+30%"}, {"-30", "-20", "-10", "", "10", "20", "30"}},
    {IT_COLOR, "Colour strength", "RC_COLOR", 7, 3, {"-30%", "-20%", "-10%", "0", "+10%", "+20%", "+30%"}, {"-30", "-20", "-10", "", "10", "20", "30"}},
    {IT_MOOD, "Colour mood", "RC_MOOD", 5, 0, {"Original", "Warm", "Cold", "Grim", "Vivid"}, {"", "1", "2", "3", "4"}},
    {IT_HDR, "HDR", "RC_HDR", 2, 0, {"Off", "On"}, {"", "1"}},
    {IT_HDRWHITE, "HDR paper white", "RC_HDRWHITE", 6, 0, {"Auto", "100 nits", "150 nits", "200 nits", "250 nits", "300 nits"}, {"", "100", "150", "200", "250", "300"}},
    {IT_HDRHL, "HDR highlights", "RC_HDRHL", 3, 1, {"Off", "Medium", "Strong"}, {"0", "", "2"}},
};
static const Choice *choice_of(int it) {
    for (size_t i = 0; i < sizeof choices / sizeof *choices; i++) if (choices[i].it == it) return &choices[i];
    return NULL;
}
static int choice_get(const Choice *c) {
    const char *e = getenv(c->key);
    for (int i = 0; i < c->n; i++) if (!strcmp(e ? e : "", c->val[i])) return i;
    return c->def;
}
extern int gpu_can(int what);   /* gpu_vulkan.c */
/* entries this PC has no card or files for are passed over */
static int choice_works(const Choice *c, int i) {
    int v = atoi(c->val[i]);
    if (c->it == IT_UPSCALE) return v >= 11 ? gpu_can(1) : v >= 4 && v <= 7 ? gpu_can(0) : 1;
    if (c->it == IT_FX) return v >= 2 ? gpu_can(6) : 1;
    if (c->it == IT_FG) return v == 4 ? gpu_can(4) : v == 1 ? gpu_can(0) : 1;
    return 1;
}
static void choice_step(const Choice *c, int dir) {
    int i = choice_get(c);
    do i = (i + (dir < 0 ? c->n - 1 : 1)) % c->n; while (i && !choice_works(c, i));
    rc_setting(c->key, c->val[i]);
}
/* Quality: upscaling, render scale, texture filtering, ambient occlusion, FXAA together (the launcher's kPresets) */
static const struct { const char *name, *upscale; int scale, aniso, ao, fxaa; } presets[4] = {
    {"Low", "3", 2, 4, 0, 0}, {"Medium", "", 2, 16, 0, 0}, {"High", "", 4, 16, 1, 1}, {"Ultra", "", 6, 16, 1, 1}};
static int preset_get(void) {
    const char *u = getenv("RC_UPSCALE");
    for (int i = 0; i < 4; i++)
        if (!strcmp(u ? u : "", presets[i].upscale) && gpu_scale() == presets[i].scale && (!gpu_has_aniso() || (int)g_aniso == presets[i].aniso) &&
            !g_ao == !presets[i].ao && !g_fxaa == !presets[i].fxaa) return i;
    return 4;
}
static int sel, quit_armed;

static int on_x(void) {
    if (g_invert_x >= 0) return g_invert_x;
    const char *e = getenv("RC_INVERTX");
    return e && *e == '1';   /* RC_INVERTX=1: inverted */
}
static int on_y(void) {
    if (g_invert_y >= 0) return g_invert_y;
    const char *e = getenv("RC_INVERTY");
    return e && *e == '1';   /* RC_INVERTY=1: inverted */
}
static int item_shown(int i) {
#ifdef __ANDROID__
    if (i == IT_FULLSCREEN) return 0;
#endif
    if (i == IT_HD) return hdtex_enabled();
    if (i == IT_ANISO) return gpu_has_aniso();
    if (i == IT_REFLEX) return gpu_can(2);
#ifndef _WIN32
    if (i == IT_FG) return 0;
#endif
    return 1;
}

static const char *item_label(int i, char *buf, size_t n) {
    const Choice *c = choice_of(i);
    if (i == IT_FG && !gpu_can(3)) return "Frame generation   (100+ Hz, no HDR)";
    if (i == IT_MSAA && gpu_can(5)) return "MSAA               (upscaling)";
    if (i == IT_FXAA && gpu_can(5)) return "FXAA               (upscaling)";
    if (c) { snprintf(buf, n, "%-18s < %s >", c->label, c->name[choice_get(c)]); return buf; }
    switch (i) {
    case IT_RESUME: return "Resume";
    case IT_FULLSCREEN: snprintf(buf, n, "Fullscreen         < %s >", plat_fullscreen_get() ? "On " : "Off"); return buf;
    case IT_FPS: snprintf(buf, n, "Frame rate         < %d >", g_fps == 30 ? 30 : 60); return buf;
    case IT_BRIGHT: snprintf(buf, n, "Brightness         < %d%% >", (int)(gpu_brightness() * 100 + 0.5f)); return buf;
    case IT_VOLUME: snprintf(buf, n, "Volume             < %d%% >", dsound_volume()); return buf;
    case IT_INVX: snprintf(buf, n, "Camera left/right  < %s >", on_x() ? "Inverted" : "Normal  "); return buf;
    case IT_INVY: snprintf(buf, n, "Camera up/down     < %s >", on_y() ? "Inverted" : "Normal  "); return buf;
    case IT_QUALITY: { int p = preset_get(); snprintf(buf, n, "Quality            < %s >", p < 4 ? presets[p].name : "Custom"); return buf; }
    case IT_SCALE:
        if (choice_get(choice_of(IT_UPSCALE))) return "Supersampling      (upscaling)";
        snprintf(buf, n, "Supersampling      < %dx >", gpu_scale());
        return buf;
    case IT_FXAA: snprintf(buf, n, "FXAA               < %s >", g_fxaa ? "On " : "Off"); return buf;
    case IT_AO: snprintf(buf, n, "Ambient occlusion  < %s >", g_ao ? "On " : "Off"); return buf;
    case IT_ANISO:
        if (g_aniso > 0) snprintf(buf, n, "Texture filtering  < %dx >", (int)g_aniso);
        else snprintf(buf, n, "Texture filtering  < Off >");
        return buf;
    case IT_HD: snprintf(buf, n, "HD textures        < %s >", g_hd_hidden ? "Off" : "On "); return buf;
    case IT_QUIT: return quit_armed ? "Quit game: press again" : "Quit game";
    }
    return "";
}

static void set_int(const char *key, int v, int def) {
    char val[12];
    snprintf(val, sizeof val, "%d", v);
    ini_set(key, v == def ? "" : val);
}
/* returns 1 to close the menu */
static int item_change(int i, int dir) {
    const Choice *c = choice_of(i);
    if ((i == IT_FG && !gpu_can(3)) || ((i == IT_MSAA || i == IT_FXAA) && gpu_can(5))) return 0;
    if (c) { choice_step(c, dir); quit_armed = 0; return 0; }
    switch (i) {
    case IT_QUALITY: {
        int p = preset_get();
        p = p == 4 ? (dir < 0 ? 0 : 1) : (p + (dir < 0 ? 3 : 1)) % 4;
        rc_setting("RC_UPSCALE", presets[p].upscale);
        g_scale_req = presets[p].scale; set_int("RC_SCALE", presets[p].scale, 2);
        if (gpu_has_aniso()) { g_aniso = (float)presets[p].aniso; set_int("RC_ANISO", presets[p].aniso, 16); }
        g_ao = presets[p].ao; set_int("RC_AO", g_ao, 0);
        g_fxaa = presets[p].fxaa; set_int("RC_FXAA", g_fxaa, 0);
        break;
    }
    case IT_RESUME: return dir == 0;
    case IT_FULLSCREEN:
    {
        int was = plat_fullscreen_get();
        plat_fullscreen_toggle();
        ini_set("RC_FULLSCREEN", was ? "" : "1");
        break;
    }
    case IT_FPS:
        g_fps = g_fps == 30 ? 60 : 30;
        ini_set("RC_FPS", g_fps == 30 ? "30" : "");
        break;
    case IT_BRIGHT: {   /* 50..150 % in steps of 10 (default 100) */
        int b = (int)(gpu_brightness() * 100 + 0.5f) + (dir < 0 ? -10 : 10);
        if (b > 150) b = 50;
        if (b < 50) b = 150;
        g_brightness = b / 100.f;
        char val[8];
        snprintf(val, sizeof val, "%.2f", b / 100.0);
        ini_set("RC_BRIGHTNESS", b == 100 ? "" : val);
        break;
    }
    case IT_VOLUME: {   /* 0..100 % in steps of 10 (default 70) */
        int v = dsound_volume() + (dir < 0 ? -10 : 10);
        if (v > 100) v = 100;
        if (v < 0) v = 0;
        g_volume = v;
        char val[8];
        snprintf(val, sizeof val, "%d", v);
        ini_set("RC_VOLUME", v == 70 ? "" : val);
        break;
    }
    case IT_INVX: g_invert_x = !on_x(); ini_set("RC_INVERTX", g_invert_x ? "1" : ""); break;
    case IT_INVY: g_invert_y = !on_y(); ini_set("RC_INVERTY", g_invert_y ? "1" : ""); break;
    case IT_SCALE: {   /* 1..6, 8 (default 2); shown once the menu closes */
        if (choice_get(choice_of(IT_UPSCALE))) break;
        int v = gpu_scale(), steps[] = {1, 2, 3, 4, 5, 6, 8}, k = 0;
        while (k < 6 && steps[k] < v) k++;
        v = steps[(k + (dir < 0 ? 6 : 1)) % 7];
        g_scale_req = v;
        char val[8];
        snprintf(val, sizeof val, "%d", v);
        ini_set("RC_SCALE", v == 2 ? "" : val);
        break;
    }
    case IT_FXAA: g_fxaa = !g_fxaa; ini_set("RC_FXAA", g_fxaa ? "1" : ""); break;
    case IT_AO: g_ao = !g_ao; ini_set("RC_AO", g_ao ? "1" : ""); break;
    case IT_ANISO: {   /* off, 2, 4, 8, 16 (default 16) */
        int a = (int)g_aniso, steps[] = {0, 2, 4, 8, 16}, k = 0;
        while (k < 4 && steps[k] < a) k++;
        a = steps[(k + (dir < 0 ? 4 : 1)) % 5];
        g_aniso = (float)a;
        char val[8];
        snprintf(val, sizeof val, "%d", a);
        ini_set("RC_ANISO", a == 16 ? "" : val);
        break;
    }
    case IT_HD: g_hd_hidden = !g_hd_hidden; break;   /* session only: the launcher's RC_HDTEX holds the pack folder */
    case IT_QUIT:
        if (dir) break;
        if (quit_armed) { LOG("[menu] quit\n"); ExitProcess(0); }
        quit_armed = 1;
        return 0;
    }
    quit_armed = 0;
    return 0;
}

static int row_item[IT_COUNT], row_y[IT_COUNT], rows;   /* as drawn, for taps */
static int panel_tap(int x, int y, int w, int h) {
    x -= (w - pw) / 2; y -= (h - ph) / 2;
    if (x < 0 || y < 0 || x >= pw || y >= ph) return 6;   /* MK_BACK: outside closes */
    for (int k = 0; k < rows; k++) {
        if (y < row_y[k] - 3 * sc || y >= row_y[k] + 11 * sc) continue;
        int i = row_item[k], value = i != IT_RESUME && i != IT_QUIT;
        int left = value && x >= 12 * sc + 18 * 8 * sc && x < 12 * sc + 22 * 8 * sc;   /* on the "<" */
        return 0x1000 | i << 4 | (left ? 1 : value ? 2 : 3);
    }
    return 0;
}

static void draw(void) {
    int vis[IT_COUNT], nv = 0;
    for (int i = 0; i < IT_COUNT; i++) if (item_shown(i)) vis[nv++] = i;
    int H = gpu_window_height();
    sc = H >= 1400 ? 4 : H >= 900 ? 3 : 2;
    int cols = 37, line = 14 * sc, pad = 12 * sc;
    static int top;   /* the first row shown: a long list scrolls with the selection */
    int fit = (H - 2 * pad) / line - 3, at = 0, all = nv;
    if (fit < 4) fit = 4;
    if (fit > nv) fit = nv;
    for (int k = 0; k < nv; k++) if (vis[k] == sel) at = k;
    if (at < top) top = at;
    if (at >= top + fit) top = at - fit + 1;
    if (top > nv - fit) top = nv - fit;
    if (top < 0) top = 0;
    nv = fit;
    pw = cols * 8 * sc + 2 * pad;
    ph = (nv + 3) * line + 2 * pad;
    static size_t cap;
    if ((size_t)pw * ph * 4 > cap) { free(px); cap = (size_t)pw * ph * 4; px = malloc(cap); }
    if (!px) return;
    fill(0, 0, pw, ph, 0xE0601C);                       /* border */
    fill(sc, sc, pw - 2 * sc, ph - 2 * sc, 0x16161A);    /* panel */
    text(pad, pad, "PAUSED", 0xF07828);
    if (top > 0) text(pw - pad - 4 * 8 * sc, pad, "more", 0x8C8C96);
    if (top + nv < all) text(pw - pad - 4 * 8 * sc, ph - pad - 8 * sc, "more", 0x8C8C96);
    char buf[64];
    for (int k = 0; k < nv; k++) {
        int i = vis[k + top];
        int y = pad + (k + 2) * line;
        row_item[k] = i; row_y[k] = y; rows = k + 1;
        if (i == sel) fill(pad - 4 * sc, y - 3 * sc, pw - 2 * pad + 8 * sc, 14 * sc, 0x3A2416);
        text(pad, y, item_label(i, buf, sizeof buf), i == sel ? 0xFFFFFF : 0xB4B4BE);
    }
#ifdef __ANDROID__
    text(pad, ph - pad - 8 * sc, "Tap. Outside closes.", 0x8C8C96);
#else
    text(pad, ph - pad - 8 * sc, "A/Enter ok  B/Esc back", 0x8C8C96);
#endif
    static int dump = -1;
    if (dump < 0) dump = getenv("RC_MENUSHOT") != NULL;
    if (dump) {
        FILE *f = fopen("out/menu.ppm", "wb");
        if (f) {
            fprintf(f, "P6 %d %d 255\n", pw, ph);
            for (int i = 0; i < pw * ph; i++) fwrite(px + i * 4, 1, 3, f);
            fclose(f);
        }
    }
}

static int step(int dir) {   /* next visible item */
    int i = sel;
    do i = (i + dir + IT_COUNT) % IT_COUNT; while (!item_shown(i));
    return i;
}

void menu_run(void) {
    g_menu_req = 0;
    double t0 = host_ms();
    g_audio_hold = 1;
    g_menu_open = 1;
    mk_tail = mk_head;
    sel = IT_RESUME;
    quit_armed = 0;
    LOG("[menu] open\n");
    uint32_t prev = menu_pad_buttons();   /* buttons held now (L3+R3 that opened it) count only once released */
    const char *script = getenv("RC_MENUKEYS");
    double next_script = host_ms() + 600;
    int dirty = 1, closing = 0;
    double last_draw = 0;
    while (!closing) {
#ifdef __ANDROID__
        rc_sched_yield();   /* events and pads are polled on the main stack; the other guest threads are held (sched.c) */
#elif !defined(_WIN32)
        extern void linux_pump_events(void);
        linux_pump_events();
#endif
        int k = menu_key_next();
        if (!k && script && *script && host_ms() >= next_script) {   /* RC_MENUKEYS (debug) */
            static const char *names[] = {"", "up", "down", "left", "right", "ok", "back"};
            for (int i = 1; i <= 6; i++)
                if (!strncmp(script, names[i], strlen(names[i]))) { k = i; break; }
            script = strchr(script, ',');
            script = script ? script + 1 : NULL;
            next_script = host_ms() + 300;
        }
        uint32_t b = menu_pad_buttons();
        uint32_t press = b & ~prev;
        prev = b;
        if (!k) {
            if (press & 0x0001) k = MK_UP;
            else if (press & 0x0002) k = MK_DOWN;
            else if (press & 0x0004) k = MK_LEFT;
            else if (press & 0x0008) k = MK_RIGHT;
            else if (press & 0x1000) k = MK_OK;                 /* A */
            else if (press & (0x2000 | 0x0010 | 0x0020)) k = MK_BACK;   /* B, START, BACK */
        }
        if (k & 0x1000) {   /* a tap: item and action */
            sel = k >> 4 & 255;
            k = (k & 15) == 1 ? MK_LEFT : (k & 15) == 2 ? MK_RIGHT : MK_OK;
            if (sel == IT_RESUME || sel == IT_QUIT) k = MK_OK;
            if (sel != IT_QUIT) quit_armed = 0;
        }
        switch (k) {
        case MK_UP: sel = step(-1); quit_armed = 0; dirty = 1; break;
        case MK_DOWN: sel = step(1); quit_armed = 0; dirty = 1; break;
        case MK_LEFT: case MK_RIGHT: if (sel != IT_RESUME && sel != IT_QUIT) item_change(sel, k == MK_LEFT ? -1 : 1); dirty = 1; break;
        case MK_OK: closing = item_change(sel, 0); dirty = 1; break;
        case MK_BACK: closing = 1; break;
        }
        if (closing) break;
        if (dirty || host_ms() - last_draw > 250) {   /* redraw on change; re-present for window resizes / toggles */
            draw();   /* also picks up a fullscreen state that changed asynchronously */
            gpu_menu_present(px, pw, ph);
            last_draw = host_ms();
            dirty = 0;
        }
        Sleep(10);
    }
    /* nothing that closed the menu may reach the game: wait for every key and button to be released (max 2 s) */
    for (double t = host_ms(); host_ms() - t < 2000 && (menu_pad_buttons() || menu_keys_down());) {
#ifdef __ANDROID__
        rc_sched_yield();
#elif !defined(_WIN32)
        extern void linux_pump_events(void);
        linux_pump_events();
#endif
        Sleep(10);
    }
    g_menu_open = 0;
    double paused = host_ms() - t0;
    sched_pause_add((uint64_t)(paused * 10000.0));
    g_audio_hold = 0;
    LOG("[menu] closed after %.1f s\n", paused / 1000.0);
}
