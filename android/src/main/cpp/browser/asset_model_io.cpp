// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "asset_model_io.h"

#include "sample_models.h"

#include <cstdio>

namespace mvbrowser {

int64_t
AssetModelIo::Size(const std::string &uri)
{
	AAsset *a = AAssetManager_open(assets_, uri.c_str(), AASSET_MODE_UNKNOWN);
	if (a == nullptr) return -1;
	const int64_t n = (int64_t)AAsset_getLength64(a);
	AAsset_close(a);
	return n;
}

bool
AssetModelIo::ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out)
{
	AAsset *a = AAssetManager_open(assets_, uri.c_str(), AASSET_MODE_RANDOM);
	if (a == nullptr) return false;
	const bool ok =
	    AAsset_seek64(a, (off64_t)offset, SEEK_SET) == (off64_t)offset && AAsset_read(a, out, n) == (int)n;
	AAsset_close(a);
	return ok;
}

bool
AssetModelIo::ReadAll(const std::string &uri, std::vector<uint8_t> &out)
{
	AAsset *a = AAssetManager_open(assets_, uri.c_str(), AASSET_MODE_BUFFER);
	if (a == nullptr) return false;
	const off64_t n = AAsset_getLength64(a);
	const void *p = n > 0 ? AAsset_getBuffer(a) : nullptr;
	if (p != nullptr) out.assign((const uint8_t *)p, (const uint8_t *)p + n);
	AAsset_close(a);
	return p != nullptr;
}

Catalog
AssetSampleCatalog()
{
	return [](std::vector<ModelEntry> &entries, std::vector<dxr::browser::Source> &) {
		entries.clear();
		for (int i = 0; i < kSampleModelCount; ++i) {
			const std::string file = kSampleModels[i].file;
			const size_t dot = file.rfind('.');
			ModelEntry e;
			e.name = file;
			e.title = kSampleModels[i].title;
			e.uri = file;  // the APK asset
			e.thumb = "thumbs/" + (dot == std::string::npos ? file : file.substr(0, dot)) + "_2x1.png";  // a view pair
			e.order = i;
			e.key = "samples";
			entries.push_back(std::move(e));
		}
	};
}

} // namespace mvbrowser
