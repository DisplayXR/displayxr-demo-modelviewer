// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// ModelBrowser: the in-app model browser's view — a trimmed copy of the media player's
// touch grid (src/browser/MediaBrowser.cpp in displayxr-demo-mediaplayer), built on the
// player's generic pieces copied verbatim under from_mediaplayer/ (MediaLibrary,
// GridLayout, TouchScroller, ThumbnailAtlas, ThumbnailCache, Icons, UiText).
//
// What it keeps from the player: an opaque full-window page, a top bar with Back and
// the source's name, square tiles in a grid that scrolls and flings under a finger,
// thumbnails streamed into one atlas, and "Other files..." for the system picker.
// What it leaves out (follow-ups): more sources and the sources menu, folders, date
// sections, select/delete, view options, the 3D grid.
//
// Render thread only, between ImGuiLayer::BeginFrame and ImGuiLayer::RenderToHud.
#pragma once

#include "browser/MediaLibrary.h"
#include "browser/BrowserLayout.h"
#include "browser/ThumbnailAtlas.h"
#include "browser/ThumbnailCache.h"
#include "browser/TouchScroller.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

namespace mvbrowser {

class SampleProvider;

class ModelBrowser {
public:
	enum class Action { None, Close, OtherFiles, Picked };

	// After ImGuiLayer::Init (the atlas registers its pages as ImGui textures).
	bool Init(VkPhysicalDevice physicalDevice, VkDevice device, uint32_t framesInFlight,
	          SampleProvider *provider, std::string credits);
	void Shutdown();

	// The browser is about to show: back to the top, and re-read the source.
	void Reset();

	// Lay out and draw one frame at `hudW` x `hudH` HUD pixels, reading the pointer from
	// ImGui's io. `now` in seconds. Returns what the user asked for this frame; on
	// Picked, the provider's TakePick() names the model.
	Action Build(float hudW, float hudH, double now);

	// Record this frame's thumbnail uploads into `cmd`, before ImGuiLayer::RenderToHud.
	void RecordUploads(VkCommandBuffer cmd) { atlas_.RecordUploads(cmd); }

private:
	enum class Target { None, Grid, Back, OtherFiles };

	void PumpThumbnails(size_t first, size_t end);

	SampleProvider *provider_ = nullptr;
	std::string credits_;
	mp::browser::MediaLibrary library_;
	mp::browser::GridLayout grid_;
	mp::browser::TouchScroller scroller_;
	mp::browser::ThumbnailAtlas atlas_;
	mp::browser::ThumbnailCache cache_;
	std::vector<size_t> shown_;     // the source's items, in order (indices into the library)
	std::vector<int64_t> asked_;    // items the provider had no thumbnail for: not asked again
	bool wasDown_ = false;
	Target pressed_ = Target::None;
	float pressX_ = 0.0f, pressY_ = 0.0f;
	long pressedTile_ = -1;  // the tile under a grid press, -1 none
	bool ready_ = false;
};

} // namespace mvbrowser
