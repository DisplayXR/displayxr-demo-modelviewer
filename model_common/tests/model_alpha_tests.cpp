// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for model_alpha.h: alphaMode parsing, the pass each
 *         material lands in, the per-frame centre viewpoint, and the
 *         back-to-front order of BLEND primitives (stable on ties, one order
 *         for every view). No OpenXR, no Vulkan: one console exe, exit 0 = pass.
 */

#include "model_alpha.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace modelalpha;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string& what) {
    ++g_checks;
    std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
    if (!cond) ++g_failures;
}

bool Near(float a, float b, float tol = 1e-5f) { return std::fabs(a - b) <= tol; }

// Column-major world->view for a camera at `eye` looking down -Z (identity
// rotation): translation = -eye.
void ViewAt(const float eye[3], float m[16]) {
    for (int i = 0; i < 16; ++i) m[i] = (i % 5 == 0) ? 1.0f : 0.0f;
    m[12] = -eye[0];
    m[13] = -eye[1];
    m[14] = -eye[2];
}

// Camera at `eye`, turned `yaw` radians about +Y.
void ViewYaw(const float eye[3], float yaw, float m[16]) {
    // World->view = R^T * T(-eye), R = rotY(yaw).
    const float c = std::cos(yaw), s = std::sin(yaw);
    // R^T (column-major): rotY(-yaw).
    float r[9] = {c, 0, s, 0, 1, 0, -s, 0, c};   // columns of R^T
    for (int i = 0; i < 16; ++i) m[i] = 0;
    for (int col = 0; col < 3; ++col)
        for (int row = 0; row < 3; ++row) m[col * 4 + row] = r[col * 3 + row];
    m[15] = 1;
    for (int row = 0; row < 3; ++row)
        m[12 + row] = -(m[row] * eye[0] + m[4 + row] * eye[1] + m[8 + row] * eye[2]);
}

void TestParse() {
    std::printf("parse\n");
    Check(ParseAlphaMode("OPAQUE") == AlphaMode::Opaque, "OPAQUE");
    Check(ParseAlphaMode("MASK") == AlphaMode::Mask, "MASK");
    Check(ParseAlphaMode("BLEND") == AlphaMode::Blend, "BLEND");
    Check(ParseAlphaMode("") == AlphaMode::Opaque, "absent -> OPAQUE (spec default)");
    Check(ParseAlphaMode("blend") == AlphaMode::Opaque, "case-sensitive: 'blend' is not a glTF value");
    Check(std::string(AlphaModeName(AlphaMode::Blend)) == "BLEND", "name round-trips");
}

void TestClassify() {
    std::printf("classify\n");
    Check(Classify(AlphaMode::Opaque, 0.0f) == DrawClass::Opaque, "opaque");
    Check(Classify(AlphaMode::Mask, 0.0f) == DrawClass::Mask, "mask");
    Check(Classify(AlphaMode::Blend, 0.0f) == DrawClass::Blend, "blend");
    Check(Classify(AlphaMode::Opaque, 1.0f) == DrawClass::Transmissive, "transmissive opaque -> transmission pass");
    Check(Classify(AlphaMode::Mask, 0.5f) == DrawClass::Transmissive, "transmissive mask -> transmission pass");
    Check(Classify(AlphaMode::Blend, 1.0f) == DrawClass::Blend, "transmissive blend -> blend pass (after transmission)");
}

void TestCentreView() {
    std::printf("centre view\n");
    const float e0[3] = {-0.032f, 0.1f, 0.6f}, e1[3] = {0.032f, 0.1f, 0.6f};
    float v0[16], v1[16];
    ViewAt(e0, v0);
    ViewAt(e1, v1);
    const float* views[2] = {v0, v1};
    const SortView sv = CentreSortView(views, 2);
    Check(sv.valid, "valid");
    Check(Near(sv.eye[0], 0.0f) && Near(sv.eye[1], 0.1f) && Near(sv.eye[2], 0.6f), "eye = mean of the two eyes");
    Check(Near(sv.fwd[0], 0.0f) && Near(sv.fwd[1], 0.0f) && Near(sv.fwd[2], -1.0f), "forward = -Z");

    float vy[16];
    const float eye[3] = {1.0f, 2.0f, 3.0f};
    ViewYaw(eye, 0.5f, vy);
    const float* one[1] = {vy};
    const SortView s1 = CentreSortView(one, 1);
    Check(Near(s1.eye[0], 1.0f, 1e-4f) && Near(s1.eye[1], 2.0f, 1e-4f) && Near(s1.eye[2], 3.0f, 1e-4f),
          "eye recovered from a rotated view");
    // rotY(0.5) applied to -Z: (-sin, 0, -cos).
    Check(Near(s1.fwd[0], -std::sin(0.5f), 1e-4f) && Near(s1.fwd[2], -std::cos(0.5f), 1e-4f),
          "forward follows the rotation");
    Check(!CentreSortView(nullptr, 0).valid, "no views -> invalid");
}

void TestOrder() {
    std::printf("order\n");
    // Three quads written nearest first (alpha_test.glb's BLEND column).
    const float eL[3] = {-0.04f, 0, 3}, eR[3] = {0.04f, 0, 3};
    float vL[16], vR[16];
    ViewAt(eL, vL);
    ViewAt(eR, vR);
    const float* views[2] = {vL, vR};
    const SortView sv = CentreSortView(views, 2);
    const float pts[3][3] = {{0, 0, 0.6f}, {0, 0, 0.4f}, {0, 0, 0.2f}};
    std::vector<float> d;
    for (const auto& p : pts) d.push_back(SortDepth(sv, p));
    std::vector<uint32_t> order;
    BackToFront(d, order);
    Check(order == std::vector<uint32_t>({2, 1, 0}), "far (z=0.2) first, near (z=0.6) last");

    // Ties keep input order: shell fur's shells share one centre.
    std::vector<float> ties(20, 1.5f);
    BackToFront(ties, order);
    bool inOrder = true;
    for (uint32_t i = 0; i < order.size(); ++i) inOrder = inOrder && order[i] == i;
    Check(inOrder, "20 equal depths keep file order (stable)");

    // Ties broken only among equals: [shell, shell, far quad, shell].
    BackToFront({1.0f, 1.0f, 5.0f, 1.0f}, order);
    Check(order == std::vector<uint32_t>({2, 0, 1, 3}), "a farther primitive moves ahead; equals keep order");

    // NaN must not break the sort (strict weak ordering).
    BackToFront({1.0f, NAN, 3.0f}, order);
    Check(order == std::vector<uint32_t>({2, 0, 1}), "NaN depth sorts last, others still ordered");

    // The point of one order per frame: two points whose order differs between
    // the left and right eye get ONE order from the centre view. Points at the
    // same depth along -Z but off to the sides: distance from each eye differs,
    // but SortDepth is along the shared forward axis, so they tie and keep
    // file order for both eyes.
    const float a[3] = {-0.5f, 0, 0}, b[3] = {0.5f, 0, 0};
    BackToFront({SortDepth(sv, a), SortDepth(sv, b)}, order);
    Check(order == std::vector<uint32_t>({0, 1}), "lateral pair: planar depth ties, file order for every view");
}

}  // namespace

int main() {
    TestParse();
    TestClassify();
    TestCentreView();
    TestOrder();
    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
