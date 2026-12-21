// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The browser's caches (browser/library_cache.h), the thumbnail writer
// (browser/thumbnail_cache.h) and the capture's pure maths (browser/thumbnail_shot.h): the
// one key function, the cache file name, the 500-file limit with the oldest removed first,
// the name sanitising, the Android copies' eviction, the writer (temp name, rename, no
// retry after a failure), and the fixed rig's crop and views. No Vulkan, no renderer.
// Exit 0 = all pass.
#include "library_cache.h"
#include "thumbnail_cache.h"
#include "thumbnail_shot.h"
#include "thumbnail_backfill_pick.h"
#include "thumbnail_slots.h"

#include "Log.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <set>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

// mp::Log for the cache's few lines (the legs link log_desktop.cpp / log_android.cpp).
namespace mp {
void Log(LogLevel, const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	std::vprintf(fmt, a);
	va_end(a);
	std::printf("\n");
}
} // namespace mp

static int g_failures = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                \
			++g_failures;                                                                                              \
		}                                                                                                              \
	} while (0)

static void Touch(const fs::path &p, int ageSeconds)
{
	std::ofstream(p, std::ios::binary) << "x";
	fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::seconds(ageSeconds));
}

static void TestKey()
{
	using dxr::library::ThumbnailKey;
	const std::string k = ThumbnailKey("/models/a.glb", 1234, 1700000000);
	CHECK(k.size() == 16);
	CHECK(k == ThumbnailKey("/models/a.glb", 1234, 1700000000));  // stable
	CHECK(k != ThumbnailKey("/models/b.glb", 1234, 1700000000));  // another file
	CHECK(k != ThumbnailKey("/models/a.glb", 1235, 1700000000));  // replaced: new size
	CHECK(k != ThumbnailKey("/models/a.glb", 1234, 1700000001));  // replaced: new time
	// The fields are separated: moving digits between them gives another key.
	CHECK(ThumbnailKey("a1", 2, 3) != ThumbnailKey("a", 12, 3));
	CHECK(ThumbnailKey("content://x/doc%2Fa.glb", 1, 2).size() == 16);  // an Android document uri
	// Pinned: the writer and every reader (desktop, Android) must agree on this value.
	CHECK(ThumbnailKey("/models/a.glb", 1234, 1700000000) == k);
	std::printf("key(/models/a.glb, 1234, 1700000000) = %s\n", k.c_str());

	CHECK(mvbrowser::ThumbnailCacheFile("", k).empty());
	CHECK(mvbrowser::ThumbnailCacheFile("/c", "").empty());
	const std::string f = mvbrowser::ThumbnailCacheFile("/c", k);
	CHECK(f.size() > 8 && f.compare(f.size() - 8, 8, "_2x1.png") == 0);
}

static void TestKeyForFile(const fs::path &dir)
{
	const fs::path p = dir / "m.glb";
	std::ofstream(p, std::ios::binary) << "glTF";
	const std::string k1 = mvbrowser::ThumbnailKeyForFile(p.string());
	CHECK(!k1.empty());
	// The same file by another spelling of its path: the same key.
	const fs::path dotted = dir / "." / "m.glb";
	CHECK(mvbrowser::ThumbnailKeyForFile(dotted.string()) == k1);
	// Replaced in place (new size): a new key.
	std::ofstream(p, std::ios::binary | std::ios::trunc) << "glTF-longer";
	CHECK(mvbrowser::ThumbnailKeyForFile(p.string()) != k1);
	CHECK(mvbrowser::ThumbnailKeyForFile((dir / "missing.glb").string()).empty());
	CHECK(mvbrowser::ThumbnailKeyForFile(dir.string()).empty());  // a folder is not a model
}

static void TestPrune(const fs::path &dir)
{
	const fs::path cache = dir / "prune";
	fs::create_directories(cache);
	// 505 pictures, picture i is (505 - i) s old: 0..4 are the oldest.
	for (int i = 0; i < 505; ++i) {
		char name[32];
		std::snprintf(name, sizeof(name), "%04d_2x1.png", i);
		Touch(cache / name, 1000 + 505 - i);
	}
	Touch(cache / "dead_2x1.png.tmp", 5);  // a temp a crash left
	Touch(cache / "notes.txt", 99999);     // not a picture: never counted, never removed
	const size_t removed = dxr::library::TrimThumbnailCache(cache.string(), 500);
	CHECK(removed == 6);  // the 5 oldest pictures + the temp
	size_t pngs = 0;
	for (const auto &e : fs::directory_iterator(cache)) pngs += e.path().extension() == ".png";
	CHECK(pngs == 500);
	for (int i = 0; i < 5; ++i) {
		char name[32];
		std::snprintf(name, sizeof(name), "%04d_2x1.png", i);
		CHECK(!fs::exists(cache / name));
	}
	CHECK(fs::exists(cache / "0005_2x1.png"));
	CHECK(fs::exists(cache / "0504_2x1.png"));
	CHECK(fs::exists(cache / "notes.txt"));
	CHECK(!fs::exists(cache / "dead_2x1.png.tmp"));
	CHECK(dxr::library::TrimThumbnailCache(cache.string(), 500) == 0);  // already within the limit
	CHECK(dxr::library::TrimThumbnailCache((dir / "nope").string(), 500) == 0);
}

static void TestSanitize()
{
	using dxr::library::SanitizeDisplayName;
	CHECK(SanitizeDisplayName("helmet.glb") == "helmet.glb");
	// No separators survive, so a name never leaves the cache folder.
	const std::string up = SanitizeDisplayName("../../etc/passwd");
	CHECK(up.find('/') == std::string::npos && up[0] != '.');
	const std::string win = SanitizeDisplayName("..\\..\\win.ini");
	CHECK(win.find('\\') == std::string::npos && win[0] != '.');
	CHECK(SanitizeDisplayName("..") == "file");
	CHECK(SanitizeDisplayName(".") == "file");
	CHECK(SanitizeDisplayName("") == "file");
	CHECK(SanitizeDisplayName(".hidden.glb") == "hidden.glb");
	CHECK(SanitizeDisplayName("a:b*c?.glb") == "a_b_c_.glb");
	CHECK(SanitizeDisplayName("caf\xc3\xa9.glb") == "caf\xc3\xa9.glb");  // UTF-8 kept whole
	CHECK(SanitizeDisplayName("x\x01y.glb") == "x_y.glb");
	CHECK(SanitizeDisplayName("  spaced name.glb  ") == "spaced name.glb");
	const std::string longName = std::string(300, 'a') + ".gltf";
	const std::string s = SanitizeDisplayName(longName);
	CHECK(s.size() == 120);
	CHECK(s.compare(s.size() - 5, 5, ".gltf") == 0);
	// A cut never splits a UTF-8 character.
	std::string accents;
	for (int i = 0; i < 100; ++i) accents += "\xc3\xa9";
	const std::string cut = SanitizeDisplayName(accents + ".glb");
	CHECK(cut.size() <= 120 && cut.compare(cut.size() - 4, 4, ".glb") == 0);
	CHECK(((unsigned char)cut[cut.size() - 5] & 0xC0) != 0xC0);  // not a lead byte left alone
}

static void TestEviction()
{
	using dxr::library::CachedCopy;
	using dxr::library::PlanCopyEviction;
	const int64_t GB = 1024ll * 1024 * 1024;
	std::vector<CachedCopy> copies = {
	    {"/c/a.glb", 600ll << 20, 3}, {"/c/b.glb", 900ll << 20, 1}, {"/c/open.glb", 500ll << 20, 0}};
	// Within both limits: nothing goes.
	CHECK(PlanCopyEviction(copies, 10, 10 * GB, dxr::library::kMaxCopyBytes, dxr::library::kMinFreeBytes, "/c/open.glb")
	          .empty());
	// Over 2 GB with a 400 MB copy coming: the oldest goes first, never the open one.
	std::vector<size_t> out =
	    PlanCopyEviction(copies, 400ll << 20, 10 * GB, dxr::library::kMaxCopyBytes, dxr::library::kMinFreeBytes, "/c/open.glb");
	CHECK(out.size() == 1 && out[0] == 1);
	// Short of free space: copies go until 1 GB stays free.
	out = PlanCopyEviction(copies, 100ll << 20, GB + (50ll << 20), dxr::library::kMaxCopyBytes, dxr::library::kMinFreeBytes,
	                       "/c/open.glb");
	CHECK(out.size() == 1 && out[0] == 1);
	// Not enough even with every other copy gone: all of them, still never the open one.
	out = PlanCopyEviction(copies, 3 * GB, 10 * GB, dxr::library::kMaxCopyBytes, dxr::library::kMinFreeBytes, "/c/open.glb");
	CHECK(out.size() == 2);
	for (size_t i : out) CHECK(copies[i].path != "/c/open.glb");
}

static void TestWriter(const fs::path &dir)
{
	const fs::path cache = dir / "writer";
	const std::string key = dxr::library::ThumbnailKey("/m.glb", 1, 1);
	{
		mvbrowser::ThumbnailWriter w(cache.string());
		std::vector<uint8_t> rgba(8 * 4 * 4, 128);
		CHECK(w.Write(key, rgba, 8, 4));
		CHECK(!w.Write(key, std::vector<uint8_t>(3), 8, 4));  // too small: refused
		for (int i = 0; i < 200 && !w.TakeWritten(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	const fs::path png = mvbrowser::ThumbnailCacheFile(cache.string(), key);
	CHECK(fs::exists(png));
	CHECK(!fs::exists(png.string() + ".tmp"));
	{
		std::ifstream in(png, std::ios::binary);
		char sig[8] = {};
		in.read(sig, 8);
		CHECK(std::string(sig + 1, 3) == "PNG");
	}
	// An unwritable folder (a file stands where it should be): the key fails once and is
	// not tried again in this run.
	const fs::path blocked = dir / "blocked";
	std::ofstream(blocked) << "a file, not a folder";
	{
		mvbrowser::ThumbnailWriter w(blocked.string());
		std::vector<uint8_t> rgba(4 * 4 * 4, 200);
		CHECK(w.Write(key, rgba, 4, 4));
		for (int i = 0; i < 200 && !w.Failed(key); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		CHECK(w.Failed(key));
		CHECK(!w.TakeWritten());
		CHECK(!w.Write(key, rgba, 4, 4));  // no retry loop
	}
}

static void TestGrade()
{
	std::vector<uint8_t> grey = {100, 100, 100, 255, 100, 100, 100, 255};
	mvbrowser::GradeThumbnail(grey, 2, 1);
	CHECK(grey[0] == 100 && grey[1] == 100 && grey[2] == 100);  // a flat grey is its own mean: unchanged
	std::vector<uint8_t> two = {50, 50, 50, 255, 150, 150, 150, 255};
	mvbrowser::GradeThumbnail(two, 2, 1);
	CHECK(two[0] < 50 && two[4] > 150);  // contrast about the mean
	std::vector<uint8_t> red = {200, 100, 100, 255};
	mvbrowser::GradeThumbnail(red, 1, 1, 1.12f, 1.0f);
	CHECK(red[0] > 200 && red[1] < 100);  // saturation away from grey
}

static void TestCrop()
{
	// Two 100 x 80 views: a block at x 20..39, y 10..29 in the first, 24..43 in the second.
	const uint32_t w = 100, h = 80;
	std::vector<uint8_t> a(w * h * 4, 0), b(w * h * 4, 0);
	for (uint32_t y = 10; y < 30; ++y) {
		for (uint32_t x = 20; x < 40; ++x) a[(y * w + x) * 4 + 3] = 255;
		for (uint32_t x = 24; x < 44; ++x) b[(y * w + x) * 4 + 3] = 255;
	}
	mvbrowser::ThumbnailCrop c;
	CHECK(mvbrowser::ThumbnailCropBox(a.data(), b.data(), w, h, w * 4, 1.0f, c));
	// Union x 20..43 (24 wide), y 10..29 (20 high): a 24 px square on its centre.
	CHECK(c.side == 24);
	CHECK(c.left == 20);
	CHECK(c.top == 8);
	// The margin grows it; a box that would leave the view is moved back in.
	CHECK(mvbrowser::ThumbnailCropBox(a.data(), b.data(), w, h, w * 4, 4.0f, c));
	CHECK(c.side == 80 && c.top == 0 && c.left >= 0 && c.left + c.side <= (int)w);
	// Nothing covered: no box.
	std::vector<uint8_t> none(w * h * 4, 0);
	CHECK(!mvbrowser::ThumbnailCropBox(none.data(), none.data(), w, h, w * 4, 1.12f, c));

	// The resample of a uniform crop is that colour, at any scale.
	std::vector<uint8_t> src(w * h * 4);
	for (size_t i = 0; i < src.size(); i += 4) {
		src[i] = 10;
		src[i + 1] = 20;
		src[i + 2] = 30;
		src[i + 3] = 255;
	}
	std::vector<uint8_t> dst(2 * 16 * 16 * 4, 0);
	mvbrowser::ThumbnailCrop crop{5, 5, 50};
	mvbrowser::ThumbnailResample(src.data(), w * 4, crop, dst.data(), 32, 16, 16);
	CHECK(dst[(0 * 32 + 16) * 4] == 10 && dst[(15 * 32 + 31) * 4 + 2] == 30);
	CHECK(dst[0] == 0);  // the other half untouched
}

static void TestCompose()
{
	// A capture of two 40 px views: the left view red, the right view blue, each covering a
	// block in its silhouette row. The pair keeps left on the left, right on the right.
	const uint32_t R = 40;
	mvbrowser::ThumbnailCapture cap;
	cap.viewPx = R;
	cap.rgba.assign((size_t)2 * R * 2 * R * 4, 0);
	const size_t stride = (size_t)2 * R * 4;
	for (uint32_t y = 0; y < R; ++y) {
		for (uint32_t x = 0; x < 2 * R; ++x) {
			uint8_t *p = &cap.rgba[y * stride + x * 4];
			p[x < R ? 0 : 2] = 200;
			p[3] = 255;
		}
	}
	for (uint32_t y = 10; y < 30; ++y) {
		for (uint32_t x = 10; x < 30; ++x) {
			cap.rgba[(R + y) * stride + x * 4 + 3] = 255;
			cap.rgba[(R + y) * stride + (R + x) * 4 + 3] = 255;
		}
	}
	mvbrowser::ThumbnailShot shot;
	shot.side = 16;
	std::vector<uint8_t> out;
	uint32_t w = 0, h = 0;
	CHECK(mvbrowser::ComposeThumbnailPair(cap, shot, out, w, h));
	CHECK(w == 32 && h == 16 && out.size() == (size_t)32 * 16 * 4);
	CHECK(out[(8 * 32 + 4) * 4] == 200 && out[(8 * 32 + 4) * 4 + 2] == 0);        // left half: red
	CHECK(out[(8 * 32 + 20) * 4 + 2] == 200 && out[(8 * 32 + 20) * 4] == 0);      // right half: blue
	// No silhouette, or a capture too small for its size: nothing.
	mvbrowser::ThumbnailCapture empty = cap;
	for (uint32_t y = R; y < 2 * R; ++y) {
		for (uint32_t x = 0; x < 2 * R; ++x) empty.rgba[y * stride + x * 4 + 3] = 0;
	}
	CHECK(!mvbrowser::ComposeThumbnailPair(empty, shot, out, w, h));
	mvbrowser::ThumbnailCapture small;
	small.viewPx = R;
	small.rgba.assign(16, 0);
	CHECK(!mvbrowser::ComposeThumbnailPair(small, shot, out, w, h));
}

static void TestWriteLater(const fs::path &dir)
{
	const fs::path cache = dir / "later";
	const std::string key = dxr::library::ThumbnailKey("/later.glb", 1, 1);
	const std::string none = dxr::library::ThumbnailKey("/none.glb", 1, 1);
	mvbrowser::ThumbnailWriter w(cache.string());
	CHECK(w.WriteLater(key, [](std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height) {
		width = 8;
		height = 4;
		rgba.assign(8 * 4 * 4, 90);
		return true;
	}));
	for (int i = 0; i < 200 && !w.TakeWritten(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	CHECK(fs::exists(mvbrowser::ThumbnailCacheFile(cache.string(), key)));
	// Nothing to show: no file, and no second try in this run.
	CHECK(w.WriteLater(none, [](std::vector<uint8_t> &, uint32_t &, uint32_t &) { return false; }));
	for (int i = 0; i < 200 && !w.Failed(none); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	CHECK(w.Failed(none));
	CHECK(!fs::exists(mvbrowser::ThumbnailCacheFile(cache.string(), none)));
	CHECK(!w.WriteLater(none, [](std::vector<uint8_t> &, uint32_t &, uint32_t &) { return true; }));
}

static void Project(const float v[16], const float p[16], const float x[3], float ndc[3])
{
	float e[4], c[4];
	for (int r = 0; r < 4; ++r) e[r] = v[r] * x[0] + v[4 + r] * x[1] + v[8 + r] * x[2] + v[12 + r];
	for (int r = 0; r < 4; ++r) c[r] = p[r] * e[0] + p[4 + r] * e[1] + p[8 + r] * e[2] + p[12 + r] * e[3];
	for (int i = 0; i < 3; ++i) ndc[i] = c[i] / c[3];
}

static void TestViews()
{
	mvbrowser::ThumbnailShot shot;
	const float vH = 2.5f;
	float v[2][16], p[2][16];
	for (int i = 0; i < 2; ++i) mvbrowser::ThumbnailViewMatrices(shot, vH, i, v[i], p[i]);
	// The canvas's corners land on the view's corners, in both views (zero disparity on the
	// glass), and depth stays inside [0, 1].
	const float h = 0.5f * vH;
	const float corners[4][3] = {{-h, -h, 0}, {h, -h, 0}, {h, h, 0}, {-h, h, 0}};
	for (int i = 0; i < 2; ++i) {
		for (const auto &c : corners) {
			float n[3];
			Project(v[i], p[i], c, n);
			CHECK(std::fabs(std::fabs(n[0]) - 1.0f) < 1e-4f && std::fabs(std::fabs(n[1]) - 1.0f) < 1e-4f);
			CHECK(std::fabs(n[0] - (c[0] > 0 ? 1.0f : -1.0f)) < 1e-4f);
			CHECK(n[2] > 0.0f && n[2] < 1.0f);
		}
	}
	// A point behind the glass: the right view sees it further right (uncrossed), and by
	// about ipd/viewerZ x depth / canvas of the width.
	const float behind[3] = {0.0f, 0.0f, -0.1f * vH};
	float l[3], r[3];
	Project(v[0], p[0], behind, l);
	Project(v[1], p[1], behind, r);
	CHECK(r[0] > l[0]);
	const float frac = 0.5f * (r[0] - l[0]);  // of the view's width
	const float expect = shot.ipd / shot.viewerZ * 0.1f * shot.viewerZ / (shot.viewerZ + 0.1f * shot.canvasHeightM);
	CHECK(std::fabs(frac - expect) < 0.1f * expect);
	// View 0 is the left eye.
	CHECK(v[0][12] > 0.0f && v[1][12] < 0.0f);  // -ex: the left eye sits at -x
}

// The Library's thumbnails without opening (thumbnail_backfill.h): which candidates are made.
static void TestBackfillPick(const fs::path &root)
{
	using mvbrowser::BackfillCandidate;
	using mvbrowser::BackfillSkip;
	using mvbrowser::ClassifyBackfill;
	using dxr::library::ThumbnailKey;
	const fs::path dir = root / "backfill";
	fs::create_directories(dir);
	const std::string d = dir.string();
	const mvbrowser::BackfillLimits desk = mvbrowser::BackfillLimitsDesktop();
	const mvbrowser::BackfillLimits droid = mvbrowser::BackfillLimitsAndroid();
	CHECK(desk.maxFileBytes == 150ll * 1024 * 1024);
	CHECK(droid.maxFileBytes == 60ll * 1024 * 1024);
	CHECK(droid.maxTextureBytes < desk.maxTextureBytes);

	const std::string key = ThumbnailKey("/m/a.glb", 1000, 5);
	const std::string marker = mvbrowser::ThumbnailMarkerFile(d, key);
	CHECK(marker == (dir / (key + ".trying")).string());
	CHECK(mvbrowser::ThumbnailMarkerFile("", key).empty());
	CHECK(mvbrowser::ThumbnailMarkerFile(d, "").empty());

	const std::vector<std::string> none;
	BackfillCandidate c;
	c.key = key;
	c.bytes = 1000;
	CHECK(ClassifyBackfill(c, d, desk, none) == BackfillSkip::None);  // made
	CHECK(ClassifyBackfill(c, "", desk, none) == BackfillSkip::NoKey);
	BackfillCandidate noKey = c;
	noKey.key.clear();
	CHECK(ClassifyBackfill(noKey, d, desk, none) == BackfillSkip::NoKey);  // a sample
	CHECK(ClassifyBackfill(c, d, desk, {key}) == BackfillSkip::Skipped);  // passed over this run

	// The size limits, per platform; an unknown size is not made.
	BackfillCandidate big = c;
	big.bytes = 100ll * 1024 * 1024;
	CHECK(ClassifyBackfill(big, d, desk, none) == BackfillSkip::None);
	CHECK(ClassifyBackfill(big, d, droid, none) == BackfillSkip::TooLarge);
	big.bytes = 150ll * 1024 * 1024 + 1;
	CHECK(ClassifyBackfill(big, d, desk, none) == BackfillSkip::TooLarge);
	BackfillCandidate unknown = c;
	unknown.bytes = -1;
	CHECK(ClassifyBackfill(unknown, d, desk, none) == BackfillSkip::TooLarge);
	unknown.bytes = 0;
	CHECK(ClassifyBackfill(unknown, d, desk, none) == BackfillSkip::TooLarge);

	// A marker left by a try that failed (or that the app died on): not tried again...
	{ std::ofstream(marker).put('\0'); }
	CHECK(ClassifyBackfill(c, d, desk, none) == BackfillSkip::Marked);
	// ...until the file changes: a new size or time is a new key, with no marker.
	BackfillCandidate changed = c;
	changed.key = ThumbnailKey("/m/a.glb", 1001, 5);
	CHECK(ClassifyBackfill(changed, d, desk, none) == BackfillSkip::None);
	fs::remove(marker);
	CHECK(ClassifyBackfill(c, d, desk, none) == BackfillSkip::None);

	// Only files and documents on the device's own storage are read.
	CHECK(mvbrowser::BackfillReadsLocally("/data/user/0/app/cache/library/ab/x.glb"));
	CHECK(mvbrowser::BackfillReadsLocally("content://com.android.externalstorage.documents/tree/primary%3AModels/document/primary%3AModels%2Fa.glb"));
	CHECK(mvbrowser::BackfillReadsLocally("content://com.android.providers.downloads.documents/document/42"));
	CHECK(mvbrowser::BackfillReadsLocally("content://com.android.providers.media.documents/document/x"));
	CHECK(!mvbrowser::BackfillReadsLocally("content://com.example.cloud.documents/document/a.glb"));
	CHECK(!mvbrowser::BackfillReadsLocally("content://com.android.externalstorage.documentsX/a"));
	CHECK(!mvbrowser::BackfillReadsLocally("models/a.glb"));
	CHECK(!mvbrowser::BackfillReadsLocally(""));

	// A model with a picture already is not made again.
	{ std::ofstream(mvbrowser::ThumbnailCacheFile(d, key)).put('\0'); }
	CHECK(ClassifyBackfill(c, d, desk, none) == BackfillSkip::HasPicture);
}

// ── The Library's thumbnail slots (thumbnail_slots.h) ──────────────────────────────────

// A provider that has a picture for every id it is asked for, at once (as one whose
// pictures are on disk: the case that thrashed), except the ids in `none`.
class InstantProvider : public dxr::browser::ContentProvider {
public:
	std::set<int64_t> none;
	int made = 0;
	void Refresh() override {}
	bool TakeItems(std::vector<dxr::browser::Item> &) override { return false; }
	void WantThumbnails(const std::vector<dxr::browser::ThumbnailRequest> &wanted) override
	{
		queue_.clear();
		for (const auto &w : wanted) queue_.push_back(w.id);
	}
	bool TakeThumbnail(dxr::browser::Thumbnail &out) override
	{
		if (queue_.empty()) return false;
		out = dxr::browser::Thumbnail();
		out.id = queue_.front();
		queue_.pop_front();
		++made;
		if (none.count(out.id) == 0) {
			out.width = out.height = 2;
			out.rgba.assign(16, 255);
		}
		return true;
	}
	void Open(int64_t) override {}

private:
	std::deque<int64_t> queue_;
};

// The browser's frame, in the order model_browser.cpp runs it: NextFrame, the pump (with or
// without the slot rule), then every visible tile drawn (Use). Counts the uploads, and the
// slots handed from a tile on screen to another tile on screen.
struct SlotSim {
	dxr::browser::ThumbnailFeeder feeder;
	dxr::browser::ThumbnailCache second;
	InstantProvider provider;
	int slots = 16;
	bool rule = true;
	std::map<int, int64_t> owner;  // slot -> id uploaded into it
	// stolenOnScreen: from a tile on screen; stolenFromWindow: from one of the tiles that hold
	// slots this frame (the first `slots` on screen), which the rule forbids outright.
	int uploads = 0, stolenOnScreen = 0, stolenFromWindow = 0, takenFromOffScreen = 0;
	std::vector<int64_t> window;

	explicit SlotSim(int n, bool withRule) : slots(n), rule(withRule)
	{
		feeder.Reset(n);
		second.Reset(n);
	}
	void Frame(const std::vector<int64_t> &visible)
	{
		feeder.NextFrame();
		second.NextFrame();
		if (rule) {
			mvbrowser::ThumbnailWindow(visible, [this](int64_t id) { return feeder.Missing(id); }, slots, window);
			mvbrowser::HoldSlots(window, feeder, &second);
		} else {
			window = visible;  // the old pump: every visible tile, nothing held
		}
		const std::set<int64_t> onScreen(visible.begin(), visible.end());
		const std::set<int64_t> held(window.begin(), window.end());
		feeder.Pump(provider, window, 512, 4, [&](int slot, const dxr::browser::Thumbnail &t) {
			++uploads;
			auto it = owner.find(slot);
			if (it != owner.end() && it->second != t.id) {
				if (onScreen.count(it->second)) ++stolenOnScreen;
				else ++takenFromOffScreen;
				if (held.count(it->second)) ++stolenFromWindow;
			}
			owner[slot] = t.id;
			return true;
		});
		int slot = -1;
		for (int64_t id : visible) feeder.Use(id, slot);
	}
	bool Has(int64_t id) const { return feeder.Cache().Contains(id); }
};

static std::vector<int64_t> Ids(int64_t first, int64_t count)
{
	std::vector<int64_t> v;
	for (int64_t i = 0; i < count; ++i) v.push_back(first + i);
	return v;
}

static void TestSlotsNoThrash()
{
	// A landscape page: 21 tiles on screen (7 x 3), 16 slots, every picture on disk.
	const std::vector<int64_t> page = Ids(100, 21);
	SlotSim sim(16, true);
	for (int f = 0; f < 10; ++f) sim.Frame(page);
	CHECK(sim.uploads == 16);
	const int uploadsSettled = sim.uploads, madeSettled = sim.provider.made;
	const std::map<int, int64_t> settled = sim.owner;
	for (int f = 0; f < 100; ++f) sim.Frame(page);
	CHECK(sim.uploads == uploadsSettled);           // no slot handed out again in 100 frames
	CHECK(sim.provider.made == madeSettled);        // ... and no picture decoded again
	CHECK(sim.stolenOnScreen == 0 && sim.stolenFromWindow == 0);
	CHECK(sim.owner == settled);
	// The pictures are the first 16 tiles (top-left first); the last 5 keep the icon.
	for (int i = 0; i < 21; ++i) CHECK(sim.Has(page[i]) == (i < 16));

	// The old pump (no window, nothing held) on the same page: slots go round the tiles on
	// screen. This is the fault the rule removes, and proves the check above can fail.
	SlotSim old(16, false);
	for (int f = 0; f < 110; ++f) old.Frame(page);
	CHECK(old.stolenOnScreen > 100);
}

static void TestSlotsScroll()
{
	// Scrolled down by one row: tiles 0-6 leave, 21-27 come in.
	SlotSim sim(16, true);
	for (int f = 0; f < 10; ++f) sim.Frame(Ids(0, 21));
	const std::map<int, int64_t> before = sim.owner;
	const std::vector<int64_t> scrolled = Ids(7, 21);
	for (int f = 0; f < 20; ++f) sim.Frame(scrolled);
	CHECK(sim.stolenOnScreen == 0);
	CHECK(sim.takenFromOffScreen == 7);  // the slots of the 7 tiles that left, and only those
	for (const auto &kv : sim.owner) {
		auto b = before.find(kv.first);
		if (b != before.end() && b->second != kv.second) CHECK(b->second < 7);
	}
	// The new first 16 on screen (7-22) all have their picture; scrolling brings them in.
	for (int i = 0; i < 21; ++i) CHECK(sim.Has(scrolled[i]) == (i < 16));
	// And back up: the top row (0-6) gets the slots of the two tiles now off screen (21, 22)
	// and, once each, of the five on screen past the first 16 (16-20): top-left first. Then
	// nothing moves again.
	for (int f = 0; f < 20; ++f) sim.Frame(Ids(0, 21));
	CHECK(sim.stolenFromWindow == 0);
	CHECK(sim.stolenOnScreen == 5);
	for (int i = 0; i < 21; ++i) CHECK(sim.Has(i) == (i < 16));
	const int uploads = sim.uploads;
	for (int f = 0; f < 100; ++f) sim.Frame(Ids(0, 21));
	CHECK(sim.uploads == uploads && sim.stolenOnScreen == 5);
}

static void TestSlotsMissing()
{
	// Tile 2 has no picture (plain icon for good): its place in the window goes to tile 16.
	SlotSim sim(16, true);
	sim.provider.none.insert(2);
	for (int f = 0; f < 10; ++f) sim.Frame(Ids(0, 21));
	CHECK(!sim.Has(2) && sim.feeder.Missing(2));
	for (int i = 0; i < 17; ++i) CHECK(sim.Has(i) == (i != 2));
	const int uploads = sim.uploads;
	for (int f = 0; f < 50; ++f) sim.Frame(Ids(0, 21));
	CHECK(sim.uploads == uploads && sim.stolenOnScreen == 0);

	std::vector<int64_t> w;
	mvbrowser::ThumbnailWindow({5, 6, 5, 7}, nullptr, 2, w);
	CHECK((w == std::vector<int64_t>{5, 6}));
	mvbrowser::ThumbnailWindow({5, 6}, nullptr, 0, w);
	CHECK(w.empty());
}

static void TestSlotCount()
{
	CHECK(mvbrowser::MaxVisibleTiles(7, 1472.0f, 392.0f) == 35);  // 3.76 rows -> 4, + the cut one
	CHECK(mvbrowser::MaxVisibleTiles(7, 1176.0f, 392.0f) == 28);  // exactly 3 rows -> 3 + 1
	CHECK(mvbrowser::MaxVisibleTiles(0, 100.0f, 10.0f) == 0);
	// A 2560 x 1600 tablet at 2 px/dp: 7 columns of 336 px landscape (35 tiles), 4 of
	// 366 px portrait (28): 35 slots either way up.
	const mvbrowser::TouchGrid g = mvbrowser::TouchGridLayout(2560.0f, 2.0f);
	CHECK(g.columns == 7 && g.tile == 336.0f && g.gutter == 24.0f && g.margin == 32.0f && g.barH == 128.0f);
	CHECK(mvbrowser::TouchMaxVisibleTiles(2560.0f, 1600.0f, 2.0f, 32.0f) == 35);
	CHECK(mvbrowser::TouchMaxVisibleTiles(1600.0f, 2560.0f, 2.0f, 32.0f) == 28);
	CHECK(mvbrowser::TouchThumbnailSlots(2560.0f, 1600.0f, 2.0f, 32.0f, 16, 48) == 35);
	CHECK(mvbrowser::TouchThumbnailSlots(1600.0f, 2560.0f, 2.0f, 32.0f, 16, 48) == 35);
	// The bounds: a small phone window gets the floor, a huge one the cap.
	CHECK(mvbrowser::TouchThumbnailSlots(400.0f, 300.0f, 1.0f, 16.0f, 16, 48) == 16);
	CHECK(mvbrowser::TouchThumbnailSlots(7680.0f, 4320.0f, 1.0f, 16.0f, 16, 48) == 48);
}

int main()
{
	const fs::path dir = fs::temp_directory_path() / ("mv_thumbnail_tests_" + std::to_string(std::rand()));
	fs::remove_all(dir);
	fs::create_directories(dir);
	TestKey();
	TestKeyForFile(dir);
	TestPrune(dir);
	TestSanitize();
	TestEviction();
	TestWriter(dir);
	TestGrade();
	TestCrop();
	TestCompose();
	TestWriteLater(dir);
	TestViews();
	TestBackfillPick(dir);
	TestSlotsNoThrash();
	TestSlotsScroll();
	TestSlotsMissing();
	TestSlotCount();
	fs::remove_all(dir);
	if (g_failures != 0) {
		std::printf("thumbnail_tests: %d FAILED\n", g_failures);
		return 1;
	}
	std::printf("thumbnail_tests: all passed\n");
	return 0;
}
