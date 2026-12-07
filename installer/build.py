"""Build dist/ProjectDelta-Setup-<VERSION>.exe (setup + launcher in one program) with llvm-mingw (no Visual Studio).

1. python -I tools/package.py -> dist/payload.zip (the build kit; never game code or data)
2. windres setup.rc -> setup.res (icon, payload, manifest)
3. clang++ ui.cpp core.cpp + Dear ImGui (third_party/imgui, D3D11 + Win32 backends), static, GUI subsystem

usage: python -I installer/build.py [--skip-package] [--no-payload] [--toolchain <llvm-mingw dir>]
  --no-payload: an empty payload (fast UI builds for screenshots; such a setup cannot install)
"""
import argparse
import glob
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
IMGUI = os.path.join(ROOT, "third_party", "imgui")
LIBS = ["d3d11", "dxgi", "d3dcompiler_47", "dwmapi", "user32", "gdi32", "comdlg32", "shell32", "ole32", "uuid", "winhttp",
        "advapi32", "winmm", "bcrypt", "imm32", "shcore"]


def run(cmd, cwd):
    print("+ " + " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=cwd, check=True)


def find_toolchain(arg):
    if arg:
        return arg
    hits = sorted(glob.glob(os.path.join(ROOT, "toolchain", "llvm-mingw-*-ucrt-x86_64")))
    if not hits:
        sys.exit("llvm-mingw not found under toolchain/ (pass --toolchain)")
    return hits[-1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-package", action="store_true", help="reuse dist/payload.zip")
    ap.add_argument("--no-payload", action="store_true", help="empty payload (UI test builds)")
    ap.add_argument("--toolchain")
    ap.add_argument("--out", help="exe path (default dist/ProjectDelta-Setup-<VERSION>.exe)")
    a = ap.parse_args()
    bin_dir = os.path.join(find_toolchain(a.toolchain), "bin")
    with open(os.path.join(ROOT, "VERSION")) as f:
        ver = f.read().strip()
    dist = os.path.join(ROOT, "dist")
    os.makedirs(dist, exist_ok=True)
    payload = os.path.join(dist, "payload.zip")
    if a.no_payload:
        if not os.path.exists(payload):
            open(payload, "wb").close()
    elif not a.skip_package:
        run([sys.executable, "-I", os.path.join(ROOT, "tools", "package.py")], ROOT)
    if not os.path.exists(payload):
        sys.exit("dist/payload.zip is missing")
    res = os.path.join(HERE, "setup.res")
    run([os.path.join(bin_dir, "x86_64-w64-mingw32-windres.exe"), "-O", "coff", "-i", "setup.rc", "-o", res], HERE)
    exe = a.out or os.path.join(dist, f"ProjectDelta-Setup-{ver}.exe")
    srcs = ["ui.cpp", "core.cpp"] + [os.path.join(IMGUI, f) for f in ("imgui.cpp", "imgui_draw.cpp", "imgui_tables.cpp",
                                                                       "imgui_widgets.cpp")]
    srcs += [os.path.join(IMGUI, "backends", f) for f in ("imgui_impl_dx11.cpp", "imgui_impl_win32.cpp")]
    try:
        run([os.path.join(bin_dir, "x86_64-w64-mingw32-clang++.exe"), "-O2", "-std=c++20", "-static", "-municode", "-mwindows",
             "-DUNICODE", "-D_UNICODE", f'-DRC_SETUP_VERSION="{ver}"', "-I", IMGUI, "-Wall", "-Wno-missing-braces"] + srcs +
            [res, "-o", exe, "-s"] + ["-l" + lib for lib in LIBS], HERE)
    finally:
        os.remove(res)
    print("built " + exe)


if __name__ == "__main__":
    main()
