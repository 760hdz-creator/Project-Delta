"""Import a PC texture pack (SWRC Reskin-Remaster: UE2 .utx packages) for the recomp (the launcher's IMPORT PACK).

usage: python -I tools/texpack.py --src <pack .7z or folder> [--game <game folder>] --out <folder>

The pack replaces the PC release's texture packages. The Xbox release has the same packages (same names, same
objects, smaller or the same images), so each pack texture is paired with the Xbox texture of the same package and
object path. For every pair where the pack's image is new (another size, or other pixels), the pack's mips are written
as <out>/<package>/<object>.dds, and index.txt maps the Xbox texture to it:
    <crc32 of one Xbox mip level, hex> <its width> <its height> <file, relative to out>   (one line per level)
The game reads index.txt (runtime/src/hdtex.c, RC_HDTEX=<out>): when it uploads a texture whose first level has that CRC
and size, it shows the pack's image instead. The Xbox package stores level 0 exactly as the GPU reads it (DXT blocks,
or swizzled texels), so the CRC of the package bytes is the CRC of the guest texture.
Only DXT1/3/5 pack textures are converted (the colour textures; the bump maps use console-only formats).
Progress lines: "## <step>", "progress <0-100>", "ERROR: <why>".
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import zlib

KIT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DXT = {3: b"DXT1", 7: b"DXT3", 8: b"DXT5"}   # UE2 ETextureFormat -> DDS FourCC


def step(msg):
    print("## " + msg, flush=True)


def fail(msg):
    print("ERROR: " + msg, flush=True)
    sys.exit(1)


class R:
    def __init__(self, d, p=0):
        self.d, self.p = d, p

    def u8(self):
        v = self.d[self.p]
        self.p += 1
        return v

    def i32(self):
        v = struct.unpack_from("<i", self.d, self.p)[0]
        self.p += 4
        return v

    def ci(self):   # UE compact index
        b = self.u8()
        neg, v = b & 0x80, b & 0x3F
        if b & 0x40:
            sh = 6
            while True:
                b = self.u8()
                v |= (b & 0x7F) << sh
                sh += 7
                if not b & 0x80:
                    break
        return -v if neg else v

    def name(self):
        n = self.ci()
        if n < 0:
            s = self.d[self.p:self.p - 2 * n].decode("utf-16-le")
            self.p += -2 * n
        else:
            s = self.d[self.p:self.p + n].decode("latin-1")
            self.p += n
        return s.rstrip("\0")


class Package:
    """Republic Commando .utx: Xbox version 145 (compact export size/offset) or 156/157, PC 159 (licensee 1)."""

    def __init__(self, path):
        self.d = d = open(path, "rb").read()
        if d[:4] != b"\xc1\x83\x2a\x9e":
            raise ValueError("not an Unreal package")
        self.ver = struct.unpack_from("<H", d, 4)[0]
        nn, no, en, eo, im, io = struct.unpack_from("<6I", d, 12)
        r = R(d, no)
        self.names = []
        for _ in range(nn):
            self.names.append(r.name())
            r.i32()
        r = R(d, io)
        self.imports = []
        for _ in range(im):
            r.ci(); cn = r.ci(); pk = r.i32(); on = r.ci()
            self.imports.append((self.names[cn], pk, self.names[on]))
        r = R(d, eo)
        self.exports = []
        for _ in range(en):
            cls, _sup, pk = r.ci(), r.ci(), r.i32()
            if self.ver >= 159:
                r.ci()
            nm = r.ci()
            r.i32()
            if self.ver < 150:   # older packages (version 145): stock UE2 compact size and offset
                sz = r.ci()
                off = r.ci() if sz > 0 else 0
            else:
                sz, off = r.i32(), r.i32()
            self.exports.append((cls, pk, self.names[nm], sz, off))

    def cls(self, ref):
        return self.imports[-ref - 1][2] if ref < 0 else self.exports[ref - 1][2] if ref > 0 else "Class"

    def path(self, i):
        """group.group.name of export i (0-based)"""
        parts, pk = [self.exports[i][2]], self.exports[i][1]
        while pk > 0:
            parts.append(self.exports[pk - 1][2])
            pk = self.exports[pk - 1][1]
        return ".".join(reversed(parts))

    def textures(self):
        """{path: (format, [(w, h, bytes), ...])} for every Texture export"""
        out = {}
        for i, (cls, _pk, _nm, sz, off) in enumerate(self.exports):
            if self.cls(cls) != "Texture" or sz <= 0:
                continue
            try:
                out[self.path(i)] = self._texture(off)
            except Exception:
                pass   # an object we do not understand: keep the Xbox texture
        return out

    def _texture(self, off):
        r = R(self.d, off)
        fmt = None
        while True:   # tagged properties up to "None"
            n = self.names[r.ci()]
            if n == "None":
                break
            info = r.u8()
            t, sc = info & 15, (info >> 4) & 7
            if t == 10:
                r.ci()
            size = [1, 2, 4, 12, 16][sc] if sc < 5 else (r.u8() if sc == 5 else struct.unpack_from("<H", r.d, r.p)[0] if sc == 6 else None)
            if sc == 6:
                r.p += 2
            elif sc == 7:
                size = r.i32()
            if info & 0x80 and t != 3:
                b = r.u8()
                if b >= 128:
                    r.u8()
            start = r.p
            if n == "Format" and t == 1:
                fmt = r.d[start]
            r.p = start + (0 if t == 3 else size)
        mips = []
        for _ in range(r.ci()):
            r.i32()                       # lazy array: file position after the data
            n = r.ci()
            data = r.d[r.p:r.p + n]
            r.p += n
            w, h = r.i32(), r.i32()
            r.u8(); r.u8()                # UBits, VBits
            mips.append((w, h, data))
        return fmt, mips


def dxt_size(w, h, fmt):
    return max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * (8 if fmt == 3 else 16)


def write_dds(path, fmt, mips):
    w, h = mips[0][0], mips[0][1]
    good = []
    for mw, mh, data in mips:   # every level must be whole; stop at the first that is not
        if len(data) != dxt_size(mw, mh, fmt):
            break
        good.append(data)
    if not good:
        return False
    hdr = struct.pack("<4sIIIIIII44xII4s20xI16x", b"DDS ", 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000, h, w,
                      len(good[0]), 0, len(good), 32, 0x4, DXT[fmt], 0x1000 | 0x400000 | 0x8)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(hdr)
        for data in good:
            f.write(data)
    return True


def safe(name):
    return "".join(c if c.isalnum() or c in "._-" else "_" for c in name)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True, help="the pack: its .7z, or the folder holding its Textures")
    ap.add_argument("--game", default=os.path.join(KIT, "game"), help="the extracted Xbox game (default <install>/game)")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    xbox_dir = os.path.join(a.game, "Textures")
    if not os.path.isdir(xbox_dir):
        fail("The game's Textures folder is missing: " + xbox_dir)
    out = os.path.abspath(a.out)
    tmp = None
    src = a.src
    if os.path.isfile(src):
        step("Unpacking the pack's textures")
        tmp = out + ".unpack"
        if os.path.isdir(tmp):
            shutil.rmtree(tmp)
        os.makedirs(tmp)
        tar = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32", "tar.exe")
        if subprocess.run([tar, "-xf", src, "-C", tmp, "--include", "*.utx"], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE).returncode:
            fail("Could not unpack " + src + " (is it the SWRC Reskin-Remaster .7z?)")
        src = tmp
    pc_files = {}
    for root, _dirs, files in os.walk(src):
        for f in files:
            if f.lower().endswith(".utx"):
                pc_files.setdefault(f.lower(), os.path.join(root, f))
    if not pc_files:
        fail("No texture packages (.utx) in " + a.src)
    step(f"Converting {len(pc_files)} texture packages")
    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(out)
    lines, done, same, other, missing = [], 0, 0, 0, 0
    for k, (lname, pc_path) in enumerate(sorted(pc_files.items())):
        print(f"progress {5 + 90 * k // len(pc_files)}", flush=True)
        xb_path = next((os.path.join(xbox_dir, f) for f in os.listdir(xbox_dir) if f.lower() == lname), None)
        if not xb_path:
            print(f"skip {lname}: not in the Xbox game", flush=True)
            continue
        try:
            xb, pc = Package(xb_path).textures(), Package(pc_path).textures()
        except Exception as e:
            print(f"skip {lname}: {e}", flush=True)
            continue
        pkg = os.path.splitext(os.path.basename(xb_path))[0]
        n0 = len(lines)
        for path, (pfmt, pmips) in pc.items():
            x = xb.get(path)
            if not x or not x[1] or not pmips:
                missing += 1
                continue
            xfmt, xmips = x
            xw, xh, xdata = xmips[0]
            if pfmt not in DXT:
                other += 1
                continue
            if (pmips[0][0], pmips[0][1]) == (xw, xh) and pmips[0][2] == xdata:
                same += 1   # unchanged by the pack: still worth it, the game uploads a smaller level (below)
            # The Xbox game does not upload level 0 of most textures (it starts one level down, to save memory),
            # so every level the game may start at gets a line; the CRC tells them apart.
            keys = [(zlib.crc32(d), w, h) for w, h, d in xmips if w >= 32 and h >= 32
                    and not ((w, h) == pmips[0][:2] and d == pmips[0][2])]
            if not keys:
                continue
            rel = os.path.join(pkg, safe(path) + ".dds")
            if write_dds(os.path.join(out, rel), pfmt, pmips):
                lines += [f"{c:08x} {w} {h} {rel.replace(os.sep, '/')}" for c, w, h in keys]
                done += 1
        print(f"{pkg}: {len(lines) - n0} levels", flush=True)
    with open(os.path.join(out, "index.txt"), "w", newline="\n") as f:
        f.write("# Project Delta texture pack index: <crc32 of the Xbox level 0> <xbox w> <xbox h> <dds>\n")
        f.write("\n".join(lines) + "\n")
    if tmp:
        shutil.rmtree(tmp, ignore_errors=True)
    print("progress 100", flush=True)
    step(f"Done: {done} textures ({same} unchanged, {other} in other formats, {missing} not in the Xbox game)")


if __name__ == "__main__":
    main()
