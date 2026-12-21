// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Transmission bounds: the pure half (no Vulkan, no glm). How much of a
 *         view the transmissive second pass has to touch.
 *
 * A frame with a transmissive primitive renders in two passes (model_renderer.cpp,
 * renderEye): pass 1 draws OPAQUE + MASK, the scene-linear colour is copied into
 * a mipped image that transmission samples, then pass 2 reloads the colour and
 * depth attachments and draws the transmissive and BLEND primitives over them.
 * All of that used to cover the whole view, whatever the size of the glass. With
 * one small transmissive part (an eye) that fixed cost is a large share of the
 * frame. This header computes, per view and per frame, a CONSERVATIVE screen
 * rectangle for both:
 *
 *  - the draw rect: every pixel pass 2 can write lies inside it. It becomes the
 *    render area and scissor of pass 2; outside it the attachments keep what
 *    pass 1 stored.
 *  - the sample plan: every texel of the mipped scene copy that a transmissive
 *    fragment can read lies inside it, level by level, and so does everything
 *    those texels are filtered from. Only that region is copied and filtered.
 *
 * Both are exact, not approximations: inside the regions every value is the one
 * the full-view path computes (the copy is a copy; a 2:1 blit of an even-sized
 * level reads exactly texels 2x and 2x+1, so a sub-rect blit equals the full
 * blit there; an odd-sized level is blitted whole). Whenever a bound cannot be
 * proven - a corner at or behind the eye plane, a primitive with no usable
 * bounds - the caller falls back to the whole view.
 *
 * Geometry bound per primitive (world = the turntable scene transform applied):
 *  - rigid: its local box (morph targets: the base box plus each target's delta
 *    box scaled by the frame's weight, signed) through its model matrix;
 *  - skinned (linear blend): one local box per joint over the vertices that
 *    joint influences, each through that joint's matrix, unioned. A skinned
 *    vertex is a convex combination of its joints' placements of it, each of
 *    which lies in that joint's box, so it lies in the union's box. Weights
 *    must be non-negative (checked at load); a sum that is not exactly 1 is
 *    covered by BoxScaleRange.
 *  - for transmission the box grows by the refraction reach: the exit point is
 *    the surface point plus a unit direction times the world thickness.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace transbounds {

struct Box3 {
    float lo[3] = {1e30f, 1e30f, 1e30f};
    float hi[3] = {-1e30f, -1e30f, -1e30f};
    bool valid() const { return lo[0] <= hi[0] && lo[1] <= hi[1] && lo[2] <= hi[2]; }
};

inline void BoxAdd(Box3& b, const float p[3]) {
    for (int a = 0; a < 3; ++a) {
        b.lo[a] = (std::min)(b.lo[a], p[a]);
        b.hi[a] = (std::max)(b.hi[a], p[a]);
    }
}

inline void BoxUnion(Box3& b, const Box3& o) {
    if (!o.valid()) return;
    for (int a = 0; a < 3; ++a) {
        b.lo[a] = (std::min)(b.lo[a], o.lo[a]);
        b.hi[a] = (std::max)(b.hi[a], o.hi[a]);
    }
}

inline void BoxExpand(Box3& b, float r) {
    if (!b.valid()) return;
    r = std::fabs(r);
    for (int a = 0; a < 3; ++a) { b.lo[a] -= r; b.hi[a] += r; }
}

// The box of an affine map (column-major 4x4, w row ignored) of a box: the
// box of its 8 transformed corners.
inline Box3 BoxTransform(const float m[16], const Box3& b) {
    Box3 out;
    if (!b.valid()) return out;
    for (int c = 0; c < 8; ++c) {
        const float x = (c & 1) ? b.hi[0] : b.lo[0];
        const float y = (c & 2) ? b.hi[1] : b.lo[1];
        const float z = (c & 4) ? b.hi[2] : b.lo[2];
        const float p[3] = {m[0] * x + m[4] * y + m[8] * z + m[12],
                            m[1] * x + m[5] * y + m[9] * z + m[13],
                            m[2] * x + m[6] * y + m[10] * z + m[14]};
        BoxAdd(out, p);
    }
    return out;
}

// Linear blend skinning with weights that do not sum to exactly 1 (glTF asks
// for 1, but normalised-integer weights are stored rounded and the loader does
// not renormalise): sum w_i J_i p = s * (a convex combination), s = sum w_i. If
// the convex combination lies in b and s in [sMin, sMax], the point lies in the
// box of the union of sMin*b and sMax*b (scaling about the origin is linear in
// s, so the set is the convex hull of the two scaled boxes).
inline Box3 BoxScaleRange(const Box3& b, float sMin, float sMax) {
    Box3 out;
    if (!b.valid()) return out;
    for (int a = 0; a < 3; ++a) {
        const float v[4] = {b.lo[a] * sMin, b.hi[a] * sMin, b.lo[a] * sMax, b.hi[a] * sMax};
        out.lo[a] = (std::min)((std::min)(v[0], v[1]), (std::min)(v[2], v[3]));
        out.hi[a] = (std::max)((std::max)(v[0], v[1]), (std::max)(v[2], v[3]));
    }
    return out;
}

// Morphed local box: base box plus, per target t with weight w, w times that
// target's delta box over the same vertices (signed: a negative weight flips
// which end of the delta box widens which side). deltaLo/deltaHi hold 3 floats
// per target. Conservative: per axis, base[v] + sum_t w_t d_t[v] lies within
// base.lo + sum min(w d.lo, w d.hi) .. base.hi + sum max(...).
inline Box3 BoxMorphed(const Box3& base, const float* deltaLo, const float* deltaHi,
                       const float* weights, uint32_t targets) {
    Box3 out = base;
    if (!base.valid()) return out;
    for (uint32_t t = 0; t < targets; ++t) {
        const float w = weights[t];
        if (w == 0.0f) continue;
        for (int a = 0; a < 3; ++a) {
            const float e0 = w * deltaLo[t * 3 + a], e1 = w * deltaHi[t * 3 + a];
            out.lo[a] += (std::min)(e0, e1);
            out.hi[a] += (std::max)(e0, e1);
        }
    }
    return out;
}

// Screen extent of a world box through a column-major clip matrix (proj * view),
// in pixels of a vpW x vpH view, y down (row 0 = top), the mapping pbr.frag's
// transmission uses and the negative-height viewport rasterises with:
//   px = (0.5 + 0.5 ndc.x) vpW,   py = (0.5 - 0.5 ndc.y) vpH.
// The image of a box wholly in front of the eye is the convex hull of its
// corners' images, so the corners' extent bounds it. False (no bound) when a
// corner is at or behind the eye plane, or anything is not finite.
struct ScreenExtent {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

inline bool ProjectBox(const float clip[16], const Box3& b, uint32_t vpW, uint32_t vpH,
                       ScreenExtent& out) {
    if (!b.valid()) return false;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int c = 0; c < 8; ++c) {
        const float x = (c & 1) ? b.hi[0] : b.lo[0];
        const float y = (c & 2) ? b.hi[1] : b.lo[1];
        const float z = (c & 4) ? b.hi[2] : b.lo[2];
        const float cx = clip[0] * x + clip[4] * y + clip[8] * z + clip[12];
        const float cy = clip[1] * x + clip[5] * y + clip[9] * z + clip[13];
        const float cw = clip[3] * x + clip[7] * y + clip[11] * z + clip[15];
        if (!(cw > 1e-6f) || !std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cw)) return false;
        const float px = (0.5f + 0.5f * cx / cw) * (float)vpW;
        const float py = (0.5f - 0.5f * cy / cw) * (float)vpH;
        x0 = (std::min)(x0, px); x1 = (std::max)(x1, px);
        y0 = (std::min)(y0, py); y1 = (std::max)(y1, py);
    }
    if (!std::isfinite(x0) || !std::isfinite(x1) || !std::isfinite(y0) || !std::isfinite(y1)) return false;
    out.x0 = x0; out.y0 = y0; out.x1 = x1; out.y1 = y1;
    return true;
}

inline void ExtentUnion(ScreenExtent& a, const ScreenExtent& b, bool& any) {
    if (!any) { a = b; any = true; return; }
    a.x0 = (std::min)(a.x0, b.x0); a.y0 = (std::min)(a.y0, b.y0);
    a.x1 = (std::max)(a.x1, b.x1); a.y1 = (std::max)(a.y1, b.y1);
}

// Half-open integer rectangle [x0, x1) x [y0, y1).
struct Rect {
    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
    int64_t area() const { return empty() ? 0 : (int64_t)(x1 - x0) * (y1 - y0); }
};

inline int32_t ClampI(double v, int32_t lo, int32_t hi) {
    if (!(v >= (double)lo)) return lo;   // also NaN
    if (v > (double)hi) return hi;
    return (int32_t)v;
}

// Pixels pass 2 may write: the extent grown by `marginPx` (a rasterised sample
// lies inside the triangle, hence inside the extent; the margin absorbs float
// error and sub-pixel snapping), intersected with the view. May be empty (the
// primitives are all off screen).
inline Rect DrawRect(const ScreenExtent& e, uint32_t vpW, uint32_t vpH, int32_t marginPx) {
    Rect r;
    r.x0 = ClampI(std::floor((double)e.x0) - marginPx, 0, (int32_t)vpW);
    r.y0 = ClampI(std::floor((double)e.y0) - marginPx, 0, (int32_t)vpH);
    r.x1 = ClampI(std::ceil((double)e.x1) + marginPx, 0, (int32_t)vpW);
    r.y1 = ClampI(std::ceil((double)e.y1) + marginPx, 0, (int32_t)vpH);
    return r;
}

// Level-0 positions transmission may sample, in pixels: the extent grown by
// `marginPx`, then each coordinate CLAMPED into the view (pbr.frag clamps the
// refracted uv into the view, so a point off screen samples the edge). Never
// empty. Not yet a texel set; MipPlan turns it into one per level.
inline ScreenExtent SampleExtent(const ScreenExtent& e, uint32_t vpW, uint32_t vpH, float marginPx) {
    ScreenExtent s;
    s.x0 = (std::min)((std::max)(e.x0 - marginPx, 0.0f), (float)vpW);
    s.x1 = (std::min)((std::max)(e.x1 + marginPx, 0.0f), (float)vpW);
    s.y0 = (std::min)((std::max)(e.y0 - marginPx, 0.0f), (float)vpH);
    s.y1 = (std::min)((std::max)(e.y1 + marginPx, 0.0f), (float)vpH);
    return s;
}

// Which part of each level of the scene copy has to be right, and how to make
// it. Levels follow ModelRenderer::captureSceneColor: level 0 is the vpW x vpH
// copy (at the image origin) of an imgW x imgH image with `mipCount` levels;
// level i is written over (w_{i-1} > 1 ? w_{i-1} / 2 : 1) texels per axis by a
// linear blit from level i-1. pbr.frag samples at lod <= maxLod with trilinear
// filtering (levels floor(lod) and floor(lod) + 1), its uv clamped to the last
// written texel of both levels.
constexpr uint32_t kMaxMips = 16;

struct MipPlan {
    uint32_t levels = 0;            // build levels [0, levels); the rest are never sampled
    Rect need[kMaxMips];            // texels that must hold full-path values, per level
    Rect blitDst[kMaxMips];         // level i >= 1: the blit's destination ...
    Rect blitSrc[kMaxMips];         // ... and source (in level i - 1) rects
    uint32_t writtenW[kMaxMips] = {};
    uint32_t writtenH[kMaxMips] = {};
};

namespace detail {
// Texels of one axis a sample at level-0 positions [p0, p1] (pixels) can touch at
// level L: texel coordinate = p * sizeL / img (the uv is normalised to the whole
// image), bilinear reads floor(t - 0.5) and the next; one extra texel each side
// for float error. Clamped to the written extent.
inline void SampleTexels(float p0, float p1, uint32_t img, uint32_t sizeL, uint32_t writtenL,
                         int32_t& lo, int32_t& hi) {
    const double s = (double)sizeL / (double)img;
    lo = ClampI(std::floor((double)p0 * s - 0.5) - 1.0, 0, (int32_t)writtenL);
    hi = ClampI(std::floor((double)p1 * s - 0.5) + 3.0, 0, (int32_t)writtenL);  // +1 bilinear, +1 margin, half-open
    if (hi <= lo) { lo = (std::min)(lo, (int32_t)writtenL - 1); hi = lo + 1; }
}
}  // namespace detail

inline MipPlan PlanMips(uint32_t vpW, uint32_t vpH, uint32_t imgW, uint32_t imgH, uint32_t mipCount,
                        float maxLod, const ScreenExtent& sample0) {
    MipPlan p;
    mipCount = (std::max)(1u, (std::min)(mipCount, kMaxMips));
    const uint32_t maxLevel = mipCount - 1;
    // Highest level read: floor(maxLod) + 1 (trilinear's upper level), capped.
    const float lodC = (std::min)((std::max)(maxLod, 0.0f), (float)maxLevel);
    const uint32_t top = (std::min)(maxLevel, (uint32_t)std::floor(lodC) + 1u);
    p.levels = top + 1;

    for (uint32_t i = 0; i < p.levels; ++i) {
        p.writtenW[i] = i == 0 ? vpW : (p.writtenW[i - 1] > 1 ? p.writtenW[i - 1] / 2 : 1);
        p.writtenH[i] = i == 0 ? vpH : (p.writtenH[i - 1] > 1 ? p.writtenH[i - 1] / 2 : 1);
    }

    // pbr.frag clamps uv to the centre of the last written texel of the two
    // levels it reads (sampleSceneColor). That can pull a sample LEFT of the
    // extent (a level whose written extent lost texels to odd halving), so the
    // low edge also covers the smallest such clamp over every level read.
    float clampX = (float)vpW, clampY = (float)vpH;
    for (uint32_t i = 0; i < p.levels; ++i) {
        const uint32_t sw = (std::max)(1u, imgW >> i), sh = (std::max)(1u, imgH >> i);
        clampX = (std::min)(clampX, (float)(((double)p.writtenW[i] - 0.5) / sw * imgW));
        clampY = (std::min)(clampY, (float)(((double)p.writtenH[i] - 0.5) / sh * imgH));
    }
    const float sx0 = (std::min)(sample0.x0, clampX), sy0 = (std::min)(sample0.y0, clampY);
    const float sx1 = (std::max)(sample0.x1, sx0), sy1 = (std::max)(sample0.y1, sy0);

    // Top down: what level i must hold = what is sampled there, plus what the
    // blit into level i + 1 reads for the part of level i + 1 that must hold.
    for (int32_t i = (int32_t)top; i >= 0; --i) {
        const uint32_t sw = (std::max)(1u, imgW >> i), sh = (std::max)(1u, imgH >> i);
        Rect r;
        detail::SampleTexels(sx0, sx1, imgW, sw, p.writtenW[i], r.x0, r.x1);
        detail::SampleTexels(sy0, sy1, imgH, sh, p.writtenH[i], r.y0, r.y1);
        if (i < (int32_t)top) {
            const Rect& up = p.need[i + 1];
            Rect& dst = p.blitDst[i + 1];
            Rect& src = p.blitSrc[i + 1];
            // X axis. Even source width (and > 1): dst texel x reads exactly
            // src 2x and 2x+1, so the sub-rect blit equals the full one there.
            // Odd: blit the whole axis (the scale is not 2, sub-rects would not
            // reproduce the full blit's sample positions).
            const bool evenX = p.writtenW[i] > 1 && (p.writtenW[i] % 2) == 0;
            const bool evenY = p.writtenH[i] > 1 && (p.writtenH[i] % 2) == 0;
            if (evenX) { dst.x0 = up.x0; dst.x1 = up.x1; src.x0 = 2 * up.x0; src.x1 = 2 * up.x1; }
            else { dst.x0 = 0; dst.x1 = (int32_t)p.writtenW[i + 1]; src.x0 = 0; src.x1 = (int32_t)p.writtenW[i]; }
            if (evenY) { dst.y0 = up.y0; dst.y1 = up.y1; src.y0 = 2 * up.y0; src.y1 = 2 * up.y1; }
            else { dst.y0 = 0; dst.y1 = (int32_t)p.writtenH[i + 1]; src.y0 = 0; src.y1 = (int32_t)p.writtenH[i]; }
            r.x0 = (std::min)(r.x0, src.x0); r.x1 = (std::max)(r.x1, src.x1);
            r.y0 = (std::min)(r.y0, src.y0); r.y1 = (std::max)(r.y1, src.y1);
        }
        p.need[i] = r;
    }
    return p;
}

}  // namespace transbounds
