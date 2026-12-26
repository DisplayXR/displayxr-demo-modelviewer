// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Which part of the window the model is framed in: the WHOLE window by default.
 *
 * The rule: the model is framed and centred on the full window, always, and the viewer
 * chrome is a translucent overlay on top of it (model_common/browser/browser_hud.cpp,
 * kChromeGlassAlpha). Why: the chrome fades away after a few seconds in 3D, and a model
 * framed in the space beside it then looks too small and off-centre in an empty window.
 * Refitting when the chrome comes and goes is worse, the model would jump each time. So
 * the chrome never counts: the model has the same size and place with it or without it.
 *
 * The earlier rule framed the model in the SAFE RECT, the part of the window the chrome
 * leaves free (mvbrowser::chrome_content_area: under the top bar, above the bottom dock in
 * portrait / left of the right rail in landscape), so that no flat chrome covered content
 * standing in front of the glass. It is kept for comparison behind one knob, read once per
 * run: DXR_MODELVIEWER_FIT_SAFE_AREA=1 (Android: `setprop debug.dxr.mv.fit_safe_area 1`).
 * SafeAreaFrom() is the one switch: every leg passes it the chrome's rect and frames
 * against what comes back. With the whole window everything below is the identity (scale
 * 1, offset 0); with the knob on:
 *
 *     viewport  = safe.w x safe.h                (the fit's input: only its aspect counts)
 *     vH        = fit(safe) x window.h / safe.h  (the rig's vH still spans the WINDOW)
 *     offset    = (safe centre - window centre) in locate units, display plane only:
 *                 dx = (cx - 0.5) x vH x aspect,  dy = -(cy - 0.5) x vH
 *
 * The offset is a display-space XY translation applied to the scene transform AFTER
 * everything else (sceneXf[12], sceneXf[13]); z is untouched, so the screen-plane rule
 * (model_orbit.h: ~1/3 of the depth in front of the glass) and every depth decision are
 * the same under both rules. The pivot, the zoom and the turn all happen about the centre
 * of the rect (the window's centre by default).
 *
 * The safe rect is the chrome as LAID OUT, not as drawn: even with the knob on it does not
 * change when the chrome auto-hides. See-through has no chrome and an undock launch
 * (Windows `--rect`) has to match the page tile it came from: both are the whole window
 * under either rule.
 */
#pragma once

#include <cmath>
#include <cstdlib>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace modelviewer {

//! Fractions of the window, y down.
struct SafeArea
{
	float x0 = 0.0f, y0 = 0.0f, x1 = 1.0f, y1 = 1.0f;

	bool
	Valid() const
	{
		return x1 - x0 > 0.05f && y1 - y0 > 0.05f;
	}
	bool
	Full() const
	{
		return x0 <= 0.0f && y0 <= 0.0f && x1 >= 1.0f && y1 >= 1.0f;
	}
	bool
	Differs(const SafeArea &o, float eps = 0.002f) const
	{
		return std::fabs(x0 - o.x0) > eps || std::fabs(y0 - o.y0) > eps || std::fabs(x1 - o.x1) > eps ||
		       std::fabs(y1 - o.y1) > eps;
	}
};

//! DXR_MODELVIEWER_FIT_SAFE_AREA / debug.dxr.mv.fit_safe_area: only "1" brings back framing
//! in the rect the chrome leaves; anything else, including unset, is the whole window.
inline bool
FitSafeAreaEnabled(const char *value)
{
	return value != nullptr && value[0] == '1' && value[1] == '\0';
}

//! The knob as set for this process, read once (an APK has no environment, so Android reads
//! the system property; set it, then restart the app).
inline bool
FitSafeAreaKnob()
{
	static const bool on = [] {
#if defined(__ANDROID__)
		char prop[PROP_VALUE_MAX] = {};
		if (__system_property_get("debug.dxr.mv.fit_safe_area", prop) > 0) return FitSafeAreaEnabled(prop);
#endif
		return FitSafeAreaEnabled(std::getenv("DXR_MODELVIEWER_FIT_SAFE_AREA"));
	}();
	return on;
}

//! The rect the model is framed in. `f` = mvbrowser::chrome_content_area's out[4]. The whole
//! window unless `fitSafeArea`; then `f`, with anything degenerate the whole window too.
inline SafeArea
SafeAreaFrom(const float f[4], bool fitSafeArea = FitSafeAreaKnob())
{
	if (!fitSafeArea) return SafeArea{};
	SafeArea a{f[0], f[1], f[2], f[3]};
	return a.Valid() ? a : SafeArea{};
}

//! The viewport the fit frames against: the window's (any unit) scaled to the safe rect.
inline void
SafeViewport(const SafeArea &a, float &w, float &h)
{
	if (!a.Valid()) return;
	w *= a.x1 - a.x0;
	h *= a.y1 - a.y0;
}

//! The fit ran on the safe rect: its vH spans the safe height, the rig's the window's.
inline float
SafeVHeightScale(const SafeArea &a)
{
	return a.Valid() ? 1.0f / (a.y1 - a.y0) : 1.0f;
}

//! The display-plane offset (locate units) that centres the model in the safe rect.
//! `rigVH` = the rig's virtual display height this frame, `aspect` = window w / h.
inline void
SafeOffset(const SafeArea &a, float rigVH, float aspect, float &dx, float &dy)
{
	dx = dy = 0.0f;
	if (!a.Valid() || !(rigVH > 0.0f) || !(aspect > 0.0f)) return;
	dx = ((a.x0 + a.x1) * 0.5f - 0.5f) * rigVH * aspect;
	dy = -((a.y0 + a.y1) * 0.5f - 0.5f) * rigVH;
}

//! Adds the offset to a column-major scene transform (model_orbit.h BuildSceneTransform).
inline void
ApplySafeOffset(float sceneXf[16], float dx, float dy)
{
	sceneXf[12] += dx;
	sceneXf[13] += dy;
}

// ── Room for the look-around: the fit checked through the LOCATED views ────
//
// The fit (model_fit.h) sizes the model's extent at the display plane, assuming the rig's
// vH spans the window and the eye sits on its axis. Neither holds in general: the runtime
// maps vH through its own metres-to-virtual scale (on a window smaller than the display it
// can span less than the window, which magnifies the model), the tracked eye is wherever
// the viewer is (the macOS sim display's nominal eye sits 0.1 m above the panel centre; a
// viewer sitting high on a real panel does the same), and ~1/3 of the model's depth stands
// in front of the glass, magnified. The result was a model whose display-plane extent fit
// the safe rect but whose projected base fell under the bottom bar or the window edge.
//
// So once the views are located at the opening pose, every corner of the model's box is
// projected onto the canvas through each view's eye, and through that eye moved by
// +-kLookTan x its distance in x and y (a viewer moving about), and the model is shrunk
// just enough that all of them land inside the safe part of the canvas. The canvas rect is
// read off the located view itself (eye + asymmetric FOV, on the display plane), so the
// check is exact whatever the runtime's scale or the eye's position. Because the eyes and
// the canvas both scale with vH, shrinking the scene by s is the same picture as growing
// vH by 1/s; LookAroundScale() returns s (<= 1).

//! Half-angle (tan) of the head movement allowed around each located eye: ~+-8.5 deg.
inline constexpr float kLookTan = 0.15f;

//! One located view: eye position and FOV tangents (left/down negative), locate space,
//! looking down -z at a display plane at z = planeZ.
struct LocatedView
{
	float eye[3] = {0.0f, 0.0f, 1.0f};
	float tanL = -0.5f, tanR = 0.5f, tanD = -0.5f, tanU = 0.5f;
};

//! True when point p (locate space) projects inside the safe part of view v's canvas from
//! the eye moved by (ox, oy).
inline bool
ProjectsInside(const LocatedView &v, float planeZ, const SafeArea &a, const float p[3], float ox, float oy)
{
	const float d = v.eye[2] - planeZ;
	if (!(d > 0.0f)) return true;
	const float L = v.eye[0] + d * v.tanL, R = v.eye[0] + d * v.tanR;
	const float B = v.eye[1] + d * v.tanD, T = v.eye[1] + d * v.tanU;
	const float sx0 = L + a.x0 * (R - L), sx1 = L + a.x1 * (R - L);
	const float syT = T - a.y0 * (T - B), syB = T - a.y1 * (T - B);
	const float ex = v.eye[0] + ox, ey = v.eye[1] + oy, ez = v.eye[2];
	const float dz = ez - p[2];
	if (!(dz > 1e-4f * d)) return false;  // at or behind the eye
	const float t = (ez - planeZ) / dz;
	const float X = ex + (p[0] - ex) * t, Y = ey + (p[1] - ey) * t;
	const float eps = 1e-5f * (R - L);
	return X >= sx0 - eps && X <= sx1 + eps && Y >= syB - eps && Y <= syT + eps;
}

//! True when all 8 corners, scaled by s about the origin then moved by (offX, offY), project
//! inside the safe rect from every view and every head offset.
inline bool
CornersFit(const float corners[8][3], float s, float offX, float offY, const LocatedView *views, int viewCount,
           float planeZ, const SafeArea &a, float lookTan)
{
	for (int vi = 0; vi < viewCount; ++vi) {
		const LocatedView &v = views[vi];
		const float m = lookTan * (v.eye[2] - planeZ);
		const float offs[5][2] = {{0, 0}, {-m, 0}, {m, 0}, {0, -m}, {0, m}};
		for (int c = 0; c < 8; ++c) {
			const float p[3] = {corners[c][0] * s + offX, corners[c][1] * s + offY, corners[c][2] * s};
			for (const auto &o : offs)
				if (!ProjectsInside(v, planeZ, a, p, o[0], o[1])) return false;
		}
	}
	return true;
}

//! The scale s in (0, 1] to apply to the scene (equivalently vH /= s) so the box fits.
//! `corners` = the box's 8 corners in locate space WITHOUT the safe offset (offX, offY),
//! i.e. as the model transform places them at scale 1 about the display centre.
//! Returns 1 when it already fits or the inputs are degenerate.
inline float
LookAroundScale(const float corners[8][3], float offX, float offY, const LocatedView *views, int viewCount,
                float planeZ, const SafeArea &a, float lookTan = kLookTan)
{
	if (views == nullptr || viewCount <= 0 || !a.Valid()) return 1.0f;
	if (CornersFit(corners, 1.0f, offX, offY, views, viewCount, planeZ, a, lookTan)) return 1.0f;
	float lo = 0.05f, hi = 1.0f;  // lo fits (or is the floor), hi does not
	if (!CornersFit(corners, lo, offX, offY, views, viewCount, planeZ, a, lookTan)) return lo;
	for (int i = 0; i < 30; ++i) {
		const float mid = 0.5f * (lo + hi);
		if (CornersFit(corners, mid, offX, offY, views, viewCount, planeZ, a, lookTan)) lo = mid;
		else hi = mid;
	}
	return lo;
}

//! The opening size must not depend on where the viewer happens to sit when the model
//! loads, so the fit checks against the display's NOMINAL viewer (XR_DXR_display_info's
//! nominal viewing position), not the live located eye: two eyes +-kLookHalfIpdM about it,
//! each with the +-kLookTan allowance, looking at the window as if it were centred on the
//! display. The result is clamped to [kLookMinScale, 1]: never grows a model, and never
//! shrinks it by more than 15% (an extreme viewer may then clip slightly).
inline constexpr float kLookMinScale = 0.85f;
inline constexpr float kLookHalfIpdM = 0.032f;

//! `lo` / `hi` = the model's box at the opening pose in MODEL units: x, y about the pivot,
//! z in display depth (0 = the glass, + toward the viewer). `vh` = the window's vH (after
//! SafeVHeightScale), `aspect` = window w / h, `canvasHeightM` = the window's physical
//! height, `nominal` = the nominal viewer in display space (metres, about the display
//! centre). Returns the scale to apply (vH /= scale), in [kLookMinScale, 1]; 1 when any
//! input is missing (the caller then has no nominal viewer and skips the correction).
inline float
NominalLookAroundScale(const float lo[3], const float hi[3], float vh, float aspect, float canvasHeightM,
                       const float nominal[3], const SafeArea &a, float lookTan = kLookTan,
                       float minScale = kLookMinScale)
{
	if (!(vh > 0.0f) || !(aspect > 0.0f) || !(canvasHeightM > 0.0f) || !(nominal[2] > 0.0f) || !a.Valid())
		return 1.0f;
	const float m2v = vh / canvasHeightM;
	float corners[8][3];
	for (int c = 0; c < 8; ++c)
		for (int r = 0; r < 3; ++r) corners[c][r] = ((c >> r) & 1) ? hi[r] : lo[r];
	float offX = 0.0f, offY = 0.0f;
	SafeOffset(a, vh, aspect, offX, offY);
	const float W = aspect * vh, H = vh;
	LocatedView views[2];
	for (int i = 0; i < 2; ++i) {
		const float ex = (nominal[0] + (i ? kLookHalfIpdM : -kLookHalfIpdM)) * m2v;
		const float ey = nominal[1] * m2v, ez = nominal[2] * m2v;
		views[i].eye[0] = ex, views[i].eye[1] = ey, views[i].eye[2] = ez;
		views[i].tanL = (-0.5f * W - ex) / ez;
		views[i].tanR = (0.5f * W - ex) / ez;
		views[i].tanD = (-0.5f * H - ey) / ez;
		views[i].tanU = (0.5f * H - ey) / ez;
	}
	const float s = LookAroundScale(corners, offX, offY, views, 2, 0.0f, a, lookTan);
	return s < minScale ? minScale : (s > 1.0f ? 1.0f : s);
}

//! The per-leg call, at the fit's own call site. `boxCenter` / `boxExtent` = the model's
//! FULL box (model units), `pivot` = the fit centre, `restShift` = the screen-plane shift
//! at the opening pose (model_orbit.h ScreenPlaneShiftForTurn at identity), `vh` = the
//! window's vH, `aspect` = window w / h, `windowPx` / `displayPx` = window and display
//! heights in the same pixels, `displayHeightM` = the panel height. 1 when anything is
//! missing.
inline float
NominalLookAroundScaleForFit(const float boxCenter[3], const float boxExtent[3], const float pivot[3],
                             float restShift, float vh, float aspect, float windowPx, float displayPx,
                             float displayHeightM, const float nominal[3], const SafeArea &a)
{
	if (!(windowPx > 0.0f) || !(displayPx > 0.0f) || !(displayHeightM > 0.0f)) return 1.0f;
	float lo[3], hi[3];
	for (int i = 0; i < 3; ++i) {
		lo[i] = boxCenter[i] - 0.5f * boxExtent[i] - pivot[i];
		hi[i] = boxCenter[i] + 0.5f * boxExtent[i] - pivot[i];
	}
	lo[2] += restShift;
	hi[2] += restShift;
	return NominalLookAroundScale(lo, hi, vh, aspect, displayHeightM * windowPx / displayPx, nominal, a);
}

//! DXR_MODELVIEWER_LOOK_ROOM=0 (Android: debug.dxr.mv.lookroom 0) is the A/B switch back to
//! the display-plane-only fit; anything else, including unset, keeps the room.
inline bool
LookRoomEnabled(const char *value)
{
	return !(value != nullptr && value[0] == '0' && value[1] == '\0');
}

//! Eases the offset's centre toward a new safe rect (a refit, see-through) instead of
//! jumping: exponential, ~0.2 s to settle. Render thread.
struct SafeAreaGlide
{
	SafeArea cur;
	bool init = false;

	const SafeArea &
	Update(const SafeArea &target, float dt)
	{
		if (!init || !(dt > 0.0f)) {
			cur = target;
			init = true;
			return cur;
		}
		const float k = 1.0f - std::exp(-dt / 0.06f);
		cur.x0 += (target.x0 - cur.x0) * k;
		cur.y0 += (target.y0 - cur.y0) * k;
		cur.x1 += (target.x1 - cur.x1) * k;
		cur.y1 += (target.y1 - cur.y1) * k;
		return cur;
	}
};

} // namespace modelviewer
