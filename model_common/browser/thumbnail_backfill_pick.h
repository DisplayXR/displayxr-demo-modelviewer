// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The pure part of the Library's thumbnails without opening (thumbnail_backfill.h): the
// limits, the marker's name, and which candidates are made. No Vulkan, no renderer;
// thumbnail_tests checks it.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mvbrowser {

// The limits: files over `maxFileBytes` and models whose decoded textures would take more
// than `maxTextureBytes` keep the plain icon.
struct BackfillLimits {
	int64_t maxFileBytes = 150ll << 20;
	uint64_t maxTextureBytes = 512ull << 20;
};
BackfillLimits BackfillLimitsDesktop();  // 150 MB files, 512 MB of decoded textures
BackfillLimits BackfillLimitsAndroid();  // 60 MB files, 256 MB of decoded textures

// The marker a model's try leaves until its picture is captured: <dir>/<key>.trying.
std::string ThumbnailMarkerFile(const std::string &dir, const std::string &key);

// One model the Library could make a picture of.
struct BackfillCandidate {
	std::string key;      // its thumbnail key (ModelEntry::thumbKey)
	int64_t bytes = -1;   // its size; 0 or less = unknown (not made)
};
// Why a candidate is not made.
enum class BackfillSkip { None, NoKey, HasPicture, Marked, TooLarge, Skipped };
// What to do with `c`: None = make it. `skipped`: keys this run already passed over.
BackfillSkip ClassifyBackfill(const BackfillCandidate &c, const std::string &dir, const BackfillLimits &limits,
                              const std::vector<std::string> &skipped);

// Whether the Library may read `uri` to make its picture: a file path, or an Android
// document on the device's own storage (external storage, downloads, media). A document of
// any other provider may be in the cloud (a read would download it), so it is not.
bool BackfillReadsLocally(const std::string &uri);

} // namespace mvbrowser
