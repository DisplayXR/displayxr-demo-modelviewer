// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The cache of thumbnails the viewer makes of the user's own models, on every leg.
//
// When a user's model (not a bundled sample) has opened and settled, the viewer renders
// one view pair of its opening view (model_thumbnail.h) and saves it here as
// <dir>/<key>_2x1.png: 1024 x 512, the left view in the left half, like the samples'
// thumbs/<stem>_2x1.png. The browser lists it the same way (model_provider.h): the 2D page
// shows the left view, the 3D grid both.
//
// The key names the file AND its version: the path (desktop) or the document uri
// (Android), its size and its modified time. A file replaced in place gets a new key, so a
// new picture; the old one ages out. The writer (ThumbnailWriter) and every reader
// (DesktopPlaces::List, the Android catalog) build it with the one function,
// library_cache.h's ThumbnailKey.
//
// The cache keeps at most kMaxThumbnails pictures: the oldest are removed first.
#pragma once

#include "library_cache.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mvbrowser {

// ThumbnailKey of a local file, from its absolute, normalised path and what the file
// system says of it now. Empty when it cannot be read.
std::string ThumbnailKeyForFile(const std::string &path);

// A local file's size and modified time (the file clock's microseconds), as
// ThumbnailKeyForFile reads them. False when it is not a readable regular file.
bool ThumbnailFileStat(const std::string &path, int64_t &size, int64_t &mtime);

// The file a key's view pair is cached in: <dir>/<key>_2x1.png. Empty for an empty dir or key.
std::string ThumbnailCacheFile(const std::string &dir, const std::string &key);

// Grade, encode and write view pairs on its own thread, never the render thread. Each job
// is written to a temp name, then renamed onto <dir>/<key>_2x1.png, then the cache is
// trimmed (TrimThumbnailCache). A failure (the folder is not writable, the disk is full) is logged once and
// that key is not tried again in this run.
class ThumbnailWriter {
public:
	explicit ThumbnailWriter(std::string dir);
	~ThumbnailWriter();  // finishes the job in hand, drops the rest
	ThumbnailWriter(const ThumbnailWriter &) = delete;
	ThumbnailWriter &operator=(const ThumbnailWriter &) = delete;

	const std::string &Dir() const { return dir_; }

	// Queue `rgba` (width x height, 8-bit RGBA, rows top-down, the view pair side by side)
	// for `key`. False when the key failed before in this run or the queue is full.
	bool Write(const std::string &key, std::vector<uint8_t> rgba, uint32_t width, uint32_t height);
	// The same, the pixels made by `make` on the writer's thread first (the crop and resample
	// of a capture, which would stall the render thread). `make` false: nothing to show,
	// logged, and the key is not tried again in this run.
	using MakePixels = std::function<bool(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height)>;
	bool WriteLater(const std::string &key, MakePixels make);
	// True once after a picture landed since the last call (the browser lists again).
	bool TakeWritten();
	// The key failed in this run (Write refuses it).
	bool Failed(const std::string &key) const;

private:
	struct Job {
		std::string key;
		std::vector<uint8_t> rgba;
		uint32_t width = 0, height = 0;
		MakePixels make;  // set: makes rgba/width/height first, on the writer's thread
	};
	void Run();
	bool WriteOne(const Job &job);

	std::string dir_;
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	std::deque<Job> jobs_;
	std::vector<std::string> failed_;
	bool stop_ = false;
	bool written_ = false;
	std::thread thread_;
};

// The mild grade the samples' thumbnails got (scripts/sample_thumbs/make_thumbs.py): the
// saturation, then the contrast about the picture's mean grey, as PIL's ImageEnhance does.
void GradeThumbnail(std::vector<uint8_t> &rgba, uint32_t width, uint32_t height, float saturation = 1.12f,
                    float contrast = 1.06f);

} // namespace mvbrowser
