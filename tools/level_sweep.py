"""Load every map with the level skip (RC_LEVEL + RC_LEVELBOOT) and report what happened.

Usage: python -I tools/level_sweep.py [--secs 75] [--only GEO_01A,RAS_02B] [--from RAS_01A]

Each map gets its own run of out/delta.exe on the second monitor (RC_MONITOR=1): START at 10 s on the title screen,
then the map loads instead of the menus. Results go to out/sweep/: <map>.log, <map>.jpg (the last screenshot) and
summary.txt (one line per map: OK / FATAL / NOLOAD, the last fps line). Unlifted call targets are appended to
out/missed_targets.txt by the runtime; `python -I tools/build.py lift lifted runtime` picks them up.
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


def maps():
    names = sorted(os.path.splitext(f)[0] for f in os.listdir(os.path.join(ROOT, "game", "LinearMaps"))
                   if f.lower().endswith(".ctm"))
    return [m for m in names if m.lower() not in ("entry",)]


def last_shot(dst):
    shots = sorted(glob.glob(os.path.join(OUT, "shot_*.ppm")))
    if not shots:
        return False
    try:
        from PIL import Image
        Image.open(shots[-1]).convert("RGB").save(dst, quality=85)
    except ImportError:
        os.replace(shots[-1], dst[:-4] + ".ppm")
    return True


def run(m, secs):
    for f in glob.glob(os.path.join(OUT, "shot_*.ppm")):
        os.remove(f)
    env = dict(os.environ, RC_MONITOR="1", RC_LEVEL=m, RC_LEVELBOOT="1", RC_INPUT="10:START:0.6",
               RC_SHOT="600", RC_NOUPDATE="1")
    log = os.path.join(SWEEP, m + ".log")
    with open(log, "wb") as lf:
        p = subprocess.Popen([os.path.join(OUT, "delta.exe")], cwd=ROOT, env=env, stdout=lf, stderr=lf)
        try:
            p.wait(secs)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
    text = open(log, encoding="utf-8", errors="replace").read()
    shot = last_shot(os.path.join(SWEEP, m + ".jpg"))
    fatal = re.search(r"FATAL[^\n]*", text)
    loaded = re.search(r"open \S*LinearMaps\\%s\.ctm" % re.escape(m), text, re.I)
    fps = re.findall(r"\[gpu\] frame \d+: ([\d.]+) fps", text)
    state = "FATAL" if fatal else "OK" if loaded and fps else "NOLOAD"
    detail = fatal.group(0)[:160] if fatal else ""
    return f"{m:16} {state:7} fps {fps[-1] if fps else '-':>5} shot {'y' if shot else 'n'}  {detail}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--secs", type=int, default=75)
    ap.add_argument("--only")
    ap.add_argument("--from", dest="start")
    a = ap.parse_args()
    os.makedirs(SWEEP, exist_ok=True)
    todo = a.only.split(",") if a.only else maps()
    if a.start:
        todo = todo[todo.index(a.start):]
    with open(os.path.join(SWEEP, "summary.txt"), "a") as s:
        s.write(f"# {time.strftime('%Y-%m-%d %H:%M')} {len(todo)} maps, {a.secs} s each\n")
        for m in todo:
            line = run(m, a.secs)
            print(line, flush=True)
            s.write(line + "\n")
            s.flush()


if __name__ == "__main__":
    main()
