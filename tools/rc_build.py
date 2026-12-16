"""Build Project Delta on this PC from the player's own disc image (what the Windows installer runs).

usage: python -I tools/rc_build.py --root <install dir> [--iso <image.iso>] [--version V] [--jobs N]
  1. --iso: extract the XDVDFS image into <root>/game (without --iso, update mode keeps <root>/game)
  2. check game/default.xbe is the supported USA release (SHA-256)
  3. llvm-mingw (pinned, SHA-256 checked, from its GitHub release) -> <root>/toolchain (once, ~190 MB download);
     an RC_TOOLCHAIN_DIR already set in the environment wins (a folder that already holds the pinned llvm-mingw)
  4. recomp/lift.py with the committed seeds -> <root>/build/lifted/*.c
  5. compile + link with tools/build.py's flags (one copy of them) -> <root>/delta.exe (no console window),
     stamped -DRC_VERSION (runtime/src/updater.c); SDL3.dll + gamecontrollerdb.txt next to it
--version defaults to the kit's VERSION file.
Progress lines start with "## ", a failure with "ERROR: " (the installer shows both). Logs go to stdout.
Nothing from the disc leaves the player's PC. No Visual Studio, no Windows SDK, no admin rights.
"""
import argparse
import hashlib
import os
import shutil
import stat
import subprocess
import sys
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
KIT = os.path.dirname(HERE)  # the build kit: recomp/, runtime/, third_party/, tools/
XBE_SHA256 = "559dd0fe39f11726c48f609d9231283b8b4c3a6a0b49309de2b16f994f35e8e4"
GAME = "Star Wars: Republic Commando for the original Xbox, USA"
WRONG = f"This is another game or version. Project Delta needs {GAME}."
ROOT = None   # the install folder: rmtree never leaves it


def step(msg):
    print("## " + msg, flush=True)


def fail(msg):
    print("ERROR: " + msg, flush=True)
    sys.exit(1)


def retry(what, f):
    """f(), tried for 20 s: OneDrive, virus scanners and indexers hold files for a moment."""
    for i in range(40):
        try:
            return f()
        except PermissionError as e:
            if i == 39:
                fail(f"{what}: {e.strerror or e}: {e.filename}")
            time.sleep(0.5)


def rmtree(path):
    """Delete a folder inside the install folder. OneDrive marks its folders read-only, and Windows does not remove a
    read-only folder."""
    path = os.path.abspath(path)
    if not ROOT or os.path.commonpath([path, ROOT]) != ROOT or path == ROOT:
        fail(f"refusing to delete {path}: not inside {ROOT}")
    if not os.path.isdir(path):
        return
    print("deleting " + path, flush=True)

    def once():
        if not os.path.isdir(path):
            return
        for d, dirs, files in os.walk(path):
            for p in [d] + [os.path.join(d, f) for f in files]:
                if not os.path.islink(p) and not os.stat(p).st_mode & stat.S_IWRITE:
                    os.chmod(p, os.stat(p).st_mode | stat.S_IWRITE)
        shutil.rmtree(path)
    retry("Could not delete an old folder (close programs that use it and try again)", once)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return p.returncode, p.stdout


def main():
    global ROOT
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--iso")
    ap.add_argument("--version")
    ap.add_argument("--jobs", type=int, default=0)
    a = ap.parse_args()
    if not a.version:
        with open(os.path.join(KIT, "VERSION")) as f:
            a.version = f.read().strip()
    ROOT = root = os.path.abspath(a.root)
    game, bdir = os.path.join(root, "game"), os.path.join(root, "build")
    jobs = a.jobs or max(1, min(os.cpu_count() or 2, 16))
    os.makedirs(root, exist_ok=True)
    ready = os.path.join(bdir, "version.txt")   # written once the build has finished
    if os.path.exists(ready):
        os.remove(ready)
    t0 = time.time()

    if a.iso:
        step("Extracting the disc image")
        rmtree(game)
        code, out = run([sys.executable, "-I", os.path.join(HERE, "extract_xiso.py"), a.iso, game])
        print(out[-2000:], flush=True)
        if code:
            fail(f"Could not read the disc image. Use an Xbox (XISO or redump) image of {GAME}.")
    xbe = os.path.join(game, "default.xbe")
    if not os.path.exists(xbe):
        fail("game\\default.xbe is missing: run a full install with your disc image.")
    step("Checking default.xbe")
    if sha256(xbe) != XBE_SHA256:
        fail(WRONG)

    # bootstrap.py / build.py read the toolchain location when they are imported
    os.environ.setdefault("RC_TOOLCHAIN_DIR", os.path.join(root, "toolchain"))
    print("toolchain: " + os.environ["RC_TOOLCHAIN_DIR"], flush=True)
    sys.path.insert(0, HERE)
    import bootstrap  # noqa: E402
    step("Getting the compiler (llvm-mingw, first install only: ~190 MB)")
    bootstrap.main()
    import build  # noqa: E402

    os.makedirs(bdir, exist_ok=True)
    lifted = os.path.join(bdir, "lifted")
    step("Translating the game code (about a minute)")
    rmtree(lifted)
    build.lift_only(xbe, lifted)

    build.LIFTED = lifted
    build.RT_OBJ = os.path.join(bdir, "rt")
    rmtree(build.RT_OBJ)   # never reuse objects of an earlier version: build.py compares file dates only
    step(f"Compiling with {jobs} jobs (1 to 3 minutes)")
    build.build_lifted(jobs)
    step("Linking delta.exe")
    exe = os.path.join(root, "delta.exe")
    build.build_runtime(jobs, exe=exe + ".new", defines=[f'-DRC_VERSION="{a.version}"'], gui=True)
    retry("Could not replace delta.exe. Close the game and try again", lambda: os.replace(exe + ".new", exe))
    # SDL3.dll + gamecontrollerdb.txt: every controller SDL knows (runtime/src/pad_sdl.c; without them, XInput only)
    for f in ("SDL3.dll", "gamecontrollerdb.txt"):
        src = os.path.join(KIT, "sdl3", f)
        if os.path.exists(src):
            retry("Could not replace " + f, lambda: shutil.copy2(src, os.path.join(root, f)))
    fsr = os.path.join(KIT, "fsr3", "amd_fidelityfx_vk.dll")   # AMD FSR 3 (runtime/src/fx_up.h); without it, FSR 1
    if os.path.exists(fsr):
        retry("Could not replace amd_fidelityfx_vk.dll", lambda: shutil.copy2(fsr, os.path.join(root, "amd_fidelityfx_vk.dll")))
    os.makedirs(os.path.join(root, "out"), exist_ok=True)   # saves (out/hdd) and the log live here
    with open(ready, "w") as f:
        f.write(a.version + "\n")
    print(f"built {exe} ({a.version}) in {time.time() - t0:.0f} s", flush=True)
    step("Done")


if __name__ == "__main__":
    try:
        main()
    except SystemExit:
        raise
    except Exception as e:   # the installer shows the ERROR line; the log keeps the details
        traceback.print_exc()
        fail(f"{type(e).__name__}: {e}")
