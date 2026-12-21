// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "thumbnail_slots.h"

#include "dxr_browser/grid_view.h"
#include "dxr_browser/layout.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace mvbrowser {

void
ThumbnailWindow(const std::vector<int64_t> &visible, const std::function<bool(int64_t)> &missing, int slots,
                std::vector<int64_t> &window)
{
	window.clear();
	if (slots <= 0) return;
	std::unordered_set<int64_t> seen;
	for (int64_t id : visible) {
		if ((int)window.size() >= slots) break;
		if (missing && missing(id)) continue;  // a plain icon for good: its slot goes further on
		if (!seen.insert(id).second) continue;
		window.push_back(id);
	}
}

void
HoldSlots(const std::vector<int64_t> &window, dxr::browser::ThumbnailFeeder &feeder,
          dxr::browser::ThumbnailCache *second)
{
	int slot = -1;
	for (int64_t id : window) {
		feeder.Use(id, slot);
		if (second != nullptr) second->Use(id, slot);
	}
}

int
MaxVisibleTiles(int columns, float viewH, float rowPitch)
{
	if (columns <= 0 || !(viewH > 0.0f) || !(rowPitch > 0.0f)) return 0;
	const int rows = (int)std::ceil(viewH / rowPitch) + 1;  // + the row cut at the other edge
	return columns * rows;
}

TouchGrid
TouchGridLayout(float wPx, float pxPerDp)
{
	TouchGrid g;
	const float dp = pxPerDp > 0.0f ? pxPerDp : 1.0f;
	g.margin = std::round(16.0f * dp);
	g.gutter = std::round(12.0f * dp);
	g.barH = std::round(64.0f * dp);
	const float inner = std::max(0.0f, wPx - 2.0f * g.margin);
	g.columns = dxr::browser::GridColumns(inner / dp);
	g.tile = dxr::browser::GridView::TileWidth(inner, g.columns, g.gutter, std::round(280.0f * dp));  // a few big tiles read better than a row of small ones
	return g;
}

int
TouchMaxVisibleTiles(float wPx, float hPx, float pxPerDp, float captionPx)
{
	const TouchGrid g = TouchGridLayout(wPx, pxPerDp);
	if (!(g.tile > 0.0f)) return 0;
	return MaxVisibleTiles(g.columns, std::max(0.0f, hPx - g.barH), g.tile + std::max(0.0f, captionPx) + g.gutter);
}

int
TouchThumbnailSlots(float wPx, float hPx, float pxPerDp, float captionPx, int minSlots, int capSlots)
{
	const int need = std::max(TouchMaxVisibleTiles(wPx, hPx, pxPerDp, captionPx),
	                          TouchMaxVisibleTiles(hPx, wPx, pxPerDp, captionPx));
	return std::max(minSlots, std::min(capSlots, need));
}

} // namespace mvbrowser
