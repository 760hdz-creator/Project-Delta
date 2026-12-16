"""Stage the installer payload: dist/payload.zip (the build kit the Windows setup embeds and unpacks).

usage: python -I tools/package.py
Holds only our build kit (files from SHIP that git tracks or would track: `git ls-files --cached --others
--exclude-standard`, so ignored files never get in) + third party: the embedded CPython (python.org), the capstone
Python package (BSD, from this PC's site-packages, same version the dev lift uses), the vendored Vulkan-Headers +
volk, SDL3.dll + SDL_GameControllerDB (controllers, runtime/src/pad_sdl.c) and AMD's signed FSR 3 library. No game code or data: the player's PC
lifts and builds the game from their own disc (tools/rc_build.py). Aborts if anything matching FORBIDDEN is staged.
"""
import fnmatch
import hashlib
import shutil
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path

import capstone

ROOT = Path(__file__).resolve().parent.parent
PY_VER = "3.15.0"
PY_URL = f"https://www.python.org/ftp/python/{PY_VER}/python-{PY_VER}-embed-amd64.zip"
SDL_VER = "3.4.18"
SDL_URL = f"https://github.com/libsdl-org/SDL/releases/download/release-{SDL_VER}/SDL3-{SDL_VER}-win32-x64.zip"
GCDB_REV = "4e87e3c6c2574f49e1cdf8526b6f829b61e5ccb3"   # SDL_GameControllerDB, pinned (as in the sibling recomps)
GCDB_URL = f"https://raw.githubusercontent.com/mdqinc/SDL_GameControllerDB/{GCDB_REV}/"
FSR_URL = "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/raw/v1.1.4/PrebuiltSignedDLL/amd_fidelityfx_vk.dll"   # signed by AMD, MIT
FSR_SHA = "a1624cc4238fef046f30c4d80ce3f47be63fc5f5373f49e3ee9edb9960f54c78"
CAPSTONE_VER = "5.0.7"   # the dev lift's version: a different decoder could change the lifted code
SHIP = ["VERSION", "recomp/lift.py", "recomp/hle.txt", "recomp/hooks.txt", "recomp/seeds_extra.txt",
        "recomp/include/*", "runtime/src/*", "runtime/delta.rc", "runtime/res/app.ico", "third_party/vulkan/*",
        "tools/rc_build.py", "tools/texpack.py", "tools/nvget.py", "tools/build.py", "tools/bootstrap.py", "tools/extract_xiso.py", "tools/xbedis.py"]
SKIP = ["runtime/src/linux/*"]   # Windows kit only
FORBIDDEN = ["*.xbe", "*.iso", "*.rar", "*.bik", "*.xbx", "*.pdb", "game/*", "assets/*", "extracted/*", "out/*",
             "*/lifted/*", "lifted/*", "toolchain/*", "build/*", "*.o", "*.exe.new"]
SIBLING_CACHE = Path(r"G:\Project Gauntlet\dist\_cache")   # same pinned downloads, saves fetching them again


def cached(url, name):
    dst = ROOT / "dist" / "_cache" / name
    if not dst.exists():
        dst.parent.mkdir(parents=True, exist_ok=True)
        if (SIBLING_CACHE / name).exists():
            shutil.copy2(SIBLING_CACHE / name, dst)
        else:
            print("downloading " + url)
            urllib.request.urlretrieve(url, dst)
    return dst


def main():
    if capstone.__version__ != CAPSTONE_VER:
        sys.exit(f"capstone {capstone.__version__} installed, the kit pins {CAPSTONE_VER}")
    out = ROOT / "dist" / "payload"   # staging folder, rebuilt each run
    if out.exists():
        assert out.parent == ROOT / "dist" and out.name == "payload", out
        print(f"removing old staging folder {out}")
        shutil.rmtree(out)
    listed = subprocess.run(["git", "ls-files", "--cached", "--others", "--exclude-standard"], cwd=ROOT,
                            capture_output=True, text=True, check=True).stdout.splitlines()
    files = [f for f in listed if any(fnmatch.fnmatch(f, p) for p in SHIP)
             and not any(fnmatch.fnmatch(f, p) for p in SKIP) and (ROOT / f).is_file()]
    for f in files:
        (out / f).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / f, out / f)
    for need in ("VERSION", "tools/rc_build.py", "runtime/res/app.ico", "recomp/lift.py"):
        if need not in files:
            sys.exit(f"{need} is not in the kit")
    with zipfile.ZipFile(cached(PY_URL, Path(PY_URL).name)) as z:
        z.extractall(out / "python")
    cs = Path(capstone.__file__).parent
    shutil.copytree(cs, out / "python" / "capstone", ignore=shutil.ignore_patterns("__pycache__", "include", "*.a"))
    lic_dir = out / "licenses"
    lic_dir.mkdir(exist_ok=True)
    for lic in list(cs.parent.glob("capstone-*.dist-info/LICENSE*")) + list(cs.parent.glob("capstone-*.dist-info/licenses/*")):
        shutil.copy2(lic, lic_dir / ("capstone_" + lic.name))
    shutil.copy2(out / "python" / "LICENSE.txt", lic_dir / "python_LICENSE.txt")
    for lic in ("LICENSE-Vulkan-Headers.md", "LICENSE-volk.md"):
        shutil.copy2(ROOT / "third_party" / "vulkan" / lic, lic_dir / lic)
    # SDL3.dll (official release, zlib) + SDL_GameControllerDB (zlib): rc_build.py copies both next to delta.exe
    (out / "sdl3").mkdir()
    with zipfile.ZipFile(cached(SDL_URL, Path(SDL_URL).name)) as z:
        (out / "sdl3" / "SDL3.dll").write_bytes(z.read("SDL3.dll"))
        lic = [n for n in z.namelist() if n.upper().startswith("LICENSE")]
        if lic:
            (lic_dir / "SDL3_LICENSE.txt").write_bytes(z.read(lic[0]))
    shutil.copy2(cached(GCDB_URL + "gamecontrollerdb.txt", f"gcdb-{GCDB_REV}-gamecontrollerdb.txt"),
                 out / "sdl3" / "gamecontrollerdb.txt")
    shutil.copy2(cached(GCDB_URL + "LICENSE", f"gcdb-{GCDB_REV}-LICENSE"), lic_dir / "SDL_GameControllerDB_LICENSE.txt")
    # AMD FSR 3 (upscaling and frame generation, runtime/src/fx_up.h, fx_fg.h): rc_build.py copies it next to delta.exe
    fsr = cached(FSR_URL, "amd_fidelityfx_vk-1.1.4.dll")
    if hashlib.sha256(fsr.read_bytes()).hexdigest() != FSR_SHA:
        sys.exit(f"{fsr} is not the expected file")
    (out / "fsr3").mkdir()
    shutil.copy2(fsr, out / "fsr3" / "amd_fidelityfx_vk.dll")
    shutil.copy2(ROOT / "runtime" / "src" / "ffx" / "LICENSE.txt", lic_dir / "FidelityFX_LICENSE.txt")
    shutil.copy2(ROOT / "runtime" / "src" / "nis_LICENSE.txt", lic_dir / "NVIDIA_ImageScaling_LICENSE.txt")
    # The Streamline headers (MIT). NVIDIA's files themselves are not packaged: tools/nvget.py fetches them from NVIDIA on
    # the player's PC.
    shutil.copy2(ROOT / "runtime" / "src" / "sl" / "LICENSE.txt", lic_dir / "NVIDIA_Streamline_LICENSE.txt")
    # xxHash (BSD-2-Clause): the license is the header comment of runtime/src/xxhash.h
    head = (ROOT / "runtime" / "src" / "xxhash.h").read_text(encoding="utf-8", errors="replace").split("*/")[0] + "*/\n"
    (lic_dir / "xxhash_LICENSE.txt").write_text(head, encoding="utf-8")
    bad = [p for p in out.rglob("*") if p.is_file() and
           any(fnmatch.fnmatch(p.relative_to(out).as_posix().lower(), f.lower()) for f in FORBIDDEN)]
    if bad:
        sys.exit("FORBIDDEN files staged: " + ", ".join(map(str, bad[:10])))
    zpath = ROOT / "dist" / "payload.zip"
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for p in sorted(out.rglob("*")):
            if p.is_file():
                z.write(p, p.relative_to(out).as_posix())
    print(f"staged {len(files)} kit files + python {PY_VER} + capstone {capstone.__version__} + SDL3 {SDL_VER} -> "
          f"{zpath} ({zpath.stat().st_size / 2**20:.1f} MB)")


if __name__ == "__main__":
    main()
