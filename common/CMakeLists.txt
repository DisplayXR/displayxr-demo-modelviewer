# Copyright 2025, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Standalone build (displayxr-demo-* repo). The shared C++ scaffolding
# (logging / input / window / xr_session_common / HUD / D3D11 renderer /
# atlas-capture helper / stb) AND the off-axis Kooima math now come from
# displayxr-common, pinned by tag instead of vendored here (epic #396 W3
# math, W4 scaffolding). Only dxr_math.h (app-local reference math) stays
# in this directory.

cmake_minimum_required(VERSION 3.21)
project(sr_common LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# displayxr-common reuses whatever OpenXR target the consumer provides, else
# populates the headers itself; the DisplayXR extension headers come from this
# repo's vendored openxr_includes (keep it refreshed from displayxr-extensions).
include(FetchContent)
set(DISPLAYXR_COMMON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
get_filename_component(_dxr_ext_includes
    "${CMAKE_CURRENT_SOURCE_DIR}/../openxr_includes" ABSOLUTE)
set(DISPLAYXR_EXTENSIONS_INCLUDE_DIR "${_dxr_ext_includes}" CACHE PATH
    "DisplayXR OpenXR extension headers for displayxr::common")
FetchContent_Declare(
    displayxr_common
    GIT_REPOSITORY https://github.com/DisplayXR/displayxr-common.git
    # v2.20.0 ships displayxr::linux_window — the one Linux window (X11 or
    # native Wayland in one binary, chosen by capability; the header bar,
    # input events, click-through and the phase-snapped drag), shared with the
    # runtime's test apps.
    # v2.21.0 adds the native-Wayland drag-lattice follow-ups: a table when a
    # drag reaches the 3D panel, probing off the render thread, a per-drag
    # summary (displayxr-common#59, runtime#1697).
    # v2.22.0 declares an opaque window's Wayland surface opaque, which lets
    # the compositor scan a fullscreen weave out directly (displayxr-common#60,
    # runtime#1698).
    # v2.23.0: the native-Wayland drag stays phase-snapped at ANY output scale
    # (150 %, 166.67 %, ...), not only 100/200 % (displayxr-common#61,
    # runtime#1709).
    # v2.24.0: the Wayland drag sends the compositor move at once and builds the
    # first lattice table on a worker; an optional bulk snap-grid provider is
    # added and not used here (displayxr-common#62, #63, runtime#1609, #1723).
    # v2.25.0: DxrLinuxWindow::request_initial_rect (--rect opens the content at
    # an exact desktop rect on X11 and Wayland), the Linux --src fetcher, and the
    # drag fixes: a dense Wayland drag-lattice table, no lattice while the runtime
    # move-syncs the window, a drag that ends on its button's release, X11 drag
    # steps that land exactly, and X11 header-bar double-click maximise
    # (displayxr-common#64-#68, runtime#1748).
    # v2.27.0: window-space / HUD swapchains are created as the _SRGB sibling
    # of R8G8B8A8 (displayxr-common#72, runtime ADR-044 §7) — the HUD, toasts and
    # button bar no longer wash out on D3D11/D3D12/GL.
    # v2.29.0: dxr::CursorDepth (common/cursor_depth.h) — the app side of the
    # runtime-drawn depth cursor (XR_DXR_cursor_depth v5+, runtime ADR-046
    # Amendment 2); needs openxr_includes' XR_DXR_cursor_depth.h (spec >= 5).
    # v2.28.0 in between added the shared Vulkan frame ring (unused here).
    # v2.30.1: the Wayland geometry payload is read by structure, in any key order
    # (displayxr-common#76; a sorted-key KWin publisher crashed the old parser).
    # v2.31.0: dxr::CursorDepth::useMeasuredDisparity() (displayxr-common#77).
    # v2.33.0: FormatEyeTrackingInfo can omit the [T] toggle hint; this demo has no
    #   T toggle and passes false (displayxr-common#90).
    # v2.35.0: dxr::RobustFrameSampler (common/robust_frame.h, displayxr-common#92),
    #   replacing the copy model_common/ carried until a tag shipped it.
    # v2.31.2: a right-button content drag runs on KWin (displayxr-common#78, only
    # gtk_shell1 says mutter) + the buffer_device helper in u_wayland_geom.h (#81).
    # v2.36.0: DxrLinuxWindow drains XR_DXR_workspace_client_input, so the app gets
    #   mouse + keyboard under the Linux workspace (displayxr-common#93).
    # v2.37.0 (needs runtime v2.70.7+ for the live part; harmless on older ones):
    #   the shared PollEvents and dxr::ModeTable follow
    #   XrEventDataRenderingModeTableChangedDXR (the 3D mode remapped live, found
    #   by index), and dxr::SizeFromWorstCase sizes the swapchain from
    #   XrDisplayRenderingWorstCaseDXR, display_info v28 (displayxr-common#94).
    # v2.38.0: displayxr::browser (common/browser), the content browser shared with the
    #   media player; the in-app model browser (model_common/browser/) sits on it, and
    #   mouse client coordinates are decoded as signed (displayxr-common#96).
    # v2.39.0: dxr::browser's 3D grid (grid_3d.h: view pairs, the per-view quad and
    #   scissor, the mode borrow) and ViewPrefs::grid3D, for the browser's "2D | 3D"
    #   switch (displayxr-common#99).
    # v2.40.0: dxr::ResolveModeKey (common/mode_keys.h): the DisplayXR-wide 2D/3D keys,
    #   Ctrl+Shift+3 toggle / Ctrl+Shift+2 = 2D / Ctrl+Shift+1 = 3D on the physical digit
    #   key, replacing bare V / 0 / 1 (input_handler.cpp on Windows; every leg here).
    # v2.40.1: the legacy "V" chord setting keeps bare V as the toggle only; bare 0 / 1
    #   stay retired.
    # feat/ui-kit (displayxr-common#106): displayxr::ui, the viewers' responsive
    #   control kit (top bar, dock, More, sheets, help, the 2D|3D switch, auto-hide);
    #   the viewer chrome and the browser draw with it.
    # >= v2.44.0: RobustScreenPlaneShiftForView and samplePoints, the per-orientation
    #   screen plane (displayxr-common#107).
    # >= v2.45.0: dxr::AutoRenderScale (common/auto_render_scale.h, displayxr-common#109).
    # Draft pin: displayxr-common#108 (headset_view.h) = v2.45.0 plus the headset helper.
    # Must become the release tag before this merges.
    GIT_TAG 1c05c108e99ffe2872a2c16db2cf67e4e0e6dea9
    GIT_SHALLOW FALSE
)
FetchContent_MakeAvailable(displayxr_common)

# Thin compatibility shims: the apps keep linking sr_common (Windows D3D11/HUD
# stack) and sr_common_base (API-agnostic) — both now map onto
# displayxr::common, which carries the platform gating, the d3d11/d2d1/dwrite
# link closure, the dGPU-hint /INCLUDE option, and the single STB
# implementation TUs itself.
add_library(sr_common_base INTERFACE)
target_link_libraries(sr_common_base INTERFACE displayxr::common)
target_include_directories(sr_common_base INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../openxr_includes
)

add_library(sr_common INTERFACE)
target_link_libraries(sr_common INTERFACE sr_common_base)
