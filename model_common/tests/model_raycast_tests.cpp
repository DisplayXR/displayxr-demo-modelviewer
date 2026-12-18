// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for model_raycast.h: a ray hits the nearest surface, and a
 *         build that is told to stop stops early, leaves the caster empty and
 *         reports it. No OpenXR, no Vulkan: one console exe, exit 0 = every case
 *         passed.
 */

#include "model_loader.h"
#include "model_raycast.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string& what) {
    ++g_checks;
    std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
    if (!cond) ++g_failures;
}

// An n x n grid of quads (2 n^2 triangles) in the plane z = `z`, spanning [-1, 1]^2.
void Grid(int n, float z, std::vector<ModelVertex>& verts, std::vector<uint32_t>& idx,
          std::vector<ModelPrimitive>& prims) {
    const uint32_t base = (uint32_t)verts.size();
    const uint32_t first = (uint32_t)idx.size();
    for (int y = 0; y <= n; ++y)
        for (int x = 0; x <= n; ++x) {
            ModelVertex v{};
            v.pos[0] = -1.0f + 2.0f * (float)x / (float)n;
            v.pos[1] = -1.0f + 2.0f * (float)y / (float)n;
            v.pos[2] = z;
            verts.push_back(v);
        }
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const uint32_t a = base + (uint32_t)(y * (n + 1) + x), b = a + 1, c = a + (uint32_t)(n + 1), d = c + 1;
            idx.insert(idx.end(), {a, b, d, a, d, c});
        }
    ModelPrimitive p{};
    p.firstIndex = first;
    p.indexCount = (uint32_t)idx.size() - first;
    for (int k = 0; k < 16; ++k) p.modelMatrix[k] = (k % 5 == 0) ? 1.0f : 0.0f;
    prims.push_back(p);
}

}  // namespace

int main() {
    std::vector<ModelVertex> verts;
    std::vector<uint32_t> idx;
    std::vector<ModelPrimitive> prims;
    Grid(300, 0.5f, verts, idx, prims);   // 180,000 triangles
    Grid(10, -0.25f, verts, idx, prims);  // a second cluster, nearer to the ray below

    std::printf("build, then cast\n");
    ModelRaycaster rc;
    int polls = 0;
    const bool built = rc.build(verts, idx, prims, [&] { ++polls; return false; });
    rc.updateTransforms(prims, nullptr, 0);
    Check(built, "an uninterrupted build returns true");
    Check(rc.triangleCount() == 180000u + 200u, "every triangle is in it");
    Check(rc.clusterCount() == 2u, "one cluster per primitive");
    Check(polls > 1, "a large build polls its stop more than once (" + std::to_string(polls) + ")");
    const float o[3] = {0.1f, 0.2f, -5.0f}, d[3] = {0.0f, 0.0f, 1.0f};
    float t = 0.0f;
    Check(rc.raycast(o, d, t) && std::fabs(t - 4.75f) < 1e-4f, "the ray stops at the nearer grid");
    const float miss[3] = {3.0f, 0.0f, -5.0f};
    Check(!rc.raycast(miss, d, t), "a ray beside the grids misses");

    std::printf("a build that is told to stop\n");
    for (int stopAt : {1, 2, 5}) {
        ModelRaycaster s;
        int n = 0;
        const bool ok = s.build(verts, idx, prims, [&] { return ++n >= stopAt; });
        Check(!ok, "stop at poll " + std::to_string(stopAt) + ": build returns false");
        Check(n == stopAt, "  and polls no more after it (" + std::to_string(n) + ")");
        Check(s.empty() && s.triangleCount() == 0, "  and leaves the caster empty");
        Check(!s.raycast(o, d, t), "  so a ray hits nothing");
    }

    std::printf("the same caster built again after a stop\n");
    {
        ModelRaycaster s;
        s.build(verts, idx, prims, [] { return true; });
        Check(s.build(verts, idx, prims), "builds without a stop function");
        s.updateTransforms(prims, nullptr, 0);
        Check(s.raycast(o, d, t) && std::fabs(t - 4.75f) < 1e-4f, "  and casts as before");
    }

    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
