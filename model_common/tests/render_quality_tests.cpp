// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// render_quality.h: the choices, what viewer.txt remembers, and when Auto may measure.
// render_info.h: the lines the Info panel shows about it.
// The controller's own rules are tested in displayxr-common.
#include "render_info.h"
#include "render_quality.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

using modelviewer::RenderQuality;
using modelviewer::RenderQualitySetting;

static int g_failed = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);        \
            ++g_failed;                                                \
        }                                                              \
    } while (0)

static const int64_t kNow = 1800000000;  // a wall clock

// Frames `ms` apart for `seconds`. Returns how many changes there were to log.
static int Run(RenderQualitySetting& q, double& t, double seconds, double ms, double periodMs, std::string& line,
               bool hold = false) {
    int changes = 0;
    for (const double end = t + seconds; t < end;) {
        t += ms / 1000.0;
        if (hold) q.hold(t);
        std::string l;
        if (!q.frame(t, periodMs, kNow + (int64_t)t, l) || l.empty()) continue;
        ++changes;
        line = l;
    }
    return changes;
}

// A device that is on time (16.7 ms) up to the scale `fits` and slow (25 ms) above it.
static void RunDevice(RenderQualitySetting& q, double& t, double seconds, float fits, std::string& line) {
    for (const double end = t + seconds; t < end;) {
        t += (q.scaleNow() <= fits + 0.001f ? 16.7 : 25.0) / 1000.0;
        q.frame(t, 16.7, kNow + (int64_t)t, line);
    }
}

static void Write(const std::string& path, const std::string& text) { std::ofstream(path) << text; }
static std::string Read(const std::string& path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

int main() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "dxr_mv_render_quality_tests";
    std::filesystem::create_directories(dir);
    const std::string file = (dir / "viewer.txt").string();
    std::filesystem::remove(file);
    std::string line;

    {  // The names, and the fixed scales.
        RenderQuality q = RenderQuality::Balanced;
        CHECK(modelviewer::ParseRenderQuality("Performance", q) && q == RenderQuality::Performance);
        CHECK(!modelviewer::ParseRenderQuality("ultra", q) && q == RenderQuality::Performance);
        CHECK(!modelviewer::ParseRenderQuality("", q));
        CHECK(modelviewer::RenderQualityFixedScale(RenderQuality::Full) == 1.0f);
        CHECK(modelviewer::RenderQualityFixedScale(RenderQuality::Balanced) == 0.75f);
        CHECK(modelviewer::RenderQualityFixedScale(RenderQuality::Performance) == 0.5f);
    }
    {  // Nothing remembered: Full, however slow the frames are. Stepping goes round, and is remembered.
        RenderQualitySetting q;
        q.init(dir.string(), "", 0.0, kNow);
        CHECK(q.choice() == RenderQuality::Full && q.scaleNow() == 1.0f && q.detail().empty());
        double t = 0.0;
        CHECK(Run(q, t, 20.0, 40.0, 16.7, line) == 0 && q.scaleNow() == 1.0f);
        CHECK(!std::filesystem::exists(file));
        q.step(-1, t);
        CHECK(q.choice() == RenderQuality::Auto && q.scaleNow() == 1.0f && q.detail().empty());
        RenderQualitySetting chosen;  // Auto stays, once chosen
        chosen.init(dir.string(), "", 0.0, kNow);
        CHECK(chosen.choice() == RenderQuality::Auto);
        q.step(+1, t);
        CHECK(q.choice() == RenderQuality::Full);
        q.step(-1, t);
        q.step(-1, t);
        CHECK(q.choice() == RenderQuality::Performance && q.scaleNow() == 0.5f && q.detail().empty());
        RenderQualitySetting next;
        next.init(dir.string(), "", 0.0, kNow);
        CHECK(next.choice() == RenderQuality::Performance);
        RenderQualitySetting forced;  // for one launch, not remembered
        forced.init(dir.string(), "balanced", 0.0, kNow);
        CHECK(forced.choice() == RenderQuality::Balanced);
        CHECK(Read(file).find("render_quality=performance") != std::string::npos);
    }
    {  // A fixed choice never asks the controller, however slow the frames are.
        RenderQualitySetting q;
        q.init("", "full", 0.0, kNow);
        double t = 0.0;
        CHECK(Run(q, t, 20.0, 40.0, 16.7, line) == 0 && q.scaleNow() == 1.0f);
    }
    {  // The first frame says to apply the scale Auto starts from. That is no change to log.
        Write(file, "auto_scale=0.70\nauto_saved=" + std::to_string((long long)kNow) + "\n");
        RenderQualitySetting q;
        q.init(dir.string(), "auto", 0.0, kNow);
        std::string l = "old";
        CHECK(q.frame(0.1, 16.7, kNow, l) && l.empty() && q.scaleNow() == 0.7f);
        CHECK(!q.frame(0.2, 16.7, kNow, l) && l.empty());
        q.step(+1, 0.2);
        CHECK(!q.frame(0.3, 16.7, kNow, l));  // a fixed choice
    }
    {  // Fewer pixels do not help: down to the lowest scale and no further, and it stays there.
        RenderQualitySetting q;
        q.init("", "auto", 0.0, kNow);
        double t = 0.0;
        Run(q, t, 30.0, 33.3, 16.7, line);
        CHECK(q.scaleNow() == 0.5f && line.find("reason=Missed") != std::string::npos);
        CHECK(Run(q, t, 600.0, 33.3, 16.7, line) == 0 && q.scaleNow() == 0.5f);
    }
    {  // Auto: held frames change nothing; slow ones lower the scale. A passing scale is not written.
        std::filesystem::remove(file);
        Write(file, "something_else=1\n");
        RenderQualitySetting q;
        q.init(dir.string(), "auto", 0.0, kNow);
        double t = 0.0;
        CHECK(Run(q, t, 20.0, 25.0, 16.7, line, /*hold=*/true) == 0);
        CHECK(Run(q, t, 4.0, 25.0, 16.7, line) >= 1);
        CHECK(q.scaleNow() < 1.0f && !q.detail().empty());
        CHECK(line.find("reason=") != std::string::npos && line.find("interval=") != std::string::npos);
        Run(q, t, 1.0, 16.7, 16.7, line);  // on time now; the window under way may still lower once
        const float lowered = q.scaleNow();
        q.loaded(t);  // keeps the scale
        CHECK(q.scaleNow() == lowered);
        Run(q, t, 3.0, 16.7, 16.7, line);
        CHECK(Read(file) == "something_else=1\n");
    }
    {  // A scale that held is written, with the time; the other lines stay.
        RenderQualitySetting q;
        q.init(dir.string(), "auto", 0.0, kNow);
        double t = 0.0;
        RunDevice(q, t, 20.0, 0.7f, line);
        CHECK(q.scaleNow() < 1.0f && Read(file) == "something_else=1\n");  // too soon
        RunDevice(q, t, 180.0, 0.7f, line);
        const std::string text = Read(file);
        CHECK(text.find("something_else=1") != std::string::npos);
        CHECK(text.find("auto_scale=0.70") != std::string::npos);
        CHECK(text.find("auto_saved=") != std::string::npos);

        RenderQualitySetting soon, late;
        soon.init(dir.string(), "auto", 0.0, kNow + 3600);
        CHECK(soon.scaleNow() == 0.7f);
        late.init(dir.string(), "auto", 0.0, kNow + 3 * 86400);  // older than the controller accepts
        CHECK(late.scaleNow() == 1.0f);
        RenderQualitySetting before;  // the clock was set back
        before.init(dir.string(), "auto", 0.0, kNow - 3600);
        CHECK(before.scaleNow() == 1.0f);
    }
    {  // Slow frames after a load lower the scale at once; what is stored, and its age, stay.
        const std::string stored = "auto_scale=0.90\nauto_saved=" + std::to_string((long long)(kNow - 80000)) + "\n";
        Write(file, stored);
        RenderQualitySetting q;
        q.init(dir.string(), "auto", 0.0, kNow);
        double t = 0.0;
        q.loaded(t);
        Run(q, t, 6.0, 25.0, 16.7, line);
        CHECK(q.scaleNow() < 0.9f);
        RunDevice(q, t, 40.0, 0.9f, line);  // on time again: back up, but 30 s after the load do not count
        CHECK(Read(file) == stored);
        RenderQualitySetting next;
        next.init(dir.string(), "auto", 0.0, kNow);
        CHECK(next.scaleNow() == 0.9f);
    }
    {  // Another load does not lose a scale that held before it.
        std::filesystem::remove(file);
        RenderQualitySetting q;
        q.init(dir.string(), "auto", 0.0, kNow);
        double t = 0.0;
        RunDevice(q, t, 200.0, 0.7f, line);
        const std::string held = Read(file);
        CHECK(held.find("auto_scale=0.70") != std::string::npos);
        q.loaded(t);
        Run(q, t, 6.0, 25.0, 16.7, line);
        CHECK(q.scaleNow() < 0.7f && Read(file) == held);
    }
    {  // A scale that held and no longer does: the file stays as it is, also after an hour.
        std::filesystem::remove(file);
        RenderQualitySetting q;
        q.init(dir.string(), "auto", 0.0, kNow);
        double t = 0.0;
        RunDevice(q, t, 200.0, 0.7f, line);
        const std::string held = Read(file);
        CHECK(held.find("auto_scale=0.70") != std::string::npos);
        // More than an hour below 0.7, loading so often that nothing else is remembered.
        for (int i = 0; i < 200; ++i) {
            q.loaded(t);
            RunDevice(q, t, 20.0, 0.6f, line);
        }
        CHECK(t > 4000.0 && q.scaleNow() < 0.7f);
        CHECK(Read(file) == held);
    }
    {  // In use at the same scale, the remembered time moves on, once it has held again.
        Write(file, "auto_scale=0.70\nauto_saved=" + std::to_string((long long)(kNow - 80000)) + "\n");
        RenderQualitySetting q;
        q.init(dir.string(), "auto", 0.0, kNow);
        CHECK(q.scaleNow() == 0.7f);
        double t = 0.0;
        const std::string old = "auto_saved=" + std::to_string((long long)(kNow - 80000));
        RunDevice(q, t, 3.0, 0.7f, line);
        CHECK(Read(file).find(old) != std::string::npos);
        RunDevice(q, t, 180.0, 0.7f, line);
        CHECK(Read(file).find(old) == std::string::npos);
        CHECK(Read(file).find("auto_scale=0.70") != std::string::npos);
    }
    {  // A display period that keeps changing holds the measuring.
        RenderQualitySetting q;
        q.init("", "auto", 0.0, kNow);
        double t = 0.0;
        int changes = 0;
        for (int i = 0; i < 20; ++i) changes += Run(q, t, 0.5, 40.0, i % 2 ? 33.3 : 16.7, line);
        CHECK(changes == 0);
    }

    {  // Info: nothing until there is something to say, then the mean of the last 60 frames.
        RenderQualitySetting q;
        q.init("", "", 0.0, kNow);
        modelviewer::RenderInfo info;
        CHECK(info.lines(0.0, q, 1.0f, false) == std::vector<std::string>{"Render: Full 100% \xC2\xB7 measuring"});
        double t = 0.0;
        for (int i = 0; i < 100; ++i) info.frame(t += 0.050, 16.667);
        for (int i = 0; i < 60; ++i) info.frame(t += 0.020, 16.667);  // the slow ones are out
        CHECK(std::fabs(info.intervalMs() - 20.0) < 1e-6);
        const std::string full = "Render: Full 100% \xC2\xB7 50 fps (20.0 ms of 16.7)";
        CHECK(info.lines(t, q, 1.0f, false) == std::vector<std::string>{full});
        // The text stays for half a second, whatever the frames do.
        for (int i = 0; i < 24; ++i) {
            info.frame(t += 0.0125, 8.333);
            CHECK(info.lines(t, q, 1.0f, false) == std::vector<std::string>{full});
        }
        for (int i = 0; i < 60; ++i) info.frame(t += 0.0125, 8.333);
        CHECK(info.lines(t, q, 1.0f, false)[0] == "Render: Full 100% \xC2\xB7 80 fps (12.5 ms of 8.3)");
        q.step(+1, t);  // another choice shows at once
        CHECK(info.lines(t, q, 0.75f, false)[0].rfind("Render: Balanced 75% ", 0) == 0);
        CHECK(info.lines(t + 1.0, q, 0.6f, true)[0].rfind("Render: Fixed 60% ", 0) == 0);  // the scale knob
        info.frame(t += 5.0, 16.667);  // after a gap: afresh
        CHECK(info.intervalMs() == 0.0);
        info.off();
        CHECK(info.lines(t, q, 0.75f, false)[0] == "Render: Balanced 75% \xC2\xB7 measuring");
    }
    {  // Info in Auto: the last change and its age. A load is no change.
        using Reason = dxr::AutoRenderScale::Reason;
        RenderQualitySetting q;
        q.init("", "auto", 5.0, kNow);
        modelviewer::RenderInfo info;
        CHECK(q.changeReason() == Reason::Start);
        CHECK(info.lines(12.0, q, q.scaleNow(), false)[1] == "Last change: Start 7 s ago");
        double t = 5.0, changed = 0.0;
        while (t < 30.0) {
            t += 0.0333;
            if (q.frame(t, 16.7, kNow, line) && !line.empty()) changed = t;
        }
        CHECK(changed > 5.0 && q.changedS() == changed && q.changeReason() == Reason::Missed);
        q.loaded(t);
        CHECK(q.changedS() == changed && q.changeReason() == Reason::Missed);
        info.off();
        CHECK(info.lines(changed + 42.5, q, q.scaleNow(), false)[1] == "Last change: Missed 42 s ago");
        CHECK(info.lines(changed + 200.0, q, q.scaleNow(), false)[1] == "Last change: Missed 3 min ago");
        q.step(+1, t);
        q.step(-1, t);
        CHECK(q.changedS() == t && q.changeReason() == Reason::Reset);
    }

    std::filesystem::remove(file);
    std::filesystem::remove(dir);
    std::printf("render_quality: %d check(s) failed\n", g_failed);
    return g_failed ? 1 : 0;
}
