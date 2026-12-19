#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
"""
Generate the glTF alphaMode test scenes: assets/alpha_test.glb and
assets/fur_test.glb.

alpha_test.glb, four columns over a fur patch:

  x = -1.8  MASK      a soft-edged star (alphaCutoff 0.5, double-sided) in
                      front of a small opaque sphere. The texture's alpha is a
                      ramp ACROSS the star's edge, so the cut-out's shape is set
                      by the cutoff, and its edge shows whether alpha-to-coverage
                      is smoothing it.
  x = -0.6  BLEND     three single-sided quads (red, green, blue; alpha 0.5) in
                      front of an opaque sphere, written to the file NEAREST
                      FIRST - the wrong order - so only a back-to-front sort
                      draws them correctly (blue over green over red over the
                      sphere; unsorted, the far quads vanish behind the near one).
  x = +0.6  BLEND     a yellow quad (alpha 0.4) in front of a transmissive
                      sphere: the blend draws after the transmission pass, over
                      the glass.
  x = +1.8  BLEND     a double-sided open cylinder (alpha 0.35) around an opaque
                      sphere: the back half must show through the front half.
  bottom    BLEND     a 16-shell fur patch: an opaque base plate and 16 offset
                      copies, each with its own strand-density alpha texture.

fur_test.glb: a ~10k-triangle sphere with 20 BLEND shells (shell fur), each
shell a node that scales the SAME mesh accessors, so the file stays small. All
shell centres coincide, so a sort by centre depth ties and must keep the file's
inner-to-outer order (a stable sort): that is the contract shell fur needs.

Usage:
    python3 scripts/make_alpha_test.py [assets_dir]
"""

import json
import math
import random
import struct
import sys
import zlib
from pathlib import Path


# ── PNG ──────────────────────────────────────────────────────────────────────
def png_rgba(w, h, pixel):
    """pixel(x, y) -> (r, g, b, a) bytes 0..255."""
    rows = []
    for y in range(h):
        row = bytearray(b"\x00")
        for x in range(w):
            row += bytes(pixel(x, y))
        rows.append(bytes(row))

    def chunk(tag, data):
        body = tag + data
        return (struct.pack(">I", len(data)) + body +
                struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(b"".join(rows), 9))
            + chunk(b"IEND", b""))


# ── Geometry ─────────────────────────────────────────────────────────────────
def uv_sphere(radius, lon, lat, uv_scale=(1.0, 1.0)):
    pos, nrm, uv, idx = [], [], [], []
    for j in range(lat + 1):
        v = j / lat
        th = v * math.pi
        st, ct = math.sin(th), math.cos(th)
        for i in range(lon + 1):
            u = i / lon
            ph = u * 2.0 * math.pi
            n = (st * math.cos(ph), ct, st * math.sin(ph))
            nrm.append(n)
            pos.append(tuple(c * radius for c in n))
            uv.append((u * uv_scale[0], v * uv_scale[1]))
    for j in range(lat):
        for i in range(lon):
            a = j * (lon + 1) + i
            b = a + lon + 1
            # CCW seen from outside (glTF front face).
            idx += [a, a + 1, b, a + 1, b + 1, b]
    return pos, nrm, uv, idx


def quad(w, h, z=0.0):
    """A +Z-facing quad centred on the origin (CCW seen from +Z)."""
    x, y = w / 2, h / 2
    pos = [(-x, -y, z), (x, -y, z), (x, y, z), (-x, y, z)]
    nrm = [(0, 0, 1)] * 4
    uv = [(0, 1), (1, 1), (1, 0), (0, 0)]
    return pos, nrm, uv, [0, 1, 2, 0, 2, 3]


def open_cylinder(radius, height, seg):
    pos, nrm, uv, idx = [], [], [], []
    for j in range(2):
        y = (j - 0.5) * height
        for i in range(seg + 1):
            a = 2 * math.pi * i / seg
            n = (math.cos(a), 0.0, math.sin(a))
            pos.append((radius * n[0], y, radius * n[2]))
            nrm.append(n)
            uv.append((i / seg, 1 - j))
    for i in range(seg):
        a, b = i, i + seg + 1
        # CCW seen from outside.
        idx += [a, b, a + 1, a + 1, b, b + 1]
    return pos, nrm, uv, idx


def patch(w, d, nx, nz):
    """A +Y-facing grid in the XZ plane."""
    pos, nrm, uv, idx = [], [], [], []
    for j in range(nz + 1):
        for i in range(nx + 1):
            u, v = i / nx, j / nz
            pos.append(((u - 0.5) * w, 0.0, (v - 0.5) * d))
            nrm.append((0, 1, 0))
            uv.append((u * w / d, v))   # square texels: the strand map tiles along x
    for j in range(nz):
        for i in range(nx):
            a = j * (nx + 1) + i
            b = a + nx + 1
            idx += [a, b, a + 1, a + 1, b, b + 1]   # CCW seen from +Y
    return pos, nrm, uv, idx


# ── glb builder ──────────────────────────────────────────────────────────────
class Glb:
    def __init__(self, generator):
        self.blob = bytearray()
        self.g = {"asset": {"version": "2.0", "generator": generator},
                  "scene": 0, "scenes": [{"nodes": []}], "nodes": [], "meshes": [],
                  "materials": [], "accessors": [], "bufferViews": [],
                  "textures": [], "images": [],
                  "samplers": [{"magFilter": 9729, "minFilter": 9987,
                                "wrapS": 10497, "wrapT": 10497}]}
        self.ext = set()

    def _view(self, data, target=None):
        while len(self.blob) % 4:
            self.blob += b"\x00"
        v = {"buffer": 0, "byteOffset": len(self.blob), "byteLength": len(data)}
        if target:
            v["target"] = target
        self.blob += data
        self.g["bufferViews"].append(v)
        return len(self.g["bufferViews"]) - 1

    def _acc(self, data, ctype, count, typ, target, mn=None, mx=None):
        a = {"bufferView": self._view(data, target), "componentType": ctype,
             "count": count, "type": typ}
        if mn is not None:
            a["min"], a["max"] = mn, mx
        self.g["accessors"].append(a)
        return len(self.g["accessors"]) - 1

    def geometry(self, geo):
        pos, nrm, uv, idx = geo
        p = self._acc(b"".join(struct.pack("<3f", *v) for v in pos), 5126, len(pos), "VEC3", 34962,
                      [min(v[k] for v in pos) for k in range(3)],
                      [max(v[k] for v in pos) for k in range(3)])
        n = self._acc(b"".join(struct.pack("<3f", *v) for v in nrm), 5126, len(nrm), "VEC3", 34962)
        t = self._acc(b"".join(struct.pack("<2f", *v) for v in uv), 5126, len(uv), "VEC2", 34962)
        if len(pos) < 65536:
            i = self._acc(b"".join(struct.pack("<H", k) for k in idx), 5123, len(idx), "SCALAR", 34963)
        else:
            i = self._acc(b"".join(struct.pack("<I", k) for k in idx), 5125, len(idx), "SCALAR", 34963)
        return {"POSITION": p, "NORMAL": n, "TEXCOORD_0": t}, i

    def texture(self, png):
        self.g["images"].append({"bufferView": self._view(png), "mimeType": "image/png"})
        self.g["textures"].append({"sampler": 0, "source": len(self.g["images"]) - 1})
        return len(self.g["textures"]) - 1

    def material(self, name, rgba, alpha_mode="OPAQUE", cutoff=None, double_sided=False,
                 tex=None, metallic=0.0, roughness=0.6, transmission=None):
        m = {"name": name, "pbrMetallicRoughness": {
            "baseColorFactor": list(rgba), "metallicFactor": metallic, "roughnessFactor": roughness}}
        if tex is not None:
            m["pbrMetallicRoughness"]["baseColorTexture"] = {"index": tex}
        if alpha_mode != "OPAQUE":
            m["alphaMode"] = alpha_mode
        if cutoff is not None:
            m["alphaCutoff"] = cutoff
        if double_sided:
            m["doubleSided"] = True
        if transmission is not None:
            m["extensions"] = {"KHR_materials_transmission": {"transmissionFactor": transmission}}
            self.ext.add("KHR_materials_transmission")
        self.g["materials"].append(m)
        return len(self.g["materials"]) - 1

    def node(self, name, geom, material, translation=None, rotation=None, scale=None):
        attrs, idx = geom
        self.g["meshes"].append({"name": name, "primitives": [
            {"attributes": attrs, "indices": idx, "material": material}]})
        n = {"name": name, "mesh": len(self.g["meshes"]) - 1}
        if translation:
            n["translation"] = list(translation)
        if rotation:
            n["rotation"] = list(rotation)
        if scale:
            n["scale"] = list(scale)
        self.g["nodes"].append(n)
        self.g["scenes"][0]["nodes"].append(len(self.g["nodes"]) - 1)

    def write(self, path):
        while len(self.blob) % 4:
            self.blob += b"\x00"
        self.g["buffers"] = [{"byteLength": len(self.blob)}]
        if self.ext:
            self.g["extensionsUsed"] = sorted(self.ext)
        for k in ("textures", "images"):
            if not self.g[k]:
                del self.g[k]
        js = json.dumps(self.g, separators=(",", ":")).encode()
        js += b" " * ((4 - len(js) % 4) % 4)
        out = (struct.pack("<III", 0x46546C67, 2, 12 + 8 + len(js) + 8 + len(self.blob))
               + struct.pack("<II", len(js), 0x4E4F534A) + js
               + struct.pack("<II", len(self.blob), 0x004E4942) + bytes(self.blob))
        Path(path).write_bytes(out)
        print(f"wrote {path} ({len(out)} bytes)")


# ── Textures ─────────────────────────────────────────────────────────────────
def star_png(n=128):
    """White, alpha = a ramp across a five-pointed star's edge (0.5 on the edge)."""
    def px(x, y):
        u, v = (x + 0.5) / n - 0.5, (y + 0.5) / n - 0.5
        r = math.hypot(u, v)
        a = math.atan2(v, u)
        edge = 0.30 + 0.12 * math.cos(5 * a)
        al = max(0.0, min(1.0, 0.5 + (edge - r) / 0.12))   # 0.12 wide ramp
        return (255, 255, 255, int(round(255 * al)))
    return png_rgba(n, n, px)


def strand_noise(n, seed):
    """Per-texel strand 'height' in [0,1): white noise with a few tall strands."""
    rnd = random.Random(seed)
    return [[rnd.random() for _ in range(n)] for _ in range(n)]


def shell_png(noise, h, soft=0.08):
    """Shell at height h: a strand exists where its height exceeds h. The
    smoothstep softness gives BLEND something to blend at the strand tips."""
    n = len(noise)

    def px(x, y):
        s = noise[y][x]
        t = max(0.0, min(1.0, (s - h) / soft + 0.5))
        a = t * t * (3 - 2 * t)
        return (255, 255, 255, int(round(255 * a)))
    return png_rgba(n, n, px)


# ── Scenes ───────────────────────────────────────────────────────────────────
def build_alpha_test(path):
    g = Glb("DisplayXR model-viewer alphaMode test (scripts/make_alpha_test.py)")
    sphere = g.geometry(uv_sphere(0.32, 32, 20))
    small = g.geometry(uv_sphere(0.20, 24, 16))
    q = g.geometry(quad(0.7, 0.7))

    # x = -1.8: MASK star in front of a small opaque sphere.
    m_teal = g.material("opaque_teal", (0.1, 0.55, 0.55, 1))
    g.node("mask_backer", small, m_teal, (-1.8, 0, -0.3))
    m_star = g.material("mask_star", (1.0, 0.8, 0.2, 1), "MASK", 0.5, True, g.texture(star_png()))
    g.node("mask_star", q, m_star, (-1.8, 0, 0.25))

    # x = -0.6: three BLEND quads written nearest first.
    m_grey = g.material("opaque_grey", (0.7, 0.7, 0.7, 1))
    g.node("blend_backer", sphere, m_grey, (-0.6, 0, -0.2))
    m_b = g.material("blend_blue", (0.1, 0.2, 1.0, 0.5), "BLEND")
    m_g = g.material("blend_green", (0.1, 1.0, 0.2, 0.5), "BLEND")
    m_r = g.material("blend_red", (1.0, 0.1, 0.1, 0.5), "BLEND")
    g.node("blend_near_blue", q, m_b, (-0.45, -0.15, 0.60))
    g.node("blend_mid_green", q, m_g, (-0.60, 0.00, 0.40))
    g.node("blend_far_red", q, m_r, (-0.75, 0.15, 0.20))

    # x = +0.6: BLEND over a transmissive sphere.
    m_glass = g.material("transmissive", (1, 1, 1, 1), roughness=0.05, transmission=1.0)
    g.node("glass", sphere, m_glass, (0.6, 0, -0.2))
    m_y = g.material("blend_yellow", (1.0, 0.9, 0.1, 0.4), "BLEND")
    g.node("blend_over_glass", q, m_y, (0.75, -0.15, 0.35))

    # x = +1.8: double-sided BLEND cylinder around an opaque sphere.
    m_orange = g.material("opaque_orange", (0.9, 0.4, 0.1, 1))
    g.node("cyl_core", small, m_orange, (1.8, 0, 0))
    m_cyl = g.material("blend_cylinder", (0.3, 0.6, 1.0, 0.35), "BLEND", double_sided=True)
    g.node("blend_cylinder", g.geometry(open_cylinder(0.33, 0.75, 48)), m_cyl, (1.8, 0, 0))

    # Bottom: 16-shell fur patch, tilted 45 deg toward +Z (the viewer).
    rot = (math.sin(math.radians(22.5)), 0, 0, math.cos(math.radians(22.5)))
    plate = g.geometry(patch(3.6, 0.6, 24, 4))
    m_base = g.material("fur_base", (0.25, 0.14, 0.06, 1))
    g.node("fur_base", plate, m_base, (0, -0.8, 0), rot)
    noise = strand_noise(32, 7)
    shells = 16
    for i in range(1, shells + 1):
        h = i / (shells + 1)
        col = (0.55 + 0.35 * h, 0.35 + 0.30 * h, 0.15 + 0.15 * h, 1.0)
        m = g.material(f"fur_shell_{i:02d}", col, "BLEND", tex=g.texture(shell_png(noise, h)))
        # Offset along the plate's normal (rotated +Y).
        off = 0.012 * i
        ny, nz = math.cos(math.radians(45)), math.sin(math.radians(45))
        g.node(f"fur_shell_{i:02d}", plate, m, (0, -0.8 + off * ny, off * nz), rot)
    g.write(path)


def build_fur_test(path, shells=20):
    g = Glb("DisplayXR model-viewer shell-fur test (scripts/make_alpha_test.py)")
    # 100 x 50 segments = 10,000 triangles.
    sphere = g.geometry(uv_sphere(0.5, 100, 50, (12.0, 6.0)))   # strands tile
    m_core = g.material("fur_core", (0.18, 0.10, 0.05, 1))
    g.node("fur_core", sphere, m_core)
    noise = strand_noise(64, 11)
    for i in range(1, shells + 1):
        h = i / (shells + 1)
        col = (0.45 + 0.45 * h, 0.28 + 0.35 * h, 0.12 + 0.2 * h, 1.0)
        m = g.material(f"fur_shell_{i:02d}", col, "BLEND", tex=g.texture(shell_png(noise, h)))
        s = 1.0 + 0.006 * i
        g.node(f"fur_shell_{i:02d}", sphere, m, scale=(s, s, s))
    g.write(path)


def main():
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "assets"
    build_alpha_test(out / "alpha_test.glb")
    build_fur_test(out / "fur_test.glb")


if __name__ == "__main__":
    main()
