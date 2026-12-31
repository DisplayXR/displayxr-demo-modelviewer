// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The user's 3D settings in the "..." menu, shared by every leg:
 *         3D depth, how much of the model is in front of the screen, and whether
 *         that share is kept while the model turns.
 *
 * | setting                      | range                        | default |
 * |------------------------------|------------------------------|---------|
 * | 3D depth                     | 10..100 % in steps of 10     | 100 %   |
 * | In front of screen           | 0, 17, 33, 50, 67 % of depth | 33 %    |
 * | Keep position while turning  | on / off                     | on      |
 *
 * The defaults are the viewer's own rule (model_orbit.h: a third of the depth in front
 * at every orientation) and are right for most displays; the settings are for a screen
 * with more crosstalk, or for taste. They hold for every model and are remembered in
 * <dir>/depth.txt, which keeps only what differs from the default. A view reset leaves
 * them alone; restoreDefaults() is the menu's own row.
 *
 * 3D depth is the display rig's ipdFactor and parallaxFactor together. A leg with a
 * ViewParams also tunes those with - / = and Shift+wheel: sync() takes such a change over
 * as the setting. The camera rig has its own scale for them, so there sync() does nothing.
 *
 * Knows neither OpenXR nor the renderer (tests/depth_settings_tests.cpp). One thread:
 * the one that renders.
 */
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace modelviewer {

class DepthSettings {
public:
    static constexpr float kMinDepth = 0.1f;
    static constexpr int kFrontSteps = 5;    //!< 0/6, 1/6, 2/6, 3/6, 4/6 of the depth
    static constexpr int kDefaultFront = 2;  //!< 2/6 = dxr::kRobustDepthFront

    //! Read `<dir>/depth.txt` and keep changes there. Empty: nothing is kept.
    void load(const std::string& dir) {
        if (dir.empty()) return;
        path_ = (std::filesystem::path(dir) / "depth.txt").string();
        std::ifstream in(path_);
        std::string line;
        while (std::getline(in, line)) {
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
            if (key == "keep_position") {
                follow_ = value.compare(0, 3, "off") != 0;
                continue;
            }
            char* end = nullptr;
            const float pct = std::strtof(value.c_str(), &end);
            if (end == value.c_str() || !std::isfinite(pct)) continue;
            if (key == "depth") depth_ = clampDepth(pct * 0.01f);
            if (key == "front") front_ = clampFront((int)std::lround(pct * 0.06f));
        }
        apply_ = true;
    }

    float depth() const { return depth_; }
    float frontShare() const { return (float)front_ / 6.0f; }
    bool followsTurn() const { return follow_; }
    bool isDefault() const { return !depthChanged() && !frontChanged() && follow_; }
    bool depthChanged() const { return depthPct() != 100; }
    bool frontChanged() const { return front_ != kDefaultFront; }

    bool canStepDepth(int dir) const { return dir < 0 ? depth_ > kMinDepth + 0.005f : depth_ < 0.995f; }
    bool canStepFront(int dir) const { return dir < 0 ? front_ > 0 : front_ < kFrontSteps - 1; }

    //! To the next 10 % in that direction: 83 % goes to 80 or 90.
    void stepDepth(int dir) {
        const float tens = depth_ * 10.0f;
        const float to = dir < 0 ? std::ceil(tens - 0.05f) - 1.0f : std::floor(tens + 0.05f) + 1.0f;
        depth_ = clampDepth(to * 0.1f);
        apply_ = true;
        save();
    }
    void stepFront(int dir) {
        front_ = clampFront(front_ + (dir < 0 ? -1 : 1));
        save();
    }
    void toggleFollow() {
        follow_ = !follow_;
        save();
    }
    void restoreDefaults() {
        depth_ = 1.0f;
        front_ = kDefaultFront;
        follow_ = true;
        apply_ = true;
        save();
    }

    std::string depthLabel() const { return std::to_string(depthPct()) + "%"; }
    std::string frontLabel() const { return std::to_string(frontPct()) + "%"; }
    //! What differs from the defaults, for the note shown when a model opens; empty: nothing.
    std::string note() const {
        const char* const dot = " \xC2\xB7 ";  // a middle dot
        std::string s;
        if (depthChanged()) s = "3D depth " + depthLabel();
        if (frontChanged()) s += (s.empty() ? "" : dot) + frontLabel() + " in front";
        if (!follow_) s += (s.empty() ? std::string("Fixed position") : dot + std::string("fixed position"));
        return s;
    }

    //! Once a frame, before the mode switch reads the steady factors: a change made with the
    //! keys or the wheel becomes the setting, a change made here goes to `p`.
    template <class Params>
    void sync(Params& p, bool displayRig) {
        if (!displayRig) {
            apply_ = true;  // back on the display rig, the setting holds again
            return;
        }
        if (apply_) {
            write(p);
            p.ipdFactor = p.parallaxFactor = depth_;
        } else if (p.steadyIpdFactor != seen_) {
            seen_ = p.steadyIpdFactor;
            depth_ = clampDepth(seen_);
            save();
        }
    }

    //! Right after a view reset has replaced `p` (which it leaves on the display rig):
    //! the setting stays, and this frame keeps drawing with the factors of `before`.
    template <class Params>
    void afterReset(Params& p, const Params& before) {
        write(p);
        p.ipdFactor = std::fmin(before.ipdFactor, 1.0f);
        p.parallaxFactor = std::fmin(before.parallaxFactor, 1.0f);
    }

private:
    static float clampDepth(float d) { return d < kMinDepth ? kMinDepth : d > 1.0f ? 1.0f : d; }
    static int clampFront(int f) { return f < 0 ? 0 : f >= kFrontSteps ? kFrontSteps - 1 : f; }
    int depthPct() const { return (int)std::lround(depth_ * 100.0f); }
    int frontPct() const { return (int)std::lround(frontShare() * 100.0f); }

    template <class Params>
    void write(Params& p) {
        p.steadyIpdFactor = p.steadyParallaxFactor = seen_ = depth_;
        apply_ = false;
    }

    void save() const {
        if (path_.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path_).parent_path(), ec);
        std::ofstream out(path_, std::ios::trunc);
        if (depthChanged()) out << "depth=" << depthPct() << "\n";
        if (frontChanged()) out << "front=" << frontPct() << "\n";
        if (!follow_) out << "keep_position=off\n";
    }

    float depth_ = 1.0f;
    int front_ = kDefaultFront;
    bool follow_ = true;
    float seen_ = 1.0f;   //!< the steady factor last read or written
    bool apply_ = false;  //!< depth_ has to go to the ViewParams
    std::string path_;
};

} // namespace modelviewer
