// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// glTF alphaMode, the pure half. See model_alpha.h.

#include "model_alpha.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace modelalpha {

AlphaMode ParseAlphaMode(const std::string& s) {
    if (s == "MASK") return AlphaMode::Mask;
    if (s == "BLEND") return AlphaMode::Blend;
    return AlphaMode::Opaque;
}

const char* AlphaModeName(AlphaMode m) {
    switch (m) {
    case AlphaMode::Mask: return "MASK";
    case AlphaMode::Blend: return "BLEND";
    default: return "OPAQUE";
    }
}

DrawClass Classify(AlphaMode mode, float transmissionFactor) {
    if (mode == AlphaMode::Blend) return DrawClass::Blend;
    if (transmissionFactor > 0.0f) return DrawClass::Transmissive;
    return mode == AlphaMode::Mask ? DrawClass::Mask : DrawClass::Opaque;
}

SortView CentreSortView(const float* const* viewMatrices, uint32_t count) {
    SortView sv;
    if (!viewMatrices || count == 0) return sv;
    double eye[3] = {0, 0, 0}, fwd[3] = {0, 0, 0};
    uint32_t used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const float* m = viewMatrices[i];
        if (!m) continue;
        // R = upper 3x3 (column-major: R[row][col] = m[col*4+row]), t = m[12..14].
        // Camera position = -R^T t; world forward = -(third row of R).
        for (int a = 0; a < 3; ++a) {
            eye[a] -= (double)m[a * 4 + 0] * m[12] + (double)m[a * 4 + 1] * m[13] +
                      (double)m[a * 4 + 2] * m[14];
            fwd[a] -= m[a * 4 + 2];
        }
        ++used;
    }
    if (used == 0) return sv;
    const double len = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    if (!(len > 1e-12)) return sv;
    for (int a = 0; a < 3; ++a) {
        sv.eye[a] = (float)(eye[a] / used);
        sv.fwd[a] = (float)(fwd[a] / len);
    }
    sv.valid = true;
    return sv;
}

float SortDepth(const SortView& v, const float p[3]) {
    return (p[0] - v.eye[0]) * v.fwd[0] + (p[1] - v.eye[1]) * v.fwd[1] + (p[2] - v.eye[2]) * v.fwd[2];
}

void BackToFront(const std::vector<float>& depths, std::vector<uint32_t>& order) {
    // A NaN depth (degenerate transform) would break the comparator's strict
    // weak ordering, which is undefined behaviour in std::sort: draw it last.
    std::vector<float> key(depths);
    for (float& k : key)
        if (std::isnan(k)) k = -INFINITY;
    order.resize(key.size());
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(),
                     [&](uint32_t a, uint32_t b) { return key[a] > key[b]; });
}

}  // namespace modelalpha
