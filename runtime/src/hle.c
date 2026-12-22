/* Host implementations of guest library functions (recomp/hle.txt; XDK 5659 addresses from tools/oovpa_scan.py).
 * XPP input: the game sees RC_PADS gamepads (default 1) on ports 0..N-1, fed by the host's XInput controllers and,
 * on port 0, the keyboard. THUG never calls XGetDevices/XGetDeviceChanges: it retries XInputOpen per port.
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "hdmovie.h"

volatile double g_input_t0;   /* RC_INPUTSYNC: input script time zero */

/* stdcall return: pop return address + nargs, set eax */
static void ret_std(X86Context *c, int nargs, uint32_t eax) {
    c->eax = eax;
    c->esp += 4 + 4 * nargs;
}

/* ---- host gamepads: SDL3 (every controller SDL knows: Xbox, PlayStation, Switch, Steam, 8BitDo, ... see
 * pad_sdl.c); on Windows without SDL3.dll next to the exe, XInput (loaded dynamically: the exe runs without it) ---- */
static DWORD (WINAPI *host_get_state)(DWORD, void *);
static DWORD (WINAPI *host_set_state)(DWORD, void *);

/* WINAPI-typed wrappers: no cast across calling conventions (DXVK Native's WINAPI may be ms_abi) */
static DWORD WINAPI sdl_get_state(DWORD port, void *s) { return pad_sdl_get_state(port, s); }
static DWORD WINAPI sdl_set_state(DWORD port, void *v) { return pad_sdl_set_state(port, v); }

static void host_xinput_init(void) {
    static int done;
    if (done++) return;
    if (pad_sdl_init()) {   /* SDL3 gamepads (pad_sdl.c), same XINPUT_STATE layout */
        host_get_state = sdl_get_state;
        host_set_state = sdl_set_state;
        return;
    }
    HMODULE m = LoadLibraryA("xinput1_4.dll");
    if (!m) m = LoadLibraryA("xinput9_1_0.dll");
    if (m) host_get_state = (void *)GetProcAddress(m, "XInputGetState");
    if (m) host_set_state = (void *)GetProcAddress(m, "XInputSetState");
}

#define PAD_HANDLE 0x7A000000u   /* port in low bits */
#define ERROR_DEVICE_NOT_CONNECTED_ 1167

static uint32_t packet;

static int our_focus(void) {
    DWORD pid = 0;
    HWND f = GetForegroundWindow();
    if (!f) return 0;
    GetWindowThreadProcessId(f, &pid);
    return pid == GetCurrentProcessId();
}
static int key(int vk) { return vk && (GetAsyncKeyState(vk) & 0x8000) != 0; }

/* Typing on the PC keyboard. THUG keeps the PS2 USB-keyboard path: the on-screen keyboard script
 * (create_onscreen_keyboard, scripts/engine/menu/keyboard.qb) calls StartKeyboardHandler, whose task (0xFA660) polls
 * GetKeyboardInput(buf) every frame and runs the script handle_keyboard_input for each char: 0x20..0x7E text, 0x19
 * enter (got_enter), 0x18 backspace (got_backspace). On Xbox the function is a stub returning 0; here the handler task
 * gets what the window received (WM_CHAR / SDL text input), one char per call. Other tasks poll it too (menu arrows
 * 0x14..0x17 at 0xF9A60, and more) and get nothing, so they cannot eat typed chars. While the handler task polls, the
 * letter keys stop driving the pad so typing does not also press buttons. */
static char kbd_q[256];
static volatile unsigned kbd_head, kbd_tail;   /* window thread writes head, guest thread reads tail */
static volatile uint32_t kbd_poll_ms;           /* last poll by the keyboard handler task (GetTickCount) */
static int kbd_typing(void) { return kbd_poll_ms && GetTickCount() - kbd_poll_ms < 1000; }
void kbd_text_push(int ch) {
    if (ch == 13 || ch == 10) ch = 0x19;   /* Enter */
    else if (ch == 8) ch = 0x18;           /* Backspace */
    else if (ch < 0x20 || ch > 0x7E) return;
    if (!kbd_typing() || kbd_head - kbd_tail >= sizeof kbd_q) return;
    kbd_q[kbd_head % sizeof kbd_q] = (char)ch;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    kbd_head++;
}

/* keyboard on port 0: arrows = D-pad, Enter = START, Backspace = BACK, Z/X/C/V = A/B/X/Y, F/G = Black/White,
 * Q/E = LT/RT, WASD = left stick, IJKL = right stick */
static const int kb_dpad[6] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_BACK};
static const int kb_analog[8] = {'Z', 'X', 'C', 'V', 'F', 'G', 'Q', 'E'};

/* host XINPUT_STATE: dwPacketNumber, wButtons, bLeftTrigger, bRightTrigger, sThumbLX LY RX RY */
typedef struct { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } HostXState;

/* Button icons (rt.h GLY_*): the game's A B X Y Black White icons follow the controller in use. Auto: the device
 * that last gave input on port 0 (a pad, or the keyboard) picks the set. RC_GLYPHS forces one. */
volatile uint8_t g_glyph[6];
static void pick_glyphs(int pad_present, int pad_used, int kb_used) {
    static int mode = -1, last = -1;   /* last: -1 none yet, 0 pad, 1 keyboard */
    if (mode < 0) {
        const char *e = getenv("RC_GLYPHS");
        mode = !e || !*e ? 0 : !strcmp(e, "xbox") ? 1 : !strcmp(e, "playstation") ? 2 : !strcmp(e, "nintendo") ? 3 :
               !strcmp(e, "keyboard") ? 4 : !strcmp(e, "original") ? 5 : 0;
    }
    if (pad_used) last = 0;
    else if (kb_used) last = 1;
    int labels[4], style = pad_sdl_style(0, labels), set;
    if (mode) set = mode;
    else if (last == 1 || (last < 0 && !pad_present)) set = 4;   /* no pad yet: the keyboard */
    else set = style == PAD_STYLE_PS ? 2 : style == PAD_STYLE_NINTENDO ? 3 : 1;
    uint8_t g[6] = {0};
    if (set == 2) {
        g[0] = GLY_PS_CROSS; g[1] = GLY_PS_CIRCLE; g[2] = GLY_PS_SQUARE; g[3] = GLY_PS_TRIANGLE; g[4] = GLY_R1; g[5] = GLY_L1;
    } else if (set == 3) {
        /* SDL buttons are by position (south = the game's A); a Nintendo pad prints B there. Labels from SDL when
         * known, else the Switch layout */
        static const uint8_t sw[4] = {GLY_N_B, GLY_N_A, GLY_N_Y, GLY_N_X};
        for (int i = 0; i < 4; i++)
            g[i] = mode != 3 && labels[i] >= 1 && labels[i] <= 4 ? (uint8_t)(GLY_N_A + labels[i] - 1) : sw[i];
        g[4] = GLY_R; g[5] = GLY_L;
    } else if (set == 4) {
        g[0] = GLY_K_Z; g[1] = GLY_K_X; g[2] = GLY_K_C; g[3] = GLY_K_V; g[4] = GLY_K_F; g[5] = GLY_K_G;
    } else if (set == 1) {   /* today's Xbox pads: A B X Y as on the original, Black/White are now RB/LB */
        g[4] = GLY_RB; g[5] = GLY_LB;
    }
    for (int i = 0; i < 6; i++) g_glyph[i] = g[i];
}

/* guest XINPUT_STATE: dwPacketNumber, wButtons, bAnalogButtons[8] (A B X Y BLACK WHITE LT RT), sThumbLX LY RX RY */
volatile int g_invert_x = -1, g_invert_y = -1;   /* set by the F1 menu (-1: RC_INVERTX / RC_INVERTY) */
static void fill_state(uint32_t dst, int port) {
    extern void mouse_poll(void);
    if (port == 0) mouse_poll();   /* mouse.c: mouse look turns the player controller */
    HostXState h;
    memset(&h, 0, sizeof h);
    host_xinput_init();
    int pad_present = host_get_state && host_get_state((DWORD)port, &h) == 0;
    int pad_used = h.buttons || h.lt > 40 || h.rt > 40 || h.lx > 12000 || h.lx < -12000 || h.ly > 12000 ||
                   h.ly < -12000 || h.rx > 12000 || h.rx < -12000 || h.ry > 12000 || h.ry < -12000;
    uint16_t b = h.buttons;
    /* host: up 1, down 2, left 4, right 8, start 0x10, back 0x20, LS 0x40, RS 0x80, LB 0x100, RB 0x200,
     * A 0x1000, B 0x2000, X 0x4000, Y 0x8000. Guest digital: same low byte. LB/RB -> White/Black. */
    uint16_t buttons = b & 0xFF;
    uint8_t analog[8] = {
        b & 0x1000 ? 255 : 0, b & 0x2000 ? 255 : 0, b & 0x4000 ? 255 : 0, b & 0x8000 ? 255 : 0,
        b & 0x0200 ? 255 : 0, b & 0x0100 ? 255 : 0, h.lt, h.rt};
    if (port == 0 && (b & 0xC0) == 0xC0) {   /* L3+R3: in-game menu (menu.c) */
        extern volatile int g_menu_req;
        g_menu_req = 1;
    }
    int kb_used = 0;
    if (port == 0 && our_focus()) {
        int typing = kbd_typing();
        for (int i = 0; i < 6 && !typing; i++) kb_used |= key(kb_dpad[i]);
        for (int i = 0; i < 8 && !typing; i++) kb_used |= key(kb_analog[i]);
        kb_used |= !typing && (key('W') || key('A') || key('S') || key('D') || key('I') || key('J') || key('K') || key('L'));   /* text entry polling the keyboard: only the arrows still act as the D-pad */
        for (int i = 0; i < (typing ? 4 : 6); i++) if (key(kb_dpad[i])) buttons |= 1u << i;
        for (int i = 0; i < 8 && !typing; i++) if (key(kb_analog[i])) analog[i] = 255;
        if (typing) goto kb_done;
        if (key('W')) h.ly = 32767;
        if (key('S')) h.ly = -32767;
        if (key('A')) h.lx = -32767;
        if (key('D')) h.lx = 32767;
        if (key('I')) h.ry = 32767;
        if (key('K')) h.ry = -32767;
        if (key('J')) h.rx = -32767;
        if (key('L')) h.rx = 32767;
        /* PC-shooter keys next to the console layout: Space jump (Y), R reload (X), Ctrl duck (L3) */
        if (key(VK_SPACE)) analog[3] = 255, kb_used = 1;
        if (key('R')) analog[2] = 255, kb_used = 1;
        if (key(VK_CONTROL)) buttons |= 0x40, kb_used = 1;
        extern void mouse_buttons(uint16_t *, uint8_t *);
        mouse_buttons(&buttons, analog);
    kb_done:;
    }
    if (port < 2) {   /* RC_INPUT=<s>:<button>[:<dur s>],... scripted pad 0 input (guest seconds; default 0.15 s);
                       * RC_INPUT2 = the same for pad 1 */
        static struct { double t, d; int btn; } evs[2][256];
        static int nevs[2] = {-1, -1};
        if (nevs[port] < 0) {
            int nev = 0;
            static const char *names[] = {"UP", "DOWN", "LEFT", "RIGHT", "START", "BACK", "LS", "RS",
                                          "A", "B", "X", "Y", "BLACK", "WHITE", "LT", "RT",
                                          "LUP", "LDOWN", "LLEFT", "LRIGHT", "MENU", "RUP", "RDOWN", "RLEFT", "RRIGHT"};
            const char *e = getenv(port ? "RC_INPUT2" : "RC_INPUT");
            char buf[4096];
            snprintf(buf, sizeof buf, "%s", e ? e : "");
            for (char *tok = strtok(buf, ","); tok && nev < 256; tok = strtok(NULL, ",")) {
                char name[16] = {0};
                double t = 0, d = 0.15;
                if (sscanf(tok, "%lf:%15[A-Z]:%lf", &t, name, &d) < 2) continue;
                for (int k = 0; k < 25; k++)
                    if (!strcmp(name, names[k])) { evs[port][nev].t = t; evs[port][nev].d = d; evs[port][nev].btn = k; nev++; break; }
            }
            if (nev) LOG("[input] pad %d: %d scripted events\n", port, nev);
            nevs[port] = nev;
        }
        /* RC_INPUTSYNC=<text>: script times count from the first file open whose path contains it (fs.c), e.g.
         * Menu_BG.xmv = the title screen; menu load times vary from run to run */
        extern volatile double g_input_t0;
        static int sync = -1;
        if (sync < 0) sync = getenv("RC_INPUTSYNC") != NULL;
        double now = sched_now_100ns() / 1e7 - g_input_t0;
        if (sync && g_input_t0 == 0) now = -1;
        for (int i = 0; i < nevs[port]; i++) {
            if (now < evs[port][i].t || now >= evs[port][i].t + evs[port][i].d) continue;
            int k = evs[port][i].btn;
            if (k < 8) buttons |= 1u << k;
            else if (k < 16) analog[k - 8] = 255;
            else if (k == 16) h.ly = 32767;
            else if (k == 17) h.ly = -32767;
            else if (k == 18) h.lx = -32767;
            else if (k == 19) h.lx = 32767;
            else if (k >= 21) {   /* right stick, as a physical pad (before the camera inversion below) */
                if (k == 21) h.ry = 32767; else if (k == 22) h.ry = -32767; else if (k == 23) h.rx = -32767; else h.rx = 32767;
            }
            else { extern volatile int g_menu_req; g_menu_req = 1; evs[port][i].t = -1e9; }   /* MENU: once */
        }
    }
    if (port == 0) pick_glyphs(pad_present, pad_used, kb_used);
    WR32(dst, ++packet);
    WR16(dst + 4, buttons);
    memcpy(g_mem + dst + 6, analog, 8);
    WR16(dst + 14, (uint16_t)h.lx);
    WR16(dst + 16, (uint16_t)h.ly);
    {   /* right stick (camera): as the Xbox game reads it (stick up looks up, left turns left). RC_INVERTX=1 /
         * RC_INVERTY=1 invert that axis (launcher "Camera", F1 menu). The THUG default flipped both axes, which in
         * Republic Commando inverted the look and swapped left and right. */
        static int ix = -1, iy = -1;
        if (ix < 0) { const char *e = getenv("RC_INVERTX"); ix = e && *e == '1'; }
        if (iy < 0) { const char *e = getenv("RC_INVERTY"); iy = e && *e == '1'; }
        if (g_invert_x >= 0) ix = g_invert_x;
        if (g_invert_y >= 0) iy = g_invert_y;
        if (ix) h.rx = (SHORT)(h.rx == -32768 ? 32767 : -h.rx);
        if (iy) h.ry = (SHORT)(h.ry == -32768 ? 32767 : -h.ry);
    }
    WR16(dst + 18, (uint16_t)h.rx);
    WR16(dst + 20, (uint16_t)h.ry);
}

/* in-game menu input (menu.c): pad 0 in XInput layout, left stick folded into the D-pad bits */
uint32_t menu_pad_buttons(void) {
    HostXState h;
    memset(&h, 0, sizeof h);
    host_xinput_init();
    if (host_get_state) host_get_state(0, &h);
    uint32_t b = h.buttons;
    if (h.ly > 16000) b |= 1;
    if (h.ly < -16000) b |= 2;
    if (h.lx < -16000) b |= 4;
    if (h.lx > 16000) b |= 8;
    return b;
}
int menu_keys_down(void) {
    static const int k[] = {VK_RETURN, VK_SPACE, VK_ESCAPE, VK_F1, VK_BACK, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, 'Z', 'X'};
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) if (key(k[i])) return 1;
    return 0;
}

/* RC_PADS=N: gamepads on ports 0..N-1 (1 or 2, default 1; the game is two players at most) */
static uint32_t pad_mask(void) {
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("RC_PADS");
        n = e ? atoi(e) : 1;
        if (n < 1) n = 1;
        if (n > 2) n = 2;
    }
    return (1u << n) - 1;
}
static int pad_ok(uint32_t h) { return (h & ~3u) == PAD_HANDLE && (pad_mask() >> (h & 3) & 1); }

/* Level skip. UGameEngine::LoadMap (0x124114, thiscall, arg 0 = const FURL&) loads every map. FURL (TCHAR = char,
 * TArray = {Data, Num & 0x1FFFFFFF}, 8 bytes): +00 Protocol, +08 Host, +10 Port, +14 Map, +1C Options, +24 Portal,
 * +2C Valid. Every load is logged as "[level] <map>". RC_LEVEL=<map> (GEO_01A, RAS_02B, YYY_05C ...; the files in
 * LinearMaps) replaces the first map that is not Entry (New Game's PRO); RC_LEVELBOOT=1 replaces Entry itself at
 * boot instead (no menus, no profile). The game's URL keeps its own strings: the hook passes a copy whose Map points
 * to a buffer of ours, and LoadMap copies what it keeps. */
static void url_map(uint32_t url, char *s, int n) {
    uint32_t p = RD32(url + 0x14), len = RD32(url + 0x18) & 0x1FFFFFFF;
    int k = 0;
    for (; p && k < n - 1 && (uint32_t)k < len && RD8(p + k); k++) s[k] = (char)RD8(p + k);
    s[k] = 0;
}
static void load_map_hook(X86Context *c) {
    uint32_t url = RD32(c->esp + 4);
    char m[64];
    url_map(url, m, sizeof m);
    static int done;
    const char *lv = getenv("RC_LEVEL");
    const char *boot = getenv("RC_LEVELBOOT");
    int is_entry = !_stricmp(m, "Entry") || !_stricmp(m, "Entry.ctm");
    if (!done && lv && *lv && strlen(lv) < 48 && (boot && *boot == '1' ? is_entry : !is_entry)) {
        done = 1;
        static uint32_t copy;
        if (!copy) copy = mem_alloc(0x80, 16);
        if (copy) {
            for (uint32_t i = 0; i < 0x30; i += 4) WR32(copy + i, RD32(url + i));
            uint32_t buf = copy + 0x30, n = (uint32_t)strlen(lv);
            for (uint32_t i = 0; i <= n; i++) WR8(buf + i, (uint8_t)lv[i]);
            WR32(copy + 0x14, buf);
            WR32(copy + 0x18, n + 1);
            WR32(c->esp + 4, copy);
            LOG("[level] %s -> %s (RC_LEVEL)\n", m, lv);
            return;
        }
    }
    LOG("[level] %s\n", m);
}

extern volatile uint32_t g_vblanks;
/* recomp/hooks.txt entry hooks (RC_HOOKLOG=1 logs registers and the first stack slots) */
void x86_hook(X86Context *c, uint32_t va) {
    if (va == 0x124114) { load_map_hook(c); return; }
    if (va == 0x1168F) {   /* RC fatal-error screen (ends in `jmp $`): arg = message key, "OutOfMemory" or other */
        char s[128] = "";
        uint32_t p = ARG(0);
        for (int i = 0; p && i < 127 && RD8(p + i); i++) s[i] = (char)RD8(p + i);
        LOG("[rc] fatal error screen \"%s\" (ret %08X)\n", s, RD32(c->esp));
        return;
    }
    if ((va == 0x3AC03C || va == 0x3AC07D) && ARG(0) == 0x3AA9B4) {
        /* XGetDevices / XGetDeviceChanges(XDEVICE_TYPE_GAMEPAD 0x3AA9B4): XPP_DEVICE_TYPE {CurrentConnected,
         * ChangeConnected, PreviousConnected}. No USB stack fills it here: mark the emulated pads connected and
         * flag the change once, so the game sees an insertion and calls XInputOpen. */
        uint32_t t = ARG(0), m = pad_mask();
        if (RD32(t) != m) { WR32(t, m); WR32(t + 4, RD32(t + 4) | (m ^ RD32(t + 8))); }
        return;
    }
    if (va == 0x2D4715) {   /* XMV writes a picture: (decoder, D3DSurface *) */
        uint32_t d = ARG(0), at = 0;
        const char *path = NULL;
        for (; at < 0x180 && !(path && strstr(path, ".xmv")); at += 4) path = fs_path_of(RD32(d + at));   /* its file handle */
        if (getenv("RC_XMVLOG")) LOG("[xmv] vb %u game %u t %u base %u | time %u surface %08X file %s at +%X\n", g_vblanks, RD32(0x3A9028), (unsigned)(sched_now_100ns() / 10000), RD32(d + 0xB8), RD32(d + 0xE4), RD32(ARG(1) + 4), path ? path : "?", at - 4);
        if (path) hdmovie_show(path, RD32(d + 0xE4), RD32(ARG(1) + 4) & 0x03FFFFFF);
        return;
    }
    static int on = -1;
    if (on < 0) on = getenv("RC_HOOKLOG") != NULL;
    if (on) LOG("[hook] %06X eax %08X ecx %08X edx %08X ebx %08X | %08X %08X %08X %08X %08X\n", va, c->eax, c->ecx,
                c->edx, c->ebx, RD32(c->esp), RD32(c->esp + 4), RD32(c->esp + 8), RD32(c->esp + 12), RD32(c->esp + 16));
    if (on && c->ecx < RAM_SIZE) LOG("[hook]   [ecx] %08X [ecx+4] %08X\n", RD32(c->ecx), RD32(c->ecx + 4));
}
void script_file_event(const char *path) { (void)path; }

void x86_hle(X86Context *c, uint32_t va) {
    switch (va) {
    case 0x3AB2C8: /* VOID XInitDevices(DWORD n, PXDEVICE_PREALLOC_TYPE types) */
        ret_std(c, 2, 0);
        return;
    case 0x3ABF12: /* HANDLE XInputOpen(type, DWORD port, DWORD slot, PXINPUT_POLLING_PARAMETERS) */
        ret_std(c, 4, ARG(1) < 4 && (pad_mask() >> ARG(1) & 1) ? PAD_HANDLE | ARG(1) : 0);
        return;
    case 0x3ABF68: /* VOID XInputClose(HANDLE) */
        ret_std(c, 1, 0);
        return;
    case 0x3ABF74: /* DWORD XInputGetState(HANDLE, PXINPUT_STATE) */
        if (!pad_ok(ARG(0))) { ret_std(c, 2, ERROR_DEVICE_NOT_CONNECTED_); return; }
        fill_state(ARG(1), (int)(ARG(0) & 3));
        ret_std(c, 2, 0);
        return;
    case 0x3ABFE7: { /* DWORD XInputSetState(HANDLE, PXINPUT_FEEDBACK): XINPUT_FEEDBACK_HEADER = dwStatus, hEvent,
                      * Reserved[58]; then wLeftMotorSpeed (+0x42), wRightMotorSpeed (+0x44). Completes at once. */
        uint32_t h = ARG(0), fb = ARG(1);
        host_xinput_init();
        if (host_set_state && pad_ok(h)) {
            WORD v[2] = {RD16(fb + 0x42), RD16(fb + 0x44)};
            host_set_state((h - PAD_HANDLE) & 3, v);
        }
        WR32(fb, 0);
        ret_std(c, 2, 997);   /* ERROR_IO_PENDING; dwStatus already says done */
        return;
    }
    case 0x8BE20: { /* int GetKeyboardInput(char *buf) (cdecl): typed chars, for the keyboard handler task only */
        uint32_t buf = ARG(0), n = 0;
        if (RD32(c->esp) != 0xFA688u) { c->eax = 0; c->esp += 4; return; }
        if (!kbd_typing()) LOG("[input] text entry open: typing goes to the game\n");
        kbd_poll_ms = GetTickCount() | 1;
        {   /* RC_TYPE=<s>:<text>[,...] scripted typing (guest seconds; '|' = Enter, '<' = Backspace) */
            static struct { double t; char s[64]; } ev[16];
            static int nev = -1;
            if (nev < 0) {
                nev = 0;
                char b[1024];
                snprintf(b, sizeof b, "%s", getenv("RC_TYPE") ? getenv("RC_TYPE") : "");
                for (char *tok = strtok(b, ","); tok && nev < 16; tok = strtok(NULL, ","))
                    if (sscanf(tok, "%lf:%63[^,]", &ev[nev].t, ev[nev].s) == 2) nev++;
            }
            double now = sched_now_100ns() / 1e7;
            for (int i = 0; i < nev && kbd_typing(); i++) {
                if (!ev[i].s[0] || now < ev[i].t) continue;
                for (const char *p = ev[i].s; *p; p++) kbd_text_push(*p == '|' ? 13 : *p == '<' ? 8 : *p);
                ev[i].s[0] = 0;
            }
        }
        if (kbd_tail != kbd_head) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            WR8(buf, (uint8_t)kbd_q[kbd_tail % sizeof kbd_q]);
            kbd_tail++;
            n = 1;
        }
        c->eax = n;
        c->esp += 4;
        return;
    }
    default:
        if (dsound_hle(c, va)) return;
        rt_fatal("no HLE implementation for %08X (ret %08X)", va, RD32(c->esp));
    }
}
