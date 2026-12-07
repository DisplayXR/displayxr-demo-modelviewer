// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SampleProvider: the browser's one source, "Samples" — the models bundled in the
// APK's assets, each with a committed 512 px thumbnail (assets/thumbs/<stem>.png).
// It implements displayxr-common's dxr::browser::ContentProvider, so the browser
// drives it exactly as the media player drives its MediaStore provider. Access,
// delete and the rest keep the interface's defaults (bundled files: always Full,
// never deleted). Render thread only; Open() hands the pick to the app through
// TakePick().
#pragma once

#include "dxr_browser/provider.h"

#include <android/asset_manager.h>

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace mvbrowser {

// Item::tags bits this app sets (the shared browser never reads them).
constexpr uint32_t kTagAnimated = 1u << 0;  // the glTF has at least one animation

struct SampleModel {
	std::string file;   // the asset's file name, e.g. "Fox.glb"
	std::string title;  // what the tile says, e.g. "Fox"
};

class SampleProvider : public dxr::browser::ContentProvider {
public:
	SampleProvider(AAssetManager *assets, std::vector<SampleModel> models);

	// The index (into the list given at construction) of the model the user picked
	// since the last call, or -1.
	int TakePick();

	// ContentProvider.
	void Refresh() override { itemsPending_ = true; }
	bool TakeItems(std::vector<dxr::browser::Item> &out) override;
	void WantThumbnails(const std::vector<dxr::browser::ThumbnailRequest> &wanted) override;
	bool TakeThumbnail(dxr::browser::Thumbnail &out) override;
	void Open(int64_t id) override;

private:
	const SampleModel *Model(int64_t id) const;

	AAssetManager *assets_ = nullptr;
	std::vector<SampleModel> models_;
	bool itemsPending_ = true;
	std::deque<int64_t> wanted_;
	int pick_ = -1;
};

} // namespace mvbrowser
