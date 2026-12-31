// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Turntable orbit: the viewer's orbit state is a MODEL transform, not
 *         a camera move.
 *
 * On a 3D display the camera is the physical viewer. Orbiting the camera
 * around the model spins the whole world — the display plane, the
 * convergence distance, the rear depth budget and anything that lives in the
 * app's reference space (tracked hands) would all swing with it. So every leg
 * keeps its familiar orbit state — the point under the display centre `C`
 * (cameraPos: WASD, double-click focus, the animated anchor), the yaw / pitch
 * / roll `Q` (mouse drag, pinch drag, auto-orbit) and the zoom `sf`
 * (ViewParams::scaleFactor) — but interprets it as the transform that places
 * the model in front of a FIXED rig:
 *
 *     S = Scale(sf) · R(Q)⁻¹ · T(−C)          (model space → locate space)
 *
 * The rig declared through XR_DXR_view_rig is the identity pose at the locate
 * origin with the fit's virtualDisplayHeight — it never moves, never zooms —
 * and the model is drawn through S (ModelRenderer::setSceneTransform), which
 * the renderer applies to the model and its ray casts only; the hand overlay
 * is drawn in the locate space untouched.
 *
 * S reproduces the picture the old camera orbit produced exactly: yaw turns
 * the model about the world up axis through C, pitch about the display's
 * right axis, roll about the view axis, and zoom is a uniform scale about C,
 * so C stays on the convergence plane. Keys, mouse, touch and hands all feed
 * the same state and therefore agree by construction.
 *
 * SCREEN-PLANE SLIDE (robust framing). C is the turn PIVOT, but the depth put
 * on the glass is a separate one, so S carries one more display-space term:
 *
 *     S = T(0, 0, sf · shift) · Scale(sf) · R(Q)⁻¹ · T(−C)
 *
 * The slide is applied AFTER the rotation, along the view axis, and scales
 * with zoom, so the screen plane holds under zoom while the model still turns
 * about its median.
 *
 * THE RULE: A THIRD OF THE DEPTH IN FRONT, AT EVERY ORIENTATION. `shift`
 * follows the turn (ScreenPlane below). With d = the view axis toward the
 * viewer in model space (ViewAxisInModel), the depths of the model's surface
 * samples about the pivot are z_i = (p_i − C) · d, and
 *
 *     lo, hi = 5th, 95th percentile of z
 *     shift  = −(hi − (hi − lo) / 3)
 *
 * It is measured on the samples, not on a box: the pivot is the surface
 * median, which is not the middle of the depth range on a lopsided model (a
 * character with a long tail), and no per-axis box describes a tail at an
 * oblique angle. The maths is displayxr-common's
 * dxr::RobustScreenPlaneShiftForView (robust_frame.h), the rule shared with
 * the web SDK; the points are ModelRenderer::getDepthPoints().
 *
 * The user can change both halves of that rule (depth_settings.h): the share in front,
 * and whether it holds at every orientation or only seen from the front, in which case the
 * slide of the front view stays while the model turns. ScreenPlane::glide() eases to a
 * changed setting instead of jumping.
 */
#pragma once

#include <openxr/openxr.h>

#include "robust_frame.h"  // displayxr-common: dxr::RobustScreenPlaneShiftForView

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <vector>

namespace modelviewer {

//! The fixed rig every leg declares: identity at the locate origin.
inline XrPosef OrbitRigPose() { return {{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}}; }

//! Column-major S = T(0,0,sf·screenPlaneShift) · Scale(sf) ·
//! R(orbit.orientation)⁻¹ · T(−orbit.position). `screenPlaneShift` = 0 is the
//! pre-#192 transform, bit for bit.
inline void BuildSceneTransform(float out[16], const XrPosef& orbit, float scale,
                                float screenPlaneShift = 0.f) {
    const XrQuaternionf& q = orbit.orientation;
    // Rotation matrix of q (column-major), then transpose it for the inverse.
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    // R(q) rows (r[row][col]); R⁻¹ = Rᵀ so Rinv[row][col] = R[col][row].
    const float r00 = 1.f - 2.f * (yy + zz), r01 = 2.f * (xy - wz),       r02 = 2.f * (xz + wy);
    const float r10 = 2.f * (xy + wz),       r11 = 1.f - 2.f * (xx + zz), r12 = 2.f * (yz - wx);
    const float r20 = 2.f * (xz - wy),       r21 = 2.f * (yz + wx),       r22 = 1.f - 2.f * (xx + yy);
    // M = s · Rᵀ ; t = −M · C.
    const float s = scale > 0.f ? scale : 1.f;
    const float m00 = s * r00, m01 = s * r10, m02 = s * r20;
    const float m10 = s * r01, m11 = s * r11, m12 = s * r21;
    const float m20 = s * r02, m21 = s * r12, m22 = s * r22;
    const float cx = orbit.position.x, cy = orbit.position.y, cz = orbit.position.z;
    // Column-major: out[col*4 + row].
    out[0] = m00; out[1] = m10; out[2] = m20; out[3] = 0.f;
    out[4] = m01; out[5] = m11; out[6] = m21; out[7] = 0.f;
    out[8] = m02; out[9] = m12; out[10] = m22; out[11] = 0.f;
    out[12] = -(m00 * cx + m01 * cy + m02 * cz);
    out[13] = -(m10 * cx + m11 * cy + m12 * cz);
    out[14] = -(m20 * cx + m21 * cy + m22 * cz) + s * screenPlaneShift;
    out[15] = 1.f;
}

//! The view axis (toward the viewer) in model space at orbit orientation `q`:
//! the display z of a model point p about the pivot is dot(p, axis).
inline void ViewAxisInModel(const XrQuaternionf& q, float axis[3]) {
    axis[0] = 2.f * (q.x * q.z + q.w * q.y);
    axis[1] = 2.f * (q.y * q.z - q.w * q.x);
    axis[2] = 1.f - 2.f * (q.x * q.x + q.y * q.y);
}

//! `DXR_MODELVIEWER_SHIFT_ANGLE` (Android `debug.dxr.mv.shift_angle`): the
//! share of the depth in front of the glass, a third by default; `off` or a
//! negative value restores the slide fixed at load. Returns < 0 for off.
inline float DepthFrontFromString(const char* value) {
    if (value == nullptr || value[0] == '\0') return dxr::kRobustDepthFront;
    if (value[0] == 'o' || value[0] == 'O' || value[0] == '-') return -1.f;
    char* end = nullptr;
    const float front = std::strtof(value, &end);
    return (end == value) ? dxr::kRobustDepthFront : front;
}

//! The screen plane of the loaded model: BuildSceneTransform's
//! `screenPlaneShift` for the current orientation (the rule in the file
//! comment). Set once per load; shiftFor() measures again only when the view
//! axis changes and never allocates. Not synchronised.
class ScreenPlane {
public:
    //! `points` = ModelRenderer::getDepthPoints(), `pivot` = the
    //! getCenteringFrame pivot in the same (bind pose) space. An animated
    //! model's pivot follows its skeleton afterwards, but the points stay
    //! relative to this one. `front` = the share in front of the glass.
    //! No points (box framing, no surface stats) or front < 0: every
    //! orientation gets `fixedShift`, the slide fixed at load.
    void set(const std::vector<float>& points, const float pivot[3], float front, float fixedShift) {
        points_ = points;
        for (int i = 0; i < 3; ++i) pivot_[i] = pivot[i];
        front_ = front;
        if (user_ && front >= 0.f) front_ = userFront_;
        fixedShift_ = fixedShift;
        measured_ = false;
    }
    //! The user's choice (depth_settings.h): the share in front, and whether it holds at
    //! every orientation (`follow`) or only seen from the front. Once a frame, before
    //! shiftFor(); eases over about a quarter of a second. The first call, and the next
    //! set(), take it at once. A leg whose share is forced by DXR_MODELVIEWER_SHIFT_ANGLE
    //! does not call this.
    void glide(float front, bool follow, float dt) {
        const float turn = follow ? 1.f : 0.f;
        if (!user_) {
            user_ = true;
            turn_ = turn;
            if (front_ >= 0.f) front_ = front;
            measured_ = false;
        }
        userFront_ = front;
        const float k = 1.f - std::exp(-(dt > 0.f ? dt : 0.f) / 0.07f);
        if (front_ >= 0.f) ease(front_, front, k);
        ease(turn_, turn, k);
    }
    //! The slide fixed at load, at every orientation.
    void setFixed(float fixedShift) {
        points_.clear();
        front_ = -1.f;
        fixedShift_ = fixedShift;
        measured_ = false;
    }
    bool followsTurn() const { return front_ >= 0.f && points_.size() >= 3; }

    float shiftFor(const XrQuaternionf& q) {
        float axis[3];
        ViewAxisInModel(q, axis);
        return shiftForAxis(axis);
    }
    float shiftForAxis(const float axis[3]) {
        if (!followsTurn()) return fixedShift_;
        if (!measured_ || axis[0] != axis_[0] || axis[1] != axis_[1] || axis[2] != axis_[2]) {
            static const float kFrontView[3] = {0.f, 0.f, 1.f};
            shift_ = turn_ > 0.f ? measure(axis) : 0.f;
            if (turn_ < 1.f) shift_ = turn_ * shift_ + (1.f - turn_) * measure(kFrontView);
            for (int i = 0; i < 3; ++i) axis_[i] = axis[i];
            measured_ = true;
        }
        return shift_;
    }

private:
    float measure(const float axis[3]) const {
        return dxr::RobustScreenPlaneShiftForView(points_.data(), points_.size() / 3, pivot_, axis, front_);
    }
    void ease(float& v, float to, float k) {
        if (v == to) return;
        v += (to - v) * k;
        if (std::fabs(to - v) < 1e-3f) v = to;
        measured_ = false;
    }

    std::vector<float> points_;
    float pivot_[3] = {0.f, 0.f, 0.f};
    float front_ = -1.f;
    float fixedShift_ = 0.f;
    float axis_[3] = {0.f, 0.f, 0.f};
    float shift_ = 0.f;
    bool measured_ = false;
    bool user_ = false;        // glide() was called: the user's settings hold
    float userFront_ = 0.f;
    float turn_ = 1.f;         // 1: the share holds at every orientation, 0: only seen from the front
};

} // namespace modelviewer
