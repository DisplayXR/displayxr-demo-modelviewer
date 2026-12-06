# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Second step after render_thumbs.py (needs Pillow): crop each transparent render to its subject (alpha bbox + margin, square), put it on the
# neutral tile colour, and write a 512x512 PNG.
import sys, os
from PIL import Image
src, dst = sys.argv[1], sys.argv[2]
os.makedirs(dst, exist_ok=True)
BG = (82, 87, 97)
for f in sorted(os.listdir(src)):
    if not f.endswith('.png'): continue
    im = Image.open(os.path.join(src, f)).convert('RGBA')
    bbox = im.getchannel('A').point(lambda a: 255 if a > 8 else 0).getbbox()
    x0, y0, x1, y1 = bbox
    side = max(x1 - x0, y1 - y0) * 1.18
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    box = (int(cx - side / 2), int(cy - side / 2), int(cx + side / 2), int(cy + side / 2))
    tile = Image.new('RGBA', (box[2] - box[0], box[3] - box[1]), BG + (255,))
    tile.alpha_composite(im.crop(box))
    tile.convert('RGB').resize((512, 512), Image.LANCZOS).save(os.path.join(dst, f), optimize=True)
    print(f, bbox, '->', box)
