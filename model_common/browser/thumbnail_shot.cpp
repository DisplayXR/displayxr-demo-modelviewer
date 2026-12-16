// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "thumbnail_shot.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mvbrowser {

namespace {

constexpr uint8_t kCoveredAlpha = 8;

} // namespace

void
ThumbnailViewMatrices(const ThumbnailShot &shot, float vH, int view, float viewOut[16], float projOut[16])
{
	const float m2v = shot.canvasHeightM > 0.0f ? vH / shot.canvasHeightM : 1.0f;
	const float ex = (view == 0 ? -0.5f : 0.5f) * shot.ipd * m2v;
	const float ez = shot.viewerZ * m2v;
	// View: the rig is the identity, so only the eye's translation.
	std::memset(viewOut, 0, 16 * sizeof(float));
	viewOut[0] = viewOut[5] = viewOut[10] = viewOut[15] = 1.0f;
	viewOut[12] = -ex;
	viewOut[13] = 0.0f;
	viewOut[14] = -ez;
	// Kooima: the canvas [-vH/2, vH/2]^2 at z = 0, seen from (ex, 0, ez). Near one display
	// height in front of the glass, far far behind it (dxr::ResolveClipPlanes, opaque).
	const float n = std::max(ez - vH, 0.05f * ez);
	const float f = ez + 1000.0f * vH;
	const float h = 0.5f * vH;
	const float l = (-h - ex) * n / ez, r = (h - ex) * n / ez;
	const float b = -h * n / ez, t = h * n / ez;
	std::memset(projOut, 0, 16 * sizeof(float));
	projOut[0] = 2.0f * n / (r - l);
	projOut[5] = 2.0f * n / (t - b);
	projOut[8] = (r + l) / (r - l);
	projOut[9] = (t + b) / (t - b);
	projOut[10] = f / (n - f);
	projOut[11] = -1.0f;
	projOut[14] = n * f / (n - f);
}

bool
ThumbnailCropBox(const uint8_t *rgba0, const uint8_t *rgba1, uint32_t w, uint32_t h, size_t strideBytes, float margin,
                 ThumbnailCrop &out)
{
	int x0 = (int)w, y0 = (int)h, x1 = -1, y1 = -1;
	for (const uint8_t *img : {rgba0, rgba1}) {
		if (img == nullptr) continue;
		for (uint32_t y = 0; y < h; ++y) {
			const uint8_t *row = img + (size_t)y * strideBytes;
			for (uint32_t x = 0; x < w; ++x) {
				if (row[x * 4 + 3] <= kCoveredAlpha) continue;
				x0 = std::min(x0, (int)x);
				x1 = std::max(x1, (int)x);
				y0 = std::min(y0, (int)y);
				y1 = std::max(y1, (int)y);
			}
		}
	}
	if (x1 < x0 || y1 < y0) return false;
	const int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
	int side = (int)std::lround((float)std::max(bw, bh) * margin);
	side = std::max(1, std::min(side, (int)std::min(w, h)));
	const float cx = 0.5f * (float)(x0 + x1 + 1), cy = 0.5f * (float)(y0 + y1 + 1);
	int left = (int)std::lround(cx - 0.5f * (float)side), top = (int)std::lround(cy - 0.5f * (float)side);
	left = std::max(0, std::min(left, (int)w - side));
	top = std::max(0, std::min(top, (int)h - side));
	out.left = left;
	out.top = top;
	out.side = side;
	return true;
}

void
ThumbnailResample(const uint8_t *src, size_t strideBytes, const ThumbnailCrop &crop, uint8_t *dst, uint32_t dstWidth,
                  uint32_t dstX, uint32_t dstSide)
{
	if (crop.side <= 0 || dstSide == 0) return;
	const double scale = (double)crop.side / (double)dstSide;  // source pixels per output pixel
	for (uint32_t oy = 0; oy < dstSide; ++oy) {
		const double sy0 = crop.top + oy * scale, sy1 = sy0 + scale;
		for (uint32_t ox = 0; ox < dstSide; ++ox) {
			const double sx0 = crop.left + ox * scale, sx1 = sx0 + scale;
			double acc[4] = {0, 0, 0, 0}, wsum = 0.0;
			// Box filter: every source pixel the output pixel covers, by its covered area
			// (a scale below 1, an enlargement, degrades to nearest-ish sampling).
			for (int sy = (int)std::floor(sy0); sy < (int)std::ceil(sy1); ++sy) {
				const double wy = std::min(sy1, (double)sy + 1.0) - std::max(sy0, (double)sy);
				if (wy <= 0.0) continue;
				const uint8_t *row = src + (size_t)sy * strideBytes;
				for (int sx = (int)std::floor(sx0); sx < (int)std::ceil(sx1); ++sx) {
					const double wx = std::min(sx1, (double)sx + 1.0) - std::max(sx0, (double)sx);
					if (wx <= 0.0) continue;
					const double wgt = wx * wy;
					for (int c = 0; c < 4; ++c) acc[c] += wgt * row[sx * 4 + c];
					wsum += wgt;
				}
			}
			uint8_t *o = dst + ((size_t)oy * dstWidth + dstX + ox) * 4;
			for (int c = 0; c < 4; ++c) {
				o[c] = (uint8_t)std::lround(wsum > 0.0 ? std::min(255.0, acc[c] / wsum) : 0.0);
			}
		}
	}
}

bool
ComposeThumbnailPair(const ThumbnailCapture &cap, const ThumbnailShot &shot, std::vector<uint8_t> &out,
                     uint32_t &width, uint32_t &height)
{
	const uint32_t R = cap.viewPx;
	if (R == 0 || shot.side == 0 || cap.rgba.size() < (size_t)2 * R * 2 * R * 4) return false;
	const uint8_t *px = cap.rgba.data();
	const size_t stride = (size_t)2 * R * 4;
	const uint8_t *colour[2] = {px, px + (size_t)R * 4};
	const uint8_t *mask[2] = {px + (size_t)R * stride, px + (size_t)R * stride + (size_t)R * 4};
	ThumbnailCrop crop;
	if (!ThumbnailCropBox(mask[0], mask[1], R, R, stride, shot.margin, crop)) return false;
	width = 2 * shot.side;
	height = shot.side;
	out.assign((size_t)width * height * 4, 0);
	for (int v = 0; v < 2; ++v) {
		ThumbnailResample(colour[v], stride, crop, out.data(), width, (uint32_t)v * shot.side, shot.side);
	}
	return true;
}

} // namespace mvbrowser
