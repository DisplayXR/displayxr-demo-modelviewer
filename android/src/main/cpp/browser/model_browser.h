// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// ModelBrowser: the in-app model browser's view — a trimmed copy of the media player's
// touch grid (src/browser/MediaBrowser.cpp in displayxr-demo-mediaplayer). The generic
// parts come from displayxr-common's shared content browser, displayxr::browser
// (Library, GridView = layout + scroll + hit testing, ThumbnailFeeder = the thumbnail
// slots); what draws them is the player's, copied under from_mediaplayer/
// (ThumbnailAtlas, Icons, UiText) and Dear ImGui.
//
// What it keeps from the player: an opaque full-window page, a top bar with Back and
// the source's name, square tiles in a grid that scrolls and flings under a finger,
// thumbnails streamed into one atlas, and "Other files..." for the system picker.
// What it leaves out (follow-ups): more sources and the sources menu, folders, date
// sections, select/delete, view options, the 3D grid.
//
// Render thread only, between ImGuiLayer::BeginFrame and ImGuiLayer::RenderToHud.
#pragma once

#include "browser/grid_view.h"
#include "browser/library.h"
#include "browser/thumbnail_feeder.h"
#include "browser/ThumbnailAtlas.h"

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

	SampleProvider *provider_ = nullptr;
	std::string credits_;
	dxr::browser::Library library_;
	dxr::browser::GridView grid_;
	dxr::browser::ThumbnailFeeder feeder_;
	mp::browser::ThumbnailAtlas atlas_;
	std::vector<size_t> shown_;  // the source's items, in order (indices into the library)
	std::vector<dxr::browser::VisibleTile> tiles_;
	std::vector<int64_t> visibleIds_;
	bool wasDown_ = false;
	Target pressed_ = Target::None;
	bool ready_ = false;
};

} // namespace mvbrowser
