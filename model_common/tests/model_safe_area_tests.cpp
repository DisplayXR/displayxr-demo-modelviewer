// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for common/model_safe_area.h's look-around room
 *         (LookAroundScale): corners are projected through the located views,
 *         a box that only fits at the display plane is shrunk until it fits
 *         from every eye, a box that fits is untouched, and the scale found is
 *         the largest that fits. Also common/model_orbit.h's screen plane: a
 *         third of a lopsided model's depth in front of the glass at every
 *         orientation. And for the framing rule: the whole window by default,
 *         the chrome's rect only with the comparison knob (ctest runs this binary once
 *         without and once with DXR_MODELVIEWER_FIT_SAFE_AREA=1). Exit 0 = every case passed.
 */

#include "model_safe_area.h"
#include "model_orbit.h"  // ScreenPlane

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string &what)
{
	++g_checks;
	std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
	if (!cond) ++g_failures;
}

using namespace modelviewer;

// A view whose canvas is the rect [-w/2, w/2] x [-h/2, h/2] on z = 0, eye at (ex, ey, ez).
LocatedView View(float w, float h, float ex, float ey, float ez)
{
	LocatedView v;
	v.eye[0] = ex, v.eye[1] = ey, v.eye[2] = ez;
	v.tanL = (-0.5f * w - ex) / ez;
	v.tanR = (0.5f * w - ex) / ez;
	v.tanD = (-0.5f * h - ey) / ez;
	v.tanU = (0.5f * h - ey) / ez;
	return v;
}

// Box of half-height hy, half-width hx, z from zLo to zHi, centred at (0, cy).
void Box(float c[8][3], float hx, float hy, float zLo, float zHi, float cy = 0.0f)
{
	for (int i = 0; i < 8; ++i) {
		c[i][0] = (i & 1) ? hx : -hx;
		c[i][1] = cy + ((i & 2) ? hy : -hy);
		c[i][2] = (i & 4) ? zHi : zLo;
	}
}

// A unit ball with a long tail toward -z.
void AddTailedBall(dxr::RobustFrameSampler &s)
{
	const int nLat = 24, nLon = 48;
	const float pi = 3.14159265f;
	auto point = [&](bool tail, int i, int j, float o[3]) {
		const float t = (float)i / (float)nLat, ph = 2.0f * pi * (float)j / (float)nLon;
		const float rad = tail ? 0.35f * (1.0f - 0.8f * t) : std::sin(pi * t);
		o[0] = rad * std::cos(ph);
		o[1] = tail ? rad * std::sin(ph) : std::cos(pi * t);
		o[2] = tail ? -0.9f - 3.0f * t : rad * std::sin(ph);
	};
	for (int part = 0; part < 2; ++part)
		for (int i = 0; i < nLat; ++i)
			for (int j = 0; j < nLon; ++j) {
				float a[3], b[3], q[3], d[3];
				point(part == 1, i, j, a), point(part == 1, i + 1, j, b);
				point(part == 1, i + 1, j + 1, q), point(part == 1, i, j + 1, d);
				s.addTriangle(a, b, q);
				s.addTriangle(a, q, d);
			}
}

// The share of the 5th..95th percentile depth range in front of the glass (display z > 0),
// with the points placed by the scene transform the legs draw with.
float FrontShare(const std::vector<float> &pts, const float sceneXf[16])
{
	std::vector<float> z;
	for (size_t i = 0; i + 2 < pts.size(); i += 3)
		z.push_back(sceneXf[2] * pts[i] + sceneXf[6] * pts[i + 1] + sceneXf[10] * pts[i + 2] + sceneXf[14]);
	std::sort(z.begin(), z.end());
	const float lo = z[(size_t)(0.05f * (float)(z.size() - 1) + 0.5f)];
	const float hi = z[(size_t)(0.95f * (float)(z.size() - 1) + 0.5f)];
	return hi / (hi - lo);
}

} // namespace

int main()
{
	const SafeArea full{};
	const SafeArea dock{0.0f, 0.08f, 1.0f, 0.85f};  // top bar + bottom dock
	float c[8][3];

	std::printf("framing: the whole window by default, the chrome's rect with the knob\n");
	{
		Check(!FitSafeAreaEnabled(nullptr) && !FitSafeAreaEnabled("") && !FitSafeAreaEnabled("0") &&
		          FitSafeAreaEnabled("1"),
		      "DXR_MODELVIEWER_FIT_SAFE_AREA parsing: only 1 turns it on");
		const float rects[2][4] = {{0.0f, 0.08f, 1.0f, 0.85f},   // portrait: top bar + bottom dock
		                           {0.0f, 0.10f, 0.92f, 1.0f}};  // landscape: top bar + right rail
		for (const auto &f : rects) {
			const SafeArea whole = SafeAreaFrom(f, false);
			float w = 1600.0f, h = 1000.0f, dx = 1.0f, dy = 1.0f;
			SafeViewport(whole, w, h);
			SafeOffset(whole, 2.0f, 1.6f, dx, dy);
			Check(whole.Full(), "off: the whole window, whatever the chrome takes");
			Check(w == 1600.0f && h == 1000.0f && SafeVHeightScale(whole) == 1.0f && dx == 0.0f && dy == 0.0f,
			      "off: same viewport, same vH, no offset");
			const SafeArea safe = SafeAreaFrom(f, true);
			Check(safe.x0 == f[0] && safe.y0 == f[1] && safe.x1 == f[2] && safe.y1 == f[3],
			      "on: the chrome's rect as given");
			SafeOffset(safe, 2.0f, 1.6f, dx, dy);
			Check(SafeVHeightScale(safe) > 1.0f && (dx != 0.0f || dy != 0.0f), "on: smaller and off-centre");
			// What the legs call: no second argument, the knob of this process.
			const bool knob = FitSafeAreaEnabled(std::getenv("DXR_MODELVIEWER_FIT_SAFE_AREA"));
			Check(SafeAreaFrom(f).Differs(whole) == knob, knob ? "the legs' call: the knob restores the chrome's rect"
			                                                   : "the legs' call: the whole window");
		}
		const float degenerate[4] = {0.5f, 0.5f, 0.5f, 0.5f};
		Check(SafeAreaFrom(degenerate, true).Full(), "on: a degenerate rect is the whole window");
	}

	std::printf("flat box, on-axis eye: the display-plane extent is exact\n");
	{
		const LocatedView v = View(1.6f, 1.0f, 0.0f, 0.0f, 3.0f);
		Box(c, 0.3f, 0.45f, 0.0f, 0.0f);
		Check(LookAroundScale(c, 0, 0, &v, 1, 0.0f, full, 0.0f) == 1.0f, "90% tall flat box fits");
		Box(c, 0.3f, 0.55f, 0.0f, 0.0f);
		const float s = LookAroundScale(c, 0, 0, &v, 1, 0.0f, full, 0.0f);
		Check(std::fabs(s - 0.5f / 0.55f) < 1e-3f, "110% tall flat box -> s = 0.5 / 0.55");
	}

	std::printf("depth in front of the glass is magnified\n");
	{
		const LocatedView v = View(1.6f, 1.0f, 0.0f, 0.0f, 3.0f);
		Box(c, 0.3f, 0.47f, -0.6f, 0.3f);
		Check(CornersFit(c, 1.0f, 0, 0, &v, 1, 0.0f, full, 0.0f) == false, "94% tall: fits at the plane, not projected");
		const float s = LookAroundScale(c, 0, 0, &v, 1, 0.0f, full, 0.0f);
		Check(s < 1.0f, "a box that fits at the plane is shrunk");
		Check(CornersFit(c, s, 0, 0, &v, 1, 0.0f, full, 0.0f), "fits at s");
		Check(!CornersFit(c, s * 1.01f, 0, 0, &v, 1, 0.0f, full, 0.0f), "largest such s");
	}

	std::printf("a high eye pushes the base down (the sim display's nominal eye)\n");
	{
		const LocatedView centred = View(1.6f, 1.0f, 0.0f, 0.0f, 3.0f);
		const LocatedView high = View(1.6f, 1.0f, 0.0f, 0.7f, 3.0f);
		Box(c, 0.3f, 0.4f, -0.6f, 0.3f);
		const float sc = LookAroundScale(c, 0, 0, &centred, 1, 0.0f, full, 0.0f);
		const float sh = LookAroundScale(c, 0, 0, &high, 1, 0.0f, full, 0.0f);
		Check(sh < sc, "the high eye needs more room");
		Check(CornersFit(c, sh, 0, 0, &high, 1, 0.0f, full, 0.0f), "fits from the high eye");
	}

	std::printf("the bottom dock binds, and the safe offset is honoured\n");
	{
		const LocatedView v = View(0.75f, 1.0f, 0.0f, 0.0f, 3.0f);
		const float offY = -((dock.y0 + dock.y1) * 0.5f - 0.5f);  // safe centre, window heights
		Box(c, 0.2f, 0.36f, -0.3f, 0.15f);
		const float s = LookAroundScale(c, 0, offY, &v, 1, 0.0f, dock);
		Check(s < 1.0f && CornersFit(c, s, 0, offY, &v, 1, 0.0f, dock, kLookTan), "fits above the dock");
		Check(LookAroundScale(c, 0, offY, &v, 1, 0.0f, full) >= s, "the whole window needs no more room");
	}

	std::printf("a small model is untouched; degenerate inputs pass through\n");
	{
		const LocatedView v = View(1.6f, 1.0f, 0.0f, 0.5f, 3.0f);
		Box(c, 0.1f, 0.1f, -0.1f, 0.05f);
		Check(LookAroundScale(c, 0, 0, &v, 1, 0.0f, dock) == 1.0f, "small model: s = 1");
		Check(LookAroundScale(c, 0, 0, nullptr, 0, 0.0f, dock) == 1.0f, "no views: s = 1");
	}
	std::printf("nominal viewer: the opening size uses the display's nominal eye, clamped\n");
	{
		// A 0.15 m tall landscape window, nominal viewer 0.6 m out.
		const float lo[3] = {-0.3f, -0.47f, -0.6f}, hi[3] = {0.3f, 0.47f, 0.3f};
		const float onAxis[3] = {0.0f, 0.0f, 0.6f}, high[3] = {0.0f, 0.1f, 0.6f};
		const float sOn = NominalLookAroundScale(lo, hi, 1.0f, 1.78f, 0.15f, onAxis, full, 0.0f);
		const float sHigh = NominalLookAroundScale(lo, hi, 1.0f, 1.78f, 0.15f, high, full, 0.0f);
		Check(sOn < 1.0f, "front depth: shrinks for an on-axis nominal viewer");
		Check(sHigh < sOn, "a high nominal viewer needs more room");
		const float big[3] = {0.0f, 0.3f, 0.4f};
		Check(NominalLookAroundScale(lo, hi, 1.0f, 1.78f, 0.15f, big, full) == kLookMinScale, "clamped at 0.85");
		const float smallLo[3] = {-0.1f, -0.1f, -0.1f}, smallHi[3] = {0.1f, 0.1f, 0.05f};
		Check(NominalLookAroundScale(smallLo, smallHi, 1.0f, 1.78f, 0.15f, high, full) == 1.0f, "never grows");
		const float none[3] = {0.0f, 0.0f, 0.0f};
		Check(NominalLookAroundScale(lo, hi, 1.0f, 1.78f, 0.15f, none, full) == 1.0f, "no nominal viewer: untouched");
		// The per-leg call: box about the pivot plus the rest shift, window = display * px ratio.
		const float bc[3] = {0.0f, 0.0f, 0.15f}, be[3] = {0.6f, 0.94f, 0.9f}, pv[3] = {0.0f, 0.0f, 0.0f};
		const float sLeg = NominalLookAroundScaleForFit(bc, be, pv, -0.3f, 1.0f, 1.78f, 720.0f, 1440.0f, 0.3f, high, full);
		Check(std::fabs(sLeg - NominalLookAroundScale(lo, hi, 1.0f, 1.78f, 0.15f, high, full)) < 1e-6f,
		      "ForFit = the box about the pivot, shifted, at window = display x px ratio");
	}
	Check(LookRoomEnabled(nullptr) && LookRoomEnabled("1") && !LookRoomEnabled("0"), "DXR_MODELVIEWER_LOOK_ROOM parsing");

	std::printf("the screen plane follows the turn: a third of a lopsided model's depth in front\n");
	{
		const float third = 1.0f / 3.0f, rad = 3.14159265f / 180.0f;
		dxr::RobustFrameSampler sampler;
		AddTailedBall(sampler);
		dxr::RobustFrame f;
		Check(sampler.compute(f), "tailed ball: surface statistics");
		const std::vector<float> all = sampler.samplePoints((size_t)dxr::kRobustFrameSamples);
		ScreenPlane plane;
		plane.set(sampler.samplePoints(), f.pivot, DepthFrontFromString(nullptr), 0.25f);
		Check(plane.followsTurn(), "follows the turn by default");

		// Judged on 65,536 samples through BuildSceneTransform; the rule reads the first 2048.
		auto share = [&](const XrQuaternionf &q, float zoom) {
			const XrPosef orbit = {q, {f.pivot[0], f.pivot[1], f.pivot[2]}};
			float xf[16];
			BuildSceneTransform(xf, orbit, zoom, plane.shiftFor(q));
			return FrontShare(all, xf);
		};
		float lo = 1.0f, hi = 0.0f;
		for (int yaw = 0; yaw < 360; yaw += 15) {
			const XrQuaternionf q = {0.0f, std::sin(0.5f * (float)yaw * rad), 0.0f, std::cos(0.5f * (float)yaw * rad)};
			const float s = share(q, 1.0f);
			std::printf("        yaw %3d: %.4f in front\n", yaw, s);
			lo = std::min(lo, s), hi = std::max(hi, s);
		}
		std::printf("        min %.4f, max %.4f\n", lo, hi);
		Check(lo > 0.31f && hi < 0.37f, "a third in front at every yaw");

		// Yaw, pitch and roll together, zoomed.
		const float n = std::sqrt(0.2f * 0.2f + 0.5f * 0.5f + 0.3f * 0.3f + 0.7f * 0.7f);
		const XrQuaternionf oblique = {0.2f / n, 0.5f / n, 0.3f / n, 0.7f / n};
		Check(std::fabs(share(oblique, 2.5f) - third) < 0.03f, "oblique and zoomed: a third in front");

		// The view axis is the third row of the rotation BuildSceneTransform applies.
		const XrPosef atOrigin = {oblique, {0.0f, 0.0f, 0.0f}};
		float axis[3], xf[16];
		ViewAxisInModel(oblique, axis);
		BuildSceneTransform(xf, atOrigin, 1.0f);
		Check(std::fabs(axis[0] - xf[2]) < 1e-6f && std::fabs(axis[1] - xf[6]) < 1e-6f && std::fabs(axis[2] - xf[10]) < 1e-6f,
		      "view axis = the scene transform's third row");
		// ... for the web SDK's Rx(pitch) Ry(yaw): (-cos p sin y, sin p, cos p cos y). The orbit
		// orientation is the inverse of the model's rotation: q = Ry(-yaw) Rx(-pitch).
		const float y = 200.0f * rad, p = -40.0f * rad;
		const float sy = std::sin(-0.5f * y), cy = std::cos(-0.5f * y), sp = std::sin(-0.5f * p), cp = std::cos(-0.5f * p);
		ViewAxisInModel(XrQuaternionf{cy * sp, sy * cp, -sy * sp, cy * cp}, axis);
		Check(std::fabs(axis[0] + std::cos(p) * std::sin(y)) < 1e-6f && std::fabs(axis[1] - std::sin(p)) < 1e-6f &&
		          std::fabs(axis[2] - std::cos(p) * std::cos(y)) < 1e-6f,
		      "view axis = the web SDK's for the same model rotation");

		// The value is kept per orientation, and a new model replaces it.
		const XrQuaternionf front = {0.0f, 0.0f, 0.0f, 1.0f}, back = {0.0f, 1.0f, 0.0f, 0.0f};
		const float s0 = plane.shiftFor(front), s1 = plane.shiftFor(back);
		Check(s0 != s1 && plane.shiftFor(front) == s0 && plane.shiftFor(back) == s1, "same orientation, same slide");
		const std::vector<float> one = {0.0f, 0.0f, 0.5f};
		const float origin[3] = {0.0f, 0.0f, 0.0f};
		plane.set(one, origin, third, 0.0f);
		Check(plane.shiftFor(back) == 0.5f, "a new model at the same orientation is measured again");

		// The fixed slide: rule off, no surface statistics, box framing.
		plane.set(all, f.pivot, DepthFrontFromString("off"), 0.25f);
		Check(!plane.followsTurn() && plane.shiftFor(front) == 0.25f && plane.shiftFor(back) == 0.25f, "off: the slide fixed at load");
		plane.set(all, f.pivot, -1.0f, 0.25f);
		Check(plane.shiftFor(oblique) == 0.25f, "negative share: the slide fixed at load");
		plane.set({}, f.pivot, third, 0.25f);
		Check(plane.shiftFor(front) == 0.25f, "no points: the slide fixed at load");
		plane.setFixed(0.0f);
		Check(plane.shiftFor(back) == 0.0f, "box framing: the pivot on the glass");
		Check(DepthFrontFromString("") == third && DepthFrontFromString("0.475") == 0.475f && DepthFrontFromString("x") == third,
		      "DXR_MODELVIEWER_SHIFT_ANGLE parsing");
	}

	std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
	return g_failures == 0 ? 0 : 1;
}
