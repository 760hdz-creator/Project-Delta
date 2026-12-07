#!/usr/bin/env python3
"""README screenshot builder: current-build frames, zoomed faces, and before / now pairs with yellow
highlight boxes and numbered captions.

    python tools/readme_shots.py SPEC.json

SPEC is a list of jobs:
  {"kind": "shot", "src": "out/x/scda_frame_3000.bmp", "out": "docs/screens/x.jpg",
   "crop": [x0, y0, x1, y1] (optional, guest 1200x720 units), "width": 1600}
  {"kind": "compare", "old": "old.jpg" | {"src": "...", "crop": [...]}, "old_crop": [x0, y0, x1, y1] (part of
   an old image, e.g. one panel of an old side-by-side), "new": {"src": "...", "crop": [...]}, "size": [w, h]
   (per side), "out": "...", "boxes": [[x0, y0, x1, y1, "caption"], ...] (per-side pixels, numbered on the new
   side, thin on the old side), "labels": ["BEFORE", "NOW"], "note": "extra caption line"}
Frame dumps (scda_frame_N.bmp) are cropped to the guest 1200x720 picture (the dump is the 1216-wide EDRAM
pitch) and shown 16:9 like the game window. Project Delta's RC_SHOT dumps (.ppm, the anamorphic guest surface,
e.g. 1440x960 at RC_SCALE=2) are plain images: give "size" (or "width" with a 16:9 crop) to show them 16:9.
"""
import json
import sys

from PIL import Image, ImageDraw, ImageFont

YELLOW = (255, 214, 0)
FONT = "C:/Windows/Fonts/bahnschrift.ttf"


def font(size):
    try:
        return ImageFont.truetype(FONT, size)
    except OSError:
        return ImageFont.load_default()


def load(src, crop=None, size=None):
    """A frame dump (guest 1200x720 area, stretched to 16:9) or a plain image, optional crop in guest units."""
    im = Image.open(src).convert("RGB")
    if src.lower().endswith(".bmp"):
        w, h = im.size
        k = w / 1216.0
        im = im.crop((0, 0, int(round(1200 * k)), h))
        gw, gh = 1200.0, 720.0
    else:
        gw, gh = float(im.size[0]), float(im.size[1])
    if crop:
        k = im.size[0] / gw
        im = im.crop(tuple(int(round(v * k)) for v in crop))
    if src.lower().endswith(".bmp"):  # the 5:3 guest picture is shown 16:9: pixels are 16:15 wide
        im = im.resize((im.size[0], int(round(im.size[1] * 0.9375))), Image.LANCZOS)
    if size:
        im = im.resize(size, Image.LANCZOS)
    return im


def label(draw, xy, text, size=34):
    f = font(size)
    x, y = xy
    l, t, r, b = draw.textbbox((x, y), text, font=f)
    draw.rectangle((l - 10, t - 6, r + 10, b + 6), fill=(0, 0, 0))
    draw.text((x, y), text, font=f, fill=(255, 255, 255))


def boxes_on(im, boxes, ox, draw, numbered=True):
    for i, b in enumerate(boxes):
        x0, y0, x1, y1 = b[:4]
        draw.rectangle((ox + x0, y0, ox + x1, y1), outline=YELLOW, width=4)
        if numbered:
            f = font(30)
            n = str(i + 1)
            l, t, r, bb = draw.textbbox((0, 0), n, font=f)
            tx, ty = ox + x0 + 4, y0 + 4
            draw.rectangle((tx - 2, ty - 2, tx + (r - l) + 12, ty + (bb - t) + 12), fill=YELLOW)
            draw.text((tx + 5, ty + 2 - t), n, font=f, fill=(0, 0, 0))


def caption_bar(width, boxes, extra=None):
    f = font(30)
    lines = [f"{i + 1}  {b[4]}" for i, b in enumerate(boxes) if len(b) > 4]
    if extra:
        lines.append(extra)
    if not lines:
        return None
    bar = Image.new("RGB", (width, 24 + 44 * len(lines)), (18, 18, 18))
    d = ImageDraw.Draw(bar)
    for i, line in enumerate(lines):
        y = 12 + 44 * i
        if line[0].isdigit():
            num, text = line.split("  ", 1)
            d.rectangle((20, y + 2, 56, y + 38), fill=YELLOW)
            d.text((30 if len(num) == 1 else 22, y + 3), num, font=f, fill=(0, 0, 0))
            d.text((72, y + 3), text, font=f, fill=(235, 235, 235))
        else:
            d.text((20, y + 3), line, font=f, fill=(200, 200, 200))
    return bar


def shot(job):
    im = load(job["src"], job.get("crop"), tuple(job["size"]) if job.get("size") else None)
    if not job.get("size"):
        w = job.get("width", 1600)
        im = im.resize((w, int(round(im.size[1] * w / im.size[0]))), Image.LANCZOS)
    if job.get("boxes"):
        d = ImageDraw.Draw(im)
        boxes_on(im, job["boxes"], 0, d)
        bar = caption_bar(im.size[0], job["boxes"])
        out = Image.new("RGB", (im.size[0], im.size[1] + bar.size[1]))
        out.paste(im, (0, 0))
        out.paste(bar, (0, im.size[1]))
        im = out
    im.save(job["out"], quality=90)


def compare(job):
    old = job["old"]
    if isinstance(old, str):
        o = Image.open(old).convert("RGB")
        if job.get("old_crop"):  # [x0, y0, x1, y1] in the old image's pixels (e.g. its left panel)
            o = o.crop(tuple(job["old_crop"]))
    else:
        o = load(old["src"], old.get("crop"))
    new = job["new"]
    size = tuple(job.get("size", o.size))
    o = o.resize(size, Image.LANCZOS)
    n = load(new["src"], new.get("crop"), size)
    gap = 16
    W, H = size[0] * 2 + gap, size[1]
    im = Image.new("RGB", (W, H), (0, 0, 0))
    im.paste(o, (0, 0))
    im.paste(n, (size[0] + gap, 0))
    d = ImageDraw.Draw(im)
    boxes = job.get("boxes", [])
    for b in boxes:  # same area, thin, on the old side
        d.rectangle((b[0], b[1], b[2], b[3]), outline=YELLOW, width=2)
    boxes_on(im, boxes, size[0] + gap, d)
    labels = job.get("labels", ["BEFORE", "NOW"])
    label(d, (20, 16), labels[0])
    label(d, (size[0] + gap + 20, 16), labels[1])
    bar = caption_bar(W, boxes, job.get("note"))
    if bar:
        out = Image.new("RGB", (W, H + bar.size[1]))
        out.paste(im, (0, 0))
        out.paste(bar, (0, H))
        im = out
    im.save(job["out"], quality=90)


def main():
    jobs = json.load(open(sys.argv[1]))
    for job in jobs:
        {"shot": shot, "compare": compare}[job["kind"]](job)
        print(job["out"])


if __name__ == "__main__":
    main()
