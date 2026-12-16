// Project Delta setup + launcher: everything that is not the window (installer/ui.cpp draws that).
// Install model (README "Legal"): this program carries the build kit (payload.zip: our lifter, runtime source,
// embedded Python), never game code. Install = unpack the kit, then tools\rc_build.py extracts the player's own
// Republic Commando disc image, fetches the compiler (llvm-mingw) once and builds <install>\delta.exe on this PC.
// Workers run on a background thread and report through the callbacks below (the UI queues them for its thread).
#pragma once
#include <functional>
#include <string>

namespace core {

extern std::function<void(const std::string&)> OnStatus;   // a step ("Compiling the game")
extern std::function<void(int)> OnProgress;                 // 0..100
extern std::function<void(const std::string&)> OnLog;       // one line of the build output
extern std::wstring g_error;                                 // why the last worker failed

const wchar_t* Version();
std::string Utf8(const std::wstring& s);
std::wstring Wide(const std::string& s);
bool Exists(const std::wstring& p);
std::wstring ExeDir();

// Install layout: <dir>\delta.exe (built here), <dir>\launcher.exe (a copy of this program), <dir>\game\ (the disc),
// <dir>\settings.ini [settings] (RC_* keys the game reads at start: runtime/src/main.c load_settings), <dir>\out\hdd (saves).
bool IsInstalled(const std::wstring& dir);
std::wstring FindInstall();                  // this exe's folder when it is an install, else the registry record
std::wstring DefaultDir();                   // the record, else %LOCALAPPDATA%\Project Delta
std::wstring InstalledVersion(const std::wstring& dir);

std::string IniGet(const std::wstring& dir, const char* key);
void IniSet(const std::wstring& dir, const char* key, const std::string& v);   // "" removes the key (game default)

// Blocking (worker thread). update = rebuild from the installed game data (no disc image).
bool Install(const std::wstring& iso, const std::wstring& dir, bool desktop, bool startMenu, bool update);
void Cancel();                               // stops a running build (its process tree)
bool Verify(const std::wstring& dir);        // delta.exe there, game\default.xbe is the supported release
bool Play(const std::wstring& dir);          // starts delta.exe (does not wait)
int Uninstall(const std::wstring& dir);      // asks first; keeps out\ (saves)
// tools\texpack.py: the SWRC Reskin-Remaster pack (.7z or folder) -> <dir>\texturepacks\reskin (RC_HDTEX folder)
bool ImportPack(const std::wstring& dir, const std::wstring& src);
// tools\nvget.py: NVIDIA's DLSS and Reflex files from NVIDIA's GitHub -> <dir>\nvidia
bool GetNvidia(const std::wstring& dir);
bool HaveNvidia(const std::wstring& dir);

struct Release { bool ok = false, newer = false; std::string tag, url, notes; };
Release CheckRelease();                      // forge releases/latest
bool DownloadAndRunSetup(const Release& r, const std::wstring& dir);   // the new setup runs "--update --dir <dir>"

extern bool g_portable;                      // RecompLauncher data folder: no registry, shortcuts or self-update

} // namespace core
