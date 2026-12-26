// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The pure maths of a model's thumbnail (model_thumbnail.h): the fixed rig's two views, the
// square crop shared by both views, and the resample. No Vulkan, no renderer: unit-tested
// in model_common/tests/thumbnail_tests.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mvbrowser {

// The capture rig (see above). The defaults are the samples' rig. The depth a tile shows
// against its width goes with ipd / viewerZ, whatever the tile's size: 0.12 sits between a
// hand-held panel's viewer and a desk panel's, so a model keeps about its true proportions
// on both. (The first rig stood at 1.2 m: every model looked pressed flat.)
struct ThumbnailShot {
	uint32_t viewPx = 768;          // each view is rendered at viewPx x viewPx ...
	uint32_t side = 512;            // ... and cropped and resampled to side x side
	float canvasFill = 0.6f;        // the model's larger fit extent on the canvas's height
	float canvasHeightM = 0.194f;   // the canvas's physical height (sim_display's panel)
	float viewerZ = 0.5f;           // the fixed viewer's distance from the canvas, metres
	float ipd = 0.06f;              // the fixed viewer's eye separation, metres
	float depthFront = 1.0f / 3.0f; // the share of the depth in front of the glass
	float margin = 1.12f;           // the crop box = the silhouettes' larger side x this
};

// The fixed viewer's view `view` (0 = left, 1 = right) of a square canvas `vH` high,
// centred on the locate origin in the plane z = 0: an off-axis (Kooima) frustum,
// column-major, Vulkan depth [0, 1], right-handed, looking down -z. The eyes sit at
// (-+ipd/2, 0, viewerZ) x vH / canvasHeightM.
void ThumbnailViewMatrices(const ThumbnailShot &shot, float vH, int view, float viewOut[16], float projOut[16]);

// The square crop box (left, top, side, in view pixels) shared by both views: the union of
// the two silhouettes' boxes (alpha > 8), its larger side x `margin`, centred on it, then
// moved (and if need be shrunk) to stay inside the w x h view. False: nothing covered.
struct ThumbnailCrop {
	int left = 0, top = 0, side = 0;
};
bool ThumbnailCropBox(const uint8_t *rgba0, const uint8_t *rgba1, uint32_t w, uint32_t h, size_t strideBytes,
                      float margin, ThumbnailCrop &out);

// Area-average `crop` of an RGBA picture (rows `strideBytes` apart) into dst (dstSide x
// dstSide, at column dstX of a dstWidth-wide RGBA picture).
void ThumbnailResample(const uint8_t *src, size_t strideBytes, const ThumbnailCrop &crop, uint8_t *dst,
                       uint32_t dstWidth, uint32_t dstX, uint32_t dstSide);

// A capture as the GPU wrote it (model_thumbnail.h): one (2 viewPx) x (2 viewPx) RGBA8
// picture, rows top-down, the opaque views in the top row (the left view on the left) and
// the see-through ones, whose alpha is the silhouette, below.
struct ThumbnailCapture {
	std::vector<uint8_t> rgba;
	uint32_t viewPx = 0;
};

// The view pair of a capture: out = (2 x shot.side) x shot.side RGBA8, both views cropped
// to ThumbnailCropBox of the silhouettes and resampled. CPU only, so it runs on the
// writer's thread, not the render thread. False: nothing covered (or a malformed capture).
bool ComposeThumbnailPair(const ThumbnailCapture &cap, const ThumbnailShot &shot, std::vector<uint8_t> &out,
                          uint32_t &width, uint32_t &height);

} // namespace mvbrowser
