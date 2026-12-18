// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "android_places.h"
#include "thumbnail_backfill_pick.h"

#include "asset_model_io.h"
#include "desktop_places.h"  // the Source::tag values, shared with the desktop
#include "library_cache.h"
#include "sample_models.h"
#include "thumbnail_cache.h"

#include "Log.h"
#include "json.hpp"  // nlohmann/json, bundled with tinygltf

#include <sys/stat.h>

#include <cstdio>
#include <cstring>

namespace mvbrowser {

using namespace dxr::library;  // library_cache.h

namespace {

// Item::sources bits, as the desktop's: Samples, Recent, then one per folder.
constexpr int kBitSamples = 0;
constexpr int kBitRecent = 1;
constexpr int kBitFirstFolder = 2;  // kMaxFolders (library_cache.h): bits 2..17

bool IsFile(const std::string &path)
{
	struct stat st;
	return !path.empty() && ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

AndroidDoc ParseDoc(const nlohmann::json &j)
{
	AndroidDoc d;
	if (!j.is_object()) return d;
	d.uri = j.value("uri", std::string());
	d.name = j.value("name", std::string());
	d.size = j.value("size", (int64_t)0);
	d.mtime = j.value("mtime", (int64_t)0);
	d.copy = j.value("copy", std::string());
	return d;
}

} // namespace

void
AndroidPlaces::Init(std::string thumbsDir)
{
	std::lock_guard<std::mutex> lock(mutex_);
	thumbsDir_ = std::move(thumbsDir);
}

bool
AndroidPlaces::SetSnapshot(const std::string &json)
{
	nlohmann::json j;
	try {
		j = nlohmann::json::parse(json);
	} catch (const std::exception &e) {
		LOG_WARN("browser: places snapshot not understood: %s", e.what());
		return false;
	}
	if (!j.is_object()) return false;
	std::vector<AndroidDoc> recent;
	std::vector<Folder> folders;
	try {
		if (j.contains("recent") && j["recent"].is_array()) {
			for (const auto &r : j["recent"]) {
				AndroidDoc d = ParseDoc(r);
				if (!d.uri.empty() || !d.copy.empty()) recent.push_back(std::move(d));
			}
		}
		if (j.contains("folders") && j["folders"].is_array()) {
			for (const auto &f : j["folders"]) {
				if (!f.is_object() || folders.size() >= kMaxFolders) continue;
				Folder folder;
				folder.name = f.value("name", std::string("Folder"));
				folder.available = f.value("available", true);
				if (f.contains("docs") && f["docs"].is_array()) {
					for (const auto &d : f["docs"]) {
						AndroidDoc doc = ParseDoc(d);
						if (!doc.uri.empty()) folder.docs.push_back(std::move(doc));
					}
				}
				folders.push_back(std::move(folder));
			}
		}
	} catch (const std::exception &e) {
		LOG_WARN("browser: places snapshot not understood: %s", e.what());
		return false;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	recent_ = std::move(recent);
	folders_ = std::move(folders);
	LOG_INFO("browser: places: %zu recent, %zu folder(s)", recent_.size(), folders_.size());
	return true;
}

std::string
AndroidPlaces::ThumbnailFor(const AndroidDoc &doc) const
{
	if (doc.uri.empty()) return std::string();
	return ThumbnailCacheFile(thumbsDir_, ThumbnailKey(doc.uri, doc.size, doc.mtime));
}

void
AndroidPlaces::List(std::vector<ModelEntry> &entries, std::vector<dxr::browser::Source> &sources)
{
	std::vector<AndroidDoc> recent;
	std::vector<Folder> folders;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		recent = recent_;
		folders = folders_;
	}
	entries.clear();
	sources.clear();

	// A user's document: listed by its copy while there is one (its header can be read),
	// else by its uri (opening it goes back to the activity either way).
	auto entryFor = [this](const AndroidDoc &d, int bit, int order, const std::string &key) {
		ModelEntry e;
		e.name = d.name.empty() ? std::string("model") : d.name;
		e.uri = IsFile(d.copy) ? d.copy : d.uri;
		const std::string thumb = ThumbnailFor(d);
		if (IsFile(thumb)) {
			e.thumb = thumb;
		} else if (!d.uri.empty() && BackfillReadsLocally(e.uri)) {
			// None yet: the Library may make one (thumbnail_backfill.h); not of a document
			// that may be in the cloud, unless it has a copy here.
			e.thumbKey = ThumbnailKey(d.uri, d.size, d.mtime);
			e.bytes = d.size;
		}
		e.sources = 1ull << bit;
		e.order = order;
		e.key = key;
		e.modified = d.mtime / 1000;
		return e;
	};

	// Samples: the APK's bundled models, in their authored order.
	{
		dxr::browser::Source s;
		s.name = "Samples";
		s.bit = kBitSamples;
		s.byOrder = true;
		s.tag = kSourceSamples;
		sources.push_back(s);
		for (int i = 0; i < kSampleModelCount; ++i) {
			const std::string file = kSampleModels[i].file;
			const size_t dot = file.rfind('.');
			ModelEntry e;
			e.name = file;
			e.title = kSampleModels[i].title;
			e.uri = file;  // the APK asset
			e.thumb = "thumbs/" + (dot == std::string::npos ? file : file.substr(0, dot)) + "_2x1.png";  // a view pair
			e.sources = 1ull << kBitSamples;
			e.order = i;
			e.key = "samples";
			entries.push_back(std::move(e));
		}
	}

	// Recent: newest first.
	{
		dxr::browser::Source s;
		s.name = "Recent";
		s.bit = kBitRecent;
		s.byOrder = true;
		s.tag = kSourceRecent;
		sources.push_back(s);
		int order = 0;
		for (const AndroidDoc &d : recent) entries.push_back(entryFor(d, kBitRecent, order++, "recent"));
	}

	// Each folder, as the activity scanned it.
	for (size_t f = 0; f < folders.size(); ++f) {
		const int bit = kBitFirstFolder + (int)f;
		dxr::browser::Source s;
		s.name = folders[f].name;
		if (!folders[f].available) s.name += " (unavailable)";  // permission lost, or the folder is gone
		s.bit = bit;
		s.byOrder = true;
		s.tag = kSourceFolder + (int)f + (folders[f].available ? 0 : kSourceUnavailable);
		sources.push_back(s);
		int order = 0;
		for (const AndroidDoc &d : folders[f].docs) {
			entries.push_back(entryFor(d, bit, order++, "folder:" + std::to_string(f)));
		}
		LOG_INFO("browser: folder %s: %zu model(s)%s", folders[f].name.c_str(), folders[f].docs.size(),
		         folders[f].available ? "" : " (unavailable)");
	}
}

// ── AndroidModelIo ───────────────────────────────────────────────────────────

AndroidModelIo::AndroidModelIo(AAssetManager *assets) : assets_(std::make_shared<AssetModelIo>(assets)) {}

namespace {
bool IsPath(const std::string &uri) { return !uri.empty() && uri[0] == '/'; }
bool IsContent(const std::string &uri) { return uri.compare(0, 10, "content://") == 0; }
} // namespace

int64_t
AndroidModelIo::Size(const std::string &uri)
{
	if (IsContent(uri)) return -1;
	if (!IsPath(uri)) return assets_->Size(uri);
	struct stat st;
	if (::stat(uri.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return -1;
	return (int64_t)st.st_size;
}

bool
AndroidModelIo::ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out)
{
	if (IsContent(uri)) return false;
	if (!IsPath(uri)) return assets_->ReadAt(uri, offset, n, out);
	FILE *f = std::fopen(uri.c_str(), "rb");
	if (f == nullptr) return false;
	const bool ok = fseeko(f, (off_t)offset, SEEK_SET) == 0 && std::fread(out, 1, n, f) == n;
	std::fclose(f);
	return ok;
}

bool
AndroidModelIo::ReadAll(const std::string &uri, std::vector<uint8_t> &out)
{
	if (IsContent(uri)) return false;
	if (!IsPath(uri)) return assets_->ReadAll(uri, out);
	FILE *f = std::fopen(uri.c_str(), "rb");
	if (f == nullptr) return false;
	std::fseek(f, 0, SEEK_END);
	const long n = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	bool ok = n > 0;
	if (ok) {
		out.resize((size_t)n);
		ok = std::fread(out.data(), 1, (size_t)n, f) == (size_t)n;
	}
	std::fclose(f);
	return ok;
}

} // namespace mvbrowser
