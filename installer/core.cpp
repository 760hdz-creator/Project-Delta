// Project Delta setup + launcher core (see core.h). Adapted from Project Underground's installer/setup.cpp.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winhttp.h>
#include <cstdio>
#include <cstring>
#include <string>
#include "core.h"
#include "resource.h"

#ifndef RC_SETUP_VERSION
#define RC_SETUP_VERSION "0.0.0"
#endif
#define W2(x) L##x
#define W1(x) W2(x)

namespace core {

std::function<void(const std::string&)> OnStatus;
std::function<void(int)> OnProgress;
std::function<void(const std::string&)> OnLog;
std::wstring g_error;
bool g_portable;

static const wchar_t kVersion[] = W1(RC_SETUP_VERSION);
static const wchar_t kAppName[] = L"Project Delta";
static const wchar_t kRegKey[] = L"Software\\ProjectDelta";
static const wchar_t kUninstKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ProjectDelta";
static const wchar_t kShortcut[] = L"Project Delta.lnk";
// game/default.xbe of Star Wars: Republic Commando (Xbox, USA): what recomp/ was made from
static const char kXbeSha256[] = "559dd0fe39f11726c48f609d9231283b8b4c3a6a0b49309de2b16f994f35e8e4";

const wchar_t* Version() { return kVersion; }
static void Status(const std::string& s) { if (OnStatus) OnStatus(s); }
static void Progress(int p) { if (OnProgress) OnProgress(p); }
static void Log(const std::string& s) { if (OnLog) OnLog(s); }

std::string Utf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string r(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), r.data(), n, nullptr, nullptr);
    return r;
}
std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}
static std::wstring KnownDir(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) r = p;
    CoTaskMemFree(p);
    return r;
}
bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static void SetReg(const wchar_t* key, const wchar_t* name, const std::wstring& v) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), DWORD((v.size() + 1) * 2));
        RegCloseKey(k);
    }
}
static std::wstring GetReg(const wchar_t* name) {
    wchar_t buf[1024];
    DWORD n = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS) return buf;
    return L"";
}
static bool WriteResource(int id, const std::wstring& path) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
    if (!g) return false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0, n = SizeofResource(nullptr, r);
    bool ok = WriteFile(f, LockResource(g), n, &w, nullptr) && w == n;
    CloseHandle(f);
    return ok;
}
static void MakeShortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& workDir) {
    IShellLinkW* sl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return;
    sl->SetPath(target.c_str());
    sl->SetWorkingDirectory(workDir.c_str());
    sl->SetIconLocation(target.c_str(), 0);
    IPersistFile* pf = nullptr;
    if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) { pf->Save(lnk.c_str(), TRUE); pf->Release(); }
    sl->Release();
}

std::wstring ExeDir() {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring d = self;
    return d.substr(0, d.find_last_of(L'\\'));
}
bool IsInstalled(const std::wstring& dir) { return !dir.empty() && Exists(dir + L"\\delta.exe"); }
std::wstring FindInstall() {
    if (IsInstalled(ExeDir())) return ExeDir();
    std::wstring r = GetReg(L"InstallLocation");
    return IsInstalled(r) ? r : L"";
}
std::wstring DefaultDir() {
    std::wstring rec = GetReg(L"InstallLocation");
    if (!rec.empty()) return rec;
    return KnownDir(FOLDERID_LocalAppData) + L"\\Project Delta";
}
std::wstring InstalledVersion(const std::wstring& dir) {
    FILE* f = _wfopen((dir + L"\\VERSION").c_str(), L"rb");
    if (!f) return L"";
    char b[64] = {0};
    fread(b, 1, sizeof b - 1, f);
    fclose(f);
    std::string s = b;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return Wide(s);
}

std::string IniGet(const std::wstring& dir, const char* key) {
    wchar_t b[1024];
    GetPrivateProfileStringW(L"settings", Wide(key).c_str(), L"", b, 1024, (dir + L"\\settings.ini").c_str());
    return Utf8(b);
}
void IniSet(const std::wstring& dir, const char* key, const std::string& v) {
    CreateDirectoryW(dir.c_str(), nullptr);
    WritePrivateProfileStringW(L"settings", Wide(key).c_str(), v.empty() ? nullptr : Wide(v).c_str(),
                               (dir + L"\\settings.ini").c_str());
}

// Deletes a folder with everything in it, read-only ones too. Links are removed, never followed.
static bool DeleteTree(const std::wstring& path) {
    if (path.size() < 4) return false;   // never a drive root or an empty name
    DWORD at = GetFileAttributesW(path.c_str());
    if (at == INVALID_FILE_ATTRIBUTES) return true;
    if (at & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path.c_str(), at & ~FILE_ATTRIBUTE_READONLY);
    if (!(at & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileW(path.c_str());
    if (!(at & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) DeleteTree(path + L"\\" + fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    return RemoveDirectoryW(path.c_str());
}
// The game cannot be replaced while it runs. Waits up to 15 s (it may be closing for this update).
static bool GameClosed(const std::wstring& dir) {
    std::wstring exe = dir + L"\\delta.exe";
    for (int i = 0; i < 30; i++) {
        HANDLE h = CreateFileW(exe.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return true; }
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
        Sleep(500);
    }
    return false;
}
// Copies this exe to <dir>\launcher.exe. An open launcher cannot be overwritten, but it can be renamed.
static bool InstallLauncher(const std::wstring& dir) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring l = dir + L"\\launcher.exe";
    if (!_wcsicmp(self, l.c_str())) return true;
    std::wstring old = dir + L"\\launcher.old.exe";
    for (int i = 0; i < 30; i++) {
        DeleteFileW(old.c_str());
        if (CopyFileW(self, l.c_str(), FALSE)) return true;
        if (i >= 4) MoveFileExW(l.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
        Sleep(500);
    }
    return false;
}

// Runs cmd hidden in a job (Cancel kills the whole tree), feeding each output line to onLine. Exit code or -1.
static HANDLE g_job;
static volatile bool g_cancelled;
void Cancel() {
    g_cancelled = true;
    if (g_job) TerminateJobObject(g_job, 1);
}
template <class F> static int RunLines(std::wstring cmd, const std::wstring& cwd, F onLine) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;   // the launcher closing ends the build too
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        cwd.empty() ? nullptr : cwd.c_str(), &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        if (job) CloseHandle(job);
        return -1;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    g_job = job;
    ResumeThread(pi.hThread);
    CloseHandle(wr);
    std::string buf;
    char chunk[4096];
    DWORD n;
    while (ReadFile(rd, chunk, sizeof chunk, &n, nullptr) && n) {
        buf.append(chunk, n);
        size_t p;
        while ((p = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, p);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            onLine(line);
            buf.erase(0, p + 1);
        }
    }
    if (!buf.empty()) onLine(buf);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    g_job = nullptr;
    if (job) CloseHandle(job);
    return (int)code;
}

static bool Unpack(const std::wstring& dir) {
    Status("Copying the build kit");
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    std::wstring zip = dir + L"\\payload.zip";
    if (!WriteResource(IDR_PAYLOAD, zip)) return false;
    // files a newer version no longer has must not stay behind (the build compiles what it finds)
    for (auto p : {L"recomp", L"runtime", L"third_party", L"tools", L"python", L"licenses"}) DeleteTree(dir + L"\\" + p);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    int code = RunLines(L"\"" + std::wstring(sys) + L"\\tar.exe\" -xf \"" + zip + L"\" -C \"" + dir + L"\"", L"",
                        [](const std::string&) {});
    DeleteFileW(zip.c_str());
    WriteResource(IDR_SETUP_ICON, dir + L"\\delta.ico");
    return code == 0;
}

bool Install(const std::wstring& iso, const std::wstring& dir, bool desktop, bool startMenu, bool update) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct Co { ~Co() { CoUninitialize(); } } co;
    g_error.clear();
    g_cancelled = false;
    Progress(2);
    if (!GameClosed(dir)) { g_error = L"Project Delta is running. Close the game, then try again."; return false; }
    if (!Unpack(dir)) { g_error = L"Could not write the files to " + dir + L"."; return false; }
    Progress(8);
    // rc_build.py fetches its own compiler (llvm-mingw, into <dir>\toolchain) on the first install: no admin, no VS
    std::wstring cmd = L"\"" + dir + L"\\python\\python.exe\" -I \"" + dir + L"\\tools\\rc_build.py\" --root \"" + dir +
                       L"\" --version " + kVersion;
    if (!update) cmd += L" --iso \"" + iso + L"\"";
    // weights: extract 10-28, check 28-30, compiler 30-40, lift 40-55, compile 55-95, link 95-99
    int base = 8;
    CreateDirectoryW((dir + L"\\build").c_str(), nullptr);
    HANDLE log = CreateFileW((dir + L"\\build\\setup.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, 0, nullptr);
    std::wstring err;
    int code = RunLines(cmd, dir, [&](const std::string& l) {
        DWORD w;
        if (log != INVALID_HANDLE_VALUE) { WriteFile(log, l.data(), (DWORD)l.size(), &w, nullptr); WriteFile(log, "\r\n", 2, &w, nullptr); }
        if (!l.compare(0, 3, "## ")) {
            std::string s = l.substr(3);
            Status(s);
            Log(s);
            if (s.rfind("Extracting", 0) == 0) base = 10;
            else if (s.rfind("Checking", 0) == 0) base = 28;
            else if (s.rfind("Getting", 0) == 0) base = 30;
            else if (s.rfind("Translating", 0) == 0) base = 40;
            else if (s.rfind("Compiling", 0) == 0) base = 55;
            else if (s.rfind("Linking", 0) == 0) base = 95;
            else if (s.rfind("Done", 0) == 0) base = 99;
            Progress(base);
        } else if (!l.compare(0, 7, "ERROR: ")) {
            err = Wide(l.substr(7));
            Log(l);
        } else if (base == 55 && !l.compare(0, 9, "compiled ")) {   // the runtime's own "compiled" lines come after Linking
            int a = 0, b = 0;
            size_t p = l.rfind('(');
            if (p != std::string::npos && sscanf(l.c_str() + p, "(%d/%d)", &a, &b) == 2 && b) Progress(55 + 40 * a / b);
        }
    });
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (g_cancelled) { g_error = L"Cancelled."; return false; }
    if (code != 0 || !Exists(dir + L"\\delta.exe")) {
        g_error = (err.empty() ? L"The build failed." : err) + L"\n\nLog: " + dir + L"\\build\\setup.log";
        return false;
    }
    if (g_portable) { Progress(100); return true; }
    if (!InstallLauncher(dir)) { g_error = L"Could not write " + dir + L"\\launcher.exe (is the launcher still open?)."; return false; }
    std::wstring un = dir + L"\\launcher.exe";
    std::wstring desk = KnownDir(FOLDERID_Desktop) + L"\\" + kShortcut, sm = KnownDir(FOLDERID_Programs) + L"\\" + kShortcut;
    if (desktop || Exists(desk)) MakeShortcut(desk, un, dir);
    if (startMenu || Exists(sm)) MakeShortcut(sm, un, dir);
    SetReg(kRegKey, L"InstallLocation", dir);
    SetReg(kRegKey, L"Version", kVersion);
    SetReg(kUninstKey, L"DisplayName", kAppName);
    SetReg(kUninstKey, L"DisplayVersion", kVersion);
    SetReg(kUninstKey, L"Publisher", L"8gram Labs");
    SetReg(kUninstKey, L"DisplayIcon", dir + L"\\delta.ico");
    SetReg(kUninstKey, L"InstallLocation", dir);
    SetReg(kUninstKey, L"UninstallString", L"\"" + un + L"\" --uninstall --dir \"" + dir + L"\"");
    Status("Done");
    Progress(100);
    return true;
}

static std::string Sha256File(const std::wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return "";
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        static unsigned char buf[1 << 20];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) BCryptHashData(h, buf, (ULONG)n, 0);
        unsigned char d[32];
        if (BCryptFinishHash(h, d, 32, 0) == 0)
            for (unsigned char c : d) { char x[3]; snprintf(x, 3, "%02x", c); hex += x; }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    fclose(f);
    return hex;
}

bool Verify(const std::wstring& dir) {
    g_error.clear();
    bool ok = true;
    auto check = [&](bool good, const std::string& what) {
        Log(std::string(good ? "[ OK ] " : "[FAIL] ") + what);
        ok = ok && good;
    };
    Status("Checking the install");
    check(Exists(dir + L"\\delta.exe"), "delta.exe (the game, built on this PC)");
    check(Exists(dir + L"\\launcher.exe") || g_portable, "launcher.exe");
    Progress(20);
    std::wstring xbe = dir + L"\\game\\default.xbe";
    if (!Exists(xbe)) xbe = dir + L"\\game\\Default.xbe";
    std::string sha = Sha256File(xbe);
    check(sha == kXbeSha256, "game\\default.xbe is Star Wars: Republic Commando (Xbox, USA)");
    Progress(60);
    for (auto d : {L"Maps", L"LinearMaps", L"Textures", L"Sounds", L"System", L"StaticMeshes", L"Animations", L"Movies"}) {
        std::wstring p = dir + L"\\game\\" + d;
        if (!wcscmp(d, L"Maps") && !Exists(p)) continue;   // the Xbox release keeps its levels in LinearMaps
        check(Exists(p), "game\\" + Utf8(d));
    }
    Progress(100);
    if (!ok) g_error = L"Some files are missing or changed. Run UPDATE / REBUILD, or install again from your disc image.";
    Status(ok ? "Install verified" : "Install check failed");
    return ok;
}

// Runs a kit tool (tools/<script> <args>) with the kit's Python: "## " lines are the status, "progress N" the bar,
// "ERROR: " the failure; everything goes to build\<log>. Success: <out>\index.txt exists.
static bool RunPackTool(const std::wstring& dir, const std::wstring& script, const std::wstring& args, const std::wstring& out,
                        const std::wstring& logName, const wchar_t* failed) {
    g_error.clear();
    g_cancelled = false;
    Progress(1);
    const std::wstring logPath = dir + L"\\build\\" + logName;
    std::wstring cmd = L"\"" + dir + L"\\python\\python.exe\" -I \"" + dir + L"\\tools\\" + script + L"\" " + args + L" --out \"" +
                       out + L"\"";
    CreateDirectoryW((dir + L"\\build").c_str(), nullptr);
    HANDLE log = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    std::wstring err;
    int code = RunLines(cmd, dir, [&](const std::string& l) {
        DWORD w;
        if (log != INVALID_HANDLE_VALUE) { WriteFile(log, l.data(), (DWORD)l.size(), &w, nullptr); WriteFile(log, "\r\n", 2, &w, nullptr); }
        int pct = 0;
        if (!l.compare(0, 3, "## ")) { Status(l.substr(3)); Log(l.substr(3)); }
        else if (!l.compare(0, 7, "ERROR: ")) { err = Wide(l.substr(7)); Log(l); }
        else if (sscanf(l.c_str(), "progress %d", &pct) == 1) Progress(pct);
    });
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (g_cancelled) { g_error = L"Cancelled."; return false; }
    if (code != 0 || !Exists(out + L"\\index.txt")) {
        g_error = (err.empty() ? std::wstring(failed) : err) + L" Log: " + logPath;
        return false;
    }
    Progress(100);
    return true;
}

bool ImportPack(const std::wstring& dir, const std::wstring& src) {
    return RunPackTool(dir, L"texpack.py", L"--src \"" + src + L"\"", dir + L"\\texturepacks\\reskin", L"texpack.log",
                       L"The import failed.");
}

bool GetNvidia(const std::wstring& dir) {
    return RunPackTool(dir, L"nvget.py", L"", dir + L"\\nvidia", L"nvget.log", L"NVIDIA's files could not be downloaded.");
}
bool HaveNvidia(const std::wstring& dir) {
    for (auto f : {L"sl.interposer.dll", L"nvngx_dlss.dll", L"sl.reflex.dll", L"sl.dlss_g.dll", L"index.txt"})
        if (!Exists(dir + L"\\nvidia\\" + f)) return false;
    return true;
}

bool Play(const std::wstring& dir) {
    SetEnvironmentVariableW(L"RC_NOUPDATE", L"1");   // the launcher already checked
    wchar_t mode[32] = L"";
    if (GetEnvironmentVariableW(L"RECOMPLAUNCHER_MODE", mode, 32) && !wcscmp(mode, L"bigpicture"))
        SetEnvironmentVariableW(L"RC_FULLSCREEN", L"1");
    std::wstring exe = dir + L"\\delta.exe", cmd = L"\"" + exe + L"\"";
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

int Uninstall(const std::wstring& dir) {
    if (dir.empty() || !(Exists(dir + L"\\delta.ico") || Exists(dir + L"\\delta.exe"))) {
        MessageBoxW(nullptr, L"Project Delta is not installed.", kAppName, MB_OK);
        return 1;
    }
    if (MessageBoxW(nullptr, (L"Remove Project Delta from " + dir + L"?\n\nYour saves (out\\hdd) are kept.").c_str(), kAppName,
                    MB_YESNO | MB_ICONQUESTION) != IDYES)
        return 1;
    wchar_t a[MAX_PATH] = L"", b[MAX_PATH] = L"";
    std::wstring reg = GetReg(L"InstallLocation");
    bool registered = reg.empty() || (GetFullPathNameW(reg.c_str(), MAX_PATH, a, nullptr) &&
                                      GetFullPathNameW(dir.c_str(), MAX_PATH, b, nullptr) && !_wcsicmp(a, b));
    if (registered) {
        DeleteFileW((KnownDir(FOLDERID_Desktop) + L"\\" + kShortcut).c_str());
        DeleteFileW((KnownDir(FOLDERID_Programs) + L"\\" + kShortcut).c_str());
    }
    // never out\ (saves, logs)
    for (auto p : {L"python", L"tools", L"recomp", L"runtime", L"third_party", L"licenses", L"build", L"game", L"toolchain", L"installer", L"sdl3", L"fsr3", L"nvidia"})
        DeleteTree(dir + L"\\" + p);
    for (auto f : {L"delta.exe", L"delta.ico", L"VERSION", L"settings.ini", L"launcher.old.exe", L"SDL3.dll", L"gamecontrollerdb.txt",
                   L"amd_fidelityfx_vk.dll"}) DeleteFileW((dir + L"\\" + f).c_str());
    if (registered) {
        RegDeleteTreeW(HKEY_CURRENT_USER, kRegKey);
        RegDeleteTreeW(HKEY_CURRENT_USER, kUninstKey);
    }
    MessageBoxW(nullptr, L"Project Delta was removed. Your saves are kept in the install folder's out\\hdd.", kAppName, MB_OK);
    std::wstring cmd = L"cmd /c ping -n 3 127.0.0.1 >nul & del \"" + dir + L"\\launcher.exe\" & rmdir \"" + dir + L"\"";
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
    return 0;
}

// ---- updates (forge releases, as in runtime/src/updater.c) ----
static bool g_allowHttp;   // RC_UPDATE_API test override only; releases are always fetched over https
static bool HttpGet(const std::wstring& url, std::string* out, const wchar_t* to, DWORD* status = nullptr) {
    URL_COMPONENTS uc = {sizeof uc};
    wchar_t host[256], path[2048];
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    if (!secure && !g_allowHttp) return false;
    HINTERNET s = WinHttpOpen((L"ProjectDelta/" + std::wstring(kVersion)).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              nullptr, nullptr, 0);
    if (!s) return false;
    WinHttpSetTimeouts(s, 10000, 10000, 15000, 60000);
    HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, nullptr, nullptr, secure ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = r && WinHttpSendRequest(r, L"Accept: application/json\r\n", (DWORD)-1, nullptr, 0, 0, 0) &&
              WinHttpReceiveResponse(r, nullptr);
    DWORD code = 0, cl = sizeof code;
    if (ok) WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &cl, nullptr);
    if (status) *status = code;
    ok = ok && code == 200;
    FILE* f = nullptr;
    if (ok && to) ok = (f = _wfopen(to, L"wb")) != nullptr;
    char chunk[65536];
    DWORD got = 0, want = 0, wl = sizeof want;
    bool sized = ok && WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &want, &wl, nullptr);
    unsigned long long total = 0;
    while (ok) {
        if (!WinHttpReadData(r, chunk, sizeof chunk, &got)) { ok = false; break; }
        if (!got) break;
        total += got;
        if (f) ok = fwrite(chunk, 1, got, f) == got;
        else if (out) out->append(chunk, got);
    }
    if (f && fclose(f)) ok = false;
    if (sized && total != want) ok = false;
    if (to && !ok) DeleteFileW(to);   // never run half a download
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return ok;
}
static bool JsonStr(const std::string& j, const char* key, size_t& pos, std::string& v) {
    size_t p = j.find(std::string("\"") + key + "\"", pos);
    if (p == std::string::npos) return false;
    p = j.find('"', p + strlen(key) + 2);
    if (p == std::string::npos) return false;
    v.clear();
    for (p++; p < j.size() && j[p] != '"'; p++) {
        char ch = j[p];
        if (ch == '\\' && p + 1 < j.size()) { p++; ch = j[p] == 'n' ? '\n' : j[p]; }
        v += ch;
    }
    pos = p;
    return true;
}
static unsigned long long VerNum(const char* v) {
    unsigned a = 0, b = 0, c = 0;
    if (*v == 'v' || *v == 'V') v++;
    sscanf(v, "%u.%u.%u", &a, &b, &c);
    return ((unsigned long long)a << 40) | ((unsigned long long)b << 20) | c;
}
Release CheckRelease() {
    Release r;
    const char *repo = getenv("RC_UPDATE_REPO"), *asset = getenv("RC_UPDATE_ASSET");   // testing overrides
    if (!asset) asset = "ProjectDelta-Setup";
    std::wstring api = L"https://git.8gramlabs.com/api/v1/repos/" + (repo ? Wide(repo) : std::wstring(L"8gramlabs/Project-Delta")) +
                       L"/releases/latest";
    if (const char* t = getenv("RC_UPDATE_API")) { api = Wide(t); g_allowHttp = true; }
    std::string body, name;
    DWORD status = 0;
    if (HttpGet(api, &body, nullptr, &status)) {
        size_t pos = 0;
        JsonStr(body, "tag_name", pos, r.tag);
        if (!r.tag.empty() && (r.tag[0] == 'v' || r.tag[0] == 'V')) r.tag.erase(0, 1);
        pos = 0;
        JsonStr(body, "body", pos, r.notes);
        pos = 0;
        while (JsonStr(body, "name", pos, name))
            if (!name.compare(0, strlen(asset), asset) && name.find(".exe") != std::string::npos) {
                JsonStr(body, "browser_download_url", pos, r.url);
                break;
            }
        r.ok = true;
        r.newer = !r.tag.empty() && !r.url.empty() && VerNum(r.tag.c_str()) > VerNum(RC_SETUP_VERSION);
    } else if (status == 404) {
        r.ok = true;   // no release published yet
    }
    return r;
}
bool DownloadAndRunSetup(const Release& r, const std::wstring& dir) {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring setup = std::wstring(tmp) + L"ProjectDelta-Setup-" + Wide(r.tag) + L".exe";
    Status("Downloading v" + r.tag);
    if (!HttpGet(Wide(r.url), nullptr, setup.c_str())) { g_error = L"The download failed."; return false; }
    std::wstring cmd = L"\"" + setup + L"\" --update --dir \"" + dir + L"\"";
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(setup.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        g_error = L"Could not start the new setup.";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

} // namespace core
