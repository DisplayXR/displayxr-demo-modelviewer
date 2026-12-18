// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The pure part of the Library's thumbnails without opening (thumbnail_backfill.h): the
// limits, the marker's name, and which candidates are made. No Vulkan, no renderer;
// thumbnail_tests checks it.
#include "thumbnail_backfill_pick.h"

#include <cstring>

#include "thumbnail_cache.h"

#include <algorithm>
#include <filesystem>
#include <system_error>

namespace mvbrowser {

BackfillLimits
BackfillLimitsDesktop()
{
	BackfillLimits l;
	l.maxFileBytes = 150ll << 20;
	l.maxTextureBytes = 512ull << 20;
	return l;
}

BackfillLimits
BackfillLimitsAndroid()
{
	BackfillLimits l;
	l.maxFileBytes = 60ll << 20;
	l.maxTextureBytes = 256ull << 20;
	return l;
}

std::string
ThumbnailMarkerFile(const std::string &dir, const std::string &key)
{
	if (dir.empty() || key.empty()) return std::string();
	return (std::filesystem::path(dir) / (key + ".trying")).string();
}

BackfillSkip
ClassifyBackfill(const BackfillCandidate &c, const std::string &dir, const BackfillLimits &limits,
                 const std::vector<std::string> &skipped)
{
	if (c.key.empty() || dir.empty()) return BackfillSkip::NoKey;
	if (std::find(skipped.begin(), skipped.end(), c.key) != skipped.end()) return BackfillSkip::Skipped;
	std::error_code ec;
	if (std::filesystem::exists(std::filesystem::path(ThumbnailCacheFile(dir, c.key)), ec)) {
		return BackfillSkip::HasPicture;
	}
	if (std::filesystem::exists(std::filesystem::path(ThumbnailMarkerFile(dir, c.key)), ec)) {
		return BackfillSkip::Marked;
	}
	if (c.bytes <= 0 || c.bytes > limits.maxFileBytes) return BackfillSkip::TooLarge;  // unknown counts as too large
	return BackfillSkip::None;
}

bool
BackfillReadsLocally(const std::string &uri)
{
	if (!uri.empty() && uri[0] == '/') return true;
	static const char *const kLocal[] = {
	    "content://com.android.externalstorage.documents/",
	    "content://com.android.providers.downloads.documents/",
	    "content://com.android.providers.media.documents/",
	};
	for (const char *prefix : kLocal) {
		if (uri.compare(0, std::strlen(prefix), prefix) == 0) return true;
	}
	return false;
}

} // namespace mvbrowser
