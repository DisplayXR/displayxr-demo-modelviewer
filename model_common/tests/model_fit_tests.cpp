// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for common/model_fit.h's portrait rule: landscape and
 *         square canvases keep the web rule bit for bit, portrait only ever
 *         frames LARGER, the blend is continuous, and the numbers for a
 *         helmet-like model match the derivation in the header. No OpenXR, no
 *         Vulkan: one console exe, exit 0 = every case passed.
 */

#include "model_fit.h"

#include <cmath>
#include <cstdio>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string& what) {
    ++g_checks;
    std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
    if (!cond) ++g_failures;
}

bool Near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

// Fit extents + turn radii as the viewer measured them (robust centring).
struct Sample { const char* name; float ext[3]; float r99, rMax; };
const Sample kSamples[] = {
    {"helmet", {1.69f, 1.68f, 1.86f}, 0.98f, 1.05f},
    {"fox", {53.7f, 71.0f, 144.3f}, 76.5f, 81.2f},
    {"cesium man", {1.03f, 1.49f, 0.94f}, 0.54f, 0.54f},
    {"tall box", {1.09f, 3.21f, 1.26f}, 0.67f, 0.86f},
    {"tree", {14.97f, 16.49f, 14.79f}, 8.44f, 9.34f},
    {"flat turtle", {0.81f, 0.38f, 0.87f}, 0.45f, 0.57f},
};

} // namespace

int main() {
    using namespace modelviewer;

    std::printf("PortraitWeight\n");
    Check(PortraitWeight(2.22f) == 0.0f, "phone landscape: web rule");
    Check(PortraitWeight(1.0f) == 0.0f, "square: web rule");
    Check(PortraitWeight(0.75f) == 1.0f, "aspect 0.75: portrait rule");
    Check(PortraitWeight(0.45f) == 1.0f, "phone portrait: portrait rule");
    Check(Near(PortraitWeight(0.875f), 0.5f, 1e-6f), "half way: half blend");
    Check(PortraitWeight(0.0f) == 0.0f && PortraitWeight(-1.0f) == 0.0f, "no viewport: web rule");

    std::printf("Landscape/square identical to the web rule\n");
    const float landscape[][2] = {{2400, 1080}, {2560, 1600}, {1280, 720}, {1000, 1000}};
    for (const Sample& s : kSamples) {
        const FitContent c = MakeFitContent(s.ext, s.r99, s.rMax);
        for (const auto& vp : landscape) {
            const float web = FitVHeight(s.ext, vp[0], vp[1]);
            const float now = FitVHeightContent(c, vp[0], vp[1]);
            Check(now == web, std::string(s.name) + " " + std::to_string((int)vp[0]) + "x" +
                                  std::to_string((int)vp[1]) + ": bit-identical");
        }
    }

    std::printf("Portrait never frames smaller than the web rule, never larger than the opening width allows\n");
    const float portrait[][2] = {{1080, 2400}, {1600, 2560}, {900, 1000}};
    for (const Sample& s : kSamples) {
        const FitContent c = MakeFitContent(s.ext, s.r99, s.rMax);
        for (const auto& vp : portrait) {
            const float a = vp[0] / vp[1];
            const float web = FitVHeight(s.ext, vp[0], vp[1]);
            const float now = FitVHeightContent(c, vp[0], vp[1]);
            const std::string tag = std::string(s.name) + " " + std::to_string((int)vp[0]) + "x" + std::to_string((int)vp[1]);
            Check(now <= web, tag + ": vHeight <= web rule (" + std::to_string(now) + " <= " + std::to_string(web) + ")");
            Check(s.ext[0] / (now * a) <= dxr::kAutoFitDefaultFill * 1.0001f, tag + ": opening width within the fill");
            Check(s.ext[1] / now <= dxr::kAutoFitDefaultFill * 1.0001f, tag + ": height within the fill");
            Check(2.0f * s.rMax / (now * a) <= kTurnHullFill * 1.0001f, tag + ": the farthest vertex stays on the canvas");
            Check(FitVHeightContent(c, vp[0], vp[1], dxr::kAutoFitDefaultFill, false) == web, tag + ": portrait=false -> web rule");
        }
    }

    std::printf("Continuity through square\n");
    for (const Sample& s : kSamples) {
        const FitContent c = MakeFitContent(s.ext, s.r99, s.rMax);
        const float above = FitVHeightContent(c, 1000.0f, 1000.0f);
        const float below = FitVHeightContent(c, 999.0f, 1000.0f);
        Check(std::fabs(above - below) / above < 0.02f, std::string(s.name) + ": no jump across aspect 1");
    }

    std::printf("Unknown turn radii keep the web rule's width\n");
    {
        const FitContent c = MakeFitContent(kSamples[0].ext, 0.0f, 0.0f);
        const float web = FitVHeight(kSamples[0].ext, 1080, 2400);
        Check(FitVHeightContent(c, 1080, 2400) == web, "helmet, no radii: web rule");
    }

    std::printf("Helmet on a 1080x2400 phone (the header's numbers)\n");
    {
        const Sample& s = kSamples[0];
        const FitContent c = MakeFitContent(s.ext, s.r99, s.rMax);
        const float a = 1080.0f / 2400.0f;
        const float web = FitVHeight(s.ext, 1080, 2400);
        const float now = FitVHeightContent(c, 1080, 2400);
        Check(Near(s.ext[1] / web, 0.24f, 0.01f), "web rule: 24% of the height");
        Check(Near(s.ext[0] / (web * a), 0.54f, 0.01f), "web rule: 54% of the width");
        // turnW = max(2 x 0.98 / 0.9, 2 x 1.05) = 2.178 binds just above the
        // opening width (1.69 / 0.8 = 2.11): 99% of the surface at 90% of the
        // width at every angle, the opening pose at 78%.
        Check(Near(s.ext[0] / (now * a), 0.776f, 0.01f), "portrait: the opening pose fills 78% of the width");
        Check(Near(web / now, 1.44f, 0.02f), "portrait: 1.44x larger");
        Check(std::string(FitBoundByContent(c, a)) == "portrait: turn width", "bound by the turn width");
    }
    {
        const Sample& s = kSamples[2];
        const FitContent c = MakeFitContent(s.ext, s.r99, s.rMax);
        Check(std::string(FitBoundByContent(c, 0.45f)) == "portrait: opening width", "cesium man: bound by the opening width");
    }
    {
        const Sample& s = kSamples[1];
        const FitContent c = MakeFitContent(s.ext, s.r99, s.rMax);
        Check(std::string(FitBoundByContent(c, 0.45f)) == "portrait: turn width", "fox: bound by the turn");
    }

    std::printf("Clip sweep folds into the rest-pose turn radius\n");
    {
        // Full sweep: the clip replaces the rest pose (a T-pose rest the clip
        // never shows must not shrink the model).
        Check(FoldClipTurnRMax(1.5f, 1.1f, 0.9f, false) == 1.1f, "full sweep replaces the rest-pose maximum");
        Check(FoldClipTurnRMax(1.0f, 1.3f, 0.9f, false) == 1.3f, "full sweep can grow it");
        // Subsampled sweep (dense mesh): a lower bound, so the exact
        // all-vertex rest-pose maximum survives (a constant clip with a
        // protrusion at a skipped index keeps its protrusion).
        Check(FoldClipTurnRMax(1.5f, 1.1f, 0.9f, true) == 1.5f, "subsampled sweep keeps the rest-pose maximum");
        Check(FoldClipTurnRMax(1.0f, 1.3f, 0.9f, true) == 1.3f, "subsampled sweep can still grow it");
        Check(FoldClipTurnRMax(0.5f, 0.6f, 0.9f, true) == 0.9f, "never below r99");
        Check(FoldClipTurnRMax(0.5f, 0.6f, 0.9f, false) == 0.9f, "never below r99 (full sweep)");
    }

    std::printf("Animated framing box: the pose held most of the clip, not the swept union\n");
    {
        // A brief excursion: 18 samples at rest (y -0.83..5.79), 6 flying (0.6..6.96),
        // the shape of the bundled jetpack sample's clip.
        float mn[24], mx[24], scratch[24];
        for (int k = 0; k < 24; ++k) {
            const bool fly = k >= 11 && k < 17;
            mn[k] = -0.83f; mx[k] = fly ? 6.96f : 5.79f;
        }
        float lo = 0.0f, hi = 0.0f;
        const bool capped = AnimatedFramingAxis(mn, mx, 24, -0.83f, 6.96f, scratch, &lo, &hi);
        Check(capped, "excursion: capped");
        Check(Near(0.5f * (lo + hi), 2.48f, 1e-3f), "excursion: centred on the rest pose (2.48, not the union's 3.07)");
        Check(lo <= -0.83f && hi >= 5.79f, "excursion: the rest pose (pedestal included) fits");
        Check(Near(hi - lo, kAnimBoxGrowCap * 6.62f, 1e-3f), "excursion: size = cap x the rest pose");
    }
    {
        // Motion in place (a walk cycle): within the cap, so the union is kept bit for bit.
        float mn[24], mx[24], scratch[24];
        for (int k = 0; k < 24; ++k) {
            const float s = 0.02f * std::sin(0.5f * (float)k);
            mn[k] = -0.27f + s; mx[k] = 0.31f - s;
        }
        float umn = mn[0], umx = mx[0];
        for (int k = 1; k < 24; ++k) { umn = std::fmin(umn, mn[k]); umx = std::fmax(umx, mx[k]); }
        float lo = 0.0f, hi = 0.0f;
        const bool capped = AnimatedFramingAxis(mn, mx, 24, umn, umx, scratch, &lo, &hi);
        Check(!capped && lo == umn && hi == umx, "in place: the swept union, unchanged");
    }
    {
        float lo = 1.0f, hi = 2.0f, scratch[1];
        Check(!AnimatedFramingAxis(nullptr, nullptr, 0, -1.0f, 3.0f, scratch, &lo, &hi) && lo == -1.0f && hi == 3.0f,
              "no samples: the union");
    }

    std::printf("\n%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
