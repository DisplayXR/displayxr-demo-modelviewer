// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
// The user's 3D settings (common/depth_settings.h) and the screen plane they move
// (common/model_orbit.h, ScreenPlane::glide).
#include "depth_settings.h"
#include "model_orbit.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

using modelviewer::DepthSettings;
using modelviewer::ScreenPlane;

static int g_failures = 0;
#define CHECK(c)                                                        \
	do {                                                                \
		if (!(c)) {                                                     \
			std::printf("FAILED line %d: %s\n", __LINE__, #c);          \
			++g_failures;                                               \
		}                                                               \
	} while (0)
static bool Near(float a, float b, float e = 1e-4f) { return std::fabs(a - b) < e; }

struct Params {
	float ipdFactor = 1, steadyIpdFactor = 1, parallaxFactor = 1, steadyParallaxFactor = 1;
};

int main()
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path() / "mv_depth_settings_test";
	std::filesystem::remove_all(dir);

	{  // The defaults are the viewer's own rule.
		DepthSettings s;
		CHECK(s.isDefault() && s.note().empty());
		CHECK(Near(s.frontShare(), dxr::kRobustDepthFront));
		CHECK(s.depthLabel() == "100%" && s.frontLabel() == "33%");
		CHECK(!s.canStepDepth(+1) && s.canStepDepth(-1));
	}
	{  // The steps and their ends.
		DepthSettings s;
		for (int i = 0; i < 9; ++i) s.stepDepth(-1);
		CHECK(s.depthLabel() == "10%" && !s.canStepDepth(-1));
		s.stepDepth(-1);
		CHECK(s.depthLabel() == "10%");
		for (int i = 0; i < 9; ++i) s.stepDepth(+1);
		CHECK(s.depthLabel() == "100%" && !s.canStepDepth(+1));
		s.stepFront(-1), s.stepFront(-1);
		CHECK(s.frontLabel() == "0%" && !s.canStepFront(-1));
		for (int i = 0; i < 6; ++i) s.stepFront(+1);
		CHECK(s.frontLabel() == "67%" && !s.canStepFront(+1));
	}
	{  // Remembered; only what differs is written.
		DepthSettings s;
		s.load(dir.string());
		s.stepDepth(-1), s.stepDepth(-1);
		s.stepFront(+1);
		s.toggleFollow();
		DepthSettings t;
		t.load(dir.string());
		CHECK(t.depthLabel() == "80%" && t.frontLabel() == "50%" && !t.followsTurn());
		CHECK(t.note() == "3D depth 80% \xC2\xB7 50% in front \xC2\xB7 fixed position");
		t.restoreDefaults();
		CHECK(std::filesystem::file_size(dir / "depth.txt") == 0);
		for (int step = 0; step < DepthSettings::kFrontSteps; ++step) {  // every share survives the file
			DepthSettings a;
			a.load(dir.string());
			while (a.canStepFront(-1)) a.stepFront(-1);
			for (int i = 0; i < step; ++i) a.stepFront(+1);
			DepthSettings b;
			b.load(dir.string());
			CHECK(a.frontShare() == b.frontShare());
		}
	}
	{  // A damaged file falls back.
		std::ofstream(dir / "depth.txt") << "depth=nan\nfront=900\nrubbish\ndepth\n";
		DepthSettings s;
		s.load(dir.string());
		CHECK(s.depthLabel() == "100%" && s.frontLabel() == "67%" && s.followsTurn());
		std::filesystem::remove(dir / "depth.txt");
	}
	{  // The keys, a reset and the camera rig.
		std::filesystem::create_directories(dir);
		std::ofstream(dir / "depth.txt") << "depth=60\n";
		DepthSettings s;
		s.load(dir.string());
		Params p;
		s.sync(p, true);
		CHECK(Near(p.steadyIpdFactor, 0.6f) && Near(p.steadyParallaxFactor, 0.6f) && Near(p.ipdFactor, 0.6f));
		p.steadyIpdFactor = p.steadyParallaxFactor = 0.5f;  // the - key
		s.sync(p, true);
		CHECK(Near(s.depth(), 0.5f) && Near(p.steadyIpdFactor, 0.5f));
		p.steadyIpdFactor = p.steadyParallaxFactor = 0.83f;  // Shift+wheel, then the menu
		s.sync(p, true);
		CHECK(s.depthLabel() == "83%");
		s.stepDepth(-1);
		CHECK(s.depthLabel() == "80%");
		s.sync(p, true);
		CHECK(Near(p.steadyIpdFactor, 0.8f));
		p.ipdFactor = p.parallaxFactor = 0.0f;  // in 2D: the mode switch holds them at 0
		const Params before = p;
		p = Params{};
		s.afterReset(p, before);
		CHECK(Near(p.steadyIpdFactor, 0.8f) && p.ipdFactor == 0.0f && p.parallaxFactor == 0.0f);
		s.sync(p, true);
		CHECK(s.depthLabel() == "80%");
		p.steadyIpdFactor = 2.4f;  // the camera rig's own scale is not the setting
		s.sync(p, false);
		CHECK(s.depthLabel() == "80%" && Near(p.steadyIpdFactor, 2.4f));
		p.steadyIpdFactor = 0.79f;
		s.sync(p, true);
		CHECK(s.depthLabel() == "80%" && Near(p.steadyIpdFactor, 0.8f));
		DepthSettings t;
		t.load(dir.string());
		CHECK(t.depthLabel() == "80%");
	}
	{  // The screen plane: a bar 1 deep facing +z and 4 deep facing +x, about its middle.
		std::vector<float> pts;
		for (int i = 0; i <= 100; ++i) {
			const float t = (float)i / 100.0f - 0.5f;
			const float v[3] = {4.0f * t, 0.0f, t};
			pts.insert(pts.end(), v, v + 3);
		}
		const float pivot[3] = {0, 0, 0}, z[3] = {0, 0, 1}, x[3] = {1, 0, 0};
		ScreenPlane plain, user;
		plain.set(pts, pivot, dxr::kRobustDepthFront, 0.0f);
		user.set(pts, pivot, dxr::kRobustDepthFront, 0.0f);
		user.glide(DepthSettings{}.frontShare(), true, 0.016f);
		CHECK(Near(plain.shiftForAxis(z), user.shiftForAxis(z)));  // the defaults change nothing
		CHECK(Near(plain.shiftForAxis(x), user.shiftForAxis(x)));
		const float third = plain.shiftForAxis(z);
		CHECK(third < 0.0f);
		// Half in front of a symmetric bar: no slide. It eases there, never past it.
		user.glide(0.5f, true, 0.016f);
		const float mid = user.shiftForAxis(z);
		CHECK(mid > third && mid < 0.0f);
		for (int i = 0; i < 60; ++i) user.glide(0.5f, true, 0.016f);
		CHECK(Near(user.shiftForAxis(z), 0.0f, 0.02f));
		// Fixed: the front view's slide at every angle.
		for (int i = 0; i < 60; ++i) user.glide(dxr::kRobustDepthFront, false, 0.016f);
		CHECK(Near(user.shiftForAxis(z), third) && Near(user.shiftForAxis(x), third));
		CHECK(!Near(plain.shiftForAxis(x), third, 0.1f));
		// The next model takes the settings at once; box framing and `off` stay fixed.
		user.set(pts, pivot, dxr::kRobustDepthFront, 0.0f);
		CHECK(Near(user.shiftForAxis(x), third));
		user.setFixed(0.25f);
		user.glide(0.5f, true, 0.016f);
		CHECK(user.shiftForAxis(x) == 0.25f);
		ScreenPlane off;
		off.set(pts, pivot, -1.0f, 0.125f);
		off.glide(0.5f, true, 1.0f);
		CHECK(off.shiftForAxis(x) == 0.125f);
	}
	std::filesystem::remove_all(dir);
	std::printf(g_failures ? "depth_settings_tests: %d failure(s)\n" : "depth_settings_tests: all passed\n", g_failures);
	return g_failures ? 1 : 0;
}
