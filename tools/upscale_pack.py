"""Build an AI-upscaled texture pack from the Xbox game's own textures (Real-ESRGAN), for RC_HDTEX.

usage: python -I tools/upscale_pack.py [--game <game folder>] --out <folder> [--only <package>[,<package>...]]
                                       [--scale 4] [--max 2048] [--model realesrgan-x4plus]

Every DXT1/3/5 texture in <game>/Textures/*.utx and <game>/LinearMaps/*.ctm (level 0, the largest the package stores) is decoded, padded by
wrapping (most game textures tile, and the network would otherwise draw seams at the edges), upscaled by Real-ESRGAN
(colour) and Lanczos (alpha: the game uses it as a mask), cropped back, and compressed to the same DXT format with a
full mip chain (alpha filtered on its own: -sepalpha; texconv otherwise premultiplies, and the colour under the
game's alpha masks, mostly 0, went black in every smaller level). Environment, specular and normal (bump) maps are left alone.
index.txt has the same lines as tools/texpack.py writes, one per Xbox level the game may start at:
    <crc32 of the Xbox level, hex> <width> <height> <dds, relative to out>
so runtime/src/hdtex.c matches them exactly. The pack is made from the game's files: keep it on your own PC.

Tools (downloaded once into toolchain/upscale): realesrgan-ncnn-vulkan (any Vulkan GPU) and DirectXTex texconv.
Progress lines: "## <step>", "progress <0-100>", "ERROR: <why>".
"""
import argparse
import io
import os
import shutil
import subprocess
import sys
import urllib.request
import zipfile
import zlib

KIT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(KIT, "tools"))
import texpack   # noqa: E402  (the .utx reader)

TOOLS = os.path.join(KIT, "toolchain", "upscale")
ESRGAN_URL = "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/realesrgan-ncnn-vulkan-20220424-windows.zip"
TEXCONV_URL = "https://github.com/microsoft/DirectXTex/releases/latest/download/texconv.exe"
# not upscaled: interface art and fonts (sharp edges the network smears), bump/cube/shader data, shadows
SKIP = {"bumptex", "cubemaps", "guicontent", "hudtextures", "hardwareshaders", "japanese", "orbitfonts", "warfarefonts",
        "markericontextures", "shadow", "udn-levelloadingtex", "frameFX".lower()}
BC = {3: "BC1_UNORM", 7: "BC2_UNORM", 8: "BC3_UNORM"}


def step(msg):
    print("## " + msg, flush=True)


def fail(msg):
    print("ERROR: " + msg, flush=True)
    sys.exit(1)


def tools():
    esr = os.path.join(TOOLS, "esrgan", "realesrgan-ncnn-vulkan.exe")
    tc = os.path.join(TOOLS, "texconv.exe")
    os.makedirs(TOOLS, exist_ok=True)
    if not os.path.isfile(esr):
        step("Downloading Real-ESRGAN")
        data = urllib.request.urlopen(ESRGAN_URL).read()
        zipfile.ZipFile(io.BytesIO(data)).extractall(os.path.join(TOOLS, "esrgan"))
    if not os.path.isfile(tc):
        step("Downloading texconv")
        with open(tc, "wb") as f:
            f.write(urllib.request.urlopen(TEXCONV_URL).read())
    return esr, tc


def decode(fmt, w, h, data):
    """DXT level -> PIL RGBA (through a one-level DDS, which Pillow reads)"""
    from PIL import Image
    buf = io.BytesIO()
    hdr = texpack.struct.pack("<4sIIIIIII44xII4s20xI16x", b"DDS ", 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000, h, w,
                              len(data), 0, 1, 32, 0x4, texpack.DXT[fmt], 0x1000)
    buf.write(hdr + data)
    buf.seek(0)
    return Image.open(buf).convert("RGBA")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--game", default=os.path.join(KIT, "game"))
    ap.add_argument("--out", required=True)
    ap.add_argument("--only", default="", help="comma-separated package names (default: all but interface/fonts)")
    ap.add_argument("--scale", type=int, default=4)
    ap.add_argument("--max", type=int, default=2048, help="largest side of an upscaled texture")
    ap.add_argument("--min", type=int, default=32, help="smaller Xbox textures are left alone")
    ap.add_argument("--model", default="realesrgan-x4plus")
    a = ap.parse_args()
    from PIL import Image
    Image.MAX_IMAGE_PIXELS = None   # 2048 textures pass through 10240 x 10240 before the size cap
    esr, tc = tools()
    xdir = os.path.join(a.game, "Textures")
    if not os.path.isdir(xdir):
        fail("The game's Textures folder is missing: " + xdir)
    out = os.path.abspath(a.out)
    work = out + ".work"
    for d in (os.path.join(work, "in"), os.path.join(work, "up"), os.path.join(work, "png")):
        os.makedirs(d, exist_ok=True)
    only = {p.strip().lower() for p in a.only.split(",") if p.strip()}

    step("Reading the game's textures")
    # Textures/*.utx first, then the levels: each LinearMaps/*.ctm carries its own copy of every texture it uses
    # (walls and props often only there). Duplicates are told apart by the CRC of level 0.
    srcs = [(os.path.join(xdir, f), os.path.splitext(f)[0]) for f in sorted(os.listdir(xdir)) if f.lower().endswith(".utx")]
    mdir = os.path.join(a.game, "LinearMaps")
    if os.path.isdir(mdir) and not only:
        srcs += [(os.path.join(mdir, f), os.path.splitext(f)[0]) for f in sorted(os.listdir(mdir)) if f.lower().endswith(".ctm")]
    jobs, seen = [], set()   # jobs: (key, pkg, path, fmt, xmips)
    for k, (fp, pkg) in enumerate(srcs):
        print(f"progress {k * 5 // len(srcs)}", flush=True)
        skip_pkg = pkg.lower() in SKIP
        if only and pkg.lower() not in only:
            continue
        try:
            tex = texpack.Package(fp).textures()
        except Exception as e:
            print(f"skip {os.path.basename(fp)}: {e}", flush=True)
            continue
        for path, (fmt, mips) in tex.items():
            if fmt not in BC or not mips:
                continue
            w, h, data = mips[0]
            crc = zlib.crc32(data)
            if crc in seen:
                continue
            seen.add(crc)   # interface packages too: their copies inside the levels are skipped the same way
            low = path.lower()
            if skip_pkg or low.startswith("hud") or any(k in low for k in ("env", "spec", "cube", "bump", "normal", "dot3"))                     or ".normals." in low or "ormal" in low.rsplit(".", 1)[-1]:
                continue   # environment / specular / normal maps: data for the bump and reflection stages, not colour.
                           # Upscaled normal maps turned lit floors and walls black (Kamino hangar); keep them exact
            if min(w, h) < a.min or len(data) != texpack.dxt_size(w, h, fmt):
                continue
            key = texpack.safe(pkg + "." + path)
            jobs.append((key, pkg, path, fmt, mips))
    print(f"{len(jobs)} textures", flush=True)

    step("Decoding")
    meta = {}
    for i, (key, pkg, path, fmt, mips) in enumerate(jobs):
        upng = os.path.join(work, "up", key + ".png")
        w, h, data = mips[0]
        pad = max(4, max(w, h) // 8)
        meta[key] = (w, h, pad)
        if os.path.isfile(upng):   # resumed run: already upscaled
            if os.path.isfile(os.path.join(work, "in", key + ".png")):
                os.remove(os.path.join(work, "in", key + ".png"))
            continue
        im = decode(fmt, w, h, data)
        rgb = Image.new("RGB", (w + 2 * pad, h + 2 * pad))   # wrap padding: the texture repeated around itself
        src = im.convert("RGB")
        for ty in range(-((pad + h - 1) // h), (pad + h - 1) // h + 2):
            for tx in range(-((pad + w - 1) // w), (pad + w - 1) // w + 2):
                rgb.paste(src, (pad + tx * w, pad + ty * h))
        rgb.save(os.path.join(work, "in", key + ".png"))
        alpha = im.getchannel("A")
        if alpha.getextrema()[0] < 255:
            alpha.save(os.path.join(work, "in", key + ".alpha.png"))

    step("Upscaling with Real-ESRGAN (GPU)")
    todo = [f for f in os.listdir(os.path.join(work, "in")) if not f.endswith(".alpha.png")]
    if todo:
        r = subprocess.run([esr, "-i", os.path.join(work, "in"), "-o", os.path.join(work, "up"), "-n", a.model,
                            "-s", "4", "-f", "png", "-m", os.path.join(os.path.dirname(esr), "models")],
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        if r.returncode:
            fail("Real-ESRGAN failed: " + r.stderr.decode(errors="replace")[-400:])

    step("Assembling")
    for i, (key, pkg, path, fmt, mips) in enumerate(jobs):
        if i % 50 == 0:
            print(f"progress {60 + 20 * i // max(1, len(jobs))}", flush=True)
        w, h, pad = meta[key]
        dst = os.path.join(work, "png", key + ".png")
        if os.path.isfile(dst):
            try:
                Image.open(dst).verify()   # a run stopped while saving leaves a broken file
                continue
            except Exception:
                os.remove(dst)
        up = os.path.join(work, "up", key + ".png")
        if not os.path.isfile(up):
            continue
        s = 4
        im = Image.open(up).convert("RGB").crop((pad * s, pad * s, (pad + w) * s, (pad + h) * s))
        tw, th = w * a.scale, h * a.scale
        while max(tw, th) > a.max:
            tw, th = tw // 2, th // 2
        if im.size != (tw, th):
            im = im.resize((tw, th), Image.LANCZOS)
        ap_ = os.path.join(work, "in", key + ".alpha.png")
        alpha = Image.open(ap_).resize((tw, th), Image.LANCZOS) if os.path.isfile(ap_) else Image.new("L", (tw, th), 255)
        im.putalpha(alpha)
        im.save(dst)

    step("Compressing (texconv)")
    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(out)
    lines = []
    for fmt, bc in BC.items():
        group = [j for j in jobs if j[3] == fmt and os.path.isfile(os.path.join(work, "png", j[0] + ".png"))]
        for k in range(0, len(group), 100):   # a file list: 100 long paths overflow the 32 KB command line
            flist = os.path.join(work, "flist.txt")
            with open(flist, "w") as fl:
                fl.writelines(os.path.join(work, "png", j[0] + ".png") + "\n" for j in group[k:k + 100])
            r = subprocess.run([tc, "-nologo", "-y", "-dx9", "-f", bc, "-m", "0", "-sepalpha", "-o", out,
                                "-flist", flist], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            for line in r.stdout.decode(errors="replace").splitlines():   # one bad file: skip it, keep the rest
                if "FAILED" in line:
                    print("texconv: " + line.strip(), flush=True)
        for key, pkg, path, f, mips in group:
            rel = key + ".dds"
            if not os.path.isfile(os.path.join(out, rel)):
                continue
            # every level the game may start at (it often skips level 0); the CRC tells them apart
            lines += [f"{zlib.crc32(d):08x} {w} {h} {rel}" for w, h, d in mips if w >= 32 and h >= 32]
    with open(os.path.join(out, "index.txt"), "w", newline="\n") as f:
        f.write("# Project Delta texture pack index (AI upscale): <crc32 of the Xbox level> <xbox w> <xbox h> <dds>\n")
        f.write("\n".join(lines) + "\n")
    print("progress 100", flush=True)
    step(f"Done: {len(set(l.split()[3] for l in lines))} textures, {len(lines)} index lines in {out}")


if __name__ == "__main__":
    main()
