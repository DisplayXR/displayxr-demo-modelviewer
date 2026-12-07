# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Second step after render_thumbs.py (needs numpy + Pillow): crop each transparent
# render to its subject (alpha bbox + margin, square), put it on the backdrop wall the
# viewer draws behind that model (backdrop_tint.py: the model's tint, docs/backdrop.md:
# the glow, 2 x tint x (0.30 + 0.20 exp(-r^2 / 2 sigma^2)), sigma 0.85 display heights,
# the tile taken as one display height), and write a 512x512 PNG.
#
#   python3 frame_thumbs.py <raw_dir> <out_dir> <model.glb> [...]
# The model list gives each render (raw_dir/<stem>.png) its tint; a render with no
# model listed gets the neutral tint.
import os, sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from backdrop_tint import tint  # noqa: E402

SIDE = 512
SIGMA = 0.85


def wall(rgb):
    y, x = np.mgrid[0:SIDE, 0:SIDE].astype(np.float64)
    r2 = ((x + 0.5) / SIDE - 0.5) ** 2 + ((y + 0.5) / SIDE - 0.5) ** 2
    glow = 0.30 + 0.20 * np.exp(-r2 / (2 * SIGMA * SIGMA))
    img = np.clip(2.0 * np.array(rgb)[None, None, :] * glow[..., None], 0, 1)
    return Image.fromarray(np.round(img * 255).astype(np.uint8), 'RGB').convert('RGBA')


src, dst, models = sys.argv[1], sys.argv[2], sys.argv[3:]
tints = {os.path.splitext(os.path.basename(m))[0]: tint(m) for m in models}
os.makedirs(dst, exist_ok=True)
for f in sorted(os.listdir(src)):
    if not f.endswith('.png'):
        continue
    stem = os.path.splitext(f)[0]
    im = Image.open(os.path.join(src, f)).convert('RGBA')
    x0, y0, x1, y1 = im.getchannel('A').point(lambda a: 255 if a > 8 else 0).getbbox()
    side = max(x1 - x0, y1 - y0) * 1.18
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    box = (int(cx - side / 2), int(cy - side / 2), int(cx + side / 2), int(cy + side / 2))
    subject = im.crop(box).resize((SIDE, SIDE), Image.LANCZOS)
    rgb = tints.get(stem, [0.5, 0.5, 0.5])
    tile = wall(rgb)
    tile.alpha_composite(subject)
    tile.convert('RGB').save(os.path.join(dst, f), optimize=True)
    print(f, 'tint sRGB %.2f %.2f %.2f' % tuple(rgb), box)
