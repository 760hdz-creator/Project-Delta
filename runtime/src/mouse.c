/* Mouse: PC-shooter look and buttons.
 *
 * Look is direct: every guest input poll (XInputGetState, port 0) adds the raw mouse counts since the last poll to the
 * player controller's Rotation (FRotator ints, 65536 per turn), so the view turns exactly as far as the mouse moved:
 * no stick curve, no joystick acceleration (XBoxPlayerInput JoyTimeToMax / response curves), no top speed. The pad's
 * right stick still turns through the game's own path.
 *
 * The controller is found through UE2 reflection (no symbols on the disc): GObjObjects = a TArray in .data whose
 * entries carry their own index at +4; UObject +0x20 = FNameEntry * (text at +0xC), +0x24 = class. Field layout
 * (UField super / next, UStruct children, UProperty offset) is worked out at run time from known Engine classes
 * (Actor's super is Object; Actor.Rotation = Actor.Location + 12) and logged as "[mouse] layout".
 *
 * Raw input (WM_INPUT) comes from the window thread; the cursor is hidden and held inside the window while the game
 * has focus and no menu of ours is open (windowed: only after a click in the window, so the title bar still drags).
 * Buttons: left = fire (RT), right = zoom (R3), middle = alt fire (B), wheel = next / previous weapon (D-pad slots
 * 1 2 3 5). Settings: RC_MOUSELOOK (default 1), RC_MOUSESENS (default 1), RC_INVERTMOUSE.
 * Debug: RC_MOUSE_TEST=<counts x per s>,<counts y per s>,<first s>,<last s> fakes motion (scripted runs),
 * RC_MOUSELOG=1 logs the look state once a second. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#ifdef _WIN32
#include <windows.h>
#endif

#define DATA_LO 0x3B3000u    /* .rdata .. image end: GObjObjects lives in .data */
#define DATA_HI 0x501000u
#define OBJ_NAME 0x20u
#define OBJ_CLASS 0x24u
#define UNITS_PER_COUNT (0.032f * 65536.0f / 360.0f)   /* same scale as the other recomps: 0.032 deg per count */

static int g_dx, g_dy, g_wheel;   /* __atomic: window thread adds, guest thread takes */
static int g_buttons;             /* bit 0 left, 1 right, 2 middle */
static int g_captured;
#define XCHG(v, n) __atomic_exchange_n(&(v), (n), __ATOMIC_ACQ_REL)
#define ADD(v, n) __atomic_fetch_add(&(v), (n), __ATOMIC_ACQ_REL)
#define OR(v, n) __atomic_fetch_or(&(v), (n), __ATOMIC_ACQ_REL)
#define AND(v, n) __atomic_fetch_and(&(v), (n), __ATOMIC_ACQ_REL)

/* ---------------------------------------------------------------- guest reads */

static int readable(uint32_t a, uint32_t n) {
#ifdef _WIN32
    static uintptr_t ok_lo, ok_hi;   /* last committed region seen */
    uintptr_t p = (uintptr_t)(g_mem + a);
    if (a < 0x10000u || (uint64_t)a + n > 0x80000000ull) return 0;
    if (p >= ok_lo && p + n <= ok_hi) return 1;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return 0;
    ok_lo = (uintptr_t)mi.BaseAddress, ok_hi = ok_lo + mi.RegionSize;
    return p + n <= ok_hi;
#else
    return a >= 0x10000u && (uint64_t)a + n <= 0x80000000ull;
#endif
}

static const char *name_of(uint32_t obj) {   /* the object's name, "" when unreadable */
    static char buf[72];
    buf[0] = 0;
    if (!obj || !readable(obj + OBJ_NAME, 4)) return buf;
    uint32_t e = RD32(obj + OBJ_NAME);
    if (!e || !readable(e + 0xC, 64)) return buf;
    int i = 0;
    for (; i < 64; i++) {
        uint8_t c = RD8(e + 0xC + i);
        if (!c) break;
        buf[i] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    buf[i] = 0;
    return buf;
}
static int named(uint32_t obj, const char *n) { return !strcmp(name_of(obj), n); }

/* ---------------------------------------------------------------- reflection */

static uint32_t g_objs;              /* address of GObjObjects {data, num, max} */
static uint32_t L_super, L_children, L_next, L_offset, L_shift;   /* layout, 0 until known */
static int layout_failed;

static uint32_t find_gobjects(void) {
    for (uint32_t a = DATA_LO; a < DATA_HI; a += 4) {
        if (!readable(a, 12)) { a = (a | 0xFFFu); continue; }
        uint32_t data = RD32(a), num = RD32(a + 4) & 0x1FFFFFFFu;   /* TArray count: 29 bits + flags (meshlod.c) */
        if (num < 1000 || num > 1000000 || (data & 3) || data < 0x510000u) continue;
        if (!readable(data, num * 4)) continue;
        int good = 0;
        for (uint32_t i = 0; i < 32; i++) {
            uint32_t o = RD32(data + i * 4);
            if (o && readable(o, 0x40) && RD32(o + 4) == i) good++;
        }
        if (good >= 24) return a;
        if (good >= 4) LOG("[mouse] GObjObjects candidate %X: %u entries, %d of 32 indexed\n", a, num, good);
    }
    static int logged;
    if (!logged++) LOG("[mouse] GObjObjects not found yet\n");
    return 0;
}

static uint32_t obj_count(void) { return g_objs ? RD32(g_objs + 4) & 0x1FFFFFFFu : 0; }
static uint32_t obj_at(uint32_t i) {
    uint32_t o = RD32(RD32(g_objs) + i * 4);
    return o && readable(o, 0x40) ? o : 0;
}

/* the class object named n (its class is named "Class") */
static uint32_t find_class(const char *n) {
    for (uint32_t i = 0, c = obj_count(); i < c; i++) {
        uint32_t o = obj_at(i);
        if (o && named(o, n) && named(RD32(o + OBJ_CLASS), "Class")) return o;
    }
    return 0;
}

static uint32_t field_named(uint32_t cls, const char *n) {   /* in cls only, not its supers */
    uint32_t f = readable(cls + L_children, 4) ? RD32(cls + L_children) : 0;
    for (int k = 0; f && k < 4000 && readable(f, 0x60); k++, f = RD32(f + L_next))
        if (named(f, n)) return f;
    return 0;
}

static uint32_t prop_offset(uint32_t cls, const char *n) {   /* byte offset of property n in cls or its supers, 0 if none */
    for (int d = 0; cls && d < 16 && readable(cls, 0x60); d++, cls = RD32(cls + L_super)) {
        uint32_t f = field_named(cls, n);
        if (f) return RD32(f + L_offset) >> L_shift;
    }
    return 0;
}

static int find_layout(void) {
    uint32_t actor = find_class("Actor"), object = find_class("Object");
    if (!actor || !object) { LOG("[mouse] layout: no Actor/Object class (%X %X)\n", actor, object); return 0; }
    for (uint32_t s = 0x28; s <= 0x40 && !L_super; s += 4)
        if (RD32(actor + s) == object) L_super = s;
    for (uint32_t c = 0x30; c <= 0xA0 && !L_children; c += 4)
        for (uint32_t n = 0x28; n <= 0x40 && !L_children; n += 4) {
            L_children = c, L_next = n;
            uint32_t loc = field_named(actor, "Location"), rot = field_named(actor, "Rotation");
            if (!loc || !rot) { L_children = 0; continue; }
            for (uint32_t k = 0x30; k <= 0x90 && !L_offset; k += 4)
                for (uint32_t sh = 0; sh <= 16 && !L_offset; sh += 16) {   /* a whole word, or its high half */
                    uint32_t a = RD32(loc + k) >> sh, b = RD32(rot + k) >> sh;
                    if (a && a < 0x2000 && b == a + 12) L_offset = k, L_shift = sh;
                }
            if (!L_offset) {
                LOG("[mouse] layout: children +%X next +%X has Location/Rotation, no offset\n", c, n);
                for (uint32_t k = 0x28; k < 0x70; k += 4) LOG("[mouse]   +%02X loc %08X rot %08X\n", k, RD32(loc + k), RD32(rot + k));
                L_children = 0;
            }
        }
    LOG("[mouse] layout: GObjObjects %X (%u objects), super +%X children +%X next +%X offset +%X >> %u\n", g_objs,
        obj_count(), L_super, L_children, L_next, L_offset, L_shift);
    return L_super && L_children && L_offset;
}

/* ---------------------------------------------------------------- the player */

static uint32_t g_ctrl_class;        /* PlayerController */
static uint32_t g_pc, g_pc_cls;      /* the local player's controller and its class */
static uint32_t O_rot, O_pawn, O_player, O_level, O_pauser;

static int is_controller_class(uint32_t cls) {
    for (int d = 0; cls && d < 16 && readable(cls, 0x60); d++, cls = RD32(cls + L_super))
        if (cls == g_ctrl_class) return 1;
    return 0;
}

static uint32_t find_player(void) {
    if (!g_ctrl_class && !(g_ctrl_class = find_class("PlayerController"))) return 0;
    uint32_t best = 0;
    for (uint32_t i = 0, c = obj_count(); i < c; i++) {
        uint32_t o = obj_at(i);
        if (!o) continue;
        uint32_t cls = RD32(o + OBJ_CLASS);
        if (cls == g_ctrl_class || is_controller_class(cls)) {
            if (!O_player) {
                O_rot = prop_offset(cls, "Rotation"), O_pawn = prop_offset(cls, "Pawn"), O_player = prop_offset(cls, "Player");
                O_level = prop_offset(cls, "Level");
            }
            if (O_player && readable(o + O_player, 4) && RD32(o + O_player)) { best = o; break; }   /* has a viewport */
        }
    }
    if (best) {
        g_pc_cls = RD32(best + OBJ_CLASS);
        uint32_t lvl = O_level ? RD32(best + O_level) : 0;
        if (lvl && readable(lvl, 0x40)) O_pauser = prop_offset(RD32(lvl + OBJ_CLASS), "Pauser");
        LOG("[mouse] player controller %X (%s), Rotation +%X Pawn +%X Player +%X Level +%X Pauser +%X\n", best,
            name_of(g_pc_cls), O_rot, O_pawn, O_player, O_level, O_pauser);
    }
    return best;
}

static int still_valid(uint32_t pc) {
    return pc && readable(pc, 0x40) && RD32(pc + OBJ_CLASS) == g_pc_cls && RD32(pc + 4) < obj_count() &&
           obj_at(RD32(pc + 4)) == pc && O_player && RD32(pc + O_player);
}

/* ---------------------------------------------------------------- per poll */

static double now_s(void) { return sched_now_100ns() / 1e7; }

static int setting(const char *k, int def) { const char *e = getenv(k); return e && *e ? atoi(e) : def; }
static float settingf(const char *k, float def) { const char *e = getenv(k); return e && *e ? (float)atof(e) : def; }

int mouse_look_live;   /* the last poll turned the view from the mouse */

void mouse_poll(void) {
    static double last_scan, last_log;
    static float carry_x, carry_y;
    static long long total_x, total_units;
    static const char *test;
    static int test_init;
    double t = now_s();
    int dx = XCHG(g_dx, 0), dy = XCHG(g_dy, 0);
    if (!test_init) {
        test_init = 1, test = getenv("RC_MOUSE_TEST");
    }
    if (test && *test) {   /* counts per second over [first, last) guest seconds; ";" separates more segments */
        static double last_t;
        float cx = 0, cy = 0, a = 0, b = 0;
        int in = 0;
        for (const char *q = test; q && !in; q = strchr(q, ';') ? strchr(q, ';') + 1 : NULL)
            in = sscanf(q, "%f,%f,%f,%f", &cx, &cy, &a, &b) == 4 && t >= a && t < b;
        if (in && last_t > 0) {
            static double fx, fy;
            double dt = t - last_t;
            fx += cx * dt, fy += cy * dt;
            dx = (int)fx, dy = (int)fy;
            fx -= dx, fy -= dy;
        }
        last_t = t;
    }
    extern int menu_is_open(void);
    mouse_look_live = 0;
    if (!setting("RC_MOUSELOOK", 1) || menu_is_open()) return;
    if (!g_objs && !layout_failed && t - last_scan > 1.0) {
        last_scan = t;
        if ((g_objs = find_gobjects()) && !find_layout()) { layout_failed = 1; LOG("[mouse] layout not found: mouse look off\n"); }
    }
    if (!g_objs || layout_failed) return;
    if (!still_valid(g_pc)) {
        g_pc = 0;
        if (t - last_scan < 1.0) return;
        last_scan = t;
        if (!(g_pc = find_player()) || !O_rot) return;
    }
    static int state = -1;
    int st = 0;
    if (O_pauser && O_level) {   /* game paused (its menus): the view must not turn behind them */
        uint32_t lvl = RD32(g_pc + O_level);
        if (lvl && readable(lvl + O_pauser, 4) && RD32(lvl + O_pauser)) st = 1;
    }
    if (!st && O_pawn && !RD32(g_pc + O_pawn)) st = 2;   /* no body to look with (cinematics, between lives) */
    if (st != state) {
        static const char *why[] = {"live", "game paused", "no pawn"};
        LOG("[mouse] look %s (t %.1f)\n", why[st], t);
        state = st;
    }
    if (st) return;
    mouse_look_live = 1;
    float sens = settingf("RC_MOUSESENS", 1.0f);
    if (sens < 0.05f) sens = 0.05f;
    float ux = dx * UNITS_PER_COUNT * sens + carry_x, uy = -dy * UNITS_PER_COUNT * sens + carry_y;
    if (setting("RC_INVERTMOUSE", 0)) uy = -uy;
    int yaw = (int)ux, pitch = (int)uy;
    carry_x = ux - yaw, carry_y = uy - pitch;
    total_x += dx, total_units += yaw;
    uint32_t r = g_pc + O_rot;
    if (yaw) WR32(r + 4, RD32(r + 4) + (uint32_t)yaw);
    if (pitch) {
        int p = (int16_t)(uint16_t)RD32(r);   /* -32768..32767, + = up */
        int np = p + pitch;                    /* the stick's limits (measured): 18000 up, 16384 down (UE2) */
        if (np > 18000) np = 18000 > p ? 18000 : p;
        if (np < -16384) np = -16384 < p ? -16384 : p;
        WR32(r, (uint32_t)(np & 0xFFFF));
    }
    if (setting("RC_MOUSELOG", 0) && t - last_log >= 1.0) {
        last_log = t;
        LOG("[mouse] t %.1f pc %X rot %d %d total counts %lld units %lld\n", t, g_pc, (int)(int16_t)RD32(r), (int)RD32(r + 4),
            total_x, total_units);
    }
}

/* Pad bits from the mouse buttons and wheel, port 0 (hle.c fill_state). buttons: XINPUT digital (D-pad 1 2 4 8,
 * R3 0x80); analog[1] = B, analog[7] = RT. */
void mouse_buttons(uint16_t *buttons, uint8_t analog[8]) {
    static int hold, slot;
    static const uint16_t dpad[4] = {1, 8, 4, 2};   /* weapon slots 1 2 3 5: up right left down */
    if (!__atomic_load_n(&g_captured, __ATOMIC_ACQUIRE)) { XCHG(g_wheel, 0); return; }
    int b = __atomic_load_n(&g_buttons, __ATOMIC_ACQUIRE);
    if (b & 1) analog[7] = 255;
    if (b & 2) *buttons |= 0x80;
    if (b & 4) analog[1] = 255;
    int w = XCHG(g_wheel, 0);
    if (w && !hold) slot = (slot + (w < 0 ? 1 : 3)) & 3, hold = 6;   /* wheel down = next */
    if (hold > 0) { *buttons |= dpad[slot]; hold--; }
}

/* ---------------------------------------------------------------- window thread */

#ifdef _WIN32
static int g_clicked;   /* windowed: the player clicked into the window since it got focus */

static void release(HWND h) {
    (void)h;
    if (XCHG(g_captured, 0)) ClipCursor(NULL);
    XCHG(g_buttons, 0);
}

static void update_capture(HWND h) {
    extern int menu_is_open(void);
    static int scripted = -1;
    if (scripted < 0) scripted = getenv("RC_INPUT") != NULL || getenv("RC_HEADLESS") != NULL;
    int full = (GetWindowLongW(h, GWL_STYLE) & WS_POPUP) != 0;
    int want = !scripted && setting("RC_MOUSELOOK", 1) && GetForegroundWindow() == h && !IsIconic(h) && !menu_is_open() &&
               (full || g_clicked);
    if (!want) { release(h); return; }
    RECT rc;
    GetClientRect(h, &rc);
    MapWindowPoints(h, NULL, (POINT *)&rc, 2);
    ClipCursor(&rc);
    if (!XCHG(g_captured, 1)) SetCursor(NULL);
}

/* returns 1 when the message is handled here */
int mouse_wndproc(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res) {
    static int registered;
    if (!registered) {
        RAWINPUTDEVICE d = {1, 2, 0, h};   /* generic desktop, mouse */
        registered = RegisterRawInputDevices(&d, 1, sizeof d) ? 1 : -1;
        LOG("[mouse] raw input %s\n", registered > 0 ? "on" : "failed");
        SetTimer(h, 0x4D53, 100, NULL);   /* menus open and close without a window message */
    }
    switch (m) {
    case WM_INPUT: {
        RAWINPUT ri;
        UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)l, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) == (UINT)-1 ||
            ri.header.dwType != RIM_TYPEMOUSE)
            return 0;
        const RAWMOUSE *rm = &ri.data.mouse;
        if (!__atomic_load_n(&g_captured, __ATOMIC_ACQUIRE)) return 0;
        if (!(rm->usFlags & MOUSE_MOVE_ABSOLUTE)) {
            ADD(g_dx, (int)rm->lLastX);
            ADD(g_dy, (int)rm->lLastY);
        }
        USHORT f = rm->usButtonFlags;
        if (f & RI_MOUSE_LEFT_BUTTON_DOWN) OR(g_buttons, 1);
        if (f & RI_MOUSE_LEFT_BUTTON_UP) AND(g_buttons, ~1);
        if (f & RI_MOUSE_RIGHT_BUTTON_DOWN) OR(g_buttons, 2);
        if (f & RI_MOUSE_RIGHT_BUTTON_UP) AND(g_buttons, ~2);
        if (f & RI_MOUSE_MIDDLE_BUTTON_DOWN) OR(g_buttons, 4);
        if (f & RI_MOUSE_MIDDLE_BUTTON_UP) AND(g_buttons, ~4);
        if (f & RI_MOUSE_WHEEL) ADD(g_wheel, (int)(SHORT)rm->usButtonData);
        return 0;   /* DefWindowProc still runs (cleanup of the input) */
    }
    case WM_LBUTTONDOWN:
        if (!__atomic_load_n(&g_captured, __ATOMIC_ACQUIRE)) { g_clicked = 1; update_capture(h); *res = 0; return 1; }   /* the click only grabs the mouse */
        return 0;
    case WM_SETCURSOR:
        if (__atomic_load_n(&g_captured, __ATOMIC_ACQUIRE) && LOWORD(l) == HTCLIENT) { SetCursor(NULL); *res = TRUE; return 1; }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE) g_clicked = 0;
        update_capture(h);
        return 0;
    case WM_KILLFOCUS: g_clicked = 0; release(h); return 0;
    case WM_TIMER: if (w == 0x4D53) { update_capture(h); *res = 0; return 1; } return 0;
    case WM_SIZE: case WM_MOVE: update_capture(h); return 0;
    default: return 0;
    }
}
#endif
