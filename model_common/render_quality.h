// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  "Render quality": Auto, Full, Balanced or Performance, i.e. the scale
 *         the 3D views render at (ModelRenderer::setRenderScale).
 *
 * Full is the default: every pixel, and nothing is measured. Auto has to be chosen; it
 * stays that way until it is shown to help on a slower device.
 *
 * Auto takes the scale from displayxr-common's dxr::AutoRenderScale
 * (auto_render_scale.h has the rules), in its default mode: missed frames always lower
 * the scale, down to 0.5, also where fewer pixels do not help. Its experimental judging
 * (Config::judgeLowering) is off. The other three are fixed scales and never ask the
 * controller. The choice is remembered in <dir>/viewer.txt
 * (`render_quality=auto`), with the last scale that held (the controller's
 * stateToSave(): never a passing one, nor one from just after a load) and when that
 * was last known (`auto_scale=0.80`, `auto_saved=<unix seconds>`). The next launch
 * starts there unless it is too old (the controller's rule). When the controller finds
 * later that the state no longer holds, the file stays as it is; its time is just not renewed.
 *
 * The controller must not measure while something other than drawing the model
 * decides the frame rate: call hold() on every such frame (a load, the Library, a
 * thumbnail, a 2D/3D switch, a frame that was not drawn) and once after a resume.
 * A change of the display period and a long gap between frames hold by themselves.
 * Call loaded() once when a model is on screen after a load or after the Library:
 * the frames can be slow for a while then, which says little about the model.
 *
 * Knows neither Vulkan nor the renderer; the caller passes the clocks in, so
 * tests/render_quality_tests.cpp drives it. One thread: the one that renders.
 */
#pragma once

#include "auto_render_scale.h"  // displayxr-common

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace modelviewer {

enum class RenderQuality { Auto = 0, Full = 1, Balanced = 2, Performance = 3 };
constexpr int kRenderQualityCount = 4;

//! The settings-file and property spelling.
inline const char* RenderQualityName(RenderQuality q) {
    static const char* const kNames[kRenderQualityCount] = {"auto", "full", "balanced", "performance"};
    return kNames[(int)q];
}
//! What the menu shows.
inline const char* RenderQualityLabel(RenderQuality q) {
    static const char* const kLabels[kRenderQualityCount] = {"Auto", "Full", "Balanced", "Performance"};
    return kLabels[(int)q];
}
//! RenderQualityName(), any case. False (out untouched) on anything else.
inline bool ParseRenderQuality(const std::string& text, RenderQuality& out) {
    std::string t;
    for (char c : text) t += (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    for (int i = 0; i < kRenderQualityCount; ++i) {
        if (t != RenderQualityName((RenderQuality)i)) continue;
        out = (RenderQuality)i;
        return true;
    }
    return false;
}
//! The scale of a fixed choice (Auto has none of its own: 1).
inline float RenderQualityFixedScale(RenderQuality q) {
    return q == RenderQuality::Balanced ? 0.75f : q == RenderQuality::Performance ? 0.5f : 1.0f;
}

class RenderQualitySetting {
public:
    //! `dir`: where viewer.txt lives ("" = nothing is remembered). `forced`: a choice for
    //! this launch only ("" or not a choice = none). `unixS`: the wall clock, for the age
    //! of the remembered scale. Returns the line to log.
    std::string init(const std::string& dir, const std::string& forced, double nowS, int64_t unixS) {
        path_ = dir.empty() ? std::string() : dir + "/viewer.txt";
        const char* source = "default";
        std::string v;
        if (load("render_quality", v) && ParseRenderQuality(v, choice_)) source = "remembered";
        if (ParseRenderQuality(forced, choice_)) source = "forced for this launch";
        std::string scale, saved;
        if (load("auto_scale", scale) && load("auto_saved", saved)) {
            savedUnixS_ = std::strtoll(saved.c_str(), nullptr, 10);
            ctl_.restore(std::strtof(scale.c_str(), nullptr), false, (double)(unixS - savedUnixS_));
            savedScale_ = ctl_.scale();
        }
        ctl_.pause(nowS);
        noteChange(nowS);
        char b[128];
        std::snprintf(b, sizeof(b), "Render quality: %s (%s), scale=%.2f", RenderQualityLabel(choice_), source,
                      scaleNow());
        return b;
    }

    RenderQuality choice() const { return choice_; }
    const char* label() const { return RenderQualityLabel(choice_); }
    //! "70%" while Auto renders below full size, else empty.
    std::string detail() const {
        if (choice_ != RenderQuality::Auto || ctl_.scale() >= 1.0f) return std::string();
        char b[16];
        std::snprintf(b, sizeof(b), "%d%%", (int)std::lround(ctl_.scale() * 100.0f));
        return b;
    }
    //! What the views must render at now.
    float scaleNow() const {
        return choice_ == RenderQuality::Auto ? ctl_.scale() : RenderQualityFixedScale(choice_);
    }

    //! Auto: why the scale last changed, and when (the caller's clock). Until it has: Start
    //! or Restored at the launch, or Reset when Auto was chosen after that. A load is no
    //! change.
    dxr::AutoRenderScale::Reason changeReason() const { return changeReason_; }
    double changedS() const { return changedS_; }

    //! The next (+1) or previous (-1) choice. Remembered.
    void step(int dir, double nowS) {
        choice_ = (RenderQuality)(((int)choice_ + (dir < 0 ? kRenderQualityCount - 1 : 1)) % kRenderQualityCount);
        if (choice_ == RenderQuality::Auto) {  // what was measured before does not apply
            ctl_.reset();
            ctl_.pause(nowS);
            noteChange(nowS);
        }
        save({{"render_quality", RenderQualityName(choice_)}});
    }

    //! A model has just come on screen, by a load or as the Library closed: keep the scale,
    //! measure afresh, and remember nothing from the time right after it.
    void loaded(double nowS) {
        ctl_.loaded(nowS);
        ctl_.pause(nowS);
    }
    //! Do not measure until a second after the last call.
    void hold(double nowS) { ctl_.pause(nowS); }

    //! After each frame that drew the model. True when scaleNow() has to be applied. `line`
    //! is what to log: to what Auto changed the scale and why, or empty when it only
    //! reports the scale it starts from (init() and step() have logged that one).
    bool frame(double nowS, double periodMs, int64_t unixS, std::string& line) {
        line.clear();
        if (choice_ != RenderQuality::Auto) return false;
        if (lastS_ >= 0.0 && nowS - lastS_ > 2.0) ctl_.pause(nowS);  // no frames for a while
        lastS_ = nowS;
        if (periodMs > 0.0) {
            if (periodMs_ > 0.0 && std::fabs(periodMs - periodMs_) > 0.1 * periodMs_) ctl_.pause(nowS);
            periodMs_ = periodMs;
        }
        dxr::AutoRenderScale::Frame f;
        f.nowS = nowS;
        f.periodMs = periodMs;
        const float before = ctl_.scale();
        const bool apply = ctl_.frame(f);
        remember(nowS, unixS);
        if (!apply || ctl_.scale() == before) return apply;
        noteChange(nowS);
        const dxr::AutoRenderScale::Change& c = ctl_.lastChange();
        char b[160];
        std::snprintf(b, sizeof(b), "Auto render quality: scale=%.2f (was %.2f) reason=%s interval=%.1f ms period=%.1f ms",
                      c.scale, c.previous, dxr::AutoRenderScale::reasonName(c.reason), ctl_.intervalMs(), periodMs);
        line = b;
        return true;
    }

private:
    struct Entry {
        const char* key;
        std::string value;
    };

    void noteChange(double nowS) {
        changeReason_ = ctl_.lastChange().reason;
        changedS_ = nowS;
    }

    // Auto's scale, for the next launch: only one that held. Until one has, and when it no
    // longer does, what is stored and its age stay as they are. Written when it changed, or to say it is still the one
    // in use (hourly, so its age counts from the last use); at most every 5 s.
    void remember(double nowS, int64_t unixS) {
        const dxr::AutoRenderScale::SavedState state = ctl_.stateToSave();
        if (!state.held) return;
        const float scale = state.scale;
        const bool stale = unixS - savedUnixS_ >= 3600 || unixS < savedUnixS_;
        if (scale == savedScale_ && !stale) return;
        if (triedS_ >= 0.0 && nowS - triedS_ < 5.0) return;
        triedS_ = nowS;
        char b[16];
        std::snprintf(b, sizeof(b), "%.2f", scale);
        save({{"auto_scale", b}, {"auto_saved", std::to_string((long long)unixS)}});
        savedScale_ = scale;
        savedUnixS_ = unixS;
    }

    static bool isKey(const std::string& line, const char* key) {
        return line.rfind(std::string(key) + "=", 0) == 0;
    }
    std::vector<std::string> lines() const {
        std::vector<std::string> out;
        if (path_.empty()) return out;
        std::ifstream in(path_);
        for (std::string l; std::getline(in, l);) out.push_back(l);
        return out;
    }
    bool load(const char* key, std::string& value) const {
        for (const std::string& l : lines()) {
            if (!isKey(l, key)) continue;
            value = l.substr(l.find('=') + 1);
            return true;
        }
        return false;
    }
    // Through a second file, so a kill half way leaves the old one. Other lines stay.
    void save(const std::vector<Entry>& entries) const {
        if (path_.empty()) return;
        std::vector<std::string> all = lines();
        for (const Entry& e : entries) {
            const std::string l = std::string(e.key) + "=" + e.value;
            bool found = false;
            for (std::string& old : all) {
                if (!isKey(old, e.key)) continue;
                old = l;
                found = true;
                break;
            }
            if (!found) all.push_back(l);
        }
        const std::string tmp = path_ + ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc);
            for (const std::string& l : all) out << l << '\n';
            out.flush();
            if (!out) return;
        }
#if defined(_WIN32)
        std::remove(path_.c_str());  // rename() does not replace a file there
#endif
        std::rename(tmp.c_str(), path_.c_str());
    }

    std::string path_;
    RenderQuality choice_ = RenderQuality::Full;
    dxr::AutoRenderScale ctl_;  // floor 0.5, starts at 1, no extra step: its defaults
    dxr::AutoRenderScale::Reason changeReason_ = dxr::AutoRenderScale::Reason::Start;
    double changedS_ = 0.0;
    double lastS_ = -1.0;
    double periodMs_ = 0.0;
    float savedScale_ = 1.0f;  // what viewer.txt says
    int64_t savedUnixS_ = 0;
    double triedS_ = -1.0;
};

}  // namespace modelviewer
