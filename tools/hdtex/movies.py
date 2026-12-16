#!/usr/bin/env python3
"""Upscale the game's movies (game/Movies/*.xmv, 512x512 shown as 4:3) with a super-resolution model, into a folder
the game loads (RC_HDMOVIES=<folder>, default "movies" next to the exe).

    python tools/hdtex/movies.py game/Movies out/hdmovies --model <file.pth|.safetensors> [--only NAME,NAME]

Needs ffmpeg (on PATH, or --ffmpeg <ffmpeg.exe>) and what upscale.py needs: torch (CUDA), spandrel, numpy, Pillow.
Movies already in the output are skipped. About 10 to 30 pictures a second with a light model such as
realesr-general-x4v3 (best on people and game footage); LECIntro, the woven logo, is better with a slower one such
as 4xBHI_dat2_real, which keeps the pattern as it is.

Output: one <name>.gtm per movie (lower-case name), no sound: a header, a table and one JPEG per picture of the
original, in the same order. The game still decodes the original movie for its sound and timing, and the runtime
(runtime/src/hdmovie.c) shows the picture of the same time in place of the original. Made from your own copy
of the game: for your own use, not to be shared.

.gtm layout, little endian: "GTMV", u32 version (2), u32 width, u32 height, u32 count, then count pairs
(u32 file offset, u32 size), then the JPEG files (baseline, 4:2:0), then count u32 times in ms. Project Gauntlet's are
version 1, without the times.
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
from collections import deque
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import torch
import torch.nn.functional as F
from PIL import Image

PAD = 16


def probe(ffmpeg, src):
    """Width and height of the video stream, from the ffmpeg banner (no ffprobe needed)."""
    out = subprocess.run([ffmpeg, '-hide_banner', '-i', src], capture_output=True, text=True, errors='replace').stderr
    for line in out.splitlines():
        m = 'Video:' in line and re.search(r'\b(\d{2,5})x(\d{2,5})\b', line)
        if m:
            return int(m.group(1)), int(m.group(2))
    sys.exit('no video stream in ' + src)


def times(ffmpeg, src):
    """The time of every picture in ms. They are not evenly spaced: some movies hold their first picture for a second."""
    out = subprocess.run([ffmpeg, '-v', 'error', '-i', src, '-map', '0:v:0', '-c', 'copy', '-f', 'framecrc', '-'],
                         capture_output=True, text=True, errors='replace').stdout
    if '#tb 0: 1/1000' not in out:
        sys.exit('unexpected time base in ' + src)
    return [int(x.split(',')[2]) for x in out.splitlines() if x and x[0] != '#']


@torch.inference_mode()
def enlarge(up, img, h, w):
    """uint8 HxWx3 -> uint8 hxwx3. The border is repeated around the picture, so that its edges have context."""
    t = torch.from_numpy(img.copy()).cuda().permute(2, 0, 1)[None].float() / 255
    o = up._run(F.pad(t, (PAD,) * 4, mode='replicate'))
    p = PAD * up.scale
    o = F.interpolate(o[:, :, p:-p, p:-p], size=(h, w), mode='bicubic', antialias=True, align_corners=False)
    return (o[0].clamp(0, 1) * 255).round().byte().permute(1, 2, 0).cpu().numpy()


def jpeg(a, quality):
    mem = io.BytesIO()
    Image.fromarray(a, 'RGB').save(mem, 'JPEG', quality=quality, subsampling=2)
    return mem.getvalue()


def convert(up, ffmpeg, src, dst, height, quality, pool):
    w, h = probe(ffmpeg, src)
    oh = min(height, h * up.scale)
    ow = oh * 4 // 3
    # One picture out per picture in, whatever the time stamps say. full_chroma_int: the half-size colour planes are
    # interpolated; the default repeats each colour sample, and the model turns that into stairs on coloured edges.
    dec = subprocess.Popen([ffmpeg, '-v', 'error', '-i', src, '-map', '0:v:0', '-fps_mode', 'passthrough',
                            '-vf', 'scale=flags=bicubic+full_chroma_int+full_chroma_inp+accurate_rnd,format=rgb24',
                            '-f', 'rawvideo', '-'], stdout=subprocess.PIPE)
    sizes, todo, body = [], deque(), dst + '.body'
    with open(body, 'wb') as f:
        def put():
            j = todo.popleft().result()
            f.write(j)
            sizes.append(len(j))
        while True:
            buf = dec.stdout.read(w * h * 3)
            if len(buf) < w * h * 3:
                break
            todo.append(pool.submit(jpeg, enlarge(up, np.frombuffer(buf, np.uint8).reshape(h, w, 3), oh, ow), quality))
            if len(todo) > 32:
                put()
        while todo:
            put()
    ms = times(ffmpeg, src)
    if dec.wait() or not sizes or len(ms) != len(sizes):
        sys.exit('ffmpeg failed on %s (%d pictures, %d times)' % (src, len(sizes), len(ms)))
    off = 20 + 8 * len(sizes)
    if off + sum(sizes) >= 1 << 32:
        sys.exit('%s: over 4 GB, use a lower --quality or --height' % dst)
    with open(dst + '.tmp', 'wb') as f:
        f.write(b'GTMV' + struct.pack('<4I', 2, ow, oh, len(sizes)))
        for n in sizes:
            f.write(struct.pack('<2I', off, n))
            off += n
        with open(body, 'rb') as b:
            shutil.copyfileobj(b, f, 1 << 24)
        f.write(struct.pack('<%dI' % len(ms), *ms))
    os.remove(body)
    os.replace(dst + '.tmp', dst)
    return len(sizes), off


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src', help='folder with the .xmv files (game/Movies)')
    ap.add_argument('out')
    ap.add_argument('--model', required=True)
    ap.add_argument('--ffmpeg')
    ap.add_argument('--only', help='comma-separated movie names, without .xmv')
    ap.add_argument('--height', type=int, default=1080, help='picture height; the width is 4/3 of it')
    ap.add_argument('--quality', type=int, default=85, help='JPEG quality, 1 to 95')
    a = ap.parse_args()
    ffmpeg = a.ffmpeg or shutil.which('ffmpeg')
    if not ffmpeg:
        sys.exit('ffmpeg not found: put it on PATH or pass --ffmpeg <path to ffmpeg.exe>')
    os.makedirs(a.out, exist_ok=True)
    names = sorted(f for f in os.listdir(a.src) if f.lower().endswith('.xmv'))
    if a.only:
        want = {n.strip().lower() for n in a.only.split(',')}
        names = [f for f in names if f[:-4].lower() in want]
    todo = [f for f in names if not os.path.exists(os.path.join(a.out, f[:-4].lower() + '.gtm'))]
    print('%d movies, %d to do' % (len(names), len(todo)), flush=True)
    if not todo:
        return
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from upscale import Upscaler
    up = Upscaler(a.model)
    with ThreadPoolExecutor(8) as pool:
        for i, f in enumerate(todo):
            t = time.time()
            n, size = convert(up, ffmpeg, os.path.join(a.src, f), os.path.join(a.out, f[:-4].lower() + '.gtm'),
                              a.height, a.quality, pool)
            print('%d/%d %s: %d pictures, %.0f MB, %.1f pictures a second' %
                  (i + 1, len(todo), f, n, size / 1e6, n / (time.time() - t)), flush=True)


if __name__ == '__main__':
    main()
