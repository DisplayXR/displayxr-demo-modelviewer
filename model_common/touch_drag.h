// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  One-finger drag filter: a finger that rests on the glass does not
 *         move the model. Pure C++, unit-tested in tests/touch_drag_tests.cpp.
 *
 * A resting finger is never still for the digitizer: its contact point wanders
 * by a pixel or a few. At 0.01 rad/px every such pixel turns the model by more
 * than half a degree, so holding a finger on it made the picture twitch.
 *
 * Two thresholds, both on DISPLACEMENT (summed path length would let jitter
 * add up to a drag):
 *  - until the finger is `startPx` away from where it went down it is a press,
 *    not a drag, and yields nothing. The drag then starts from there, no jump;
 *  - during the drag the output point trails the finger by up to `holdPx`, so a
 *    finger that pauses mid-swipe holds the model still. A moving finger is
 *    followed one to one.
 */
#pragma once

#include <cmath>

namespace modelviewer {

class TouchDrag {
public:
    TouchDrag(float startPx, float holdPx) : startPx_(startPx), holdPx_(holdPx) {}

    //! The finger goes down.
    void press(float x, float y) { x_ = x; y_ = y; started_ = false; }

    //! The gesture continues from a new point (after a phantom contact): no
    //! jump across the gap, and a drag that had started stays started.
    void resume(float x, float y) { x_ = x; y_ = y; }

    //! The finger is at (x, y). True when the model should turn by (dx, dy) px.
    bool move(float x, float y, float* dx, float* dy) {
        *dx = *dy = 0.f;
        const float ex = x - x_, ey = y - y_;
        const float dist = std::sqrt(ex * ex + ey * ey);
        const float radius = started_ ? holdPx_ : startPx_;
        if (!(dist > radius)) return false;
        started_ = true;
        const float k = (dist - radius) / dist;
        *dx = ex * k;
        *dy = ey * k;
        // Keep the output point `holdPx` behind the finger, on the same line.
        const float h = (dist - (holdPx_ < radius ? holdPx_ : radius)) / dist;
        x_ += ex * h;
        y_ += ey * h;
        return true;
    }

    //! The finger has left the press radius since it went down.
    bool started() const { return started_; }

private:
    float startPx_, holdPx_;
    float x_ = 0.f, y_ = 0.f;
    bool started_ = false;
};

} // namespace modelviewer
