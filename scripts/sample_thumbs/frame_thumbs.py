# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Second step after render_thumbs.py (needs numpy + Pillow): crop each model's two
# transparent views to the subject with ONE box for both (the union of the two
# silhouettes + margin, square, so a point at the display plane stays put and only depth
# moves between the views), put each on the backdrop wall the viewer draws behind that
# model, and write the pair side by side.
#
#   python3 frame_thumbs.py <raw_dir> <out_dir> <model.glb> [...]
#
# Writes <out_dir>/<stem>_2x1.png: 1024 x 512, view 0 (the left image) in the left half,
# view 1 in the right, each 512 x 512. The 2D thumbnail is the left half. The model list
# gives each render its tint; a render with no model listed gets the neutral tint.
#
# The wall (backdrop_tint.py: the model's tint; docs/backdrop.md: the glow,
# 2 x tint x (0.30 + 0.20 exp(-r^2 / 2 sigma^2)), sigma 0.85 display heights, the tile taken
# as one display height) sits where the viewer puts it: 1.08 display heights behind the
# glass at rest, pushed back to rear / 0.85 (at most 2.0) when the model reaches further.
# A plane behind the glass has one disparity everywhere, so each view's wall is the same
# glow moved half of it to its side (view 0 left, view 1 right: uncrossed).
import json, os, sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from backdrop_tint import tint  # noqa: E402

SIDE = 512
SIGMA = 0.85
MARGIN = 1.18
WALL_REST = 1.08  # docs/backdrop.md: rest depth, display heights behind the glass
WALL_MAX = 2.0


def wall(rgb, dx):
    """The wall glow on a SIDE x SIDE tile, its centre moved dx px to the right."""
    y, x = np.mgrid[0:SIDE, 0:SIDE].astype(np.float64)
    r2 = ((x + 0.5 - dx) / SIDE - 0.5) ** 2 + ((y + 0.5) / SIDE - 0.5) ** 2
    glow = 0.30 + 0.20 * np.exp(-r2 / (2 * SIGMA * SIGMA))
    img = np.clip(2.0 * np.array(rgb)[None, None, :] * glow[..., None], 0, 1)
    return Image.fromarray(np.round(img * 255).astype(np.uint8), 'RGB').convert('RGBA')


def plane_disparity(rig, depth_canvas):
    """Uncrossed disparity, in render px, of a plane `depth_canvas` canvas widths behind the
    display plane: sep * (1/plane - 1/(plane + z)) over the render's width per unit depth."""
    plane = rig['plane_dist']
    z = depth_canvas * rig['canvas']
    return rig['separation'] * (1.0 / plane - 1.0 / (plane + z)) / (2 * rig['tan_half']) * rig['res']


src, dst, models = sys.argv[1], sys.argv[2], sys.argv[3:]
tints = {os.path.splitext(os.path.basename(m))[0]: tint(m) for m in models}
os.makedirs(dst, exist_ok=True)
for f in sorted(os.listdir(src)):
    if not f.endswith('_0.png'):
        continue
    stem = f[:-len('_0.png')]
    views = [Image.open(os.path.join(src, '%s_%d.png' % (stem, v))).convert('RGBA') for v in (0, 1)]
    with open(os.path.join(src, stem + '.json')) as fp:
        rig = json.load(fp)
    boxes = [v.getchannel('A').point(lambda a: 255 if a > 8 else 0).getbbox() for v in views]
    x0 = min(b[0] for b in boxes); y0 = min(b[1] for b in boxes)
    x1 = max(b[2] for b in boxes); y1 = max(b[3] for b in boxes)
    side = max(x1 - x0, y1 - y0) * MARGIN
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    box = (int(cx - side / 2), int(cy - side / 2), int(cx + side / 2), int(cy + side / 2))
    scale = SIDE / (box[2] - box[0])  # output px per render px

    depth = min(max(rig['rear'] / 0.85, WALL_REST), WALL_MAX)
    wall_px = plane_disparity(rig, depth) * scale
    rgb = tints.get(stem, [0.5, 0.5, 0.5])
    pair = Image.new('RGB', (2 * SIDE, SIDE))
    for v, im in enumerate(views):
        subject = im.crop(box).resize((SIDE, SIDE), Image.LANCZOS)
        tile = wall(rgb, (-0.5 if v == 0 else 0.5) * wall_px)
        tile.alpha_composite(subject)
        pair.paste(tile.convert('RGB'), (v * SIDE, 0))
    pair.save(os.path.join(dst, stem + '_2x1.png'), optimize=True)
    front = -plane_disparity(rig, -rig['front']) * scale
    rear = plane_disparity(rig, rig['rear']) * scale
    print('%s_2x1.png tint sRGB %.2f %.2f %.2f box %s | disparity (px of 512): nearest %.1f crossed, '
          'farthest %.1f uncrossed, wall %.1f at %.2f canvas | silhouette rows %s %s'
          % ((stem,) + tuple(rgb) + (box, front, rear, wall_px, depth, boxes[0][1::2], boxes[1][1::2])))
