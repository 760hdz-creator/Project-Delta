"""Build our own HD texture pack from the player's copy of the game, for RC_HDTEX (runtime/src/hdtex.c, exact mode).

usage: python tools/hdtex/make_pack.py --out <folder> --models <folder> [--game game] [--texconv <exe>] [--only <text>]
                                   [--list] [--max 2048]

Reads every colour texture of <game>/Textures/*.utx and <game>/LinearMaps/*.ctm (the levels carry their own copies;
duplicates are told apart by the CRC of level 0), enlarges it 4x with upscale.py and writes DXT .dds files with all
mip levels, plus index.txt: <crc32 of one Xbox level, hex> <width> <height> <dds>   (one line per level of 32 and up,
because the game often starts at a smaller level).

  - colour: the average of 4xTextureDAT2_otf (crisp panels, stone, metal) and RealESRGAN_x4plus (natural noise, where
    the first one draws outlines);
  - alpha: Lanczos. In DXT3/DXT5 it is a glow or gloss mask (0 over most of a commando's skin), so the colour under
    alpha 0 is real and is kept; only DXT1 cut-outs have empty texels, and those are filled first;
  - fonts: the alpha's edges are tightened as well;
  - the uncompressed skies and the fighter (SOURCES below).
Left alone: bump and normal maps (upscaled ones turned lit floors black), environment / specular / cube maps, shader
gradients, and the button icons (the recomp draws its own).

Resumable: finished pictures are kept in <out>.work. The pack is made from the game's art: keep it on your own PC.
Needs torch (CUDA), spandrel, numpy, Pillow, and DirectXTex's texconv.exe.
"""
import argparse
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import zlib
from concurrent.futures import ThreadPoolExecutor

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
KIT = os.path.dirname(os.path.dirname(HERE))
sys.path[:0] = [os.path.join(KIT, "tools"), HERE]
import texpack   # noqa: E402  (the .utx reader)

MODELS = ("4xTextureDAT2_otf.safetensors", "RealESRGAN_x4plus.pth")
BC = {3: "BC1_UNORM", 7: "BC2_UNORM", 8: "BC3_UNORM"}
RGBA8 = 5
SKIP_PKG = {"bumptex", "cubemaps", "hardwareshaders", "japanese", "shadow", "udn-levelloadingtex", "framefx"}
FONT_PKG = {"warfarefonts", "orbitfonts"}
SKIP_NAME = re.compile(r"env|spec|cube|bump|bmp|norm|nrml|dot3|testscene|buttonfocus|"
                       r"Unique\.NewStucc$|Unique\.TestB$|CloneBaby\.CloneBaby$|"   # normal maps too, seen by eye
                       r"icons\.(a|b|x|y|black|white)button", re.I)
# uncompressed textures worth enlarging (the other ones are bump data, gradients and decals that multiply the wall
# behind them: DXT's 5-bit colour would show their neutral grey as a faint square)
SOURCES = re.compile(r"^(Arena_Textures\.SkyDome\.|VehicleTextures\.RepublicFighter\.|Exteriors_Textures\.TerrainLayers\.)")


def swizzle(w, h, data):
    """linear BGRA8 -> the Xbox GPU's texel order (the packages store these images linear, the game uploads them swizzled)"""
    xs, ys = np.zeros(w, np.int64), np.zeros(h, np.int64)
    bit = k = 0
    while (1 << k) < max(w, h):
        for at, size in ((xs, w), (ys, h)):
            if (1 << k) < size:
                at |= ((np.arange(size) >> k) & 1) << bit
                bit += 1
        k += 1
    out = np.empty(w * h, "<u4")
    out[(ys[:, None] | xs[None, :]).ravel()] = np.frombuffer(data, "<u4")
    return out.tobytes()


def guest_crc(fmt, w, h, data):
    """CRC of a level as it lies in the Xbox's memory"""
    return zlib.crc32(swizzle(w, h, data) if fmt == RGBA8 else data)


def decode(fmt, w, h, data):
    """level 0 -> float RGBA 0..1"""
    if fmt == RGBA8:
        return np.frombuffer(data, np.uint8).reshape(h, w, 4)[..., [2, 1, 0, 3]].astype(np.float32) / 255
    hdr = struct.pack("<4sIIIIIII44xII4s20xI16x", b"DDS ", 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000, h, w, len(data), 0, 1,
                      32, 0x4, texpack.DXT[fmt], 0x1000)
    return np.asarray(Image.open(io.BytesIO(hdr + data)).convert("RGBA"), np.float32) / 255


def collect(game):
    srcs = []
    for sub, ext in (("Textures", ".utx"), ("LinearMaps", ".ctm")):
        d = os.path.join(game, sub)
        if not os.path.isdir(d):
            sys.exit("not found: " + d)
        srcs += [(os.path.join(d, f), os.path.splitext(f)[0]) for f in sorted(os.listdir(d)) if f.lower().endswith(ext)]
    jobs, seen, left = [], set(), []
    for fp, pkg in srcs:
        try:
            tex = texpack.Package(fp).textures()
        except Exception as e:
            print("skip %s: %s" % (os.path.basename(fp), e))
            continue
        for path, (fmt, mips) in tex.items():
            if not mips or (fmt not in BC and fmt != RGBA8):
                continue
            w, h, data = mips[0]
            if len(data) != (w * h * 4 if fmt == RGBA8 else texpack.dxt_size(w, h, fmt)) or w < 1 or h < 1:
                continue
            crc = zlib.crc32(data)
            if crc in seen:
                continue
            seen.add(crc)   # skipped ones too: their copies inside the levels are skipped the same way
            full = pkg + "." + path
            if (pkg.lower() in SKIP_PKG or SKIP_NAME.search(path) or min(w, h) < 32
                    or (fmt == RGBA8 and not SOURCES.match(full))):
                left.append("%s %dx%d" % (full, w, h))
                continue
            # two textures of one name with other pixels: the CRC keeps both
            jobs.append((texpack.safe(full) + "-%08x" % crc, pkg, fmt, mips))
    return jobs, left


def enlarge(ups, U, pkg, fmt, im):
    rgb, a = im[..., :3], im[..., 3]
    wy, wx = U.tiles(im, 0), U.tiles(im, 1)
    solid = a.min() >= 0.999
    if fmt == 3 and not solid:
        rgb = U.fill_cutout(rgb, a)
    if np.ptp(rgb, (0, 1)).max() < 0.01:     # one flat colour (fonts: white with an alpha shape)
        o = np.kron(rgb, np.ones((4, 4, 1), np.float32))
    else:
        o = sum(u.up(rgb, wy, wx) for u in ups) / len(ups)
    if solid:
        return o, None
    mid = ((a > 0.1) & (a < 0.9)).mean()
    cut = fmt == 3 or pkg.lower() in FONT_PKG or (mid < 0.1 and (a >= 0.9).mean() > 0.1)
    return o, U.up_alpha(a, wy, wx, cut)


def save(dst, o, a, limit):
    im = Image.fromarray((np.clip(o, 0, 1) * 255 + 0.5).astype(np.uint8))
    al = Image.fromarray((a * 255 + 0.5).astype(np.uint8)) if a is not None else None
    w, h = im.size
    while max(w, h) > limit:
        w, h = w // 2, h // 2
    if im.size != (w, h):
        im = im.resize((w, h), Image.LANCZOS)
        al = al and al.resize((w, h), Image.LANCZOS)
    im.putalpha(al or Image.new("L", (w, h), 255))
    im.save(dst + ".tmp", "PNG", compress_level=1)
    os.replace(dst + ".tmp", dst)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--game", default=os.path.join(KIT, "game"))
    ap.add_argument("--out", required=True)
    ap.add_argument("--models", help="folder with " + " and ".join(MODELS))
    ap.add_argument("--texconv", default=os.path.join(KIT, "toolchain", "upscale", "texconv.exe"))
    ap.add_argument("--only", default="", help="regular expression on <package>.<texture>")
    ap.add_argument("--max", type=int, default=2048, help="largest side of an enlarged texture")
    ap.add_argument("--list", action="store_true", help="only list what would be enlarged and what is left alone")
    a = ap.parse_args()
    jobs, left = collect(a.game)
    if a.only:
        jobs = [j for j in jobs if re.search(a.only, j[0], re.I)]
    if a.list:
        print("\n".join(["+ %s %dx%d" % (j[0], j[3][0][0], j[3][0][1]) for j in jobs] + ["- " + s for s in left]))
        return
    if not os.path.isfile(a.texconv):
        sys.exit("texconv.exe not found: " + a.texconv)
    out = os.path.abspath(a.out)
    work = out + ".work"
    os.makedirs(work, exist_ok=True)
    png = lambda j: os.path.join(work, j[0] + ".png")
    todo = [j for j in jobs if not os.path.isfile(png(j))]
    print("%d textures, %d to enlarge" % (len(jobs), len(todo)), flush=True)
    if todo:
        import upscale as U
        ups = [U.Upscaler(os.path.join(a.models, m)) for m in MODELS]
        area = sum(j[3][0][0] * j[3][0][1] for j in todo)
        t0, done = time.time(), 0
        with ThreadPoolExecutor(6) as pool:
            saves = []
            for i, j in enumerate(todo):
                key, pkg, fmt, mips = j
                w, h, data = mips[0]
                o, al = enlarge(ups, U, pkg, fmt, decode(fmt, w, h, data))
                saves.append(pool.submit(save, png(j), o, al, a.max))
                while len(saves) > 12:   # keep memory bounded; result() also raises a failed save
                    saves.pop(0).result()
                done += w * h
                if i % 25 == 24:
                    el = time.time() - t0
                    print("%d / %d, about %.0f min left" % (i + 1, len(todo), el * (area - done) / done / 60), flush=True)
            for s in saves:
                s.result()

    print("compressing", flush=True)
    new = out + ".new"
    if os.path.isdir(new):
        shutil.rmtree(new)
    os.makedirs(new)
    groups = {"BC1_UNORM": [], "BC2_UNORM": [], "BC3_UNORM": []}
    for j in jobs:
        groups["BC3_UNORM" if j[2] == RGBA8 else BC[j[2]]].append(j)
    for bc, g in groups.items():
        for k in range(0, len(g), 100):
            flist = os.path.join(work, "flist.txt")
            with open(flist, "w") as f:
                f.writelines(png(j) + "\n" for j in g[k:k + 100])
            # -sepalpha: else texconv premultiplies, and the colour under the alpha masks turns black in the small levels
            r = subprocess.run([a.texconv, "-nologo", "-y", "-dx9", "-f", bc, "-m", "0", "-sepalpha", "-o", new, "-flist",
                                flist], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            for line in r.stdout.decode(errors="replace").splitlines():
                if "FAILED" in line:
                    print("texconv: " + line.strip(), flush=True)
    lines, missing = [], []
    for key, pkg, fmt, mips in jobs:
        if not os.path.isfile(os.path.join(new, key + ".dds")):
            missing.append(key)
            continue
        lines += ["%08x %d %d %s.dds" % (guest_crc(fmt, w, h, d), w, h, key)
                  for w, h, d in mips if w >= 32 and h >= 32]
    with open(os.path.join(new, "index.txt"), "w", newline="\n") as f:
        f.write("# Project Delta HD texture pack: <crc32 of the Xbox level> <xbox w> <xbox h> <dds>\n" + "\n".join(lines) + "\n")
    shutil.copy2(os.path.join(HERE, "ATTRIBUTION.md"), new)
    if missing:
        sys.exit("ERROR: %d textures missing (%s ...); the pack in %s was not put in place" % (len(missing), missing[0], new))
    if os.path.isdir(out):
        if not os.path.isfile(os.path.join(out, "index.txt")):   # never delete a folder that is not a pack
            sys.exit("ERROR: %s exists and is not a texture pack; the new one is in %s" % (out, new))
        shutil.rmtree(out)
    os.rename(new, out)
    print("done: %d textures, %d index lines in %s" % (len(jobs), len(lines), out))


if __name__ == "__main__":
    main()
