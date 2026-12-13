# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Second step after capture_thumbs.sh (needs numpy + Pillow): turn the viewer's own
# two-view atlas captures into the browser's view-pair thumbnails.
#
#   python3 make_thumbs.py <capture_dir> <out_dir> <stem> [...]
#   python3 make_thumbs.py --measure <capture_dir> <stem> [...]
#
# For each stem it reads <capture_dir>/<stem>.png (the atlas, two views side by side, the
# model on its tinted backdrop wall: the frame the viewer shows) and <stem>_mask.png (the
# same frame with DXR_MODELVIEWER_BACKDROP_TINT=neutral; only the wall differs, so the two
# give the silhouette exactly). It crops both views with ONE square box (the union of the
# two silhouettes x MARGIN, so the model fills about 90 % and the display plane stays at
# zero disparity), applies a mild grade (SATURATION, CONTRAST), and writes
# <out_dir>/<stem>_2x1.png: 1024 x 512, view 0 (the left image) in the left half, view 1
# in the right. The browser's 2D page shows the left half.
#
# --measure prints, per stem, the fill, the margin left to the tile's edge, and the
# disparity across the model (block matching inside the silhouette) as a fraction of the
# thumbnail's width: positive = behind the glass, negative = in front of it.
import os, sys

import numpy as np
from PIL import Image, ImageEnhance, ImageFilter

SIDE = 512
MARGIN = 1.12   # the box = the silhouette's larger side x this (the model fills ~89 %)
# A mild grade, the same on both views (so the depth is untouched): at tile size the
# viewer's own frame reads a little flat, so a thumbnail gets +12 % saturation and +6 %
# contrast. The model and wall stay the viewer's; only this small lift is added.
SATURATION = 1.12
CONTRAST = 1.06


def load(p):
    return np.asarray(Image.open(p).convert('RGB')).astype(np.float32)


def views(a):
    w = a.shape[1] // 2
    return a[:, :w], a[:, w:2 * w]


def silhouette(a, b):
    m = np.abs(a - b).max(-1) <= 3   # only the wall differs
    mi = Image.fromarray((m * 255).astype(np.uint8)).filter(ImageFilter.MedianFilter(5))
    return np.asarray(mi) > 127


def bbox(m):
    ys, xs = np.where(m)
    return ys.min(), ys.max() + 1, xs.min(), xs.max() + 1


def box_for(m0, m1):
    y0, y1, x0, x1 = bbox(m0 | m1)
    side = int(round(max(y1 - y0, x1 - x0) * MARGIN))
    cy, cx = (y0 + y1) / 2, (x0 + x1) / 2
    top, left = int(round(cy - side / 2)), int(round(cx - side / 2))
    return top, left, side


def disparity(v0, v1, m0, side, block=11, maxd=80):
    g0 = v0 @ np.array([0.2126, 0.7152, 0.0722], np.float32)
    g1 = v1 @ np.array([0.2126, 0.7152, 0.0722], np.float32)
    h, w = g0.shape
    ds = []
    er = np.asarray(Image.fromarray((m0 * 255).astype(np.uint8)).filter(ImageFilter.MinFilter(block * 2 + 1))) > 127
    ys, xs = np.where(er)
    if len(ys) == 0:
        return None
    step = max(1, len(ys) // 1500)
    for y, x in zip(ys[::step], xs[::step]):
        if y < block or y >= h - block or x < block + maxd or x >= w - block - maxd:
            continue
        p = g0[y - block:y + block + 1, x - block:x + block + 1]
        if p.std() < 4:   # flat: no match to be had
            continue
        best, bd = 1e30, 0
        for d in range(-maxd, maxd + 1):
            q = g1[y - block:y + block + 1, x + d - block:x + d + block + 1]
            s = np.abs(p - q).sum()
            if s < best:
                best, bd = s, d
        ds.append(bd)
    # The atlas's view 1 minus view 0, negated: + = behind the glass (uncrossed), - = in front.
    # (Checked against DXR_MODELVIEWER_SHIFT_ANGLE: k = 1 puts the whole model in front.)
    ds = -np.array(ds, np.float32) / side
    return np.percentile(ds, [2, 50, 98])


def run(cap, stem):
    a, b = load(os.path.join(cap, stem + '.png')), load(os.path.join(cap, stem + '_mask.png'))
    (v0, v1), (n0, n1) = views(a), views(b)
    m0, m1 = silhouette(v0, n0), silhouette(v1, n1)
    top, left, side = box_for(m0, m1)
    return v0, v1, m0, m1, top, left, side


def make(cap, out, stem):
    v0, v1, m0, m1, top, left, side = run(cap, stem)
    h, w = v0.shape[:2]
    if top < 0 or left < 0 or top + side > h or left + side > w:
        sys.exit(f'{stem}: the box ({left},{top},{side}) leaves the {w}x{h} view: lower the zoom')
    halves = []
    for v in (v0, v1):
        c = Image.fromarray(np.clip(v[top:top + side, left:left + side], 0, 255).astype(np.uint8))
        halves.append(c.resize((SIDE, SIDE), Image.LANCZOS))
    pair = Image.new('RGB', (2 * SIDE, SIDE))
    pair.paste(halves[0], (0, 0))
    pair.paste(halves[1], (SIDE, 0))
    pair = ImageEnhance.Contrast(ImageEnhance.Color(pair).enhance(SATURATION)).enhance(CONTRAST)
    os.makedirs(out, exist_ok=True)
    pair.save(os.path.join(out, stem + '_2x1.png'), optimize=True)
    print(f'{stem}_2x1.png: box {side}px at ({left},{top}) of {w}x{h}')


def measure(cap, stem):
    v0, v1, m0, m1, top, left, side = run(cap, stem)
    h, w = v0.shape[:2]
    y0, y1, x0, x1 = bbox(m0 | m1)
    edge = min(y0, x0, h - y1, w - x1)
    d = disparity(v0, v1, m0, side)
    room = min(top, left, h - top - side, w - left - side)
    ds = 'n/a' if d is None else f'p2 {d[0]*100:+.1f}%  p50 {d[1]*100:+.1f}%  p98 {d[2]*100:+.1f}%'
    print(f'{stem:28s} box {side:4d}px (room {room:+4d})  edge gap {edge:3d}px  disparity {ds}')


if __name__ == '__main__':
    if sys.argv[1] == '--measure':
        for s in sys.argv[3:]:
            measure(sys.argv[2], s)
    else:
        for s in sys.argv[3:]:
            make(sys.argv[1], sys.argv[2], s)
