// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "thumbnail_backfill.h"

#include <algorithm>

#include "browser_hud.h"  // input_within
#include "model_load_queue.h"
#include "model_renderer.h"
#include "model_thumbnail.h"
#include "thumbnail_cache.h"

#include "Log.h"

#include <cstdio>
#include <filesystem>
#include <system_error>

namespace mvbrowser {

namespace {

constexpr uint64_t kUploadBytesPerFrame = 4ull << 20;  // small: the Library scrolls while this runs
constexpr int kCooldownFrames = 3;                      // between two models
constexpr size_t kMaxCandidates = 64;                   // looked at per Tick
constexpr int kWriterBusyFrames = 30;                   // the writer's queue was full: wait this long
constexpr size_t kMaxMarkers = 500;                     // markers kept (oldest removed), as the pictures
constexpr double kHoldAfterInputS = 0.75;               // no step that costs a frame while the user scrolls
constexpr double kKeepTargetsS = 10.0;                  // its render targets outlive a short trip out of the Library

bool
WriteMarker(const std::string &file)
{
	std::error_code ec;  // a fresh install has no thumbnail folder yet
	std::filesystem::create_directories(std::filesystem::path(file).parent_path(), ec);
	FILE *f = std::fopen(file.c_str(), "wb");
	if (f == nullptr) return false;
	return std::fclose(f) == 0;
}

void
RemoveMarker(const std::string &file)
{
	std::error_code ec;
	std::filesystem::remove(std::filesystem::path(file), ec);
}

bool
InputWithin(double seconds)
{
	return input_within(seconds);
}

} // namespace

ThumbnailBackfill::ThumbnailBackfill() = default;
ThumbnailBackfill::~ThumbnailBackfill() = default;

void
ThumbnailBackfill::Init(ThumbnailOnOpen &thumbs, const BackfillLimits &limits, Source source, Release release)
{
	thumbs_ = &thumbs;
	dir_ = thumbs.Dir();
	limits_ = limits;
	source_ = std::move(source);
	release_ = std::move(release);
	enabled_ = thumbs.Enabled() && !dir_.empty();
	if (enabled_) TrimMarkers();
	LOG_INFO("thumbnail: in the Library %s (files up to %lld MB, textures up to %llu MB)",
	         enabled_ ? "on" : "off", (long long)(limits_.maxFileBytes >> 20),
	         (unsigned long long)(limits_.maxTextureBytes >> 20));
}

void
ThumbnailBackfill::Tick(ModelRenderer &main, modelviewer::ModelLoadQueue &loads, bool libraryShown,
                        const Candidates &listCandidates, bool paused)
{
	if (!enabled_) return;
	const auto now = std::chrono::steady_clock::now();
	if (!libraryShown) {
		if (state_ != State::Idle && state_ != State::Cooldown) Abandon(loads, "the Library closed");
		state_ = State::Idle;
		deferred_.clear();  // tried again the next time the Library opens
		// Its renderer (no model in it now) stays: making it again (pipelines, the
		// environment's lighting) holds a frame for a long time, so reopening the Library
		// would stall each time. Its render targets, nearly all of its memory, go after a
		// moment, and are made again (cheap) when the next picture is wanted.
		if (!closedSince_) closedSince_ = now;
		if (renderer_ && renderer_->hasTargets() &&
		    std::chrono::duration<double>(now - *closedSince_).count() >= kKeepTargetsS) {
			renderer_->releaseTargets();
			LOG_INFO("thumbnail: Library closed; its renderer's targets released");
		}
		return;
	}
	closedSince_.reset();
	if (paused || loads.Busy()) {
		if (state_ != State::Idle && state_ != State::Cooldown) {
			Abandon(loads, loads.Busy() ? "a model is opening" : "paused");
		}
		return;
	}

	// The user is scrolling or pointing in the Library: nothing that costs a frame now (the
	// worker's parse goes on).
	if (InputWithin(kHoldAfterInputS) && state_ != State::Cooldown) return;

	switch (state_) {
	case State::Cooldown:
		if (--cooldownFrames_ <= 0) state_ = State::Idle;
		return;

	case State::Idle: {
		std::vector<ModelEntry> candidates;
		if (listCandidates) listCandidates(candidates, kMaxCandidates);
		for (const ModelEntry &e : candidates) {
			BackfillCandidate c;
			c.key = e.thumbKey;
			c.bytes = e.bytes;
			const BackfillSkip why = ClassifyBackfill(c, dir_, limits_, skipped_);
			if (why == BackfillSkip::TooLarge) {
				LOG_INFO("thumbnail: %s is %lld MB, over the limit (or of unknown size); keeps the plain icon",
				         e.uri.c_str(), (long long)(e.bytes >> 20));
				skipped_.push_back(c.key);
				continue;
			}
			if (why != BackfillSkip::None) continue;
			if (std::find(deferred_.begin(), deferred_.end(), c.key) != deferred_.end()) continue;

			// Made once, the first time a picture is wanted, in a frame of its own; its
			// targets likewise after the Library was closed a while.
			if (!renderer_ || renderer_->environmentPath() != main.environmentPath()) {
				if (!EnsureRenderer(main)) enabled_ = false;
				return;
			}
			if (!renderer_->hasTargets()) {
				const auto t0 = std::chrono::steady_clock::now();
				const uint32_t side = 2 * thumbs_->Shot().viewPx;
				if (!renderer_->restoreTargets(side, side, side / 2, side / 2)) {
					LOG_WARN("thumbnail: no render targets for the Library's pictures");
					renderer_.reset();
					enabled_ = false;
					return;
				}
				LOG_INFO("thumbnail: the Library's renderer has its targets again (%.0f ms)",
				         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
				return;
			}
			const std::string marker = ThumbnailMarkerFile(dir_, c.key);
			if (!WriteMarker(marker)) {
				LOG_WARN("thumbnail: cannot write %s; not making pictures in the Library", marker.c_str());
				enabled_ = false;
				return;
			}
			auto staged = std::make_shared<Staged>();
			Source source = source_;
			auto stage = [source, staged](std::string &path, const std::atomic<bool> &cancel) {
				bool tr = false;
				const bool ok = !source || source(path, cancel, tr);
				std::lock_guard<std::mutex> lock(staged->m);
				staged->transient = !ok && tr;
				staged->path = path;
				return ok;
			};
			if (!loads.PrepareBackground(e.uri, main.prepareConfig(), limits_.maxTextureBytes, stage)) {
				RemoveMarker(marker);
				return;  // the worker is busy; next frame
			}
			key_ = c.key;
			uri_ = e.uri;
			staged_ = staged;
			started_ = std::chrono::steady_clock::now();
			state_ = State::Preparing;
			LOG_INFO("thumbnail: making %s's picture in the background", e.uri.c_str());
			return;
		}
		return;
	}

	case State::Preparing: {
		std::unique_ptr<ModelPrepared> prepared;
		const int r = loads.TakeBackground(prepared);
		if (r == 0) return;
		if (r < 0) {
			bool transient = false;
			if (staged_) {
				std::lock_guard<std::mutex> lock(staged_->m);
				transient = staged_->transient;
			}
			if (transient) {
				// Not the file's fault (no room for its copy, say): no marker, and not again
				// while the Library stays open.
				LOG_INFO("thumbnail: %s not read for now; tried again later", uri_.c_str());
				deferred_.push_back(key_);
				Finish(false, true);
			} else {
				Finish(false, false);
			}
			return;
		}
		if (!EnsureRenderer(main)) {
			Finish(false, true);
			enabled_ = false;
			return;
		}
		MatchLook(main);
		if (!renderer_->beginAdopt(std::move(prepared))) {
			Finish(false, false);
			return;
		}
		state_ = State::Uploading;
		return;  // the upload starts next frame
	}

	case State::Uploading: {
		const int r = renderer_->adoptStep(kUploadBytesPerFrame);
		if (r == 0) return;
		if (r < 0) {
			Finish(false, false);
			return;
		}
		state_ = State::Capture;
		captureWait_ = 1;  // a frame clear of the upload's last step
		return;
	}

	case State::Capture: {
		if (captureWait_ > 0) {
			--captureWait_;
			return;
		}
		const auto t0 = std::chrono::steady_clock::now();
		bool rendered = false, ok = false;
		if (thumbs_ != nullptr && thumbs_->Writer() != nullptr) {
			auto cap = std::make_shared<ThumbnailCapture>();
			const ThumbnailShot shot = thumbs_->Shot();
			rendered = RenderThumbnailPair(*renderer_, shot, *cap);
			if (rendered) {
				ok = thumbs_->Writer()->WriteLater(key_, [cap, shot](std::vector<uint8_t> &rgba, uint32_t &w, uint32_t &h) {
					return ComposeThumbnailPair(*cap, shot, rgba, w, h);
				});
			}
		}
		const auto t1 = std::chrono::steady_clock::now();
		if (rendered && !ok) {
			// The writer's queue is full (or it refuses the key in this run): not the file's
			// fault. No marker; tried again the next time the Library opens.
			LOG_INFO("thumbnail: %s rendered, but the writer is busy; tried again later", uri_.c_str());
			deferred_.push_back(key_);
			Finish(false, true);
			cooldownFrames_ = kWriterBusyFrames;
			return;
		}
		LOG_INFO("thumbnail: %s %s after %.2f s (captured in %.0f ms)", ok ? "captured" : "nothing captured for",
		         uri_.c_str(), std::chrono::duration<double>(t1 - started_).count(),
		         std::chrono::duration<double, std::milli>(t1 - t0).count());
		Finish(ok, false);
		return;
	}
	}
}

void
ThumbnailBackfill::Stop(modelviewer::ModelLoadQueue &loads)
{
	if (state_ != State::Idle && state_ != State::Cooldown) Abandon(loads, "stopping");
	renderer_.reset();
	state_ = State::Idle;
}

void
ThumbnailBackfill::Abandon(modelviewer::ModelLoadQueue &loads, const char *why)
{
	loads.CancelBackground();
	LOG_INFO("thumbnail: %s stopped (%s); tried again later", uri_.c_str(), why);
	Finish(false, /*transient=*/true);
}

void
ThumbnailBackfill::Finish(bool captured, bool transient)
{
	if (renderer_) renderer_->unloadModel();  // only one extra model, and only while it is made
	const std::string marker = ThumbnailMarkerFile(dir_, key_);
	if (captured || transient) {
		RemoveMarker(marker);
	} else {
		LOG_INFO("thumbnail: %s could not be read; keeps the plain icon until it changes", uri_.c_str());
	}
	if (!transient) skipped_.push_back(key_);  // captured: its PNG is still being written
	if (staged_) {
		std::string path;
		{
			std::lock_guard<std::mutex> lock(staged_->m);
			path = staged_->path;
		}
		if (release_ && !path.empty()) release_(path);
	}
	staged_.reset();
	key_.clear();
	uri_.clear();
	state_ = State::Cooldown;
	cooldownFrames_ = kCooldownFrames;
}

void
ThumbnailBackfill::TrimMarkers()
{
	// A marker stays as long as its file does not change, so they would only add up: keep
	// the newest kMaxMarkers, as the cache keeps its newest pictures.
	namespace fs = std::filesystem;
	std::vector<std::pair<fs::file_time_type, fs::path>> markers;
	std::error_code ec;
	for (fs::directory_iterator it(fs::path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code fec;
		if (!it->is_regular_file(fec) || it->path().extension() != ".trying") continue;
		const auto t = fs::last_write_time(it->path(), fec);
		markers.emplace_back(fec ? fs::file_time_type::min() : t, it->path());
	}
	if (markers.size() <= kMaxMarkers) return;
	std::sort(markers.begin(), markers.end());
	for (size_t i = 0; i + kMaxMarkers < markers.size(); ++i) {
		std::error_code rec;
		fs::remove(markers[i].second, rec);
	}
}

bool
ThumbnailBackfill::EnsureRenderer(ModelRenderer &main)
{
	if (renderer_ && renderer_->environmentPath() != main.environmentPath()) {
		renderer_.reset();  // the viewer's environment changed since it was made
	}
	if (renderer_) return true;
	if (thumbs_ == nullptr) return false;
	const auto t0 = std::chrono::steady_clock::now();
	auto r = std::make_unique<ModelRenderer>();
	r->setDefaultMsaa(main.defaultMsaa());
	// Its pipelines come through the viewer's pipeline cache and its image-based lighting is
	// copied from the viewer's renderer: compiled and baked again, they held the render
	// thread for seconds on a tablet. `main` is the leg's global renderer, which outlives it.
	r->setShareSource(&main);
	// Its mode from the start (before init: no bake of its own), so the first bake is the
	// viewer's environment and copies; MatchLook keeps it in step after.
	if (main.lightingMode() != ModelRenderer::LightingMode::Scene) r->setLightingMode(main.lightingMode());
	const uint32_t side = 2 * thumbs_->Shot().viewPx;  // RenderThumbnailPair's image: no target remake
	if (!r->init(main.vkInstance(), main.physicalDevice(), main.device(), main.queue(), main.queueFamily(), side,
	             side)) {
		LOG_WARN("thumbnail: no renderer for the Library's pictures");
		return false;
	}
	r->setBackdropEase(false);  // the capture comes right after the swap: no ease to wait for
	if (!main.environmentPath().empty()) r->setEnvironment(main.environmentPath().c_str());
	renderer_ = std::move(r);
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	LOG_INFO("thumbnail: the Library's renderer is ready (%.0f ms)", ms);
	return true;
}

void
ThumbnailBackfill::MatchLook(ModelRenderer &main)
{
	const ModelRenderer::LightingMode mode = main.lightingMode();
	if (mode != ModelRenderer::LightingMode::Scene && mode != renderer_->lightingMode()) {
		renderer_->setLightingMode(mode);
	}
	renderer_->setExposureEV(main.exposureEV());
	renderer_->setToneCurve(main.toneCurve());
	renderer_->setBackdropMode(main.backdropMode());
}

} // namespace mvbrowser
