// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SampleProvider: the browser's one source, "Samples" — the models bundled in the
// APK's assets, each with a committed 512 px thumbnail (assets/thumbs/<stem>.png).
// It implements the media player's MediaProvider interface (copied verbatim under
// from_mediaplayer/), so the browser drives it exactly as the player drives its
// MediaStore provider. Render thread only; Open() hands the pick to the app through
// TakePick().
#pragma once

#include "browser/MediaProvider.h"

#include <android/asset_manager.h>

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace mvbrowser {

struct SampleModel {
	std::string file;   // the asset's file name, e.g. "Fox.glb"
	std::string title;  // what the tile says, e.g. "Fox"
};

class SampleProvider : public mp::browser::MediaProvider {
public:
	SampleProvider(AAssetManager *assets, std::vector<SampleModel> models);

	// The model behind an item id, or null.
	const SampleModel *Model(int64_t id) const;

	// The index (into the list given at construction) of the model the user picked
	// since the last call, or -1.
	int TakePick();

	// MediaProvider.
	mp::browser::MediaAccess Access() const override { return mp::browser::MediaAccess::Full; }
	void RequestAccess() override {}
	void Refresh() override { itemsPending_ = true; }
	bool TakeItems(std::vector<mp::browser::MediaItem> &out) override;
	void WantThumbnails(const std::vector<mp::browser::ThumbnailRequest> &wanted) override;
	bool TakeThumbnail(mp::browser::Thumbnail &out) override;
	void Open(int64_t id) override;
	bool CanDelete() const override { return false; }
	void Delete(const std::vector<int64_t> &) override {}

private:
	AAssetManager *assets_ = nullptr;
	std::vector<SampleModel> models_;
	bool itemsPending_ = true;
	std::deque<int64_t> wanted_;
	int pick_ = -1;
};

} // namespace mvbrowser
