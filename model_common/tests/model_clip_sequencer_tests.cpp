// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for common/model_clip_sequencer.h: the idle clip, the hold
 *         on its loop point, one-shot actions, no repeats, pause. Exit 0 = every
 *         case passed.
 */

#include "model_clip_sequencer.h"

#include <cmath>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

using modelviewer::ClipSequencer;
using modelviewer::IdleSwitchTime;
using modelviewer::IsIdleClipName;

namespace {

int g_failures = 0;
constexpr float kDt = 1.0f / 60.0f;

void Check(bool cond, const std::string& what) {
    std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
    if (!cond) ++g_failures;
}

bool Near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

struct Played {
    int clip;
    float seconds;      // how long it was the active clip
    float maxPlayhead;  // a renderer stepping the same dt, without its wrap
};

//! Runs the sequencer as a leg does (step, then the playhead moves by dt).
std::vector<Played> Run(ClipSequencer& s, int first, float seconds) {
    std::vector<Played> out{{first, 0.0f, 0.0f}};
    for (float t = 0.0f; t < seconds; t += kDt) {
        const int next = s.step(kDt, false);
        if (next >= 0) out.push_back({next, 0.0f, 0.0f});
        out.back().seconds += kDt;
        out.back().maxPlayhead = out.back().seconds;
    }
    out.pop_back();   // the last one was cut short
    return out;
}

}  // namespace

int main() {
    std::printf("Idle names\n");
    for (const char* n : {"Idle", "mixamo|IDLE_01", "Standing", "Breathing", "Rest Pose", "wait", "Default Take"})
        Check(IsIdleClipName(n), std::string("idle: ") + n);
    for (const char* n : {"Wave", "Run", "Clip 0", ""})
        Check(!IsIdleClipName(n), std::string("not idle: '") + n + "'");

    std::printf("The idle hold ends on a loop point\n");
    Check(Near(IdleSwitchTime(3.5f, 2.0f), 4.0f, 1e-4f), "extended to the end of the loop");
    Check(Near(IdleSwitchTime(5.5f, 5.0f), 5.0f, 1e-4f), "past the cap: the last loop end inside it");
    Check(Near(IdleSwitchTime(3.0f, 7.0f), 7.0f, 1e-4f), "one long loop, inside the cap");
    Check(Near(IdleSwitchTime(4.0f, 30.0f), 8.0f, 1e-4f), "a very long idle switches at the cap");
    Check(Near(IdleSwitchTime(4.0f, 0.0f), 4.0f, 1e-4f), "a still idle holds as drawn");

    std::printf("With an idle clip\n");
    for (uint32_t seed = 1; seed <= 20; ++seed) {
        ClipSequencer s(seed);
        s.setClips({{"Wave", 2.0f}, {"Idle", 4.0f}, {"Talk", 3.0f}, {"Happy", 1.5f}, {"Broken", 0.0f}});
        const float dur[] = {2.0f, 4.0f, 3.0f, 1.5f, 0.0f};
        const int first = s.start(0);
        const std::vector<Played> p = Run(s, first, 300.0f);
        bool alternates = first == 1, once = true, loopPoint = true, noRepeat = true, noEmpty = true;
        int last = -1;
        std::set<int> seen;
        for (size_t i = 0; i < p.size(); ++i) {
            const bool idle = p[i].clip == 1;
            alternates = alternates && idle == (i % 2 == 0);
            if (idle) {
                const float loops = p[i].seconds / 4.0f;
                loopPoint = loopPoint && Near(loops, std::round(loops), 0.02f) && p[i].seconds > 2.9f &&
                            p[i].seconds < 8.1f;
                continue;
            }
            once = once && p[i].maxPlayhead < dur[p[i].clip] && Near(p[i].seconds, dur[p[i].clip], 2.5f * kDt);
            noRepeat = noRepeat && p[i].clip != last;
            noEmpty = noEmpty && p[i].clip != 4;
            last = p[i].clip;
            seen.insert(last);
        }
        if (!(alternates && once && loopPoint && noRepeat && noEmpty && seen.size() == 3) || seed == 1) {
            const std::string tag = " (seed " + std::to_string(seed) + ")";
            Check(alternates, "opens on the idle, then action / idle in turn" + tag);
            Check(once, "an action plays once, to its end, never past it" + tag);
            Check(loopPoint, "the idle ends on a loop point, 3 to 8 s in" + tag);
            Check(noRepeat, "never the same action twice in a row" + tag);
            Check(noEmpty, "a clip with no duration is skipped" + tag);
            Check(seen.size() == 3, "every action gets a turn" + tag);
        }
    }

    std::printf("Without an idle clip\n");
    {
        ClipSequencer s(7);
        s.setClips({{"Walk", 1.0f}, {"Run", 0.5f}, {"Jump", 2.0f}, {"Broken", 0.0f}});
        Check(s.idleClip() == -1, "no idle clip");
        const int first = s.start(0);
        Check(first == 0, "opens on the current clip");
        const float dur[] = {1.0f, 0.5f, 2.0f, 0.0f};
        const std::vector<Played> p = Run(s, first, 120.0f);
        bool ok = p.size() > 40, once = true;
        for (size_t i = 0; i < p.size(); ++i) {
            ok = ok && p[i].clip != 3 && (i == 0 || p[i].clip != p[i - 1].clip);
            once = once && p[i].maxPlayhead < dur[p[i].clip] && Near(p[i].seconds, dur[p[i].clip], 2.5f * kDt);
        }
        Check(ok, "a different clip each time, the empty one skipped");
        Check(once, "each plays once, to its end");
        Check(s.start(3) != 3, "does not open on a clip with no duration");
    }

    std::printf("Edges\n");
    {
        ClipSequencer s(3);
        s.setClips({{"Idle", 2.0f}});
        Check(!s.available() && s.start(0) == -1 && !s.active(), "one clip: Auto does not apply");
        s.setClips({});
        Check(!s.available() && s.start(-1) == -1 && s.step(kDt, false) == -1, "no clips");

        s.setClips({{"Idle", 2.0f}, {"Wave", 1.0f}});
        int first = s.start(1);
        const std::vector<Played> p = Run(s, first, 60.0f);
        bool turns = p.size() > 4;
        for (size_t i = 0; i < p.size(); ++i) turns = turns && p[i].clip == (int)(i % 2);
        Check(turns, "a single action still alternates with the idle");

        s.start(0);
        bool quiet = true;
        for (int i = 0; i < 6000; ++i) quiet = quiet && s.step(kDt, true) == -1;
        Check(quiet, "paused: no switch, however long");
        float t = 0.0f;
        while (t < 20.0f && s.step(kDt, false) < 0) t += kDt;
        Check(t > 2.9f && t < 8.1f, "resumed: the whole hold is still ahead");
        s.stop();
        Check(!s.active() && s.step(100.0f, false) == -1, "stopped: no switch");

        s.setClips({{"Idle", 2.0f}, {"Broken", 0.0f}});
        s.start(0);
        Check(s.step(1000.0f, false) == -1, "idle and nothing to play: stays on the idle");
        s.setClips({{"Walk", 1.0f}, {"Broken", 0.0f}});
        Check(s.start(0) == 0 && s.step(1000.0f, false) == -1, "one playable clip, no idle: it loops");
        s.setClips({{"A", 0.0f}, {"B", 0.0f}});
        Check(s.start(1) == 1 && s.step(1000.0f, false) == -1, "nothing playable: stays where it is");
    }

    std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
