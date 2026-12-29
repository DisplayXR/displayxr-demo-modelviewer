// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The 3D thumbnail of a user's model, made the first time it opens (every leg).
//
// After the model has loaded and settled, ThumbnailOnOpen renders ONE view pair of its
// OPENING view offscreen and hands it to the cache's writer (thumbnail_cache.h), which
// grades, encodes and saves it as <thumbs>/<key>_2x1.png on its own thread. The browser
// lists it like a sample's thumbnail: the left view on the 2D page, both in the 3D grid.
//
// What the picture is, so it matches the samples' committed thumbs/*_2x1.png
// (scripts/sample_thumbs/: the viewer's own two-view render, cropped square around the
// model, a mild grade):
//   - the opening pose: no turn (yaw 0, pitch 0), the robust centring every leg opens
//     with, animated models at clip 0, 0 s; never where the user has turned it since;
//   - a FIXED viewer: two eyes 60 mm apart, centred, 0.5 m from a 0.194 m tall square
//     canvas (the samples' sim_display rig, NOMINAL_Z_M=0.5), never the tracked eyes; so it
//     is the same picture whether the panel is in 2D or 3D, and whatever the window;
//   - the depth in about its true proportion to the width (thumbnail_shot.h), a third of it
//     in front of the screen plane, as the model opens;
//   - the opaque look with its backdrop wall, even when the app runs see-through; no hands,
//     no chrome;
//   - each view rendered at 768 px, cropped to one square box shared by both views (the
//     union of the two silhouettes x 1.12, so the display plane keeps zero disparity), and
//     resampled to 512 px; the writer adds the samples' grade.
//
// RenderThumbnailPair() needs only the renderer with a model loaded: it reads its framing
// from the renderer and puts the renderer's state back after. It does not care whether
// the model is the one on screen, so a later "thumbnail without opening" can load a model
// into a renderer of its own and call it the same way.
#pragma once

#include "thumbnail_cache.h"
#include "thumbnail_shot.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ModelRenderer;

namespace mvbrowser {

// Render the loaded model's views and read them back: `cap` (thumbnail_shot.h) as the GPU
// wrote it. ComposeThumbnailPair then makes the view pair, (2 x side) x side RGBA8, the left
// view in the left half, ungraded and opaque: that crop and resample is CPU work for the
// writer's thread, not this one. Render thread, OUTSIDE a beginFrame()/endFrame() bracket
// (it submits and waits). False: nothing to show, or the GPU work failed; the renderer is
// put back as it was either way.
bool RenderThumbnailPair(ModelRenderer &renderer, const ThumbnailShot &shot, ThumbnailCapture &cap);

// Whether thumbnails on open are on: off with DXR_MODELVIEWER_THUMBS=0 (Android: the
// debug.dxr.mv.thumbs property, read by the leg) and in deterministic / capture runs
// (DXR_MODELVIEWER_DETERMINISTIC=1).
bool ThumbnailsEnabledByEnv();

// One leg's "thumbnail on first open": call Opened() after a user's model loaded, Cancel()
// when a sample or nothing replaces it, and Tick() once a frame on the render thread,
// between frames. Thumbnails are skipped for a file that already has one.
class ThumbnailOnOpen {
public:
	// `dir`: the cache folder (DesktopPlaces::ThumbnailDir(), the app's files/thumbs on
	// Android). `enabled` false (or an empty dir): nothing is ever captured.
	void Init(const std::string &dir, bool enabled);
	bool Enabled() const { return writer_ != nullptr; }
	const std::string &Dir() const { return dir_; }
	// The writer and the rig, shared with the Library's thumbnails without opening
	// (thumbnail_backfill.h). Null writer: off.
	ThumbnailWriter *Writer() { return writer_.get(); }
	const ThumbnailShot &Shot() const { return shot_; }

	// A user's model opened from the local file `path`. `key`: its cache key
	// (ThumbnailKey); empty = ThumbnailKeyForFile(path), the desktop's. The file is checked
	// again before the capture: replaced meanwhile, it is skipped.
	void Opened(const std::string &path, const std::string &key = std::string());
	// A sample (or nothing) is shown now: the pending capture, if any, is dropped.
	void Cancel();
	// Render thread, between frames (outside the renderer's beginFrame/endFrame): once the
	// model has settled (a second and 30 frames after Opened), capture it and queue the PNG.
	void Tick(ModelRenderer &renderer);
	// A capture is still to come: the frame rate now says nothing about drawing the model.
	bool Pending() const { return pending_; }
	// True once after a picture landed (the browser lists again).
	bool TakeWritten();

private:
	std::string dir_;
	std::unique_ptr<ThumbnailWriter> writer_;
	ThumbnailShot shot_;
	bool pending_ = false;
	std::string path_, key_;
	int64_t size_ = -1, mtime_ = 0;  // the file as it was at Opened()
	int frames_ = 0;
	std::chrono::steady_clock::time_point openedAt_;
};

} // namespace mvbrowser
