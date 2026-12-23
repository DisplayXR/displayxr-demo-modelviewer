// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The clip picker's state on every leg: "Auto" (the sequencer of
 *         common/model_clip_sequencer.h driving a ModelRenderer) or one clip
 *         that loops. Render thread only, like the renderer calls it makes.
 */

#pragma once

#include "model_clip_sequencer.h"   // common/
#include "model_renderer.h"

#include <random>
#include <string>
#include <utility>
#include <vector>

namespace modelviewer {

//! "auto" in any case: the agent tools' name for Auto.
inline bool IsAutoClipName(const std::string& s) {
    return s.size() == 4 && (s[0] | 32) == 'a' && (s[1] | 32) == 'u' && (s[2] | 32) == 't' && (s[3] | 32) == 'o';
}

class AutoAnimation {
public:
    static constexpr float kCrossfadeS = 0.25f;

    //! A new model is current: Auto on when it has two or more clips, unless
    //! this is a deterministic run. Opens with a hard cut (nothing to blend from).
    void modelLoaded(ModelRenderer& r, bool deterministic) {
        std::vector<ClipSequencer::Clip> clips((size_t)r.animationCount());
        for (size_t i = 0; i < clips.size(); ++i) {
            r.getAnimationInfo((int)i, clips[i].name, clips[i].duration);
        }
        seq_.setClips(std::move(clips));
        if (deterministic) return;
        const int first = seq_.start(r.activeAnimation());
        if (first >= 0 && first != r.activeAnimation()) r.setActiveAnimation(first);
    }

    bool available() const { return seq_.available(); }
    bool on() const { return seq_.active(); }
    bool hasIdle() const { return seq_.idleClip() >= 0; }

    //! Auto on, from its opening clip. False: the model has fewer than two clips.
    bool turnOn(ModelRenderer& r) {
        if (on()) return true;
        const int first = seq_.start(r.activeAnimation());
        if (first < 0) return false;
        r.crossfadeToAnimation(first, kCrossfadeS);
        return true;
    }
    //! Auto off; the clip now playing goes on and loops.
    void turnOff() { seq_.stop(); }

    //! Auto off, and loop this clip from its start.
    void select(ModelRenderer& r, int clip) {
        turnOff();
        r.crossfadeToAnimation(clip, kCrossfadeS);
    }

    //! The N key: Auto, first clip, ..., last clip, Auto.
    void cycle(ModelRenderer& r) {
        if (!available()) return;
        if (on()) select(r, 0);
        else if (r.activeAnimation() + 1 < r.animationCount()) select(r, r.activeAnimation() + 1);
        else turnOn(r);
    }

    //! Once per frame, right before updateAnimation(dt). True when Auto
    //! switched the clip: `name` is the new one, for the leg's log.
    bool step(ModelRenderer& r, float dt, std::string& name) {
        const int next = seq_.step(dt, r.isPaused());
        if (next < 0) return false;
        r.crossfadeToAnimation(next, kCrossfadeS);
        float duration = 0.0f;
        r.getAnimationInfo(next, name, duration);
        return true;
    }

private:
    ClipSequencer seq_{std::random_device{}()};
};

}  // namespace modelviewer
