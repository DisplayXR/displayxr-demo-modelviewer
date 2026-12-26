// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The wait while a model the user opened loads: when the old model is
 *         hidden, and how the wait animation looks at a given time.
 *
 * Pure and header-only, so it is tested without Vulkan (tests/load_wait_tests.cpp).
 * ModelLoadQueue owns a LoadWait and drives it; the viewer HUD (browser_hud.cpp)
 * draws the ring from LoadDotAlpha(). Everything is a function of wall-clock
 * seconds, never of a frame count: the frame rate can be low while a model loads.
 */
#pragma once

#include <algorithm>
#include <cmath>

namespace modelviewer {

constexpr double kLoadFadeSeconds = 0.25;  // the animation fades in: a fast load shows none of it
constexpr double kLoadTurnSeconds = 1.2;   // one turn of the ring
constexpr int kLoadDots = 8;

//! The animation's opacity `seconds` after the load began: 0 at the start, 1 from
//! kLoadFadeSeconds on, eased at both ends.
inline float LoadFade(double seconds) {
    const float t = (float)std::clamp(seconds / kLoadFadeSeconds, 0.0, 1.0);
    return t * t * (3.0f - 2.0f * t);
}

//! The opacity of dot `i` of `count` at `seconds` on any steady clock. A bright head
//! runs round the ring once per kLoadTurnSeconds with a tail fading out behind it; the
//! dot just ahead of the head comes up smoothly, so nothing pops at any frame rate.
//! `still` (the platform asks for reduced motion): every dot the same, no turning.
inline float LoadDotAlpha(int i, int count, double seconds, bool still = false) {
    constexpr float kLow = 0.2f;
    if (still || count <= 0) return 0.7f;
    const double turn = seconds / kLoadTurnSeconds;
    // How far the head is past this dot, in turns, 0..1.
    double behind = turn - std::floor(turn) - (double)i / count;
    behind -= std::floor(behind);
    const float tail = (float)((1.0 - behind) * (1.0 - behind));
    const float lead = (float)((behind - 1.0) * count + 1.0);  // over the last step before the head
    // fmax, not std::max: <windows.h> makes `max` a macro in the Windows leg.
    return kLow + (1.0f - kLow) * std::clamp(std::fmax(tail, lead), 0.0f, 1.0f);
}

//! Whether a wait is on, since when, and whether the old model is hidden for it.
class LoadWait {
public:
    //! A model load began. A load that replaces one still in flight goes on with the
    //! same wait, so the animation does not fade out and in again between the two.
    void begin(double now) {
        if (!active_) since_ = now;
        active_ = true;
    }
    //! The load landed, failed or was cancelled.
    void end() { active_ = false; }
    //! Whether the HUD can draw the animation. While it cannot (a see-through window,
    //! no HUD at all) the old model stays: hiding it would leave the window empty with
    //! nothing to say why. False until the leg says otherwise.
    void setCanShow(bool can) { canShow_ = can; }

    bool active() const { return active_; }
    bool hidesModel() const { return active_ && canShow_; }
    //! The animation's opacity now; 0 = draw nothing.
    float alpha(double now) const { return hidesModel() ? LoadFade(now - since_) : 0.0f; }

private:
    bool active_ = false;
    bool canShow_ = false;
    double since_ = 0.0;
};

}  // namespace modelviewer
