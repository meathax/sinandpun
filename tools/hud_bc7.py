"""Convert large HD HUD PNGs to BC7 (mode 6) DDS with a full mip chain.

Large RGBA PNGs decode to tens of MB each and are created/uploaded mid-gameplay (25-40 ms hitches).
BC7 is 4x smaller, needs no CPU mip generation and looks near-identical for HUD art.

  python tools/hud_bc7.py [--dir assets-local/hd_hud] [--min-side 1024] [--verify]

Run with a Python that has torch+CUDA (D:/Arcade/AI/comfyui/venv/Scripts/python.exe).
Original PNGs are moved to <dir>_src/ (masters); rerunning from masters: --from-src.
"""
import argparse, os, shutil, struct, sys
import numpy as np, torch
from PIL import Image

dev = 'cuda' if torch.cuda.is_available() else 'cpu'
W16 = torch.tensor([0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64], dtype=torch.float32)


def _blocks(img):
    H, W, C = img.shape
    return img.reshape(H // 4, 4, W // 4, 4, C).permute(0, 2, 1, 3, 4).reshape(-1, 16, C)


def _quant(e):
    """float (N,4) -> 8-bit endpoint ints with one shared p-bit per endpoint (7 bits + p)."""
    best = None
    wgt = torch.tensor([1.0, 1.0, 1.0, 8.0], device=e.device)
    for p in (0, 1):
        q = torch.round((e - p) / 2).clamp(0, 127)
        v = q * 2 + p
        err = (((v - e) ** 2) * wgt).sum(1)
        if best is None:
            best = (v, err, torch.full_like(err, p))
        else:
            better = err < best[1]
            best = (torch.where(better[:, None], v, best[0]), torch.where(better, err, best[1]),
                    torch.where(better, torch.full_like(err, p), best[2]))
    return best[0], best[2]


def _palette(v0, v1):
    w = W16.to(v0.device)
    return torch.floor(((64 - w)[None, :, None] * v0[:, None, :] + w[None, :, None] * v1[:, None, :] + 32) / 64)


def _assign(x, pal):
    best_e = torch.full(x.shape[:2], 1e30, device=x.device)
    best_i = torch.zeros(x.shape[:2], dtype=torch.long, device=x.device)
    for k in range(16):
        d = ((x - pal[:, k:k + 1, :]) ** 2).sum(-1)
        b = d < best_e
        best_e = torch.where(b, d, best_e)
        best_i = torch.where(b, torch.full_like(best_i, k), best_i)
    return best_i, best_e.sum(1)


@torch.inference_mode()
def bc7_mode6(x):
    """x (N,16,4) float 0..255 -> (N,16) uint8 BC7 blocks."""
    N = x.shape[0]
    m = x.mean(1, keepdim=True)
    xc = x - m
    cov = xc.transpose(1, 2) @ xc
    v = torch.ones(N, 4, device=x.device) + torch.tensor([0.1, 0.0, -0.1, 0.05], device=x.device)
    for _ in range(12):
        v = (cov @ v[:, :, None])[:, :, 0]
        v = v / (v.norm(dim=1, keepdim=True) + 1e-9)
    t = (xc * v[:, None, :]).sum(-1)
    e0 = (m[:, 0, :] + v * t.min(1).values[:, None]).clamp(0, 255)
    e1 = (m[:, 0, :] + v * t.max(1).values[:, None]).clamp(0, 255)
    best_err = torch.full((N,), 1e30, device=x.device)
    bv0 = torch.zeros(N, 4, device=x.device); bv1 = bv0.clone(); bp0 = torch.zeros(N, device=x.device); bp1 = bp0.clone()
    bidx = torch.zeros(N, 16, dtype=torch.long, device=x.device)
    wtab = (W16 / 64).to(x.device)
    for _ in range(4):
        v0, p0 = _quant(e0); v1, p1 = _quant(e1)
        idx, err = _assign(x, _palette(v0, v1))
        better = err < best_err
        best_err = torch.where(better, err, best_err)
        bv0 = torch.where(better[:, None], v0, bv0); bv1 = torch.where(better[:, None], v1, bv1)
        bp0 = torch.where(better, p0, bp0); bp1 = torch.where(better, p1, bp1)
        bidx = torch.where(better[:, None], idx, bidx)
        w1 = wtab[idx]; w0 = 1 - w1
        a = (w0 * w0).sum(1); b = (w0 * w1).sum(1); c = (w1 * w1).sum(1)
        det = a * c - b * b; ok = det.abs() > 1e-6
        px0 = (w0[:, :, None] * x).sum(1); px1 = (w1[:, :, None] * x).sum(1)
        n0 = (c[:, None] * px0 - b[:, None] * px1) / det.clamp(min=1e-6)[:, None]
        n1 = (a[:, None] * px1 - b[:, None] * px0) / det.clamp(min=1e-6)[:, None]
        e0 = torch.where(ok[:, None], n0, e0).clamp(0, 255); e1 = torch.where(ok[:, None], n1, e1).clamp(0, 255)
    # anchor (pixel 0) index must have its top bit clear: swap endpoints and invert indices otherwise
    sw = bidx[:, 0] >= 8
    v0 = torch.where(sw[:, None], bv1, bv0).long(); v1 = torch.where(sw[:, None], bv0, bv1).long()
    p0 = torch.where(sw, bp1, bp0).long(); p1 = torch.where(sw, bp0, bp1).long()
    idx = torch.where(sw[:, None], 15 - bidx, bidx)
    bits = torch.zeros(N, 128, dtype=torch.uint8, device=x.device)
    bits[:, 6] = 1
    pos = 7
    for ch in range(4):
        for ev in (v0, v1):
            q = ev[:, ch] >> 1
            for j in range(7):
                bits[:, pos + j] = ((q >> j) & 1).to(torch.uint8)
            pos += 7
    bits[:, pos] = p0.to(torch.uint8); bits[:, pos + 1] = p1.to(torch.uint8); pos += 2
    for px in range(16):
        nb = 3 if px == 0 else 4
        for j in range(nb):
            bits[:, pos + j] = ((idx[:, px] >> j) & 1).to(torch.uint8)
        pos += nb
    assert pos == 128
    pw = (2 ** torch.arange(8, device=x.device)).to(torch.int32)
    return (bits.reshape(N, 16, 8).to(torch.int32) * pw).sum(-1).to(torch.uint8), best_err


def _pad4(t):
    H, W = t.shape[:2]; ph = (-H) % 4; pw = (-W) % 4
    if ph or pw:
        t = torch.nn.functional.pad(t.permute(2, 0, 1)[None], (0, pw, 0, ph), mode='replicate')[0].permute(1, 2, 0)
    return t


def mips(t):
    """alpha-weighted box filter chain down to 1x1 (matches the runtime's CPU mip generation)."""
    out = [t]
    f = lambda z: torch.nn.functional.avg_pool2d(z.permute(2, 0, 1)[None], 2)[0].permute(1, 2, 0)
    while out[-1].shape[0] > 1 or out[-1].shape[1] > 1:
        c = out[-1]; H, W = c.shape[:2]
        if (H % 2 and H > 1) or (W % 2 and W > 1) or H == 1 or W == 1:
            ph = 1 if (H % 2) else 0; pw = 1 if (W % 2) else 0
            c = torch.nn.functional.pad(c.permute(2, 0, 1)[None], (0, pw, 0, ph), mode='replicate')[0].permute(1, 2, 0)
        a = c[:, :, 3:]; p = c[:, :, :3] * a
        ps, asum = f(p), f(a)
        col = torch.where(asum > 1e-3, ps / asum.clamp(min=1e-3), f(c[:, :, :3]))
        out.append(torch.cat([col, asum], 2))
    return out


def encode_file(src, dst):
    img = np.array(Image.open(src).convert('RGBA'))
    t = torch.from_numpy(img).to(dev).float()
    H, W = t.shape[:2]
    levels = mips(t); data = []; sse = 0.0
    for i, m in enumerate(levels):
        blk, err = bc7_mode6(_blocks(_pad4(torch.round(m).clamp(0, 255))))
        if i == 0:
            sse = float(err.sum())
        data.append(blk.cpu().numpy().tobytes())
    top = max(1, (W + 3) // 4) * max(1, (H + 3) // 4) * 16
    hdr = struct.pack('<4sIIIIIII44sII4sIIIIIIIIII', b'DDS ', 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000, H, W, top,
                      0, len(levels), b'\0' * 44, 32, 4, b'DX10', 0, 0, 0, 0, 0, 0x1000 | 0x400000 | 0x8, 0, 0, 0, 0)
    hdr += struct.pack('<IIIII', 98, 3, 0, 1, 0)  # DXGI_FORMAT_BC7_UNORM, TEXTURE2D
    with open(dst, 'wb') as fh:
        fh.write(hdr); fh.write(b''.join(data))
    mse = sse / (H * W * 4)
    return 10 * np.log10(255 * 255 / max(mse, 1e-9)), img


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dir', default='assets-local/hd_hud')
    ap.add_argument('--min-side', type=int, default=1024)
    ap.add_argument('--verify', action='store_true', help='decode each DDS with Pillow and report PSNR vs the PNG')
    ap.add_argument('--from-src', action='store_true', help='re-encode from <dir>_src masters')
    a = ap.parse_args()
    srcdir = a.dir.rstrip('/\\') + '_src'
    os.makedirs(srcdir, exist_ok=True)
    work = srcdir if a.from_src else a.dir
    n = 0
    for f in sorted(os.listdir(work)):
        if not f.lower().endswith('.png'):
            continue
        p = os.path.join(work, f)
        w, h = Image.open(p).size
        if max(w, h) < a.min_side:
            continue
        dst = os.path.join(a.dir, f[:-4] + '.dds')
        psnr, img = encode_file(p, dst)
        line = f'{f} {w}x{h} psnr={psnr:.1f}dB {os.path.getsize(p) / 2**20:.1f}MB -> {os.path.getsize(dst) / 2**20:.1f}MB'
        if a.verify:
            dec = np.array(Image.open(dst).convert('RGBA')).astype(np.float64)
            mse = ((dec - img.astype(np.float64)) ** 2).mean()
            line += f' pillow_psnr={10 * np.log10(255 * 255 / max(mse, 1e-9)):.1f}dB'
        print(line, flush=True)
        if not a.from_src:
            shutil.move(p, os.path.join(srcdir, f))
        n += 1
    print(f'converted {n} textures; masters in {srcdir}')


if __name__ == '__main__':
    sys.exit(main())
