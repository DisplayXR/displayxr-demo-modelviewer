// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The render lines of the Info panel (More > Info): what a person needs to see
 *         why "Render quality" is where it is, without a log.
 *
 *     Render: Auto 75% · 58 fps (17.2 ms of 16.7)
 *     Last change: Missed 42 s ago
 *
 * Frames per second and the frame time are the mean of the last 60 frame intervals; "of"
 * is the display's period. The second line is there only in Auto and names the
 * controller's reason (dxr::AutoRenderScale::reasonName()). The text is made anew twice a
 * second (and at once when the choice changes); in between lines() returns the same one.
 *
 * Call frame() once per frame while the panel is on and off() while it is not: nothing is
 * measured then. One thread, the one that renders. The clock is the caller's, the same one
 * RenderQualitySetting gets.
 */
#pragma once

#include "render_quality.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace modelviewer {

class RenderInfo {
public:
    void off() {
        count_ = 0;
        nextS_ = -1.0;
    }

    //! A frame has been handed over. `periodMs`: the display period, 0 = unknown.
    void frame(double nowS, double periodMs) {
        if (count_ > 0 && nowS - at_[newest_] > 2.0) count_ = 0;  // no frames for a while
        newest_ = (newest_ + 1) % kTimes;
        at_[newest_] = nowS;
        count_ = std::min(count_ + 1, kTimes);
        periodMs_ = periodMs;
    }

    //! The mean of the last 60 intervals, or 0 with fewer than 10 of them.
    double intervalMs() const {
        const int n = count_ - 1;
        if (n < 10) return 0.0;
        return (at_[newest_] - at_[(newest_ + kTimes - n) % kTimes]) * 1000.0 / n;
    }

    //! `scale`: what the views really render at. `byKnob`: the scale knob is set, which
    //! wins over the setting.
    const std::vector<std::string>& lines(double nowS, const RenderQualitySetting& q, float scale, bool byKnob) {
        if (nextS_ >= 0.0 && nowS < nextS_ && q.choice() == choice_) return lines_;
        nextS_ = nowS + 0.5;
        choice_ = q.choice();
        lines_.clear();

        char timing[64] = "measuring";
        const double ms = intervalMs();
        if (ms > 0.0 && periodMs_ > 0.0)
            std::snprintf(timing, sizeof(timing), "%.0f fps (%.1f ms of %.1f)", 1000.0 / ms, ms, periodMs_);
        else if (ms > 0.0)
            std::snprintf(timing, sizeof(timing), "%.0f fps (%.1f ms)", 1000.0 / ms, ms);
        char b[160];
        std::snprintf(b, sizeof(b), "Render: %s %d%% \xC2\xB7 %s", byKnob ? "Fixed" : q.label(),
                      (int)std::lround(scale * 100.0f), timing);
        lines_.push_back(b);

        if (!byKnob && q.choice() == RenderQuality::Auto) {
            const long s = std::max(0L, (long)(nowS - q.changedS()));
            std::snprintf(b, sizeof(b), s < 120 ? "Last change: %s %ld s ago" : "Last change: %s %ld min ago",
                          dxr::AutoRenderScale::reasonName(q.changeReason()), s < 120 ? s : s / 60);
            lines_.push_back(b);
        }
        return lines_;
    }

private:
    static constexpr int kTimes = 61;  // 60 intervals
    double at_[kTimes] = {};
    int newest_ = 0;
    int count_ = 0;
    double periodMs_ = 0.0;
    double nextS_ = -1.0;
    RenderQuality choice_ = RenderQuality::Full;
    std::vector<std::string> lines_;
};

}  // namespace modelviewer
