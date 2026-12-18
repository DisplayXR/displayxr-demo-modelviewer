// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Library's thumbnails without opening (every leg).
//
// While the Library shows a source, ThumbnailBackfill makes the missing pictures of the
// user's models in it, one at a time: the tiles on screen first, then the rest of the
// source in order. Each goes through the same loader (ModelLoadQueue::PrepareBackground,
// the worker the viewer's own loads use) and the same offscreen capture as the picture a
// model gets on its first open (model_thumbnail.h), into a renderer of its own, so it is
// the same picture under the same key (thumbnail_cache.h). The model is freed right after.
//
// It never gets in the way:
//   - nothing while the viewer is loading a model, or shows one (the Library is closed);
//     opening something, or leaving the Library, stops it at once (the job is cancelled
//     and its model freed; the renderer, empty then, goes once the Library has been closed
//     for a few seconds);
//   - while the user scrolls, points or types in the Library, nothing that costs a frame
//     runs (the parse goes on on the worker);
//   - the upload is spread over frames (a few MB each), and no two steps that cost a frame
//     (the upload's last step, the capture) run in consecutive frames;
//   - a file over the size limit (150 MB desktop, 60 MB Android), or whose textures
//     would take more than the decoded-texture limit, keeps the plain icon;
//   - before a model is tried a marker (<thumbs>/<key>.trying) is written, and removed
//     once its picture is captured: a model that failed, or that the app died on, keeps
//     its marker and is not tried again until the file changes (a new key).
// Off with the thumbnails on first open (DXR_MODELVIEWER_THUMBS=0, Android's
// debug.dxr.mv.thumbs 0) and in deterministic / capture runs.
//
// The first-open picture is taken with the viewer's lighting at that moment; this one with
// the viewer's lighting mode, exposure and tone curve when it starts (Scene lighting,
// which belongs to the model on screen, reads as the default). Both default to the same.
//
// Render thread only, except where noted.
#pragma once

#include "model_provider.h"  // ModelEntry
#include "thumbnail_backfill_pick.h"
#include "thumbnail_shot.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct ModelRenderer;
struct ModelPrepared;

namespace modelviewer {
class ModelLoadQueue;
}

namespace mvbrowser {

class ThumbnailOnOpen;

// ── The backfill ────────────────────────────────────────────────────────────

class ThumbnailBackfill {
public:
	// On the loader's worker, before the parse (Android: a document that is not a file is
	// copied to a temporary place first). `path` in: the entry's uri; out: the file to read.
	// `transient` true on a false return: not the file's fault (no room for a copy, the
	// battery went low), so it is not marked, and is tried again the next time the Library
	// opens. False: the model is not read.
	using Source = std::function<bool(std::string &path, const std::atomic<bool> &cancel, bool &transient)>;
	// After the try, on the render thread: the temporary copy can go.
	using Release = std::function<void(const std::string &path)>;

	ThumbnailBackfill();
	~ThumbnailBackfill();

	// `thumbs`: the first-open thumbnails, whose folder, writer and shot this shares; off
	// when they are. Call after thumbs.Init().
	void Init(ThumbnailOnOpen &thumbs, const BackfillLimits &limits, Source source = Source(),
	          Release release = Release());
	bool Enabled() const { return enabled_; }

	// The source on show's models that could get a picture, the visible ones first, at most
	// `max` (browser_hud.h's thumbnail_candidates). Asked only when a new one can start.
	using Candidates = std::function<void(std::vector<ModelEntry> &out, size_t max)>;
	// Once a frame, between frames (outside the main renderer's beginFrame/endFrame).
	// `libraryShown`: the Library is on screen; `paused`: hold off for now (Android: the
	// battery is low). `main` is the viewer's renderer: the device and the look come from
	// it. `loads` is the viewer's load queue.
	void Tick(ModelRenderer &main, modelviewer::ModelLoadQueue &loads, bool libraryShown,
	          const Candidates &candidates, bool paused = false);
	// Stop now and release everything (the device is going away, or the app quits).
	void Stop(modelviewer::ModelLoadQueue &loads);

private:
	enum class State { Idle, Preparing, Uploading, Capture, Cooldown };
	void Abandon(modelviewer::ModelLoadQueue &loads, const char *why);
	void Finish(bool captured, bool transient);
	void TrimMarkers();
	bool EnsureRenderer(ModelRenderer &main);
	void MatchLook(ModelRenderer &main);

	bool enabled_ = false;
	std::string dir_;
	ThumbnailOnOpen *thumbs_ = nullptr;
	BackfillLimits limits_;
	Source source_;
	Release release_;
	// Its own: made the first time a picture is wanted and kept until Stop() (or the
	// viewer's environment changes); its render targets go while the Library is closed.
	std::unique_ptr<ModelRenderer> renderer_;
	State state_ = State::Idle;
	std::string key_, uri_;
	// What the worker's Source did for the job in hand: the file it read, and whether a
	// refusal was transient. Written on the worker, read here; a cancelled job's worker may
	// still be writing it, hence the lock.
	struct Staged {
		std::mutex m;
		std::string path;
		bool transient = false;
	};
	std::shared_ptr<Staged> staged_;
	std::vector<std::string> skipped_;  // keys passed over in this run
	std::vector<std::string> deferred_;  // keys whose Source said "not now"; cleared as the Library closes
	int cooldownFrames_ = 0;
	int captureWait_ = 0;  // frames left between the upload's last step and the capture
	std::chrono::steady_clock::time_point started_;
	std::optional<std::chrono::steady_clock::time_point> closedSince_;  // the Library is not shown since
};

} // namespace mvbrowser
