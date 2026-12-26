// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The viewer's load-time framing rule, kept in step with the WEB rule.
 *
 * `dxr::AutoFitVHeight` (displayxr-common) frames an asset so neither rendered
 * axis exceeds `fill` of the viewport, using the AABB's WIDTH as the
 * horizontal extent. That is the right rule for a static, face-on subject and
 * it is what this viewer used through v0.27.0.
 *
 * It is NOT the rule the page uses, and the page is the reference whenever a
 * model is UNDOCKED: the storefront lifts a product out of its tile into this
 * viewer at the tile's own pixel rect and sends no `--vh`, so the two framings
 * have to agree or the product visibly changes size as it leaves the page.
 * The web rule is `SceneViewer.fitTo` in the inline3d SDK, with the defaults
 * `addModel` passes (`fit:'contain'`, `margin:0.8`, `fitSweep:true`,
 * `depthLimit:4.0`):
 *
 *     vW    = vH * aspect
 *     horiz = hypot(extentX, extentZ)               // fitSweep
 *     s     = min(margin*vH / extentY,              // height cap
 *                 margin*vW / horiz,                // swept-width cap
 *                 depthLimit*vH / extentZ)          // depth backstop
 *
 * Two differences from `AutoFitVHeight`, both of which only bite on a DEEP
 * subject — which is why a bottle undocked at the right size and a backpack
 * did not:
 *
 *  1. THE HORIZONTAL EXTENT IS THE SWEPT DIAGONAL, NOT THE WIDTH. Both the
 *     page and this viewer turntable the subject about Y, which swings DEPTH
 *     into the horizontal, so a subject fitted to its face-on width overflows
 *     the tile the moment it turns. `hypot(W, D)` bounds every yaw. A subject
 *     with D <= W is unaffected in practice (the height cap still binds);
 *     a deep one is framed SMALLER by the page than by the old rule here,
 *     i.e. the undocked copy came out larger than the tile it left.
 *
 *  2. A DEPTH BACKSTOP. Something pathologically deep is scaled down so its
 *     total depth stays within `depthLimit` display heights, rather than
 *     pushing a metre of virtual space through the glass.
 *
 * Expressed as the rig vHeight this app actually sets (rendered height
 * fraction = extentY / vHeight, and `s = vH / vHeight` above), the whole rule
 * is vH-independent:
 *
 *     vHeight = max(extentY / fill,
 *                   hypot(extentX, extentZ) / (fill * aspect),
 *                   extentZ / depthLimit)
 *
 * The first two terms are exactly `dxr::AutoFitVHeight` with the swept extent
 * passed as its width, so this composes the shared helper rather than
 * re-deriving it. `--vh` still overrides the result: the caller asserting a
 * scale outranks a guess.
 *
 * WHAT GOES IN: ROBUST CENTRING, NOT THE BOUNDING BOX (#192, the default on
 * every leg). The box does three jobs and one thin outlier (a tail, an
 * antenna, a strap) skews all three, so the centre and the extents handed to
 * the rule above come from an AREA-WEIGHTED sample of the surface instead
 * (displayxr-common's `dxr::RobustFrameSampler`, `robust_frame.h`; computed at
 * load by `ModelRenderer::getCenteringFrame`):
 *
 *     pivot        = (area-weighted median x, box centre y, area-weighted
 *                    median z): what the turntable turns about
 *     screen plane = a third of the 5th..95th-percentile depth range in front
 *                    of the glass, measured along the view axis at the CURRENT
 *                    orientation, applied as a SEPARATE display-space slide x
 *                    fit x zoom (model_orbit.h), so it holds under zoom and the
 *                    model still turns about its median
 *     extent       = per-axis 1st..99th percentile, but never so small that
 *                    the FULL box, measured about the pivot, exceeds 90% of
 *                    the viewport (dxr::RobustFitExtent)
 *
 * The swept width and the depth backstop then apply to those extents as
 * before. This mirrors the web SDK's `addModel` robust framing
 * (displayxr-web#327 / #330, `fitTo(center, extent, { screenPlaneZ })`) for
 * the same undocking reason: the page and this viewer must agree on the pivot
 * and the screen plane as well as the size.
 * `DXR_MODELVIEWER_CENTER=box` (Android: `setprop debug.dxr.mv.center box`)
 * restores the box centre and the full box extent; `--vh` still overrides the
 * scale under either rule.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>

#include "auto_fit.h"  // dxr::AutoFitVHeight / dxr::kAutoFitDefaultFill

namespace modelviewer {

//! Backstop on total subject depth, in display heights. Mirrors the inline3d
//! SDK's `DEFAULT_DEPTH_LIMIT` (SceneViewer `depthLimit`). Rarely binds —
//! depth placement is a z decision, not a scale one.
inline constexpr float kFitDepthLimit = 4.0f;

//! The horizontal extent the fit frames against: the box's horizontal
//! DIAGONAL, which bounds the subject's silhouette at every yaw. Pass
//! `extentX` and `extentZ` (FULL sizes, not half-extents).
inline float
SweptHorizontalExtent(float extentX, float extentZ)
{
	if (!(extentX > 0.0f)) {
		return (extentZ > 0.0f) ? extentZ : 0.0f;
	}
	if (!(extentZ > 0.0f)) {
		return extentX;
	}
	return std::sqrt(extentX * extentX + extentZ * extentZ);
}

//! The same rule from the CACHED content half — the swept horizontal extent,
//! the height, and the depth — so a viewport change re-derives the base
//! without re-measuring the scene.
inline float
FitVHeightFromCached(float sweptW,
                     float extentH,
                     float extentD,
                     float viewportW,
                     float viewportH,
                     float fill = dxr::kAutoFitDefaultFill)
{
	float vh = dxr::AutoFitVHeight(sweptW, extentH, viewportW, viewportH, fill);
	if (!(vh > 0.0f)) {
		return 0.0f;
	}
	if (extentD > 0.0f) {
		const float vhForDepth = extentD / kFitDepthLimit;
		if (vhForDepth > vh) {
			vh = vhForDepth;
		}
	}
	return vh;
}

//! Rig vHeight framing an asset of world-space size extent[3] (FULL sizes)
//! inside a viewport of viewportW x viewportH, under the page's rule. Only the
//! viewport's ASPECT matters, so metres and pixels mix. Returns 0.0f when no
//! fit is computable, exactly like `dxr::AutoFitVHeight` — callers keep their
//! `if (!(vh > 1e-3f)) vh = fallback;` guard.
//!
//! `outSweptW` (optional) receives the swept horizontal extent, so a caller
//! that caches the CONTENT half of the fit for a viewport-change refit caches
//! the same number this used.
inline float
FitVHeight(const float extent[3],
           float viewportW,
           float viewportH,
           float *outSweptW = nullptr,
           float fill = dxr::kAutoFitDefaultFill)
{
	const float sweptW = SweptHorizontalExtent(extent[0], extent[2]);
	if (outSweptW != nullptr) {
		*outSweptW = sweptW;
	}
	return FitVHeightFromCached(sweptW, extent[1], extent[2], viewportW, viewportH, fill);
}

//! Load-time centring rule (#192). Robust is the default everywhere; Box is
//! the pre-#192 rule (box centre on the screen plane, full box extent).
enum class Centering
{
	Robust,
	Box,
};

//! Parse the DXR_MODELVIEWER_CENTER value (or the Android property): "box"
//! selects Box; anything else, including unset, is Robust.
inline Centering
CenteringFromString(const char *value)
{
	return (value != nullptr && std::strcmp(value, "box") == 0) ? Centering::Box : Centering::Robust;
}

//! Apply the centring rule to the box centre/extent a leg just read from
//! `getRobustSceneBounds`. Under Robust (and when the renderer has surface
//! stats) `center` becomes the PIVOT and `extent` the guarded robust extent
//! from `getCenteringFrame(fill, ...)`; `outScreenPlaneShift` receives
//! pivot.z - p75 (model units: the slide fixed at load, which puts the
//! 75th-percentile depth on the glass; model_orbit.h's ScreenPlane uses it only
//! when it does not follow the turn); `outDelta` receives (pivot - box centre): a leg that re-centres
//! on the animated skeleton every frame adds it to that anchor, so the robust
//! frame holds while the model moves. Otherwise (Box, or no stats) nothing
//! changes and both outputs are zero: the box centre on the glass, exactly the
//! pre-#192 rule. Returns a label for the log line.
template <typename Renderer>
inline const char *
ApplyCentering(const Renderer &renderer,
               Centering mode,
               float fill,
               float center[3],
               float extent[3],
               float outDelta[3],
               float *outScreenPlaneShift)
{
	outDelta[0] = outDelta[1] = outDelta[2] = 0.0f;
	*outScreenPlaneShift = 0.0f;
	if (mode == Centering::Box) {
		return "box (DXR_MODELVIEWER_CENTER=box)";
	}
	float pivot[3], rext[3], zdp = 0.0f;
	if (!renderer.getCenteringFrame(fill, pivot, rext, &zdp)) {
		return "box (no surface stats)";
	}
	for (int i = 0; i < 3; ++i) {
		outDelta[i] = pivot[i] - center[i];
		center[i] = pivot[i];
		extent[i] = rext[i];
	}
	*outScreenPlaneShift = pivot[2] - zdp;
	return "robust";
}

//! Which cap bound the fit, for logging. Mirrors the branch order above.
inline const char *
FitBoundBy(float sweptW, float extentH, float extentD, float aspect, float fill = dxr::kAutoFitDefaultFill)
{
	if (!(aspect > 0.0f)) {
		return "height (no viewport)";
	}
	const float vhH = extentH / fill;
	const float vhW = sweptW / (fill * aspect);
	const float vhD = extentD / kFitDepthLimit;
	if (vhD > vhH && vhD > vhW) {
		return "depth";
	}
	return (vhW > vhH) ? "swept-width" : "height";
}

// ── The portrait rule ──────────────────────────────────────────────────────
//
// On a PORTRAIT canvas the web rule above frames almost everything small. Its
// width cap is the box DIAGONAL hypot(W, D) at 80%, and a portrait canvas is
// narrow, so the width cap binds for nearly every model and the height cap
// never does: on a 1080x2400 phone the Damaged Helmet filled 54% of the width
// and 24% of the height. Only a model much taller than it is wide (Cesium Man)
// escaped. Two things are wrong with that cap on a narrow canvas:
//
//  1. The diagonal is the worst case for a BOX. What a turntable actually
//     sweeps is twice the model's horizontal radius about the pivot, which is
//     smaller for anything rounder than a box (the helmet: farthest vertex
//     1.05 from the pivot, half-diagonal 1.26).
//  2. It frames the worst angle at 80%, so the opening pose -- what the user
//     sees first -- is smaller still.
//
// So, for portrait, the limiting dimension (the width) is filled by the
// OPENING pose, and the turn only has to stay on the canvas:
//
//     vHeight = max(extentH / fill,                      // height cap, as before
//                   restW   / (fill * aspect),           // opening-pose width at `fill`
//                   turnW   / aspect,                    // the turn stays on the canvas
//                   extentD / depthLimit)                // depth backstop, as before
//     turnW   = max(2 r99 / 0.9, 2 rMax / 1.0)
//
// r99 is the 99th percentile (by surface area) of the horizontal distance from
// the pivot and rMax the farthest vertex (swept over the clip for an animated
// model): 99% of the surface stays inside 90% of the width at every angle, and
// no vertex ever leaves the canvas. The screen plane and the depth budget are
// untouched (model_orbit.h: ~1/3 of the depth in front of the glass, 2/3
// behind, at every angle).
//
// LANDSCAPE IS UNCHANGED, bit for bit: the portrait rule fades in only below
// aspect 1 (fully on at 0.75 and below; a linear blend between), and it can
// only make a model LARGER than the web rule would (the result is clamped to
// the web rule's vHeight). A window dragged through square therefore never
// jumps. Windows keeps the pure web rule for an UNDOCK launch (`--rect`): the
// page tile frames with the web rule and the undocked copy has to match it.

//! Aspect at or above which the web rule holds exactly.
inline constexpr float kPortraitAspectFrom = 1.0f;
//! Aspect at or below which the portrait rule holds fully.
inline constexpr float kPortraitAspectFull = 0.75f;
//! 99% of the surface stays inside this fraction of the width as it turns.
inline constexpr float kTurnBulkFill = 0.9f;
//! No vertex leaves this fraction of the width as it turns.
inline constexpr float kTurnHullFill = 1.0f;

//! 0 = the web rule, 1 = the portrait rule, linear in between.
inline float
PortraitWeight(float aspect)
{
	if (!(aspect > 0.0f) || aspect >= kPortraitAspectFrom) {
		return 0.0f;
	}
	if (aspect <= kPortraitAspectFull) {
		return 1.0f;
	}
	return (kPortraitAspectFrom - aspect) / (kPortraitAspectFrom - kPortraitAspectFull);
}

//! Canvas width (model units) the model needs as it turns about the pivot,
//! from its turn radii (ModelRenderer::getTurnRadii). 0 = unknown.
inline float
TurnSweptWidth(float r99, float rMax)
{
	const float bulk = (r99 > 0.0f) ? 2.0f * r99 / kTurnBulkFill : 0.0f;
	const float hull = (rMax > 0.0f) ? 2.0f * rMax / kTurnHullFill : 0.0f;
	return (std::max)(bulk, hull);
}

//! The farthest-vertex turn radius once an animated model's clip has been
//! swept (ModelRenderer::recomputeAnimatedBounds). `restRMax` is the exact
//! all-vertex maximum at the rest pose, `clipRMax` the maximum over the clip
//! samples. A FULL sweep saw every vertex at every sample and replaces the
//! rest pose, as the swept box replaces the bind box. A SUBSAMPLED sweep
//! (dense meshes skip indices) is only a lower bound, so the rest-pose maximum
//! is kept as well. Never below `r99`.
inline float
FoldClipTurnRMax(float restRMax, float clipRMax, float r99, bool subsampled)
{
	const float r = subsampled ? (std::max)(clipRMax, restRMax) : clipRMax;
	return (std::max)(r, r99);
}

//! Growth cap of AnimatedFramingAxis: the framing box holds at most this
//! multiple of the median pose's half-extent.
constexpr float kAnimBoxGrowCap = 1.10f;

//! One axis of an animated model's framing box (ModelRenderer::
//! recomputeAnimatedBounds), from the clip's per-sample boxes `sMin`/`sMax`
//! (n samples) and their union `uMin`/`uMax`. The swept union alone frames
//! the pose the model is in for a moment: a character that flies up for 3 s of
//! an 18.6 s clip got its centre lifted 0.59 above its rest-pose centre, and
//! sat low on screen for the whole idle. So: c = the MEDIAN of the per-sample
//! box centres (the pose the model holds most of the time), hMed = the median
//! of the per-sample half-extents about c. When the swept motion about c stays
//! within kAnimBoxGrowCap x hMed (a walk or idle in place), the union is kept
//! unchanged; otherwise the box is c +- kAnimBoxGrowCap x hMed, and the brief
//! excursion may leave the safe area a little. The median pose always fits.
//! Returns true when the axis was capped. `scratch` holds n floats.
inline bool
AnimatedFramingAxis(const float *sMin, const float *sMax, size_t n, float uMin, float uMax, float *scratch,
                    float *outMin, float *outMax)
{
	*outMin = uMin;
	*outMax = uMax;
	if (n == 0) return false;
	for (size_t k = 0; k < n; ++k) scratch[k] = 0.5f * (sMin[k] + sMax[k]);
	std::nth_element(scratch, scratch + n / 2, scratch + n);
	const float c = scratch[n / 2];
	for (size_t k = 0; k < n; ++k) scratch[k] = (std::max)(sMax[k] - c, c - sMin[k]);
	std::nth_element(scratch, scratch + n / 2, scratch + n);
	const float h = kAnimBoxGrowCap * scratch[n / 2];
	if (!((std::max)(uMax - c, c - uMin) > h)) return false;
	*outMin = c - h;
	*outMax = c + h;
	return true;
}

//! The CONTENT half of the fit, cached per model so a viewport change
//! re-derives the base without re-measuring.
struct FitContent
{
	float restW = 0.0f;   //!< fit extent x: the width at the opening pose
	float sweptW = 0.0f;  //!< hypot(fit extent x, z): the web rule's horizontal extent
	float turnW = 0.0f;   //!< TurnSweptWidth(): the width the turn needs (0 = unknown)
	float extentH = 0.0f; //!< fit extent y
	float extentD = 0.0f; //!< fit extent z (depth backstop)
};

//! FitContent from the fit extent (FULL sizes) and the turn radii (0, 0 when
//! the renderer has none: the portrait rule then keeps the web rule's width).
inline FitContent
MakeFitContent(const float extent[3], float r99, float rMax)
{
	FitContent c;
	c.restW = extent[0] > 0.0f ? extent[0] : 0.0f;
	c.sweptW = SweptHorizontalExtent(extent[0], extent[2]);
	c.turnW = TurnSweptWidth(r99, rMax);
	c.extentH = extent[1];
	c.extentD = extent[2];
	return c;
}

//! The viewer's framing rule: the web rule (FitVHeightFromCached) on a
//! landscape or square canvas, the portrait rule above blended in below aspect
//! 1. `portrait = false` forces the web rule everywhere (an undock launch).
inline float
FitVHeightContent(const FitContent &c,
                  float viewportW,
                  float viewportH,
                  float fill = dxr::kAutoFitDefaultFill,
                  bool portrait = true)
{
	const float web = FitVHeightFromCached(c.sweptW, c.extentH, c.extentD, viewportW, viewportH, fill);
	if (!portrait || !(web > 0.0f) || !(viewportW > 0.0f) || !(viewportH > 0.0f) || !(fill > 0.0f)) {
		return web;
	}
	const float aspect = viewportW / viewportH;
	const float t = PortraitWeight(aspect);
	if (t <= 0.0f || !(c.restW > 0.0f)) {
		return web;
	}
	float vh = c.extentH / fill;
	vh = (std::max)(vh, c.restW / (fill * aspect));
	vh = (std::max)(vh, (c.turnW > 0.0f) ? c.turnW / aspect : c.sweptW / (fill * aspect));
	if (c.extentD > 0.0f) {
		vh = (std::max)(vh, c.extentD / kFitDepthLimit);
	}
	vh = (std::min)(vh, web);
	return web + t * (vh - web);
}

//! Which term bound FitVHeightContent, for logging.
inline const char *
FitBoundByContent(const FitContent &c, float aspect, float fill = dxr::kAutoFitDefaultFill, bool portrait = true)
{
	const float t = portrait ? PortraitWeight(aspect) : 0.0f;
	if (t <= 0.0f || !(c.restW > 0.0f) || !(fill > 0.0f)) {
		return FitBoundBy(c.sweptW, c.extentH, c.extentD, aspect, fill);
	}
	const float vhH = c.extentH / fill;
	const float vhR = c.restW / (fill * aspect);
	const float vhT = (c.turnW > 0.0f) ? c.turnW / aspect : c.sweptW / (fill * aspect);
	const float vhD = c.extentD / kFitDepthLimit;
	const char *term = (vhD > vhH && vhD > vhR && vhD > vhT) ? "depth"
	                   : (vhT > vhH && vhT > vhR)             ? "turn width"
	                   : (vhR > vhH)                          ? "opening width"
	                                                          : "height";
	return t < 1.0f ? (term[0] == 'd' ? "portrait blend: depth"
	                   : term[0] == 't' ? "portrait blend: turn width"
	                   : term[0] == 'o' ? "portrait blend: opening width"
	                                    : "portrait blend: height")
	                : (term[0] == 'd' ? "portrait: depth"
	                   : term[0] == 't' ? "portrait: turn width"
	                   : term[0] == 'o' ? "portrait: opening width"
	                                    : "portrait: height");
}

} // namespace modelviewer
