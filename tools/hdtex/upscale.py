"""4x super-resolution of one texture at a time, for tools/hdtex/make_pack.py (the core comes from Project Gauntlet's HD pack).

  - colour under cut-out texels is filled from the nearest visible ones (no dark or key-colour fringe);
  - each axis is padded by wrapping only when the texture tiles on it, else by mirroring: tiles stay seamless, and
    characters, signs and sky panels get no bleed from the opposite edge. Never by repeating the edge texel: the
    streaks shift the model's image-wide channel attention and it draws worm patterns over the WHOLE texture;
  - slow drift of colour and brightness against the source is taken out. Only the low frequencies are corrected: the
    Xbox textures are DXT-compressed, and matching them texel by texel would bring their 4x4 blocks back;
  - alpha is a mask in this game (glow, gloss, cut-out), never drawn by the model as colour: see up_alpha().
Needs torch (CUDA), spandrel, numpy, Pillow.
"""
import numpy as np
import torch
import torch.nn.functional as F
from PIL import Image
from spandrel import ModelLoader

PAD = 16


def fill_cutout(rgb, a):
    """Push visible colour into the empty texels (repeated 3x3 dilation), so the model sees no colour edge there."""
    vis = (a > 0.02).astype(np.float32)
    if vis.all() or not vis.any():
        return rgb
    col, w = rgb * vis[..., None], vis.copy()
    for _ in range(max(rgb.shape[:2])):
        if w.min() > 0:
            break
        cs, ws = np.zeros_like(col), np.zeros_like(w)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                cs += np.roll(col, (dy, dx), (0, 1))
                ws += np.roll(w, (dy, dx), (0, 1))
        new = (w == 0) & (ws > 0)
        col[new] = cs[new] / ws[new][:, None]
        w[new] = 1
    return col


def tiles(img, axis):
    """True when the wrap seam on this axis is about as smooth as the neighbouring rows / columns."""
    x = np.moveaxis(img, axis, 0)
    seam = np.abs(x[0] - x[-1]).mean()
    inner = 0.5 * (np.abs(x[0] - x[1]).mean() + np.abs(x[-1] - x[-2]).mean())
    return seam <= inner * 2.0 + 0.012


def pad(img, wy, wx, n=PAD):
    img = np.pad(img, ((n, n), (0, 0), (0, 0)), 'wrap' if wy else 'reflect')
    return np.pad(img, ((0, 0), (n, n), (0, 0)), 'wrap' if wx else 'reflect')


def blur(img, sigma, wy, wx):
    r = int(sigma * 3 + 0.5)
    k = torch.exp(-0.5 * (torch.arange(-r, r + 1).float() / sigma) ** 2)
    k = (k / k.sum()).cuda()
    t = torch.from_numpy(pad(img, wy, wx, r)).cuda().permute(2, 0, 1)[:, None]
    t = F.conv2d(F.conv2d(t, k.view(1, 1, -1, 1)), k.view(1, 1, 1, -1))
    return t[:, 0].permute(1, 2, 0).cpu().numpy()


class Upscaler:
    def __init__(self, path, tile=256):
        self.m = ModelLoader().load_from_file(path)
        self.scale, self.tile = self.m.scale, tile
        self.m.cuda().eval()
        self.amp = self.m.supports_bfloat16

    @torch.inference_mode()
    def _run(self, t):
        with torch.autocast('cuda', torch.bfloat16, enabled=self.amp):
            o = self.m(t)
        return o.float().clamp(0, 1)

    def run(self, img):
        """img: float32 HxWx3 0..1 -> HxWx3 at the model's scale; large images in overlapping pieces."""
        h, w = img.shape[:2]
        s, n, ov = self.scale, self.tile, 32
        t = torch.from_numpy(np.ascontiguousarray(img)).permute(2, 0, 1)[None].float().cuda()
        if max(h, w) <= n + 2 * PAD:
            return self._run(t)[0].permute(1, 2, 0).cpu().numpy()
        out = np.zeros((h * s, w * s, 3), np.float32)
        wt = np.zeros((h * s, w * s, 1), np.float32)

        def starts(size):
            return [0] if size <= n else list(range(0, size - n, n - ov)) + [size - n]

        def ramp(size, first, last):
            r = np.ones(size * s, np.float32)
            f = (np.arange(ov * s) + 0.5) / (ov * s)
            if not first:
                r[:ov * s] = f
            if not last:
                r[-ov * s:] = f[::-1]
            return r
        for y in starts(h):
            for x in starts(w):
                p = t[:, :, y:y + n, x:x + n]
                ph, pw = p.shape[2:]
                o = self._run(p)[0].permute(1, 2, 0).cpu().numpy()
                m = (ramp(ph, y == 0, y + ph == h)[:, None] * ramp(pw, x == 0, x + pw == w)[None])[..., None] + 1e-4
                out[y * s:(y + ph) * s, x * s:(x + pw) * s] += o * m
                wt[y * s:(y + ph) * s, x * s:(x + pw) * s] += m
        return out / wt

    def up(self, img, wy, wx, sigma=3.0):
        s = self.scale
        o = self.run(pad(img, wy, wx))[PAD * s:-PAD * s, PAD * s:-PAD * s]
        h, w = img.shape[:2]
        d = blur(img - o.reshape(h, s, w, s, 3).mean((1, 3)), sigma, wy, wx)
        du = torch.from_numpy(pad(d, wy, wx, 4)).permute(2, 0, 1)[None]
        du = F.interpolate(du, scale_factor=s, mode='bicubic', align_corners=False)[0].permute(1, 2, 0).numpy()
        return np.clip(o + du[4 * s:-4 * s, 4 * s:-4 * s], 0, 1)


def up_alpha(a, wy, wx, cutout, s=4):
    """Lanczos, no model. A cut-out (fence, leaf: nearly all texels 0 or 1) gets its edge ramp tightened again."""
    p = pad(a[..., None], wy, wx, 8)[..., 0]
    im = Image.fromarray(p.astype(np.float32)).resize((p.shape[1] * s, p.shape[0] * s), Image.LANCZOS)
    o = np.asarray(im, np.float32)
    if cutout:
        o = blur(np.repeat(o[..., None], 3, 2), 1.5, False, False)[..., 0]
        o = np.clip((o - 0.5) * 2.5 + 0.5, 0, 1)
    return np.clip(o[8 * s:-8 * s, 8 * s:-8 * s], 0, 1)
