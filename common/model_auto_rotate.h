// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Auto-rotate (the idle turntable) default for a freshly loaded model.
 *
 * The rule (David, 2026-12-18), one place for every leg:
 *
 *  - A model WITH animation clips opens with auto-rotate OFF. The clip is the
 *    motion; turning the model while it animates is harder to read on a 3D
 *    display.
 *  - A STATIC model keeps the old behaviour: auto-rotate ON, the turntable
 *    starts after the idle countdown.
 *  - The dock's Auto-rotate button (M on desktop) toggles it either way, and
 *    the user's choice then holds for that model: a view reset (Space, the
 *    idle reset) keeps it, only loading another model re-applies this rule.
 *  - DXR_MODELVIEWER_DETERMINISTIC (where a leg honours it) pins it off for
 *    every model, as before.
 *
 * Every leg calls this once per load, where the new model becomes current,
 * and stores the result as BOTH the live auto-rotate state and the per-model
 * choice that a reset restores. The HUD's "Auto-rotate on/off" chip reads the
 * live state, so it always names what the turntable will do.
 */

#pragma once

namespace modelviewer {

//! Auto-rotate state a model opens with (see the file comment).
inline bool AutoRotateAtLoad(bool hasAnimations, bool deterministic) {
    return !deterministic && !hasAnimations;
}

}  // namespace modelviewer
