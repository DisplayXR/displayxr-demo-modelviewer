// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The render lines of the Info panel (More > Info): what a person needs to see
 *         why "Render quality" is where it is, without a log.
 *
 *     Quality: Auto 100%
 *     52 fps · 19.2 of 16.7 ms
 *     Last: RaiseTrial 13 s
 *
 * The second line is the mean of the last 60 frame intervals, "of" the display's period.
 * The third is there only in Auto: the controller's reason for the last change, and how
 * long ago that was. The text is made anew twice a second (and at once when the choice
 * changes); in between lines() returns the same one.
 *
 * HOW LONG A LINE MAY BE: 24 characters, and no wider than the test allows. The panel cuts
 * a longer one with an ellipsis, well before the window is full. The UI kit sizes the panel
 * to its widest line in the small font (14 dp), but its FitText() measures each line in
 * ImGui's current font, the touch UI font (20 dp). So a line is cut once it is longer than
 * 0.7 of the widest line in the panel, and the widest line is always cut. What these lines
 * can count on is the panel's "Lighting:" line at its shortest.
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
    static constexpr int kMaxChars = 24;

    //! The controller's name for the reason, but shorter for the two that would not fit.
    //! (The controller gives neither in the mode the viewer runs it in.)
    static const char* shortReason(dxr::AutoRenderScale::Reason r) {
        using Reason = dxr::AutoRenderScale::Reason;
        if (r == Reason::NotPixelBound) return "NotPixels";
        if (r == Reason::ExtraStepOff) return "ExtraOff";
        return dxr::AutoRenderScale::reasonName(r);
    }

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

        char b[96];
        // At most kMaxChars each: see the top of this file before making one longer.
        const int percent = (int)std::lround(scale * 100.0f);
        if (byKnob) std::snprintf(b, sizeof(b), "Quality: Fixed %d%%", percent);
        else if (choice_ == RenderQuality::Full) std::snprintf(b, sizeof(b), "Quality: Full");
        else if (choice_ == RenderQuality::Performance) std::snprintf(b, sizeof(b), "Quality: Perf. %d%%", percent);
        else std::snprintf(b, sizeof(b), "Quality: %s %d%%", q.label(), percent);
        lines_.push_back(b);

        const double ms = intervalMs();
        if (ms > 0.0 && periodMs_ > 0.0)
            std::snprintf(b, sizeof(b), "%.0f fps \xC2\xB7 %.*f of %.1f ms", 1000.0 / ms, ms < 99.95 ? 1 : 0, ms, periodMs_);
        else if (ms > 0.0)
            std::snprintf(b, sizeof(b), "%.0f fps \xC2\xB7 %.1f ms", 1000.0 / ms, ms);
        else std::snprintf(b, sizeof(b), "Measuring");
        lines_.push_back(b);

        if (!byKnob && choice_ == RenderQuality::Auto) {
            const long s = std::max(0L, (long)(nowS - q.changedS()));
            const char* unit = s < 120 ? "s" : s < 6000 ? "min" : "h";
            std::snprintf(b, sizeof(b), "Last: %s %ld %s", shortReason(q.changeReason()),
                          s < 120 ? s : s < 6000 ? s / 60 : s / 3600, unit);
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
