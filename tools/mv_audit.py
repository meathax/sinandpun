"""Motion-vector audit: warp DLSS input frame N-1 by frame N's vectors and measure reprojection error.

Capture: run with SIN_DLSS_CAPTURE_MOTION=<dir>/<prefix> (DLSS active). dlss.cpp writes, every 120 frames, two
consecutive DLSS inputs: <prefix>-<frame>-<W>x<H>-j<jx><jy>.rgba8 (colour) and .rg16f (motion, render pixels,
previous minus current, jitter-free).

Usage: python tools/mv_audit.py <dir> [--png out.png] [--pairs N]
Per pair it reports, over pixels whose colour changed between the frames (the only pixels where vectors matter):
  zero  = mean |cur - prev(p)|            (what zero vectors give)
  mv    = mean |cur - prev(p + mv)|       (what the engine vectors give)
  best  = mean of min over a +-R search    (an oracle lower bound for any per-pixel vector)
  hole% = changed pixels with mv == 0 that a nonzero integer shift explains far better (missing vectors)
  bad%  = changed pixels where the engine vector is much worse than zero (wrong vectors)
"""
import argparse, re, sys
from pathlib import Path
import numpy as np

PAT = re.compile(r"-(\d+)-(\d+)x(\d+)-j([+-][\d.]+)([+-][\d.]+)\.(rgba8|rg16f)$")


def load(dirpath):
    frames = {}
    for f in Path(dirpath).iterdir():
        m = PAT.search(f.name)
        if not m:
            continue
        n, w, h = int(m[1]), int(m[2]), int(m[3])
        e = frames.setdefault(n, {"w": w, "h": h, "j": (float(m[4]), float(m[5]))})
        e[m[6]] = f
    return frames


def luma(path, w, h):
    a = np.fromfile(path, np.uint8).reshape(h, w, 4).astype(np.float32) / 255.0
    return a[..., 0] * 0.299 + a[..., 1] * 0.587 + a[..., 2] * 0.114, a[..., :3]


def motion(path, w, h):
    return np.fromfile(path, np.float16).reshape(h, w, 2).astype(np.float32)


def sample(img, x, y):
    h, w = img.shape
    x = np.clip(x, 0, w - 1.001)
    y = np.clip(y, 0, h - 1.001)
    x0 = np.floor(x).astype(np.int32)
    y0 = np.floor(y).astype(np.int32)
    fx, fy = x - x0, y - y0
    a = img[y0, x0] * (1 - fx) + img[y0, x0 + 1] * fx
    b = img[y0 + 1, x0] * (1 - fx) + img[y0 + 1, x0 + 1] * fx
    return a * (1 - fy) + b * fy


def box(e, r=2):
    # local mean of an error map (patch matching is far more robust than single pixels)
    k = 2 * r + 1
    c = np.cumsum(np.cumsum(np.pad(e, ((r + 1, r), (r + 1, r)), mode="edge"), 0), 1)
    return (c[k:, k:] - c[:-k, k:] - c[k:, :-k] + c[:-k, :-k]) / (k * k)


def audit(prev, cur, R=12):
    w, h = cur["w"], cur["h"]
    lp, _ = luma(prev["rgba8"], w, h)
    lc, rgb = luma(cur["rgba8"], w, h)
    mv = motion(cur["rg16f"], w, h)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    # Jitter: picture content is shifted by +j (render px); unjitter the current pixel, rejitter into previous.
    best_sign, best = None, None
    for s in (1.0, -1.0, 0.0):
        dj = np.array(prev["j"]) - np.array(cur["j"])
        ex = xx + mv[..., 0] + s * dj[0]
        ey = yy + mv[..., 1] + s * dj[1]
        err = np.abs(lc - sample(lp, ex, ey))
        m = err.mean()
        if best is None or m < best[0]:
            best, best_sign = (m, err), s
    err_mv = best[1]
    # Sub-pixel residual: on textured, changed pixels search +-1 px (0.25 steps) around the engine vector.
    # Exact vectors put the minimum at (0,0); a bias shows a systematic offset (jitter sign, half-pixel, lag).
    gy, gx = np.gradient(lc)
    textured = np.hypot(gx, gy) > 0.04
    dj = np.array(prev["j"]) - np.array(cur["j"])
    offs = [(ox, oy) for ox in np.arange(-1, 1.01, 0.25) for oy in np.arange(-1, 1.01, 0.25)]
    resid = np.stack([box(np.abs(lc - sample(lp, xx + mv[..., 0] + best_sign * dj[0] + ox,
                                               yy + mv[..., 1] + best_sign * dj[1] + oy)), 2) for ox, oy in offs])
    arg = resid.argmin(0)
    err_zero = np.abs(lc - lp)
    changed = box(err_zero) > 0.02
    # oracle: best integer shift per 5x5 patch within +-R (coarse grid, step 1 near 0 then 2)
    # Runs at half resolution (shift step = 2 full-res px, range +-R) and is upsampled back.
    half = lambda a: a[:h // 2 * 2:2, :w // 2 * 2:2]
    hc, hp = half(lc), half(lp)
    hh, hw = hc.shape
    r2 = R // 2
    oh = np.full((hh, hw), np.inf, np.float32)
    hpp = np.pad(hp, r2, mode="edge")
    for dy in range(-r2, r2 + 1):
        for dx in range(-r2, r2 + 1):
            np.minimum(oh, box(np.abs(hc - hpp[r2 + dy:r2 + dy + hh, r2 + dx:r2 + dx + hw]), 1), out=oh)
    oracle = np.repeat(np.repeat(oh, 2, 0), 2, 1)
    oracle = np.pad(oracle, ((0, h - oracle.shape[0]), (0, w - oracle.shape[1])), mode="edge")
    bm, bz = box(err_mv), box(err_zero)
    sel = textured & (box(err_zero) > 0.02)
    o = np.array(offs)[arg[sel]] if sel.any() else np.zeros((1, 2))
    centred = (np.abs(o).max(1) <= 0.25).mean() * 100
    zero_mv = (np.abs(mv[..., 0]) < 1e-4) & (np.abs(mv[..., 1]) < 1e-4)
    hole = changed & zero_mv & (oracle < 0.35 * bz)
    bad = changed & ~zero_mv & (bm > 1.5 * bz + 0.01)
    n = max(1, changed.sum())
    return dict(frame=None, sign=best_sign, changed=changed.mean() * 100, zero=bz[changed].mean(),
                mv=bm[changed].mean(), best=oracle[changed].mean(), hole=hole.sum() / n * 100,
                bad=bad.sum() / n * 100, zeromv=(zero_mv & changed).sum() / n * 100,
                centred=centred, bias=o.mean(0),
                maps=(rgb, mv, hole, bad, bm, bz))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--png")
    ap.add_argument("--pairs", type=int, default=12)
    ap.add_argument("--frames", type=int, nargs="*", help="only these (current) frame numbers")
    a = ap.parse_args()
    fr = load(a.dir)
    pairs = [(n - 1, n) for n in sorted(fr) if n - 1 in fr and "rg16f" in fr[n] and "rgba8" in fr[n - 1]
             and (not a.frames or n in a.frames)][:a.pairs]
    rows, tiles = [], []
    print(f"{'frame':>6} {'chg%':>5} {'zero':>6} {'mv':>6} {'oracle':>6} {'mv0%':>5} {'hole%':>6} {'bad%':>5} sign "
          f"{'cent%':>5} bias")
    for p, c in pairs:
        r = audit(fr[p], fr[c])
        rows.append(r)
        print(f"{c:>6} {r['changed']:5.1f} {r['zero']:6.4f} {r['mv']:6.4f} {r['best']:6.4f} {r['zeromv']:5.1f} "
              f"{r['hole']:6.2f} {r['bad']:5.2f} {r['sign']:+.0f}   {r['centred']:5.1f} "
              f"{r['bias'][0]:+.2f},{r['bias'][1]:+.2f}")
        if a.png and len(tiles) < 6 and (r["changed"] > 5 or a.frames):
            rgb, mv, hole, bad, bm, bz = r["maps"]
            vis = rgb.copy() * 0.6
            vis[hole] = [1, 0, 1]      # magenta: missing vectors
            vis[bad] = [1, 0.5, 0]     # orange: wrong vectors
            mag = np.clip(np.hypot(mv[..., 0], mv[..., 1]) / 16, 0, 1)
            mvis = np.stack([np.clip(mv[..., 0] / 16 + .5, 0, 1), np.clip(mv[..., 1] / 16 + .5, 0, 1), mag], -1)
            tiles.append(np.concatenate([rgb, vis, mvis], 1))
    if rows:
        k = lambda key: np.mean([r[key] for r in rows if r["changed"] > 1] or [0])
        print(f"MEAN   zero={k('zero'):.4f} mv={k('mv'):.4f} oracle={k('best'):.4f} mv0%={k('zeromv'):.1f} "
              f"hole%={k('hole'):.2f} bad%={k('bad'):.2f}")
    if a.png and tiles:
        from PIL import Image
        img = np.concatenate(tiles, 0)
        im = Image.fromarray((np.clip(img, 0, 1) * 255).astype(np.uint8))
        im.thumbnail((2400, 2400))
        im.save(a.png)
        print("wrote", a.png)


if __name__ == "__main__":
    sys.exit(main())
