// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Android side of the in-app browser's content (model_common/browser/): a ModelIo over
// the APK's assets (uris are asset names, "CesiumMan.glb", "thumbs/CesiumMan_2x1.png"), and the catalog
// of the one source, "Samples": the bundled models of sample_models.h, each with its
// committed thumbnail, a view pair (sample_models.h).
#pragma once

#include "model_provider.h"

#include <android/asset_manager.h>

namespace mvbrowser {

class AssetModelIo : public ModelIo {
public:
	explicit AssetModelIo(AAssetManager *assets) : assets_(assets) {}
	int64_t Size(const std::string &uri) override;
	bool ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out) override;
	bool ReadAll(const std::string &uri, std::vector<uint8_t> &out) override;

private:
	AAssetManager *assets_ = nullptr;
};

// The Samples catalog: kSampleModels, in their order, under the library's default source.
Catalog AssetSampleCatalog();

} // namespace mvbrowser
