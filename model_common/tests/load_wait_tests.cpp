// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for load_wait.h: the fade, the ring's phase, and when the old
 *         model is hidden. Exit 0 = every case passed.
 */

#include "load_wait.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace modelviewer;

namespace {

int g_failures = 0;

void Check(bool cond, const std::string& what) {
    std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
    if (!cond) ++g_failures;
}

bool Near(float a, float b, float tol = 1e-4f) { return std::fabs(a - b) <= tol; }

int Brightest(double t) {
    int best = 0;
    for (int i = 1; i < kLoadDots; ++i)
        if (LoadDotAlpha(i, kLoadDots, t) > LoadDotAlpha(best, kLoadDots, t)) best = i;
    return best;
}

}  // namespace

int main() {
    std::printf("Fade\n");
    Check(LoadFade(-1.0) == 0.0f && LoadFade(0.0) == 0.0f, "nothing at the start");
    Check(Near(LoadFade(kLoadFadeSeconds * 0.5), 0.5f), "half way at half the time");
    Check(LoadFade(kLoadFadeSeconds) == 1.0f && LoadFade(1000.0) == 1.0f, "full from the end of the fade on");
    Check(LoadFade(0.02) < 0.05f, "a load of a frame or two shows next to nothing");

    std::printf("Ring\n");
    {
        bool order = true, range = true, wraps = true;
        for (int i = 0; i < kLoadDots; ++i) {
            const double t = kLoadTurnSeconds * i / kLoadDots;
            order = order && Brightest(t + 1e-6) == i;
            wraps = wraps && Near(LoadDotAlpha(i, kLoadDots, 0.37), LoadDotAlpha(i, kLoadDots, 0.37 + 5 * kLoadTurnSeconds));
        }
        float jump = 0.0f, low = 1.0f, high = 0.0f;
        const double dt = 1e-4;
        for (double t = 0.0; t < 2.0 * kLoadTurnSeconds; t += dt) {
            for (int i = 0; i < kLoadDots; ++i) {
                const float a = LoadDotAlpha(i, kLoadDots, t);
                range = range && a >= 0.0f && a <= 1.0f;
                low = std::fmin(low, a);
                high = std::fmax(high, a);
                jump = std::fmax(jump, std::fabs(a - LoadDotAlpha(i, kLoadDots, t + dt)));
            }
        }
        Check(order, "the head visits the dots in order, one turn per period");
        Check(wraps, "the same picture a whole number of turns later");
        Check(range && low < 0.25f && high > 0.99f, "opacities in range, using it");
        Check(jump < 0.01f, "no dot pops");
        // The clock is a steady clock's seconds since boot: large values must still turn.
        Check(Brightest(4.0e6 * kLoadTurnSeconds + 0.55 * kLoadTurnSeconds) != Brightest(4.0e6 * kLoadTurnSeconds),
              "still turning after weeks of uptime");
    }
    {
        bool same = true;
        for (int i = 0; i < kLoadDots; ++i)
            same = same && LoadDotAlpha(i, kLoadDots, 0.1 * i, true) == LoadDotAlpha(0, kLoadDots, 0.0, true);
        Check(same, "reduced motion: the ring stands still");
    }

    std::printf("Hidden model\n");
    {
        LoadWait w;
        Check(!w.active() && !w.hidesModel() && w.alpha(5.0) == 0.0f, "idle: the model shows, no animation");
        w.begin(10.0);
        Check(w.active() && !w.hidesModel() && w.alpha(11.0) == 0.0f, "no HUD known yet: the old model stays");
        w.end();

        w.setCanShow(true);
        Check(!w.hidesModel(), "a HUD alone hides nothing");
        w.begin(20.0);
        Check(w.hidesModel() && w.alpha(20.0) == 0.0f, "hidden from the moment the load begins, the ring not yet seen");
        Check(w.alpha(20.0 + kLoadFadeSeconds) == 1.0f, "the ring is in after the fade");
        w.begin(21.0);
        Check(w.hidesModel() && w.alpha(21.0) == 1.0f, "a second load goes on with the same wait");
        w.setCanShow(false);
        Check(!w.hidesModel() && w.alpha(21.5) == 0.0f, "see-through turned on meanwhile: the old model is back");
        w.setCanShow(true);
        Check(w.hidesModel() && w.alpha(21.5) == 1.0f, "... and off again: hidden again");
        w.end();
        Check(!w.active() && !w.hidesModel() && w.alpha(22.0) == 0.0f, "landed, failed or cancelled: the model shows");
        w.begin(30.0);
        Check(w.alpha(30.0) == 0.0f, "the next load fades in afresh");
    }

    std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
