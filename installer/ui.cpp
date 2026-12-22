// ProjectDelta-Setup.exe / launcher.exe: the setup and the launcher in one program, drawn with Dear ImGui on Direct3D 11.
// The look follows the "Katarn-class launcher" mockup (8gramlabs_project_delta_katarn_class_launcher.html): a clone
// commando helmet HUD, cyan visor light, squad accent colour. Every control writes a real setting (settings.ini
// [settings], RC_* keys the game reads at start) or runs a real job (install, update, verify, texture pack import).
//
//   (no arguments)                  the window: install from a disc image, or play / settings / updates once installed
//   --update --dir <folder> [--play] rebuild an install with this version (what the game's updater runs)
//   --uninstall --dir <folder>      remove an install (keeps out\ = saves)
//   --iso <image> [--dir <folder>]  start an install at once (testing)
// Test hooks (no screen capture): RC_LAUNCHER_SHOT=<file.bmp> renders hidden for 60 frames, saves the image and exits;
// RC_LAUNCHER_TAB=0..4 opens a module, RC_LAUNCHER_SIZE=<w>x<h> sets the client size, RC_LAUNCHER_MODAL=1 shows the
// install sequence.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"
#include "core.h"
#include "resource.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {

// ---- palette (the mockup's CSS variables) ----
ImU32 Rgba(int r, int g, int b, float a = 1.0f) { return IM_COL32(r, g, b, int(a * 255)); }
ImU32 Cyan(float a = 1.0f) { return Rgba(0, 229, 255, a); }
const ImU32 kText = Rgba(230, 246, 255), kText2 = Rgba(143, 180, 204), kMuted = Rgba(88, 120, 143);
const ImU32 kGreen = Rgba(34, 197, 94), kAmber = Rgba(245, 158, 11), kRed = Rgba(239, 68, 68);
const ImU32 kPanel = Rgba(9, 17, 26, 0.86f), kCard = Rgba(13, 25, 38, 0.78f), kCardHover = Rgba(18, 35, 52, 0.92f);

struct Squad { const char *name, *role, *num; int r, g, b; };
const Squad kSquads[4] = {{"ORANGE", "Default", "1", 255, 122, 26}, {"GREEN", "", "2", 34, 197, 94},
                          {"YELLOW", "", "3", 234, 179, 8}, {"RED", "", "4", 239, 68, 68}};
int g_squad;
bool g_highContrast;
ImU32 Accent(float a = 1.0f) { const Squad& s = kSquads[g_squad]; return Rgba(s.r, s.g, s.b, a); }

// ---- window, device ----
HWND g_hwnd;
ID3D11Device* g_dev;
ID3D11DeviceContext* g_ctx;
IDXGISwapChain1* g_swap;
ID3D11RenderTargetView* g_rtv;
ID3D11ShaderResourceView* g_iconSrv;
float g_s = 1.0f;                 // DPI scale
bool g_rebuildFonts, g_quit;
float g_captionBottom = 0;        // the header: drags the window
bool g_overInteractive;
ImFont *g_fUi, *g_fUiSm, *g_fDisplay, *g_fDisplayLg, *g_fMono, *g_fMonoSm;

// ---- state ----
std::wstring g_dir;               // the install (empty: none)
char g_dirBuf[MAX_PATH * 3];      // install folder field
char g_isoBuf[MAX_PATH * 3];      // disc image field
char g_packBuf[MAX_PATH * 3];     // texture pack (.7z or folder)
char g_hdBuf[MAX_PATH * 3];       // our HD pack's folder
bool g_desktop = true, g_startMenu = true;
int g_tab;
enum { TabDeploy, TabDisplay, TabControls, TabMods, TabDiag, TabCount };

struct LogLine { std::string text; ImU32 col; };
std::deque<LogLine> g_log;
bool g_logScroll;
std::string g_status = "STANDBY";
ImU32 g_statusCol = kText2;
std::atomic<int> g_progress{0};

// worker jobs (one at a time): events come back through a queue drained on the UI thread
std::mutex g_qm;
std::vector<std::function<void()>> g_queue;
void Post(std::function<void()> f) { std::lock_guard<std::mutex> l(g_qm); g_queue.push_back(std::move(f)); }
std::atomic<bool> g_busy{false};
std::string g_busyOp;
bool g_modal;                     // the install / update sequence window
bool g_modalDone, g_modalOk;
bool g_playAfter, g_closeAfterPlay = true;
core::Release g_release;
int g_releaseState;               // 0 checking, 1 known, 2 failed

// cosmetics
double g_wiperStart = -10;
float g_grime;                    // 0..1: "visor splatter"
std::string g_toast;
double g_toastUntil;
bool g_sfx = true;

// ---- sounds (synthesized: no files) ----
struct Sound { std::vector<char> wav; };
Sound g_sBlip, g_sConfirm, g_sWipe, g_sError;
Sound MakeSound(float sec, float gain, float f0, float f1, bool noise)
{
    const int rate = 22050, n = int(sec * rate);
    Sound s;
    s.wav.resize(44 + n * 2);
    auto put32 = [&](int at, uint32_t v) { memcpy(&s.wav[at], &v, 4); };
    auto put16 = [&](int at, uint16_t v) { memcpy(&s.wav[at], &v, 2); };
    memcpy(&s.wav[0], "RIFF", 4); put32(4, 36 + n * 2); memcpy(&s.wav[8], "WAVEfmt ", 8);
    put32(16, 16); put16(20, 1); put16(22, 1); put32(24, rate); put32(28, rate * 2); put16(32, 2); put16(34, 16);
    memcpy(&s.wav[36], "data", 4); put32(40, n * 2);
    double ph = 0;
    uint32_t rng = 12345;
    for (int i = 0; i < n; i++) {
        float t = float(i) / n, f = f0 + (f1 - f0) * t;
        ph += 2 * 3.14159265 * f / rate;
        float env = std::min(1.0f, t * 40) * (1 - t) * (1 - t);
        float v = noise ? ((rng = rng * 1664525u + 1013904223u) >> 16) / 32768.0f - 1.0f : float(std::sin(ph) > 0 ? 1 : -1) * 0.5f + float(std::sin(ph)) * 0.5f;
        put16(44 + i * 2, uint16_t(int16_t(v * env * gain * 32767)));
    }
    return s;
}
void InitSounds()
{
    g_sBlip = MakeSound(0.05f, 0.18f, 1800, 2200, false);
    g_sConfirm = MakeSound(0.16f, 0.2f, 700, 1500, false);
    g_sWipe = MakeSound(0.5f, 0.12f, 0, 0, true);
    g_sError = MakeSound(0.25f, 0.2f, 300, 180, false);
}
void Play(const Sound& s) { if (g_sfx) PlaySoundA(s.wav.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT); }

void AddLog(const std::string& t, ImU32 col = kText2)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[16];
    snprintf(b, sizeof b, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
    g_log.push_back({b + t, col});
    while (g_log.size() > 600) g_log.pop_front();
    g_logScroll = true;
}
void Toast(const std::string& t) { g_toast = t; g_toastUntil = ImGui::GetTime() + 3.2; }
void SetStatus(const std::string& t, ImU32 c) { g_status = t; g_statusCol = c; }

std::wstring TargetDir() { return core::Wide(g_dirBuf); }
bool Installed() { return core::IsInstalled(g_dir); }
std::wstring SettingsDir() { return Installed() ? g_dir : TargetDir(); }

// ---- settings (settings.ini [settings]) ----
struct Choice { const char* label; const char* value; };   // value "": the game's default (key removed)
struct ComboDef { const char *key, *title, *desc; std::vector<Choice> c; };
std::vector<Choice> g_monitors;
std::vector<std::string> g_monLabels;
BOOL CALLBACK MonEnum(HMONITOR m, HDC, LPRECT, LPARAM)
{
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(m, &mi);
    char b[96];
    snprintf(b, sizeof b, "Monitor %d: %ld x %ld%s", int(g_monLabels.size()) + 1, mi.rcMonitor.right - mi.rcMonitor.left,
             mi.rcMonitor.bottom - mi.rcMonitor.top, (mi.dwFlags & MONITORINFOF_PRIMARY) ? " (main)" : "");
    g_monLabels.push_back(b);
    return g_monLabels.size() < 9;
}
const char* kMonValues[9] = {"0", "1", "2", "3", "4", "5", "6", "7", "8"};
std::vector<ComboDef> g_display, g_graphics, g_picture;
// Quality sets these keys together ("" = default); the in-game menu has the same table (runtime/src/menu.c presets)
const char* const kPresetKeys[] = {"RC_UPSCALE", "RC_SCALE", "RC_ANISO", "RC_AO", "RC_FXAA"};
const char* const kPresets[4][5] = {{"3", "", "4", "", ""}, {"", "", "", "", ""}, {"", "4", "", "1", "1"}, {"", "6", "", "1", "1"}};
// the PC's graphics cards; the game looks for the name (RC_GPU)
std::vector<std::string> g_gpuNames;
bool g_nvidia, g_rtx;   // an NVIDIA card: Reflex is listed; an RTX card: DLSS too
void FindGpus()
{
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        a->Release();
        const std::string n = core::Utf8(d.Description);
        if (d.VendorId == 0x10DE) { g_nvidia = true; if (n.find("RTX") != std::string::npos) g_rtx = true; }
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && std::find(g_gpuNames.begin(), g_gpuNames.end(), n) == g_gpuNames.end()) g_gpuNames.push_back(n);
    }
    f->Release();
}
void InitSettings()
{
    EnumDisplayMonitors(nullptr, nullptr, MonEnum, 0);
    g_monitors.push_back({"Main monitor (default)", ""});
    for (size_t i = 0; i < g_monLabels.size(); i++) g_monitors.push_back({g_monLabels[i].c_str(), kMonValues[i]});
    g_display = {
        {"RC_DISPLAY", "Monitor", "Where the game window opens.", g_monitors},
        {"RC_WINDOW", "Window Size", "Windowed client size. Fullscreen always uses the monitor's resolution.",
         {{"Auto (2/3 of the monitor, default)", ""}, {"1280 x 720", "1280x720"}, {"1366 x 768", "1366x768"}, {"1600 x 900", "1600x900"},
          {"1920 x 1080", "1920x1080"}, {"2560 x 1440", "2560x1440"}, {"3840 x 2160", "3840x2160"}, {"1280 x 800 (16:10)", "1280x800"},
          {"1680 x 1050 (16:10)", "1680x1050"}, {"1920 x 1200 (16:10)", "1920x1200"}, {"2560 x 1600 (16:10)", "2560x1600"},
          {"2560 x 1080 (21:9 ultrawide)", "2560x1080"}, {"3440 x 1440 (21:9 ultrawide)", "3440x1440"},
          {"3840 x 1600 (24:10 ultrawide)", "3840x1600"}, {"5120 x 2160 (21:9 ultrawide)", "5120x2160"},
          {"3840 x 1080 (32:9 super ultrawide)", "3840x1080"}, {"5120 x 1440 (32:9 super ultrawide)", "5120x1440"},
          {"1024 x 768 (4:3)", "1024x768"}, {"1600 x 1200 (4:3)", "1600x1200"}}},
        {"RC_WIDESCREEN", "Aspect Ratio", "The game's own 16:9 mode (the Xbox widescreen setting), or the original 4:3.",
         {{"16:9 widescreen (default)", ""}, {"4:3 original", "0"}}},
        {"RC_ASPECT", "Fit", "Fill: wider and 16:10 screens show more; the HUD keeps its shape.",
         {{"Fill the screen (ultrawide, default)", ""}, {"Game's aspect, black bars", "bars"}, {"Stretch to the window", "stretch"}}},
        {"RC_FPS", "Frame Rate Cap", "The game was made for 60 frames per second; 30 halves the GPU load.",
         {{"60 FPS (default)", ""}, {"30 FPS", "30"}}},
    };
    FindGpus();
    std::vector<Choice> gpus = {{"Automatic (default)", ""}};
    for (const std::string& n : g_gpuNames) gpus.push_back({n.c_str(), n.c_str()});
    g_graphics = {
        {"@QUALITY", "Quality", "Sets upscaling, resolution, filtering, FXAA and ambient occlusion together.",
         {{"Low", "0"}, {"Medium (default)", "1"}, {"High", "2"}, {"Ultra", "3"}, {"Custom", ""}}},
        {"RC_GPU", "Graphics Card", "The card that draws the game.", gpus},
        {"RC_UPSCALE", "Upscaling", "Draws fewer pixels and enlarges them: faster on slow cards. Replaces the render resolution.",
         {{"Off (default)", ""}, {"AMD FSR 3  Native (smoothest)", "4"}, {"AMD FSR 3  Quality", "5"}, {"AMD FSR 3  Balanced", "6"}, {"AMD FSR 3  Performance", "7"},
          {"AMD FSR 1  Quality", "1"}, {"AMD FSR 1  Balanced", "2"}, {"AMD FSR 1  Performance", "3"},
          {"NVIDIA NIS  Quality", "8"}, {"NVIDIA NIS  Balanced", "9"}, {"NVIDIA NIS  Performance", "10"}}},
        {"RC_FG", "Frame Generation", "Adds a made-up frame between two real ones: 60 looks like 120. Needs a 100 Hz screen or faster.",
         {{"Off (default)", ""}, {"AMD FSR 3 (any card)", "1"}}},
        {"RC_SCALE", "Render Resolution", "Internal resolution over the Xbox's 480 lines. Higher is sharper, and costs GPU time.",
         {{"2x  960 lines (default)", ""}, {"1x  480 lines (original)", "1"}, {"3x  1440 lines", "3"}, {"4x  1920 lines", "4"},
          {"6x  2880 lines", "6"}, {"8x  3840 lines", "8"}}},
        {"RC_ANISO", "Texture Filtering", "Anisotropic filtering keeps floors and walls sharp at an angle.",
         {{"16x anisotropic (default)", ""}, {"8x", "8"}, {"4x", "4"}, {"2x", "2"}, {"Off (bilinear)", "0"}}},
        {"RC_MSAA", "MSAA", "Smooths the edges of everything in 3D. Costs GPU time and memory, more at high resolutions.",
         {{"Off (default)", ""}, {"2x", "2"}, {"4x", "4"}, {"8x", "8"}}},
        {"RC_FX", "Lighting", "Enhanced: bolts and explosions light their surroundings. Ray traced: with real shadows and bounced light.",
         {{"Original (default)", ""}, {"Enhanced", "1"}, {"Ray traced (card with ray tracing)", "2"}, {"Path traced (fast card with ray tracing)", "3"}}},
        {"RC_PBR", "Materials", "Enhanced: walls, armour and weapons get relief, and metal shines.", {{"Original (default)", ""}, {"Enhanced", "1"}}},
        {"RC_SMOOTH", "Smooth Characters", "Lights characters pixel by pixel instead of corner by corner.", {{"Off (default)", ""}, {"On", "1"}}},
        {"RC_RIM", "Hero Light", "A cool light on the edges of characters, so that they stand out.",
         {{"Off (default)", ""}, {"Soft", "50"}, {"Normal", "100"}, {"Strong", "160"}}},
        {"RC_FOG", "Fog", "Extra haze in the distance and mist over the floor, in the colours of the place.",
         {{"Original (default)", ""}, {"Light", "1"}, {"Strong", "2"}}},
        {"RC_BLUR", "Motion Blur", "Blurs what moves fast, as a film camera does.", {{"Off (default)", ""}, {"Light", "1"}, {"Strong", "2"}}},
        {"RC_FOV", "Field of View", "How wide the game sees. The zoom of the weapons stays as it was.",
         {{"Original (default)", ""}, {"100", "100"}, {"105", "105"}, {"110", "110"}, {"115", "115"}, {"120", "120"}}},
    };
    if (g_rtx) {   // NVIDIA's files for these are downloaded on the first pick (StartNvidia)
        std::vector<Choice>& up = g_graphics[2].c;
        const Choice dlss[] = {{"NVIDIA DLAA (sharpest)", "11"}, {"NVIDIA DLSS  Quality", "12"}, {"NVIDIA DLSS  Balanced", "13"}, {"NVIDIA DLSS  Performance", "14"},
                               {"NVIDIA DLSS  Ultra Performance", "15"}};
        up.insert(up.begin() + 5, std::begin(dlss), std::end(dlss));
        g_graphics[3].c.push_back({"NVIDIA DLSS (RTX 40 and newer)", "4"});
    }
    if (g_nvidia)
        g_graphics.insert(g_graphics.begin() + 4, {"RC_REFLEX", "NVIDIA Reflex", "Less delay between your buttons and the picture when the card is the limit.",
                                                   {{"Off (default)", ""}, {"On", "1"}, {"On + Boost", "2"}}});
    const std::vector<Choice> percent = {{"-30%", "-30"}, {"-20%", "-20"}, {"-10%", "-10"}, {"0 (default)", ""}, {"+10%", "10"}, {"+20%", "20"}, {"+30%", "30"}};
    g_picture = {
        {"RC_SHARPEN", "Sharpening", "A crisper picture. With upscaling on, it sets how strongly that sharpens.",
         {{"Off (default)", ""}, {"Low", "30"}, {"Medium", "60"}, {"High", "100"}}},
        {"RC_MOOD", "Colour Mood", "The look of the whole picture.",
         {{"Original (default)", ""}, {"Warm", "1"}, {"Cold", "2"}, {"Grim", "3"}, {"Vivid", "4"}}},
        {"RC_CONTRAST", "Contrast", "The difference between light and dark.", percent},
        {"RC_COLOR", "Colour Strength", "Paler or stronger colours.", percent},
        {"RC_HDR", "HDR", "For HDR screens with HDR switched on in Windows. On other screens it changes nothing.",
         {{"Off (default)", ""}, {"On", "1"}}},
        {"RC_HDRWHITE", "HDR Paper White", "How bright plain white is in HDR.",
         {{"Auto (default)", ""}, {"100 nits", "100"}, {"150 nits", "150"}, {"200 nits", "200"}, {"250 nits", "250"}, {"300 nits", "300"}}},
        {"RC_HDRHL", "HDR Highlights", "How far lamps, bolts and the sun go beyond white in HDR.",
         {{"Medium (default)", ""}, {"Off", "0"}, {"Strong", "2"}}},
    };
}
std::string Ini(const char* key) { return core::IniGet(SettingsDir(), key); }
void SetIni(const char* key, const std::string& v) { core::IniSet(SettingsDir(), key, v); }

// ---- fonts / style ----
void BuildFonts()
{
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    wchar_t win[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    const std::string fonts = core::Utf8(win) + "\\Fonts\\";
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2010, 0x2030, 0x2190, 0x2199, 0};
    auto load = [&](const char* file, const char* fallback, float px) {
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        ImFont* f = nullptr;
        if (GetFileAttributesA((fonts + file).c_str()) != INVALID_FILE_ATTRIBUTES)
            f = io.Fonts->AddFontFromFileTTF((fonts + file).c_str(), px, &cfg, ranges);
        if (!f && GetFileAttributesA((fonts + fallback).c_str()) != INVALID_FILE_ATTRIBUTES)
            f = io.Fonts->AddFontFromFileTTF((fonts + fallback).c_str(), px, &cfg, ranges);
        if (!f) { cfg.SizePixels = px; f = io.Fonts->AddFontDefault(&cfg); }
        return f;
    };
    g_fUi = load("segoeui.ttf", "arial.ttf", 15.0f * g_s);
    g_fUiSm = load("segoeui.ttf", "arial.ttf", 12.5f * g_s);
    g_fDisplay = load("bahnschrift.ttf", "segoeuib.ttf", 15.5f * g_s);
    g_fDisplayLg = load("bahnschrift.ttf", "segoeuib.ttf", 24.0f * g_s);
    g_fMono = load("consola.ttf", "cour.ttf", 12.5f * g_s);
    g_fMonoSm = load("consola.ttf", "cour.ttf", 11.0f * g_s);
    io.FontDefault = g_fUi;
    io.Fonts->Build();
}
void ApplyStyle()
{
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsDark(&st);
    st.WindowRounding = 0;
    st.FrameRounding = st.PopupRounding = st.GrabRounding = 4;
    st.ChildRounding = 8;
    st.FrameBorderSize = 1;
    st.ChildBorderSize = 1;
    st.FramePadding = {9, 5};
    st.ItemSpacing = {8, 7};
    st.ScrollbarSize = 7;
    st.WindowPadding = {0, 0};
    ImVec4* c = st.Colors;
    auto v = [](ImU32 u) { return ImGui::ColorConvertU32ToFloat4(u); };
    c[ImGuiCol_Text] = v(kText);
    c[ImGuiCol_TextDisabled] = v(kMuted);
    c[ImGuiCol_WindowBg] = v(Rgba(0, 0, 0, 0));
    c[ImGuiCol_FrameBg] = v(Rgba(3, 9, 15, 0.92f));
    c[ImGuiCol_FrameBgHovered] = v(Cyan(0.12f));
    c[ImGuiCol_FrameBgActive] = v(Cyan(0.2f));
    c[ImGuiCol_Border] = v(Cyan(g_highContrast ? 0.7f : 0.34f));
    c[ImGuiCol_PopupBg] = v(Rgba(7, 15, 24, 0.98f));
    c[ImGuiCol_Header] = v(Cyan(0.16f));
    c[ImGuiCol_HeaderHovered] = v(Cyan(0.26f));
    c[ImGuiCol_HeaderActive] = v(Cyan(0.36f));
    c[ImGuiCol_CheckMark] = v(Cyan());
    c[ImGuiCol_SliderGrab] = v(Cyan(0.85f));
    c[ImGuiCol_SliderGrabActive] = v(Cyan());
    c[ImGuiCol_Button] = v(Cyan(0.10f));
    c[ImGuiCol_ButtonHovered] = v(Cyan(0.24f));
    c[ImGuiCol_ButtonActive] = v(Cyan(0.36f));
    c[ImGuiCol_ScrollbarBg] = v(Rgba(0, 0, 0, 0));
    c[ImGuiCol_ScrollbarGrab] = v(Cyan(0.28f));
    c[ImGuiCol_ScrollbarGrabHovered] = v(Cyan(0.45f));
    c[ImGuiCol_TextSelectedBg] = v(Cyan(0.3f));
    c[ImGuiCol_ChildBg] = v(Rgba(0, 0, 0, 0));
    c[ImGuiCol_NavHighlight] = v(Accent());
    st.ScaleAllSizes(g_s);
}

// ---- drawing helpers ----
float S(float v) { return v * g_s; }
ImVec2 V(float x, float y) { return {x, y}; }
void Text(ImDrawList* dl, ImFont* f, ImVec2 at, ImU32 col, const char* s, float spacing = 0)
{
    if (spacing <= 0) { dl->AddText(f, f->FontSize, at, col, s); return; }
    char ch[2] = {0, 0};
    for (const char* p = s; *p; p++) {   // letter-spaced (the mockup's uppercase labels)
        ch[0] = *p;
        dl->AddText(f, f->FontSize, at, col, ch);
        at.x += f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, ch).x + spacing;
    }
}
float TextW(ImFont* f, const char* s, float spacing = 0)
{
    return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, s).x + (spacing > 0 ? spacing * float(strlen(s)) : 0);
}
void Panel(ImDrawList* dl, ImVec2 a, ImVec2 b, const char* title, const char* sub, ImU32 subCol = 0)
{
    dl->AddRectFilled(a, b, kPanel, S(8));
    dl->AddRect(a, b, Cyan(g_highContrast ? 0.7f : 0.34f), S(8));
    const float hh = S(38);
    dl->AddLine(V(a.x + S(1), a.y + hh), V(b.x - S(1), a.y + hh), Cyan(0.18f));
    Text(dl, g_fDisplay, V(a.x + S(14), a.y + S(11)), Cyan(), title, S(1.2f));
    if (sub && TextW(g_fDisplay, title, S(1.2f)) + TextW(g_fMonoSm, sub, S(0.6f)) + S(40) < b.x - a.x) {
        const float w = TextW(g_fMonoSm, sub, S(0.6f));
        Text(dl, g_fMonoSm, V(b.x - S(14) - w, a.y + S(14)), subCol ? subCol : kMuted, sub, S(0.6f));
    }
}
// A filled tactical triangle (the mockup's play glyph)
void PlayGlyph(ImDrawList* dl, ImVec2 c, float s, ImU32 col)
{
    dl->AddTriangleFilled(V(c.x - s * 0.45f, c.y - s * 0.55f), V(c.x - s * 0.45f, c.y + s * 0.55f), V(c.x + s * 0.55f, c.y), col);
}
enum BtnKind { BtnNormal, BtnCyan, BtnAccent, BtnDanger };
bool HudButton(const char* id, const char* label, ImVec2 size, BtnKind kind = BtnNormal, bool enabled = true, bool glyph = false)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    if (!enabled) ImGui::BeginDisabled();
    const bool clicked = ImGui::InvisibleButton("##b", size);
    if (!enabled) ImGui::EndDisabled();
    const bool hov = enabled && ImGui::IsItemHovered(), act = enabled && ImGui::IsItemActive();
    ImGui::PopID();
    ImU32 bg = Cyan(0.06f), border = Cyan(0.34f), text = kText;
    if (kind == BtnCyan) bg = Cyan(hov ? 0.22f : 0.12f), border = Cyan(hov ? 0.9f : 0.6f), text = Cyan();
    else if (kind == BtnAccent) bg = Accent(hov ? 0.95f : 0.82f), border = Accent(), text = Rgba(12, 8, 4);
    else if (kind == BtnDanger) bg = Rgba(239, 68, 68, hov ? 0.22f : 0.1f), border = Rgba(239, 68, 68, 0.7f), text = Rgba(255, 170, 170);
    else if (hov) bg = Cyan(0.16f), border = Cyan(0.6f);
    if (act) bg = kind == BtnAccent ? Accent() : Cyan(0.32f);
    if (!enabled) bg = Rgba(30, 40, 50, 0.5f), border = Rgba(80, 100, 115, 0.5f), text = kMuted;
    const ImVec2 b = V(p.x + size.x, p.y + size.y);
    dl->AddRectFilled(p, b, bg, S(4));
    dl->AddRect(p, b, border, S(4));
    if (kind == BtnAccent && enabled && hov) dl->AddRect(V(p.x - S(2), p.y - S(2)), V(b.x + S(2), b.y + S(2)), Accent(0.35f), S(6), 0, S(2));
    ImFont* f = size.y > S(40) ? g_fDisplayLg : g_fDisplay;
    if (size.y > S(40)) f = g_fDisplay;
    const float sp = S(1.0f), tw = TextW(f, label, sp) + (glyph ? S(20) : 0);
    float x = p.x + (size.x - tw) * 0.5f;
    if (glyph) { PlayGlyph(dl, V(x + S(6), p.y + size.y * 0.5f), S(12), text); x += S(20); }
    Text(dl, f, V(x, p.y + (size.y - f->FontSize) * 0.5f), text, label, sp);
    if (hov) g_overInteractive = true;
    if (clicked) Play(g_sBlip);
    return clicked;
}
// The mockup's pill switch. Returns true when flipped.
bool Switch(const char* id, const char* label, bool* v, float w)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = S(30);
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##s", V(w, h));
    const bool hov = ImGui::IsItemHovered();
    ImGui::PopID();
    if (clicked) { *v = !*v; Play(g_sBlip); }
    if (hov) { dl->AddRectFilled(p, V(p.x + w, p.y + h), Cyan(0.05f), S(4)); g_overInteractive = true; }
    Text(dl, g_fUi, V(p.x + S(4), p.y + (h - g_fUi->FontSize) * 0.5f), kText, label);
    const float sw = S(36), sh = S(18), sx = p.x + w - sw - S(4), sy = p.y + (h - sh) * 0.5f;
    dl->AddRectFilled(V(sx, sy), V(sx + sw, sy + sh), *v ? Cyan(0.35f) : Rgba(30, 45, 60), sh * 0.5f);
    dl->AddRect(V(sx, sy), V(sx + sw, sy + sh), *v ? Cyan(0.9f) : Rgba(70, 95, 115), sh * 0.5f);
    const float kx = *v ? sx + sw - sh * 0.5f : sx + sh * 0.5f;
    dl->AddCircleFilled(V(kx, sy + sh * 0.5f), sh * 0.36f, *v ? Cyan() : Rgba(140, 165, 185));
    return clicked;
}
// A setting switch backed by a settings.ini key: on means `onValue` unless invert (then on = key absent).
void IniSwitch(const char* id, const char* label, const char* key, const char* onValue, bool onIsDefault, float w)
{
    const std::string cur = Ini(key);
    bool on = onIsDefault ? cur != onValue : cur == onValue;
    if (Switch(id, label, &on, w)) {
        SetIni(key, onIsDefault ? (on ? "" : onValue) : (on ? onValue : ""));
        AddLog(std::string(label) + (on ? ": on" : ": off"), Cyan(0.8f));
    }
}

// DLSS, DLSS frame generation and Reflex need NVIDIA's own files: not in our package, downloaded from NVIDIA's GitHub
bool NeedsNvidia(const char* key, const std::string& v)
{
    const int n = atoi(v.c_str());
    return (!strcmp(key, "RC_UPSCALE") && n >= 11) || (!strcmp(key, "RC_FG") && n == 4) || (!strcmp(key, "RC_REFLEX") && n > 0);
}
void StartNvidia(const std::string& key, const std::string& value);
void SettingCard(const ComboDef& d, float w)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = S(104);
    dl->AddRectFilled(p, V(p.x + w, p.y + h), kCard, S(6));
    dl->AddRect(p, V(p.x + w, p.y + h), Cyan(0.22f), S(6));
    const bool quality = !strcmp(d.key, "@QUALITY");
    const std::string cur = quality ? "" : Ini(d.key);
    int sel = 0;
    for (size_t i = 0; i < d.c.size(); i++)
        if (cur == d.c[i].value) sel = int(i);
    if (quality)   // the preset whose five values are all set, else Custom (the last entry)
        for (int q = 0; q < 4; q++) {
            bool same = true;
            for (int k = 0; k < 5; k++) same = same && Ini(kPresetKeys[k]) == kPresets[q][k];
            if (same) sel = q;
        }
    Text(dl, g_fDisplay, V(p.x + S(12), p.y + S(10)), kText, d.title, S(0.6f));
    const char* shown = d.c[sel].label;
    std::string tag = shown;
    const float room = w - S(34) - TextW(g_fDisplay, d.title) - S(0.6f) * float(strlen(d.title));   // beside the title
    while (tag.size() > 4 && TextW(g_fMonoSm, tag.c_str()) > room) tag = tag.substr(0, tag.size() - 3) + "..";
    const float tw = TextW(g_fMonoSm, tag.c_str());
    Text(dl, g_fMonoSm, V(p.x + w - S(12) - tw, p.y + S(13)), Accent(), tag.c_str());
    ImGui::SetCursorScreenPos(V(p.x + S(12), p.y + S(36)));
    ImGui::SetNextItemWidth(w - S(24));
    ImGui::PushID(d.key);
    if (ImGui::BeginCombo("##c", shown)) {
        for (size_t i = 0; i < d.c.size(); i++)
            if (ImGui::Selectable(d.c[i].label, int(i) == sel)) {
                if (!quality && NeedsNvidia(d.key, d.c[i].value) && !core::HaveNvidia(SettingsDir())) { StartNvidia(d.key, d.c[i].value); continue; }
                if (!quality) SetIni(d.key, d.c[i].value);
                else if (i < 4)
                    for (int k = 0; k < 5; k++) SetIni(kPresetKeys[k], kPresets[i][k]);
                AddLog(std::string(d.title) + ": " + d.c[i].label, Cyan(0.8f));
                Play(g_sBlip);
            }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) g_overInteractive = true;
    ImGui::PopID();
    ImGui::SetCursorScreenPos(V(p.x + S(12), p.y + S(68)));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w - S(24));   // window coordinates, not the screen's
    ImGui::PushFont(g_fUiSm);
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextWrapped("%s", d.desc);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(V(p.x, p.y + h));
    ImGui::Dummy(V(w, 0));
}
// a card holding switches (the mockup's "Input Modifiers" card)
template <class F> void SwitchCard(const char* title, float w, int rows, F body)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = S(40) + rows * S(31) + S(8);
    dl->AddRectFilled(p, V(p.x + w, p.y + h), kCard, S(6));
    dl->AddRect(p, V(p.x + w, p.y + h), Cyan(0.22f), S(6));
    Text(dl, g_fDisplay, V(p.x + S(12), p.y + S(10)), kText, title, S(0.6f));
    ImGui::SetCursorScreenPos(V(p.x + S(8), p.y + S(36)));
    ImGui::BeginGroup();
    body(w - S(16));
    ImGui::EndGroup();
    ImGui::SetCursorScreenPos(V(p.x, p.y + h));
    ImGui::Dummy(V(w, 0));
}
float BrightnessCard(float w)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = S(104);
    dl->AddRectFilled(p, V(p.x + w, p.y + h), kCard, S(6));
    dl->AddRect(p, V(p.x + w, p.y + h), Cyan(0.22f), S(6));
    float b = 1.0f;
    const std::string cur = Ini("RC_BRIGHTNESS");
    if (!cur.empty()) b = float(atof(cur.c_str()));
    Text(dl, g_fDisplay, V(p.x + S(12), p.y + S(10)), kText, "Brightness", S(0.6f));
    char v[16];
    snprintf(v, sizeof v, "%d%%", int(b * 100 + 0.5f));
    Text(dl, g_fMonoSm, V(p.x + w - S(12) - TextW(g_fMonoSm, v), p.y + S(13)), Accent(), v);
    ImGui::SetCursorScreenPos(V(p.x + S(12), p.y + S(38)));
    ImGui::SetNextItemWidth(w - S(24));
    int pct = int(b * 100 + 0.5f);
    if (ImGui::SliderInt("##bright", &pct, 50, 150, "")) {
        char s[16];
        snprintf(s, sizeof s, "%.2f", pct / 100.0f);
        SetIni("RC_BRIGHTNESS", pct == 100 ? "" : s);
    }
    if (ImGui::IsItemHovered()) g_overInteractive = true;
    ImGui::SetCursorScreenPos(V(p.x + S(12), p.y + S(68)));
    ImGui::PushTextWrapPos(p.x + w - S(12));
    ImGui::PushFont(g_fUiSm);
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextWrapped("Display gamma on top of the game's own (100%% = as the Xbox showed it).");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(V(p.x, p.y + h));
    ImGui::Dummy(V(w, 0));
    return h;
}

// RC_VOLUME (runtime/src/dsound.c): master volume 0..100, default 70
float VolumeCard(float w)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = S(104);
    dl->AddRectFilled(p, V(p.x + w, p.y + h), kCard, S(6));
    dl->AddRect(p, V(p.x + w, p.y + h), Cyan(0.22f), S(6));
    int vol = 70;
    const std::string cur = Ini("RC_VOLUME");
    if (!cur.empty()) vol = atoi(cur.c_str());
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    Text(dl, g_fDisplay, V(p.x + S(12), p.y + S(10)), kText, "Volume", S(0.6f));
    char v[16];
    snprintf(v, sizeof v, "%d%%", vol);
    Text(dl, g_fMonoSm, V(p.x + w - S(12) - TextW(g_fMonoSm, v), p.y + S(13)), Accent(), v);
    ImGui::SetCursorScreenPos(V(p.x + S(12), p.y + S(38)));
    ImGui::SetNextItemWidth(w - S(24));
    if (ImGui::SliderInt("##volume", &vol, 0, 100, "")) {
        char s[16];
        snprintf(s, sizeof s, "%d", vol);
        SetIni("RC_VOLUME", vol == 70 ? "" : s);
    }
    if (ImGui::IsItemHovered()) g_overInteractive = true;
    ImGui::SetCursorScreenPos(V(p.x + S(12), p.y + S(68)));
    ImGui::PushTextWrapPos(p.x + w - S(12));
    ImGui::PushFont(g_fUiSm);
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextWrapped("Master volume of the game (default 70%%).");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(V(p.x, p.y + h));
    ImGui::Dummy(V(w, 0));
    return h;
}

// ---- file pickers ----
bool PickFile(char* out, size_t cap, const wchar_t* filter, const wchar_t* title)
{
    wchar_t buf[MAX_PATH * 2] = L"";
    OPENFILENAMEW of{sizeof of};
    of.hwndOwner = g_hwnd;
    of.lpstrFilter = filter;
    of.lpstrFile = buf;
    of.nMaxFile = MAX_PATH * 2;
    of.lpstrTitle = title;
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&of)) return false;
    snprintf(out, cap, "%s", core::Utf8(buf).c_str());
    return true;
}
bool PickFolder(char* out, size_t cap)
{
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    bool ok = false;
    if (SUCCEEDED(d->Show(g_hwnd))) {
        IShellItem* it = nullptr;
        if (SUCCEEDED(d->GetResult(&it))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                snprintf(out, cap, "%s", core::Utf8(p).c_str());
                ok = true;
                CoTaskMemFree(p);
            }
            it->Release();
        }
    }
    d->Release();
    return ok;
}
void OpenPath(const std::wstring& p) { ShellExecuteW(g_hwnd, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

// ---- jobs ----
void RunJob(const char* op, std::function<bool()> f, std::function<void(bool)> done)
{
    if (g_busy) return;
    g_busy = true;
    g_busyOp = op;
    g_progress = 0;
    std::thread([f, done] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool ok = f();
        CoUninitialize();
        Post([ok, done] { g_busy = false; done(ok); });
    }).detach();
}
void StartInstall(bool update)
{
    std::wstring iso = core::Wide(g_isoBuf), dir = update ? g_dir : TargetDir();
    if (!update && !core::Exists(iso)) { Toast("Pick your Republic Commando disc image first"); Play(g_sError); return; }
    if (dir.empty()) { Toast("Pick an install folder"); Play(g_sError); return; }
    g_modal = true;
    g_modalDone = false;
    AddLog(update ? "Update: rebuilding the game with v" + core::Utf8(core::Version()) : "Install: " + core::Utf8(iso), Cyan());
    SetStatus(update ? "UPDATING" : "INSTALLING", kAmber);
    const bool desk = g_desktop, sm = g_startMenu;
    RunJob(update ? "update" : "install", [iso, dir, desk, sm, update] { return core::Install(iso, dir, desk, sm, update); },
           [dir, update](bool ok) {
               g_modalDone = true;
               g_modalOk = ok;
               if (ok) {
                   g_dir = dir;
                   AddLog(update ? "Update complete." : "Install complete: " + core::Utf8(dir), kGreen);
                   SetStatus("READY", kGreen);
                   Play(g_sConfirm);
                   if (g_playAfter && core::Play(g_dir)) g_quit = true;
               } else {
                   AddLog("Failed: " + core::Utf8(core::g_error), kRed);
                   SetStatus("ERROR", kRed);
                   Play(g_sError);
               }
           });
}
void StartVerify()
{
    if (!Installed()) return;
    g_tab = TabDiag;
    AddLog("Verify game files: " + core::Utf8(g_dir), Cyan());
    RunJob("verify", [] { return core::Verify(g_dir); }, [](bool ok) {
        AddLog(ok ? "Game files verified." : core::Utf8(core::g_error), ok ? kGreen : kRed);
        Toast(ok ? "Install verified" : "Install check failed");
        Play(ok ? g_sConfirm : g_sError);
    });
}
void StartReleaseCheck()
{
    g_releaseState = 0;
    std::thread([] {
        core::Release r = core::CheckRelease();
        Post([r] {
            g_release = r;
            g_releaseState = r.ok ? 1 : 2;
            if (!r.ok) AddLog("Update check: the forge did not answer.", kAmber);
            else if (r.newer) { AddLog("Update available: v" + r.tag, Accent()); Toast("Update v" + r.tag + " available"); }
            else AddLog("Update check: up to date (v" + core::Utf8(core::Version()) + ").", kGreen);
        });
    }).detach();
}
void StartDownloadUpdate()
{
    const core::Release r = g_release;
    AddLog("Downloading v" + r.tag + "...", Cyan());
    RunJob("download", [r] { return core::DownloadAndRunSetup(r, g_dir); }, [](bool ok) {
        if (ok) g_quit = true;   // the new setup takes over
        else AddLog("Update failed: " + core::Utf8(core::g_error), kRed);
    });
}
void StartPackImport()
{
    if (!Installed()) { Toast("Install the game first"); return; }
    const std::wstring src = core::Wide(g_packBuf);
    if (!core::Exists(src)) { Toast("Pick the texture pack (.7z or its folder)"); Play(g_sError); return; }
    AddLog("Texture pack: importing " + core::Utf8(src), Cyan());
    SetStatus("IMPORTING TEXTURE PACK", kAmber);
    RunJob("pack", [src] { return core::ImportPack(g_dir, src); }, [](bool ok) {
        AddLog(ok ? "Texture pack ready." : "Texture pack: " + core::Utf8(core::g_error), ok ? kGreen : kRed);
        SetStatus(ok ? "READY" : "ERROR", ok ? kGreen : kRed);
        if (ok) SetIni("RC_HDTEX", core::Utf8(g_dir + L"\\texturepacks\\reskin"));
        Play(ok ? g_sConfirm : g_sError);
    });
}
// asked on the next frame: a message box must not open while the window is being drawn
void StartNvidia(const std::string& key, const std::string& value)
{
    if (!Installed()) { Toast("Install the game first"); return; }
    if (g_busy) { Toast("Wait until the current job is done"); return; }
    Post([key, value] {
        if (MessageBoxW(g_hwnd, L"This setting needs NVIDIA's own files (NVIDIA Streamline and DLSS).\n\n"
                        L"They are not part of Project Delta. They are downloaded now from NVIDIA's GitHub (about 36 MB) into the "
                        L"nvidia folder next to the game, and NVIDIA's licence applies to them.\n\nDownload them?",
                        L"NVIDIA files", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        AddLog("NVIDIA files: downloading from NVIDIA's GitHub", Cyan());
        SetStatus("DOWNLOADING NVIDIA FILES", kAmber);
        RunJob("nvidia", [] { return core::GetNvidia(g_dir); }, [key, value](bool ok) {
            AddLog(ok ? "NVIDIA files ready." : "NVIDIA files: " + core::Utf8(core::g_error), ok ? kGreen : kRed);
            SetStatus(ok ? "READY" : "ERROR", ok ? kGreen : kRed);
            if (ok) SetIni(key.c_str(), value);
            Play(ok ? g_sConfirm : g_sError);
        });
    });
}
void DoPlay()
{
    if (!Installed()) { g_tab = TabDeploy; Toast("Install the game first"); return; }
    if (core::Play(g_dir)) {
        AddLog("Game started (delta.exe).", kGreen);
        Play(g_sConfirm);
        if (g_closeAfterPlay) g_quit = true;
    } else {
        AddLog("Could not start delta.exe.", kRed);
        Play(g_sError);
    }
}

// ---- the helmet (the mockup's SVG, viewBox 400 x 370) ----
struct HelmetXf { ImVec2 o; float k; ImVec2 operator()(float x, float y) const { return {o.x + x * k, o.y + y * k}; } };
void Poly(ImDrawList* dl, const HelmetXf& X, std::initializer_list<float> pts, ImU32 fill, ImU32 stroke, float th)
{
    std::vector<ImVec2> v;
    for (auto it = pts.begin(); it != pts.end(); it += 2) v.push_back(X(*it, *(it + 1)));
    if (fill) dl->AddConcavePolyFilled(v.data(), int(v.size()), fill);
    if (stroke) dl->AddPolyline(v.data(), int(v.size()), stroke, ImDrawFlags_Closed, th);
}
void DrawHelmet(ImDrawList* dl, ImVec2 c, float h, double t)
{
    const float k = h / 370.0f;
    HelmetXf X{V(c.x - 200 * k, c.y - 185 * k), k};
    const float th = std::max(1.0f, 1.8f * k);
    // radar rings
    const float spin = float(t * 0.25);
    for (int i = 0; i < 48; i++) {
        const float a0 = spin + i * 6.2832f / 48, a1 = a0 + 6.2832f / 96;
        dl->PathArcTo(X(200, 185), 168 * k, a0, a1, 4);
        dl->PathStroke(Cyan(0.16f), 0, std::max(1.0f, k));
    }
    dl->AddCircle(X(200, 185), 154 * k, Cyan(0.08f), 96, std::max(1.0f, k));
    // ear pods, antenna
    const ImU32 pod = Rgba(13, 24, 36), edge = Rgba(54, 82, 107);
    Poly(dl, X, {58, 148, 82, 136, 86, 228, 60, 218}, pod, edge, th);
    Poly(dl, X, {342, 148, 318, 136, 314, 228, 340, 218}, pod, edge, th);
    dl->AddRectFilled(X(64, 160), X(76, 202), Rgba(24, 42, 59), 2 * k);
    dl->AddRect(X(64, 160), X(76, 202), Cyan(0.5f), 2 * k);
    dl->AddRectFilled(X(324, 160), X(336, 202), Rgba(24, 42, 59), 2 * k);
    dl->AddRect(X(324, 160), X(336, 202), Cyan(0.5f), 2 * k);
    dl->AddLine(X(336, 142), X(346, 54), Rgba(77, 109, 136), 3 * k);
    dl->AddCircleFilled(X(346, 52), 4 * k, Accent());
    // dome and jaw: M90 135 C90 62 138 28 200 28 C262 28 310 62 310 135 L322 225 L292 308 L244 338 L200 344 L156 338 L108 308 L78 225 Z
    dl->PathLineTo(X(90, 135));
    dl->PathBezierCubicCurveTo(X(90, 62), X(138, 28), X(200, 28), 20);
    dl->PathBezierCubicCurveTo(X(262, 28), X(310, 62), X(310, 135), 20);
    for (float p[][2] = {{322, 225}, {292, 308}, {244, 338}, {200, 344}, {156, 338}, {108, 308}, {78, 225}}; auto& q : p)
        dl->PathLineTo(X(q[0], q[1]));
    std::vector<ImVec2> dome(dl->_Path.begin(), dl->_Path.end());
    dl->PathClear();
    // vertical shading: three bands of the gradient (#223242 -> #13202d -> #09111a)
    dl->AddConcavePolyFilled(dome.data(), int(dome.size()), Rgba(19, 32, 45));
    // the light from above (the mockup's #223242 top of the shell): a soft inner cap
    dl->PathLineTo(X(108, 128));
    dl->PathBezierCubicCurveTo(X(110, 72), X(150, 42), X(200, 42), 16);
    dl->PathBezierCubicCurveTo(X(250, 42), X(290, 72), X(292, 128), 16);
    dl->PathBezierCubicCurveTo(X(250, 112), X(150, 112), X(108, 128), 16);
    dl->PathFillConcave(Rgba(34, 50, 66, 0.75f));
    dl->AddPolyline(dome.data(), int(dome.size()), Rgba(76, 107, 134), ImDrawFlags_Closed, 2.5f * k);
    // crest with the squad stripe, brow markings
    Poly(dl, X, {186, 28, 214, 28, 219, 116, 200, 124, 181, 116}, Rgba(23, 39, 54), Rgba(78, 110, 138), th);
    Poly(dl, X, {194, 34, 206, 34, 209, 112, 200, 118, 191, 112}, Accent(0.92f), 0, 0);
    Poly(dl, X, {114, 96, 154, 78, 158, 92, 118, 110}, Accent(0.85f), 0, 0);
    Poly(dl, X, {286, 96, 246, 78, 242, 92, 282, 110}, Accent(0.85f), 0, 0);
    // brow ridge, cheek plates
    Poly(dl, X, {84, 142, 144, 128, 200, 134, 256, 128, 316, 142, 310, 156, 255, 142, 200, 147, 145, 142, 90, 156}, Rgba(11, 21, 32),
         Rgba(83, 117, 145), th);
    Poly(dl, X, {90, 198, 166, 206, 172, 284, 120, 294, 88, 232}, Rgba(13, 24, 36), Rgba(45, 71, 94), th);
    Poly(dl, X, {310, 198, 234, 206, 228, 284, 280, 294, 312, 232}, Rgba(13, 24, 36), Rgba(45, 71, 94), th);
    // the T-visor, pulsing
    const float pulse = 0.75f + 0.25f * float(std::sin(t * 2.2));
    static const float visor[] = {98, 152, 145, 144, 200, 148, 255, 144, 302, 152, 292, 184, 222, 188, 215, 268, 200, 278, 185, 268,
                                  178, 188, 108, 184};
    std::vector<ImVec2> vv;
    for (int i = 0; i < 24; i += 2) vv.push_back(X(visor[i], visor[i + 1]));
    for (int g = 3; g >= 1; g--) dl->AddPolyline(vv.data(), int(vv.size()), Cyan(0.10f * pulse), ImDrawFlags_Closed, g * 6 * k);
    dl->AddConcavePolyFilled(vv.data(), int(vv.size()), Rgba(0, 150, 190));
    // the brighter upper bar of the T (#a8f7ff -> #00e5ff)
    Poly(dl, X, {98, 152, 145, 144, 200, 148, 255, 144, 302, 152, 298, 166, 102, 166}, Rgba(0, 229, 255, 0.85f * pulse + 0.1f), 0, 0);
    Poly(dl, X, {102, 152, 145, 146, 200, 150, 255, 146, 298, 152, 297, 156, 103, 156}, Rgba(168, 247, 255, 0.6f * pulse), 0, 0);
    dl->AddPolyline(vv.data(), int(vv.size()), Rgba(214, 251, 255), ImDrawFlags_Closed, 2 * k);
    // scanlines and the reticle inside the visor
    dl->AddLine(X(110, 160), X(290, 160), Rgba(255, 255, 255, 0.28f), k);
    dl->AddLine(X(110, 170), X(290, 170), Rgba(0, 43, 61, 0.32f), 1.5f * k);
    dl->AddLine(X(110, 180), X(290, 180), Rgba(0, 43, 61, 0.28f), 1.5f * k);
    const float rx = 200 + 46 * float(std::sin(t * 0.7)), ry = 168;
    dl->AddCircle(X(rx, ry), 14 * k, Rgba(3, 38, 54), 32, 1.6f * k);
    dl->AddCircleFilled(X(rx, ry), 4 * k, Rgba(255, 255, 255));
    dl->AddLine(X(rx - 24, ry), X(rx - 12, ry), Rgba(3, 38, 54), 1.6f * k);
    dl->AddLine(X(rx + 12, ry), X(rx + 24, ry), Rgba(3, 38, 54), 1.6f * k);
    // vocoder, filters, rim highlight
    Poly(dl, X, {164, 294, 236, 294, 228, 332, 172, 332}, Rgba(9, 19, 29), Rgba(69, 100, 126), th);
    dl->AddLine(X(176, 304), X(224, 304), Cyan(0.65f), 2 * k);
    dl->AddLine(X(179, 313), X(221, 313), Cyan(0.45f), 2 * k);
    dl->AddLine(X(183, 322), X(217, 322), Cyan(0.30f), 2 * k);
    for (float fx : {136.0f, 264.0f}) {
        dl->AddCircleFilled(X(fx, 274), 11 * k, Rgba(8, 17, 26));
        dl->AddCircle(X(fx, 274), 11 * k, Rgba(69, 100, 126), 24, th);
        dl->AddCircleFilled(X(fx, 274), 4 * k, Accent(0.85f));
    }
    dl->PathLineTo(X(104, 128));
    dl->PathBezierCubicCurveTo(X(108, 68), X(148, 38), X(200, 38), 16);
    dl->PathBezierCubicCurveTo(X(252, 38), X(292, 68), X(296, 128), 16);
    dl->PathStroke(Rgba(78, 107, 133, 0.65f), 0, 2 * k);
}

// ---- frame pieces ----
void Background(ImDrawList* dl, ImVec2 sz, double t)
{
    dl->AddRectFilled(V(0, 0), sz, Rgba(4, 8, 13));
    // a soft cyan glow in the middle (the mockup's radial gradient)
    const ImVec2 c = V(sz.x * 0.5f, sz.y * 0.42f);
    for (int i = 12; i >= 1; i--) dl->AddCircleFilled(c, sz.x * 0.05f * i, Rgba(0, 170, 215, 0.010f), 64);
    const float g = S(44);
    for (float x = std::fmod(sz.x * 0.5f, g); x < sz.x; x += g) dl->AddLine(V(x, 0), V(x, sz.y), Cyan(0.028f));
    for (float y = std::fmod(sz.y * 0.5f, g); y < sz.y; y += g) dl->AddLine(V(0, y), V(sz.x, y), Cyan(0.028f));
    for (float y = 0; y < sz.y; y += S(3)) dl->AddLine(V(0, y), V(sz.x, y), Cyan(0.012f));
    // helmet bezel: the top tab
    const float tw = std::min(S(320), sz.x * 0.46f);
    const ImVec2 bz[4] = {V(sz.x * 0.5f - tw * 0.5f, 0), V(sz.x * 0.5f + tw * 0.5f, 0), V(sz.x * 0.5f + tw * 0.42f, S(18)), V(sz.x * 0.5f - tw * 0.42f, S(18))};
    dl->AddConvexPolyFilled(bz, 4, Rgba(7, 16, 25));
    dl->AddLine(bz[3], bz[2], Cyan(), S(2));
    dl->AddLine(V(bz[3].x, bz[3].y + S(2)), V(bz[2].x, bz[2].y + S(2)), Cyan(0.25f), S(5));
    (void)t;
}
void Vignette(ImDrawList* dl, ImVec2 sz)
{
    const float e = S(70);
    const ImU32 dark = Rgba(0, 0, 0, 0.55f), clear = Rgba(0, 0, 0, 0);
    dl->AddRectFilledMultiColor(V(0, 0), V(sz.x, e), dark, dark, clear, clear);
    dl->AddRectFilledMultiColor(V(0, sz.y - e), V(sz.x, sz.y), clear, clear, dark, dark);
    dl->AddRectFilledMultiColor(V(0, 0), V(e, sz.y), dark, clear, clear, dark);
    dl->AddRectFilledMultiColor(V(sz.x - e, 0), V(sz.x, sz.y), clear, dark, dark, clear);
    dl->AddRect(V(0, 0), sz, Cyan(0.25f), 0, 0, S(1));
}
void GrimeAndWiper(ImDrawList* dl, ImVec2 sz, double t)
{
    if (g_grime > 0) {
        const float a = g_grime;
        dl->AddCircleFilled(V(sz.x * 0.18f, sz.y * 0.24f), sz.x * 0.11f, Rgba(74, 222, 128, 0.10f * a), 48);
        dl->AddCircleFilled(V(sz.x * 0.82f, sz.y * 0.72f), sz.x * 0.13f, Rgba(74, 222, 128, 0.08f * a), 48);
        dl->AddCircleFilled(V(sz.x * 0.73f, sz.y * 0.21f), sz.x * 0.09f, Rgba(245, 158, 11, 0.07f * a), 48);
        dl->AddCircleFilled(V(sz.x * 0.36f, sz.y * 0.80f), sz.x * 0.07f, Rgba(120, 60, 30, 0.10f * a), 48);
    }
    const double w = t - g_wiperStart;
    if (w >= 0 && w < 0.95) {
        const float u = float(w / 0.95), e = u * u * (3 - 2 * u), x = sz.x * (-0.12f + 1.2f * e), bw = sz.x * 0.10f;
        dl->AddRectFilledMultiColor(V(x - bw * 0.5f, 0), V(x, sz.y), Cyan(0), Cyan(0.75f), Cyan(0.75f), Cyan(0));
        dl->AddRectFilledMultiColor(V(x, 0), V(x + bw * 0.4f, sz.y), Rgba(255, 255, 255, 0.85f), Cyan(0), Cyan(0), Rgba(255, 255, 255, 0.85f));
        if (g_grime > 0 && e > 0.5f) g_grime = std::max(0.0f, g_grime - 0.08f);
    }
}
bool CaptionButton(const char* id, int kind, ImVec2 pos, float w, float h)
{
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushID(id);
    const bool c = ImGui::InvisibleButton("##cap", V(w, h));
    const bool hov = ImGui::IsItemHovered();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hov) { dl->AddRectFilled(pos, V(pos.x + w, pos.y + h), kind == 1 ? Rgba(239, 68, 68, 0.75f) : Cyan(0.15f), S(4)); g_overInteractive = true; }
    const ImVec2 m = V(pos.x + w * 0.5f, pos.y + h * 0.5f);
    const float r = S(5);
    if (kind == 0) dl->AddLine(V(m.x - r, m.y + r * 0.6f), V(m.x + r, m.y + r * 0.6f), kText2, S(1.4f));
    else { dl->AddLine(V(m.x - r, m.y - r), V(m.x + r, m.y + r), kText2, S(1.4f)); dl->AddLine(V(m.x + r, m.y - r), V(m.x - r, m.y + r), kText2, S(1.4f)); }
    return c;
}
void Chip(ImDrawList* dl, ImVec2& at, const char* label, const char* value, ImU32 dot, ImU32 valCol)
{
    const float pad = S(10), h = S(26);
    const float w = (dot ? S(14) : 0) + TextW(g_fMonoSm, label) + S(6) + TextW(g_fMono, value) + pad * 2;
    dl->AddRectFilled(at, V(at.x + w, at.y + h), Rgba(3, 9, 15, 0.8f), S(4));
    dl->AddRect(at, V(at.x + w, at.y + h), Cyan(0.22f), S(4));
    float x = at.x + pad;
    if (dot) { dl->AddCircleFilled(V(x + S(4), at.y + h * 0.5f), S(3.5f), dot); x += S(14); }
    Text(dl, g_fMonoSm, V(x, at.y + (h - g_fMonoSm->FontSize) * 0.5f), kMuted, label);
    x += TextW(g_fMonoSm, label) + S(6);
    Text(dl, g_fMono, V(x, at.y + (h - g_fMono->FontSize) * 0.5f), valCol, value);
    at.x += w + S(8);
}
std::string DisplaySummary()
{
    const std::string fs = Ini("RC_FULLSCREEN"), win = Ini("RC_WINDOW");
    std::string s = fs == "1" ? "FULLSCREEN" : win.empty() ? "WINDOW AUTO" : win;
    for (auto& ch : s) if (ch == 'x') ch = 'X';
    return s + " @ " + (Ini("RC_FPS") == "30" ? "30" : "60");
}
void Header(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, kPanel, S(8));
    dl->AddRect(a, b, Cyan(0.34f), S(8));
    dl->AddLine(V(a.x + S(6), a.y + S(1)), V(b.x - S(6), a.y + S(1)), Accent(), S(2));
    float x = a.x + S(14);
    const float midY = (a.y + b.y) * 0.5f;
    if (g_iconSrv) dl->AddImage((ImTextureID)g_iconSrv, V(x, midY - S(21)), V(x + S(42), midY + S(21)));
    x += S(54);
    Text(dl, g_fMonoSm, V(x, a.y + S(12)), Cyan(0.75f), "8GRAMLABS // STATIC RECOMPILATION", S(1.0f));
    Text(dl, g_fDisplayLg, V(x, a.y + S(26)), kText, "PROJECT DELTA", S(2.0f));
    float px = x + TextW(g_fDisplayLg, "PROJECT DELTA", S(2.0f)) + S(12);
    auto pill = [&](const std::string& s, ImU32 col) {
        const float w = TextW(g_fMonoSm, s.c_str()) + S(14);
        dl->AddRectFilled(V(px, a.y + S(31)), V(px + w, a.y + S(49)), Rgba(3, 9, 15), S(9));
        dl->AddRect(V(px, a.y + S(31)), V(px + w, a.y + S(49)), col, S(9));
        Text(dl, g_fMonoSm, V(px + S(7), a.y + S(33)), col, s.c_str());
        px += w + S(6);
    };
    pill("v" + core::Utf8(core::Version()), Cyan(0.8f));
        // telemetry chips
    ImVec2 at = V(px + S(18), midY - S(13));
    const bool inst = Installed();
    Chip(dl, at, "GAME:", inst ? "INSTALLED" : "NOT INSTALLED", inst ? kGreen : kAmber, inst ? kText : kAmber);
    Chip(dl, at, "RENDERER:", "VULKAN", 0, kText);
    Chip(dl, at, "TARGET:", DisplaySummary().c_str(), 0, kText);
    // actions
    const float bh = S(30);
    float bx = b.x - S(14) - S(64);
    CaptionButton("close", 1, V(bx + S(34), midY - S(15)), S(30), S(30)) ? (void)(g_quit = true) : (void)0;
    if (CaptionButton("min", 0, V(bx, midY - S(15)), S(30), S(30))) ShowWindow(g_hwnd, SW_MINIMIZE);
    bx -= S(10) + S(86);
    ImGui::SetCursorScreenPos(V(bx, midY - bh * 0.5f));
    if (HudButton("sfx", g_sfx ? "SOUND: ON" : "SOUND: OFF", V(S(86), bh))) g_sfx = !g_sfx;
    g_captionBottom = b.y;
}

void LeftPanel(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Panel(dl, a, b, "MENU", "");
    static const char* names[TabCount] = {"Play", "Display & Sound", "Controls", "Texture Pack & Mods", "Diagnostics & Updates"};
    float y = a.y + S(50);
    for (int i = 0; i < TabCount; i++) {
        const ImVec2 p = V(a.x + S(10), y), q = V(b.x - S(10), y + S(36));
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##nav", V(q.x - p.x, q.y - p.y))) { g_tab = i; Play(g_sBlip); }
        const bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        if (hov) g_overInteractive = true;
        const bool on = g_tab == i;
        dl->AddRectFilled(p, q, on ? Cyan(0.14f) : hov ? Cyan(0.07f) : Rgba(0, 0, 0, 0), S(5));
        if (on) { dl->AddRect(p, q, Cyan(0.55f), S(5)); dl->AddRectFilled(p, V(p.x + S(3), q.y), Accent(), S(2)); }
        Text(dl, g_fUi, V(p.x + S(12), p.y + (S(36) - g_fUi->FontSize) * 0.5f), on ? kText : kText2, names[i]);
        char code[4];
        snprintf(code, sizeof code, "%02d", i + 1);
        Text(dl, g_fMonoSm, V(q.x - S(24), p.y + S(12)), on ? Accent() : kMuted, code);
        y += S(41);
    }
    y += S(8);
    dl->AddLine(V(a.x + S(12), y), V(b.x - S(12), y), Cyan(0.15f));
    y += S(10);
    Text(dl, g_fMonoSm, V(a.x + S(14), y), kMuted, "QUICK SETTINGS", S(1.0f));
    ImGui::SetCursorScreenPos(V(a.x + S(8), y + S(20)));
    ImGui::BeginGroup();
    const float w = b.x - a.x - S(16);
    IniSwitch("q_fs", "Fullscreen", "RC_FULLSCREEN", "1", false, w);
    IniSwitch("q_vsync", "VSync", "RC_VSYNC", "0", true, w);
    IniSwitch("q_fxaa", "FXAA Anti-Aliasing", "RC_FXAA", "1", false, w);
    bool hc = g_highContrast;
    if (Switch("q_hc", "High-contrast launcher", &hc, w)) { g_highContrast = hc; ApplyStyle(); }
    bool cl = g_closeAfterPlay;
    if (Switch("q_close", "Close launcher on Play", &cl, w)) g_closeAfterPlay = cl;
    ImGui::EndGroup();
}

void PathField(const char* id, const char* label, char* buf, size_t cap, bool folder, const wchar_t* filter, float w)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    Text(dl, g_fMonoSm, p, kText2, label, S(0.8f));
    ImGui::SetCursorScreenPos(V(p.x, p.y + S(18)));
    ImGui::PushID(id);
    ImGui::SetNextItemWidth(w - S(96));
    ImGui::InputText("##p", buf, cap);
    if (ImGui::IsItemHovered()) g_overInteractive = true;
    ImGui::SameLine(0, S(8));
    if (HudButton("browse", "BROWSE", V(S(88), ImGui::GetFrameHeight())))
        folder ? PickFolder(buf, cap) : PickFile(buf, cap, filter, L"Pick a file");
    ImGui::PopID();
}

void DeployTab(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool inst = Installed();
    Panel(dl, a, b, "PLAY", inst ? "STATUS: READY" : "STATUS: NOT INSTALLED", inst ? kGreen : kAmber);
    const float w = b.x - a.x;
    const float footer = inst ? S(118) : S(222);
    const ImVec2 sa = V(a.x + S(14), a.y + S(50)), sb = V(b.x - S(14), b.y - footer - S(6));
    dl->AddRectFilled(sa, sb, Rgba(3, 8, 14, 0.7f), S(8));
    dl->AddRect(sa, sb, Cyan(0.18f), S(8));
    const std::wstring ver = inst ? core::InstalledVersion(g_dir) : L"";
    char row[160];
    snprintf(row, sizeof row, "GAME BUILD: %s", inst ? ("v" + core::Utf8(ver.empty() ? core::Version() : ver)).c_str() : "NONE");
    Text(dl, g_fMonoSm, V(sa.x + S(12), sa.y + S(10)), kText2, row);
    snprintf(row, sizeof row, "RENDER: %sx  AA: %s", Ini("RC_SCALE").empty() ? "2" : Ini("RC_SCALE").c_str(), Ini("RC_FXAA") == "1" ? "FXAA" : "OFF");
    Text(dl, g_fMonoSm, V(sb.x - S(12) - TextW(g_fMonoSm, row), sa.y + S(10)), kText2, row);
    const float hh = std::max(S(80), sb.y - sa.y - S(64));
    DrawHelmet(dl, V((sa.x + sb.x) * 0.5f, (sa.y + sb.y) * 0.5f), hh, ImGui::GetTime());
    snprintf(row, sizeof row, "GAME: STAR WARS REPUBLIC COMMANDO (XBOX, USA)");
    Text(dl, g_fMonoSm, V(sa.x + S(12), sb.y - S(22)), kText2, row);
    snprintf(row, sizeof row, "DISPLAY: %s", DisplaySummary().c_str());
    Text(dl, g_fMonoSm, V(sb.x - S(12) - TextW(g_fMonoSm, row), sb.y - S(22)), kText2, row);

    float y = b.y - footer;
    const float x0 = a.x + S(14), fw = w - S(28);
    if (inst) {
        ImGui::SetCursorScreenPos(V(x0, y));
        if (HudButton("play", "PLAY", V(fw - S(190), S(52)), BtnAccent, !g_busy, true)) DoPlay();
        ImGui::SetCursorScreenPos(V(x0 + fw - S(180), y));
        if (HudButton("folder", "OPEN INSTALL FOLDER", V(S(180), S(52)))) OpenPath(g_dir);
        y += S(64);
        const std::string line = "> " + core::Utf8(g_dir) + "\\delta.exe   settings: settings.ini [settings]";
        dl->AddRectFilled(V(x0, y), V(x0 + fw, y + S(34)), Rgba(2, 6, 11), S(5));
        dl->AddRect(V(x0, y), V(x0 + fw, y + S(34)), Cyan(0.2f), S(5));
        dl->PushClipRect(V(x0, y), V(x0 + fw - S(80), y + S(34)), true);
        Text(dl, g_fMonoSm, V(x0 + S(10), y + S(11)), Cyan(0.85f), line.c_str());
        dl->PopClipRect();
        ImGui::SetCursorScreenPos(V(x0 + fw - S(72), y + S(5)));
        if (HudButton("copy", "COPY", V(S(64), S(24)))) { ImGui::SetClipboardText((core::Utf8(g_dir) + "\\delta.exe").c_str()); Toast("Path copied"); }
    } else {
        ImGui::SetCursorScreenPos(V(x0, y));
        PathField("iso", "YOUR DISC IMAGE (STAR WARS REPUBLIC COMMANDO, XBOX, USA)", g_isoBuf, sizeof g_isoBuf, false,
                  L"Xbox disc image (*.iso;*.xiso)\0*.iso;*.xiso\0All files\0*.*\0", fw);
        ImGui::SetCursorScreenPos(V(x0, y + S(54)));
        PathField("dir", "INSTALL FOLDER", g_dirBuf, sizeof g_dirBuf, true, nullptr, fw);
        ImGui::SetCursorScreenPos(V(x0, y + S(108)));
        ImGui::BeginGroup();
        Switch("sc_desk", "Desktop shortcut", &g_desktop, fw * 0.5f - S(6));
        ImGui::EndGroup();
        ImGui::SetCursorScreenPos(V(x0 + fw * 0.5f + S(6), y + S(108)));
        ImGui::BeginGroup();
        Switch("sc_sm", "Start menu shortcut", &g_startMenu, fw * 0.5f - S(6));
        ImGui::EndGroup();
        ImGui::SetCursorScreenPos(V(x0, y + S(148)));
        if (HudButton("install", "INSTALL", V(fw, S(52)), BtnAccent, !g_busy, true)) StartInstall(false);
    }
}

void Grid(ImVec2 a, ImVec2 b, const std::vector<ComboDef>& defs, float& y, float colW)
{
    for (size_t i = 0; i < defs.size(); i++) {
        const float x = a.x + S(14) + (i % 2) * (colW + S(12));
        ImGui::SetCursorScreenPos(V(x, y));
        SettingCard(defs[i], colW);
        if (i % 2 == 1 || i + 1 == defs.size()) y += S(104) + S(12);
    }
}
void DisplayTab(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Panel(dl, a, b, "DISPLAY, GRAPHICS & SOUND", "VULKAN");
    ImGui::SetCursorScreenPos(V(a.x + S(2), a.y + S(44)));
    ImGui::BeginChild("disp", V(b.x - a.x - S(4), b.y - a.y - S(48)), 0);
    const float colW = (b.x - a.x - S(28) - S(12)) * 0.5f;
    float y = ImGui::GetCursorScreenPos().y + S(6);
    const ImVec2 ca = V(a.x, y);
    Text(dl, g_fMonoSm, V(a.x + S(14), y), kMuted, "DISPLAY", S(1.0f));
    y += S(20);
    Grid(ca, b, g_display, y, colW);
    ImGui::SetCursorScreenPos(V(a.x + S(14) + colW + S(12), y - S(116)));
    if (g_display.size() % 2 == 1) BrightnessCard(colW);
    else { ImGui::SetCursorScreenPos(V(a.x + S(14), y)); BrightnessCard(colW); y += S(116); }
    Text(ImGui::GetWindowDrawList(), g_fMonoSm, V(a.x + S(14), y), kMuted, "SOUND", S(1.0f));
    y += S(20);
    ImGui::SetCursorScreenPos(V(a.x + S(14), y));
    VolumeCard(colW);
    y += S(116);
    Text(ImGui::GetWindowDrawList(), g_fMonoSm, V(a.x + S(14), y), kMuted, "GRAPHICS", S(1.0f));
    y += S(20);
    Grid(ca, b, g_graphics, y, colW);
    ImGui::SetCursorScreenPos(V(a.x + S(14), y));
    SwitchCard("Rendering", colW, 3, [](float w) {
        IniSwitch("g_fs", "Fullscreen (borderless)", "RC_FULLSCREEN", "1", false, w);
        IniSwitch("g_vs", "VSync (no tearing)", "RC_VSYNC", "0", true, w);
        IniSwitch("g_fxaa", "FXAA anti-aliasing", "RC_FXAA", "1", false, w);
    });
    ImGui::SetCursorScreenPos(V(a.x + S(14) + colW + S(12), y));
    SwitchCard("Lighting", colW, 3, [](float w) {
        IniSwitch("g_ao", "Ambient occlusion (SSAO)", "RC_AO", "1", false, w);
        IniSwitch("g_spec", "Specular highlights", "RC_SPEC", "0", true, w);
        IniSwitch("g_bump", "Bump mapping", "RC_BUMPSCALE", "0", true, w);
    });
    y += S(40) + 3 * S(31) + S(8) + S(12);
    Text(ImGui::GetWindowDrawList(), g_fMonoSm, V(a.x + S(14), y), kMuted, "PICTURE", S(1.0f));
    y += S(20);
    Grid(ca, b, g_picture, y, colW);
    ImGui::SetCursorScreenPos(V(a.x + S(14), y));
    SwitchCard("Filters", colW, 1, [](float w) { IniSwitch("g_crt", "CRT look (scanlines)", "RC_CRT", "1", false, w); });
    y += S(40) + S(31) + S(8) + S(12);
    ImGui::SetCursorScreenPos(V(a.x + S(14), y));
    ImGui::PushFont(g_fUiSm);
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted("Changes apply the next time the game starts. In game, F1 (or L3 + R3) opens the same settings.");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::Dummy(V(0, S(10)));
    ImGui::EndChild();
}
void ControlsTab(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Panel(dl, a, b, "CONTROLS", "KEYBOARD / GAMEPAD");
    const float colW = (b.x - a.x - S(28) - S(12)) * 0.5f;
    float y = a.y + S(52);
    ImGui::SetCursorScreenPos(V(a.x + S(14), y));
    SwitchCard("Camera", colW, 4, [](float w) {
        IniSwitch("c_y", "Invert look up / down", "RC_INVERTY", "1", false, w);
        IniSwitch("c_x", "Invert look left / right", "RC_INVERTX", "1", false, w);
        // runtime/src/mouse.c: direct mouse look; sensitivity is in the F1 menu
        IniSwitch("c_m", "Mouse look", "RC_MOUSELOOK", "0", true, w);
        IniSwitch("c_my", "Invert mouse up / down", "RC_INVERTMOUSE", "1", false, w);
    });
    ImGui::SetCursorScreenPos(V(a.x + S(14) + colW + S(12), y));
    SwitchCard("Controllers", colW, 2, [](float w) {
        IniSwitch("c_p2", "Second controller (port 2)", "RC_PADS", "2", false, w);
        // RC_GLYPHS (runtime/src/hle.c): which buttons the game's prompts show
        static const Choice icons[] = {{"Match my controller (default)", ""}, {"Xbox", "xbox"}, {"PlayStation", "playstation"},
                                       {"Nintendo", "nintendo"}, {"Keyboard", "keyboard"}, {"Original Xbox", "original"}};
        const std::string cur = Ini("RC_GLYPHS");
        int sel = 0;
        for (int i = 0; i < 6; i++)
            if (cur == icons[i].value) sel = i;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + S(4));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Button icons");
        ImGui::SameLine(S(130));
        ImGui::SetNextItemWidth(w - S(134));
        if (ImGui::BeginCombo("##glyphs", icons[sel].label)) {
            for (int i = 0; i < 6; i++)
                if (ImGui::Selectable(icons[i].label, i == sel)) {
                    SetIni("RC_GLYPHS", icons[i].value);
                    AddLog(std::string("Button icons: ") + icons[i].label, Cyan(0.8f));
                    Play(g_sBlip);
                }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) g_overInteractive = true;
    });
    y += S(40) + 4 * S(31) + S(8) + S(16);
    Text(dl, g_fMonoSm, V(a.x + S(14), y), kMuted, "KEYBOARD (PLAYER 1)", S(1.0f));
    y += S(22);
    struct K { const char *key, *pad; };
    static const K keys[] = {{"Mouse", "Look"}, {"Left / right mouse", "Fire / zoom"},
                             {"Middle mouse / wheel", "Alt fire / weapons"}, {"Space / R / Ctrl", "Jump / reload / duck"},
                             {"W A S D", "Left stick (move)"}, {"I J K L", "Right stick (look)"}, {"Arrow keys", "D-pad (squad orders)"},
                             {"Enter", "START"}, {"Backspace", "BACK"}, {"Z", "A"}, {"X", "B"}, {"C", "X"}, {"V", "Y"},
                             {"F", "Black (RB)"}, {"G", "White (LB)"}, {"Q", "Left trigger"}, {"E", "Right trigger"}, {"F1 / Esc", "Recomp settings menu"}};
    const int n = int(sizeof keys / sizeof keys[0]);
    const float rowH = S(28);
    for (int i = 0; i < n; i++) {
        const float x = a.x + S(14) + (i % 2) * (colW + S(12)), ry = y + (i / 2) * (rowH + S(6));
        if (ry + rowH > b.y - S(10)) break;
        dl->AddRectFilled(V(x, ry), V(x + colW, ry + rowH), kCard, S(4));
        dl->AddRect(V(x, ry), V(x + colW, ry + rowH), Cyan(0.16f), S(4));
        Text(dl, g_fUi, V(x + S(10), ry + (rowH - g_fUi->FontSize) * 0.5f), kText, keys[i].pad);
        const float kw = TextW(g_fMono, keys[i].key) + S(16);
        dl->AddRectFilled(V(x + colW - kw - S(6), ry + S(4)), V(x + colW - S(6), ry + rowH - S(4)), Rgba(3, 9, 15), S(3));
        dl->AddRect(V(x + colW - kw - S(6), ry + S(4)), V(x + colW - S(6), ry + rowH - S(4)), Accent(0.6f), S(3));
        Text(dl, g_fMono, V(x + colW - kw + S(2), ry + (rowH - g_fMono->FontSize) * 0.5f), Accent(), keys[i].key);
    }
}
std::string ReadSettingsFile()
{
    FILE* f = _wfopen((SettingsDir() + L"\\settings.ini").c_str(), L"rb");
    if (!f) return "; settings.ini is empty: every setting is at the game's default.";
    std::string s;
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
    fclose(f);
    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
    return s;
}
static bool HaveHdMovies(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*.gtm").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return false;
    FindClose(f);
    return true;
}
void ModsTab(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const std::string hd = Ini("RC_HDTEX");
    Panel(dl, a, b, "TEXTURE PACK & MODS", hd.empty() ? "TEXTURE PACK: OFF" : "TEXTURE PACK: ON", hd.empty() ? kMuted : kGreen);
    const float x0 = a.x + S(14), fw = b.x - a.x - S(28);
    float y = a.y + S(52);
    // the texture pack card
    const float ch = S(206);
    dl->AddRectFilled(V(x0, y), V(x0 + fw, y + ch), kCard, S(6));
    dl->AddRect(V(x0, y), V(x0 + fw, y + ch), hd.find("reskin") == std::string::npos ? Cyan(0.22f) : Rgba(34, 197, 94, 0.5f), S(6));
    Text(dl, g_fDisplay, V(x0 + S(12), y + S(10)), kText, "SWRC Reskin-Remaster (texture pack)", S(0.6f));
    ImGui::SetCursorScreenPos(V(x0 + S(12), y + S(34)));
    ImGui::PushTextWrapPos(x0 + fw - S(12));
    ImGui::PushFont(g_fUiSm);
    ImGui::PushStyleColor(ImGuiCol_Text, kText2);
    ImGui::TextWrapped("High-resolution textures for the PC release, made by its modding community. Pick the pack's .7z (or its "
                       "unpacked folder); IMPORT converts its texture packages for the recomp, which swaps them in for the Xbox "
                       "textures while you play. The pack is not included: use your own copy.");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(V(x0 + S(12), y + S(96)));
    PathField("pack", "PACK (.7z OR FOLDER)", g_packBuf, sizeof g_packBuf, false, L"Texture pack (*.7z)\0*.7z\0All files\0*.*\0", fw - S(24));
    ImGui::SetCursorScreenPos(V(x0 + S(12), y + S(152)));
    if (HudButton("pimport", "IMPORT PACK", V(S(150), S(40)), BtnCyan, !g_busy && Installed())) StartPackImport();
    ImGui::SetCursorScreenPos(V(x0 + S(172), y + S(152)));
    const std::wstring packDir = SettingsDir() + L"\\texturepacks\\reskin";
    bool on = hd == core::Utf8(packDir);
    const bool have = core::Exists(packDir + L"\\index.txt");
    ImGui::BeginGroup();
    if (Switch("ptoggle", have ? "Use the texture pack" : "Use the texture pack (import it first)", &on, fw - S(184))) {
        if (on && !have) { on = false; Toast("Import the pack first"); }
        else SetIni("RC_HDTEX", on ? core::Utf8(packDir) : "");
    }
    ImGui::EndGroup();
    y += ch + S(14);
    // the HD pack card: a folder made with tools/hdtex/make_pack.py from the player's own copy of the game
    const float ch2 = S(236);
    const bool hdOn = !hd.empty() && hd != core::Utf8(packDir);
    if (!g_hdBuf[0]) snprintf(g_hdBuf, sizeof g_hdBuf, "%s", hdOn ? hd.c_str() : core::Utf8(SettingsDir() + L"\\texturepacks\\hd").c_str());
    const bool haveHd = core::Exists(core::Wide(g_hdBuf) + L"\\index.txt");
    dl->AddRectFilled(V(x0, y), V(x0 + fw, y + ch2), kCard, S(6));
    dl->AddRect(V(x0, y), V(x0 + fw, y + ch2), hdOn ? Rgba(34, 197, 94, 0.5f) : Cyan(0.22f), S(6));
    Text(dl, g_fDisplay, V(x0 + S(12), y + S(10)), kText, "Project Delta HD textures (whole game)", S(0.6f));
    ImGui::SetCursorScreenPos(V(x0 + S(12), y + S(34)));
    ImGui::PushTextWrapPos(x0 + fw - S(12));
    ImGui::PushFont(g_fUiSm);
    ImGui::PushStyleColor(ImGuiCol_Text, kText2);
    ImGui::TextWrapped("The game's own textures at 4x: levels, skies, characters, weapons, HUD and fonts. The pack is made from your "
                       "copy of the game with tools/hdtex (see the README); pick its folder here. One pack is used at a time.");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(V(x0 + S(12), y + S(84)));
    PathField("hdpack", "HD PACK FOLDER", g_hdBuf, sizeof g_hdBuf, true, nullptr, fw - S(24));
    ImGui::SetCursorScreenPos(V(x0 + S(12), y + S(142)));
    bool on2 = hdOn;
    ImGui::BeginGroup();
    if (Switch("hdtoggle", haveHd ? "Use the HD textures" : "Use the HD textures (no pack in this folder)", &on2, fw - S(24))) {
        if (on2 && !haveHd) { on2 = false; Toast("No texture pack in this folder (index.txt is missing)"); }
        else SetIni("RC_HDTEX", on2 ? g_hdBuf : "");
    }
    ImGui::EndGroup();
    // HD movies: .gtm files in the movies folder next to the game (tools/hdtex/movies.py)
    const bool haveMov = HaveHdMovies(SettingsDir() + L"\\movies");
    bool on3 = haveMov && Ini("RC_HDMOVIES") != "0";
    ImGui::SetCursorScreenPos(V(x0 + S(12), y + S(188)));
    ImGui::BeginGroup();
    if (Switch("hdmovies", haveMov ? "Show the HD movies" : "Show the HD movies (none in the movies folder next to the game)", &on3, fw - S(24))) {
        if (on3 && !haveMov) Toast("No HD movies (.gtm) in the movies folder next to the game");
        else SetIni("RC_HDMOVIES", on3 ? "" : "0");
    }
    ImGui::EndGroup();
    y += ch2 + S(14);
    // settings.ini preview
    Text(dl, g_fMonoSm, V(x0, y + S(6)), kMuted, "SETTINGS.INI", S(1.0f));
    ImGui::SetCursorScreenPos(V(x0 + fw - S(282), y));
    if (HudButton("openini", "OPEN SETTINGS.INI", V(S(160), S(26)))) OpenPath(SettingsDir() + L"\\settings.ini");
    ImGui::SetCursorScreenPos(V(x0 + fw - S(114), y));
    if (HudButton("resetini", "RESET ALL", V(S(114), S(26)), BtnDanger)) {
        if (MessageBoxW(g_hwnd, L"Reset every setting to the game's default?", L"Project Delta", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            DeleteFileW((SettingsDir() + L"\\settings.ini").c_str());
            AddLog("Settings reset to defaults.", kAmber);
        }
    }
    y += S(34);
    const ImVec2 pa = V(x0, y), pb = V(x0 + fw, b.y - S(14));
    dl->AddRectFilled(pa, pb, Rgba(2, 6, 11), S(6));
    dl->AddRect(pa, pb, Cyan(0.2f), S(6));
    ImGui::SetCursorScreenPos(V(pa.x + S(10), pa.y + S(8)));
    ImGui::BeginChild("ini", V(pb.x - pa.x - S(14), pb.y - pa.y - S(12)), 0);
    ImGui::PushFont(g_fMono);
    ImGui::PushStyleColor(ImGuiCol_Text, Cyan(0.85f));
    ImGui::TextUnformatted(ReadSettingsFile().c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::EndChild();
}
void DiagTab(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Panel(dl, a, b, "DIAGNOSTICS & UPDATES", "LOG");
    const float x0 = a.x + S(14), fw = b.x - a.x - S(28);
    float y = a.y + S(52);
    const bool inst = Installed();
    struct B { const char *id, *label; BtnKind k; bool en; };
    const bool upd = g_releaseState == 1 && g_release.newer;
    std::string updLabel = upd ? "INSTALL UPDATE v" + g_release.tag : g_releaseState == 0 ? "CHECKING..." : "CHECK FOR UPDATES";
    float x = x0;
    auto btn = [&](const char* id, const char* label, BtnKind k, bool en, float w) {
        if (x + w > x0 + fw) { x = x0; y += S(40); }
        ImGui::SetCursorScreenPos(V(x, y));
        const bool c = HudButton(id, label, V(w, S(32)), k, en);
        x += w + S(8);
        return c;
    };
    if (btn("scan", "VERIFY GAME FILES", BtnCyan, inst && !g_busy, S(170))) StartVerify();
    if (btn("upd", updLabel.c_str(), upd ? BtnAccent : BtnNormal, !g_busy && g_releaseState != 0 && !core::g_portable, S(190))) {
        if (upd) StartDownloadUpdate();
        else StartReleaseCheck();
    }
    if (btn("rebuild", "REBUILD GAME", BtnNormal, inst && !g_busy, S(130))) StartInstall(true);
    if (btn("logs", "OPEN LOGS", BtnNormal, inst, S(110))) OpenPath(g_dir + L"\\build");
    if (btn("clear", "CLEAR LOG", BtnNormal, true, S(130))) g_log.clear();
    if (btn("uninst", "UNINSTALL", BtnDanger, inst && !g_busy, S(120))) {
        if (core::Uninstall(g_dir) == 0) { g_dir.clear(); g_quit = true; }
    }
    y += S(44);
    const float barH = S(40);
    const ImVec2 ta = V(x0, y), tb = V(x0 + fw, b.y - S(14) - barH);
    dl->AddRectFilled(ta, tb, Rgba(2, 6, 11), S(6));
    dl->AddRect(ta, tb, Cyan(0.2f), S(6));
    ImGui::SetCursorScreenPos(V(ta.x + S(10), ta.y + S(8)));
    ImGui::BeginChild("term", V(tb.x - ta.x - S(14), tb.y - ta.y - S(12)), 0);
    ImGui::PushFont(g_fMono);
    for (auto& l : g_log) {
        ImGui::PushStyleColor(ImGuiCol_Text, l.col);
        ImGui::TextWrapped("%s", l.text.c_str());
        ImGui::PopStyleColor();
    }
    if (g_logScroll) { ImGui::SetScrollHereY(1.0f); g_logScroll = false; }
    ImGui::PopFont();
    ImGui::EndChild();
    // progress
    const float py = b.y - S(10) - barH + S(8);
    char lbl[96];
    snprintf(lbl, sizeof lbl, "%s: %s", g_busy ? "TASK" : "STATUS", g_busy ? g_status.c_str() : "IDLE");
    Text(dl, g_fMonoSm, V(x0, py), kText2, lbl);
    char pct[8];
    snprintf(pct, sizeof pct, "%d%%", g_busy ? g_progress.load() : 0);
    Text(dl, g_fMonoSm, V(x0 + fw - TextW(g_fMonoSm, pct), py), kText2, pct);
    const float by = py + S(16);
    dl->AddRectFilled(V(x0, by), V(x0 + fw, by + S(8)), Rgba(20, 32, 44), S(4));
    const float f = (g_busy ? g_progress.load() : 0) / 100.0f;
    if (f > 0) dl->AddRectFilled(V(x0, by), V(x0 + fw * f, by + S(8)), Cyan(), S(4));
}

void RightRail(ImVec2 a, ImVec2 b)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Panel(dl, a, b, "ACCENT COLOR", "THEME");
    float y = a.y + S(50);
    for (int i = 0; i < 4; i++) {
        const Squad& s = kSquads[i];
        const ImVec2 p = V(a.x + S(10), y), q = V(b.x - S(10), y + S(50));
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(100 + i);
        if (ImGui::InvisibleButton("##sq", V(q.x - p.x, q.y - p.y))) { g_squad = i; ApplyStyle(); Play(g_sConfirm); AddLog(std::string("Accent color: ") + s.name + ".", Accent()); }
        const bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        if (hov) g_overInteractive = true;
        const bool on = g_squad == i;
        const ImU32 col = Rgba(s.r, s.g, s.b);
        dl->AddRectFilled(p, q, on ? Rgba(s.r, s.g, s.b, 0.16f) : hov ? kCardHover : kCard, S(6));
        dl->AddRect(p, q, on ? Rgba(s.r, s.g, s.b, 0.6f) : Cyan(0.16f), S(6));
        dl->AddRectFilled(V(p.x + S(10), p.y + S(12)), V(p.x + S(36), p.y + S(38)), Rgba(s.r, s.g, s.b, 0.2f), S(4));
        dl->AddRect(V(p.x + S(10), p.y + S(12)), V(p.x + S(36), p.y + S(38)), col, S(4));
        Text(dl, g_fMonoSm, V(p.x + S(19), p.y + S(19)), col, s.num);
        Text(dl, g_fDisplay, V(p.x + S(46), p.y + S(8)), on ? kText : kText2, s.name, S(1.2f));
        Text(dl, g_fUiSm, V(p.x + S(46), p.y + S(28)), kMuted, s.role);
        if (on) Text(dl, g_fMonoSm, V(q.x - S(52), p.y + S(19)), col, "ACTIVE");
        y += S(56);
    }
    y += S(6);
    dl->AddLine(V(a.x + S(12), y), V(b.x - S(12), y), Cyan(0.15f));
    y += S(10);
    Text(dl, g_fMonoSm, V(a.x + S(14), y), kMuted, "CURRENT SETTINGS", S(1.0f));
    y += S(22);
    auto kv = [&](const char* k, const std::string& v, ImU32 col = kText) {
        Text(dl, g_fUiSm, V(a.x + S(14), y), kText2, k);
        std::string s = v;
        const float maxw = (b.x - a.x) * 0.55f;
        while (s.size() > 4 && TextW(g_fMonoSm, s.c_str()) > maxw) s = ".." + s.substr(3);
        Text(dl, g_fMonoSm, V(b.x - S(14) - TextW(g_fMonoSm, s.c_str()), y + S(2)), col, s.c_str());
        y += S(22);
        dl->AddLine(V(a.x + S(14), y - S(4)), V(b.x - S(14), y - S(4)), Cyan(0.07f));
    };
    const bool inst = Installed();
    kv("Install", inst ? core::Utf8(g_dir) : "not installed", inst ? kText : kAmber);
    kv("Display", DisplaySummary());
    kv("VSync", Ini("RC_VSYNC") == "0" ? "OFF" : "ON");
    kv("Render scale", (Ini("RC_SCALE").empty() ? std::string("2") : Ini("RC_SCALE")) + "x");
    kv("Texture pack", Ini("RC_HDTEX").empty() ? "OFF" : Ini("RC_HDTEX").find("reskin") != std::string::npos ? "RESKIN-REMASTER" : "HD TEXTURES", Ini("RC_HDTEX").empty() ? kText2 : kGreen);
    kv("Updates", g_releaseState == 0 ? "checking" : g_releaseState == 2 ? "offline" : g_release.newer ? "v" + g_release.tag + " ready" : "up to date",
       g_release.newer ? Accent() : kText);
}

void Modal(ImVec2 sz)
{
    if (!g_modal) return;
    const float w = std::min(S(620), sz.x - S(40)), h = S(400);
    const ImVec2 a = V((sz.x - w) * 0.5f, (sz.y - h) * 0.5f), b = V(a.x + w, a.y + h);
    ImGui::SetNextWindowPos(V(0, 0));
    ImGui::SetNextWindowSize(sz);
    ImGui::SetNextWindowFocus();
    ImGui::Begin("##modal", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                          ImGuiWindowFlags_NoBackground);
    ImDrawList* wl = ImGui::GetWindowDrawList();
    wl->AddRectFilled(V(0, 0), sz, Rgba(1, 4, 8, 0.78f));
    wl->AddRectFilled(a, b, Rgba(6, 13, 21, 0.98f), S(8));
    Panel(wl, a, b, "PROJECT DELTA // INSTALL",
          g_modalDone ? (g_modalOk ? "COMPLETE" : "FAILED") : g_busyOp == "update" ? "UPDATING" : "INSTALLING",
          g_modalDone ? (g_modalOk ? kGreen : kRed) : kAmber);
    struct Step { const char* name; int from; };
    static const Step steps[] = {{"Copy the build kit", 0}, {"Extract your disc image", 10}, {"Check the game release", 28},
                                 {"Get the compiler (first install only)", 30}, {"Translate the Xbox code to C", 40},
                                 {"Compile the game", 55}, {"Link delta.exe", 95}};
    const int p = g_progress.load();
    float y = a.y + S(54);
    for (int i = 0; i < 7; i++) {
        const int next = i + 1 < 7 ? steps[i + 1].from : 100;
        const bool done = p >= next || (g_modalDone && g_modalOk), act = !done && p >= steps[i].from && !g_modalDone;
        const bool failed = g_modalDone && !g_modalOk && p >= steps[i].from && p < next;
        const ImU32 col = failed ? kRed : done ? kGreen : act ? Cyan() : kMuted;
        const char* tag = failed ? "FAIL" : done ? " OK " : act ? " .. " : "    ";
        char line[96];
        snprintf(line, sizeof line, "[%s] %s", tag, steps[i].name);
        if (act) wl->AddRectFilled(V(a.x + S(14), y - S(3)), V(b.x - S(14), y + S(19)), Cyan(0.08f), S(3));
        Text(wl, g_fMono, V(a.x + S(22), y), col, line);
        y += S(26);
    }
    y += S(8);
    wl->AddRectFilled(V(a.x + S(18), y), V(b.x - S(18), y + S(8)), Rgba(20, 32, 44), S(4));
    const float f = (g_modalDone && g_modalOk ? 100 : p) / 100.0f;
    if (f > 0) wl->AddRectFilled(V(a.x + S(18), y), V(a.x + S(18) + (w - S(36)) * f, y + S(8)), g_modalDone && !g_modalOk ? kRed : Accent(), S(4));
    y += S(20);
    std::string msg = g_modalDone ? (g_modalOk ? "Install complete. Press PLAY to start the game." : core::Utf8(core::g_error)) : g_status;
    ImGui::SetCursorScreenPos(V(a.x + S(18), y));
    ImGui::PushTextWrapPos(b.x - S(160));
    ImGui::PushFont(g_fMonoSm);
    ImGui::PushStyleColor(ImGuiCol_Text, g_modalDone && !g_modalOk ? Rgba(255, 170, 170) : kText2);
    ImGui::TextWrapped("%s", msg.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(V(b.x - S(150), b.y - S(50)));
    if (!g_modalDone) {
        if (HudButton("abort", "CANCEL", V(S(132), S(34)), BtnDanger)) { core::Cancel(); AddLog("Cancelled by the user.", kAmber); }
    } else if (g_modalOk) {
        ImGui::SetCursorScreenPos(V(b.x - S(290), b.y - S(50)));
        if (HudButton("mclose", "CLOSE", V(S(132), S(34)))) g_modal = false;
        ImGui::SetCursorScreenPos(V(b.x - S(150), b.y - S(50)));
        if (HudButton("mplay", "PLAY", V(S(132), S(34)), BtnAccent, true, true)) { g_modal = false; DoPlay(); }
    } else if (HudButton("mclose", "CLOSE", V(S(132), S(34)))) {
        g_modal = false;
    }
    ImGui::End();
}

void Frame()
{
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 sz = io.DisplaySize;
    g_overInteractive = false;
    ImGui::SetNextWindowPos(V(0, 0));
    ImGui::SetNextWindowSize(sz);
    ImGui::Begin("##root", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground |
                                        ImGuiWindowFlags_NoScrollWithMouse);
    if (g_modal) ImGui::BeginDisabled();
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    const double t = ImGui::GetTime();
    Background(bg, sz, t);
    const float m = S(16);
    Header(V(m, S(24)), V(sz.x - m, S(24) + S(70)));
    const float top = S(24) + S(70) + S(14), bottom = sz.y - S(18);
    const float lw = std::max(S(230), sz.x * 0.19f), rw = std::max(S(250), sz.x * 0.21f);
    LeftPanel(V(m, top), V(m + lw, bottom));
    const ImVec2 ca = V(m + lw + S(14), top), cb = V(sz.x - m - rw - S(14), bottom);
    switch (g_tab) {
    case TabDeploy: DeployTab(ca, cb); break;
    case TabDisplay: DisplayTab(ca, cb); break;
    case TabControls: ControlsTab(ca, cb); break;
    case TabMods: ModsTab(ca, cb); break;
    default: DiagTab(ca, cb); break;
    }
    RightRail(V(sz.x - m - rw, top), V(sz.x - m, bottom));
    if (g_modal) ImGui::EndDisabled();
    ImGui::End();
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    GrimeAndWiper(fg, sz, t);
    Vignette(fg, sz);
    Modal(sz);
    if (t < g_toastUntil && !g_toast.empty()) {
        const float tw = TextW(g_fUi, g_toast.c_str()) + S(32);
        const ImVec2 a = V(sz.x - m - tw, sz.y - S(70)), b = V(sz.x - m, sz.y - S(34));
        fg->AddRectFilled(a, b, Rgba(6, 14, 22, 0.96f), S(6));
        fg->AddRect(a, b, Accent(0.8f), S(6));
        fg->AddRectFilled(a, V(a.x + S(3), b.y), Accent(), S(2));
        Text(fg, g_fUi, V(a.x + S(16), a.y + (b.y - a.y - g_fUi->FontSize) * 0.5f), kText, g_toast.c_str());
    }
}

// ---- D3D11 / window ----
void CreateRtv()
{
    ID3D11Texture2D* bb = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&bb));
    if (bb) { g_dev->CreateRenderTargetView(bb, nullptr, &g_rtv); bb->Release(); }
}
ID3D11ShaderResourceView* LoadIconTexture()
{
    const int n = 128;
    HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, n, n, LR_DEFAULTCOLOR);
    if (!icon) return nullptr;
    ICONINFO info{};
    GetIconInfo(icon, &info);
    std::vector<uint32_t> px(size_t(n) * n);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), n, -n, 1, 32, BI_RGB};
    HDC dc = GetDC(nullptr);
    const bool ok = info.hbmColor && GetDIBits(dc, info.hbmColor, 0, n, px.data(), &bi, DIB_RGB_COLORS) == n;
    ReleaseDC(nullptr, dc);
    if (info.hbmColor) DeleteObject(info.hbmColor);
    if (info.hbmMask) DeleteObject(info.hbmMask);
    DestroyIcon(icon);
    if (!ok) return nullptr;
    for (uint32_t& p : px) p = (p & 0xFF00FF00u) | ((p >> 16) & 0xFF) | ((p & 0xFF) << 16);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = n;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{px.data(), UINT(n * 4), 0};
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&d, &init, &tex))) { g_dev->CreateShaderResourceView(tex, nullptr, &srv); tex->Release(); }
    return srv;
}
bool CreateDevice()
{
    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, want, 2, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, want, 2, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx)))
        return false;
    IDXGIDevice* xd;
    IDXGIAdapter* ad;
    IDXGIFactory2* fac;
    g_dev->QueryInterface(IID_PPV_ARGS(&xd));
    xd->GetAdapter(&ad);
    ad->GetParent(IID_PPV_ARGS(&fac));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const HRESULT hr = fac->CreateSwapChainForHwnd(g_dev, g_hwnd, &sd, nullptr, nullptr, &g_swap);
    fac->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
    fac->Release();
    ad->Release();
    xd->Release();
    if (FAILED(hr)) return false;
    CreateRtv();
    return true;
}
LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (ImGui_ImplWin32_WndProcHandler(h, m, wp, lp)) return 1;
    switch (m) {
    case WM_NCCALCSIZE:
        if (wp) {
            if (IsZoomed(h)) {
                auto* p = (NCCALCSIZE_PARAMS*)lp;
                MONITORINFO mi{sizeof mi};
                GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
                p->rgrc[0] = mi.rcWork;
            }
            return 0;
        }
        break;
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &pt);
        RECT rc;
        GetClientRect(h, &rc);
        const int b = int(6 * g_s);
        if (!IsZoomed(h)) {
            const bool l = pt.x < b, r = pt.x >= rc.right - b, t = pt.y < b, bo = pt.y >= rc.bottom - b;
            if (t && l) return HTTOPLEFT;
            if (t && r) return HTTOPRIGHT;
            if (bo && l) return HTBOTTOMLEFT;
            if (bo && r) return HTBOTTOMRIGHT;
            if (l) return HTLEFT;
            if (r) return HTRIGHT;
            if (t) return HTTOP;
            if (bo) return HTBOTTOM;
        }
        if (pt.y < g_captionBottom && !g_overInteractive) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize = {LONG(1100 * g_s), LONG(700 * g_s)};
        return 0;
    }
    case WM_SIZE:
        if (g_swap && wp != SIZE_MINIMIZED) {
            if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
            g_swap->ResizeBuffers(0, LOWORD(lp), HIWORD(lp), DXGI_FORMAT_UNKNOWN, 0);
            CreateRtv();
        }
        return 0;
    case WM_DPICHANGED: {
        g_s = HIWORD(wp) / 96.0f;
        g_rebuildFonts = true;
        const RECT* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_CLOSE: g_quit = true; return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}
bool SaveBackbuffer(const char* path)
{
    ID3D11Texture2D* bb = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&bb));
    if (!bb) return false;
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    g_dev->CreateTexture2D(&d, nullptr, &st);
    bool ok = false;
    if (st) {
        g_ctx->CopyResource(st, bb);
        D3D11_MAPPED_SUBRESOURCE mp;
        if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &mp))) {
            if (FILE* f = fopen(path, "wb")) {
                BITMAPFILEHEADER fh{};
                BITMAPINFOHEADER ih{sizeof ih};
                ih.biWidth = LONG(d.Width);
                ih.biHeight = -LONG(d.Height);
                ih.biPlanes = 1;
                ih.biBitCount = 32;
                fh.bfType = 0x4D42;
                fh.bfOffBits = sizeof fh + sizeof ih;
                fh.bfSize = fh.bfOffBits + d.Width * d.Height * 4;
                fwrite(&fh, sizeof fh, 1, f);
                fwrite(&ih, sizeof ih, 1, f);
                std::vector<uint8_t> row(d.Width * 4);
                for (UINT y = 0; y < d.Height; y++) {
                    const uint8_t* src = (const uint8_t*)mp.pData + y * mp.RowPitch;
                    for (UINT x = 0; x < d.Width; x++) {
                        row[x * 4] = src[x * 4 + 2]; row[x * 4 + 1] = src[x * 4 + 1]; row[x * 4 + 2] = src[x * 4]; row[x * 4 + 3] = 255;
                    }
                    fwrite(row.data(), 1, row.size(), f);
                }
                ok = fclose(f) == 0;
            }
            g_ctx->Unmap(st, 0);
        }
        st->Release();
    }
    bb->Release();
    return ok;
}

int Main(const std::wstring& updateDir, bool updatePlay, const std::wstring& isoArg, const std::wstring& dirArg)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    core::OnStatus = [](const std::string& s) { Post([s] { SetStatus(s, kAmber); }); };
    core::OnProgress = [](int p) { g_progress = p; };
    core::OnLog = [](const std::string& s) { Post([s] { AddLog(s, s.rfind("[FAIL]", 0) == 0 ? kRed : s.rfind("[ OK ]", 0) == 0 ? kGreen : kText2); }); };
    g_dir = core::FindInstall();
    snprintf(g_dirBuf, sizeof g_dirBuf, "%s", core::Utf8(dirArg.empty() ? (g_dir.empty() ? core::DefaultDir() : g_dir) : dirArg).c_str());
    if (!isoArg.empty()) snprintf(g_isoBuf, sizeof g_isoBuf, "%s", core::Utf8(isoArg).c_str());
    InitSettings();
    InitSounds();

    WNDCLASSEXW wc{sizeof wc};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(IDI_APP));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ProjectDeltaLauncher";
    RegisterClassExW(&wc);
    POINT cur;
    GetCursorPos(&cur);
    const HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    UINT dpiX = 96, dpiY = 96;
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (auto f = (Fn)(void*)GetProcAddress(shcore, "GetDpiForMonitor")) f(mon, 0, &dpiX, &dpiY);
    }
    g_s = dpiX / 96.0f;
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    const int w = std::min(int(1360 * g_s), int(mi.rcWork.right - mi.rcWork.left)), hgt = std::min(int(820 * g_s), int(mi.rcWork.bottom - mi.rcWork.top));
    g_hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"Project Delta",
                             WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CAPTION,
                             mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2, mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - hgt) / 2,
                             w, hgt, nullptr, nullptr, wc.hInstance, nullptr);
    const MARGINS shadow{1, 1, 1, 1};
    DwmExtendFrameIntoClientArea(g_hwnd, &shadow);
    SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (!CreateDevice()) { MessageBoxW(g_hwnd, L"Direct3D 11 is not available on this PC.", L"Project Delta", MB_ICONERROR); return 1; }
    g_iconSrv = LoadIconTexture();
    const char* shot = getenv("RC_LAUNCHER_SHOT");
    if (const char* sz = getenv("RC_LAUNCHER_SIZE")) {
        int sw = 0, sh = 0;
        if (sscanf(sz, "%dx%d", &sw, &sh) == 2) SetWindowPos(g_hwnd, nullptr, 0, 0, sw, sh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (const char* tb = getenv("RC_LAUNCHER_TAB")) g_tab = std::clamp(atoi(tb), 0, TabCount - 1);
    if (const char* md = getenv("RC_LAUNCHER_MODAL")) { g_modal = *md == '1'; g_busyOp = "install"; g_progress = 62; g_status = "Compiling the game"; }
    if (!shot) { ShowWindow(g_hwnd, SW_SHOWNORMAL); UpdateWindow(g_hwnd); }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);
    BuildFonts();
    ApplyStyle();

    AddLog("Project Delta launcher v" + core::Utf8(core::Version()) + ".", kGreen);
    AddLog("Target: Star Wars: Republic Commando, original Xbox (USA).", kText2);
    if (Installed()) {
        AddLog("Install: " + core::Utf8(g_dir), kText2);
        SetStatus("READY", kGreen);
    } else {
        AddLog("No install found. Pick your disc image on the Play page.", kAmber);
        SetStatus("NOT INSTALLED", kAmber);
    }
    if (!updateDir.empty()) {
        g_dir = updateDir;
        g_playAfter = updatePlay;
        StartInstall(true);
        g_releaseState = 1;
    } else if (!isoArg.empty()) {
        StartInstall(false);
        g_releaseState = 1;
    } else if (!shot && !core::g_portable) {
        StartReleaseCheck();
    } else {
        g_releaseState = 1;
    }

    MSG msg;
    while (!g_quit) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) g_quit = true;
        }
        if (g_quit) break;
        {
            std::vector<std::function<void()>> q;
            { std::lock_guard<std::mutex> l(g_qm); q.swap(g_queue); }
            for (auto& f : q) f();
        }
        if (IsIconic(g_hwnd) && !shot) { Sleep(50); continue; }
        if (shot && g_busy) Sleep(30);   // hidden test install: no need to render at full speed
        if (g_rebuildFonts) {
            g_rebuildFonts = false;
            ImGui_ImplDX11_InvalidateDeviceObjects();
            BuildFonts();
            ApplyStyle();
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        Frame();
        ImGui::Render();
        const float clear[4] = {4 / 255.0f, 8 / 255.0f, 13 / 255.0f, 1};
        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_ctx->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        static int frames;
        if (shot && ++frames >= 60 && !g_busy) { SaveBackbuffer(shot); g_quit = true; }   // a job (--iso test install) finishes first
        g_swap->Present(shot ? 0 : 1, 0);
    }
    if (g_busy) {   // a build in progress stops with the launcher (its job object)
        core::Cancel();
        for (int i = 0; i < 100 && g_busy; i++) Sleep(50);
    }
    if (g_iconSrv) g_iconSrv->Release();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    DestroyWindow(g_hwnd);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool update = false, uninstall = false, play = false;
    std::wstring dir, iso;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--update") update = true;
        else if (a == L"--uninstall") uninstall = true;
        else if (a == L"--play") play = true;
        else if (a == L"--dir" && i + 1 < argc) dir = argv[++i];
        else if (a == L"--iso" && i + 1 < argc) iso = argv[++i];
    }
    if (uninstall) {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        return core::Uninstall(dir.empty() ? core::FindInstall() : dir);
    }
    if (update) return Main(dir.empty() ? core::FindInstall() : dir, play, L"", L"");
    return Main(L"", false, iso, dir);
}
