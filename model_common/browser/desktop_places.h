// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// DesktopPlaces: what the desktop browser lists, and what it remembers between runs.
//
//   Samples   the bundled models next to the executable (sample_models.h, plus the
//             material grid), with their committed thumbnails in thumbs/
//   Recent    models opened before, newest first (NoteOpened)
//   <folder>  one source per folder the user added ("Add folder..."), its models listed
//             flat, a few levels deep
//
// The recents and the folders live in one small per-user text file (StateDir()):
//   %APPDATA%\DisplayXR\ModelViewer\browser.txt                    (Windows)
//   ~/Library/Application Support/DisplayXR/ModelViewer/browser.txt (macOS)
//   $XDG_CONFIG_HOME/displayxr/modelviewer/browser.txt             (Linux)
// one entry per line, "recent<TAB>path" or "folder<TAB>path".
//
// Thumbnails: a user's model gets a view pair the first time it opens (model_thumbnail.h),
// saved in ThumbnailDir() under its key (thumbnail_cache.h: path + size + modified time),
// and List() shows it from there.
//
// Thread-safe: List() runs on the provider's worker; the rest on any thread.
#pragma once

#include "model_provider.h"

#include <mutex>
#include <string>
#include <vector>

namespace mvbrowser {

// Source::tag values (the view picks an icon and a behaviour from them).
constexpr int kSourceSamples = 1;
constexpr int kSourceRecent = 2;
constexpr int kSourceFolder = 100;  // + the folder's index in Folders()
// Or'ed into a folder's tag when it cannot be read now (Android: its permission was lost,
// or the folder is gone): listed, empty, "Unavailable", and removable.
constexpr int kSourceUnavailable = 1 << 16;

class DesktopPlaces {
public:
	// `samplesDir`: where the bundled samples and thumbs/ live (the executable's folder).
	// `stateDir`: where browser.txt and the thumbnail cache live ("" = StateDir()).
	void Init(std::string samplesDir, std::string stateDir = std::string());

	// The per-user directory for this app's browser state (created on first save).
	static std::string StateDir();
	// The directory this instance keeps its state in (StateDir() unless one was given).
	const std::string &Dir() const { return stateDir_; }

	// A model was opened: put it at the top of Recent and save.
	void NoteOpened(const std::string &path);
	// Add a folder to the list (no-op if it is there already); false if it is not a folder.
	bool AddFolder(const std::string &path);
	void RemoveFolder(size_t index);
	std::vector<std::string> Folders() const;

	// The Catalog (model_provider.h): Samples, Recent, then each folder.
	void List(std::vector<ModelEntry> &entries, std::vector<dxr::browser::Source> &sources);

	// Where the thumbnails of the user's models are cached: <stateDir>/thumbs ("" = none).
	std::string ThumbnailDir() const;
	// Where `modelPath`'s view pair is (or will be) cached: ThumbnailCacheFile(ThumbnailDir(),
	// ThumbnailKeyForFile(modelPath)). Empty when the file cannot be read.
	std::string ThumbnailCachePath(const std::string &modelPath) const;

	// Whether `path` is one of the bundled samples beside the executable in `samplesDir`
	// (they have committed thumbnails; a thumbnail on open is for the user's own files).
	static bool IsSample(const std::string &path, const std::string &samplesDir);
	// The folder where the thumbnails of the user's models are cached for a state folder
	// (StateDir() when empty): <stateDir>/thumbs. Usable before Init.
	static std::string ThumbnailDirFor(const std::string &stateDir = std::string());

	// Whether the viewer opens `path` (by its extension: the desktop formats).
	static bool Opens(const std::string &path);

private:
	void Load();
	void Save() const;  // mutex_ held

	mutable std::mutex mutex_;
	std::string samplesDir_;
	std::string stateDir_;
	std::vector<std::string> recent_;   // newest first
	std::vector<std::string> folders_;  // in the order added
};

// ModelIo over the file system: uris are file paths.
class FileModelIo : public ModelIo {
public:
	int64_t Size(const std::string &uri) override;
	bool ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out) override;
	bool ReadAll(const std::string &uri, std::vector<uint8_t> &out) override;
};

} // namespace mvbrowser
