// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "model_load_queue.h"

#include "model_loader.h"
#include "mv_log.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>

namespace modelviewer {

struct ModelLoadQueue::Job {
    bool background = false;
    bool env = false;  // an .hdr: set on the render thread, nothing to prepare
    std::string requested;
    Stage stage;
    Done done;
    ModelRenderer::PrepareConfig config;
    uint64_t maxTextureBytes = 0;
    std::atomic<bool> cancel{false};
    // Written by the worker under Shared::mutex.
    bool finished = false;
    bool ok = false;
    std::string path;
    std::unique_ptr<ModelPrepared> prepared;
};

struct ModelLoadQueue::Shared {
    std::mutex mutex;
    std::condition_variable wake;     // a job was queued, or stop
    std::condition_variable changed;  // a job finished, or the worker ended
    std::shared_ptr<Job> user;        // queued, not started (the newest user request)
    std::shared_ptr<Job> background;  // queued, not started
    bool stop = false;
    bool exited = false;
    std::thread thread;

    void Run()
    {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [&] { return stop || user || background; });
                if (stop) break;
                job = user ? std::move(user) : std::move(background);
                user.reset();  // a queued background job stays queued
            }
            std::string path = job->requested;
            bool ok = false;
            std::unique_ptr<ModelPrepared> prepared;
            if (!job->cancel.load()) {
                ok = !job->stage || job->stage(path, job->cancel);
                if (ok && !job->cancel.load()) {
                    ModelLoadControl control;
                    control.cancel = &job->cancel;
                    control.maxDecodedBytes = job->maxTextureBytes;
                    prepared = ModelRenderer::prepareModel(path.c_str(), job->config, &control);
                    ok = prepared != nullptr;
                }
            }
            if (job->cancel.load()) {
                ok = false;
                prepared.reset();  // a dropped result is freed here, not on the render thread
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                job->path = path;
                job->ok = ok;
                job->prepared = std::move(prepared);
                job->finished = true;
            }
            changed.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            exited = true;
        }
        changed.notify_all();
    }
};

namespace {

bool IsEnvironment(const std::string &path)
{
    std::string ext = std::filesystem::path(path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return ext == ".hdr";
}

double NowSeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

ModelLoadQueue::ModelLoadQueue() = default;

void ModelLoadQueue::EnsureWorker()
{
    if (shared_) return;
    shared_ = std::make_shared<Shared>();
    std::shared_ptr<Shared> s = shared_;
    s->thread = std::thread([s] { s->Run(); });
}

ModelLoadQueue::~ModelLoadQueue() { Shutdown(0); }

void ModelLoadQueue::Submit(const std::shared_ptr<Job> &job)
{
    if (!shared_) return;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (job->background) {
            shared_->background = job;
        } else {
            if (shared_->user) shared_->user->cancel.store(true);
            shared_->user = job;
        }
    }
    shared_->wake.notify_one();
}

void ModelLoadQueue::Load(ModelRenderer &renderer, const std::string &path, Done done, Stage stage)
{
    Drop(renderer);
    CancelBackground();  // the user comes first
    auto job = std::make_shared<Job>();
    job->requested = path;
    job->stage = std::move(stage);
    job->done = std::move(done);
    job->env = IsEnvironment(path);
    job->config = renderer.prepareConfig();
    active_ = job;
    activeSince_ = std::chrono::steady_clock::now();
    if (job->env) {
        EndWait(renderer);     // an environment lights the model on screen; nothing to hide
        job->finished = true;  // the render thread sets it in Pump
        job->path = path;
        return;
    }
    wait_.begin(NowSeconds());
    renderer.setModelHidden(wait_.hidesModel());
    MV_LOG("ModelLoadQueue: loading %s in the background\n", path.c_str());
    EnsureWorker();
    Submit(job);
}

bool ModelLoadQueue::LoadNow(ModelRenderer &renderer, const std::string &path)
{
    Cancel(renderer);
    CancelBackground();
    return renderer.loadModel(path.c_str());
}

void ModelLoadQueue::Cancel(ModelRenderer &renderer)
{
    Drop(renderer);
    EndWait(renderer);
}

void ModelLoadQueue::EndWait(ModelRenderer &renderer)
{
    wait_.end();
    renderer.setModelHidden(false);
}

void ModelLoadQueue::Drop(ModelRenderer &renderer)
{
    if (!active_) return;
    active_->cancel.store(true);
    if (adopting_) renderer.abortAdopt();
    adopting_ = false;
    if (shared_) {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (shared_->user == active_) shared_->user.reset();
    }
    active_.reset();
}

void ModelLoadQueue::Pump(ModelRenderer &renderer)
{
    if (!active_) return;
    std::shared_ptr<Job> job = active_;
    auto finish = [&](bool ok) {
        adopting_ = false;
        active_.reset();
        EndWait(renderer);  // before `done`: the new model, or the old one again
        ModelLoadOutcome out;
        out.ok = ok;
        out.requested = job->requested;
        out.path = job->path;
        const double s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - activeSince_).count();
        MV_LOG("ModelLoadQueue: %s %s after %.2f s\n", ok ? "on screen:" : "FAILED:", job->requested.c_str(), s);
        if (job->done) job->done(out);
    };
    if (job->env) {
        finish(renderer.loadModel(job->path.c_str()));  // ModelRenderer routes an .hdr to setEnvironment
        return;
    }
    if (!adopting_) {
        if (!shared_) return;
        std::unique_ptr<ModelPrepared> prepared;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            if (!job->finished) return;
            ok = job->ok;
            prepared = std::move(job->prepared);
        }
        if (!ok || !renderer.beginAdopt(std::move(prepared))) {
            finish(false);
            return;
        }
        adopting_ = true;
    }
    const int r = renderer.adoptStep(uploadBudget_);
    if (r == 0) return;
    finish(r == 1);
}

float ModelLoadQueue::UpdateWait(ModelRenderer &renderer, bool canShow)
{
    wait_.setCanShow(canShow);
    renderer.setModelHidden(wait_.hidesModel());
    return wait_.alpha(NowSeconds());
}

bool ModelLoadQueue::PrepareBackground(const std::string &path, const ModelRenderer::PrepareConfig &config,
                                       uint64_t maxTextureBytes, Stage stage)
{
    if (active_ || background_) return false;
    EnsureWorker();
    auto job = std::make_shared<Job>();
    job->background = true;
    job->requested = path;
    job->stage = std::move(stage);
    job->config = config;
    job->maxTextureBytes = maxTextureBytes;
    background_ = job;
    Submit(job);
    return true;
}

int ModelLoadQueue::TakeBackground(std::unique_ptr<ModelPrepared> &out)
{
    if (!background_ || !shared_) return 0;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (!background_->finished) return 0;
        ok = background_->ok && background_->prepared != nullptr;
        out = std::move(background_->prepared);
    }
    background_.reset();
    return ok ? 1 : -1;
}

bool ModelLoadQueue::BackgroundBusy() const { return background_ != nullptr; }

void ModelLoadQueue::CancelBackground()
{
    if (!background_) return;
    background_->cancel.store(true);
    if (shared_) {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (shared_->background == background_) shared_->background.reset();
    }
    background_.reset();
}

bool ModelLoadQueue::Shutdown(int waitMs)
{
    wait_.end();  // no renderer here: its cleanup(), or the next UpdateWait(), shows the model
    if (!shared_) {
        active_.reset();
        background_.reset();
        adopting_ = false;
        return true;
    }
    std::shared_ptr<Shared> s = std::move(shared_);
    if (active_) active_->cancel.store(true);
    if (background_) background_->cancel.store(true);
    active_.reset();
    background_.reset();
    adopting_ = false;
    bool ended = false;
    {
        std::unique_lock<std::mutex> lock(s->mutex);
        s->stop = true;
        if (s->user) s->user->cancel.store(true);
        if (s->background) s->background->cancel.store(true);
        s->user.reset();
        s->background.reset();
        s->wake.notify_all();
        ended = s->changed.wait_for(lock, std::chrono::milliseconds(std::max(0, waitMs)), [&] { return s->exited; });
    }
    if (!s->thread.joinable()) return true;
    if (ended) {
        s->thread.join();
        return true;
    }
    // A parse that cannot stop yet: it holds its own reference to `s` and frees it.
    MV_LOG("ModelLoadQueue: a load is still being read; not waiting for it\n");
    s->thread.detach();
    return false;
}

void QuitWithoutWaiting(int code)
{
    std::fflush(nullptr);
    std::_Exit(code);
}

}  // namespace modelviewer
