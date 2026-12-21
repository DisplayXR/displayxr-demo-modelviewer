// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Which tiles may hold a thumbnail slot, and how many slots the Library's atlas needs.
// Pure logic, render thread; unit-tested in tests/thumbnail_tests.cpp.
//
// The rule: a tile that is on screen and has its picture uploaded never loses its slot to
// another tile on screen. displayxr::browser's ThumbnailCache protects only the slots drawn
// in the CURRENT frame, and the browser pumps the feeder before it draws, so with more
// tiles on screen than slots the least recently drawn slot (a tile drawn last frame, still
// on screen) was handed to another tile every frame and the two re-asked for each other's
// slot in turn: tiles switched between picture and plain icon. Here, before the pump:
//
//   1. the feeder's window is the first `slots` visible tiles in grid order (top-left
//      first) that the provider can make a picture for (not Missing()); the rest are never
//      asked for, so they keep the plain icon steadily;
//   2. the slots of the tiles in that window are marked drawn this frame (Use), so a new
//      picture takes an empty slot, else one of a tile off screen (or past the window).
//
// So with more tiles on screen than slots nothing moves while the page stands still. After a
// scroll back up, a tile past the window that still holds a picture from before can give
// its slot, once, to a tile nearer the top-left; it is not asked for again, so it does not
// take it back.
//
// The cleaner home for the rule is ThumbnailFeeder::Pump itself (never evict a slot whose id
// is in the window); until displayxr-common does that, this wrapper is the app's side.
#pragma once

#include "dxr_browser/thumbnail_cache.h"
#include "dxr_browser/thumbnail_feeder.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace mvbrowser {

// `visible`: the ids of the tiles on screen, in grid order. `missing(id)`: the provider has
// no picture for it (a plain icon for good). Fills `window` with at most `slots` ids.
void ThumbnailWindow(const std::vector<int64_t> &visible, const std::function<bool(int64_t)> &missing, int slots,
                     std::vector<int64_t> &window);

// Mark the slots of `window`'s ids drawn this frame in each cache, so no new picture takes
// them. Call after NextFrame() and before Pump().
void HoldSlots(const std::vector<int64_t> &window, dxr::browser::ThumbnailFeeder &feeder,
               dxr::browser::ThumbnailCache *second);

// The most tiles a grid view shows at once: `columns` per row, and as many rows as reach
// into a view `viewH` tall at a row pitch `rowPitch` (tile + caption + gutter), one more
// for the row cut at each edge while it scrolls.
int MaxVisibleTiles(int columns, float viewH, float rowPitch);

// The touch Library's grid (model_browser.cpp BuildTouch lays out with this), in px on a
// window `wPx` x `hPx` at `pxPerDp`: 16 dp margins, 12 dp gutters, about one column per
// 180 dp (dxr::browser::GridColumns), tiles at most 280 dp, a 64 dp top bar.
struct TouchGrid {
	int columns = 2;
	float margin = 0.0f;  // each side
	float gutter = 0.0f;
	float tile = 0.0f;
	float barH = 0.0f;    // the top bar under the system bar
};
TouchGrid TouchGridLayout(float wPx, float pxPerDp);

// The most tiles the touch grid shows on a `wPx` x `hPx` window (system bars ignored, so
// never fewer than it shows), captions `captionPx` tall.
int TouchMaxVisibleTiles(float wPx, float hPx, float pxPerDp, float captionPx);

// Slots for the touch Library: what the grid can show in either orientation of a window
// `wPx` x `hPx`, at least `minSlots`, at most `capSlots`.
int TouchThumbnailSlots(float wPx, float hPx, float pxPerDp, float captionPx, int minSlots, int capSlots);

} // namespace mvbrowser
