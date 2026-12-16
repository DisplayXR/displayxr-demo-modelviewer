// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "thumbnail_cache.h"

#include "Log.h"

#include "stb_image_write.h"  // the implementation is in each leg's stb TU

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

namespace mvbrowser {

using namespace dxr::library;  // library_cache.h

namespace {

constexpr size_t kMaxQueued = 4;
const char kTempSuffix[] = ".tmp";

std::string Join(const std::string &dir, const std::string &name)
{
	if (dir.empty()) return name;
	const char last = dir.back();
	if (last == '/' || last == '\\') return dir + name;
#if defined(_WIN32)
	return dir + "\\" + name;
#else
	return dir + "/" + name;
#endif
}

// The file's modified time in the file clock's own microseconds: no conversion, so two
// readings of an unchanged file are equal (a conversion through "now" jitters, and a key or
// a "changed meanwhile" check must not). Only compared on the same machine.
int64_t FileClockMicros(const fs::path &p)
{
	std::error_code ec;
	const auto t = fs::last_write_time(p, ec);
	if (ec) return 0;
	return (int64_t)std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
}


void AppendBytes(void *context, void *data, int size)
{
	auto *out = static_cast<std::vector<uint8_t> *>(context);
	const auto *p = static_cast<const uint8_t *>(data);
	out->insert(out->end(), p, p + size);
}

} // namespace

namespace {

// The absolute, normalised form of `path` (the key is over this, so "./a.glb" and
// "/models/a.glb" agree).
fs::path NormalPath(const std::string &path)
{
	std::error_code ec;
	const fs::path abs = fs::absolute(fs::path(path), ec);
	return ec ? fs::path(path) : abs.lexically_normal();
}

} // namespace

bool
ThumbnailFileStat(const std::string &path, int64_t &size, int64_t &mtime)
{
	if (path.empty()) return false;
	const fs::path p = NormalPath(path);
	std::error_code ec;
	if (!fs::is_regular_file(p, ec) || ec) return false;
	const auto n = fs::file_size(p, ec);
	if (ec) return false;
	size = (int64_t)n;
	mtime = FileClockMicros(p);
	return true;
}

std::string
ThumbnailKeyForFile(const std::string &path)
{
	int64_t size = 0, mtime = 0;
	if (!ThumbnailFileStat(path, size, mtime)) return std::string();
	std::string s;
	try {
		s = NormalPath(path).string();
	} catch (const std::exception &) {
		return std::string();  // Windows: a name the ANSI code page cannot hold
	}
	return ThumbnailKey(s, size, mtime);
}

std::string
ThumbnailCacheFile(const std::string &dir, const std::string &key)
{
	if (dir.empty() || key.empty()) return std::string();
	return Join(dir, ThumbnailFileName(key));
}

void
GradeThumbnail(std::vector<uint8_t> &rgba, uint32_t width, uint32_t height, float saturation, float contrast)
{
	const size_t n = (size_t)width * height;
	if (rgba.size() < n * 4 || n == 0) return;
	// PIL's ImageEnhance.Color: blend with the picture's grey (ITU-R 601 luma, "L").
	double sum = 0.0;
	for (size_t i = 0; i < n; ++i) {
		uint8_t *p = &rgba[i * 4];
		const float l = 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
		for (int c = 0; c < 3; ++c) {
			const float v = l + saturation * ((float)p[c] - l);
			p[c] = (uint8_t)std::lround(std::min(255.0f, std::max(0.0f, v)));
		}
		sum += 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
	}
	// ImageEnhance.Contrast: blend with the mean grey of the (saturated) picture.
	const float mean = (float)(int)(sum / (double)n + 0.5);
	for (size_t i = 0; i < n; ++i) {
		uint8_t *p = &rgba[i * 4];
		for (int c = 0; c < 3; ++c) {
			const float v = mean + contrast * ((float)p[c] - mean);
			p[c] = (uint8_t)std::lround(std::min(255.0f, std::max(0.0f, v)));
		}
	}
}

// ── ThumbnailWriter ──────────────────────────────────────────────────────────

ThumbnailWriter::ThumbnailWriter(std::string dir) : dir_(std::move(dir))
{
	thread_ = std::thread([this] { Run(); });
}

ThumbnailWriter::~ThumbnailWriter()
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		stop_ = true;
		jobs_.clear();
	}
	wake_.notify_all();
	if (thread_.joinable()) thread_.join();
}

bool
ThumbnailWriter::Failed(const std::string &key) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return std::find(failed_.begin(), failed_.end(), key) != failed_.end();
}

bool
ThumbnailWriter::Write(const std::string &key, std::vector<uint8_t> rgba, uint32_t width, uint32_t height)
{
	if (dir_.empty() || key.empty() || width == 0 || height == 0 || rgba.size() < (size_t)width * height * 4) {
		return false;
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (stop_ || jobs_.size() >= kMaxQueued) return false;
		if (std::find(failed_.begin(), failed_.end(), key) != failed_.end()) return false;
		Job job;
		job.key = key;
		job.rgba = std::move(rgba);
		job.width = width;
		job.height = height;
		jobs_.push_back(std::move(job));
	}
	wake_.notify_all();
	return true;
}

bool
ThumbnailWriter::WriteLater(const std::string &key, MakePixels make)
{
	if (dir_.empty() || key.empty() || !make) return false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (stop_ || jobs_.size() >= kMaxQueued) return false;
		if (std::find(failed_.begin(), failed_.end(), key) != failed_.end()) return false;
		Job job;
		job.key = key;
		job.make = std::move(make);
		jobs_.push_back(std::move(job));
	}
	wake_.notify_all();
	return true;
}

bool
ThumbnailWriter::TakeWritten()
{
	std::lock_guard<std::mutex> lock(mutex_);
	const bool w = written_;
	written_ = false;
	return w;
}

void
ThumbnailWriter::Run()
{
	std::unique_lock<std::mutex> lock(mutex_);
	for (;;) {
		wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
		if (stop_) return;
		Job job = std::move(jobs_.front());
		jobs_.pop_front();
		lock.unlock();
		bool ok = true;
		if (job.make) {
			ok = job.make(job.rgba, job.width, job.height) && job.width > 0 && job.height > 0 &&
			     job.rgba.size() >= (size_t)job.width * job.height * 4;
			job.make = nullptr;
			if (!ok) LOG_INFO("thumbnail: nothing captured for %s (left as the plain icon)", job.key.c_str());
		}
		if (ok) ok = WriteOne(job);
		lock.lock();
		if (ok) {
			written_ = true;
		} else if (std::find(failed_.begin(), failed_.end(), job.key) == failed_.end()) {
			failed_.push_back(job.key);
		}
	}
}

bool
ThumbnailWriter::WriteOne(const Job &job)
{
	std::vector<uint8_t> rgba = job.rgba;
	GradeThumbnail(rgba, job.width, job.height);
	for (size_t i = 0; i < (size_t)job.width * job.height; ++i) rgba[i * 4 + 3] = 255;  // opaque, always

	std::vector<uint8_t> png;
	png.reserve((size_t)job.width * job.height);
	if (stbi_write_png_to_func(AppendBytes, &png, (int)job.width, (int)job.height, 4, rgba.data(),
	                           (int)job.width * 4) == 0 ||
	    png.empty()) {
		LOG_INFO("thumbnail: could not encode %s (left as the plain icon)", job.key.c_str());
		return false;
	}

	const std::string path = ThumbnailCacheFile(dir_, job.key);
	const std::string tmp = path + kTempSuffix;
	std::error_code ec;
	fs::create_directories(fs::path(dir_), ec);
	{
		std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
		if (!out) {
			LOG_INFO("thumbnail: %s is not writable (left as the plain icon)", dir_.c_str());
			return false;
		}
		out.write((const char *)png.data(), (std::streamsize)png.size());
		out.close();
		if (!out) {
			fs::remove(fs::path(tmp), ec);
			LOG_INFO("thumbnail: could not write %s (left as the plain icon)", tmp.c_str());
			return false;
		}
	}
	fs::rename(fs::path(tmp), fs::path(path), ec);
	if (ec) {
		// Windows will not rename over an existing file on every file system: replace it.
		std::error_code rec;
		fs::remove(fs::path(path), rec);
		ec.clear();
		fs::rename(fs::path(tmp), fs::path(path), ec);
	}
	if (ec) {
		std::error_code rec;
		fs::remove(fs::path(tmp), rec);
		LOG_INFO("thumbnail: could not save %s: %s", path.c_str(), ec.message().c_str());
		return false;
	}
	const size_t pruned = TrimThumbnailCache(dir_, kMaxThumbnails);
	LOG_INFO("thumbnail: saved %s (%ux%u, %zu bytes%s)", path.c_str(), job.width, job.height, png.size(),
	         pruned > 0 ? ", older ones pruned" : "");
	return true;
}

} // namespace mvbrowser
