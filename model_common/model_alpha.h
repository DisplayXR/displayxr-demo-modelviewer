// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  glTF alphaMode: the pure half (no Vulkan, no glm). Material
 *         classification into draw passes and the back-to-front order of the
 *         BLEND primitives. The renderer (model_renderer.cpp) owns the GPU half;
 *         tests/model_alpha_tests.cpp checks this half.
 *
 * Draw order in ModelRenderer::renderEye:
 *   1. OPAQUE and MASK, in file order (MASK discards below alphaCutoff; with
 *      MSAA its edge is a sharpened coverage mask, see pbr.frag).
 *   2. Transmissive (KHR_materials_transmission), refracting a copy of 1.
 *   3. BLEND, sorted back to front, depth test on, depth write off,
 *      premultiplied "over". A BLEND material that also transmits is drawn
 *      here, not in 2: it still samples the opaque copy, and is blended.
 *
 * The sort is ONE order per frame for every view, computed from the centre of
 * the views (setBlendSortViews). On a 3D display each eye sees its own view;
 * per-view orders that disagree would show as flicker between them.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace modelalpha {

// glTF material.alphaMode. Values are what pbr.frag reads (MatExt p10.x).
enum class AlphaMode : uint8_t { Opaque = 0, Mask = 1, Blend = 2 };

// glTF spec strings; anything else (or empty) is OPAQUE, the spec default.
AlphaMode ParseAlphaMode(const std::string& s);
const char* AlphaModeName(AlphaMode m);

// Which pass draws a primitive (see the file comment).
enum class DrawClass : uint8_t { Opaque, Mask, Transmissive, Blend };
DrawClass Classify(AlphaMode mode, float transmissionFactor);

// One viewpoint for the whole frame: the mean of the views' eye positions and
// of their forward axes. viewMatrices are column-major world->view (OpenGL
// convention, the camera looks down -Z), as renderEye takes them.
struct SortView {
    float eye[3] = {0, 0, 0};
    float fwd[3] = {0, 0, -1};
    bool valid = false;
};
SortView CentreSortView(const float* const* viewMatrices, uint32_t count);

// View-space depth of a world point along the sort view's forward axis
// (larger = farther).
float SortDepth(const SortView& v, const float p[3]);

// Indices of `depths` ordered far to near. STABLE: equal depths keep their
// input order, which is the file order. Shell fur relies on that: every shell
// of a body shares one centre, so the tie keeps the author's inner-to-outer
// order.
void BackToFront(const std::vector<float>& depths, std::vector<uint32_t>& order);

}  // namespace modelalpha
