// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for common/model_safe_area.h's look-around room
 *         (LookAroundScale): corners are projected through the located views,
 *         a box that only fits at the display plane is shrunk until it fits
 *         from every eye, a box that fits is untouched, and the scale found is
 *         the largest that fits. Pure maths, exit 0 = every case passed.
 */

#include "model_safe_area.h"
#include "model_orbit.h"  // ScreenPlaneShiftForTurn

#include <cmath>
#include <cstdio>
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

	// The screen plane on a lopsided model (a character with a long tail): the
	// pivot is the surface median, not the middle of the depth range, so the
	// third in front has to be measured from the depth box's centre.
	{
		const XrQuaternionf front = {0.0f, 0.0f, 0.0f, 1.0f};
		const float k = 1.0f / 3.0f;
		// Depth range -0.312..0.299 about a pivot at z = 0.138.
		const float half[3] = {0.3f, 0.5f, 0.3055f};
		const float offset[3] = {0.0f, 0.0f, -0.0065f - 0.138f};
		const float shift = ScreenPlaneShiftForTurn(front, half, k, 0.0f, offset);
		const float glass = 0.138f - shift;  // model z that lands on the glass
		const float inFront = (0.299f - glass) / (0.299f + 0.312f);
		Check(std::fabs(inFront - k) < 1e-3f, "lopsided model: a third of the depth range is in front");
		const float noOffset = ScreenPlaneShiftForTurn(front, half, k, 0.0f);
		Check(std::fabs(noOffset + k * half[2]) < 1e-6f, "no centre offset: the slide about the pivot, as before");
		// Half a turn about the vertical axis: the tail faces the viewer, still a third in front.
		const XrQuaternionf back = {0.0f, 1.0f, 0.0f, 0.0f};
		const float shiftBack = ScreenPlaneShiftForTurn(back, half, k, 0.0f, offset);
		const float glassBack = -0.138f - shiftBack;  // view depth of the glass, with model z mirrored
		Check(std::fabs((0.312f - glassBack) / (0.299f + 0.312f) - k) < 1e-3f, "lopsided model, turned around: a third in front");
		Check(ScreenPlaneShiftForTurn(front, half, -1.0f, 0.25f, offset) == 0.25f, "rule off: the rest-pose slide");
	}

	std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
	return g_failures == 0 ? 0 : 1;
}
