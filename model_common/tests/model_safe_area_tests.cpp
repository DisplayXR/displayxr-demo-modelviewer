// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for common/model_safe_area.h's look-around room
 *         (LookAroundScale): corners are projected through the located views,
 *         a box that only fits at the display plane is shrunk until it fits
 *         from every eye, a box that fits is untouched, and the scale found is
 *         the largest that fits. And for the framing rule: the whole window by default,
 *         the chrome's rect only with the comparison knob (ctest runs this binary once
 *         without and once with DXR_MODELVIEWER_FIT_SAFE_AREA=1). Exit 0 = every case passed.
 */

#include "model_safe_area.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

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

	std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
	return g_failures == 0 ? 0 : 1;
}
