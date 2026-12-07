// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// ModelBrowser: the in-app model browser's view, in two looks over one content model.
// The generic parts come from displayxr-common's shared content browser,
// displayxr::browser (Library, GridView = layout + scroll + hit testing, ThumbnailFeeder
// = the thumbnail slots); what draws them is the media player's, copied under
// from_mediaplayer/ (ThumbnailAtlas, Icons, UiText) and Dear ImGui.
//
// Touch (Android): a trimmed copy of the player's touch grid (src/browser/MediaBrowser.cpp
// in displayxr-demo-mediaplayer): an opaque full-window page, a top bar with Back and the
// source's name, square tiles that scroll and fling under a finger, "Other files..." for
// the system picker.
//
// Desktop (Windows, macOS, Linux): the player's mouse-and-keyboard look
// (src/browser/MediaBrowserDesktop.cpp, its #252) cut down to what a model viewer needs: a
// header with Back, the place's name and "Other files...", a sidebar of places (Samples,
// Recent, the user's folders, "Add folder..."), tiles with a caption under the picture,
// hover and press highlights, the wheel to scroll, a click to open, and Esc to go back.
//
// Both: a round play badge on animated models, and the plain model glyph on a tile with no
// thumbnail. No licence footer: the browser shows whatever is on disk, so the bundled
// samples' attribution lives in docs/CREDITS.md.
//
// Render thread only, between ImGuiLayer::BeginFrame and ImGuiLayer::RenderToHud.
#pragma once

#include "dxr_browser/grid_view.h"
#include "dxr_browser/library.h"
#include "dxr_browser/thumbnail_feeder.h"
#include "browser/ThumbnailAtlas.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

namespace mvbrowser {

class ModelProvider;

class ModelBrowser {
public:
	enum class Look { Touch, Desktop };
	enum class Action { None, Close, OtherFiles, Picked, AddFolder, RemoveFolder };

	// After ImGuiLayer::Init (the atlas registers its pages as ImGui textures).
	bool Init(VkPhysicalDevice physicalDevice, VkDevice device, uint32_t framesInFlight,
	          ModelProvider *provider, Look look);
	void Shutdown();

	// The browser is about to show: back to the top, and re-read the sources.
	void Reset();

	// Lay out and draw one frame at `hudW` x `hudH` HUD pixels, reading the pointer and
	// the keys from ImGui's io. `now` in seconds. Returns what the user asked for this
	// frame; on Picked, the provider's TakePick() names the model; on RemoveFolder,
	// RemovedFolder() names the folder's index.
	Action Build(float hudW, float hudH, double now);

	// Record this frame's thumbnail uploads into `cmd`, before ImGuiLayer::RenderToHud.
	void RecordUploads(VkCommandBuffer cmd) { atlas_.RecordUploads(cmd); }

	// After Action::RemoveFolder: the index of the folder to forget (desktop_places.h).
	int RemovedFolder() const { return removedFolder_; }
	// Show the source whose Source::tag is `tag` once the next list arrives (a folder just added).
	void SelectTagWhenListed(int tag) { selectTag_ = tag; }

private:
	enum class Target { None, Grid, Back, OtherFiles };

	void TakeList();
	void Query();
	Action BuildTouch(float hudW, float hudH, double now);
	Action BuildDesktop(float hudW, float hudH, double now);
	// Thumbnails for the visible tiles, then the tile at a, b: picture or glyph, badge.
	void PumpThumbnails(size_t uploads);
	void DrawTilePicture(ImDrawList *dl, const dxr::browser::Item &item, float ax, float ay, float bx,
	                     float by, float rounding, bool desktop);

	ModelProvider *provider_ = nullptr;
	Look look_ = Look::Touch;
	dxr::browser::Library library_;
	dxr::browser::GridView grid_;
	dxr::browser::ThumbnailFeeder feeder_;
	mp::browser::ThumbnailAtlas atlas_;
	size_t source_ = 0;          // index into library_.Sources()
	std::vector<size_t> shown_;  // the source's items, in order (indices into the library)
	std::vector<dxr::browser::VisibleTile> tiles_;
	bool wasDown_ = false;
	Target pressed_ = Target::None;
	bool havePressTile_ = false;  // desktop: the tile a press started on
	size_t pressTile_ = 0;
	int removedFolder_ = -1;
	int selectTag_ = -1;
	float sidebarScroll_ = 0.0f;
	bool listed_ = false;  // a list has arrived since Reset()
	bool ready_ = false;
};

} // namespace mvbrowser
