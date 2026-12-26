// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Models load in the background, on every leg.
 *
 * A model used to be read, parsed and decoded on the thread that renders: a
 * large file froze the window for as long as it took (and on Android, Home
 * during it ended in "app not responding", since the activity waits for that
 * thread). ModelLoadQueue splits a load in two (model_renderer.h):
 *
 *   1. on its own worker thread: an optional staging step (Android copies an APK
 *      asset out first), then ModelRenderer::prepareModel(): read, parse,
 *      decode the textures and every CPU derivation, into a ModelPrepared;
 *   2. on the render thread, in Pump(): the upload into new GPU objects, at
 *      most a budget of bytes a frame, then the swap.
 *
 * The old model stays loaded until the new one is swapped in, but it is not drawn: from
 * Load() on, the HUD shows a wait animation in its place (load_wait.h, UpdateWait()).
 * Where the HUD cannot draw one, the old model stays on screen instead.
 * A newer Load() replaces an older one: the older is cancelled where its parser
 * lets it stop, its result is dropped, and its `done` never runs. A failure
 * shows the old model again and runs `done` with ok = false, where the leg shows its
 * usual message. Everything that depends on "loaded" (framing, the title,
 * Recent, the thumbnail, animation tools) goes in `done`, which runs on the
 * render thread right after the swap, in the order it always ran.
 *
 * Shutdown() does not wait for a long parse: the worker owns nothing but its
 * own job, so it is left to finish by itself (desktop legs then end the process
 * without running static destructors under it; see QuitWithoutWaiting()).
 *
 * The same worker also prepares, at a lower priority, the models the Library
 * makes thumbnails of without opening them: a user's
 * Load() cancels such a job at once.
 *
 * Threads: everything is render-thread only, except where noted.
 */
#pragma once

#include "load_wait.h"
#include "model_renderer.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace modelviewer {

struct ModelLoadOutcome {
    bool ok = false;
    std::string requested;  // the path or name Load() was given
    std::string path;       // the file that was read (after a staging step)
};

class ModelLoadQueue {
public:
    // On the worker, before the parse: may replace `path` (e.g. with a copy it made)
    // and should give up when `cancel` becomes true. False: the load fails.
    using Stage = std::function<bool(std::string &path, const std::atomic<bool> &cancel)>;
    using Done = std::function<void(const ModelLoadOutcome &outcome)>;

    ModelLoadQueue();
    ~ModelLoadQueue();  // Shutdown(0)
    ModelLoadQueue(const ModelLoadQueue &) = delete;
    ModelLoadQueue &operator=(const ModelLoadQueue &) = delete;

    // Bytes uploaded per Pump() (a large texture goes up in bands of rows). Default 48 MB.
    void SetUploadBudget(uint64_t bytes) { uploadBudget_ = bytes ? bytes : 1; }

    // Load `path` into `renderer`, in the background. Replaces any earlier request
    // that is not on screen yet. An .hdr is an environment, not a model: it is set
    // in the next Pump(), on the render thread, as ModelRenderer::loadModel does.
    void Load(ModelRenderer &renderer, const std::string &path, Done done, Stage stage = Stage());
    // Load now, on this thread, waiting for it (the MCP tool, deterministic capture
    // runs). Drops any background request first. Returns ModelRenderer::loadModel's
    // result; nothing else runs.
    bool LoadNow(ModelRenderer &renderer, const std::string &path);
    // Once a frame on the render thread, outside the renderer's beginFrame/endFrame:
    // adopts a finished model over a few frames and runs its `done`.
    void Pump(ModelRenderer &renderer);
    // Drop every user request (no `done` runs), e.g. before the device goes. The model on
    // screen before it is drawn again.
    void Cancel(ModelRenderer &renderer);

    // A user load is in flight (on the worker or uploading).
    bool Busy() const { return active_ != nullptr; }
    // Once a frame on the render thread, before the HUD and the views are drawn: the wait
    // animation's opacity now (mvbrowser::ViewerState::loading), 0 = none. `canShow`: the
    // HUD can draw it this frame; false (see-through, no HUD) keeps the old model on
    // screen. Only a user's model hides the one on screen: an .hdr, LoadNow() and the
    // Library's background jobs never do.
    float UpdateWait(ModelRenderer &renderer, bool canShow);

    // ── The Library's thumbnails without opening ──────
    // Prepare `path` for another renderer on the worker, when no user load wants
    // it. One at a time: false while one is queued or running, or a user load is
    // busy. `maxTextureBytes` caps its decoded textures (0 = none).
    bool PrepareBackground(const std::string &path, const ModelRenderer::PrepareConfig &config,
                           uint64_t maxTextureBytes, Stage stage = Stage());
    // The background job's result, once: 1 = `out` holds it, -1 = it failed or was
    // cancelled, 0 = none finished (still running, or none asked for).
    int TakeBackground(std::unique_ptr<ModelPrepared> &out);
    bool BackgroundBusy() const;
    // Cancel the background job (the Library closed, the user opened something).
    void CancelBackground();

    // Stop the worker. Waits up to `waitMs` for it to notice; true when it ended.
    // False: a parse is still running and was left to end by itself. A later Load()
    // starts a new worker (Android's activity can come back in the same process).
    bool Shutdown(int waitMs);

private:
    struct Job;
    struct Shared;
    void EnsureWorker();  // the worker starts with the first job
    void Submit(const std::shared_ptr<Job> &job);
    void Drop(ModelRenderer &renderer);     // Cancel(), but the wait goes on
    void EndWait(ModelRenderer &renderer);  // the model on screen is drawn again
    std::shared_ptr<Shared> shared_;
    std::shared_ptr<Job> active_;      // the user request in flight (render thread's view)
    bool adopting_ = false;            // active_'s model is uploading into the renderer
    std::shared_ptr<Job> background_;  // the background request in flight
    LoadWait wait_;
    uint64_t uploadBudget_ = 48ull << 20;
    std::chrono::steady_clock::time_point activeSince_;
};

// End the process now, without static destructors (stdout and stderr flushed):
// for a desktop leg whose loader Shutdown() returned false, so a parse still on
// the worker cannot run into a library's statics as they are destroyed.
[[noreturn]] void QuitWithoutWaiting(int code);

}  // namespace modelviewer
