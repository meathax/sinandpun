"""Turn SIN_SCENEFX_DUMP raw pairs into before/after PNGs.

Usage: python tools/scenefx_compare.py <dir> [--crop x,y,w,h] [--scale S]
Writes <dir>/cmp-<frame>.png: top = Scene FX input (after GI), bottom = output, same frame.
"""
import argparse, re
from pathlib import Path
import numpy as np
from PIL import Image

PAT = re.compile(r"-(\d+)-(in|out)-(\d+)x(\d+)-f(\d+)\.raw$")
BGRA = {23, 24, 0x17, 0x18}  # wgpu BGRA8Unorm / BGRA8UnormSrgb enum values


def load(path, w, h, fmt):
    a = np.fromfile(path, np.uint8).reshape(h, w, 4)[..., :3]
    return a[..., ::-1] if fmt in BGRA else a


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--crop")
    ap.add_argument("--scale", type=float, default=0.5)
    a = ap.parse_args()
    frames = {}
    for f in Path(a.dir).glob("*.raw"):
        m = PAT.search(f.name)
        if m:
            frames.setdefault(int(m[1]), {})[m[2]] = (f, int(m[3]), int(m[4]), int(m[5]))
    for n, pair in sorted(frames.items()):
        if "in" not in pair or "out" not in pair:
            continue
        imgs = [load(*pair[k]) for k in ("in", "out")]
        if a.crop:
            x, y, cw, ch = map(int, a.crop.split(","))
            imgs = [i[y:y + ch, x:x + cw] for i in imgs]
        im = Image.fromarray(np.concatenate(imgs, 0))
        if a.scale != 1:
            im = im.resize((int(im.width * a.scale), int(im.height * a.scale)), Image.LANCZOS)
        out = Path(a.dir) / f"cmp-{n}.png"
        im.save(out)
        d = np.abs(imgs[0].astype(int) - imgs[1].astype(int)).mean()
        print(out.name, f"mean abs diff {d:.2f}")


if __name__ == "__main__":
    main()
