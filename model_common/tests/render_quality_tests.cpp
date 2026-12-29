// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// render_quality.h: the choices, what viewer.txt remembers, and when Auto may measure.
// The controller's own rules are tested in displayxr-common.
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

// Frames `ms` apart for `seconds`. Returns how often the scale changed.
static int Run(RenderQualitySetting& q, double& t, double seconds, double ms, double periodMs, std::string& line,
               bool hold = false) {
    int changes = 0;
    for (const double end = t + seconds; t < end;) {
        t += ms / 1000.0;
        if (hold) q.hold(t);
        if (q.frame(t, periodMs, kNow + (int64_t)t, line)) ++changes;
    }
    return changes;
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
    {  // Nothing remembered: Auto at full size. Stepping goes round, and is remembered.
        RenderQualitySetting q;
        q.init(dir.string(), "", 0.0, kNow);
        CHECK(q.choice() == RenderQuality::Auto && q.scaleNow() == 1.0f && q.detail().empty());
        q.step(+1, 0.0);
        CHECK(q.choice() == RenderQuality::Full);
        q.step(-1, 0.0);
        q.step(-1, 0.0);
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
    {  // Auto: held frames change nothing; slow ones lower the scale, and it is remembered.
        std::filesystem::remove(file);
        Write(file, "something_else=1\n");
        RenderQualitySetting q;
        q.init(dir.string(), "", 0.0, kNow);
        double t = 0.0;
        CHECK(Run(q, t, 20.0, 25.0, 16.7, line, /*hold=*/true) == 0);
        CHECK(Run(q, t, 4.0, 25.0, 16.7, line) >= 1);
        CHECK(q.scaleNow() < 1.0f && !q.detail().empty());
        CHECK(line.find("reason=") != std::string::npos && line.find("interval=") != std::string::npos);
        Run(q, t, 1.0, 16.7, 16.7, line);  // on time now; the window under way may still lower once
        const float lowered = q.scaleNow();
        q.newModel(t);  // keeps the scale
        CHECK(q.scaleNow() == lowered);
        Run(q, t, 3.0, 16.7, 16.7, line);
        const std::string text = Read(file);
        CHECK(text.find("something_else=1") != std::string::npos);
        CHECK(text.find("auto_saved=") != std::string::npos);

        RenderQualitySetting soon, late;
        soon.init(dir.string(), "", 0.0, kNow + 3600);
        CHECK(soon.scaleNow() == lowered);
        late.init(dir.string(), "", 0.0, kNow + 3 * 86400);  // older than the controller accepts
        CHECK(late.scaleNow() == 1.0f);
        RenderQualitySetting before;  // the clock was set back
        before.init(dir.string(), "", 0.0, kNow - 3600);
        CHECK(before.scaleNow() == 1.0f);
    }
    {  // In use at the same scale, the remembered time moves on.
        Write(file, "auto_scale=0.70\nauto_saved=" + std::to_string((long long)(kNow - 80000)) + "\n");
        RenderQualitySetting q;
        q.init(dir.string(), "", 0.0, kNow);
        CHECK(q.scaleNow() == 0.7f);
        double t = 0.0;
        Run(q, t, 2.0, 16.7, 16.7, line);
        CHECK(Read(file).find("auto_saved=" + std::to_string((long long)(kNow - 80000))) == std::string::npos);
        CHECK(Read(file).find("auto_scale=0.70") != std::string::npos);
    }
    {  // A display period that keeps changing holds the measuring.
        RenderQualitySetting q;
        q.init("", "", 0.0, kNow);
        double t = 0.0;
        int changes = 0;
        for (int i = 0; i < 20; ++i) changes += Run(q, t, 0.5, 40.0, i % 2 ? 33.3 : 16.7, line);
        CHECK(changes == 0);
    }

    std::filesystem::remove(file);
    std::filesystem::remove(dir);
    std::printf("render_quality: %d check(s) failed\n", g_failed);
    return g_failed ? 1 : 0;
}
