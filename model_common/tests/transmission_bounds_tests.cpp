// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for transmission_bounds.h. Two kinds of check:
 *         - conservative geometry: random points of a primitive (rigid, morphed,
 *           linear-blend skinned, refracted) always land inside the box and the
 *           screen rectangle the header computes for it;
 *         - exactness of the region-limited scene copy: a CPU model of
 *           captureSceneColor (copy + linear 2:1 blits, Vulkan's blit formula)
 *           and of pbr.frag's sampleSceneColor (uv clamp, trilinear, clamp to
 *           edge) gives bit-identical samples from the full chain and from the
 *           chain built only over MipPlan's regions, with garbage everywhere
 *           else.
 *         No OpenXR, no Vulkan: one console exe, exit 0 = pass.
 */

#include "transmission_bounds.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace transbounds;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string& what) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::printf("  FAIL  %s\n", what.c_str());
    }
}

std::mt19937 g_rng(12345);
float U(float a, float b) { return std::uniform_real_distribution<float>(a, b)(g_rng); }
int UI(int a, int b) { return std::uniform_int_distribution<int>(a, b)(g_rng); }

bool Inside(const Box3& b, const float p[3], float eps = 1e-4f) {
    for (int a = 0; a < 3; ++a) {
        const float tol = eps * (1.0f + std::fabs(p[a]));
        if (p[a] < b.lo[a] - tol || p[a] > b.hi[a] + tol) return false;
    }
    return true;
}

// Column-major affine: random rotation (axis-angle), per-axis scale, translation.
void RandomAffine(float m[16], float scaleLo = 0.3f, float scaleHi = 2.0f) {
    float ax = U(-1, 1), ay = U(-1, 1), az = U(-1, 1);
    const float n = std::sqrt(ax * ax + ay * ay + az * az) + 1e-6f;
    ax /= n; ay /= n; az /= n;
    const float ang = U(-3.1f, 3.1f), c = std::cos(ang), s = std::sin(ang), t = 1 - c;
    const float R[9] = {t * ax * ax + c,      t * ax * ay + s * az, t * ax * az - s * ay,
                        t * ax * ay - s * az, t * ay * ay + c,      t * ay * az + s * ax,
                        t * ax * az + s * ay, t * ay * az - s * ax, t * az * az + c};
    const float S[3] = {U(scaleLo, scaleHi), U(scaleLo, scaleHi), U(scaleLo, scaleHi)};
    for (int col = 0; col < 3; ++col)
        for (int row = 0; row < 3; ++row) m[col * 4 + row] = R[col * 3 + row] * S[col];
    m[3] = m[7] = m[11] = 0.0f;
    m[12] = U(-3, 3); m[13] = U(-3, 3); m[14] = U(-3, 3); m[15] = 1.0f;
}

void Xform(const float m[16], const float p[3], float o[3]) {
    for (int r = 0; r < 3; ++r) o[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
}

// Off-axis perspective (OpenGL-style, column-major) times a look-down -Z view
// translated by -eye: the shape of the matrices renderEye feeds pbr.frag.
void RandomClip(float clip[16], float eye[3]) {
    const float n = U(0.05f, 0.5f), f = U(5.0f, 50.0f);
    const float l = U(-0.6f, -0.1f) * n, r = U(0.1f, 0.6f) * n, b = U(-0.5f, -0.1f) * n, t = U(0.1f, 0.5f) * n;
    float P[16] = {0};
    P[0] = 2 * n / (r - l); P[5] = 2 * n / (t - b);
    P[8] = (r + l) / (r - l); P[9] = (t + b) / (t - b); P[10] = -(f + n) / (f - n); P[11] = -1;
    P[14] = -2 * f * n / (f - n);
    eye[0] = U(-0.3f, 0.3f); eye[1] = U(-0.3f, 0.3f); eye[2] = U(3.0f, 6.0f);
    // clip = P * T(-eye)
    for (int i = 0; i < 16; ++i) clip[i] = P[i];
    for (int row = 0; row < 4; ++row)
        clip[12 + row] = P[12 + row] - (P[row] * eye[0] + P[4 + row] * eye[1] + P[8 + row] * eye[2]);
}

bool ProjectPoint(const float clip[16], const float p[3], uint32_t W, uint32_t H, float& px, float& py) {
    const float cx = clip[0] * p[0] + clip[4] * p[1] + clip[8] * p[2] + clip[12];
    const float cy = clip[1] * p[0] + clip[5] * p[1] + clip[9] * p[2] + clip[13];
    const float cw = clip[3] * p[0] + clip[7] * p[1] + clip[11] * p[2] + clip[15];
    if (cw <= 0) return false;
    px = (0.5f + 0.5f * cx / cw) * W;
    py = (0.5f - 0.5f * cy / cw) * H;
    return true;
}

void TestBoxBasics() {
    Box3 b;
    Check(!b.valid(), "empty box is invalid");
    const float p[3] = {1, 2, 3}, q[3] = {-1, 5, 0};
    BoxAdd(b, p); BoxAdd(b, q);
    Check(b.valid() && b.lo[0] == -1 && b.hi[1] == 5 && b.lo[2] == 0 && b.hi[2] == 3, "BoxAdd extent");
    BoxExpand(b, -0.5f);   // the magnitude is what counts (a negative thickness factor)
    Check(b.lo[0] == -1.5f && b.hi[0] == 1.5f, "BoxExpand uses |r|");
    const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    Check(!BoxTransform(I, Box3{}).valid(), "transform of an empty box stays empty");
}

void TestTransformConservative() {
    int bad = 0;
    for (int it = 0; it < 2000; ++it) {
        Box3 b;
        for (int a = 0; a < 3; ++a) { b.lo[a] = U(-2, 1); b.hi[a] = b.lo[a] + U(0, 2); }
        float m[16]; RandomAffine(m);
        const Box3 t = BoxTransform(m, b);
        for (int k = 0; k < 20; ++k) {
            const float p[3] = {U(b.lo[0], b.hi[0]), U(b.lo[1], b.hi[1]), U(b.lo[2], b.hi[2])};
            float o[3]; Xform(m, p, o);
            if (!Inside(t, o)) ++bad;
        }
    }
    Check(bad == 0, "BoxTransform contains every transformed point (" + std::to_string(bad) + " outside)");
}

void TestMorphConservative() {
    int bad = 0;
    for (int it = 0; it < 500; ++it) {
        const int nv = UI(1, 40), nt = UI(0, 5);
        std::vector<float> base(nv * 3), delta(nt * nv * 3), w(nt);
        Box3 bb;
        for (int v = 0; v < nv; ++v) {
            for (int a = 0; a < 3; ++a) base[v * 3 + a] = U(-1, 1);
            BoxAdd(bb, &base[v * 3]);
        }
        std::vector<float> dlo(nt * 3, 1e30f), dhi(nt * 3, -1e30f);
        for (int t = 0; t < nt; ++t)
            for (int v = 0; v < nv; ++v)
                for (int a = 0; a < 3; ++a) {
                    const float d = U(-0.5f, 0.5f);
                    delta[(t * nv + v) * 3 + a] = d;
                    dlo[t * 3 + a] = std::min(dlo[t * 3 + a], d);
                    dhi[t * 3 + a] = std::max(dhi[t * 3 + a], d);
                }
        for (int t = 0; t < nt; ++t) w[t] = (UI(0, 4) == 0) ? 0.0f : U(-1.5f, 2.0f);
        const Box3 mb = BoxMorphed(bb, dlo.data(), dhi.data(), w.data(), (uint32_t)nt);
        for (int v = 0; v < nv; ++v) {
            float p[3] = {base[v * 3], base[v * 3 + 1], base[v * 3 + 2]};
            for (int t = 0; t < nt; ++t)
                for (int a = 0; a < 3; ++a) p[a] += w[t] * delta[(t * nv + v) * 3 + a];
            if (!Inside(mb, p)) ++bad;
        }
    }
    Check(bad == 0, "BoxMorphed contains every morphed vertex, negative weights included (" +
                        std::to_string(bad) + " outside)");
}

// Linear blend skinning as model_xform.glsl does it: M = sum w_i J_i, p' = M p.
void TestSkinConservative() {
    int bad = 0;
    for (int it = 0; it < 300; ++it) {
        const int nj = UI(1, 8), nv = UI(1, 60);
        std::vector<float> J(nj * 16);
        for (int j = 0; j < nj; ++j) RandomAffine(&J[j * 16], 0.5f, 1.5f);
        std::vector<Box3> group(nj);
        struct V { float p[3]; int j[4]; float w[4]; };
        std::vector<V> vs(nv);
        float sMin = 1e30f, sMax = -1e30f;
        for (V& v : vs) {
            for (int a = 0; a < 3; ++a) v.p[a] = U(-1, 1);
            float s = 0;
            for (int k = 0; k < 4; ++k) { v.j[k] = UI(0, nj - 1); v.w[k] = (UI(0, 2) == 0) ? 0.0f : U(0, 1); s += v.w[k]; }
            if (s <= 0) { v.w[0] = 1; s = 1; }
            // Normalised-integer weights are stored rounded: the sum drifts off 1.
            const float target = (it % 2) ? 1.0f : U(0.97f, 1.03f);
            for (int k = 0; k < 4; ++k) v.w[k] *= target / s;
            float sum = 0;
            for (int k = 0; k < 4; ++k) sum += v.w[k];
            sMin = std::min(sMin, sum); sMax = std::max(sMax, sum);
            for (int k = 0; k < 4; ++k) if (v.w[k] > 0) BoxAdd(group[v.j[k]], v.p);
        }
        Box3 world;
        for (int j = 0; j < nj; ++j) BoxUnion(world, BoxTransform(&J[j * 16], group[j]));
        world = BoxScaleRange(world, sMin, sMax);
        for (const V& v : vs) {
            float M[16] = {0};
            for (int k = 0; k < 4; ++k)
                for (int i = 0; i < 16; ++i) M[i] += v.w[k] * J[v.j[k] * 16 + i];
            float o[3]; Xform(M, v.p, o);
            if (!Inside(world, o)) ++bad;
        }
    }
    Check(bad == 0, "per-joint boxes bound every linear-blend skinned vertex (" + std::to_string(bad) + " outside)");
}

void TestRefractionReach() {
    int bad = 0;
    for (int it = 0; it < 2000; ++it) {
        Box3 b;
        for (int a = 0; a < 3; ++a) { b.lo[a] = U(-1, 0); b.hi[a] = b.lo[a] + U(0, 1); }
        const float t = U(0, 0.7f);
        Box3 e = b; BoxExpand(e, t);
        float d[3] = {U(-1, 1), U(-1, 1), U(-1, 1)};
        const float n = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) + 1e-6f;
        const float p[3] = {U(b.lo[0], b.hi[0]) + d[0] / n * t, U(b.lo[1], b.hi[1]) + d[1] / n * t,
                            U(b.lo[2], b.hi[2]) + d[2] / n * t};
        if (!Inside(e, p)) ++bad;
    }
    Check(bad == 0, "exit point (surface + unit dir x thickness) stays in the expanded box");
}

void TestProjection() {
    int bad = 0, behind = 0, tested = 0;
    for (int it = 0; it < 3000; ++it) {
        float clip[16], eye[3];
        RandomClip(clip, eye);
        const uint32_t W = (uint32_t)UI(16, 2000), H = (uint32_t)UI(16, 2000);
        Box3 b;
        for (int a = 0; a < 3; ++a) { b.lo[a] = U(-1.5f, 1.0f); b.hi[a] = b.lo[a] + U(0, 0.8f); }
        if (UI(0, 9) == 0) { b.lo[2] = eye[2] - 0.2f; b.hi[2] = eye[2] + 0.5f; }   // straddles the eye
        ScreenExtent e;
        const bool ok = ProjectBox(clip, b, W, H, e);
        bool anyBehind = false;
        for (int c = 0; c < 8; ++c) {
            const float p[3] = {(c & 1) ? b.hi[0] : b.lo[0], (c & 2) ? b.hi[1] : b.lo[1], (c & 4) ? b.hi[2] : b.lo[2]};
            float px, py;
            if (!ProjectPoint(clip, p, W, H, px, py)) anyBehind = true;
        }
        if (anyBehind) { if (ok) ++behind; continue; }
        if (!ok) { ++bad; continue; }
        ++tested;
        const Rect r = DrawRect(e, W, H, 2);
        for (int k = 0; k < 30; ++k) {
            const float p[3] = {U(b.lo[0], b.hi[0]), U(b.lo[1], b.hi[1]), U(b.lo[2], b.hi[2])};
            float px, py;
            if (!ProjectPoint(clip, p, W, H, px, py)) continue;
            if (px < e.x0 - 1e-3f || px > e.x1 + 1e-3f || py < e.y0 - 1e-3f || py > e.y1 + 1e-3f) ++bad;
            // A pixel whose centre is that point, if it is on screen, is in the draw rect.
            const int ix = (int)std::floor(px), iy = (int)std::floor(py);
            if (ix >= 0 && iy >= 0 && ix < (int)W && iy < (int)H &&
                (ix < r.x0 || ix >= r.x1 || iy < r.y0 || iy >= r.y1)) ++bad;
        }
    }
    Check(behind == 0, "a box reaching the eye plane has no bound");
    Check(bad == 0, "every projected point of a box in front lies in its extent and draw rect (" +
                        std::to_string(bad) + " outside, " + std::to_string(tested) + " boxes)");

    // A known case: a unit-ish frustum, the box centred on the axis maps to the centre.
    float P[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, -1, 0, 0, -0.2f, 0};   // fov 90, n=0.1
    Box3 b; b.lo[0] = -0.5f; b.hi[0] = 0.5f; b.lo[1] = -0.25f; b.hi[1] = 0.25f; b.lo[2] = -1.0f; b.hi[2] = -1.0f;
    ScreenExtent e;
    const bool ok = ProjectBox(P, b, 1000, 1000, e);
    Check(ok && std::fabs(e.x0 - 250) < 1e-3f && std::fabs(e.x1 - 750) < 1e-3f &&
              std::fabs(e.y0 - 375) < 1e-3f && std::fabs(e.y1 - 625) < 1e-3f,
          "box at z=-1, 90 deg: x 250..750, y 375..625 (y down)");
    const Rect r = DrawRect(e, 1000, 1000, 2);
    Check(r.x0 == 248 && r.x1 == 752 && r.y0 == 373 && r.y1 == 627, "draw rect = extent + 2 px");
    ScreenExtent off; off.x0 = -500; off.x1 = -100; off.y0 = 10; off.y1 = 20;
    Check(DrawRect(off, 1000, 1000, 2).empty(), "off-screen extent: empty draw rect");
    const ScreenExtent s = SampleExtent(off, 1000, 1000, 2);
    Check(s.x0 == 0 && s.x1 == 0 && s.y0 == 8 && s.y1 == 22, "off-screen extent samples the edge column");
}

// ── Exactness of the region-limited scene copy ──────────────────────────────

struct Level {
    uint32_t w = 1, h = 1;     // the image's own size at this level
    std::vector<float> t;
    float at(int x, int y) const {   // CLAMP_TO_EDGE over the whole level
        x = std::min(std::max(x, 0), (int)w - 1);
        y = std::min(std::max(y, 0), (int)h - 1);
        return t[(size_t)y * w + x];
    }
};

float Bilinear(const Level& L, float u, float v) {   // u, v in texels
    const float fu = u - 0.5f, fv = v - 0.5f;
    const int x0 = (int)std::floor(fu), y0 = (int)std::floor(fv);
    const float a = fu - x0, b = fv - y0;
    return (L.at(x0, y0) * (1 - a) + L.at(x0 + 1, y0) * a) * (1 - b) +
           (L.at(x0, y0 + 1) * (1 - a) + L.at(x0 + 1, y0 + 1) * a) * b;
}

// vkCmdBlitImage, VK_FILTER_LINEAR: dst texel centre mapped linearly into the
// source rect, bilinear with clamp to the source image's edge.
void Blit(const Level& src, Level& dst, const Rect& s, const Rect& d) {
    const float sx = (float)(s.x1 - s.x0) / (float)(d.x1 - d.x0);
    const float sy = (float)(s.y1 - s.y0) / (float)(d.y1 - d.y0);
    for (int y = d.y0; y < d.y1; ++y)
        for (int x = d.x0; x < d.x1; ++x) {
            const float u = ((float)x + 0.5f - (float)d.x0) * sx + (float)s.x0;
            const float v = ((float)y + 0.5f - (float)d.y0) * sy + (float)s.y0;
            dst.t[(size_t)y * dst.w + x] = Bilinear(src, u, v);
        }
}

std::vector<Level> MakeChain(uint32_t imgW, uint32_t imgH, uint32_t mips, uint32_t seed) {
    std::mt19937 r(seed);
    std::uniform_real_distribution<float> g(-1000.0f, 1000.0f);
    std::vector<Level> c(mips);
    for (uint32_t i = 0; i < mips; ++i) {
        c[i].w = std::max(1u, imgW >> i);
        c[i].h = std::max(1u, imgH >> i);
        c[i].t.resize((size_t)c[i].w * c[i].h);
        for (float& v : c[i].t) v = g(r);   // garbage: stale content of earlier views
    }
    return c;
}

// pbr.frag sampleSceneColor + textureLod (mipmap LINEAR): uv normalised to the
// whole image, clamped to the last written texel of the two levels.
float SampleScene(const std::vector<Level>& c, uint32_t vpW, uint32_t vpH, float uvx, float uvy, float lod) {
    const int maxLevel = (int)c.size() - 1;
    const int w0 = (int)vpW, h0 = (int)vpH;   // ivec2(viewport.xy * full0 + 0.5)
    const int l0 = std::min(std::max((int)std::floor(lod), 0), maxLevel);
    const int l1 = std::min(l0 + 1, maxLevel);
    auto hi = [&](int l, float& hx, float& hy) {
        hx = ((float)std::max(w0 >> l, 1) - 0.5f) / (float)c[l].w;
        hy = ((float)std::max(h0 >> l, 1) - 0.5f) / (float)c[l].h;
    };
    float hx0, hy0, hx1, hy1;
    hi(l0, hx0, hy0); hi(l1, hx1, hy1);
    uvx = std::min(uvx, std::min(hx0, hx1));
    uvy = std::min(uvy, std::min(hy0, hy1));
    // CLAMP_TO_EDGE sampler, lod clamped to the view's levels.
    const float lc = std::min(std::max(lod, 0.0f), (float)maxLevel);
    const int a = (int)std::floor(lc), b = std::min(a + 1, maxLevel);
    const float f = lc - (float)a;
    const float va = Bilinear(c[a], uvx * c[a].w, uvy * c[a].h);
    const float vb = Bilinear(c[b], uvx * c[b].w, uvy * c[b].h);
    return va * (1 - f) + vb * f;
}

void BuildFull(std::vector<Level>& c, const std::vector<float>& scene, uint32_t vpW, uint32_t vpH) {
    for (uint32_t y = 0; y < vpH; ++y)
        for (uint32_t x = 0; x < vpW; ++x) c[0].t[(size_t)y * c[0].w + x] = scene[(size_t)y * vpW + x];
    int mw = (int)vpW, mh = (int)vpH;
    for (size_t i = 1; i < c.size(); ++i) {
        const int nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1;
        Rect s{0, 0, mw, mh}, d{0, 0, nw, nh};
        Blit(c[i - 1], c[i], s, d);
        mw = nw; mh = nh;
    }
}

void BuildPlanned(std::vector<Level>& c, const std::vector<float>& scene, uint32_t vpW, const MipPlan& p) {
    const Rect& r0 = p.need[0];
    for (int y = r0.y0; y < r0.y1; ++y)
        for (int x = r0.x0; x < r0.x1; ++x) c[0].t[(size_t)y * c[0].w + x] = scene[(size_t)y * vpW + x];
    for (uint32_t i = 1; i < p.levels; ++i) Blit(c[i - 1], c[i], p.blitSrc[i], p.blitDst[i]);
}

void TestMipPlanExact() {
    struct Case { uint32_t vpW, vpH, imgW, imgH; };
    const Case cases[] = {
        {1280, 1600, 2560, 1600},   // half of a landscape tablet atlas (odd at 5 and 25)
        {640, 800, 1280, 800},
        {37, 23, 74, 23},           // odd from the start
        {960, 540, 1920, 540},
        {64, 64, 64, 64},
        {1, 1, 2, 1},
        {301, 1000, 602, 1000},
    };
    long mismatches = 0, samples = 0;
    double areaSaved = 0;
    int plans = 0;
    for (const Case& cs : cases) {
        uint32_t mips = 1;
        for (uint32_t d = std::max(cs.imgW, cs.imgH); d > 1; d >>= 1) ++mips;
        mips = std::min(mips, kMaxMips);
        std::vector<float> scene((size_t)cs.vpW * cs.vpH);
        for (float& v : scene) v = U(0.0f, 4.0f);
        std::vector<Level> full = MakeChain(cs.imgW, cs.imgH, mips, 7);
        BuildFull(full, scene, cs.vpW, cs.vpH);
        for (int it = 0; it < 40; ++it) {
            // A transmissive extent somewhere (sometimes off screen, sometimes the whole view).
            ScreenExtent e;
            const float cx = U(-0.2f, 1.2f) * cs.vpW, cy = U(-0.2f, 1.2f) * cs.vpH;
            const float hw = U(0.0f, 0.3f) * cs.vpW, hh = U(0.0f, 0.3f) * cs.vpH;
            e.x0 = cx - hw; e.x1 = cx + hw; e.y0 = cy - hh; e.y1 = cy + hh;
            if (it == 0) { e.x0 = -10; e.x1 = cs.vpW + 10.0f; e.y0 = -10; e.y1 = cs.vpH + 10.0f; }
            if (it % 3 == 1) {   // hugging the far edges: pbr.frag's clamp to the last written
                                 // texel pulls such samples inward at an odd-halved level
                e.x0 = cs.vpW - U(0.0f, 3.0f); e.x1 = cs.vpW + U(0.0f, 40.0f);
                e.y0 = cs.vpH - U(0.0f, 3.0f); e.y1 = cs.vpH + U(0.0f, 40.0f);
            }
            const ScreenExtent s = SampleExtent(e, cs.vpW, cs.vpH, 2.0f);
            const float maxLod = (it % 4 == 0) ? (float)(mips - 1) : U(0.0f, 0.5f) * (mips - 1);
            const MipPlan plan = PlanMips(cs.vpW, cs.vpH, cs.imgW, cs.imgH, mips, maxLod, s);
            std::vector<Level> part = MakeChain(cs.imgW, cs.imgH, mips, 1000 + it);
            BuildPlanned(part, scene, cs.vpW, plan);
            ++plans;
            areaSaved += 1.0 - (double)plan.need[0].area() / ((double)cs.vpW * cs.vpH);
            for (int k = 0; k < 400; ++k) {
                // A sample position the extent allows, then pbr.frag's own clamp.
                const float px = U(s.x0, std::max(s.x0, s.x1)), py = U(s.y0, std::max(s.y0, s.y1));
                float uvx = px / cs.imgW, uvy = py / cs.imgH;
                const float vx = (float)cs.vpW / cs.imgW, vy = (float)cs.vpH / cs.imgH;
                uvx = std::min(std::max(uvx, 0.001f), vx - 0.001f);
                uvy = std::min(std::max(uvy, 0.001f), vy - 0.001f);
                const float lod = (k % 5 == 0) ? maxLod : U(0.0f, maxLod);
                const float a = SampleScene(full, cs.vpW, cs.vpH, uvx, uvy, lod);
                const float b = SampleScene(part, cs.vpW, cs.vpH, uvx, uvy, lod);
                ++samples;
                if (a != b) {
                    if (mismatches < 5)
                        std::printf("    mismatch vp %ux%u lod %.3f uv (%.5f,%.5f): %.6f vs %.6f\n", cs.vpW, cs.vpH,
                                    lod, uvx, uvy, a, b);
                    ++mismatches;
                }
            }
            // The regions stay inside what the full path writes.
            bool inside = true;
            for (uint32_t i = 0; i < plan.levels; ++i) {
                const Rect& n = plan.need[i];
                if (n.x0 < 0 || n.y0 < 0 || n.x1 > (int)plan.writtenW[i] || n.y1 > (int)plan.writtenH[i] || n.empty())
                    inside = false;
            }
            Check(inside, "plan regions lie inside the written extent and are non-empty");
        }
    }
    Check(mismatches == 0, "region-limited chain samples bit-identically to the full chain (" +
                               std::to_string(mismatches) + " of " + std::to_string(samples) + " differ)");
    std::printf("  info  mean level-0 copy area saved over %d random plans: %.0f%%\n", plans, 100.0 * areaSaved / plans);

    // A small low-roughness extent copies a small region and builds few levels.
    ScreenExtent e; e.x0 = 600; e.x1 = 640; e.y0 = 700; e.y1 = 730;
    const MipPlan p = PlanMips(1280, 1600, 2560, 1600, 12, 0.04f * 11, SampleExtent(e, 1280, 1600, 2));
    Check(p.levels == 2, "roughness 0.04 over 12 levels reads levels 0 and 1 only");
    Check(p.need[0].area() < 70 * 50, "a 40x30 px cornea copies a few thousand texels, not the view (" +
                                         std::to_string(p.need[0].area()) + ")");
    const MipPlan q = PlanMips(1280, 1600, 2560, 1600, 12, 11.0f, SampleExtent(e, 1280, 1600, 2));
    Check(q.levels == 12 && q.need[0].area() == 1280LL * 1600, "roughness 1 needs the whole view");
}

}  // namespace

int main() {
    std::printf("transmission_bounds_tests\n");
    TestBoxBasics();
    TestTransformConservative();
    TestMorphConservative();
    TestSkinConservative();
    TestRefractionReach();
    TestProjection();
    TestMipPlanExact();
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
