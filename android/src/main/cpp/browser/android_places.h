// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// What the Android browser lists (the desktop has DesktopPlaces):
//
//   Samples   the bundled models in the APK's assets, with their committed thumbnails
//   Recent    models opened before, newest first (24 at most)
//   <folder>  one source per folder the user added with "Add folder..." (a Storage Access
//             Framework tree), its models listed flat, a few levels deep; a folder that
//             cannot be read now (its permission was lost, it was removed) is listed as
//             unavailable (kSourceUnavailable), empty and removable
//
// The activity (MainActivity.kt, LibraryStore.kt) owns that state: it keeps the folders and
// Recent across restarts, scans the folders off the UI and render threads each time the
// Library opens, and hands the result here as one JSON snapshot (SetSnapshot). A model in a
// folder is a document uri the native code cannot read; opening one goes back to the
// activity (a pick whose uri is not an asset), which copies it into the app's cache (with
// the files a .gltf refers to) and opens the copy. An entry whose copy is still there is
// listed by the copy's path, so its glTF header can be read (the animated badge).
//
// Thumbnails: <files>/thumbs/<ThumbnailKey(document uri, size, modified ms)>_2x1.png
// (library_cache.h), written when the model first opened (model_thumbnail.h).
//
// Snapshot, JSON:
//   {"recent":  [{"uri", "name", "size", "mtime", "copy"}, ...],          newest first
//    "folders": [{"name", "available", "docs": [{"uri", "name", "size", "mtime", "copy"}]}]}
// "uri" is the document's content uri, "mtime" its modified time in ms (0 = unknown), "copy"
// the path of its copy in the cache ("" = none).
//
// Thread-safe: SetSnapshot on the activity's scan thread, List on the provider's worker.
#pragma once

#include "model_provider.h"

#include <android/asset_manager.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mvbrowser {

class AssetModelIo;

struct AndroidDoc {
	std::string uri;   // the document (content://...)
	std::string name;  // its display name
	int64_t size = 0;
	int64_t mtime = 0;  // ms
	std::string copy;   // its copy in the cache, "" = none
};

class AndroidPlaces {
public:
	// `thumbsDir`: <files>/thumbs.
	void Init(std::string thumbsDir);
	// A snapshot from the activity (the format above). False: not understood, nothing changed.
	bool SetSnapshot(const std::string &json);
	// The Catalog (model_provider.h): Samples, Recent, then each folder.
	void List(std::vector<ModelEntry> &entries, std::vector<dxr::browser::Source> &sources);

	// The thumbnail file of a document (it may not exist yet).
	std::string ThumbnailFor(const AndroidDoc &doc) const;

private:
	mutable std::mutex mutex_;
	std::string thumbsDir_;
	struct Folder {
		std::string name;
		bool available = true;
		std::vector<AndroidDoc> docs;
	};
	std::vector<AndroidDoc> recent_;
	std::vector<Folder> folders_;
};

// ModelIo for the Android catalog: a uri starting with '/' is a file (a copy in the cache, a
// thumbnail), a content:// uri cannot be read here (-1: no animated badge until it is
// copied), anything else is an APK asset.
class AndroidModelIo : public ModelIo {
public:
	explicit AndroidModelIo(AAssetManager *assets);
	int64_t Size(const std::string &uri) override;
	bool ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out) override;
	bool ReadAll(const std::string &uri, std::vector<uint8_t> &out) override;

private:
	std::shared_ptr<AssetModelIo> assets_;
};

} // namespace mvbrowser
