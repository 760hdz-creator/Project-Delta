"""Load every map with the level skip (RC_LEVEL + RC_LEVELBOOT) and report what happened.

Usage: python -I tools/level_sweep.py [--secs 150] [--boot] [--only GEO_01A,RAS_02B] [--from RAS_01A]

Each map gets its own run of out/delta.exe on the second monitor (RC_MONITOR=1). The scripted New Game (profile 1,
as in STATE.md) loads the map instead of the Prologue (RC_LEVEL). RC_LEVELBOOT=1 (Entry replaced at boot, ~3x
faster) skips classes Entry links: some maps then crash in StaticConstructObject (null ClassConstructor), so the
sweep does not use it unless --boot is given. Results go to out/sweep/: <map>.log, <map>.jpg (the last screenshot) and
summary.txt (one line per map: OK / FATAL / NOLOAD, the last fps line). Unlifted call targets are appended to
out/missed_targets.txt by the runtime; `python -I tools/build.py lift lifted runtime` picks them up.
Screenshots go to out/sweep/_shot_<frame>.ppm (RC_SHOTPREFIX), so another game running at the same time cannot mix in.
"""
import argparse
import glob
import os
import re
import subprocess
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "out")
SWEEP = os.path.join(OUT, "sweep")
SHOT = os.path.join(SWEEP, "_shot_")
NEW_GAME = "10:START:0.6,20:START:0.6,30:DOWN:0.6,33:A:0.6,42:A:0.6,48:A:0.6,54:A:0.6,60:A:0.6,66:A:0.6"
CHILD = [None]


def maps():
    names = sorted(os.path.splitext(f)[0] for f in os.listdir(os.path.join(ROOT, "game", "LinearMaps"))
                   if f.lower().endswith(".ctm"))
    return [m for m in names if m.lower() not in ("entry",)]


def frame_of(path):
    digits = re.sub(r"\D", "", os.path.basename(path))
    return int(digits) if digits else 0


def last_shot(dst):
    shots = sorted(glob.glob(SHOT + "*.ppm"), key=frame_of)
    if not shots:
        return False
    try:
        from PIL import Image
    except ImportError:
        os.replace(shots[-1], dst[:-4] + ".ppm")
        return True
    for f in reversed(shots):   # the newest one may be cut short by the kill
        try:
            Image.open(f).convert("RGB").save(dst, quality=85)
            return True
        except OSError:
            continue
    return False


def kill(p):
    if p and p.poll() is None:
        p.kill()
        p.wait()


def run(m, secs, boot):
    for f in glob.glob(SHOT + "*.ppm"):
        os.remove(f)
    env = dict(os.environ, RC_MONITOR="1", RC_LEVEL=m, RC_LEVELBOOT="1" if boot else "",
               RC_INPUT="10:START:0.6" if boot else NEW_GAME, RC_SHOT="1200", RC_NOUPDATE="1",
               RC_SHOTPREFIX=SHOT.replace(os.sep, "/"))
    log = os.path.join(SWEEP, m + ".log")
    opened = re.compile(r"open \S*LinearMaps\\%s\.ctm" % re.escape(m), re.I)
    with open(log, "wb") as lf:
        p = subprocess.Popen([os.path.join(OUT, "delta.exe")], cwd=ROOT, env=env, stdout=lf, stderr=lf)
        CHILD[0] = p
        end = time.time() + secs
        while p.poll() is None and time.time() < end:   # done once two screenshots of the loaded map exist
            time.sleep(2)
            t = open(log, encoding="utf-8", errors="replace").read()
            o = opened.search(t)
            if "FATAL" in t or (o and t.count("[gpu] screenshot", o.end()) >= 2):
                time.sleep(1)
                break
        kill(p)
    text = open(log, encoding="utf-8", errors="replace").read()
    shot = last_shot(os.path.join(SWEEP, m + ".jpg"))
    fatal = re.search(r"FATAL[^\n]*", text)
    loaded = opened.search(text)
    fps = re.findall(r"\[gpu\] frame \d+: ([\d.]+) fps", text)
    state = "FATAL" if fatal else "OK" if loaded and fps else "NOLOAD"
    detail = fatal.group(0)[:160] if fatal else ""
    return f"{m:16} {state:7} fps {fps[-1] if fps else '-':>5} shot {'y' if shot else 'n'}  {detail}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--secs", type=int, default=150)
    ap.add_argument("--boot", action="store_true")
    ap.add_argument("--only")
    ap.add_argument("--from", dest="start")
    a = ap.parse_args()
    os.makedirs(SWEEP, exist_ok=True)
    todo = a.only.split(",") if a.only else maps()
    if a.start:
        todo = todo[todo.index(a.start):]
    with open(os.path.join(SWEEP, "summary.txt"), "a") as s:
        s.write(f"# {time.strftime('%Y-%m-%d %H:%M')} {len(todo)} maps, {a.secs} s each\n")
        try:
            for m in todo:
                line = run(m, a.secs, a.boot)
                print(line, flush=True)
                s.write(line + "\n")
                s.flush()
        finally:   # never leave a game running: it would keep writing screenshots
            kill(CHILD[0])


if __name__ == "__main__":
    main()
