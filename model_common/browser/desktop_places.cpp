// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "desktop_places.h"

#include "library_cache.h"
#include "sample_models.h"
#include "thumbnail_cache.h"

#include "Log.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace mvbrowser {

using namespace dxr::library;  // library_cache.h

namespace {

// kMaxRecent, kMaxFolders (source bits 2..17), kMaxFolderDepth, kMaxFolderFiles: the
// Library's limits, shared with Android (library_cache.h).

constexpr int kBitSamples = 0;
constexpr int kBitRecent = 1;
constexpr int kBitFirstFolder = 2;

// What model_loader.cpp opens on desktop (model_validate_file).
const char *const kExtensions[] = {"glb", "gltf", "stl", "obj", "fbx", "usdz", "usd", "usda", "usdc"};

std::string LowerExt(const std::string &name)
{
	const size_t dot = name.rfind('.');
	if (dot == std::string::npos) return std::string();
	std::string ext = name.substr(dot + 1);
	for (char &c : ext) c = (char)std::tolower((unsigned char)c);
	return ext;
}

// The app's paths are narrow strings in the platform's own encoding: UTF-8 on macOS and
// Linux, the ANSI code page on Windows (GetOpenFileNameA, argv). ImGui draws UTF-8.
std::string ToUtf8(const std::string &native)
{
#if defined(_WIN32)
	if (native.empty()) return native;
	const int wn = MultiByteToWideChar(CP_ACP, 0, native.data(), (int)native.size(), nullptr, 0);
	if (wn <= 0) return native;
	std::wstring w((size_t)wn, L'\0');
	MultiByteToWideChar(CP_ACP, 0, native.data(), (int)native.size(), w.data(), wn);
	const int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
	if (un <= 0) return native;
	std::string u((size_t)un, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, u.data(), un, nullptr, nullptr);
	return u;
#else
	return native;
#endif
}

std::string FileName(const std::string &path)
{
	const size_t cut = path.find_last_of("/\\");
	return cut == std::string::npos ? path : path.substr(cut + 1);
}

std::string Stem(const std::string &file)
{
	const size_t dot = file.rfind('.');
	return dot == std::string::npos ? file : file.substr(0, dot);
}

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

bool IsFile(const std::string &path)
{
	std::error_code ec;
	return !path.empty() && fs::is_regular_file(fs::path(path), ec);
}

bool IsDir(const std::string &path)
{
	std::error_code ec;
	return !path.empty() && fs::is_directory(fs::path(path), ec);
}

int64_t ModifiedSeconds(const fs::path &p)
{
	std::error_code ec;
	const auto t = fs::last_write_time(p, ec);
	if (ec) return 0;
	// file_time_type's epoch is unspecified before C++20's clock_cast; the difference from
	// "now" in both clocks is portable and plenty for sorting.
	const auto now_file = fs::file_time_type::clock::now();
	const auto now_sys = std::chrono::system_clock::now();
	const auto sys = now_sys + std::chrono::duration_cast<std::chrono::system_clock::duration>(t - now_file);
	return (int64_t)std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

bool LessNoCase(const std::string &a, const std::string &b)
{
	return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
		return std::tolower((unsigned char)x) < std::tolower((unsigned char)y);
	});
}

} // namespace

bool
DesktopPlaces::Opens(const std::string &path)
{
	const std::string ext = LowerExt(FileName(path));
	for (const char *e : kExtensions) {
		if (ext == e) return true;
	}
	return false;
}

std::string
DesktopPlaces::StateDir()
{
#if defined(_WIN32)
	const char *appdata = std::getenv("APPDATA");
	if (appdata == nullptr || appdata[0] == '\0') return std::string();
	return std::string(appdata) + "\\DisplayXR\\ModelViewer";
#elif defined(__APPLE__)
	const char *home = std::getenv("HOME");
	if (home == nullptr || home[0] == '\0') return std::string();
	return std::string(home) + "/Library/Application Support/DisplayXR/ModelViewer";
#else
	const char *xdg = std::getenv("XDG_CONFIG_HOME");
	if (xdg != nullptr && xdg[0] == '/') return std::string(xdg) + "/displayxr/modelviewer";
	const char *home = std::getenv("HOME");
	if (home == nullptr || home[0] == '\0') return std::string();
	return std::string(home) + "/.config/displayxr/modelviewer";
#endif
}

void
DesktopPlaces::Init(std::string samplesDir, std::string stateDir)
{
	std::lock_guard<std::mutex> lock(mutex_);
	samplesDir_ = std::move(samplesDir);
	stateDir_ = stateDir.empty() ? StateDir() : std::move(stateDir);
	recent_.clear();
	folders_.clear();
	Load();
	LOG_INFO("browser: places: samples in %s, state in %s (%zu recent, %zu folder(s))", samplesDir_.c_str(),
	         stateDir_.c_str(), recent_.size(), folders_.size());
}

void
DesktopPlaces::Load()
{
	if (stateDir_.empty()) return;
	std::ifstream in(fs::path(Join(stateDir_, "browser.txt")));
	if (!in) return;
	std::string line;
	while (std::getline(in, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		const size_t tab = line.find('\t');
		if (tab == std::string::npos) continue;
		const std::string kind = line.substr(0, tab);
		const std::string path = line.substr(tab + 1);
		if (path.empty()) continue;
		if (kind == "recent" && recent_.size() < kMaxRecent) {
			recent_.push_back(path);
		} else if (kind == "folder" && folders_.size() < kMaxFolders &&
		           std::find(folders_.begin(), folders_.end(), path) == folders_.end()) {
			folders_.push_back(path);
		}
	}
}

void
DesktopPlaces::Save() const
{
	if (stateDir_.empty()) return;
	std::error_code ec;
	fs::create_directories(fs::path(stateDir_), ec);
	const std::string path = Join(stateDir_, "browser.txt");
	const std::string tmp = path + ".tmp";
	{
		std::ofstream out(fs::path(tmp), std::ios::trunc);
		if (!out) {
			LOG_WARN("browser: could not write %s", tmp.c_str());
			return;
		}
		out << "# DisplayXR Model Viewer: the in-app browser's recent models and folders\n";
		for (const std::string &f : folders_) out << "folder\t" << f << "\n";
		for (const std::string &r : recent_) out << "recent\t" << r << "\n";
	}
	fs::rename(fs::path(tmp), fs::path(path), ec);
	if (ec) {
		// Windows will not rename over an existing file on every filesystem: replace it.
		fs::remove(fs::path(path), ec);
		fs::rename(fs::path(tmp), fs::path(path), ec);
	}
}

void
DesktopPlaces::NoteOpened(const std::string &path)
{
	if (path.empty()) return;
	std::error_code ec;
	fs::path abs = fs::absolute(fs::path(path), ec);
	const std::string p = ec ? path : abs.lexically_normal().string();
	std::lock_guard<std::mutex> lock(mutex_);
	recent_.erase(std::remove(recent_.begin(), recent_.end(), p), recent_.end());
	recent_.insert(recent_.begin(), p);
	if (recent_.size() > kMaxRecent) recent_.resize(kMaxRecent);
	Save();
}

bool
DesktopPlaces::AddFolder(const std::string &path)
{
	if (!IsDir(path)) return false;
	std::error_code ec;
	fs::path abs = fs::absolute(fs::path(path), ec);
	std::string p = ec ? path : abs.lexically_normal().string();
	while (p.size() > 1 && (p.back() == '/' || p.back() == '\\') && !(p.size() == 3 && p[1] == ':')) p.pop_back();
	std::lock_guard<std::mutex> lock(mutex_);
	if (std::find(folders_.begin(), folders_.end(), p) != folders_.end()) return true;
	if (folders_.size() >= kMaxFolders) {
		LOG_WARN("browser: %zu folders already; not adding %s", folders_.size(), p.c_str());
		return false;
	}
	folders_.push_back(p);
	Save();
	return true;
}

void
DesktopPlaces::RemoveFolder(size_t index)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (index >= folders_.size()) return;
	folders_.erase(folders_.begin() + (ptrdiff_t)index);
	Save();
}

std::vector<std::string>
DesktopPlaces::Folders() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return folders_;
}

bool
DesktopPlaces::IsSample(const std::string &path, const std::string &samplesDir)
{
	if (path.empty() || samplesDir.empty()) return false;
	std::error_code ec;
	const fs::path p = fs::absolute(fs::path(path), ec).lexically_normal();
	if (ec) return false;
	const fs::path dir = fs::absolute(fs::path(samplesDir), ec).lexically_normal();
	if (ec) return false;
	fs::path parent = p.parent_path(), want = dir;
	// "dir/" and "dir" name the same folder.
	if (want.filename().empty()) want = want.parent_path();
	if (parent != want) return false;
	const std::string name = FileName(path);
	for (const SampleModel &m : kSampleModels) {
		if (name == m.file) return true;
	}
	return false;
}

std::string
DesktopPlaces::ThumbnailDirFor(const std::string &stateDir)
{
	const std::string dir = stateDir.empty() ? StateDir() : stateDir;
	return dir.empty() ? std::string() : Join(dir, "thumbs");
}

std::string
DesktopPlaces::ThumbnailDir() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return stateDir_.empty() ? std::string() : Join(stateDir_, "thumbs");
}

std::string
DesktopPlaces::ThumbnailCachePath(const std::string &modelPath) const
{
	return ThumbnailCacheFile(ThumbnailDir(), ThumbnailKeyForFile(modelPath));
}

void
DesktopPlaces::List(std::vector<ModelEntry> &entries, std::vector<dxr::browser::Source> &sources)
{
	std::string samplesDir;
	std::vector<std::string> recent, folders;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		samplesDir = samplesDir_;
		recent = recent_;
		folders = folders_;
	}
	entries.clear();
	sources.clear();

	// The view pair cached for a user's model (ThumbnailCachePath), made when it first opened.
	auto thumbFor = [this](const std::string &path) {
		const std::string cached = ThumbnailCachePath(path);
		return IsFile(cached) ? cached : std::string();
	};
	// A user's model with none yet: the key and size the Library's backfill needs.
	auto wantThumb = [](ModelEntry &e) {
		if (!e.thumb.empty()) return;
		int64_t size = -1, mtime = 0;
		if (!ThumbnailFileStat(e.uri, size, mtime)) return;
		e.thumbKey = ThumbnailKeyForFile(e.uri);
		e.bytes = size;
	};

	// Samples: the bundled models, in their authored order. (The material test scenes a dev
	// build copies next to the executable are test assets, not samples: not listed.)
	{
		dxr::browser::Source s;
		s.name = "Samples";
		s.bit = kBitSamples;
		s.byOrder = true;
		s.tag = kSourceSamples;
		sources.push_back(s);
		int order = 0;
		auto addSample = [&](const char *file, const char *title) {
			const std::string path = Join(samplesDir, file);
			if (!IsFile(path)) return;
			ModelEntry e;
			e.name = file;
			e.title = title;
			e.uri = path;
			const std::string thumb = Join(Join(samplesDir, "thumbs"), Stem(file) + "_2x1.png");  // a view pair
			e.thumb = IsFile(thumb) ? thumb : thumbFor(path);
			e.sources = 1ull << kBitSamples;
			e.order = order++;
			e.key = "samples";
			entries.push_back(std::move(e));
		};
		if (!samplesDir.empty()) {
			for (const SampleModel &m : kSampleModels) addSample(m.file, m.title);
		}
	}

	// Recent: newest first; files gone since are left out (and kept in the file, in case
	// a drive comes back).
	{
		dxr::browser::Source s;
		s.name = "Recent";
		s.bit = kBitRecent;
		s.byOrder = true;
		s.tag = kSourceRecent;
		sources.push_back(s);
		int order = 0;
		for (const std::string &path : recent) {
			if (!IsFile(path)) continue;
			ModelEntry e;
			e.name = ToUtf8(FileName(path));
			e.uri = path;
			e.thumb = thumbFor(path);
			wantThumb(e);
			e.sources = 1ull << kBitRecent;
			e.order = order++;
			e.key = "recent";
			e.modified = ModifiedSeconds(fs::path(path));
			entries.push_back(std::move(e));
		}
	}

	// Each folder: its models, a few levels deep, by path.
	for (size_t f = 0; f < folders.size(); ++f) {
		const int bit = kBitFirstFolder + (int)f;
		dxr::browser::Source s;
		std::string label = ToUtf8(FileName(folders[f]));
		if (label.empty()) label = ToUtf8(folders[f]);
		s.name = label;
		s.bit = bit;
		s.byOrder = true;
		s.tag = kSourceFolder + (int)f;
		sources.push_back(s);

		std::vector<fs::path> found;
		std::error_code ec;
		fs::recursive_directory_iterator it(fs::path(folders[f]), fs::directory_options::skip_permission_denied, ec);
		const fs::recursive_directory_iterator end;
		while (!ec && it != end && found.size() < kMaxFolderFiles) {
			const fs::directory_entry &de = *it;
			try {
				// string() throws on Windows for a name the ANSI code page cannot hold; the
				// loaders take narrow paths, so such a file could not open anyway.
				const std::string name = de.path().filename().string();
				std::error_code tec;
				if (de.is_directory(tec)) {
					if (it.depth() >= kMaxFolderDepth - 1 || (!name.empty() && name[0] == '.')) {
						it.disable_recursion_pending();
					}
				} else if (de.is_regular_file(tec) && Opens(name)) {
					(void)de.path().string();
					found.push_back(de.path());
				}
			} catch (const std::exception &) {
				std::error_code dec;
				if (de.is_directory(dec)) it.disable_recursion_pending();
			}
			it.increment(ec);
		}
		if (ec) LOG_WARN("browser: listing %s stopped: %s", folders[f].c_str(), ec.message().c_str());
		std::sort(found.begin(), found.end(),
		          [](const fs::path &a, const fs::path &b) { return LessNoCase(a.string(), b.string()); });
		int order = 0;
		for (const fs::path &p : found) {
			ModelEntry e;
			e.name = ToUtf8(p.filename().string());
			e.uri = p.string();
			e.thumb = thumbFor(e.uri);
			wantThumb(e);
			e.sources = 1ull << bit;
			e.order = order++;
			e.key = "folder:" + folders[f];
			e.modified = ModifiedSeconds(p);
			entries.push_back(std::move(e));
		}
		LOG_INFO("browser: folder %s: %zu model(s)", folders[f].c_str(), found.size());
	}
}

// ── FileModelIo ──────────────────────────────────────────────────────────────

int64_t
FileModelIo::Size(const std::string &uri)
{
	std::error_code ec;
	const auto n = fs::file_size(fs::path(uri), ec);
	return ec ? -1 : (int64_t)n;
}

bool
FileModelIo::ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out)
{
	std::ifstream in(fs::path(uri), std::ios::binary);
	if (!in) return false;
	in.seekg((std::streamoff)offset);
	if (!in) return false;
	in.read((char *)out, (std::streamsize)n);
	return (size_t)in.gcount() == n;
}

bool
FileModelIo::ReadAll(const std::string &uri, std::vector<uint8_t> &out)
{
	const int64_t n = Size(uri);
	if (n <= 0 || n > (int64_t)(64u << 20)) return false;
	out.resize((size_t)n);
	return ReadAt(uri, 0, (size_t)n, out.data());
}

} // namespace mvbrowser
