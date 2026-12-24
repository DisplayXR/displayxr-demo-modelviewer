// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  "Auto" animation: which clip plays next, and when.
 *
 * The rule, one place for every leg (pure logic: no renderer, no clock):
 *
 *  - Auto needs two or more clips. A model with one keeps looping it.
 *  - The IDLE clip is the first one whose name contains idle, stand, breath,
 *    rest, wait or default (any case). With one: hold the idle for a random
 *    3 to 6 s, extended to the end of its loop so the switch lands on the loop
 *    point (IdleSwitchTime), play one random other clip ONCE, back to the idle.
 *  - Without an idle clip: shuffle. Each clip plays once to its end, then a
 *    random different one.
 *  - Never the same action twice in a row when there are two to choose from.
 *    A clip with no duration is never an action.
 *  - Paused: no time passes.
 *
 * Call step() once per frame, right BEFORE the renderer advances its playhead
 * by the same dt. It names the next clip on the frame that would otherwise
 * reach the end, so a clip played once never wraps back to its start.
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace modelviewer {

constexpr float kIdleHoldMinS = 3.0f;
constexpr float kIdleHoldMaxS = 6.0f;
constexpr float kIdleHoldCapS = 8.0f;   //!< the extension to the loop point stops here

//! Does this clip name read as an idle / default pose?
inline bool IsIdleClipName(const std::string& name) {
    std::string low = name;
    for (char& c : low) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    for (const char* word : {"idle", "stand", "breath", "rest", "wait", "default"}) {
        if (low.find(word) != std::string::npos) return true;
    }
    return false;
}

//! Seconds from the idle's start to the switch away from it: the end of the
//! loop `hold` falls in; the last loop end inside the cap when that one is past
//! it; the cap itself for an idle longer than the cap.
inline float IdleSwitchTime(float hold, float duration) {
    if (!(duration > 0.0f)) return hold;   // a still pose: any moment is a loop point
    const float loopEnd = std::ceil(hold / duration) * duration;
    if (loopEnd <= kIdleHoldCapS) return loopEnd;
    const float lastInside = std::floor(kIdleHoldCapS / duration) * duration;
    return lastInside > 0.0f ? lastInside : kIdleHoldCapS;
}

class ClipSequencer {
public:
    struct Clip {
        std::string name;
        float duration = 0.0f;   // seconds
    };

    explicit ClipSequencer(uint32_t seed) : rng_(seed) {}

    //! The loaded model's clips. Leaves the sequencer stopped.
    void setClips(std::vector<Clip> clips) {
        stop();
        clips_ = std::move(clips);
        idle_ = -1;
        for (size_t i = 0; i < clips_.size() && idle_ < 0; ++i) {
            if (IsIdleClipName(clips_[i].name)) idle_ = (int)i;
        }
        actions_.clear();
        for (size_t i = 0; i < clips_.size(); ++i) {
            if ((int)i != idle_ && clips_[i].duration > 0.0f) actions_.push_back((int)i);
        }
    }

    bool available() const { return clips_.size() >= 2; }
    bool active() const { return current_ >= 0; }
    int  idleClip() const { return idle_; }   //!< -1 = none (shuffle)

    //! Start; returns the clip to play from its beginning (-1: not available).
    //! The idle, else `current` when it can play, else a random one.
    int start(int current) {
        stop();
        if (!available()) return -1;
        if (idle_ >= 0) {
            enter(idle_);
        } else {
            bool playable = actions_.empty();   // nothing can: stay where we are
            for (int a : actions_) playable = playable || a == current;
            enter(playable && current >= 0 && current < (int)clips_.size() ? current : pickAction());
        }
        return current_;
    }

    void stop() {
        current_ = -1;
        lastAction_ = -1;
    }

    //! One frame. Returns the clip to switch to now, or -1.
    int step(float dt, bool paused) {
        if (!active() || paused) return -1;
        if (elapsed_ + dt < switchAt_) {
            elapsed_ += dt;
            return -1;
        }
        enter(current_ != idle_ && idle_ >= 0 ? idle_ : pickAction());
        elapsed_ = dt;   // the new clip advances by this frame's dt too
        return current_;
    }

private:
    void enter(int clip) {
        current_ = clip;
        elapsed_ = 0.0f;
        const float duration = clips_[(size_t)clip].duration;
        const float never = std::numeric_limits<float>::infinity();
        if (clip == idle_) {
            const float u = (float)(rng_() % 1001u) / 1000.0f;
            const float hold = kIdleHoldMinS + u * (kIdleHoldMaxS - kIdleHoldMinS);
            switchAt_ = actions_.empty() ? never : IdleSwitchTime(hold, duration);
        } else {
            lastAction_ = clip;
            // Alone and with no idle to go back to, it just loops.
            switchAt_ = idle_ < 0 && actions_.size() < 2 ? never : duration;
        }
    }

    //! A random action, not the last one when there is another.
    int pickAction() {
        std::vector<int> pool;
        for (int a : actions_) {
            if (a != lastAction_ || actions_.size() == 1) pool.push_back(a);
        }
        return pool.empty() ? 0 : pool[rng_() % pool.size()];
    }

    std::mt19937 rng_;
    std::vector<Clip> clips_;
    std::vector<int> actions_;   // playable clips other than the idle
    int idle_ = -1;
    int current_ = -1;           // -1 = stopped
    int lastAction_ = -1;
    float elapsed_ = 0.0f;       // seconds since current_ started
    float switchAt_ = 0.0f;
};

}  // namespace modelviewer
