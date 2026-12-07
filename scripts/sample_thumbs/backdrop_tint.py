# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# The backdrop wall's tint for each .glb given, computed the way the viewer does at
# load (ModelRenderer::computeBackdropPalette, docs/backdrop.md): the area-weighted
# base colour (factor x texel at the triangle centroid, skipping transmissive and
# near-transparent surfaces), in sRGB, lifted until its smallest channel is 0.26 and
# capped at 0.75. frame_thumbs.py puts each thumbnail on that wall. Needs numpy + Pillow.
#
#   python3 backdrop_tint.py <model.glb> [...]   ->  prints "<stem> r g b" (sRGB 0..1)
import io, json, math, os, struct, sys

import numpy as np
from PIL import Image

COMP = {5120: np.int8, 5121: np.uint8, 5122: np.int16, 5123: np.uint16, 5125: np.uint32, 5126: np.float32}
NCOMP = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4, 'MAT4': 16}


def load_glb(path):
    data = open(path, 'rb').read()
    magic, _, _ = struct.unpack_from('<III', data, 0)
    assert magic == 0x46546C67, path + ': not a .glb'
    off, gltf, binc = 12, None, b''
    while off < len(data):
        n, kind = struct.unpack_from('<II', data, off)
        chunk = data[off + 8:off + 8 + n]
        if kind == 0x4E4F534A: gltf = json.loads(chunk)
        elif kind == 0x004E4942: binc = chunk
        off += 8 + n
    return gltf, binc


def accessor(g, b, i):
    a = g['accessors'][i]
    bv = g['bufferViews'][a['bufferView']]
    dt = np.dtype(COMP[a['componentType']])
    nc = NCOMP[a['type']]
    start = bv.get('byteOffset', 0) + a.get('byteOffset', 0)
    stride = bv.get('byteStride', 0) or dt.itemsize * nc
    raw = np.frombuffer(b, dtype=np.uint8, count=stride * (a['count'] - 1) + dt.itemsize * nc, offset=start)
    out = np.lib.stride_tricks.as_strided(raw, shape=(a['count'], dt.itemsize * nc), strides=(stride, 1)).copy()
    out = out.view(dt).reshape(a['count'], nc).astype(np.float64)
    if a.get('normalized'):
        out /= float(np.iinfo(dt).max)
    return out


def node_matrix(n):
    if 'matrix' in n:
        return np.array(n['matrix'], dtype=np.float64).reshape(4, 4).T
    t = n.get('translation', [0, 0, 0]); r = n.get('rotation', [0, 0, 0, 1]); s = n.get('scale', [1, 1, 1])
    x, y, z, w = r
    R = np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                  [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                  [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])
    M = np.eye(4); M[:3, :3] = R * np.array(s); M[:3, 3] = t
    return M


def srgb_to_linear(c): return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)
def linear_to_srgb(c): return c * 12.92 if c <= 0.0031308 else 1.055 * c ** (1 / 2.4) - 0.055


def tint(path):
    g, b = load_glb(path)
    images = {}

    def image(tex_index):
        src = g['textures'][tex_index]['source']
        if src not in images:
            im = g['images'][src]
            bv = g['bufferViews'][im['bufferView']]
            raw = b[bv.get('byteOffset', 0):bv.get('byteOffset', 0) + bv['byteLength']]
            images[src] = np.asarray(Image.open(io.BytesIO(raw)).convert('RGBA'), dtype=np.float64) / 255.0
        return images[src]

    total, wsum = np.zeros(3), 0.0
    scene = g['scenes'][g.get('scene', 0)]
    stack = [(n, np.eye(4)) for n in scene['nodes']]
    while stack:
        ni, parent = stack.pop()
        n = g['nodes'][ni]
        M = parent @ node_matrix(n)
        stack += [(c, M) for c in n.get('children', [])]
        if 'mesh' not in n:
            continue
        for p in g['meshes'][n['mesh']]['primitives']:
            if p.get('mode', 4) != 4:
                continue
            mat = g['materials'][p['material']] if 'material' in p else {}
            if mat.get('extensions', {}).get('KHR_materials_transmission', {}).get('transmissionFactor', 0) > 0.5:
                continue
            pbr = mat.get('pbrMetallicRoughness', {})
            factor = np.array(pbr.get('baseColorFactor', [1, 1, 1, 1]), dtype=np.float64)
            pos = accessor(g, b, p['attributes']['POSITION'])
            idx = accessor(g, b, p['indices']).astype(np.int64).ravel() if 'indices' in p else np.arange(len(pos))
            tri = idx[:len(idx) // 3 * 3].reshape(-1, 3)
            P = pos @ M[:3, :3].T
            area = 0.5 * np.linalg.norm(np.cross(P[tri[:, 1]] - P[tri[:, 0]], P[tri[:, 2]] - P[tri[:, 0]]), axis=1)
            rgba = np.tile(factor, (len(tri), 1))
            bct = pbr.get('baseColorTexture')
            if bct is not None:
                uv = accessor(g, b, p['attributes']['TEXCOORD_%d' % bct.get('texCoord', 0)])
                c = uv[tri].mean(axis=1)
                xf = bct.get('extensions', {}).get('KHR_texture_transform', {})
                c = c * np.array(xf.get('scale', [1, 1])) + np.array(xf.get('offset', [0, 0]))
                c -= np.floor(c)
                img = image(bct['index'])
                h, w = img.shape[:2]
                px = np.clip((c[:, 0] * w).astype(int), 0, w - 1)
                py = np.clip((c[:, 1] * h).astype(int), 0, h - 1)
                t = img[py, px]
                rgba[:, :3] *= srgb_to_linear(t[:, :3])
                rgba[:, 3] *= t[:, 3]
            keep = (area > 0) & (rgba[:, 3] >= 0.1)
            total += (area[keep, None] * np.clip(rgba[keep, :3], 0, 1)).sum(axis=0)
            wsum += area[keep].sum()
    lab = [0.5, 0.5, 0.5]
    if wsum > 0:
        lab = [linear_to_srgb(float(np.clip(v, 0, 1))) for v in total / wsum]
        mn = min(lab)
        if mn < 0.2598:
            lab = [0.2598] * 3 if mn < 1e-3 else [min(1.0, v * 0.2598 / mn) for v in lab]
        mx = max(lab)
        if mx > 0.75:
            lab = [v * 0.75 / mx for v in lab]
    return lab


if __name__ == '__main__':
    for path in sys.argv[1:]:
        r, gr, bl = tint(path)
        print('%s %.4f %.4f %.4f' % (os.path.splitext(os.path.basename(path))[0], r, gr, bl))
