// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "sample_provider.h"

#include "gltf_info.h"

#include "Log.h"

#include "stb_image.h"  // the implementation is in stb_impl.cpp

#include <algorithm>
#include <cstring>

namespace mvbrowser {

namespace {

// Item ids are the model's index + 1 (0 reads as "no item" in places).
int64_t IdOf(size_t index) { return (int64_t)index + 1; }

std::string Stem(const std::string &file)
{
	const size_t dot = file.rfind('.');
	return dot == std::string::npos ? file : file.substr(0, dot);
}

} // namespace

SampleProvider::SampleProvider(AAssetManager *assets, std::vector<SampleModel> models)
    : assets_(assets), models_(std::move(models))
{}

const SampleModel *
SampleProvider::Model(int64_t id) const
{
	if (id < 1 || id > (int64_t)models_.size()) return nullptr;
	return &models_[(size_t)(id - 1)];
}

int
SampleProvider::TakePick()
{
	const int p = pick_;
	pick_ = -1;
	return p;
}

bool
SampleProvider::TakeItems(std::vector<dxr::browser::Item> &out)
{
	if (!itemsPending_) return false;
	itemsPending_ = false;
	out.clear();
	for (size_t i = 0; i < models_.size(); ++i) {
		dxr::browser::Item item;
		item.id = IdOf(i);
		item.name = models_[i].file;
		item.title = models_[i].title;  // the tile's caption
		item.uri = models_[i].file;     // the APK asset
		item.kind = dxr::browser::ItemKind::Model;
		item.order = (int)i;  // the one source lists them in this order
		if (assets_ != nullptr) {
			if (AAsset *a = AAssetManager_open(assets_, models_[i].file.c_str(), AASSET_MODE_UNKNOWN)) {
				item.bytes = (int64_t)AAsset_getLength(a);
				// Animated? Read from the glTF's JSON alone, not its buffers.
				const GltfInfo info = ReadGltfInfo(
				    [a](uint64_t offset, size_t n, void *out) {
					    return AAsset_seek64(a, (off64_t)offset, SEEK_SET) == (off64_t)offset &&
					           AAsset_read(a, out, n) == (int)n;
				    },
				    (uint64_t)item.bytes);
				if (info.animations > 0) item.tags |= kTagAnimated;
				LOG_INFO("browser: %s: %s, %d animation(s)", models_[i].file.c_str(),
				         info.ok ? "glTF read" : "glTF NOT read", info.animations);
				AAsset_close(a);
			}
		}
		out.push_back(std::move(item));
	}
	return true;
}

void
SampleProvider::WantThumbnails(const std::vector<dxr::browser::ThumbnailRequest> &wanted)
{
	wanted_.clear();
	for (const auto &w : wanted) wanted_.push_back(w.id);
}

bool
SampleProvider::TakeThumbnail(dxr::browser::Thumbnail &out)
{
	if (wanted_.empty()) return false;
	const int64_t id = wanted_.front();
	wanted_.pop_front();
	out = dxr::browser::Thumbnail();
	out.id = id;
	const SampleModel *m = Model(id);
	if (m == nullptr || assets_ == nullptr) return true;  // 0 x 0: no thumbnail
	const std::string path = "thumbs/" + Stem(m->file) + ".png";
	AAsset *a = AAssetManager_open(assets_, path.c_str(), AASSET_MODE_BUFFER);
	if (a == nullptr) {
		LOG_WARN("browser: no thumbnail %s", path.c_str());
		return true;
	}
	int w = 0, h = 0, n = 0;
	stbi_uc *px = stbi_load_from_memory((const stbi_uc *)AAsset_getBuffer(a), (int)AAsset_getLength(a),
	                                    &w, &h, &n, 4);
	AAsset_close(a);
	if (px == nullptr || w <= 0 || h <= 0) {
		LOG_WARN("browser: could not decode %s", path.c_str());
		if (px != nullptr) stbi_image_free(px);
		return true;
	}
	out.width = (uint32_t)w;
	out.height = (uint32_t)h;
	out.rgba.assign(px, px + (size_t)w * (size_t)h * 4);
	stbi_image_free(px);
	return true;
}

void
SampleProvider::Open(int64_t id)
{
	if (Model(id) != nullptr) pick_ = (int)(id - 1);
}

} // namespace mvbrowser
