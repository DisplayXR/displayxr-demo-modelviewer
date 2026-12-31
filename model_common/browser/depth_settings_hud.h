// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// depth_settings_hud: common/depth_settings.h as rows of the viewer chrome's More sheet.
#pragma once

#include "browser_hud.h"
#include "depth_settings.h"

namespace mvbrowser {

// `display_rig`: false on the camera rig, whose depth has its own scale: no 3D depth row.
// `front`: false where the share in front cannot be changed (forced by
// DXR_MODELVIEWER_SHIFT_ANGLE): neither of its rows.
inline void
fill_depth_state(ViewerState &v, const modelviewer::DepthSettings &s, bool display_rig, bool front)
{
	if (display_rig) {
		v.depth = s.depthLabel();
		v.depth_down = s.canStepDepth(-1);
		v.depth_up = s.canStepDepth(+1);
	}
	if (front) {
		v.front = s.frontLabel();
		v.front_down = s.canStepFront(-1);
		v.front_up = s.canStepFront(+1);
		v.keep_position = s.followsTurn();
	}
	v.depth_defaults = s.isDefault();
	v.depth_note = s.note();
}

// True when the press was one of these rows (and is done).
inline bool
handle_depth_press(const ViewerPress &p, modelviewer::DepthSettings &s)
{
	switch (p.action) {
	case ViewerAction::DepthDown: s.stepDepth(-1); return true;
	case ViewerAction::DepthUp: s.stepDepth(+1); return true;
	case ViewerAction::FrontDown: s.stepFront(-1); return true;
	case ViewerAction::FrontUp: s.stepFront(+1); return true;
	case ViewerAction::KeepPosition: s.toggleFollow(); return true;
	case ViewerAction::DepthDefaults: s.restoreDefaults(); return true;
	default: return false;
	}
}

} // namespace mvbrowser
