"""Download NVIDIA's DLSS and Reflex files into an installed game (what the launcher runs when the player picks a
DLSS or Reflex setting).

usage: python -I tools/nvget.py --out <install dir>/nvidia
  -> that folder: NVIDIA Streamline (sl.*.dll, with its DLSS and Reflex parts) and the DLSS model (nvngx_dlss.dll),
     the folder the game loads them from (runtime/src/sl_up.cpp).

The files are NVIDIA's own signed builds, under NVIDIA's licence (LICENSE texts are written next to them): they are
not part of Project Delta and are not in its installer. They are taken straight out of NVIDIA's Streamline SDK
release on NVIDIA's GitHub: only the wanted files are read out of the 276 MB zip (HTTP range requests, about 36 MB),
each is checked against its size and SHA-256 below before it is put in place. A file that is already there and right
is kept, so the second run is quick.
Progress lines start with "## " or "progress <percent>", a failure with "ERROR: " (the launcher shows them). index.txt is
written last: it tells the launcher that everything is there. A newer Streamline release needs its URL, sizes and SHA-256 here.
"""
import argparse
import hashlib
import io
import os
import sys
import time
import urllib.error
import urllib.request
import zipfile

VERSION = "2.14.16"
URL = "https://github.com/NVIDIA-RTX/Streamline/releases/download/v%s/streamline-sdk-v%s.zip" % (VERSION, VERSION)
ZIP_SIZE = 276016170
# name in the zip -> (size, SHA-256)
FILES = {
    "bin/x64/sl.interposer.dll": (652928, "b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf"),
    "bin/x64/sl.common.dll": (843904, "38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75"),
    "bin/x64/sl.dlss.dll": (422016, "18871eea87c90345da97d8109faa81ea7d5840e8d99b51b55b0e46cfa177f84e"),
    "bin/x64/nvngx_dlss.dll": (58956912, "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e"),
    "bin/x64/sl.reflex.dll": (388736, "443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122"),      # NVIDIA Reflex
    "bin/x64/sl.pcl.dll": (360064, "5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770"),
    "bin/x64/sl.dlss_g.dll": (637056, "3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f"),     # DLSS Frame Generation
    "bin/x64/nvngx_dlssg.dll": (7506544, "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7"),
}
TEXTS = ("license.txt", "bin/x64/nvngx_dlss.license.txt", "bin/x64/reflex.license.txt")   # NVIDIA's licence texts, kept next to the files
BY_HAND = ("Get streamline-sdk-v%s.zip in a browser from https://github.com/NVIDIA-RTX/Streamline/releases and copy "
           "the files of its bin\\x64 folder into the game's nvidia folder." % VERSION)


def step(msg):
    print("## " + msg, flush=True)


def fail(msg):
    print("ERROR: " + msg, flush=True)
    sys.exit(1)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


class RemoteFile(io.RawIOBase):
    """The zip on the server as a read-only file: every read is an HTTP range request (4 MB at a time, kept)."""
    BLOCK = 4 << 20

    def __init__(self, url, size):
        self.url, self.size, self.pos, self.at, self.buf, self.got = url, size, 0, 0, b"", 0

    def seekable(self):
        return True

    def readable(self):
        return True

    def tell(self):
        return self.pos

    def seek(self, off, whence=0):
        self.pos = off if whence == 0 else self.pos + off if whence == 1 else self.size + off
        return self.pos

    def fetch(self, start, n):
        end = min(start + n, self.size) - 1
        for attempt in range(5):
            try:
                req = urllib.request.Request(self.url, headers={"Range": "bytes=%d-%d" % (start, end), "User-Agent": "delta-nvget"})
                with urllib.request.urlopen(req, timeout=60) as r:
                    if r.status != 206:
                        fail("NVIDIA's download server did not send a part of the file (HTTP %d). %s" % (r.status, BY_HAND))
                    data = r.read()
                if len(data) == end - start + 1:
                    self.got += len(data)
                    return data
            except (urllib.error.URLError, OSError, TimeoutError) as e:
                err = e
            else:
                err = "short answer"
            time.sleep(2 + 2 * attempt)
        fail("The download from NVIDIA's GitHub failed (%s). Check the internet connection and try again. %s" % (err, BY_HAND))

    def readinto(self, b):
        n = min(len(b), self.size - self.pos)
        if n <= 0:
            return 0
        if not (self.at <= self.pos and self.pos + n <= self.at + len(self.buf)):
            self.at = self.pos
            self.buf = self.fetch(self.pos, max(n, self.BLOCK))
        o = self.pos - self.at
        b[:n] = self.buf[o:o + n]
        self.pos += n
        return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)

    want = []
    for name, (size, digest) in FILES.items():
        path = os.path.join(out, os.path.basename(name))
        if not (os.path.isfile(path) and os.path.getsize(path) == size and sha256(path) == digest):
            want.append(name)
    if want:
        step("asking NVIDIA's GitHub for the file list")
        remote = RemoteFile(URL, ZIP_SIZE)
        try:
            z = zipfile.ZipFile(io.BufferedReader(remote, 1 << 16))
        except zipfile.BadZipFile:
            fail("NVIDIA's download is not the zip that was expected. " + BY_HAND)
        names = set(z.namelist())
        total, got = sum(FILES[n][0] for n in want), 0
        for name in want:
            base = os.path.basename(name)
            size, digest = FILES[name]
            if name not in names or z.getinfo(name).file_size != size:
                fail("%s in NVIDIA's download is not the file that was expected. %s" % (base, BY_HAND))
            step("downloading %s (%.1f MB)" % (base, z.getinfo(name).compress_size / 1e6))
            tmp = os.path.join(out, base + ".part")
            h = hashlib.sha256()
            with z.open(name) as src, open(tmp, "wb") as dst:
                for block in iter(lambda: src.read(1 << 20), b""):
                    h.update(block)
                    dst.write(block)
                    got += len(block)
                    print("progress %d" % (got * 99 // total), flush=True)
            if h.hexdigest() != digest:
                os.remove(tmp)
                fail("%s did not arrive whole (wrong checksum). Try again. %s" % (base, BY_HAND))
            os.replace(tmp, os.path.join(out, base))
        for name in TEXTS:                                       # small, not checked: only texts
            if name in names:
                with open(os.path.join(out, "NVIDIA " + os.path.basename(name)), "wb") as f:
                    f.write(z.read(name))
    with open(os.path.join(out, "index.txt"), "w", encoding="utf-8") as f:
        f.write("These files are NVIDIA's own (NVIDIA Streamline %s and NVIDIA DLSS), downloaded from\n%s\n"
                "They are under NVIDIA's licences (the NVIDIA *.txt files here) and are not part of Project Delta.\n"
                "Delete this folder to remove them: the game then uses AMD FSR 3 where DLSS was set, and runs without Reflex.\n" % (VERSION, URL))
    print("DONE: nvidia %d" % len(FILES), flush=True)


if __name__ == "__main__":
    main()
