// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Linux Vulkan OpenXR glTF/PBR model viewer (handle app, X11 or Wayland).
 *
 * The Linux arm of displayxr-demo-modelviewer. Renders glTF/STL/OBJ/FBX/USD
 * models on tracked 3D displays via OpenXR + Vulkan, reusing the vendor-neutral
 * model_common/ModelRenderer PBR pipeline shared with the macOS (macos/main.mm)
 * and Windows (windows/main.cpp) entry points.
 *
 * WINDOWING — HANDLE app, ONE binary for X11 and native Wayland: the window is
 * displayxr-common's displayxr::linux_window (dxr_linux_window.h), the one
 * Linux window implementation shared with the runtime's test apps and the
 * other demos. It owns a toplevel on the 3D panel and passes it via
 * XR_DXR_xlib_window_binding or XR_DXR_wayland_surface_binding, so the runtime
 * weaves window-relative and the app receives input. The platform is chosen
 * by capability at startup (--platform=x11|wayland|auto; default auto: native
 * Wayland when the compositor is ready — fractional-scale + viewporter + the
 * window-geometry extension on D-Bus — else X11, XWayland counting; never by
 * reading session environment variables). The window defaults to
 * 1920x1080 centred on the panel (XR_DXR_display_info desktop rect);
 * MODEL_WINDOW="WxH+X+Y" overrides (the position is X11-only — a Wayland
 * client cannot place itself). Asking for exactly the panel's size makes it
 * genuinely fullscreen on that monitor (INV-1.3). --rect=X,Y,W,H (the undock
 * contract, desktop device px) opens the CONTENT at exactly that rect on both
 * backends — on Wayland through the window-geometry extension, via
 * displayxr-common's DxrLinuxWindow::request_initial_rect. When no window system
 * answers the app falls back to hosted-NULL, which also keeps it startable on
 * a headless CI runner.
 *
 * INPUT — parity with windows/main.cpp + displayxr-common's input_handler.cpp,
 * sensitivities and clamps included:
 *   LMB drag      orbit          RMB drag    move the window (phase-snapped)
 *   LMB on header bar: drag (phase-snapped) / minimize / close
 *   dbl-click     focus/teleport  wheel      zoom (+Shift/Ctrl/Alt variants)
 *   WASDEQ move   SPACE reset     C rig      Ctrl+Shift+3 / 2 / 1 = 2D/3D toggle / 2D / 3D, 2-8 mode N
 *   I atlas capture M orbit    N/K clip   L/G/[/] grading
 *   -/= depth     Ctrl+O open     F11 full   P then X/Y/Z recenter pins
 *   ESC quit
 * Ctrl+O opens a zenity file-selection dialog (async fork/exec, no hard
 * dependency: absent zenity logs and no-ops).
 *
 * DRAG PHASE SNAP — a windowed 3D app must keep the woven interlace phase
 * invariant while it moves or the 3D shimmers. X11 gives the client no hook
 * into a WM-owned drag (Windows proposes each step via WM_WINDOWPOSCHANGING;
 * X11 only reports the result afterwards), so on X11 the window helper owns
 * the drag itself, routing every step through xrWeaveSnapWindowRectDXR
 * (XR_DXR_weave, via DxrWeaveSnap). That rules out SERVER-side decorations,
 * not decorations: the window carries a CLIENT-side GNOME-style header bar
 * (displayxr::csd — translucent with rounded corners on the ARGB visual);
 * LMB on the bar drags through the same snapped path, with close and minimize
 * buttons, and RMB-drag anywhere still moves it too (useful when mostly
 * transparent). On native Wayland the same gestures start the compositor's
 * own move. The snap extension is OPTIONAL: resolved at runtime and, when
 * absent, the drag runs unsnapped. DXR_X11_WM_DECORATIONS=1 restores a
 * decorated, WM-dragged window; DXR_X11_TEST_DRAG="dx,dy,steps" walks the
 * window through the same snap path with nobody at the mouse.
 *
 * TRANSPARENT BACKGROUND (Ctrl+T) + CLICK-THROUGH — Windows parity. The window
 * is created on a 32-bit ARGB visual and the session is created with
 * XR_DXR_xlib_window_binding's transparentBackgroundEnabled, exactly as the
 * Windows leg sets it unconditionally (windows/xr_session.cpp): the runtime
 * wires the non-opaque swapchain compositeAlpha at xrCreateSession and it
 * CANNOT be flipped afterwards, so the capability is always on and Ctrl+T only
 * changes what the app draws. Opaque mode writes alpha = 1 everywhere, which a
 * PRE_MULTIPLIED surface shows exactly as before. Transparent mode clears to
 * alpha 0, skips the skybox, and punches the window through to the desktop with
 * an input region built from the frame's own rendered alpha
 * (linux/clickthrough.cpp — the analogue of the Windows SetWindowRgn punch;
 * the helper applies it as an XShape ShapeInput region on X11 and as the
 * surface input region on Wayland). On X11 a compositing WM must be running
 * for the desktop to show through.
 *   MODEL_TRANSPARENT=1 (or --transparent) starts transparent instead of opaque.
 *   MODEL_TRANSPARENT=0 opts out of the capability entirely — opaque root
 *   visual, transparentBackgroundEnabled = XR_FALSE, Ctrl+T reports and no-ops.
 *   That is the exact pre-transparency behaviour, kept as an escape hatch.
 *
 * NOT PORTED from the Windows leg (see the repo CLAUDE.md for why): the HUD /
 * button bar / toasts (Direct2D + DirectWrite), the capture flash overlay,
 * drag-and-drop, the displayxr-view: protocol handler and the --src URL
 * download.
 */

#include <vulkan/vulkan.h>

// dxr::ParseLaunchArgs — the shared launch contract (positional model path,
// --vh). It MUST precede the X11 headers: <X11/X.h> does `#define None 0L`,
// which would mangle dxr::LaunchSrcKind::None. (Same trap the runtime's
// DxrKey enum documents for its `Unknown` enumerator.)
#include "launch_args.h"
#include "url_fetch.h"           // dxr::FetchUrlToCache — --src=<url> (libcurl on Linux)
#include "gltf_siblings.h"       // .gltf external buffer/image fetch policy (#114)

// The in-app model browser (model_common/browser/), standalone only, and its
// Samples / Recent / folders. BEFORE the window header: Xlib defines `None`, which
// the browser's provider types use as an enumerator.
#include "browser_hud.h"
#include "depth_settings_hud.h"  // the 3D settings in the More sheet
#include "desktop_places.h"
#include "model_thumbnail.h"     // a user's model gets its 3D thumbnail on first open
#include "thumbnail_backfill.h"   // ... and the Library makes the missing ones without opening
// dxr::ResolveModeKey — Ctrl+Shift+3 / 2 / 1, the DisplayXR-wide 2D/3D keys. Also
// BEFORE the window header: its dxr::ModeKeyAction has a `None` enumerator, so
// the code below never spells it (Xlib's `None` macro is live there).
#include "mode_keys.h"

// X11 window + input (handle app) — before the OpenXR platform header so the
// xlib binding struct sees the real Display/Window types.
// The Linux window (displayxr::linux_window). It pulls in Xlib (and, in a
// build with libwayland, <wayland-client.h>) BEFORE the window-binding
// extension headers, so those see the real Display / Window / wl_display /
// wl_surface types. Keys arrive as X11 keysyms on both backends.
#include "dxr_linux_window.h"
#include "dxr_weave_snap.h"
#include <X11/keysym.h>

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_view_rig.h>
#include <openxr/XR_DXR_xlib_window_binding.h>
#include <openxr/XR_DXR_wayland_surface_binding.h>
#include <openxr/XR_DXR_atlas_capture.h>
#include <openxr/XR_DXR_weave.h>   // xrWeaveSnapWindowRectDXR — drag phase-snap (runtime#1588)
#include <openxr/XR_DXR_depth_budget.h>  // advisory rear depth budget (ADR-040)


#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <climits>
#include <fcntl.h>
#include <libgen.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "view_params.h"
#include "dxr_view_config.h" // displayxr-common: DxrSelectViewConfigType (#1486/#1500) + DxrAliasInactiveViews (ADR-041)
#include "display3d_view.h"
#include "projection_depth.h"
#include "model_renderer.h"
#include "recenter_control.h"  // dynamic-recenter per-axis pins (P then X/Y/Z, or DXR_RECENTER_PIN)
#include "auto_fit.h"          // dxr::AutoFitVHeight — shared width-aware load-time framing
#include "model_fit.h"         // modelviewer::FitVHeight — the page-parity framing rule
#include "model_safe_area.h"   // modelviewer::SafeArea — the rect the model is framed in
#include "model_cursor_depth.h" // depth-aware cursor (XR_DXR_cursor_depth): runtime-drawn, model ray cast
#include "hand_tracking.h"      // XR_EXT_hand_tracking consumer + display->world joint map
#include "hand_gestures.h"      // pinch gestures -> orbit deltas (pure math, unit-tested)
#include "orbit_motion.h"       // fling inertia + reset glide (docs/orbit-motion.md)
#include "hand_renderer.h"      // translucent hand mesh via ModelRenderer's overlay hook
#include "model_auto_animation.h"  // modelviewer::AutoAnimation: the clip picker (Auto, or one looping clip)
#include "model_auto_rotate.h"  // modelviewer::AutoRotateAtLoad: animated models open with auto-rotate off
#include "model_orbit.h"        // turntable: orbit state -> model transform, rig stays fixed
#include "model_loader.h"
#include "mode_switch.h"       // dxr::ModeSwitch — smooth 2D<->3D disparity ramp (Ctrl+Shift+3 / 2 / 1, 2-8)
#include "mode_table.h"        // dxr::ModeTable + the v27 table-changed event (displayxr-common)
#include "rig_mode.h"          // dxr::RigResetToInitial / RigToggleMode — SPACE + C
#include "dxr_view_math.h"     // dxr_rig_max_ipd_factor — camera-rig IPD comfort ceiling
#include "clickthrough.h"      // input-region punch-through (Ctrl+T transparent mode)
// XR_DXR_depth_budget (ADR-040) — the Windows leg's #116 port. clip_policy.h is
// the ONE place the runtime's advisory rear budget becomes near/far/clipFar;
// content_bounds.h (v2) and content_mask.h (v3) describe WHERE the content is
// so the runtime measures the background only behind it.
#include "clip_policy.h"
#include "content_bounds.h"
#include "content_mask.h"
#include "model_load_queue.h"   // models load in the background

// ============================================================================
// Logging
// ============================================================================

#define LOG_INFO(fmt, ...)  fprintf(stdout, "[INFO]  " fmt "\n", ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  fprintf(stderr, "[WARN]  " fmt "\n", ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) fprintf(stderr, "[ERROR] " fmt "\n", ##__VA_ARGS__)

#define XR_CHECK(call) \
    do { \
        XrResult _r = (call); \
        if (XR_FAILED(_r)) { LOG_ERROR("%s failed: %d", #call, (int)_r); return false; } \
    } while (0)

#define VK_CHECK(call) \
    do { \
        VkResult _r = (call); \
        if (_r != VK_SUCCESS) { LOG_ERROR("%s failed: %d", #call, (int)_r); return false; } \
    } while (0)

static volatile bool g_running = true;
static ModelRenderer g_modelRenderer;
static modelviewer::AutoAnimation g_autoAnimation;   // the clip picker's state (render thread, like the renderer)

// Hand tracking (XR_EXT_hand_tracking): joints -> pinch gestures -> orbit
// deltas, plus a translucent hand mesh drawn through the renderer's overlay
// hook. All of it is inert when the runtime has no hand-tracking provider.
static modelviewer::HandTracking          g_handTracking;
static modelviewer::HandGestureController g_handGestures;
static modelviewer::HandRenderer          g_handRenderer;
static float g_handRoll = 0.0f;          // model roll (two-hand twist); SPACE levels it
// Fling inertia + the reset glide (docs/orbit-motion.md). Main thread only:
// the window pump and the frame loop share it.
static modelviewer::OrbitMotion g_orbitMotion;
// Free pitch: no +/-80 degree clamp, a drag or a fling tumbles the model
// through the poles. While the model is upside down a horizontal drag would
// turn it backwards on screen, so the yaw sign follows the pose at the START
// of each drag (latched, so it cannot flip mid-drag).
static bool g_mouseYawFlip = false;
static bool g_handYawFlip = false;
static bool OrbitUpsideDown(float pitch) { return std::cos(pitch) < 0.0f; }
// Idle reset (kiosk, docs/orbit-motion.md §6): after this long without user
// input the view glides home by itself, once per idle period.
// DXR_MODELVIEWER_IDLE_RESET_S, 0 = off.
static double g_idleResetAfterS = 20.0;
static double g_idleActivitySec = 0.0;   //!< last user input (NowSec clock)
static bool g_idleResetDone = true;      //!< nothing to reset until the user touches it
static bool g_idleGlide = false;         //!< the glide in flight is an idle reset
static bool g_idleKeepYaw = false;       //!< ...and leaves yaw to the running auto-orbit
static bool  g_handsEverSeen = false;
static const float kHandColorLeft[3]  = {0.30f, 0.75f, 1.00f};   // cyan
static const float kHandColorRight[3] = {1.00f, 0.62f, 0.28f};   // amber
static std::string g_loadedFileName;
static uint32_t g_windowW = 1280, g_windowH = 720;
// The rect the last fit framed the model in (common/model_safe_area.h: the whole window
// by default), the per-frame glide of its centre, and the chrome's
// px-per-dp (the HUD's UI scale; set once the session knows the panel).
static modelviewer::SafeArea g_fitSafe;
// Look-around room (common/model_safe_area.h): the display's nominal viewer (metres,
// display space), pixel height and panel height, from XR_DXR_display_info; 0 = none.
static float g_lookNominal[3] = {0, 0, 0};
static float g_lookDisplayPx = 0.0f, g_lookDisplayHeightM = 0.0f;
static modelviewer::SafeAreaGlide g_safeGlide;
static float g_chromeDpScale = 1.0f;
static bool g_chromeShown = false;  // the chrome draws only into an app-owned window

// ----------------------------------------------------------------------------
// Transparent background (Ctrl+T) — the Windows leg's g_transparentBg, with
// the two-flag split collapsed to one because X11 needs no style swap.
//
// On Windows, Ctrl+T ALSO flips the window between WS_OVERLAPPEDWINDOW and
// WS_POPUP+topmost, because a shaped WS_EX_NOREDIRECTIONBITMAP window cannot
// paint an OS frame. This window is already undecorated and client-dragged in
// every mode (the drag phase snap needs that — see the header block), so there
// is no style to swap and no second flag: the only structural side effect of
// Ctrl+T here is the click-through input region, plus keep-above
// (_NET_WM_STATE_ABOVE on X11) to mirror the Windows HWND_TOPMOST /
// HWND_NOTOPMOST behaviour.
//
// g_transparentCapable is fixed at startup: the ARGB visual is chosen when
// the window is created and transparentBackgroundEnabled at xrCreateSession,
// and NEITHER can be changed live. Drawing a transparent frame into an opaque
// session gives BLACK where the desktop should be, not see-through — so when
// the capability is off, Ctrl+T must refuse rather than "work" and look broken.
static bool g_transparentCapable = true;
static bool g_transparentBg = false;
static bool g_launchTransparent = false; //!< --transparent on the command line

// The window — X11 or native Wayland, header bar, drag, click-through — is
// displayxr-common's displayxr::linux_window. Destroyed LAST (the runtime's
// VkSurfaceKHR borrows its connection).
static DxrLinuxWindow g_window;
// Depth-aware cursor (XR_DXR_cursor_depth): the runtime draws it in front of the
// model where the model pops out of the glass; the app supplies the depth
// (ModelRenderer::raycast). displayxr::linux_window is X11 OR Wayland, so this
// leg feeds the pointer by hand (setPointerUV from Motion events) and hides the
// OS cursor with the window's own set_cursor() - the helper's manual path.
// Declared after g_window: destroyed BEFORE it.
static dxr::CursorDepth g_cursor;
static modelviewer::CursorDepthAdoption g_cursorAdopt;
//! Title last pushed to the window (the header bar shows the loaded file).
static std::string g_windowTitle;

// ----------------------------------------------------------------------------
// Input state — the Linux transliteration of displayxr-common's InputState
// (common/input_handler.{h,cpp}, which is <windows.h>-gated and so cannot be
// linked here). macOS does exactly the same thing in macos/main.mm. Field names
// and, more importantly, the SEMANTICS (sensitivities, clamps, signs) are kept
// identical to the Windows handler so the three legs behave the same.
// ----------------------------------------------------------------------------
struct AppInputState {
    // Mouse
    int mouseX = 0, mouseY = 0;
    bool leftButton = false, rightButton = false, middleButton = false;
    bool dragging = false;              //!< LMB orbit drag in flight
    int dragStartX = 0, dragStartY = 0;

    // Camera orbit
    float yaw = 0.0f, pitch = 0.0f;
    float cameraPosX = 0.0f, cameraPosY = 0.0f, cameraPosZ = 0.0f;

    // Held movement keys (WASDQE)
    bool keyW = false, keyA = false, keyS = false, keyD = false;
    bool keyE = false, keyQ = false;

    ViewParams viewParams;
    bool cameraMode = false;            //!< display rig (false) vs camera rig (true) — 'C'
    float nominalViewerZ = 0.5f;
    float canvasWidthM = 0.0f, canvasHeightM = 0.0f;
    float initialVirtualDisplayHeight = 0.0f;

    // One-shot requests, consumed by the main loop
    bool resetViewRequested = false;            // SPACE
    bool rigModeToggleRequested = false;        // C
    bool captureAtlasRequested = false;         // I
    bool cycleRenderingModeRequested = false;   // Ctrl+Shift+3
    int32_t absoluteRenderingModeRequested = -1;// Ctrl+Shift+2 / 1, bare 2-8
    // The user's chord setting is "V" (the one legacy option, mirrors
    // InputState::modeKeysBareV): bare V toggles again. The runtime does not
    // deliver that setting yet, so it stays off.
    bool modeKeysBareV = false;
    bool animateToggleRequested = false;        // M
    bool cycleClipRequested = false;            // N
    bool playPauseRequested = false;            // K
    bool loadRequested = false;                 // Ctrl+O
    bool transparentBgToggleRequested = false;  // Ctrl+T
    bool hudVisible = false;                    // TAB (no HUD on this leg yet — tracked only)

    uint32_t renderingModeCount = 0;

    // Double-click focus (teleport)
    bool teleportRequested = false;
    float teleportMouseX = 0.0f, teleportMouseY = 0.0f;
    bool transitioning = false;
    XrPosef transitionFrom = {{0, 0, 0, 1}, {0, 0, 0}};
    XrPosef transitionTo   = {{0, 0, 0, 1}, {0, 0, 0}};
    float transitionT = 0.0f;
    float transitionDuration = 0.45f;

    // Auto-orbit (turntable) — idle-timer gated yaw advance.
    bool animateEnabled = true;   // auto-rotate; set per model at load (common/model_auto_rotate.h)
    double lastInputTimeSec = 0.0;
    bool animationActive = false;
};

static AppInputState g_input;

// Smooth 2D<->3D disparity ramp around a rendering-mode switch. Driven inline,
// exactly as macOS does (Windows routes it through XrSessionUpdateModeSwitch,
// which lives on displayxr-common's Win32-only XrSessionManager).
static dxr::ModeSwitch g_modeSwitch;
static bool g_modeSwitchConfigured = false;

// Cached auto-fit result for the currently loaded scene, so SPACE returns to
// the framed pose rather than world origin (Windows main.cpp:2670, macOS:g_fit*).
static float g_fitCenter[3] = {0.0f, 0.0f, 0.0f};
static float g_fitVHeight   = 1.5f;
static float g_fitYaw       = 0.0f;
static float g_fitPitch     = 0.0f;
static float g_fitZoom      = 1.0f;
static bool  g_fitValid     = false;
// Full-model extents behind g_fitCenter, for the XR_DXR_depth_budget v2
// content-bounds ROI (Windows: g_fitExtentW/H/D). W is the SWEPT horizontal
// extent hypot(W, D), as on Windows — conservative under the turntable.
static float g_fitExtentW = 0.0f;
static float g_fitExtentH = 0.0f;
static float g_fitExtentD = 0.0f;

// XR_DXR_depth_budget v3: the retained content-occupancy mask, reduced from the
// renderer's UNCLIPPED coverage pass once per rendered frame and re-chained on
// frames that skip rendering so the runtime's ROI never goes stale (the
// avatar's Linux leg does the same). Must outlive xrEndFrame
// (XrContentMaskDXR::cells is a pointer), hence file scope.
static std::vector<uint8_t> g_contentMaskCells;
static uint32_t g_contentMaskW = 0, g_contentMaskH = 0;
static bool g_contentMaskChaining = false;  // one-time log on start/stop, never per frame

//! --vh=<metres>: pins the virtual display height over the auto-fit result.
static float g_vhOverride = 0.0f;

//! --src=<url>: fetched after the window exists (StartSrcFetch); the policy
//! and cap come from the same parse.
static std::string g_launchSrcUrl;
static bool g_launchFromProtocol = false;
static uint64_t g_launchMaxBytes = 256ull << 20;
static bool g_launchNoCache = false;
//! --title=<suffix>: appended to the window title (" - suffix").
static std::string g_launchTitle;

//! --rect=X,Y,W,H: the window's CONTENT rect in desktop device px (the Windows
//! leg's convention — the browser's undock() measures the page element in it).
static bool g_launchHasRect = false;
static int32_t g_launchRectX = 0, g_launchRectY = 0, g_launchRectW = 0, g_launchRectH = 0;
//! --pose=YAW,PITCH[,ZOOM]: the orbit the sender showed the asset at, page
//! convention (see ApplyLaunchPose). Folded into every load-time framing.
static bool  g_hasLaunchPose = false;
static float g_launchPoseYawDeg = 0.0f, g_launchPosePitchDeg = 0.0f, g_launchPoseZoom = 1.0f;
//! --margin=<0..1>: the fraction of the window the framed asset may fill (the
//! sender's fit margin); the shared rule's default otherwise.
static float g_fitFill = dxr::kAutoFitDefaultFill;
static bool  g_marginPinned = false;

// Dynamic-recenter pins. Default X Y Z matches the Windows modelviewer's hard
// pin; P arms and X/Y/Z toggle an axis, or DXR_RECENTER_PIN sets it up front.
static dxr::RecenterControl g_recenter;

static double NowSec() {
    return (double)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
}

//! Event time in seconds on a continuous clock for the fling samples. The
//! window system's timestamp keeps a burst of events (pumped once per frame)
//! correctly spaced; it is re-anchored to NowSec() whenever they drift apart.
//! An event without one falls back to NowSec().
template <typename Ev>
static double OrbitEventTime(const Ev& ev) {
    static double s_offset = 0.0;
    static bool s_anchored = false;
    const double now = NowSec();
    if (ev.time_ms == 0) return now;
    const double ts = ev.time_ms * 1e-3;
    if (!s_anchored || std::fabs(ts + s_offset - now) > 0.5) {
        s_offset = now - ts;
        s_anchored = true;
    }
    return ts + s_offset;
}

static void LogFlingVerdict(const char* who) {
    const modelviewer::FlingVerdict& v = g_orbitMotion.lastVerdict();
    LOG_INFO("orbit: %s release -> %s: %s (%.2f rad/s, peak %.2f, travel %.2f rad)", who,
             v.fling ? "FLING" : "stop", v.reason, v.speed, v.peak, v.travel);
}

static void MarkUserInput(AppInputState& input) {
    input.lastInputTimeSec = NowSec();
    input.animationActive = false;
    g_idleActivitySec = input.lastInputTimeSec;
    g_idleResetDone = false;
}

// Robust-centring offset (robust centre - AABB centre, #192), zero under box.
// The animated centroid below is the AABB-centre analogue, so adding this keeps
// the robust screen plane while a skinned model animates (Windows: same name).
static float g_robustDelta[3] = {0.0f, 0.0f, 0.0f};
// Screen-plane slide (#192, model units, pivot.z - p75; 0 under box): the
// turntable turns about g_fitCenter (the pivot) and this puts the p75 depth on
// the glass (common/model_orbit.h).
static float g_screenPlaneShift = 0.0f;
// The screen plane follows the turn (common/model_orbit.h): a third of the depth in front of
// the glass at every orientation (DXR_MODELVIEWER_SHIFT_ANGLE sets the share, =off the fixed
// slide above, which box framing always has).
static modelviewer::ScreenPlane g_screenPlane;
// The user's 3D settings (common/depth_settings.h): 3D depth goes to viewParams, the share in
// front to g_screenPlane unless DXR_MODELVIEWER_SHIFT_ANGLE forces it. Render thread.
static modelviewer::DepthSettings g_depthSettings;
static bool FrontForced() {
    static const bool forced = std::getenv("DXR_MODELVIEWER_SHIFT_ANGLE") != nullptr;
    return forced;
}

// Rig position for this frame: a pinned axis tracks the smoothed animated
// centroid; an unpinned axis stays at the user-driven camera position.
// No-op for static models (anchor invalid).
static void ComputeRigPosition(float out[3]) {
    out[0] = g_input.cameraPosX;
    out[1] = g_input.cameraPosY;
    out[2] = g_input.cameraPosZ;
    float anchor[3];
    if (g_modelRenderer.getAnimatedAnchor(anchor)) {
        const dxr::RecenterPins pins = g_recenter.pins();
        if (pins.x) out[0] = anchor[0] + g_robustDelta[0];
        if (pins.y) out[1] = anchor[1] + g_robustDelta[1];
        if (pins.z) out[2] = anchor[2] + g_robustDelta[2];
    }
}

static constexpr float kDefaultVirtualDisplayHeightM = 1.5f;
// Load-time framing is the page's rule (common/model_fit.h) over the shared
// width-aware rule from displayxr-common (dxr::AutoFitVHeight, default 80%
// fill in BOTH axes), with the SWEPT horizontal extent hypot(W, D) as the
// width plus a depth backstop — no separate vertical comfort multiplier; the
// fill fraction IS the headroom. One rule across every leg: common/model_fit.h.

// ---------------------------------------------------------------------------
// Drag-time window-origin phase snap (xrWeaveSnapWindowRectDXR, runtime#1588).
//
// The vendor display processor weaves at a phase that is a function of the
// window's ABSOLUTE position in physical panel pixels. Drag the window and the
// phase travels with it; drag it continuously and the 3D shimmers. The window
// helper owns the drag on X11 and routes every step through this provider
// (displayxr-common's DxrWeaveSnap). STRICTLY OPTIONAL: when the runtime does
// not serve the entry point, it reports identity once and the drag lands on
// the raw pointer position.
// ---------------------------------------------------------------------------
static DxrWeaveSnap g_weaveSnap;

// ============================================================================
// Inline math — column-major float[16] (mirrors macos/main.mm)
// ============================================================================

static void mat4_identity(float* m) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}
static void mat4_multiply(float* out, const float* a, const float* b) {
    float tmp[16];
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) sum += a[k * 4 + row] * b[col * 4 + k];
            tmp[col * 4 + row] = sum;
        }
    memcpy(out, tmp, sizeof(tmp));
}
static void mat4_translation(float* m, float tx, float ty, float tz) {
    mat4_identity(m); m[12] = tx; m[13] = ty; m[14] = tz;
}
static void mat4_from_xr_fov(float* m, XrFovf fov, float nearZ, float farZ) {
    float tanL = tanf(fov.angleLeft), tanR = tanf(fov.angleRight);
    float tanU = tanf(fov.angleUp), tanD = tanf(fov.angleDown);
    float w = tanR - tanL, h = tanU - tanD;
    memset(m, 0, 16 * sizeof(float));
    m[0] = 2.0f / w; m[5] = 2.0f / h;
    m[8] = (tanR + tanL) / w; m[9] = (tanU + tanD) / h;
    m[10] = -(farZ + nearZ) / (farZ - nearZ);
    m[11] = -1.0f;
    m[14] = -(2.0f * farZ * nearZ) / (farZ - nearZ);
}
static void mat4_view_from_xr_pose(float* viewMat, XrPosef pose) {
    float qx = pose.orientation.x, qy = pose.orientation.y;
    float qz = pose.orientation.z, qw = pose.orientation.w;
    float rot[16]; mat4_identity(rot);
    rot[0]  = 1 - 2*(qy*qy + qz*qz); rot[1]  = 2*(qx*qy + qz*qw); rot[2]  = 2*(qx*qz - qy*qw);
    rot[4]  = 2*(qx*qy - qz*qw);     rot[5]  = 1 - 2*(qx*qx + qz*qz); rot[6]  = 2*(qy*qz + qx*qw);
    rot[8]  = 2*(qx*qz + qy*qw);     rot[9]  = 2*(qy*qz - qx*qw); rot[10] = 1 - 2*(qx*qx + qy*qy);
    float invRot[16]; mat4_identity(invRot);
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) invRot[j*4+i] = rot[i*4+j];
    float invTrans[16];
    mat4_translation(invTrans, -pose.position.x, -pose.position.y, -pose.position.z);
    mat4_multiply(viewMat, invRot, invTrans);
}
static void quat_from_yaw_pitch(float yaw, float pitch, XrQuaternionf* out) {
    float cy = cosf(yaw/2), sy = sinf(yaw/2), cp = cosf(pitch/2), sp = sinf(pitch/2);
    out->w = cy*cp; out->x = cy*sp; out->y = sy*cp; out->z = -sy*sp;
}
//! q = a * b (apply b, then a).
static XrQuaternionf quat_mul(XrQuaternionf a, XrQuaternionf b) {
    XrQuaternionf r;
    r.w = a.w*b.w - a.x*b.x - a.y*b.y - a.z*b.z;
    r.x = a.w*b.x + a.x*b.w + a.y*b.z - a.z*b.y;
    r.y = a.w*b.y - a.x*b.z + a.y*b.w + a.z*b.x;
    r.z = a.w*b.z + a.x*b.y - a.y*b.x + a.z*b.w;
    return r;
}
//! Yaw/pitch (mouse, WASD) then a roll about the view axis (two-hand pinch
//! twist). Roll last so it never leaks into the yaw/pitch read back elsewhere.
static void quat_from_yaw_pitch_roll(float yaw, float pitch, float roll, XrQuaternionf* out) {
    XrQuaternionf yp;
    quat_from_yaw_pitch(yaw, pitch, &yp);
    XrQuaternionf r = {0.0f, 0.0f, sinf(roll/2), cosf(roll/2)};
    *out = quat_mul(yp, r);
}
static void quat_rotate_vec3(XrQuaternionf q, float vx, float vy, float vz,
                             float* ox, float* oy, float* oz) {
    float tx = 2.0f*(q.y*vz - q.z*vy), ty = 2.0f*(q.z*vx - q.x*vz), tz = 2.0f*(q.x*vy - q.y*vx);
    *ox = vx + q.w*tx + (q.y*tz - q.z*ty);
    *oy = vy + q.w*ty + (q.z*tx - q.x*tz);
    *oz = vz + q.w*tz + (q.x*ty - q.y*tx);
}
// Display-local eye Z (matches macos/main.mm RigLocalEyeZ).
static float RigLocalEyeZ(const XrPosef& rig, const XrVector3f& eyeWorld) {
    XrQuaternionf inv = {-rig.orientation.x, -rig.orientation.y, -rig.orientation.z, rig.orientation.w};
    float ox, oy, oz;
    quat_rotate_vec3(inv, eyeWorld.x - rig.position.x, eyeWorld.y - rig.position.y,
                     eyeWorld.z - rig.position.z, &ox, &oy, &oz);
    return oz;
}

// Extract yaw/pitch from a quaternion (matches quat_from_yaw_pitch). Only used
// after a smooth pose transition completes so subsequent drag rotation feels
// natural. Ambiguous near the poles — acceptable for this demo (mirrors macOS).
static void yaw_pitch_from_quat(XrQuaternionf q, float* yaw, float* pitch) {
    float vx = 0, vy = 0, vz = -1.0f;
    float fwdX, fwdY, fwdZ;
    quat_rotate_vec3(q, vx, vy, vz, &fwdX, &fwdY, &fwdZ);
    *yaw = atan2f(-fwdX, -fwdZ);
    float clampedY = fwdY;
    if (clampedY > 1.0f) clampedY = 1.0f;
    if (clampedY < -1.0f) clampedY = -1.0f;
    *pitch = asinf(clampedY);
}

// ============================================================================
// Camera movement — ported from displayxr-common/common/input_handler.cpp
// (UpdateCameraMovement). Same speed rule, same auto-orbit rule, same
// camera-rig IPD ceiling; only the DirectXMath calls are swapped for the
// inline quaternion helpers above.
// ============================================================================
static void UpdateCameraMovement(AppInputState& state, float deltaTime, float displayHeightM) {
    // SPACE — absolute, drift-free reset. The shared rule resets to the app's
    // initial DISPLAY-centric state; the model viewer then restores the framed
    // pose the auto-fit produced (windows/main.cpp:2670).
    if (state.resetViewRequested) {
        state.resetViewRequested = false;
        g_handRoll = 0.0f;        // SPACE also levels the two-hand roll (it glides there)
        // Hand-gesture anchors are deltas and stay: resetting them would drop
        // the swallow of a double pinch's second pinch (docs/orbit-motion.md).
        float pos[3] = {state.cameraPosX, state.cameraPosY, state.cameraPosZ};
        const ViewParams before = state.viewParams;
        dxr::RigResetToInitial(state.viewParams, state.cameraMode, pos, state.yaw, state.pitch,
                               state.initialVirtualDisplayHeight);
        g_depthSettings.afterReset(state.viewParams, before);  // a setting, not part of the view
        state.cameraPosX = pos[0];
        state.cameraPosY = pos[1];
        state.cameraPosZ = pos[2];
        if (g_fitValid) {
            state.cameraPosX = g_fitCenter[0];
            state.cameraPosY = g_fitCenter[1];
            state.cameraPosZ = g_fitCenter[2];
            state.yaw = g_fitYaw;
            state.pitch = g_fitPitch;
            state.viewParams.scaleFactor = g_fitZoom;
            state.viewParams.virtualDisplayHeight = g_fitVHeight;
        }
        state.transitioning = false;
        state.animationActive = false;
        state.lastInputTimeSec = NowSec();
        return;
    }

    // C — disturbance-free display<->camera rig round-trip (shared converter,
    // so Windows / macOS / Linux land on the identical rig).
    if (state.rigModeToggleRequested) {
        state.rigModeToggleRequested = false;
        XrQuaternionf ori;
        quat_from_yaw_pitch(state.yaw, state.pitch, &ori);
        const float quat[4] = {ori.x, ori.y, ori.z, ori.w};
        float pos[3] = {state.cameraPosX, state.cameraPosY, state.cameraPosZ};
        dxr::RigToggleMode(state.viewParams, state.cameraMode, pos, quat, state.canvasWidthM,
                           state.canvasHeightM, state.nominalViewerZ, displayHeightM);
        state.cameraPosX = pos[0];
        state.cameraPosY = pos[1];
        state.cameraPosZ = pos[2];
        state.lastInputTimeSec = NowSec();
        LOG_INFO("Rig mode -> %s", state.cameraMode ? "CAMERA" : "DISPLAY");
        return;
    }

    // Smooth pose transition (double-click focus). Overrides WASD while active.
    if (state.transitioning) {
        state.transitionT += deltaTime;
        float u = state.transitionT / state.transitionDuration;
        if (u >= 1.0f) u = 1.0f;
        const float invU = 1.0f - u;
        const float eased = 1.0f - invU * invU * invU;   // ease-out cubic
        XrPosef cur;
        display3d_pose_slerp(&state.transitionFrom, &state.transitionTo, eased, &cur);
        state.cameraPosX = cur.position.x;
        state.cameraPosY = cur.position.y;
        state.cameraPosZ = cur.position.z;
        yaw_pitch_from_quat(cur.orientation, &state.yaw, &state.pitch);
        if (u >= 1.0f) state.transitioning = false;
        return;
    }

    // Meters-to-virtual conversion (matches Kooima projection scaling).
    float m2v = 1.0f;
    if (state.viewParams.virtualDisplayHeight > 0.0f && displayHeightM > 0.0f)
        m2v = state.viewParams.virtualDisplayHeight / displayHeightM;
    const float moveSpeed = 0.1f * m2v / state.viewParams.scaleFactor;

    XrQuaternionf ori;
    quat_from_yaw_pitch(state.yaw, state.pitch, &ori);
    float fwdX, fwdY, fwdZ, rtX, rtY, rtZ, upX, upY, upZ;
    quat_rotate_vec3(ori, 0, 0, -1, &fwdX, &fwdY, &fwdZ);
    quat_rotate_vec3(ori, 1, 0, 0, &rtX, &rtY, &rtZ);
    quat_rotate_vec3(ori, 0, 1, 0, &upX, &upY, &upZ);

    const float d = moveSpeed * deltaTime;
    if (state.keyW) { state.cameraPosX += fwdX*d; state.cameraPosY += fwdY*d; state.cameraPosZ += fwdZ*d; }
    if (state.keyS) { state.cameraPosX -= fwdX*d; state.cameraPosY -= fwdY*d; state.cameraPosZ -= fwdZ*d; }
    if (state.keyD) { state.cameraPosX += rtX*d;  state.cameraPosY += rtY*d;  state.cameraPosZ += rtZ*d; }
    if (state.keyA) { state.cameraPosX -= rtX*d;  state.cameraPosY -= rtY*d;  state.cameraPosZ -= rtZ*d; }
    if (state.keyE) { state.cameraPosX += upX*d;  state.cameraPosY += upY*d;  state.cameraPosZ += upZ*d; }
    if (state.keyQ) { state.cameraPosX -= upX*d;  state.cameraPosY -= upY*d;  state.cameraPosZ -= upZ*d; }

    // Auto-orbit: enabled + idle > 10 s slowly yaws the display. A model with
    // animation clips opens with it OFF (common/model_auto_rotate.h) -- the clip
    // is the motion -- so a playing clip no longer holds it here: if the user
    // turns auto-rotate on for an animated model, it turns. Holding the idle
    // clock at "now" restarts the countdown when the hold below clears.
    // Held while the background is TRANSPARENT (the Windows leg's
    // AutoOrbitSuppressed): the model is a floating object on the desktop, and
    // one that spins by itself reads as a glitch — and an undocked view
    // (--transparent --pose) must hold the page's opening pose until the user
    // drags. Linux has no workspace shell, so every session is standalone.
    if (g_transparentBg) {
        state.animationActive = false;
        state.lastInputTimeSec = NowSec();
    } else if (state.animateEnabled && state.lastInputTimeSec > 0.0) {
        const double idleFor = NowSec() - state.lastInputTimeSec;
        state.animationActive = (idleFor > 10.0);
        if (state.animationActive) {
            const float rate = 6.2831853f / 20.0f; // one revolution per 20 seconds
            state.yaw += rate * deltaTime;
        }
    } else {
        state.animationActive = false;
    }

    // Camera-rig IPD/parallax comfort ceiling (M = 1/f). Display mode keeps its
    // own [0,1] clamp in the wheel / +- handlers.
    if (state.cameraMode) {
        dxr_rig_display_info info = {displayHeightM, 1.0f, state.nominalViewerZ};
        dxr_camera_rig cam = {};
        cam.m2v = state.viewParams.cameraM2v;
        cam.inv_convergence_distance = state.viewParams.invConvergenceDistance;
        const float ipdMax = dxr_rig_max_ipd_factor(&cam, &info);
        if (state.viewParams.steadyIpdFactor > ipdMax) state.viewParams.steadyIpdFactor = ipdMax;
        if (state.viewParams.ipdFactor > ipdMax) state.viewParams.ipdFactor = ipdMax;
        if (state.viewParams.steadyParallaxFactor > ipdMax) state.viewParams.steadyParallaxFactor = ipdMax;
        if (state.viewParams.parallaxFactor > ipdMax) state.viewParams.parallaxFactor = ipdMax;
    }
}

// ============================================================================
// OpenXR session
// ============================================================================

struct AppXrSession {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    XrViewConfigurationType viewConfigType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    bool sessionRunning = false;
    bool exitRequested = false;
    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
    char systemName[256] = {};

    struct { XrSwapchain swapchain; uint32_t width, height, imageCount; int64_t format; } swapchain = {};

    bool hasDisplayInfoExt = false;
    bool hasViewRigExt = false;
    uint32_t viewRigSpecVersion = 0;
    // XR_EXT_hand_tracking advertised; provider presence is a SYSTEM property
    // (modelviewer::HandTracking::init checks it).
    bool hasHandTrackingExt = false;
    uint32_t cursorDepthSpecVersion = 0; //!< XR_DXR_cursor_depth, 0 = not enabled
    bool hasXlibBindingExt = false;   //!< XR_DXR_xlib_window_binding (handle app, X11)
    bool hasWaylandBindingExt = false;//!< XR_DXR_wayland_surface_binding (handle app, Wayland)
    //! The window platform resolved before xrCreateInstance (only its binding
    //! extension is enabled). Auto = no usable window system: hosted-NULL.
    DxrWindowBackend windowBackend = DxrWindowBackend::Auto;
    bool hasAtlasCaptureExt = false;  //!< XR_DXR_atlas_capture ('I')
    bool hasWeaveExt = false;         //!< XR_DXR_weave (drag phase-snap)
    //! XR_DXR_depth_budget (ADR-040). Optional — an older runtime leaves it
    //! false and dxr::ResolveClipPlanes falls back to the pre-extension rule.
    bool hasDepthBudgetExt = false;
    //! The RUNTIME's reported extensionVersion (0 = absent), never this app's
    //! vendored SPEC_VERSION: a v2 runtime must never be handed the v3 content
    //! mask it cannot parse.
    uint32_t depthBudgetExtVersion = 0;
    float displayWidthM = 0, displayHeightM = 0;
    float nominalViewerZ = 0.5f;
    uint32_t displayPixelWidth = 0, displayPixelHeight = 0;
    int32_t displayScreenLeft = 0;     // 3D-panel top-left in virtual-desktop px (INV-1.3)
    // XR_DXR_display_info v18: the panel monitor's full desktop rect and whether
    // the runtime really located the panel (the --rect clamp's gate).
    XrRect2Di displayDesktopRect = {};
    bool displayPanelConfirmed = false;
    int32_t displayScreenTop = 0;

    //! An app-owned window exists (g_window); false = hosted-NULL fallback.
    //! The window's CONTENT is what is bound to the runtime — the header bar
    //! never enters the canvas, the swapchain or the weave.
    bool hasAppWindow = false;

    PFN_xrRequestDisplayRenderingModeDXR pfnRequestDisplayRenderingModeEXT = nullptr;
    PFN_xrEnumerateDisplayRenderingModesDXR pfnEnumerateDisplayRenderingModesEXT = nullptr;
    PFN_xrCaptureAtlasDXR pfnCaptureAtlasEXT = nullptr;
    //! XR_DXR_weave's window-origin phase snap. Resolved defensively: the
    //! desktop-Linux runtime does not advertise XR_DXR_weave yet (the plumbing
    //! is runtime#1588 / PR#1592), so this stays null and the drag runs
    //! unsnapped. NEVER a hard requirement.
    PFN_xrWeaveSnapWindowRectDXR pfnWeaveSnapWindowRect = nullptr;

    uint32_t renderingModeCount = 0;
    uint32_t renderingModeViewCounts[8] = {};
    float renderingModeScaleX[8] = {};
    float renderingModeScaleY[8] = {};
    bool renderingModeDisplay3D[8] = {};
    //! (display_info v13) Whether THIS session may request each mode. False for
    //! a non-controller session under a workspace — the `standalone` predicate
    //! dxr::ResolveClipPlanes takes (Windows: IsStandaloneSession).
    bool renderingModeIsRequestable[8] = {};
    uint32_t renderingModeTileColumns[8] = {};
    uint32_t renderingModeTileRows[8] = {};
    uint32_t currentRenderingMode = 1;
    //! Array index of the mode the runtime reports isActive at enumeration
    //! (-1 = none). The app renders whatever mode the DISPLAY is in — 2, 4, or
    //! N views — instead of hard-coding a 2-view mode, so it is view-config
    //! agnostic (a forced Quad display renders a 4-tile atlas, etc.).
    int32_t activeRenderingMode = -1;
    //! The full table the arrays above are filled from (RefreshRenderingModes).
    dxr::ModeTable modeTable;
    //! display_info v28 (XrDisplayRenderingWorstCaseDXR on XrSystemProperties):
    //! the largest atlas / per-view rect any mode of any claimed screen can ask
    //! for, fixed for the instance. All zero on an older runtime.
    XrDisplayRenderingWorstCaseDXR renderingWorstCase = {};

    uint32_t maxViewCount = 2;
};

/*!
 * Read the session's rendering-mode table into the renderingMode* arrays (each
 * mode in the slot its modeIndex names). Called once after xrCreateSession and
 * again on XrEventDataRenderingModeTableChangedDXR (display_info v27, runtime
 * ADR-066 C1): a live 3D-mode switch remaps slot 1 to another entry — view
 * count, tiles, view scale — while the active index stays put. The frame loop
 * reads these arrays every frame, so refreshing them is all it takes for the
 * tiling to follow. The swapchain is NOT recreated (v27: it is still large
 * enough: v28 sizes it from XrDisplayRenderingWorstCaseDXR); a table that
 * no longer fits it is logged once.
 * @return true when the table's layout changed (dxr::ModeTable::refresh).
 */
static bool RefreshRenderingModes(AppXrSession& xr) {
    if (xr.pfnEnumerateDisplayRenderingModesEXT == nullptr || xr.session == XR_NULL_HANDLE) return false;
    const bool changed = xr.modeTable.refresh(xr.pfnEnumerateDisplayRenderingModesEXT, xr.session);
    if (!xr.modeTable.lastRefreshOk()) {
        LOG_WARN("xrEnumerateDisplayRenderingModesDXR failed; keeping the previous mode table");
        return false;
    }
    if (xr.modeTable.empty()) return false;
    for (uint32_t i = 0; i < 8; i++) {
        xr.renderingModeViewCounts[i] = 0;
        xr.renderingModeScaleX[i] = xr.renderingModeScaleY[i] = 0.0f;
        xr.renderingModeDisplay3D[i] = xr.renderingModeIsRequestable[i] = false;
        xr.renderingModeTileColumns[i] = xr.renderingModeTileRows[i] = 0;
    }
    uint32_t count = 0;
    LOG_INFO("Display rendering modes (%u):", (uint32_t)xr.modeTable.size());
    for (const XrDisplayRenderingModeInfoDXR& m : xr.modeTable.modes()) {
        LOG_INFO("  [%u] %s (views=%u, scale=%.2fx%.2f, tiles=%ux%u, 3D=%d)", m.modeIndex, m.modeName,
                 m.viewCount, m.viewScaleX, m.viewScaleY, m.tileColumns ? m.tileColumns : 1u,
                 m.tileRows ? m.tileRows : 1u, m.hardwareDisplay3D);
        if (m.modeIndex >= 8) continue; // past the arrays; kept in modeTable only
        const uint32_t s = m.modeIndex;
        xr.renderingModeViewCounts[s] = m.viewCount;
        xr.renderingModeScaleX[s] = m.viewScaleX;
        xr.renderingModeScaleY[s] = m.viewScaleY;
        xr.renderingModeDisplay3D[s] = (m.hardwareDisplay3D == XR_TRUE);
        xr.renderingModeIsRequestable[s] = (m.isRequestable == XR_TRUE);
        xr.renderingModeTileColumns[s] = m.tileColumns ? m.tileColumns : 1;
        xr.renderingModeTileRows[s] = m.tileRows ? m.tileRows : 1;
        if (m.isActive == XR_TRUE) xr.activeRenderingMode = (int32_t)s;
        if (s + 1 > count) count = s + 1;
    }
    xr.renderingModeCount = count;
    if (xr.swapchain.swapchain != XR_NULL_HANDLE &&
        !xr.modeTable.fits(xr.displayPixelWidth, xr.displayPixelHeight, xr.swapchain.width, xr.swapchain.height)) {
        static bool s_warned = false;
        if (!s_warned) {
            s_warned = true;
            uint32_t nw = 0, nh = 0;
            xr.modeTable.worstCaseAtlas(xr.displayPixelWidth, xr.displayPixelHeight, false, &nw, &nh);
            LOG_WARN("Rendering mode table needs %ux%u full-screen, larger than the %ux%u swapchain; "
                     "tiles are clamped to the swapchain (%s)",
                     nw, nh, xr.swapchain.width, xr.swapchain.height,
                     xr.renderingWorstCase.maxAtlasWidthPixels == 0
                         ? "the runtime states no display_info v28 worst case"
                         : "beyond the runtime's display_info v28 worst case");
        }
    }
    return changed;
}

static bool InitializeOpenXR(AppXrSession& xr, DxrWindowBackend requestedBackend) {
    uint32_t extCount = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr);
    std::vector<XrExtensionProperties> exts(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, exts.data());

    bool hasVulkan = false;
    bool hasWorkspaceInput = false;
    for (const auto& e : exts) {
        if (strcmp(e.extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME) == 0) hasVulkan = true;
        if (strcmp(e.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0) xr.hasDisplayInfoExt = true;
        if (strcmp(e.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) {
            xr.hasViewRigExt = true;
            xr.viewRigSpecVersion = e.extensionVersion;   // rig-scoped hand joints need >= 4
        }
        if (strcmp(e.extensionName, modelviewer::HandTracking::kExtensionName) == 0) xr.hasHandTrackingExt = true;
        if (strcmp(e.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0 &&
            modelviewer::CursorDepthWanted())
            xr.cursorDepthSpecVersion = e.extensionVersion;
        if (strcmp(e.extensionName, XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME) == 0) xr.hasXlibBindingExt = true;
        if (strcmp(e.extensionName, XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME) == 0) xr.hasWaylandBindingExt = true;
        if (strcmp(e.extensionName, XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME) == 0) xr.hasAtlasCaptureExt = true;
        if (strcmp(e.extensionName, XR_DXR_WEAVE_EXTENSION_NAME) == 0) xr.hasWeaveExt = true;
        if (strcmp(e.extensionName, XR_DXR_WORKSPACE_CLIENT_INPUT_EXTENSION_NAME) == 0) hasWorkspaceInput = true;
        if (strcmp(e.extensionName, XR_DXR_DEPTH_BUDGET_EXTENSION_NAME) == 0) {
            xr.hasDepthBudgetExt = true;
            xr.depthBudgetExtVersion = e.extensionVersion;
        }
    }
    if (!hasVulkan) { LOG_ERROR("XR_KHR_vulkan_enable not available"); return false; }

    std::vector<const char*> enabled;
    enabled.push_back(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
    if (xr.hasDisplayInfoExt) enabled.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
    if (xr.hasViewRigExt) enabled.push_back(XR_DXR_VIEW_RIG_EXTENSION_NAME);
    if (xr.hasHandTrackingExt) enabled.push_back(modelviewer::HandTracking::kExtensionName);
    LOG_INFO("XR_EXT_hand_tracking: %s", xr.hasHandTrackingExt ? "AVAILABLE" : "NOT FOUND");
    if (xr.cursorDepthSpecVersion > 0) enabled.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
    LOG_INFO("XR_DXR_cursor_depth: %s (spec v%u)", xr.cursorDepthSpecVersion ? "ENABLED" : "off",
             xr.cursorDepthSpecVersion);
    // Handle app: resolve the window platform BEFORE xrCreateInstance, so
    // exactly the binding extension the session will chain gets ENABLED.
    // Capability-probed (a connection attempt + what the server advertises),
    // never read from the session environment; an explicit --platform wins.
    // Nothing usable: hosted-NULL (no window binding).
    {
        std::string why;
        xr.windowBackend = DxrLinuxWindow::select(requestedBackend, xr.hasXlibBindingExt,
                                                  xr.hasWaylandBindingExt, &why);
        if (xr.windowBackend == DxrWindowBackend::Auto) {
            LOG_WARN("No usable window platform (%s) — hosted-NULL windowing", why.c_str());
        } else {
            LOG_INFO("Window platform: %s (requested %s) — %s", DxrLinuxWindow::backend_name(xr.windowBackend),
                     DxrLinuxWindow::backend_name(requestedBackend), why.c_str());
        }
    }
    if (xr.windowBackend == DxrWindowBackend::X11) enabled.push_back(XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME);
    if (xr.windowBackend == DxrWindowBackend::Wayland)
        enabled.push_back(XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME);
    if (xr.hasAtlasCaptureExt) enabled.push_back(XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME);
    // XR_DXR_weave carries xrWeaveSnapWindowRectDXR, the drag phase-snap the
    // client-owned window move routes every step through. Purely optional:
    // desktop Linux does not advertise it yet (runtime#1588), and the drag then
    // runs unsnapped rather than failing.
    if (xr.hasWeaveExt) enabled.push_back(XR_DXR_WEAVE_EXTENSION_NAME);
    // XR_DXR_depth_budget (ADR-040): opt in so the runtime publishes its rear
    // depth budget on XrViewState at xrLocateViews. Backend-independent — the
    // budget rides the locate, not the window binding.
    if (xr.hasDepthBudgetExt) enabled.push_back(XR_DXR_DEPTH_BUDGET_EXTENSION_NAME);
    // XR_DXR_workspace_client_input: inside the DisplayXR workspace the window
    // is hidden and the service owns the pointer and keyboard; this lets the
    // window helper drain the app's routed share and deliver it as ordinary
    // window events (displayxr-common's DxrLinuxWindow, armed by
    // attach_session). A no-op outside a workspace, so enable it whenever the
    // runtime advertises it.
    if (hasWorkspaceInput) enabled.push_back(XR_DXR_WORKSPACE_CLIENT_INPUT_EXTENSION_NAME);
    LOG_INFO("XR_DXR_workspace_client_input: %s", hasWorkspaceInput ? "ENABLED" : "NOT FOUND");
    LOG_INFO("XR_DXR_view_rig: %s", xr.hasViewRigExt ? "AVAILABLE" : "NOT FOUND");
    LOG_INFO("XR_DXR_xlib_window_binding: %s", xr.hasXlibBindingExt ? "AVAILABLE" : "NOT FOUND");
    LOG_INFO("XR_DXR_wayland_surface_binding: %s", xr.hasWaylandBindingExt ? "AVAILABLE" : "NOT FOUND");
    LOG_INFO("XR_DXR_atlas_capture: %s", xr.hasAtlasCaptureExt ? "AVAILABLE" : "NOT FOUND");
    LOG_INFO("XR_DXR_weave (drag phase-snap): %s", xr.hasWeaveExt ? "AVAILABLE" : "NOT FOUND");
    LOG_INFO("XR_DXR_depth_budget: %s (v%u)", xr.hasDepthBudgetExt ? "AVAILABLE" : "NOT FOUND",
             xr.depthBudgetExtVersion);

    XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(ci.applicationInfo.applicationName, "DXR Model Viewer",
            sizeof(ci.applicationInfo.applicationName) - 1);
    ci.applicationInfo.applicationVersion = 1;
    strncpy(ci.applicationInfo.engineName, "None", sizeof(ci.applicationInfo.engineName) - 1);
    ci.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    ci.enabledExtensionCount = (uint32_t)enabled.size();
    ci.enabledExtensionNames = enabled.data();
    XR_CHECK(xrCreateInstance(&ci, &xr.instance));

    XrSystemGetInfo si = {XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(xr.instance, &si, &xr.systemId));

    // runtime #1486/#1500: this app's per-frame view count comes from the ACTIVE
    // DXR rendering mode (sim_display's Quad mode = 4 views), so it must begin its
    // session with PRIMARY_MULTIVIEW_DXR — PRIMARY_STEREO now reports EXACTLY 2 and
    // rejects an xrEndFrame projection layer carrying more. One call here, before
    // the first xrEnumerateViewConfigurationViews (CreateSwapchains); the same
    // xr.viewConfigType feeds XrSessionBeginInfo + XrViewLocateInfo below.
    // Degrades to PRIMARY_STEREO on an older runtime.
    xr.viewConfigType = DxrSelectViewConfigType(xr.instance, xr.systemId);
    LOG_INFO("View configuration: %s", DxrViewConfigTypeName(xr.viewConfigType));

    { XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
      xrGetSystemProperties(xr.instance, xr.systemId, &sp);
      memcpy(xr.systemName, sp.systemName, sizeof(xr.systemName)); }

    if (xr.hasDisplayInfoExt) {
        XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
        XrDisplayInfoDXR di = {(XrStructureType)XR_TYPE_DISPLAY_INFO_DXR};
        XrDisplayDesktopPositionDXR desktopPos = {};
        desktopPos.type = XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
        // display_info v18: the full panel rect, for --rect clamping. Additive
        // and separately chained — an older runtime just leaves it zero.
        XrDisplayDesktopInfoDXR desktopInfo = {};
        desktopInfo.type = XR_TYPE_DISPLAY_DESKTOP_INFO_DXR;
        // display_info v28: the instance's worst case, which the atlas
        // swapchain is sized from (CreateSwapchains). An older runtime ignores
        // the struct and leaves it zero.
        XrDisplayRenderingWorstCaseDXR worstCase = {};
        worstCase.type = XR_TYPE_DISPLAY_RENDERING_WORST_CASE_DXR;
        desktopInfo.next = &worstCase;
        desktopPos.next = &desktopInfo;
        di.next = &desktopPos;
        sp.next = &di;
        if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.systemId, &sp))) {
            xr.renderingWorstCase = worstCase;
            xr.renderingWorstCase.next = nullptr;
            LOG_INFO("Rendering worst case (display_info v28): atlas %ux%u, view %ux%u, %u views%s",
                     worstCase.maxAtlasWidthPixels, worstCase.maxAtlasHeightPixels,
                     worstCase.maxViewWidthPixels, worstCase.maxViewHeightPixels, worstCase.maxViewCount,
                     worstCase.maxAtlasWidthPixels == 0 ? " (none stated: older runtime)" : "");
            xr.displayDesktopRect = desktopInfo.desktopRect;
            xr.displayPanelConfirmed = desktopInfo.isPanelConfirmed == XR_TRUE;
            LOG_INFO("Display desktop rect: (%d, %d) %dx%d panelConfirmed=%s device='%s'",
                     xr.displayDesktopRect.offset.x, xr.displayDesktopRect.offset.y,
                     xr.displayDesktopRect.extent.width, xr.displayDesktopRect.extent.height,
                     xr.displayPanelConfirmed ? "yes" : "no", desktopInfo.deviceName);
            xr.displayWidthM = di.displaySizeMeters.width;
            xr.displayHeightM = di.displaySizeMeters.height;
            xr.nominalViewerZ = di.nominalViewerPositionInDisplaySpace.z;
            xr.displayPixelWidth = di.displayPixelWidth;
            g_lookNominal[0] = di.nominalViewerPositionInDisplaySpace.x;
            g_lookNominal[1] = di.nominalViewerPositionInDisplaySpace.y;
            g_lookNominal[2] = di.nominalViewerPositionInDisplaySpace.z;
            g_lookDisplayPx = (float)di.displayPixelHeight;
            g_lookDisplayHeightM = di.displaySizeMeters.height;
            xr.displayPixelHeight = di.displayPixelHeight;
            xr.displayScreenLeft = desktopPos.left;
            xr.displayScreenTop = desktopPos.top;
        }
        xrGetInstanceProcAddr(xr.instance, "xrRequestDisplayRenderingModeDXR",
                              (PFN_xrVoidFunction*)&xr.pfnRequestDisplayRenderingModeEXT);
        xrGetInstanceProcAddr(xr.instance, "xrEnumerateDisplayRenderingModesDXR",
                              (PFN_xrVoidFunction*)&xr.pfnEnumerateDisplayRenderingModesEXT);
    }
    if (xr.hasAtlasCaptureExt) {
        xrGetInstanceProcAddr(xr.instance, "xrCaptureAtlasDXR",
                              (PFN_xrVoidFunction*)&xr.pfnCaptureAtlasEXT);
    }
    LOG_INFO("OpenXR initialized: %s", xr.systemName);
    return true;
}

static bool GetVulkanGraphicsRequirements(AppXrSession& xr) {
    PFN_xrGetVulkanGraphicsRequirementsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanGraphicsRequirementsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    XrGraphicsRequirementsVulkanKHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    return XR_SUCCEEDED(fn(xr.instance, xr.systemId, &req));
}

// Parse a space-separated extension list from an xrGetVulkan*ExtensionsKHR call.
static void SplitExtList(const std::string& s, std::vector<std::string>& out) {
    size_t i = 0;
    while (i < s.size()) {
        size_t e = s.find(' ', i); if (e == std::string::npos) e = s.size();
        std::string n = s.substr(i, e - i);
        if (!n.empty() && n[0] != '\0') out.push_back(n);
        i = e + 1;
    }
}

static bool CreateVulkanInstance(AppXrSession& xr, VkInstance& vkInstance) {
    PFN_xrGetVulkanInstanceExtensionsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanInstanceExtensionsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    uint32_t bufSize = 0;
    fn(xr.instance, xr.systemId, 0, &bufSize, nullptr);
    std::string extStr(bufSize, '\0');
    fn(xr.instance, xr.systemId, bufSize, &bufSize, extStr.data());
    std::vector<std::string> extNames; SplitExtList(extStr, extNames);
    // Linux: native Vulkan ICD — no MoltenVK portability enumeration (that's a
    // macOS-only requirement; adding it here would fail on a stock Linux loader).
    std::vector<const char*> extPtrs;
    for (auto& n : extNames) extPtrs.push_back(n.c_str());

    VkApplicationInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "DXR Model Viewer";
    ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &ai;
    ci.enabledExtensionCount = (uint32_t)extPtrs.size();
    ci.ppEnabledExtensionNames = extPtrs.data();
    VK_CHECK(vkCreateInstance(&ci, nullptr, &vkInstance));
    return true;
}

static bool GetVulkanPhysicalDevice(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice& pd) {
    PFN_xrGetVulkanGraphicsDeviceKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanGraphicsDeviceKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    XR_CHECK(fn(xr.instance, xr.systemId, vkInstance, &pd));
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
    LOG_INFO("GPU: %s", props.deviceName);
    return true;
}

static bool GetVulkanDeviceExtensions(AppXrSession& xr, std::vector<const char*>& exts,
                                      std::vector<std::string>& storage) {
    PFN_xrGetVulkanDeviceExtensionsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanDeviceExtensionsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    uint32_t bufSize = 0;
    fn(xr.instance, xr.systemId, 0, &bufSize, nullptr);
    std::string extStr(bufSize, '\0');
    fn(xr.instance, xr.systemId, bufSize, &bufSize, extStr.data());
    SplitExtList(extStr, storage);
    // No VK_KHR_portability_subset on Linux (MoltenVK-only).
    for (auto& n : storage) exts.push_back(n.c_str());
    return true;
}

static bool FindGraphicsQueueFamily(VkPhysicalDevice pd, uint32_t& idx) {
    uint32_t count = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, nullptr);
    std::vector<VkQueueFamilyProperties> fams(count);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, fams.data());
    for (uint32_t i = 0; i < count; i++)
        if (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { idx = i; return true; }
    return false;
}

static bool CreateVulkanDevice(VkPhysicalDevice pd, uint32_t qfi,
                               const std::vector<const char*>& exts, VkDevice& dev, VkQueue& queue) {
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {};
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = qfi; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures features = {};
    features.shaderInt64 = VK_TRUE;
    features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    VkPhysicalDeviceFeatures supported = {};
    vkGetPhysicalDeviceFeatures(pd, &supported);
    features.samplerAnisotropy = supported.samplerAnisotropy;
    VkDeviceCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    ci.queueCreateInfoCount = 1; ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = (uint32_t)exts.size(); ci.ppEnabledExtensionNames = exts.data();
    ci.pEnabledFeatures = &features;
    VK_CHECK(vkCreateDevice(pd, &ci, nullptr, &dev));
    vkGetDeviceQueue(dev, qfi, 0, &queue);
    return true;
}

// hosted-NULL: chain ONLY the Vulkan graphics binding — no window binding, so
// the runtime self-creates the presentation window.
static bool CreateSession(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice pd,
                          VkDevice dev, uint32_t qfi) {
    XrGraphicsBindingVulkanKHR vkBinding = {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    vkBinding.instance = vkInstance;
    vkBinding.physicalDevice = pd;
    vkBinding.device = dev;
    vkBinding.queueFamilyIndex = qfi;
    vkBinding.queueIndex = 0;

    // Handle app: the window helper hands back the binding for whichever
    // platform it is on (XR_DXR_xlib_window_binding, or
    // XR_DXR_wayland_surface_binding + its surface-geometry struct), bound to
    // the CONTENT (never the header bar), with transparentBackgroundEnabled
    // set when the window is transparent-capable — exactly as
    // windows/xr_session.cpp sets it unconditionally: the runtime picks the
    // swapchain's compositeAlpha here and cannot change it later, so Ctrl+T
    // can only work if the session was created this way. Opaque mode then
    // writes alpha = 1 throughout, which a PRE_MULTIPLIED surface composites
    // identically to a non-transparent session. hosted-NULL: Vulkan only.
    const bool useAppWindow = xr.hasAppWindow;

    XrSessionCreateInfo si = {XR_TYPE_SESSION_CREATE_INFO};
    si.next = useAppWindow ? g_window.session_binding_chain(&vkBinding) : (const void*)&vkBinding;
    si.systemId = xr.systemId;
    XR_CHECK(xrCreateSession(xr.instance, &si, &xr.session));
    if (useAppWindow) {
        // Arms the per-frame geometry feed (Wayland); a no-op on X11.
        g_window.attach_session(xr.instance, xr.session);
    }
    LOG_INFO("Session created (%s%s)", useAppWindow ? g_window.describe().c_str() : "hosted-NULL",
             (useAppWindow && g_transparentCapable)
                 ? (g_transparentBg ? ", transparent-capable — starting TRANSPARENT"
                                    : ", transparent-capable — starting opaque (Ctrl+T toggles)")
                 : ", opaque only (no Ctrl+T)");

    // Drag-time window-origin phase snap (runtime#1588). Resolved here and
    // used by the client-owned RMB drag; identity when the runtime does not
    // serve it, which is the case on desktop Linux until PR#1592 lands.
    if (useAppWindow) {
        uint32_t cw = 0, ch = 0;
        g_window.current_size(&cw, &ch);
        g_weaveSnap.attach(xr.instance, xr.session, cw, ch);
        g_window.set_snap_provider(&DxrWeaveSnap::callback, &g_weaveSnap);
        LOG_INFO("xrWeaveSnapWindowRectDXR: %s — a window drag %s",
                 g_weaveSnap.available() ? "RESOLVED" : "unavailable on this runtime",
                 g_weaveSnap.available()
                     ? "will be phase-snapped by the display processor"
                     : "lands on the raw pointer position (identity snap)");
    }

    RefreshRenderingModes(xr);
    return true;
}

static bool CreateSpaces(AppXrSession& xr) {
    XrReferenceSpaceCreateInfo ci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    ci.poseInReferenceSpace = {{0,0,0,1},{0,0,0}};
    XR_CHECK(xrCreateReferenceSpace(xr.session, &ci, &xr.localSpace));
    return true;
}

static bool CreateSwapchains(AppXrSession& xr) {
    uint32_t viewCount = 0;
    xrEnumerateViewConfigurationViews(xr.instance, xr.systemId, xr.viewConfigType, 0, &viewCount, nullptr);
    std::vector<XrViewConfigurationView> views(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(xr.instance, xr.systemId, xr.viewConfigType, viewCount, &viewCount, views.data());
    xr.maxViewCount = viewCount;
    LOG_INFO("View config: %u views reported by runtime", viewCount);

    uint32_t fmtCount = 0;
    xrEnumerateSwapchainFormats(xr.session, 0, &fmtCount, nullptr);
    std::vector<int64_t> fmts(fmtCount);
    xrEnumerateSwapchainFormats(xr.session, fmtCount, &fmtCount, fmts.data());
    int64_t selectedFmt = fmts.empty() ? VK_FORMAT_B8G8R8A8_UNORM : fmts[0];
    for (auto f : fmts) {
        if (f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_R8G8B8A8_SRGB) { selectedFmt = f; break; }
        if (f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_R8G8B8A8_UNORM) selectedFmt = f;
    }

    // Size the swapchain to fit the largest atlas across all advertised modes
    // (mirrors macos/main.mm — worst-case-sized, per ADR-010).
    uint32_t w = views.empty() ? 1280 : views[0].recommendedImageRectWidth * 2;
    uint32_t h = views.empty() ? 720  : views[0].recommendedImageRectHeight;
    if (xr.displayPixelWidth > 0 && xr.displayPixelHeight > 0) {
        w = xr.displayPixelWidth; h = xr.displayPixelHeight;
        for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
            uint32_t aw = (uint32_t)((double)xr.renderingModeTileColumns[i] * xr.renderingModeScaleX[i] * (double)xr.displayPixelWidth);
            uint32_t ah = (uint32_t)((double)xr.renderingModeTileRows[i] * xr.renderingModeScaleY[i] * (double)xr.displayPixelHeight);
            if (aw > w) w = aw;
            if (ah > h) h = ah;
        }
    }
    // display_info v28: never smaller than the runtime's stated worst case, so a
    // live 3D-mode switch (or a move to another screen) always fits without
    // recreating the swapchain. All zero on an older runtime: the size above stands.
    {
        const uint32_t cw = w, ch = h;
        dxr::SizeFromWorstCase(xr.renderingWorstCase, false, cw, ch, &w, &h);
        LOG_INFO("Swapchain sizing: computed %ux%u, runtime worst case %ux%u -> %ux%u", cw, ch,
                 xr.renderingWorstCase.maxAtlasWidthPixels, xr.renderingWorstCase.maxAtlasHeightPixels, w, h);
    }

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    // TRANSFER_SRC is what lets the click-through pass downscale-blit the
    // frame's own alpha out of the atlas (linux/clickthrough.cpp) instead of
    // re-rendering the model into a scratch raster. The compositor happens to
    // add this bit unconditionally today (comp_swapchain.c), but relying on
    // that would be relying on someone else's implementation detail.
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                     XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT;
    sci.format = selectedFmt;
    sci.sampleCount = 1;
    sci.width = w; sci.height = h;
    sci.faceCount = 1; sci.arraySize = 1; sci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(xr.session, &sci, &xr.swapchain.swapchain));
    xr.swapchain.width = w; xr.swapchain.height = h; xr.swapchain.format = selectedFmt;

    uint32_t imgCount = 0;
    xrEnumerateSwapchainImages(xr.swapchain.swapchain, 0, &imgCount, nullptr);
    xr.swapchain.imageCount = imgCount;
    LOG_INFO("Swapchain: %ux%u, %u images, format=%lld", w, h, imgCount, (long long)selectedFmt);
    return true;
}

static void PollEvents(AppXrSession& xr) {
    XrEventDataBuffer event = {};
    event.type = XR_TYPE_EVENT_DATA_BUFFER;
    while (xrPollEvent(xr.instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* ssc = (XrEventDataSessionStateChanged*)&event;
            xr.sessionState = ssc->state;
            if (ssc->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = xr.viewConfigType;
                xrBeginSession(xr.session, &bi);
                xr.sessionRunning = true;
            } else if (ssc->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(xr.session);
                xr.sessionRunning = false;
            } else if (ssc->state == XR_SESSION_STATE_EXITING) {
                xr.exitRequested = true;
            }
        } else if (event.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
            // Runtime / workspace controller switched rendering mode on us —
            // follow it so the per-frame re-assert tracks the display's actual
            // mode instead of fighting it (keeps the app view-config agnostic).
            auto* rmc = (XrEventDataRenderingModeChangedDXR*)&event;
            if (rmc->currentModeIndex < xr.renderingModeCount) {
                xr.currentRenderingMode = rmc->currentModeIndex;
                LOG_INFO("Rendering mode changed by runtime -> %u", rmc->currentModeIndex);
            }
        } else if (event.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR) {
            // display_info v27: the 3D mode was switched live — the table
            // changed, the index did not. Re-read it; the per-frame view count,
            // tile layout and per-view render size follow from the arrays.
            dxr::RenderingModeTableChange change;
            if (dxr::DecodeRenderingModeTableChanged((const XrEventDataBaseHeader*)&event, &change)) {
                LOG_INFO("Rendering mode table changed (active mode %u): re-reading it",
                         change.activeModeIndex);
                RefreshRenderingModes(xr);
                if (change.activeModeIndex < xr.renderingModeCount) {
                    xr.currentRenderingMode = change.activeModeIndex;
                }
                if (change.recreateSwapchains) {
                    static bool s_recreateWarned = false;
                    if (!s_recreateWarned) {
                        s_recreateWarned = true;
                        LOG_WARN("Rendering mode table change asks for swapchain recreation; not "
                                 "implemented — keeping the swapchain (the runtime resamples)");
                    }
                }
            }
        }
        event.type = XR_TYPE_EVENT_DATA_BUFFER;
    }
}

static bool BeginFrame(AppXrSession& xr, XrFrameState& fs) {
    fs = {XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(xr.session, nullptr, &fs))) return false;
    return XR_SUCCEEDED(xrBeginFrame(xr.session, nullptr));
}
static bool AcquireSwapchainImage(AppXrSession& xr, uint32_t& imageIndex) {
    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(xr.swapchain.swapchain, &ai, &imageIndex))) return false;
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 1000000000;
    return XR_SUCCEEDED(xrWaitSwapchainImage(xr.swapchain.swapchain, &wi));
}
static void ReleaseSwapchainImage(AppXrSession& xr) {
    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(xr.swapchain.swapchain, &ri);
}
/*!
 * The `standalone` predicate dxr::ResolveClipPlanes takes — the Windows leg's
 * IsStandaloneSession, verbatim: true when no workspace controller arbitrates
 * behind us (a non-controller session under a workspace cannot request modes,
 * and its per-app transparent path is bypassed, so it must not self-clip).
 * Only consulted for the no-budget fallback; a runtime budget wins.
 */
static bool IsStandaloneSession(const AppXrSession& xr) {
    return (xr.renderingModeCount == 0) ||
           (xr.currentRenderingMode < xr.renderingModeCount &&
            xr.renderingModeIsRequestable[xr.currentRenderingMode]);
}

/*!
 * Log the rear depth budget the runtime handed us, on change only — never per
 * frame. The runtime time-ramps farOffsetVH (~300 ms open, ~150 ms close), so a
 * raw "on every change" would print every ramp step; this prints on every STATE
 * change (the ramp's start, with the value it started from) and again once the
 * value has SETTLED (unchanged for two consecutive locates) at something other
 * than what was last printed — i.e. the ramp's end. `applied` is what
 * dxr::ResolveClipPlanes actually used (1000 whenever the frame is opaque).
 */
static void LogRearDepthBudget(const XrRearDepthBudgetDXR* budget, float applied, bool transparent,
                               bool standalone) {
    static bool s_haveLogged = false;
    static bool s_lastHadBudget = false;
    static int s_lastState = -1;
    static float s_lastLoggedVH = -1.0f, s_lastLoggedApplied = -1.0f, s_prevVH = -1.0f;
    static bool s_lastTransparent = false;

    if (budget == nullptr) {
        if (!s_haveLogged || s_lastHadBudget) {
            s_haveLogged = true;
            s_lastHadBudget = false;
            LOG_INFO("Rear depth budget: none from the runtime — fallback rule, applied farOffsetVH=%.0f "
                     "(transparent=%d standalone=%d)", applied, transparent ? 1 : 0, standalone ? 1 : 0);
        }
        return;
    }
    const float vh = budget->farOffsetVH;
    const bool stateChanged = !s_lastHadBudget || (int)budget->state != s_lastState;
    const bool settled = (vh == s_prevVH) && (vh != s_lastLoggedVH || applied != s_lastLoggedApplied);
    const bool transparentChanged = transparent != s_lastTransparent;
    s_prevVH = vh;
    if (!stateChanged && !settled && !transparentChanged) return;
    s_haveLogged = true;
    s_lastHadBudget = true;
    s_lastState = (int)budget->state;
    s_lastLoggedVH = vh;
    s_lastLoggedApplied = applied;
    s_lastTransparent = transparent;
    LOG_INFO("Rear depth budget: state=%s farOffsetVH=%.2f (%.3f m) -> applied farOffsetVH=%.2f%s "
             "(transparent=%d standalone=%d)",
             dxr::RearDepthBudgetStateName(budget->state), vh, budget->farOffsetMeters, applied,
             (transparent && applied < 1000.0f) ? " [rear clip ON]" : " [no rear clip]",
             transparent ? 1 : 0, standalone ? 1 : 0);
}

// `overLayer` (the in-app browser's page) goes last, over the projection.
static XrResult EndFrame(AppXrSession& xr, XrTime displayTime,
                     XrCompositionLayerProjectionView* projViews, uint32_t viewCount,
                     const void* frameEndNext = nullptr,
                     const XrCompositionLayerBaseHeader* overLayer = nullptr) {
    XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.space = xr.localSpace;
    layer.viewCount = viewCount;
    layer.views = projViews;
    const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&layer, overLayer};
    XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
    ei.next = frameEndNext;
    ei.displayTime = displayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = overLayer != nullptr ? 2 : 1; ei.layers = layers;
    return xrEndFrame(xr.session, &ei);
}
static void CleanupOpenXR(AppXrSession& xr) {
    if (xr.swapchain.swapchain) xrDestroySwapchain(xr.swapchain.swapchain);
    if (xr.localSpace) xrDestroySpace(xr.localSpace);
    if (xr.session) xrDestroySession(xr.session);
    if (xr.instance) xrDestroyInstance(xr.instance);
    xr.swapchain.swapchain = XR_NULL_HANDLE;
    xr.localSpace = XR_NULL_HANDLE;
    xr.session = XR_NULL_HANDLE;
    xr.instance = XR_NULL_HANDLE;
}

// ============================================================================
// App-owned window (handle app) — displayxr::linux_window, X11 or Wayland
// ============================================================================

static const unsigned int kDefaultWindowW = 1920;
static const unsigned int kDefaultWindowH = 1080;

// Create the app-owned window for the viewer.
//
// Two shapes, per INV-1.3:
//   * PANEL-SIZED (MODEL_WINDOW asks for exactly the panel's pixel size) —
//     genuinely FULLSCREEN on the panel's monitor/output (the helper's X11
//     EWMH recipe; on Wayland set_fullscreen on the panel's wl_output once the
//     surface is mapped).
//   * WINDOWED (the default: 1920x1080 centred on the panel) — a client-side
//     header bar, and a drag the app owns on X11 so every move goes through
//     xrWeaveSnapWindowRectDXR first (runtime#1588). Right-button drag moves
//     the window anywhere (the dxr::RmbWindowDrag convention the Windows
//     borderless overlay uses) — the LEFT button stays the model orbit, as on
//     Windows and macOS. DXR_X11_WM_DECORATIONS=1 restores a decorated,
//     WM-dragged X11 window (and gives up the phase snap).
//
// MODEL_WINDOW="WxH+X+Y" overrides the size/position (X,Y absolute
// virtual-desktop px, X11 only; WxH alone re-centres on the panel).
// --rect=X,Y,W,H overrides both, on X11 AND Wayland: the content lands at
// exactly that desktop device-px rect (request_initial_rect), windowed.
// Returns false when no window could be made; the caller then falls back to
// hosted-NULL (also the CI-safe path).
static bool CreateAppWindow(AppXrSession& xr) {
    if (xr.windowBackend == DxrWindowBackend::Auto) return false;

    unsigned int w = kDefaultWindowW, h = kDefaultWindowH;
    const bool panelKnown = xr.displayPixelWidth > 0 && xr.displayPixelHeight > 0;
    const int prx = xr.displayScreenLeft, pry = xr.displayScreenTop;
    const int prw = (int)xr.displayPixelWidth, prh = (int)xr.displayPixelHeight;
    bool explicitPos = false;
    int px = 0, py = 0;

    // MODEL_WINDOW="WxH+X+Y" override (X,Y absolute virtual-desktop px); WxH
    // alone re-centres on the panel.
    if (const char* wenv = getenv("MODEL_WINDOW")) {
        unsigned int ow = 0, oh = 0; int ox = 0, oy = 0;
        int n = sscanf(wenv, "%ux%u+%d+%d", &ow, &oh, &ox, &oy);
        if (n >= 2 && ow > 0 && oh > 0) {
            w = ow; h = oh;
            if (n >= 4) { explicitPos = true; px = ox; py = oy; }
            LOG_INFO("MODEL_WINDOW override: %ux%u%s", w, h, n >= 4 ? " at an absolute position" : "");
        }
    }
    // --rect wins over MODEL_WINDOW and the default: it is this launch's
    // explicit statement of where the content goes (the undock contract).
    // Same policy as the Windows leg: exactly the rect the caller measured,
    // nudged INTO the panel only when the runtime confirmed the panel.
    int32_t rectX = 0, rectY = 0;
    if (g_launchHasRect) {
        rectX = g_launchRectX;
        rectY = g_launchRectY;
        LOG_INFO("Undock rect requested: (%d,%d %dx%d)", rectX, rectY, g_launchRectW, g_launchRectH);
        dxr::ClampRectIntoPanel(rectX, rectY, g_launchRectW, g_launchRectH, xr.displayDesktopRect.offset.x,
                                xr.displayDesktopRect.offset.y, xr.displayDesktopRect.extent.width,
                                xr.displayDesktopRect.extent.height, xr.displayPanelConfirmed);
        LOG_INFO("Undock rect final: (%d,%d %dx%d) panel-confirmed=%d panel-rect=(%d,%d %dx%d)", rectX, rectY,
                 g_launchRectW, g_launchRectH, (int)xr.displayPanelConfirmed, xr.displayDesktopRect.offset.x,
                 xr.displayDesktopRect.offset.y, xr.displayDesktopRect.extent.width,
                 xr.displayDesktopRect.extent.height);
        w = (unsigned int)g_launchRectW;
        h = (unsigned int)g_launchRectH;
        explicitPos = true;
        px = rectX;
        py = rectY;
        g_window.request_initial_rect(rectX, rectY, (uint32_t)g_launchRectW, (uint32_t)g_launchRectH);
    }
    if (!explicitPos && panelKnown) {
        px = prx + (prw - (int)w) / 2;
        py = pry + (prh - (int)h) / 2;
        LOG_INFO("3D panel (display_info) %dx%d at (%d,%d) — centering %ux%u window at (%d,%d)",
                 prw, prh, prx, pry, w, h, px, py);
    }

    DxrLinuxWindowDesc desc;
    desc.width = w;
    desc.height = h;
    desc.panel_left = prx;
    desc.panel_top = pry;
    desc.panel_width = (uint32_t)prw;
    desc.panel_height = (uint32_t)prh;
    static std::string s_createTitle;
    s_createTitle = "DXR Model Viewer";
    if (!g_launchTitle.empty()) s_createTitle += " - " + g_launchTitle;
    desc.title = s_createTitle.c_str();
    desc.app_id = "com.displayxr.modelviewer";
    desc.transparent = g_transparentCapable;
    desc.x11_header_bar = true;      // the snapped drag needs a client-side bar on X11
    desc.x11_drag_button = 3;        // RMB drags; LMB stays the model orbit
    desc.wayland_drag_button = 3;    // ...the same gesture on Wayland (compositor move)
    desc.keep_above = g_transparentCapable && g_transparentBg;
    desc.transparent_background = g_transparentCapable && g_transparentBg;   // no header bar while transparent
    desc.has_position = explicitPos || panelKnown;
    desc.x = px;
    desc.y = py;
    // Panel-sized = fullscreen on the panel, on Wayland as on X11 (INV-1.3).
    // (A --rect window is always windowed: request_initial_rect overrides.)
    desc.fullscreen_on_wayland = !g_launchHasRect && panelKnown && (int)w == prw && (int)h == prh;

    if (!g_window.create(xr.windowBackend, desc)) {
        LOG_WARN("%s window creation failed — using hosted-NULL windowing",
                 DxrLinuxWindow::backend_name(xr.windowBackend));
        return false;
    }
    xr.hasAppWindow = true;
    g_windowTitle = desc.title;
    if (g_transparentCapable && !g_window.is_transparent()) {
        // X11 screen without an ARGB visual: the handle path stays (it is what
        // weaves window-relative); only transparency is lost.
        g_transparentCapable = false;
        g_transparentBg = false;
    }
    uint32_t cw = 0, ch = 0;
    g_window.current_size(&cw, &ch);
    LOG_INFO("Created %ux%u %s window on %s — %s", cw, ch,
             g_window.is_transparent() ? "transparent-capable" : "opaque",
             g_window.connection_description().c_str(),
             (g_window.is_fullscreen() || desc.fullscreen_on_wayland && xr.windowBackend == DxrWindowBackend::Wayland)
                 ? "fullscreen on the panel" : "windowed, header bar + RMB drag");
    return true;
}

// ============================================================================
// Bundled-scene auto-load
// ============================================================================

static std::string ExeDir() {
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    return std::string(dirname(buf));
}
static bool FileExists(const std::string& p) {
    struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// --pose SIGN CONVENTION — identical to the Windows leg (windows/main.cpp,
// kPoseYawSign / kPosePitchSign, where the derivation and the measurement
// against the page's own thumbnail are recorded). The page rotates the
// SUBJECT under a fixed camera; this viewer orbits the display rig around a
// fixed subject, so both axes invert: rig yaw = -page yaw, rig pitch =
// -page pitch. `--pose=0,0` is bit-for-bit the unposed framing. Zoom needs no
// sign: the rig divides the fit vHeight by scaleFactor.
static constexpr float kPoseYawSign = -1.0f;
static constexpr float kPosePitchSign = -1.0f;

//! Fold a --pose launch hint into the just-computed framed pose (g_fit*).
//! The rig's own pitch clamp (+/-1.4 rad, as on Windows) is the authority on
//! what the camera may reach. Auto-orbit is not touched here: while the
//! window is transparent (an undock) the turntable is held anyway — see the
//! auto-orbit gate — so the view holds the opening pose until the user drags.
static void ApplyLaunchPose() {
    if (!g_hasLaunchPose) return;
    float pitchRad = kPosePitchSign * g_launchPosePitchDeg * 0.0174532925f;
    if (pitchRad > 1.4f) pitchRad = 1.4f;
    if (pitchRad < -1.4f) pitchRad = -1.4f;
    g_fitYaw = kPoseYawSign * g_launchPoseYawDeg * 0.0174532925f;
    g_fitPitch = pitchRad;
    g_fitZoom = (g_launchPoseZoom > 0.0f) ? g_launchPoseZoom : 1.0f;
    LOG_INFO("Launch pose applied: page yaw=%.1fdeg pitch=%.1fdeg zoom=%.2f -> "
             "rig yaw=%.1fdeg pitch=%.1fdeg scaleFactor=%.2f",
             g_launchPoseYawDeg, g_launchPosePitchDeg, g_launchPoseZoom,
             g_fitYaw * 57.2957795f, g_fitPitch * 57.2957795f, g_fitZoom);
}

// The HUD's UI scale (= the chrome's px per dp): DXR_MODELVIEWER_UI_SCALE, else the
// panel's density in quarter steps from 110 dpi, 1..3.
static float ChromeUiScale(const AppXrSession& xr) {
    if (const char* e = getenv("DXR_MODELVIEWER_UI_SCALE"); e && atof(e) > 0.0) return (float)atof(e);
    if (xr.displayPixelWidth > 0 && xr.displayWidthM > 0.0f) {
        const double dpi = (double)xr.displayPixelWidth / ((double)xr.displayWidthM / 0.0254);
        const double q = std::floor(dpi / 110.0 * 4.0 + 0.5) / 4.0;
        return (float)std::min(3.0, std::max(1.0, q));
    }
    return 1.0f;
}

static void ApplyAutoFitForLoadedScene() {
    // Auto-rotate for the new model (common/model_auto_rotate.h): off for a model
    // with animation clips, on for a static one; M / the dock toggle it after,
    // and a view reset keeps the user's choice (UpdateCameraMovement leaves it).
    g_input.animateEnabled = modelviewer::AutoRotateAtLoad(g_modelRenderer.hasAnimations(), false);
    LOG_INFO("Auto-rotate: %s at load (%s model)", g_input.animateEnabled ? "on" : "off",
             g_modelRenderer.hasAnimations() ? "animated" : "static");
    // Two or more clips: Auto (common/model_clip_sequencer.h).
    g_autoAnimation.modelLoaded(g_modelRenderer, false);
    if (g_autoAnimation.on()) LOG_INFO("Auto animation: on at load");
    float center[3], extent[3];
    const bool ok = g_modelRenderer.getRobustSceneBounds(0.05f, 0.95f, center, extent);
    // Robust centring (#192, the default; common/model_fit.h): area-weighted
    // median pivot, 75th-percentile screen plane, 1st-99th percentile extents
    // capped by the full box at 90% — the web SDK's addModel rule
    // (displayxr-web#327). DXR_MODELVIEWER_CENTER=box restores the AABB rule.
    g_robustDelta[0] = g_robustDelta[1] = g_robustDelta[2] = 0.0f;
    g_screenPlaneShift = 0.0f;
    bool robustCentring = false;
    float lookBoxC[3] = {0.0f, 0.0f, 0.0f}, lookBoxE[3] = {0.0f, 0.0f, 0.0f};  // the full box, for the look-around room
    if (ok) {
        const float boxCenter[3] = {center[0], center[1], center[2]};
        const float boxExtent[3] = {extent[0], extent[1], extent[2]};
        for (int i = 0; i < 3; ++i) lookBoxC[i] = boxCenter[i], lookBoxE[i] = boxExtent[i];
        const char* how = modelviewer::ApplyCentering(
            g_modelRenderer, modelviewer::CenteringFromString(std::getenv("DXR_MODELVIEWER_CENTER")),
            g_fitFill, center, extent, g_robustDelta, &g_screenPlaneShift);
        robustCentring = how[0] == 'r';
        if (robustCentring) {
            const float front = modelviewer::DepthFrontFromString(std::getenv("DXR_MODELVIEWER_SHIFT_ANGLE"));
            g_screenPlane.set(g_modelRenderer.getDepthPoints(), center, front, g_screenPlaneShift);
            if (g_screenPlane.followsTurn())
                LOG_INFO("Screen-plane shift: follows the turn, %.3f of the depth in front of the glass", front);
        } else {
            g_screenPlane.setFixed(g_screenPlaneShift);
        }
        LOG_INFO("Centering: %s - box centre=(%.3f, %.3f, %.3f) extent=(%.3f, %.3f, %.3f) -> "
                 "pivot=(%.3f, %.3f, %.3f) screen-plane z=%.3f fit extent=(%.3f, %.3f, %.3f)",
                 how, boxCenter[0], boxCenter[1], boxCenter[2], boxExtent[0], boxExtent[1], boxExtent[2],
                 center[0], center[1], center[2], center[2] - g_screenPlaneShift,
                 extent[0], extent[1], extent[2]);
    }
    if (ok) {
        g_fitCenter[0] = center[0]; g_fitCenter[1] = center[1]; g_fitCenter[2] = center[2];
        g_fitExtentH = extent[1];
        g_fitExtentD = extent[2];
        // The whole of it, chrome or not (common/model_safe_area.h). Only under
        // DXR_MODELVIEWER_FIT_SAFE_AREA=1 does the fit frame against the rect the
        // chrome leaves (under the top bar, left of the right rail in landscape /
        // above the bottom dock in portrait) and centre the model in it. The two locals below
        // deliberately shadow the window size for the viewport line, so the fit's
        // viewport IS that rect (only its aspect counts); vH is scaled back to
        // the window's after the fit.
        {
            float frac[4];
            mvbrowser::chrome_content_area((float)::g_windowW, (float)::g_windowH, g_chromeDpScale, nullptr, false,
                                           g_chromeShown && !g_transparentBg, frac);
            g_fitSafe = modelviewer::SafeAreaFrom(frac);
            LOG_INFO("Auto-fit framing area: x %.3f..%.3f y %.3f..%.3f of %ux%u%s", g_fitSafe.x0, g_fitSafe.x1,
                     g_fitSafe.y0, g_fitSafe.y1, ::g_windowW, ::g_windowH, g_fitSafe.Full() ? " (whole window)" : "");
        }
        const float g_windowW = (float)::g_windowW * (g_fitSafe.x1 - g_fitSafe.x0);
        const float g_windowH = (float)::g_windowH * (g_fitSafe.y1 - g_fitSafe.y0);
        // Viewport: the app-owned X window when we have one, else the runtime's
        // presentation surface (the panel). Only its aspect matters.
        const float viewportW = (float)g_windowW, viewportH = (float)g_windowH;
        // The portrait rule (common/model_fit.h) needs the turn radii about the
        // pivot; under box centring there are none and the web rule applies.
        float r99 = 0.0f, rMax = 0.0f;
        if (!(robustCentring && g_modelRenderer.getTurnRadii(&r99, &rMax))) r99 = rMax = 0.0f;
        const modelviewer::FitContent content = modelviewer::MakeFitContent(extent, r99, rMax);
        const float sweptW = content.sweptW;
        float vh = modelviewer::FitVHeightContent(content, viewportW, viewportH, g_fitFill);
        g_fitExtentW = sweptW;
        if (!(vh > 1e-3f)) vh = kDefaultVirtualDisplayHeightM;
        vh *= modelviewer::SafeVHeightScale(g_fitSafe);  // the safe rect's vH -> the window's
        // Room for the look-around (common/model_safe_area.h): the full box, seen from the
        // display's NOMINAL viewer (+-8.5 deg), inside the safe rect; at most a 15% shrink.
        // Skipped in see-through, under --vh and without display info.
        if (!g_transparentBg && !(g_vhOverride > 0.0f) && g_lookDisplayPx > 0.0f && ::g_windowW > 0 && ::g_windowH > 0 &&
            modelviewer::LookRoomEnabled(std::getenv("DXR_MODELVIEWER_LOOK_ROOM"))) {
            const XrQuaternionf rest = {0.0f, 0.0f, 0.0f, 1.0f};
            const float sc = modelviewer::NominalLookAroundScaleForFit(
                lookBoxC, lookBoxE, center, g_screenPlane.shiftFor(rest),
                vh, (float)::g_windowW / (float)::g_windowH, (float)::g_windowH, g_lookDisplayPx, g_lookDisplayHeightM,
                g_lookNominal, g_fitSafe);
            LOG_INFO("Auto-fit look-around: scale %.3f (vHeight %.3f -> %.3f; nominal viewer %.3f, %.3f, %.3f m)",
                     sc, vh, vh / sc, g_lookNominal[0], g_lookNominal[1], g_lookNominal[2]);
            vh /= sc;
        }
        // --vh wins over the fit: the caller is asserting the scale the asset
        // was authored at; auto-fit's job is to guess one when nobody said.
        if (g_vhOverride > 0.0f) {
            LOG_INFO("Auto-fit: vHeight pinned to %.3f m by --vh (fit would have used %.3f)",
                     g_vhOverride, vh);
            vh = g_vhOverride;
        }
        g_fitVHeight = vh;
        g_fitYaw = 0.0f; g_fitPitch = 0.0f; g_fitZoom = 1.0f;
        ApplyLaunchPose();
        const bool haveViewport = (viewportW > 0.0f && viewportH > 0.0f);
        const float aspect = haveViewport ? (viewportW / viewportH) : 0.0f;
        const char* boundBy = !haveViewport
                            ? "height (no viewport)"
                            : modelviewer::FitBoundByContent(content, aspect, g_fitFill);
        LOG_INFO("Auto-fit: center=(%.3f,%.3f,%.3f) extent W=%.3f H=%.3f D=%.3f swept-W=%.3f "
                 "viewport=%.0fx%.0f (aspect %.3f) bound-by=%s fill=%.2f%s vHeight=%.3f",
                 center[0], center[1], center[2], extent[0], extent[1], extent[2], sweptW,
                 viewportW, viewportH, aspect, boundBy, g_fitFill, g_marginPinned ? " (--margin)" : "",
                 vh);
    } else {
        g_fitCenter[0] = g_fitCenter[1] = g_fitCenter[2] = 0.0f;
        g_fitExtentW = g_fitExtentH = g_fitExtentD = 0.0f;
        g_fitVHeight = (g_vhOverride > 0.0f) ? g_vhOverride : kDefaultVirtualDisplayHeightM;
        g_fitYaw = 0.0f; g_fitPitch = 0.0f; g_fitZoom = 1.0f;
    }
    g_fitValid = ok;

    // Land the live rig on the framed pose (SPACE returns to exactly this).
    g_input.cameraPosX = g_fitCenter[0];
    g_input.cameraPosY = g_fitCenter[1];
    g_input.cameraPosZ = g_fitCenter[2];
    g_input.yaw = g_fitYaw;
    g_input.pitch = g_fitPitch;
    g_input.viewParams.virtualDisplayHeight = g_fitVHeight;
    g_input.viewParams.scaleFactor = g_fitZoom;
    g_input.initialVirtualDisplayHeight = g_fitVHeight;
    g_input.transitioning = false;
    g_orbitMotion.stop();  // a new model frames at once: no coast carried over
}

// A bundled environment.hdr, when present next to the exe, becomes the IBL
// source at startup (issue #70). Absent, the viewer keeps the procedural
// analytic sky — purely additive, and the HUD/log names whichever is active so
// a reference capture is self-documenting.
static void TryAutoLoadBundledEnvironment() {
    std::string dir = ExeDir();
    if (dir.empty()) return;
    std::string path = dir + "/environment.hdr";
    if (!FileExists(path)) {
        LOG_INFO("No bundled environment.hdr (using the procedural analytic sky)");
        return;
    }
    if (g_modelRenderer.setEnvironment(path.c_str())) {
        LOG_INFO("Environment: %s", g_modelRenderer.environmentName().c_str());
    }
}

static void NoteModelLoaded(const std::string &path, bool userFile = true);  // below g_thumbs
// Models load in the background (model_load_queue.h): a wait animation takes the old
// model's place until the new one is ready. Pumped between frames.
static modelviewer::ModelLoadQueue g_loads;
// While the Library shows, the missing pictures of the user's models in it are made
// without opening them (thumbnail_backfill.h). Ticked between frames, after g_loads.
static mvbrowser::ThumbnailBackfill g_backfill;
// What to do once a load landed (on the render thread, after the swap): `ok` false =
// it failed and the old model stays.
using LoadLanded = std::function<void(bool ok)>;
static void StartModelLoad(const std::string &path, LoadLanded landed);

static void TryAutoLoadBundledScene() {
    std::string dir = ExeDir();
    if (dir.empty()) return;
    std::string path = dir + "/sample.glb";
    if (!FileExists(path)) { LOG_INFO("No bundled model at %s (skipping)", path.c_str()); return; }
    if (!model_validate_file(path)) return;
    LOG_INFO("Auto-loading bundled model: %s", path.c_str());
    StartModelLoad(path, [path](bool ok) {
        if (!ok) { LOG_WARN("Auto-load failed for %s", path.c_str()); return; }
        g_loadedFileName = model_basename(path);
        LOG_INFO("Loaded %s (%s)", g_loadedFileName.c_str(), model_filesize_str(path).c_str());
        ApplyAutoFitForLoadedScene();
        NoteModelLoaded(path);
    });
}

// ============================================================================
// File-open dialog (O / Ctrl+O) — async zenity picker + X11 event pump
// ============================================================================

// Non-blocking zenity file-selection: fork/exec with a pipe, polled every
// frame so the XR frame loop never stalls. zenity is NOT a hard dependency —
// when absent the child exits 127 and we log a hint. Windows-parity semantics:
// pick a file → validate → g_modelRenderer.loadModel → re-run auto-fit.
static pid_t g_pickerPid = -1;
static int g_pickerFd = -1;
static std::string g_pickerBuf;
static bool g_pickerFolder = false;  // the open dialog picks a folder for the browser

// ── In-app model browser (model_common/browser/) ──────────────────────────
// Standalone (no workspace controller), Ctrl+O shows the browser: Samples,
// Recent and the user's folders, with "Other files..." for the zenity dialog.
// It is a full-window XR_DXR window-space layer over the model (submitted last
// in EndFrame); while it shows, the panel is asked for its 2D mode and handed
// back its previous one on close, and the window's mouse and keys go to it.
static mvbrowser::DesktopPlaces g_places;
// The thumbnail a user's model gets the first time it opens (model_thumbnail.h): the
// browser lists it in Recent and in the user's folders, in 2D and in the 3D grid.
static mvbrowser::ThumbnailOnOpen g_thumbs;
// A model loaded from `path`: a user's file gets its thumbnail once it has settled; a
// bundled sample (or a --src download, a temporary file) does not, and drops a capture
// still pending.
static void NoteModelLoaded(const std::string &path, bool userFile) {
    if (!userFile || mvbrowser::DesktopPlaces::IsSample(path, ExeDir())) g_thumbs.Cancel();
    else g_thumbs.Opened(path);
}

// ── The viewer chrome (displayxr::ui via browser_hud.h) ────────────────────
// The top bar, the dock, More, the shortcuts sheet, the info panel and the toast:
// one HUD layer, drawn by model_common/browser/browser_hud.cpp while the Library
// page is hidden. This leg had no on-window controls before (keys only).
static bool g_chromeCapture = false;     // a left press started on the chrome
static std::string g_toastText;          // the toast (the chrome draws it)
static double g_toastUntilSec = 0.0;
static std::vector<std::string> g_infoLines;
static double ChromeNowSec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void ShowToast(const std::string& text) {
    g_toastText = text;
    g_toastUntilSec = ChromeNowSec() + 1.6;
}
static float ToastAlpha() {
    const double left = g_toastUntilSec - ChromeNowSec();
    if (g_toastText.empty() || left <= 0.0) return 0.0f;
    return left >= 0.25 ? 1.0f : (float)(left / 0.25);
}

// Load `path` without stopping the frame loop; `landed` runs once it is on screen (or
// failed), in the order a load always had. Deterministic capture runs load at once.
static void StartModelLoad(const std::string &path, LoadLanded landed) {
    const char* det = getenv("DXR_MODELVIEWER_DETERMINISTIC");
    if (det && det[0] && det[0] != '0') {
        const bool ok = g_loads.LoadNow(g_modelRenderer, path);
        if (landed) landed(ok);
        return;
    }
    g_loads.Load(g_modelRenderer, path, [landed](const modelviewer::ModelLoadOutcome &o) {
        if (landed) landed(o.ok);
    });
}

// The chrome's share of a window event while the Library page is hidden; true =
// consumed (the model never sees it).
static bool ChromeWindowEvent(const DxrWindowEvent& ev) {
    switch (ev.type) {
    case DxrWindowEvent::Type::KeyDown:
        // No chrome_poke(): a shortcut changes a setting and the kit's setting chip
        // names it; it must not bring the auto-hidden chrome back in 3D.
        if (ev.keysym == XK_F1 || ev.keysym == XK_question) {
            mvbrowser::chrome_toggle_help();
            return true;
        }
        if (ev.keysym == XK_Escape && mvbrowser::chrome_escape()) return true;
        return false;
    case DxrWindowEvent::Type::Motion:
        mvbrowser::pointer_move((float)ev.x, (float)ev.y);  // hover: tooltips, auto-hide
        mvbrowser::chrome_poke();
        return g_chromeCapture;
    case DxrWindowEvent::Type::ButtonDown:
        mvbrowser::chrome_poke();
        if (ev.window_drag || ev.button != 1) return false;
        if (!mvbrowser::chrome_hit((float)ev.x, (float)ev.y)) return false;
        g_chromeCapture = true;
        mvbrowser::pointer_move((float)ev.x, (float)ev.y);
        mvbrowser::pointer_button(0, true);
        return true;
    case DxrWindowEvent::Type::ButtonUp:
        if (ev.button != 1 || !g_chromeCapture) return false;
        g_chromeCapture = false;
        mvbrowser::pointer_move((float)ev.x, (float)ev.y);
        mvbrowser::pointer_button(0, false);
        return true;
    case DxrWindowEvent::Type::Scroll:
        mvbrowser::chrome_poke();
        if (!mvbrowser::chrome_hit((float)ev.x, (float)ev.y)) return false;
        mvbrowser::pointer_wheel((float)ev.scroll_steps);
        return true;
    case DxrWindowEvent::Type::PointerLeave:
        mvbrowser::pointer_leave();
        return false;
    default:
        return false;
    }
}
static bool g_openRequested = false;  // Ctrl+O, serviced in the main loop (it needs the session)

static void StartFilePicker(bool folder = false) {
    if (g_pickerPid > 0) return; // dialog already open
    int fds[2];
    if (pipe(fds) != 0) { LOG_WARN("file picker: pipe() failed"); return; }
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); LOG_WARN("file picker: fork() failed"); return; }
    if (pid == 0) {
        // Child: zenity prints the chosen path on stdout.
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]); close(fds[1]);
        std::string startDir = ExeDir(); // bundled models (sample.glb, CesiumMan.glb) live here
        if (!startDir.empty() && startDir.back() != '/') startDir += '/';
        std::string filenameArg = "--filename=" + startDir;
        const char* argv[] = {"zenity", "--file-selection", "--title=Open 3D model",
                              filenameArg.c_str(),
                              "--file-filter=3D models | *.glb *.gltf *.obj *.stl *.fbx *.usdz *.GLB *.GLTF",
                              "--file-filter=All files | *", nullptr};
        const char* folderArgv[] = {"zenity", "--file-selection", "--directory",
                                    "--title=Add a folder of models", nullptr};
        execvp("zenity", const_cast<char* const*>(folder ? folderArgv : argv));
        _exit(127); // zenity not installed
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    g_pickerPid = pid;
    g_pickerFd = fds[0];
    g_pickerBuf.clear();
    g_pickerFolder = folder;
    LOG_INFO("file picker: zenity dialog opened");
}

static void PollFilePicker() {
    if (g_pickerPid <= 0) return;
    // Drain whatever the child has written so far.
    char buf[512];
    ssize_t n;
    while ((n = read(g_pickerFd, buf, sizeof(buf))) > 0) g_pickerBuf.append(buf, (size_t)n);
    int status = 0;
    pid_t r = waitpid(g_pickerPid, &status, WNOHANG);
    if (r != g_pickerPid) return; // still open
    while ((n = read(g_pickerFd, buf, sizeof(buf))) > 0) g_pickerBuf.append(buf, (size_t)n);
    close(g_pickerFd);
    g_pickerFd = -1; g_pickerPid = -1;

    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code == 127) { LOG_WARN("file picker: zenity not installed (apt install zenity)"); return; }
    if (code != 0) { LOG_INFO("file picker: cancelled"); return; }
    // Trim the trailing newline zenity appends.
    while (!g_pickerBuf.empty() && (g_pickerBuf.back() == '\n' || g_pickerBuf.back() == '\r'))
        g_pickerBuf.pop_back();
    if (g_pickerBuf.empty()) return;
    if (g_pickerFolder) {
        mvbrowser::add_folder(g_pickerBuf);  // listed, and shown, by the browser
        return;
    }
    if (!model_validate_file(g_pickerBuf)) { LOG_WARN("file picker: unsupported file '%s'", g_pickerBuf.c_str()); return; }
    LOG_INFO("Loading model: %s", g_pickerBuf.c_str());
    const std::string picked = g_pickerBuf;
    StartModelLoad(picked, [picked](bool ok) {
        if (!ok) {
            LOG_WARN("file picker: load failed for %s", picked.c_str());
            ShowToast("Could not open " + model_basename(picked));
            return;
        }
        g_loadedFileName = model_basename(picked);
        ApplyAutoFitForLoadedScene();
        LOG_INFO("Loaded %s", g_loadedFileName.c_str());
        mvbrowser::note_opened(picked);  // the browser's Recent
        NoteModelLoaded(picked);
    });
}

// ============================================================================
// --src=<url> — download to the per-user cache, then load (Windows StartSrcFetch)
// ============================================================================
//
// The Windows leg's flow, on displayxr-common's desktop-Linux fetcher (the
// same dxr::FetchUrlToCache: SHA-1-named cache files, final-URL policy
// re-check, byte cap, timeouts; libcurl loaded at run time). The cache is
// $XDG_CACHE_HOME/displayxr/modelviewer. A detached worker downloads; the
// finished path crosses back to the main thread through g_srcFetchDone and is
// loaded there, like a Ctrl+O pick. This leg has no toast layer, so what the
// Windows leg toasts is logged (progress throttled to ~1 Hz).

static std::atomic<bool> g_srcFetchInFlight{false};
static std::mutex g_srcFetchMutex;
static bool g_srcFetchDone = false;     //!< under g_srcFetchMutex
static std::string g_srcFetchPath;     //!< under g_srcFetchMutex; loaded by PollSrcFetch
static std::string g_srcFetchName;     //!< under g_srcFetchMutex; the URL's file name, for the title

//! What --src may name (Windows SrcAllowedExtensions).
static const std::vector<std::string>& SrcAllowedExtensions() {
    static const std::vector<std::string> kExts = {
        ".glb", ".gltf", ".stl", ".obj", ".fbx", ".usdz", ".usd", ".usda", ".usdc"};
    return kExts;
}

//! What a .gltf may legally reference (Windows GltfSiblingAllowedExtensions):
//! payload, never another model.
static const std::vector<std::string>& GltfSiblingAllowedExtensions() {
    static const std::vector<std::string> kExts = {".bin",   ".png",  ".jpg", ".jpeg",
                                                   ".webp", ".ktx2", ".basis"};
    return kExts;
}

static uint64_t FileSizeOf(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 ? (uint64_t)st.st_size : 0;
}

static void EnsureDirectories(const std::string& dir) {
    std::string p;
    for (size_t i = 0; i < dir.size(); ++i) {
        p.push_back(dir[i]);
        if ((dir[i] == '/' || i + 1 == dir.size()) && p.size() > 1) mkdir(p.c_str(), 0700);
    }
}

static bool ReadWholeFile(const std::string& path, std::string* out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    const uint64_t size = FileSizeOf(path);
    if (size > (64ull << 20)) { fclose(f); return false; }  // a .gltf JSON is never 64 MiB
    std::string data((size_t)size, '\0');
    const bool ok = data.empty() || fread(&data[0], 1, data.size(), f) == data.size();
    fclose(f);
    if (ok && out) *out = std::move(data);
    return ok;
}

static bool CopyWholeFile(const std::string& from, const std::string& to) {
    std::string data;
    if (!ReadWholeFile(from, &data)) return false;
    FILE* f = fopen(to.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    return (fclose(f) == 0) && ok;
}

//! Last path segment of a URL, if it is a plain, safe file name (Windows
//! UrlFileName: the sibling validator decides).
static std::string UrlFileName(const std::string& url) {
    std::string path = url.substr(0, url.find_first_of("?#"));
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return {};
    std::string decoded;
    if (!gltf_siblings::percent_decode(path.substr(slash + 1), &decoded)) return {};
    std::string reason;
    if (!gltf_siblings::uri_is_safe_relative(decoded, &reason)) return {};
    if (decoded.find('/') != std::string::npos) return {};
    return decoded;
}

/*!
 * A downloaded `.gltf` is the manifest, not the asset: fetch the buffers and
 * images it points at (#114) into `<cache>/<sha1(url)>/` at the relative paths
 * the JSON spells, and return the .gltf inside that directory. Same policy as
 * the Windows PrepareGltfAsset: same-origin siblings only, payload extensions
 * only, the cap is the SUM, a complete directory is a cache hit.
 */
static bool PrepareGltfAsset(const std::string& finalUrl, const std::string& gltfCachePath, bool fromProtocol,
                             uint64_t maxBytes, bool noCache, uint64_t primaryBytes, std::string* loadPath) {
    const std::string assetDir = gltfCachePath.substr(0, gltfCachePath.size() - 5);  // ".gltf"
    std::string json;
    if (!ReadWholeFile(gltfCachePath, &json)) {
        LOG_ERROR("--src: could not read the downloaded .gltf back");
        return false;
    }
    std::vector<gltf_siblings::SiblingRef> refs;
    std::string err;
    if (!gltf_siblings::collect_external_refs(json, finalUrl, &refs, &err)) {
        LOG_ERROR("--src: .gltf references cannot be fetched: %s (Unsupported asset)", err.c_str());
        return false;
    }
    std::string fileName = UrlFileName(finalUrl);
    if (fileName.size() < 6 || gltf_siblings::path_extension(fileName) != ".gltf") fileName = "model.gltf";
    const std::string gltfInDir = assetDir + "/" + fileName;

    std::vector<std::string> targets;
    for (const gltf_siblings::SiblingRef& ref : refs) {
        const std::string ext = gltf_siblings::path_extension(ref.relativePath);
        const std::vector<std::string>& allowed = GltfSiblingAllowedExtensions();
        if (std::find(allowed.begin(), allowed.end(), ext) == allowed.end()) {
            LOG_ERROR("--src: .gltf references '%s' — extension '%s' is not fetchable (Unsupported asset)",
                      ref.relativePath.c_str(), ext.c_str());
            return false;
        }
        const std::string target = assetDir + "/" + ref.relativePath;
        if (target == gltfInDir) {
            LOG_ERROR("--src: .gltf references its own file name ('%s')", ref.relativePath.c_str());
            return false;
        }
        targets.push_back(target);
    }

    bool complete = !noCache && FileExists(gltfInDir);
    for (size_t i = 0; complete && i < targets.size(); ++i) complete = FileExists(targets[i]);
    if (complete) {
        LOG_INFO("--src: glTF asset dir complete (%zu sibling(s), cache hit): %s", refs.size(), assetDir.c_str());
        *loadPath = gltfInDir;
        return true;
    }

    EnsureDirectories(assetDir);
    if (!CopyWholeFile(gltfCachePath, gltfInDir)) {
        LOG_ERROR("--src: could not place the .gltf in its asset dir (%s)", strerror(errno));
        return false;
    }
    uint64_t consumed = primaryBytes ? primaryBytes : FileSizeOf(gltfCachePath);
    const size_t total = refs.size();
    LOG_INFO("--src: .gltf references %zu external file(s); fetching relative to %s", total, finalUrl.c_str());
    for (size_t i = 0; i < total; ++i) {
        const gltf_siblings::SiblingRef& ref = refs[i];
        const std::string& target = targets[i];
        if (!noCache && FileExists(target)) {
            consumed += FileSizeOf(target);
            LOG_INFO("--src:   [%zu/%zu] %s (cache hit)", i + 1, total, ref.relativePath.c_str());
            continue;
        }
        if (consumed >= maxBytes) {
            LOG_ERROR("--src: asset larger than the download cap (%llu bytes)", (unsigned long long)maxBytes);
            return false;
        }
        dxr::UrlFetchOptions opt;
        opt.cacheDir = assetDir;
        opt.allowedExtensions = GltfSiblingAllowedExtensions();
        opt.maxBytes = maxBytes - consumed;  // the CAP IS THE SUM, not per file
        opt.noCache = noCache;
        const std::string origin = finalUrl;
        opt.urlAllowed = [fromProtocol, origin](const std::string& u) {
            return dxr::LaunchPolicyAllowsUrl(u, fromProtocol) && gltf_siblings::same_origin(u, origin);
        };
        const dxr::UrlFetchResult sr = dxr::FetchUrlToCache(ref.url, opt);
        if (!sr.ok) {
            LOG_ERROR("--src: sibling %s failed: %s (Download failed - %s)", ref.url.c_str(), sr.error.c_str(),
                      ref.relativePath.c_str());
            return false;
        }
        const size_t sep = target.find_last_of('/');
        if (sep != std::string::npos) EnsureDirectories(target.substr(0, sep));
        if (sr.path != target && rename(sr.path.c_str(), target.c_str()) != 0) {
            LOG_ERROR("--src: could not place '%s' (%s)", ref.relativePath.c_str(), strerror(errno));
            return false;
        }
        consumed += sr.bytes ? sr.bytes : FileSizeOf(target);
        LOG_INFO("--src:   [%zu/%zu] %s <- %s (%llu bytes, %s)", i + 1, total, ref.relativePath.c_str(),
                 ref.url.c_str(), (unsigned long long)sr.bytes, sr.fromCache ? "cache hit" : "downloaded");
    }
    LOG_INFO("--src: glTF asset complete: %s (%zu sibling(s), %llu bytes total)", gltfInDir.c_str(), total,
             (unsigned long long)consumed);
    *loadPath = gltfInDir;
    return true;
}

static void StartSrcFetch(const std::string& url, bool fromProtocol, uint64_t maxBytes, bool noCache) {
    if (g_srcFetchInFlight.exchange(true)) {
        LOG_WARN("--src: a download is already in flight — ignoring %s", url.c_str());
        return;
    }
    std::thread([url, fromProtocol, maxBytes, noCache]() {
        dxr::UrlFetchOptions opt;
        opt.cacheDir = dxr::DefaultCacheDir("modelviewer");
        opt.allowedExtensions = SrcAllowedExtensions();
        opt.maxBytes = maxBytes;
        opt.noCache = noCache;
        opt.urlAllowed = [fromProtocol](const std::string& finalUrl) {
            return dxr::LaunchPolicyAllowsUrl(finalUrl, fromProtocol);
        };
        auto lastLog = std::chrono::steady_clock::now();
        opt.progress = [&lastLog](uint64_t done, uint64_t total) {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastLog < std::chrono::seconds(1)) return;
            lastLog = now;
            if (total > 0) LOG_INFO("--src: Downloading... %d%%", (int)((done * 100ull) / total));
            else LOG_INFO("--src: Downloading... %llu KB", (unsigned long long)(done / 1024));
        };
        LOG_INFO("--src: fetching %s (max %llu bytes%s%s) into %s", url.c_str(), (unsigned long long)maxBytes,
                 noCache ? ", no-cache" : "", fromProtocol ? ", protocol policy" : "", opt.cacheDir.c_str());
        const dxr::UrlFetchResult r = dxr::FetchUrlToCache(url, opt);
        if (!r.ok) {
            LOG_ERROR("--src: download failed: %s", r.error.c_str());
            g_srcFetchInFlight.store(false);
            return;
        }
        std::string assetPath = r.path;
        LOG_INFO("--src: %s -> %s (%llu bytes, %s)", url.c_str(), r.path.c_str(), (unsigned long long)r.bytes,
                 r.fromCache ? "cache hit" : "downloaded");
        if (gltf_siblings::path_extension(r.path) == ".gltf") {
            const std::string finalUrl = r.finalUrl.empty() ? url : r.finalUrl;
            if (!PrepareGltfAsset(finalUrl, r.path, fromProtocol, maxBytes, noCache, r.bytes, &assetPath)) {
                g_srcFetchInFlight.store(false);
                return;
            }
        }
        if (!model_validate_file(assetPath)) {
            LOG_ERROR("--src: cached file is not a loadable model: %s", assetPath.c_str());
            g_srcFetchInFlight.store(false);
            return;
        }
        // The title names the asset by its URL's file name, not by the
        // SHA-1 the cache stores it under.
        std::string name = UrlFileName(r.finalUrl.empty() ? url : r.finalUrl);
        if (name.empty()) name = model_basename(assetPath);
        {
            std::lock_guard<std::mutex> lock(g_srcFetchMutex);
            g_srcFetchPath = assetPath;
            g_srcFetchName = name;
            g_srcFetchDone = true;
        }
        g_srcFetchInFlight.store(false);
    }).detach();
}

//! Main thread: load what the fetch worker delivered (the Windows load queue).
static void PollSrcFetch() {
    std::string path, name;
    {
        std::lock_guard<std::mutex> lock(g_srcFetchMutex);
        if (!g_srcFetchDone) return;
        g_srcFetchDone = false;
        path.swap(g_srcFetchPath);
        name.swap(g_srcFetchName);
    }
    LOG_INFO("Loading model: %s", path.c_str());
    StartModelLoad(path, [path, name](bool ok) {
        if (!ok) { LOG_ERROR("--src: load failed for %s", path.c_str()); return; }
        g_loadedFileName = name.empty() ? model_basename(path) : name;
        ApplyAutoFitForLoadedScene();
        LOG_INFO("Downloaded %s — loaded", g_loadedFileName.c_str());
        NoteModelLoaded(path, /*userFile=*/false);
    });
}

// ============================================================================
// Input — the Linux transliteration of the Win32 WndProc + displayxr-common's
// UpdateInputState, fed by displayxr::linux_window's event stream (the same on
// X11 and Wayland: X11 keysyms at level 0, content-relative buffer pixels).
// Sensitivities, signs and clamps are copied from input_handler.cpp verbatim
// so all three legs feel identical.
//
//   LMB drag      orbit the model   (yaw -= dx*0.005, pitch -= dy*0.005, |pitch| <= 1.4)
//   LMB dbl-click focus/teleport on the surface under the cursor
//   RMB drag      MOVE THE WINDOW (the helper's; phase-snapped on X11)
//   wheel         zoom / IPD (Shift) / parallax (Ctrl) / perspective (Alt)
//   keys          see the table in the startup banner
//
// WHY RMB MOVES THE WINDOW HERE AND NOT ON WINDOWS. On Windows the OS modal
// move loop gives the display processor a WM_WINDOWPOSCHANGING hook, so a
// normal title-bar drag is phase-snapped for free and the app needs no gesture
// at all. X11 has no such hook and a mutter _NET_WM_MOVERESIZE grab cannot be
// intercepted, so the app must own the drag. Right-button drag is the
// DisplayXR convention for exactly this case (dxr::RmbWindowDrag, the Windows
// borderless overlay + the Unity desktop-avatar sample), and it leaves the
// LEFT button free for the model orbit, which is the behaviour that has to
// match Windows. The header bar's LMB drag, close and minimize, the RMB drag
// itself and F11 are handled INSIDE the window helper; the app only sees the
// RMB press/release (flagged window_drag) for its button state.
// ============================================================================

//! Multiplicative wheel step, matching WM_MOUSEWHEEL's 1.1 / (1/1.1).
static void ApplyWheel(AppInputState& st, bool up, uint32_t mods) {
    MarkUserInput(st);
    const float factor = up ? 1.1f : (1.0f / 1.1f);
    const bool shift = (mods & DxrModShift) != 0;
    const bool ctrl  = (mods & DxrModCtrl) != 0;
    const bool alt   = (mods & DxrModAlt) != 0;
    if (shift) {
        float v = st.viewParams.steadyIpdFactor * factor;
        if (v < 0.0f) v = 0.0f;
        if (!st.cameraMode && v > 1.0f) v = 1.0f;
        st.viewParams.steadyIpdFactor = v;
        st.viewParams.ipdFactor = v;
        st.viewParams.steadyParallaxFactor = v;
        st.viewParams.parallaxFactor = v;
    } else if (ctrl) {
        // Edit the tuned target (ModeSwitch ramps parallaxFactor toward it).
        float p = st.viewParams.steadyParallaxFactor * factor;
        if (p < 0.0f) p = 0.0f;
        if (p > 1.0f) p = 1.0f;
        st.viewParams.steadyParallaxFactor = p;
        st.viewParams.parallaxFactor = p;
    } else if (alt) {
        if (st.cameraMode) {
            st.viewParams.invConvergenceDistance *= factor;
            if (st.viewParams.invConvergenceDistance < 0.1f) st.viewParams.invConvergenceDistance = 0.1f;
            if (st.viewParams.invConvergenceDistance > 10.0f) st.viewParams.invConvergenceDistance = 10.0f;
        } else {
            st.viewParams.perspectiveFactor *= factor;
            if (st.viewParams.perspectiveFactor < 0.1f) st.viewParams.perspectiveFactor = 0.1f;
            if (st.viewParams.perspectiveFactor > 1.0f) st.viewParams.perspectiveFactor = 1.0f;
        }
    } else {
        if (st.cameraMode) {
            st.viewParams.zoomFactor *= factor;
            if (st.viewParams.zoomFactor < 0.1f) st.viewParams.zoomFactor = 0.1f;
            if (st.viewParams.zoomFactor > 10.0f) st.viewParams.zoomFactor = 10.0f;
        } else {
            st.viewParams.scaleFactor *= factor;
            if (st.viewParams.scaleFactor < 0.1f) st.viewParams.scaleFactor = 0.1f;
            if (st.viewParams.scaleFactor > 10.0f) st.viewParams.scaleFactor = 10.0f;
        }
    }
}

// The browser's share of a window event while it shows; true = consumed.
static bool BrowserWindowEvent(const DxrWindowEvent& ev) {
    auto keyOf = [](uint32_t sym, mvbrowser::Key& k) {
        switch (sym) {
            case XK_Escape: k = mvbrowser::Key::Escape; return true;
            case XK_Page_Up: k = mvbrowser::Key::PageUp; return true;
            case XK_Page_Down: k = mvbrowser::Key::PageDown; return true;
            case XK_Home: k = mvbrowser::Key::Home; return true;
            case XK_End: k = mvbrowser::Key::End; return true;
            case XK_Up: k = mvbrowser::Key::Up; return true;
            case XK_Down: k = mvbrowser::Key::Down; return true;
            case XK_Left: k = mvbrowser::Key::Left; return true;
            case XK_Right: k = mvbrowser::Key::Right; return true;
            case XK_Return: case XK_KP_Enter: k = mvbrowser::Key::Enter; return true;
            default: return false;
        }
    };
    mvbrowser::Key k;
    switch (ev.type) {
    case DxrWindowEvent::Type::KeyDown:
        // Esc (or Ctrl+O again) goes back; the paging keys scroll; the rest (the
        // mode keys, WASD) waits until it closes.
        if ((ev.keysym == XK_o || ev.keysym == XK_O) && (ev.mods & DxrModCtrl) != 0) {
            mvbrowser::request_back();
        } else if (keyOf(ev.keysym, k)) {
            mvbrowser::key(k, true);
        }
        return true;
    case DxrWindowEvent::Type::KeyUp:
        if (keyOf(ev.keysym, k)) mvbrowser::key(k, false);
        return false;  // the app's own key-up bookkeeping still runs
    case DxrWindowEvent::Type::Motion:
        mvbrowser::pointer_move((float)ev.x, (float)ev.y);
        return true;
    case DxrWindowEvent::Type::ButtonDown:
    case DxrWindowEvent::Type::ButtonUp:
        if (ev.window_drag) return false;  // the helper moves the window
        mvbrowser::pointer_move((float)ev.x, (float)ev.y);
        if (ev.button == 1 || ev.button == 2 || ev.button == 3)
            mvbrowser::pointer_button(ev.button == 1 ? 0 : ev.button == 3 ? 1 : 2,
                                      ev.type == DxrWindowEvent::Type::ButtonDown);
        return true;
    case DxrWindowEvent::Type::Scroll:
        mvbrowser::pointer_wheel((float)ev.scroll_steps);
        return true;
    case DxrWindowEvent::Type::PointerLeave:
        mvbrowser::pointer_leave();
        return false;
    default:
        return false;
    }
}

// The DisplayXR 2D/3D keys (displayxr-common mode_keys.h): Ctrl+Shift+3 toggles,
// Ctrl+Shift+2 = 2D, Ctrl+Shift+1 = 3D. Matched on the PHYSICAL key: ev.keycode is
// the X11/xkb keycode (evdev + 8) on both backends, so the top-row 1..9 keys are
// 10..18, 0 is 19 and V is 55 on every layout. Returns true when the key was a
// mode key. This leg has no toast layer, so the bare-V hint is a log line.
static bool HandleModeKey(const DxrWindowEvent& ev) {
    dxr::ModeKeyEvent mk;
    mk.ctrl = (ev.mods & DxrModCtrl) != 0;
    mk.shift = (ev.mods & DxrModShift) != 0;
    mk.alt = (ev.mods & DxrModAlt) != 0;
    mk.meta = (ev.mods & DxrModSuper) != 0;
    if (ev.keycode >= 10 && ev.keycode <= 18) mk.digit = (int)ev.keycode - 9;   // KEY_1..KEY_9
    else if (ev.keycode == 19) mk.digit = 0;                                     // KEY_0
    mk.isV = ev.keycode == 55;                                                   // KEY_V
    mk.repeat = ev.repeat;
    if (mk.repeat) {
        // A held chord does nothing (ResolveModeKey ignores repeats) but must
        // not fall through to the bare digit keys either.
        dxr::ModeKeyEvent first = mk;
        first.repeat = false;
        // dxr::ModeKeyAction{} is ModeKeyAction::None (Xlib #defines None here).
        return dxr::ResolveModeKey(first, g_input.modeKeysBareV) != dxr::ModeKeyAction{};
    }
    switch (dxr::ResolveModeKey(mk, g_input.modeKeysBareV)) {
    case dxr::ModeKeyAction::Toggle: g_input.cycleRenderingModeRequested = true; return true;
    case dxr::ModeKeyAction::To2D: g_input.absoluteRenderingModeRequested = 0; return true;
    case dxr::ModeKeyAction::To3D:
        if (g_input.renderingModeCount > 1) g_input.absoluteRenderingModeRequested = 1;
        return true;
    case dxr::ModeKeyAction::Hint: LOG_INFO("%s", dxr::kModeChordHintUtf8); return true;
    default: break;   // not a mode key (ModeKeyAction::None)
    }
    return false;
}

static void HandleWindowEvent(const DxrWindowEvent& ev) {
    if (mvbrowser::showing() && BrowserWindowEvent(ev)) return;
    if (!mvbrowser::showing() && ChromeWindowEvent(ev)) return;
    switch (ev.type) {

    case DxrWindowEvent::Type::KeyDown: {
        const KeySym sym = (KeySym)ev.keysym;
        const bool ctrl = (ev.mods & DxrModCtrl) != 0;
        MarkUserInput(g_input);

        // --- chords first (they shadow the bare key below) ------------------
        // The 2D/3D keys before anything else (displayxr-common mode_keys.h).
        if (HandleModeKey(ev)) break;
        // Ctrl+O = open a model (uniform across demos + platforms, incl. the
        // mediaplayer). Strict: Ctrl must be held.
        if ((sym == XK_o || sym == XK_O) && ctrl) { g_openRequested = true; break; }
        // Ctrl+T = transparent background. Must be checked BEFORE the bare
        // switch below or a bare-T binding would swallow it — the same
        // ordering displayxr-common's input_handler.cpp uses on Windows. A
        // request flag, not a direct flip: the render loop stays the single
        // owner of the transition, as on Windows.
        if ((sym == XK_t || sym == XK_T) && ctrl) {
            g_input.transparentBgToggleRequested = true;
            break;
        }

            switch (sym) {
            // Movement (held)
            case XK_w: case XK_W: g_input.keyW = true; break;
            case XK_a: case XK_A: g_input.keyA = true; break;
            case XK_s: case XK_S: g_input.keyS = true; break;
            case XK_d: case XK_D: g_input.keyD = true; break;
            case XK_e: case XK_E: g_input.keyE = true; break;
            case XK_q: case XK_Q: g_input.keyQ = true; break;

            case XK_Escape: LOG_INFO("ESC — exiting"); g_running = false; break;
            case XK_F11:    break; // toggled inside the window helper's pump
            case XK_space:  g_input.resetViewRequested = true; break;
            case XK_Tab:    g_input.hudVisible = !g_input.hudVisible; break;

            // Rendering mode: 2-8 jump (routed through dxr::ModeSwitch). The
            // 2D/3D keys (Ctrl+Shift+3 / 2 / 1) are handled by HandleModeKey above;
            // bare V / 0 / 1 no longer switch.
            case XK_2: if (g_input.renderingModeCount > 2) g_input.absoluteRenderingModeRequested = 2; break;
            case XK_3: if (g_input.renderingModeCount > 3) g_input.absoluteRenderingModeRequested = 3; break;
            case XK_4: if (g_input.renderingModeCount > 4) g_input.absoluteRenderingModeRequested = 4; break;
            case XK_5: if (g_input.renderingModeCount > 5) g_input.absoluteRenderingModeRequested = 5; break;
            case XK_6: if (g_input.renderingModeCount > 6) g_input.absoluteRenderingModeRequested = 6; break;
            case XK_7: if (g_input.renderingModeCount > 7) g_input.absoluteRenderingModeRequested = 7; break;
            case XK_8: if (g_input.renderingModeCount > 8) g_input.absoluteRenderingModeRequested = 8; break;

            case XK_c: case XK_C: g_input.rigModeToggleRequested = true; break;
            case XK_i: case XK_I: g_input.captureAtlasRequested = true; break;
            case XK_m: case XK_M: g_input.animateToggleRequested = true; break;
            case XK_n: case XK_N: g_input.cycleClipRequested = true; break;
            case XK_k: case XK_K: g_input.playPauseRequested = true; break;

            // 3D-effect strength, in 0.1 steps (VK_OEM_MINUS / VK_OEM_PLUS).
            case XK_minus: case XK_underscore: case XK_KP_Subtract: {
                float v = g_input.viewParams.steadyIpdFactor - 0.1f;
                if (v < 0.1f) v = 0.1f;
                g_input.viewParams.steadyIpdFactor = v;
                g_input.viewParams.ipdFactor = v;
                g_input.viewParams.steadyParallaxFactor = v;
                g_input.viewParams.parallaxFactor = v;
                LOG_INFO("Depth/IPD: %.0f%%", v * 100.0f);
                break;
            }
            case XK_equal: case XK_plus: case XK_KP_Add: {
                float v = g_input.viewParams.steadyIpdFactor + 0.1f;
                if (!g_input.cameraMode && v > 1.0f) v = 1.0f;
                g_input.viewParams.steadyIpdFactor = v;
                g_input.viewParams.ipdFactor = v;
                g_input.viewParams.steadyParallaxFactor = v;
                g_input.viewParams.parallaxFactor = v;
                LOG_INFO("Depth/IPD: %.0f%%", v * 100.0f);
                break;
            }

            // Viewing conditions (issue #70): [ / ] step exposure in quarter
            // stops, G cycles the tone curve, L cycles the lighting mode. All
            // three are logged so a reference capture records its grading.
            case XK_bracketleft: case XK_bracketright: {
                const float step = (sym == XK_bracketright) ? 0.25f : -0.25f;
                g_modelRenderer.setExposureEV(g_modelRenderer.exposureEV() + step);
                LOG_INFO("Exposure: %+.2f EV", g_modelRenderer.exposureEV());
                break;
            }
            case XK_g: case XK_G:
                g_modelRenderer.cycleToneCurve();
                LOG_INFO("Tone curve: %s", g_modelRenderer.toneCurveName());
                break;
            case XK_l: case XK_L:
                if (!ctrl) {
                    g_modelRenderer.cycleLightingMode();
                    LOG_INFO("Lighting: %s (env %s, exposure %+.2f EV, tone %s)",
                             g_modelRenderer.lightingModeName(),
                             g_modelRenderer.environmentName().c_str(),
                             g_modelRenderer.exposureEV(), g_modelRenderer.toneCurveName());
                    // The kit's setting chip names it ("Lighting · Studio").
                }
                break;

            // Dynamic-recenter pins: P arms, then X/Y/Z toggle that axis.
            case XK_p: case XK_P:
            case XK_x: case XK_X:
            case XK_y: case XK_Y:
            case XK_z: case XK_Z: {
                // onKey() wants the uppercase letter.
                char k = (char)('A' + (int)((sym >= XK_a) ? (sym - XK_a) : (sym - XK_A)));
                if (g_recenter.onKey(k)) {
                    char lbl[24];
                    g_recenter.hudLabel(lbl, sizeof(lbl));
                    LOG_INFO("Recenter: %s", lbl);
                }
                break;
            }
            default: break;
            }
        break;
    }

    case DxrWindowEvent::Type::KeyUp: {
        switch ((KeySym)ev.keysym) {
        case XK_w: case XK_W: g_input.keyW = false; break;
        case XK_a: case XK_A: g_input.keyA = false; break;
        case XK_s: case XK_S: g_input.keyS = false; break;
        case XK_d: case XK_D: g_input.keyD = false; break;
        case XK_e: case XK_E: g_input.keyE = false; break;
        case XK_q: case XK_Q: g_input.keyQ = false; break;
        default: break;
        }
        break;
    }

    case DxrWindowEvent::Type::Scroll: {
        // One multiplicative step per notch (X11 buttons 4/5, Wayland clicks).
        const int n = ev.scroll_steps;
        for (int i = 0; i < (n > 0 ? n : -n); i++) ApplyWheel(g_input, n > 0, ev.mods);
        break;
    }

    case DxrWindowEvent::Type::ButtonDown: {
        MarkUserInput(g_input);
        g_input.mouseX = ev.x;
        g_input.mouseY = ev.y;
        if (ev.button == 1) {
            // Double-click = focus/teleport. No WM_LBUTTONDBLCLK here, so
            // detect it: same button within 400 ms and 5 px (Win32's default
            // GetDoubleClickTime is 500 ms / SM_CXDOUBLECLK 4 px).
            static uint32_t s_lastClickTime = 0;
            static int s_lastClickX = 0, s_lastClickY = 0;
            const bool dbl = s_lastClickTime != 0 && (ev.time_ms - s_lastClickTime) < 400 &&
                             abs(ev.x - s_lastClickX) <= 5 && abs(ev.y - s_lastClickY) <= 5;
            s_lastClickTime = ev.time_ms;
            s_lastClickX = ev.x; s_lastClickY = ev.y;
            if (dbl) {
                g_input.teleportRequested = true;
                g_input.teleportMouseX = (float)ev.x;
                g_input.teleportMouseY = (float)ev.y;
                s_lastClickTime = 0; // a triple click is not two doubles
                break;
            }
            g_input.leftButton = true;
            g_input.dragging = true;
            // A press on the model catches a coasting spin or a reset glide.
            if (!g_orbitMotion.inputSuppressed()) g_orbitMotion.stop();
            g_input.dragStartX = g_input.mouseX;
            g_input.dragStartY = g_input.mouseY;
        } else if (ev.button == 3) {
            g_input.rightButton = true;   // the helper starts the window drag (ev.window_drag)
        } else if (ev.button == 2) {
            g_input.middleButton = true;  // tracked only, as on Windows
        }
        break;
    }

    case DxrWindowEvent::Type::ButtonUp:
        if (ev.button == 1) {
            g_input.leftButton = false;
            g_input.dragging = false;
            if (g_orbitMotion.dragging() && g_orbitMotion.dragSource() == modelviewer::OrbitSource::Mouse) {
                g_orbitMotion.endDrag(OrbitEventTime(ev), g_input.yaw, g_input.pitch);
                LogFlingVerdict("mouse");
            } else {
                g_orbitMotion.cancelDrag();  // clears a reset-suppressed drag
            }
        } else if (ev.button == 3) {
            g_input.rightButton = false;
        } else if (ev.button == 2) {
            g_input.middleButton = false;
        }
        break;

    case DxrWindowEvent::Type::Motion:
        g_input.mouseX = ev.x;
        g_input.mouseY = ev.y;
        if (!g_cursorAdopt.scripted() && g_windowW > 0 && g_windowH > 0)
            g_cursor.setPointerUV((float)ev.x / (float)g_windowW, (float)ev.y / (float)g_windowH);
        if (g_input.dragging) {
            MarkUserInput(g_input);
            const float yawBefore = g_input.yaw, pitchBefore = g_input.pitch;
            const int dx = g_input.mouseX - g_input.dragStartX;
            const int dy = g_input.mouseY - g_input.dragStartY;
            const bool mouseDrag = g_orbitMotion.dragging() &&
                                   g_orbitMotion.dragSource() == modelviewer::OrbitSource::Mouse;
            if (!mouseDrag) g_mouseYawFlip = OrbitUpsideDown(pitchBefore);
            g_input.yaw   -= (g_mouseYawFlip ? -dx : dx) * 0.005f;
            g_input.pitch -= dy * 0.005f;   // free: no clamp
            g_input.dragStartX = g_input.mouseX;
            g_input.dragStartY = g_input.mouseY;
            const double t = OrbitEventTime(ev);
            if (!(g_orbitMotion.dragging() && g_orbitMotion.dragSource() == modelviewer::OrbitSource::Mouse))
                g_orbitMotion.beginDrag(modelviewer::OrbitSource::Mouse, t, yawBefore, pitchBefore);
            g_orbitMotion.dragSample(t, g_input.yaw, g_input.pitch);
        }
        break;

    case DxrWindowEvent::Type::PointerLeave:
        if (!g_cursorAdopt.scripted()) g_cursor.clearPointerUV();   // off the canvas: no hint
        break;

    case DxrWindowEvent::Type::Resize:
        // The CONTENT size (the bound window/surface, bar excluded): the tile
        // basis, and the snap extent handed to the display processor.
        g_windowW = ev.width;
        g_windowH = ev.height;
        g_weaveSnap.set_extent(ev.width, ev.height);
        break;

    default: break;
    }
}

//! Drain the window once per frame: input, the helper-owned drag / header
//! bar / F11, and the Ctrl+T side effects.
static void PumpWindow(AppXrSession& xr) {
    if (!xr.hasAppWindow) return;
    bool running = true;
    g_window.pump_events(HandleWindowEvent, &running);
    if (!running) {
        LOG_INFO("Window closed — exiting");
        g_running = false;
    }

    // Header bar title: the loaded file, like the other legs.
    std::string title = "DXR Model Viewer";
    if (!g_loadedFileName.empty()) title += " \u2014 " + g_loadedFileName;
    if (!g_launchTitle.empty()) title += " - " + g_launchTitle;  // --title: a suffix
    if (title != g_windowTitle) {
        g_windowTitle = title;
        g_window.set_title(title.c_str());
    }

    if (g_input.transparentBgToggleRequested) {
        g_input.transparentBgToggleRequested = false;
        if (!g_transparentCapable) {
            // Refuse loudly. The session's transparency was fixed at
            // xrCreateSession; flipping the flag now would clear to alpha 0
            // into an OPAQUE surface, i.e. a black window, not a see-through
            // one. Better an explanation than a convincing-looking bug.
            LOG_WARN("Ctrl+T ignored — this session is not transparent-capable "
                     "(MODEL_TRANSPARENT=0, no 32-bit ARGB visual, or hosted-NULL). "
                     "Restart without MODEL_TRANSPARENT=0 to enable it.");
        } else {
            g_transparentBg = !g_transparentBg;
            LOG_INFO("Transparent background: %s (Ctrl+T)", g_transparentBg ? "ON" : "OFF");
            // The header bar hides while transparent (Windows parity); the
            // content rect is unchanged, so the runtime sees no move.
            g_window.set_transparent_background(g_transparentBg);
            // Windows parity: transparent floats above other apps, opaque
            // returns to the normal z-band (kBorderlessMsg's HWND_TOPMOST /
            // HWND_NOTOPMOST). Skipped while fullscreen, where the WM already
            // owns the stacking.
            if (!g_window.is_fullscreen()) {
                g_window.set_keep_above(g_transparentBg);
            }
            // The input region itself is re-applied (or dropped) by
            // ClickthroughUpdate on the next frame, which is also the only
            // place that sets it — one owner, as on Windows.
        }
    }
}

// ============================================================================
// Rendering-mode switch (Ctrl+Shift+3 / 2 / 1, 2-8) — the Linux transliteration of
// displayxr-common's XrSessionUpdateModeSwitch (xr_session_common.cpp), which
// lives on the Win32-only XrSessionManager. Same 0.18 s SmoothStep ramp, same
// asymmetry: 3D->2D ramps the disparity and the parallax to zero BEFORE
// switching, ->3D switches first and eases both up. INV-2.4: the app REQUESTS, the runtime owns
// the active mode and reports it back via XrEventDataRenderingModeChangedDXR.
// ============================================================================
static void UpdateModeSwitch(AppXrSession& xr, AppInputState& state, float dt) {
    if (!g_modeSwitchConfigured) {
        g_modeSwitch.configure(0.18f, dxr::ModeSwitchEasing::SmoothStep);
        g_modeSwitchConfigured = true;
    }

    // Funnel the toggle and the absolute requests into one target.
    // Absolute wins if both fired the same frame.
    int32_t target = -1;
    if (state.cycleRenderingModeRequested) {
        state.cycleRenderingModeRequested = false;
        if (xr.renderingModeCount > 0)
            target = (int32_t)((xr.currentRenderingMode + 1) % xr.renderingModeCount);
    }
    if (state.absoluteRenderingModeRequested >= 0) {
        const int32_t a = state.absoluteRenderingModeRequested;
        state.absoluteRenderingModeRequested = -1;
        if ((uint32_t)a < xr.renderingModeCount) target = a;
    }
    const bool canRequest = xr.session != XR_NULL_HANDLE && xr.pfnRequestDisplayRenderingModeEXT != nullptr;
    const uint32_t modeCount = xr.renderingModeCount < 8 ? xr.renderingModeCount : 8;
    if (target >= 0 && (uint32_t)target >= modeCount) target = -1;
    if (target >= 0 && canRequest) {
        LOG_INFO("Rendering mode -> %u (%s)", (unsigned)target,
                 xr.renderingModeDisplay3D[target] ? "3D" : "2D");
    }

    // step() eases ipd AND parallax together (parallax to 0 on the way into 2D
    // so 2D lands on the rest pose instead of jumping from the tracked head),
    // holds parallax at 0 while in 2D, and suppresses a no-op fire. The steady*
    // values are the user's settings; only the per-frame render values are
    // written here.
    const dxr::ModeSwitchFrame f = g_modeSwitch.step(
        dt, canRequest ? target : -1, modeCount, xr.renderingModeViewCounts, xr.currentRenderingMode,
        state.viewParams.steadyIpdFactor, state.viewParams.steadyParallaxFactor);
    state.viewParams.ipdFactor = f.ipd;           // the rig render values this frame
    state.viewParams.parallaxFactor = f.parallax;
    if (f.fire && canRequest) {
        xr.pfnRequestDisplayRenderingModeEXT(xr.session, f.mode);
    }
}

//! <Pictures>/DisplayXR/<stem>-<N>, auto-incrementing per (cols x rows). The
//! runtime appends "_atlas...png". Mirrors dxr_capture::MakeCaptureAtlasPrefix,
//! which displayxr-common only compiles on Windows/macOS.
static std::string MakeCaptureAtlasPrefix(const std::string& stem, uint32_t cols, uint32_t rows) {
    const char* home = getenv("HOME");
    std::string dir = (home != nullptr && home[0] != '\0') ? std::string(home) : std::string(".");
    dir += "/Pictures/DisplayXR";
    // Best-effort; the runtime reports if it cannot write there.
    mkdir((std::string(home ? home : ".") + "/Pictures").c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    for (int n = 1; n < 10000; n++) {
        char buf[PATH_MAX];
        snprintf(buf, sizeof(buf), "%s/%s-%d_%ux%u", dir.c_str(), stem.c_str(), n, cols, rows);
        std::string candidate(buf);
        if (!FileExists(candidate + "_atlas.png")) return candidate;
    }
    return dir + "/" + stem;
}

// ============================================================================
// Placeholder clear — the "no model loaded yet" frame
// ============================================================================
// ModelRenderer::renderEye is the only thing that writes the atlas, and it is
// skipped when nothing is loaded, so without this the swapchain shows stale
// content. That was survivable while this leg was opaque-only; in transparent
// mode it would park a dark rectangle on the desktop for as long as no model
// is loaded, and the click-through region (derived from the atlas alpha) would
// be built from garbage. windows/main.cpp:2393 does exactly this, for exactly
// this reason.
static VkCommandPool g_clearPool = VK_NULL_HANDLE;

static void ClearAtlasImage(VkDevice dev, VkQueue queue, uint32_t queueFamily,
                            VkImage image, bool transparent) {
    if (dev == VK_NULL_HANDLE || image == VK_NULL_HANDLE) return;
    if (g_clearPool == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = queueFamily;
        if (vkCreateCommandPool(dev, &pci, nullptr, &g_clearPool) != VK_SUCCESS) return;
    }
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = g_clearPool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(dev, &ai, &cmd) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = range;
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);

    // Fully transparent in transparent mode (the desktop shows through while
    // the user is still picking a file); the viewer's usual slate otherwise.
    VkClearColorValue color = transparent ? VkClearColorValue{{0.0f, 0.0f, 0.0f, 0.0f}}
                                          : VkClearColorValue{{0.1f, 0.1f, 0.12f, 1.0f}};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);

    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    vkFreeCommandBuffers(dev, g_clearPool, 1, &cmd);
}

static void SignalHandler(int) { g_running = false; }

// ============================================================================
// main
// ============================================================================

// ── The viewer chrome's state and presses (model_common/browser/browser_hud.h) ──
static mvbrowser::ViewerState BuildViewerState(const AppXrSession& xr, float hudW, float hudH) {
    mvbrowser::ViewerState v;
    v.title = g_loadedFileName;
    v.library = IsStandaloneSession(xr) && mvbrowser::available();
    bool any3D = false, requestable3D = false;
    for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
        if (!xr.renderingModeDisplay3D[i]) continue;
        any3D = true;
        if (xr.renderingModeIsRequestable[i]) requestable3D = true;
    }
    v.have3D = any3D;
    v.mode_locked = !requestable3D;
    v.is3D = xr.currentRenderingMode < xr.renderingModeCount && xr.renderingModeDisplay3D[xr.currentRenderingMode];
    v.mode_busy = g_modeSwitch.active();
    v.has_animations = g_modelRenderer.hasAnimations();
    v.playing = v.has_animations && !g_modelRenderer.isPaused();
    for (int i = 0; i < g_modelRenderer.animationCount(); i++) {
        std::string name;
        float dur = 0.0f;
        if (!g_modelRenderer.getAnimationInfo(i, name, dur)) continue;
        char d[32];
        snprintf(d, sizeof(d), "%.1f s", dur);
        v.clips.push_back(name.empty() ? "Clip " + std::to_string(i + 1) : name);
        v.clip_details.push_back(d);
    }
    v.clip = g_modelRenderer.activeAnimation();
    v.clip_auto = g_autoAnimation.on();
    v.clip_auto_idle = g_autoAnimation.hasIdle();
    v.auto_rotate = g_input.animateEnabled;
    v.see_through_available = g_transparentCapable;
    v.see_through = g_transparentBg;
    v.lighting = g_modelRenderer.lightingModeName();
    char ev[32];
    snprintf(ev, sizeof(ev), "%+.2f EV", g_modelRenderer.exposureEV());
    v.exposure = ev;
    v.tone = g_modelRenderer.toneCurveName();
    mvbrowser::fill_depth_state(v, g_depthSettings, !g_input.cameraMode, !FrontForced());
    v.info = g_input.hudVisible;
    if (g_input.hudVisible) {
        g_infoLines.clear();
        char line[256];
        g_infoLines.push_back(g_modelRenderer.hasModel() ? "Model: " + g_loadedFileName : "No model loaded (Ctrl+O)");
        const uint32_t m = xr.currentRenderingMode;
        snprintf(line, sizeof(line), "Mode: %u of %u (%s)", m, xr.renderingModeCount, v.is3D ? "3D" : "2D");
        g_infoLines.push_back(line);
        snprintf(line, sizeof(line), "Lighting: %s  EV %+.2f  Tone: %s", g_modelRenderer.lightingModeName(),
                 g_modelRenderer.exposureEV(), g_modelRenderer.toneCurveName());
        g_infoLines.push_back(line);
        snprintf(line, sizeof(line), "Depth/IPD: %.0f%%  Zoom: %.2fx", g_input.viewParams.ipdFactor * 100.0f,
                 g_input.viewParams.scaleFactor);
        g_infoLines.push_back(line);
        snprintf(line, sizeof(line), "Window: %ux%u  Display: %.3f x %.3f m", (unsigned)hudW, (unsigned)hudH,
                 xr.displayWidthM, xr.displayHeightM);
        g_infoLines.push_back(line);
        v.info_lines = g_infoLines;
    }
    v.toast = g_toastText;
    v.toast_alpha = ToastAlpha();
    // A model is loading: the wait animation in place of the old model. See-through draws no
    // HUD, so there the old model stays until the new one is in.
    v.loading = g_loads.UpdateWait(g_modelRenderer, mvbrowser::available() && !g_transparentBg);
    return v;
}

static void HandleViewerPress(const AppXrSession& xr, const mvbrowser::ViewerPress& p) {
    MarkUserInput(g_input);
    if (mvbrowser::handle_depth_press(p, g_depthSettings)) {
        LOG_INFO("3D settings: depth %s, in front %s, %s", g_depthSettings.depthLabel().c_str(),
                 g_depthSettings.frontLabel().c_str(), g_depthSettings.followsTurn() ? "keeps position" : "fixed");
        return;
    }
    switch (p.action) {
    case mvbrowser::ViewerAction::Back:
        if (!mvbrowser::request_show()) StartFilePicker();
        break;
    case mvbrowser::ViewerAction::Open: StartFilePicker(); break;
    case mvbrowser::ViewerAction::Mode2D:
    case mvbrowser::ViewerAction::Mode3D: {
        // The request Ctrl+Shift+2 / +1 raise, through the dxr::ModeSwitch glide.
        const bool want3D = p.action == mvbrowser::ViewerAction::Mode3D;
        for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
            if (xr.renderingModeIsRequestable[i] && xr.renderingModeDisplay3D[i] == want3D) {
                g_input.absoluteRenderingModeRequested = (int32_t)i;
                break;
            }
        }
        break;
    }
    case mvbrowser::ViewerAction::PlayPause: g_input.playPauseRequested = true; break;
    case mvbrowser::ViewerAction::Clip:
        if (p.option >= 0 && p.option < g_modelRenderer.animationCount()) {
            g_modelRenderer.setPaused(false);
            g_autoAnimation.select(g_modelRenderer, p.option);
        }
        break;
    case mvbrowser::ViewerAction::ClipAuto:
        g_modelRenderer.setPaused(false);
        g_autoAnimation.turnOn(g_modelRenderer);
        break;
    case mvbrowser::ViewerAction::AutoRotate: g_input.animateToggleRequested = true; break;
    case mvbrowser::ViewerAction::Reset: g_input.resetViewRequested = true; break;
    case mvbrowser::ViewerAction::Lighting:
        g_modelRenderer.cycleLightingMode();
        LOG_INFO("Lighting: %s", g_modelRenderer.lightingModeName());
        break;
    case mvbrowser::ViewerAction::SeeThrough: g_input.transparentBgToggleRequested = true; break;
    case mvbrowser::ViewerAction::ExposureDown:
    case mvbrowser::ViewerAction::ExposureUp:
        g_modelRenderer.setExposureEV(g_modelRenderer.exposureEV() +
                                      (p.action == mvbrowser::ViewerAction::ExposureUp ? 0.25f : -0.25f));
        LOG_INFO("Exposure: %+.2f EV", g_modelRenderer.exposureEV());
        break;
    case mvbrowser::ViewerAction::Tone:
        g_modelRenderer.cycleToneCurve();
        LOG_INFO("Tone curve: %s", g_modelRenderer.toneCurveName());
        break;
    case mvbrowser::ViewerAction::QualityNext:
    case mvbrowser::ViewerAction::QualityPrev:
        break;  // no Render quality row here: every pixel is drawn
    default: break;  // the 3D settings, above
    case mvbrowser::ViewerAction::Info: g_input.hudVisible = !g_input.hudVisible; break;
    }
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    signal(SIGINT, SignalHandler);
    signal(SIGTERM, SignalHandler);

    LOG_INFO("=== DXR Model Viewer (Vulkan, Linux handle app — X11 or Wayland) ===");
    LOG_INFO("  [LMB-drag] Rotate  [Dbl-click] Focus  [Scroll] Zoom  "
             "(+Shift depth, +Ctrl parallax, +Alt perspective)");
    LOG_INFO("  [RMB-drag] Move the window (phase-snapped)  [WASDEQ] Move  [Space] Reset");
    LOG_INFO("  [Ctrl+Shift+3] 2D/3D  [Ctrl+Shift+2/1] 2D / 3D  [2-8] Mode N  [C] Rig  [-/=] Depth  [I] Capture");
    LOG_INFO("  [M] Auto-Orbit  [N] Clip  [K] Play/Pause  [L] Lighting  [G] Tone  [ [ / ] ] Exposure");
    LOG_INFO("  [Ctrl+O] Load  [F11] Fullscreen  [P then X/Y/Z] Pin recenter axis  [ESC] Quit");

    // Launch contract (shared with Windows/macOS): the first positional
    // argument is a model path, --vh=<metres> pins the virtual display height,
    // --transparent / --rect / --pose / --margin / --src URL / --title follow
    // the Windows leg (the undock contract).
    std::string cliModelPath;
    // Window platform: --platform=x11|wayland|auto (default auto, a capability
    // probe). Taken out of the argument list first, so the launch-contract
    // parser never sees it (and never mistakes `--platform x11`'s value for a
    // model path).
    DxrWindowBackend requestedBackend = DxrWindowBackend::Auto;
    std::vector<std::string> args(argv + 1, argv + argc);
    {
        std::string err;
        if (!DxrLinuxWindow::take_platform_args(&args, &requestedBackend, &err)) {
            LOG_ERROR("%s", err.c_str());
            return 1;
        }
    }
    if (!args.empty()) {
        const dxr::LaunchArgs la = dxr::ParseLaunchArgs(args);
        for (const std::string& w : la.warnings) LOG_WARN("launch: %s", w.c_str());
        if (!la.ok()) {
            for (const std::string& e : la.errors) LOG_ERROR("launch: %s", e.c_str());
            return 1;
        }
        if (la.hasVh && la.vh > 0.0f) { g_vhOverride = la.vh; LOG_INFO("launch: --vh=%.4f m", la.vh); }
        if (!la.positionalPath.empty()) cliModelPath = la.positionalPath;
        if (!la.src.empty()) {
            if (la.srcKind == dxr::LaunchSrcKind::Url) {
                // Downloaded once the window exists (StartSrcFetch below); the
                // bundled sample is NOT auto-loaded meanwhile — it would flash
                // a model the caller never asked for (Windows parity).
                g_launchSrcUrl = la.src;
                g_launchFromProtocol = la.fromProtocol;
                g_launchMaxBytes = la.maxBytes;
                g_launchNoCache = la.noCache;
                cliModelPath.clear();
            } else {
                cliModelPath = la.src;
            }
        }
        // --title: a SUFFIX to the window title, never a replacement (the
        // Windows leg's rule: the base title is what tooling matches on).
        g_launchTitle = la.title;
        // --transparent: start in transparent mode (the undock contract's
        // flag). On Windows it also creates the window borderless + topmost
        // from frame 0; this window is borderless in every mode already, and
        // _NET_WM_STATE_ABOVE is applied once the window exists (below).
        if (la.transparent) { g_launchTransparent = true; LOG_INFO("launch: --transparent"); }
        // --rect: the CONTENT rect in desktop device px, placed in
        // CreateAppWindow (clamped into a confirmed panel, as on Windows).
        if (la.hasRect) {
            g_launchHasRect = true;
            g_launchRectX = la.rectX;
            g_launchRectY = la.rectY;
            g_launchRectW = la.rectW;
            g_launchRectH = la.rectH;
        }
        // --pose / --margin: load-time framing inputs, folded into every fit
        // (ApplyAutoFitForLoadedScene), exactly as the Windows leg stages them.
        if (la.hasPose) {
            g_hasLaunchPose = true;
            g_launchPoseYawDeg = la.poseYawDeg;
            g_launchPosePitchDeg = la.posePitchDeg;
            g_launchPoseZoom = la.poseZoom;
            LOG_INFO("launch: opening pose yaw=%.1fdeg pitch=%.1fdeg zoom=%.2f (page convention)",
                     la.poseYawDeg, la.posePitchDeg, la.poseZoom);
        }
        if (la.hasMargin) {
            g_fitFill = la.margin;
            g_marginPinned = true;
            LOG_INFO("launch: fit margin %.0f%% of the window (default %.0f%%)", la.margin * 100.0f,
                     dxr::kAutoFitDefaultFill * 100.0f);
        }
    }

    // Dynamic-recenter pins: default hard-pin X+Y+Z (modelviewer parity).
    // P arms and X/Y/Z toggle an axis; DXR_RECENTER_PIN=XYZ|XY|Z|- presets it.
    g_recenter.init(/*x=*/true, /*y=*/true, /*z=*/true);
    { char lbl[24]; g_recenter.hudLabel(lbl, sizeof(lbl)); LOG_INFO("Recenter: %s", lbl); }

    { const char* mode = getenv("SIM_DISPLAY_OUTPUT");
      if (mode) {
          if (strcmp(mode, "sbs") == 0) g_windowW = 2560; // hint only; runtime owns the window
      } }

    AppXrSession xr = {};
    if (!InitializeOpenXR(xr, requestedBackend)) { LOG_ERROR("OpenXR init failed"); return 1; }
    g_chromeDpScale = ChromeUiScale(xr);  // the chrome's px per dp, for the load-time fit
    g_chromeShown = xr.hasAppWindow;

    // Handle app: own a window on the 3D panel (display_info queried in
    // InitializeOpenXR gives the panel rect) — X11 or Wayland, whichever the
    // probe chose. Falls back to hosted-NULL when no window system answers
    // (also the CI-safe path — CI never runs this).
    // MODEL_TRANSPARENT — the analogue of the avatar's AVATAR_TRANSPARENT,
    // named after this leg's MODEL_WINDOW. Unlike the avatar (an overlay by
    // nature, transparent by default) the model viewer starts OPAQUE, as the
    // Windows leg does:
    //   unset / empty  transparent-capable, start opaque, Ctrl+T toggles
    //   1 (non-zero)   transparent-capable, start transparent (= --transparent)
    //   0              NOT capable: opaque root visual, transparentBackground-
    //                  Enabled = XR_FALSE — the pre-transparency behaviour.
    {
        const char* te = getenv("MODEL_TRANSPARENT");
        if (te != nullptr && te[0] == '0') {
            g_transparentCapable = false;
            if (g_launchTransparent) LOG_WARN("launch: --transparent overridden by MODEL_TRANSPARENT=0");
            LOG_INFO("MODEL_TRANSPARENT=0 — transparent background disabled for this session");
        } else if ((te != nullptr && te[0] != '\0') || g_launchTransparent) {
            g_transparentBg = true;
        }
    }
    if (!CreateAppWindow(xr)) {
        // hosted-NULL: the runtime owns the window; no ARGB visual, no shape.
        g_transparentCapable = false;
        g_transparentBg = false;
    }

    if (!GetVulkanGraphicsRequirements(xr)) { CleanupOpenXR(xr); g_window.destroy(); return 1; }

    VkInstance vkInstance = VK_NULL_HANDLE;
    if (!CreateVulkanInstance(xr, vkInstance)) { CleanupOpenXR(xr); g_window.destroy(); return 1; }
    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    if (!GetVulkanPhysicalDevice(xr, vkInstance, physDevice)) {
        CleanupOpenXR(xr); vkDestroyInstance(vkInstance, nullptr); g_window.destroy(); return 1; }
    std::vector<const char*> devExts; std::vector<std::string> extStorage;
    if (!GetVulkanDeviceExtensions(xr, devExts, extStorage)) {
        CleanupOpenXR(xr); vkDestroyInstance(vkInstance, nullptr); g_window.destroy(); return 1; }
    uint32_t queueFamilyIndex = 0;
    if (!FindGraphicsQueueFamily(physDevice, queueFamilyIndex)) {
        CleanupOpenXR(xr); vkDestroyInstance(vkInstance, nullptr); g_window.destroy(); return 1; }
    VkDevice vkDevice = VK_NULL_HANDLE; VkQueue graphicsQueue = VK_NULL_HANDLE;
    if (!CreateVulkanDevice(physDevice, queueFamilyIndex, devExts, vkDevice, graphicsQueue)) {
        CleanupOpenXR(xr); vkDestroyInstance(vkInstance, nullptr); g_window.destroy(); return 1; }
    if (!CreateSession(xr, vkInstance, physDevice, vkDevice, queueFamilyIndex)) {
        CleanupOpenXR(xr); vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr); g_window.destroy(); return 1; }
    if (!CreateSpaces(xr) || !CreateSwapchains(xr)) {
        CleanupOpenXR(xr); vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr); g_window.destroy(); return 1; }

    std::vector<XrSwapchainImageVulkanKHR> swapchainImages(
        xr.swapchain.imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    { uint32_t count = xr.swapchain.imageCount;
      xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
          (XrSwapchainImageBaseHeader*)swapchainImages.data()); }

    if (!g_modelRenderer.init(vkInstance, physDevice, vkDevice, graphicsQueue,
                              queueFamilyIndex, xr.swapchain.width, xr.swapchain.height))
        LOG_WARN("model renderer init failed");

    // Hand tracking: trackers on the session (inert without a provider) and
    // the hand mesh pipeline against the renderer's own render pass, so the
    // overlay hook draws it inside every view's tile after the opaque model.
    {
        modelviewer::OrbitMotionConfig ocfg;
        ocfg.applyEnvironment();
        g_orbitMotion.setConfig(ocfg);
        g_orbitMotion.setPitchLimit(0.0f);   // free pitch: tumbles through the poles
        if (const char* e = std::getenv("DXR_MODELVIEWER_IDLE_RESET_S")) {
            g_idleResetAfterS = std::atof(e);
            LOG_INFO("orbit: DXR_MODELVIEWER_IDLE_RESET_S -> %.1f s%s", g_idleResetAfterS,
                     g_idleResetAfterS > 0.0 ? "" : " (off)");
        }
    }
    g_handTracking.init(xr.instance, xr.systemId, xr.session, xr.hasHandTrackingExt);
    g_handTracking.setViewRigSpecVersion(xr.hasViewRigExt ? xr.viewRigSpecVersion : 0);
    if (g_handTracking.enabled()) {
        modelviewer::HandGestureConfig gcfg;
        gcfg.applyEnvironment();
        g_handGestures.setConfig(gcfg);
        if (g_handRenderer.init(vkDevice, physDevice, g_modelRenderer.renderPass(),
                                g_modelRenderer.sampleCountFlag(),
                                ModelRenderer::overlayColorAttachmentCount())) {
            g_modelRenderer.setOverlayDraw(
                [](VkCommandBuffer cmd, const float view[16], const float proj[16], bool encodeSrgb) {
                    g_handRenderer.draw(cmd, view, proj, encodeSrgb);
                });
        }
    }


    // Tile basis: the app window when we own one (window×scaleXY, #729-style);
    // else the full panel (hosted-NULL renders display-sized).
    uint32_t contentW = 0, contentH = 0;
    if (xr.hasAppWindow && g_window.current_size(&contentW, &contentH)) {
        g_windowW = contentW;   // the CONTENT (the bound window/surface, bar excluded)
        g_windowH = contentH;
    } else {
        if (xr.displayPixelWidth > 0) g_windowW = xr.displayPixelWidth;
        if (xr.displayPixelHeight > 0) g_windowH = xr.displayPixelHeight;
    }
    // Render whatever mode the DISPLAY reports active (respects the runtime
    // default, SIM_DISPLAY_OUTPUT / SIM_DISPLAY_FORCE_MODE, and any workspace
    // controller) rather than hard-coding a 2-view mode. Falls back to the first
    // 3D mode (index 1) when the runtime advertises no active mode.
    xr.currentRenderingMode = (xr.activeRenderingMode >= 0)
        ? (uint32_t)xr.activeRenderingMode
        : (xr.renderingModeCount > 1 ? 1 : 0);

    // Environment first: setEnvironment rebakes the IBL cubes, so doing it
    // before the model means frame one is already lit correctly.
    TryAutoLoadBundledEnvironment();
    // Thumbnails on first open, in the browser's state folder (on even with the browser off,
    // so the Library has them when it is back). DXR_MODELVIEWER_THUMBS=0 turns them off;
    // deterministic captures never make one.
    g_thumbs.Init(mvbrowser::DesktopPlaces::ThumbnailDirFor(), mvbrowser::ThumbnailsEnabledByEnv());
    g_backfill.Init(g_thumbs, mvbrowser::BackfillLimitsDesktop());

    // A model path on the command line replaces the bundled sample (Windows
    // parity: `model_viewer_handle_vk_win <path.glb>`).
    bool cliLoadStarted = false;
    if (!cliModelPath.empty()) {
        if (!model_validate_file(cliModelPath)) {
            LOG_ERROR("Unsupported model file: %s", cliModelPath.c_str());
        } else {
            cliLoadStarted = true;
            const std::string cli = cliModelPath;
            StartModelLoad(cli, [cli](bool ok) {
                if (!ok) {
                    LOG_ERROR("Failed to load %s", cli.c_str());
                    // The window would stay empty: fall back to the bundled sample.
                    if (!g_modelRenderer.hasModel()) TryAutoLoadBundledScene();
                    return;
                }
                g_loadedFileName = model_basename(cli);
                LOG_INFO("Loaded %s (%s)", g_loadedFileName.c_str(), model_filesize_str(cli).c_str());
                ApplyAutoFitForLoadedScene();
                NoteModelLoaded(cli);
            });
        }
    }
    if (!g_launchSrcUrl.empty()) {
        LOG_INFO("Bundled auto-load skipped: the launch named its own asset (--src URL)");
        StartSrcFetch(g_launchSrcUrl, g_launchFromProtocol, g_launchMaxBytes, g_launchNoCache);
    } else if (!cliLoadStarted && !g_modelRenderer.hasModel()) {
        TryAutoLoadBundledScene();
    }

    g_cursorAdopt.setup(g_cursor, g_modelRenderer, xr.cursorDepthSpecVersion);
    g_cursor.onDepthCursorShownChanged([](bool shown) {
        g_window.set_cursor(shown ? DxrCursor::Hidden : DxrCursor::Default);
    });

    // The in-app model browser (non-fatal: without it Ctrl+O is the zenity
    // dialog). Made on its first show, at the window's size; lists on its own
    // thread. DXR_MODELVIEWER_BROWSER=0 turns it off; =open shows it at start, =model never.
    const char* browserEnv = getenv("DXR_MODELVIEWER_BROWSER");
    if (!xr.hasAppWindow) {
        LOG_INFO("In-app browser off: no app window (hosted)");
    } else if (browserEnv != nullptr && browserEnv[0] == '0') {
        LOG_INFO("In-app browser off (DXR_MODELVIEWER_BROWSER=0)");
    } else {
        g_places.Init(ExeDir());  // the samples sit beside the binary
        g_depthSettings.load(g_places.Dir());  // the 3D settings, remembered beside the Library's
        mvbrowser::HudInit bi;
        bi.session = xr.session;
        bi.instance = vkInstance;
        bi.physical_device = physDevice;
        bi.device = vkDevice;
        bi.queue = graphicsQueue;
        bi.queue_family = queueFamilyIndex;
        bi.io = std::make_shared<mvbrowser::FileModelIo>();
        bi.catalog = [](std::vector<mvbrowser::ModelEntry>& e, std::vector<dxr::browser::Source>& src) {
            g_places.List(e, src);
        };
        bi.async = true;
        bi.places = &g_places;
        // The Library is the home screen: a standalone launch that named no model (no
        // path, no --src) opens on it, with the bundled sample loaded behind it so Back
        // shows a model at once. DXR_MODELVIEWER_BROWSER=open always opens on it, =model
        // never (captures).
        const bool namedModel = !cliModelPath.empty() || !g_launchSrcUrl.empty();
        const bool home = browserEnv != nullptr ? strcmp(browserEnv, "open") == 0
                                                : IsStandaloneSession(xr) && !namedModel;
        if (mvbrowser::hud_init(bi) && home) mvbrowser::request_show();
    }
    bool browserHeldCursor = false;  // the browser parked the depth cursor off the canvas

    LOG_INFO("=== Entering main loop ===");
    auto lastTime = std::chrono::high_resolution_clock::now();
    bool modeAsserted = false;

    while (g_running && !xr.exitRequested) {
        auto now = std::chrono::high_resolution_clock::now();
        float dt = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;

        // Assert the app's starting rendering mode ONCE, when the session comes
        // up. Deliberately not per frame: from here the runtime owns the active
        // mode (INV-2.4) and reports it through XrEventDataRenderingModeChangedDXR,
        // and a per-frame re-assert would fight the mode-key ModeSwitch ramp.
        if (xr.sessionRunning && !modeAsserted && xr.pfnRequestDisplayRenderingModeEXT &&
            xr.session != XR_NULL_HANDLE) {
            modeAsserted = true;
            xr.pfnRequestDisplayRenderingModeEXT(xr.session, xr.currentRenderingMode);
        }

        // Live inputs the key handler needs (mode count gates the 0-8 keys).
        g_input.renderingModeCount = xr.renderingModeCount;
        g_input.nominalViewerZ = xr.nominalViewerZ;

        PollEvents(xr);
        PumpWindow(xr);    // mouse + keys; the helper runs the bar, the drag and F11
        PollFilePicker();  // async zenity result → loadModel + auto-fit
        PollSrcFetch();    // a finished --src download → loadModel + auto-fit

        if (!xr.sessionRunning) { struct timespec ts{0, 50 * 1000 * 1000}; nanosleep(&ts, nullptr); continue; }

        // ── consume the one-shot requests the pump raised ───────────────────
        if (g_input.animateToggleRequested) {
            g_input.animateToggleRequested = false;
            g_input.animateEnabled = !g_input.animateEnabled;
            LOG_INFO("Auto-Orbit: %s", g_input.animateEnabled ? "ON" : "OFF");
        }

        // Ctrl+O: standalone, the in-app browser (Ctrl+O again closes it); under
        // a workspace controller, or with the browser off, the zenity dialog.
        if (g_openRequested) {
            g_openRequested = false;
            if (mvbrowser::showing()) mvbrowser::request_back();
            else if (!(IsStandaloneSession(xr) && mvbrowser::request_show())) StartFilePicker();
        }
        {
            std::string pick;
            if (mvbrowser::take_pick(pick)) {
                auto landed = [pick](bool ok) {
                    if (!ok) {
                        LOG_WARN("browser: load failed for %s", pick.c_str());
                        ShowToast("Could not open " + model_basename(pick));
                        return;
                    }
                    g_loadedFileName = model_basename(pick);
                    ApplyAutoFitForLoadedScene();
                    LOG_INFO("Loaded %s", g_loadedFileName.c_str());
                    mvbrowser::note_opened(pick);
                    NoteModelLoaded(pick);
                };
                if (model_validate_file(pick)) StartModelLoad(pick, landed);
                else landed(false);
            }
            if (mvbrowser::take_other_files()) StartFilePicker();
            if (mvbrowser::take_add_folder()) StartFilePicker(/*folder=*/true);
            // The browser shows flat: borrow the requestable 2D mode, hand the old one back.
            int32_t flat = -1, mode3d = -1;
            for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
                if (!xr.renderingModeIsRequestable[i]) continue;
                if (flat < 0 && !xr.renderingModeDisplay3D[i]) flat = (int32_t)i;
                if (mode3d < 0 && xr.renderingModeDisplay3D[i]) mode3d = (int32_t)i;
            }
            mvbrowser::update_mode_borrow(xr.currentRenderingMode, flat, mode3d, [](uint32_t mode) {
                g_input.absoluteRenderingModeRequested = (int32_t)mode;
            });
            if (mvbrowser::showing()) {
                g_cursor.setPointerUV(-1.0f, -1.0f);  // off the canvas: the OS cursor, no depth cursor
                browserHeldCursor = true;
            } else if (browserHeldCursor) {
                browserHeldCursor = false;
                if (!g_cursorAdopt.scripted()) g_cursor.clearPointerUV();  // the next motion sets it again
            }
        }

        // The 3D settings: a - / = key or Shift+wheel change is taken over, a menu one applied.
        g_depthSettings.sync(g_input.viewParams, !g_input.cameraMode);
        if (!FrontForced()) g_screenPlane.glide(g_depthSettings.frontShare(), g_depthSettings.followsTurn(), dt);

        // V / 0-8 through the shared sequencer; it also writes this frame's
        // viewParams.ipdFactor + parallaxFactor, so it must run before the rig is built.
        UpdateModeSwitch(xr, g_input, dt);

        // N / K — clip playback. Applied BEFORE the camera update so the
        // auto-orbit gate sees this frame's play/pause state (Windows parity).
        const bool cycleClip = g_input.cycleClipRequested;
        const bool playPause = g_input.playPauseRequested;
        g_input.cycleClipRequested = false;
        g_input.playPauseRequested = false;
        if (cycleClip) g_autoAnimation.cycle(g_modelRenderer);
        if (playPause) g_modelRenderer.togglePaused();
        if (cycleClip || playPause) {
            std::string clip; int ci = 0, cn = 0; float ct = 0, cd = 0; bool playing = false;
            if (g_modelRenderer.getPlaybackInfo(clip, ci, cn, ct, cd, playing)) {
                if (cycleClip) LOG_INFO("Clip: %s (%d/%d)%s", clip.c_str(), ci + 1, cn,
                                        g_autoAnimation.on() ? ", Auto" : "");
                else           LOG_INFO("%s: %s", playing ? "Playing" : "Paused", clip.c_str());
            } else {
                LOG_INFO("No animation in this model");
            }
        }

        // WASDQE / SPACE / C / the pose transition + auto-orbit. SPACE snaps
        // g_input to the framed pose; the orbit motion then glides there from
        // the pose that was on screen (docs/orbit-motion.md).
        bool orbitResetNow = g_input.resetViewRequested;
        // Idle reset: the framed pose again, without counting as user input.
        bool idleResetNow = false;
        if (orbitResetNow) {
            g_idleGlide = g_idleKeepYaw = false;
            mvbrowser::chrome_note_reset();  // the kit's "View reset" chip
        } else if (!g_idleResetDone && g_idleResetAfterS > 0.0 && g_fitValid &&
                   NowSec() - g_idleActivitySec >= g_idleResetAfterS && !g_orbitMotion.active() &&
                   !g_orbitMotion.dragging() && !g_input.dragging) {
            g_idleResetDone = true;
            g_idleGlide = true;
            // A running turntable keeps turning: only pitch, roll, zoom and
            // the pivot go home.
            g_idleKeepYaw = g_input.animationActive;
            idleResetNow = true;
            LOG_INFO("orbit: idle for %.0f s -> reset view", g_idleResetAfterS);
        }
        modelviewer::OrbitPose orbitFrom;
        orbitFrom.yaw = g_input.yaw; orbitFrom.pitch = g_input.pitch; orbitFrom.roll = g_handRoll;
        orbitFrom.zoom = g_input.viewParams.scaleFactor;
        orbitFrom.pos[0] = g_input.cameraPosX; orbitFrom.pos[1] = g_input.cameraPosY;
        orbitFrom.pos[2] = g_input.cameraPosZ;
        UpdateCameraMovement(g_input, dt, xr.displayHeightM);
        if (idleResetNow) {
            if (g_idleKeepYaw) orbitFrom.yaw = g_input.yaw;   // incl. this frame's auto-orbit step
            else g_input.yaw = g_fitYaw;
            g_input.pitch = g_fitPitch;
            g_handRoll = 0.0f;
            g_input.cameraPosX = g_fitCenter[0];
            g_input.cameraPosY = g_fitCenter[1];
            g_input.cameraPosZ = g_fitCenter[2];
            g_input.viewParams.scaleFactor = g_fitZoom;
            g_input.viewParams.virtualDisplayHeight = g_fitVHeight;
            orbitResetNow = true;
        }
        {
            modelviewer::OrbitPose cur;
            cur.yaw = g_input.yaw; cur.pitch = g_input.pitch; cur.roll = g_handRoll;
            cur.zoom = g_input.viewParams.scaleFactor;
            cur.pos[0] = g_input.cameraPosX; cur.pos[1] = g_input.cameraPosY; cur.pos[2] = g_input.cameraPosZ;
            if (orbitResetNow) g_orbitMotion.startReset(orbitFrom, cur);
            if (g_orbitMotion.step(dt, cur)) {
                if (!(g_idleGlide && g_idleKeepYaw)) g_input.yaw = cur.yaw;
                g_input.pitch = cur.pitch; g_handRoll = cur.roll;
                g_input.viewParams.scaleFactor = cur.zoom;
                g_input.cameraPosX = cur.pos[0]; g_input.cameraPosY = cur.pos[1]; g_input.cameraPosZ = cur.pos[2];
                // Coasting/gliding parks auto-orbit until it settles. An idle
                // reset does not: it leaves the idle clocks and the turntable alone.
                if (!g_idleGlide) MarkUserInput(g_input);
            }
            if (!g_orbitMotion.resetting()) g_idleGlide = g_idleKeepYaw = false;
            // Free pitch accumulates turns: fold it back into (-pi, pi] while
            // nothing is sampling it (same orientation, no jump).
            if (!g_orbitMotion.dragging() && !g_orbitMotion.active() && !g_input.dragging &&
                std::fabs(g_input.pitch) > 3.14159265f) {
                g_input.pitch = std::remainder(g_input.pitch, 6.28318531f);
            }
        }
        {
            std::string autoClip;
            if (g_autoAnimation.step(g_modelRenderer, dt, autoClip)) LOG_INFO("Auto animation: %s", autoClip.c_str());
        }
        g_modelRenderer.updateAnimation(dt);

        XrFrameState frameState;
        if (!BeginFrame(xr, frameState)) continue;

        std::vector<XrCompositionLayerProjectionView> projectionViews;
        bool rendered = false;
        // XR_DXR_depth_budget v2 content-bounds ROI: filled in the locate block
        // below, chained at xrEndFrame (Windows: contentBoundsUV).
        XrRect2Df contentBoundsUV{};
        bool haveContentBounds = false;

        // The in-app browser's page, over everything, at the window's size. Laid
        // out BEFORE the projection: its 3D grid is drawn there, in place of the
        // model (mvbrowser::render_grid_3d below).
        // UI scale: DXR_MODELVIEWER_UI_SCALE, else the panel's pixel density
        // (about 110 px per inch per step of 1, in quarter steps; the window
        // helper does not report the desktop's scale).
        XrCompositionLayerWindowSpaceDXR browserLayer = {};
        bool browserOn = false;
        if (xr.hasAppWindow) {
            static const float s_uiScale = ChromeUiScale(xr);
            uint32_t bw = 0, bh = 0;
            g_window.current_size(&bw, &bh);
            if (bw == 0 || bh == 0) { bw = g_windowW; bh = g_windowH; }
            const mvbrowser::ViewerState viewer = BuildViewerState(xr, (float)bw, (float)bh);
            std::vector<mvbrowser::ViewerPress> presses;
            browserOn = mvbrowser::render(&browserLayer, bw, bh, s_uiScale, &viewer, &presses);
            for (const mvbrowser::ViewerPress& press : presses) HandleViewerPress(xr, press);
        }

        if (frameState.shouldRender) {
            XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
            locateInfo.viewConfigurationType = xr.viewConfigType;
            locateInfo.displayTime = frameState.predictedDisplayTime;
            locateInfo.space = xr.localSpace;

            // Hands (XR_EXT_hand_tracking): locate both hands at display time
            // in the view locate space, turn the pinches into orbit deltas and
            // apply them exactly where the mouse drag would. The joints are
            // physical display metres; the gesture math runs on them
            // untransformed, only the RENDERED hand is rebased below.
            if (g_handTracking.enabled()) {
                g_handTracking.locate(xr.localSpace, frameState.predictedDisplayTime);
                modelviewer::HandGestureFrame hf;
                hf.timeSec = NowSec();
                for (int h = 0; h < 2; h++)
                    modelviewer::HandTracking::toGestureSample(g_handTracking.hand(h), hf.hand[h]);
                const modelviewer::HandGestureDelta hg = g_handGestures.update(hf);
                // Orbit motion for the hands (docs/orbit-motion.md): a clean
                // one-hand release may fling, a lost hand never does, a
                // two-hand gesture catches any coast, a double pinch resets.
                bool applyHands = hg.any();
                {
                    const double ht = NowSec();
                    const bool handDrag = g_orbitMotion.dragging() &&
                                          g_orbitMotion.dragSource() == modelviewer::OrbitSource::Hand;
                    if (hg.orbitEnd == modelviewer::OrbitEnd::Released) {
                        if (handDrag) {
                            g_orbitMotion.endDrag(ht, g_input.yaw, g_input.pitch);
                            LogFlingVerdict("pinch");
                        } else {
                            g_orbitMotion.cancelDrag();
                        }
                    } else if (hg.orbitEnd != modelviewer::OrbitEnd::Ongoing &&
                               (handDrag || g_orbitMotion.inputSuppressed())) {
                        g_orbitMotion.cancelDrag();
                    }
                    if (hg.doublePinch) {
                        g_input.resetViewRequested = true;   // glides home next frame
                        LOG_INFO("Hands: double pinch -> reset view");
                    }
                    if (hg.oneHandOrbit) {
                        if (!(g_orbitMotion.dragging() &&
                              g_orbitMotion.dragSource() == modelviewer::OrbitSource::Hand))
                        {
                            g_handYawFlip = OrbitUpsideDown(g_input.pitch);
                            g_orbitMotion.beginDrag(modelviewer::OrbitSource::Hand, ht, g_input.yaw, g_input.pitch);
                        }
                    } else if (hg.twoHand && !g_orbitMotion.inputSuppressed()) {
                        if (g_orbitMotion.dragging()) g_orbitMotion.cancelDrag();
                        g_orbitMotion.stop();
                    }
                    // A glide owns the pose until the user grabs anew.
                    if (g_orbitMotion.resetting()) applyHands = false;
                }
                if (applyHands) {
                    MarkUserInput(g_input);   // a pinch is user input: parks auto-orbit
                    const bool yawFlip = hg.oneHandOrbit ? g_handYawFlip : OrbitUpsideDown(g_input.pitch);
                    g_input.yaw += yawFlip ? -hg.yaw : hg.yaw;
                    g_input.pitch += hg.pitch;   // free: no clamp
                    g_handRoll += hg.roll;
                    float sf = g_input.viewParams.scaleFactor * hg.zoom;
                    if (sf < 0.1f) sf = 0.1f;
                    if (sf > 10.0f) sf = 10.0f;
                    g_input.viewParams.scaleFactor = sf;
                    if (hg.oneHandOrbit && g_orbitMotion.dragging())
                        g_orbitMotion.dragSample(NowSec(), g_input.yaw, g_input.pitch);
                }
                if (g_handTracking.anyActive() && !g_handsEverSeen) {
                    g_handsEverSeen = true;   // no HUD on this leg: the log is the hint
                    LOG_INFO("Hands detected: pinch+drag rotates, two-hand pinch zooms/rolls");
                }
            }

            // Turntable (common/model_orbit.h): the orbit state — the point
            // under the display centre, yaw/pitch/roll, zoom — is a MODEL
            // transform about its pivot. The rig the runtime sees stays a fixed
            // identity pose at the locate origin with the fit's vH, so the
            // display plane, convergence, depth budget and the hand space never
            // move; only the model does.
            XrPosef orbitPose;
            quat_from_yaw_pitch_roll(g_input.yaw, g_input.pitch, g_handRoll, &orbitPose.orientation);
            float rigPos[3]; ComputeRigPosition(rigPos);
            orbitPose.position = {rigPos[0], rigPos[1], rigPos[2]};
            {
                float sceneXf[16];
                modelviewer::BuildSceneTransform(sceneXf, orbitPose, g_input.viewParams.scaleFactor,
                                                 g_screenPlane.shiftFor(orbitPose.orientation));
                // Centre the model in the rect the fit used (display XY only; common/
                // model_safe_area.h): no offset on the whole window, none under --vh.
                if (g_vhOverride <= 0.0f && g_windowW > 0 && g_windowH > 0) {
                    const modelviewer::SafeArea& sa = g_safeGlide.Update(g_fitSafe, dt);
                    float dx = 0.0f, dy = 0.0f;
                    modelviewer::SafeOffset(sa, g_input.viewParams.virtualDisplayHeight,
                                            (float)g_windowW / (float)g_windowH, dx, dy);
                    modelviewer::ApplySafeOffset(sceneXf, dx, dy);
                }
                g_modelRenderer.setSceneTransform(sceneXf);
            }
            const XrPosef cameraPose = modelviewer::OrbitRigPose();
            const float rigVH = g_input.viewParams.virtualDisplayHeight;

            const bool useRig = xr.hasViewRigExt && xr.displayWidthM > 0 && xr.displayHeightM > 0;
            XrDisplayRigDXR displayRig = {XR_TYPE_DISPLAY_RIG_DXR};
            if (useRig) {
                displayRig.pose = cameraPose;
                displayRig.virtualDisplayHeight = rigVH;
                displayRig.ipdFactor = g_input.viewParams.ipdFactor;
                displayRig.parallaxFactor = g_input.viewParams.parallaxFactor;
                displayRig.perspectiveFactor = g_input.viewParams.perspectiveFactor;
                locateInfo.next = &displayRig;
            }

            uint32_t runtimeViewCount = xr.maxViewCount > 0 ? xr.maxViewCount : 2;
            if (runtimeViewCount > 8) runtimeViewCount = 8;
            XrView views[8] = {};
            for (uint32_t v = 0; v < runtimeViewCount; v++) views[v].type = XR_TYPE_VIEW;
            XrViewState viewState = {XR_TYPE_VIEW_STATE};
            // XR_DXR_depth_budget (ADR-040): chain the advisory rear depth
            // budget. Only under the rig, as on Windows — ez/vH, the
            // ResolveClipPlanes inputs, are rig quantities.
            XrRearDepthBudgetDXR rearBudget = {};
            const bool useDepthBudget = xr.hasDepthBudgetExt && useRig;
            if (useDepthBudget) dxr::ChainRearDepthBudget(viewState, rearBudget);
            // The rig's raw channel: display plane + canvas, which is what
            // places the rendered hands (prepended, like the budget above).
            XrViewDisplayRawDXR viewRigRaw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
            if (useRig) {
                viewRigRaw.next = viewState.next;
                viewState.next = &viewRigRaw;
            }

            g_cursor.chain(locateInfo, viewState);
            XrResult lr = xrLocateViews(xr.session, &locateInfo, &viewState,
                                        runtimeViewCount, &runtimeViewCount, views);
            if (XR_SUCCEEDED(lr) &&
                (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
                (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {

                // A runtime that recognizes the chained struct always overwrites
                // `type`; an untouched zero-init (older runtime, or one that
                // ignored the chain) stays null so ResolveClipPlanes falls back
                // to the pre-extension rule bit-for-bit (clip_policy.h contract).
                const XrRearDepthBudgetDXR* rearBudgetPtr =
                    (useDepthBudget && rearBudget.type == (XrStructureType)XR_TYPE_REAR_DEPTH_BUDGET_DXR)
                        ? &rearBudget : nullptr;
                const bool standalone = IsStandaloneSession(xr);

                // Hand mesh for this frame: joints (physical metres, locate
                // space) -> the model's world through the FIXED rig (display
                // plane -> canvas -> m2v -> rig pose). Never through the scene
                // transform: the hands live in the reference space, the model
                // turns under them.
                // Preferred (XR_DXR_view_rig spec >= 4): rig-frame joints from the
                // runtime for the views' own descriptor; identity map then.
                if (g_handRenderer.initialized()) {
                    const bool rigScoped = useRig &&
                        g_handTracking.locateRig(xr.localSpace, frameState.predictedDisplayTime, &displayRig);
                    const modelviewer::HandRigMap map = rigScoped ? modelviewer::HandRigMap{}
                        : modelviewer::MakeHandRigMap(
                        (useRig && viewRigRaw.eyeCountOutput > 0) ? &viewRigRaw : nullptr,
                        xr.displayPixelWidth, xr.displayPixelHeight,
                        xr.displayWidthM, xr.displayHeightM, cameraPose, rigVH);
                    modelviewer::HandRenderHand hands[2];
                    for (int h = 0; h < 2; h++) {
                        const modelviewer::HandJointSet& js =
                            rigScoped ? g_handTracking.rigHand(h) : g_handTracking.hand(h);
                        hands[h].active = js.active;
                        memcpy(hands[h].color, h == 0 ? kHandColorLeft : kHandColorRight, sizeof(hands[h].color));
                        for (int j = 0; j < XR_HAND_JOINT_COUNT_EXT; j++) {
                            const XrHandJointLocationEXT& jl = js.joints[j];
                            modelviewer::HandRenderJoint& rj = hands[h].joints[j];
                            rj.valid = js.active && (jl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
                            if (!rj.valid) continue;
                            const XrVector3f w = modelviewer::HandRigMapPoint(map, jl.pose.position);
                            rj.pos[0] = w.x; rj.pos[1] = w.y; rj.pos[2] = w.z;
                            rj.radius = modelviewer::HandRigMapRadius(map, jl.radius > 0.002f ? jl.radius : 0.008f);
                            rj.orientValid = (jl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
                            if (rj.orientValid) {
                                const XrQuaternionf q = modelviewer::HandRigMapOrientation(map, jl.pose.orientation);
                                rj.orient[0] = q.x; rj.orient[1] = q.y; rj.orient[2] = q.z; rj.orient[3] = q.w;
                            }
                        }
                    }
                    g_handRenderer.update(hands, dt);
                }

                uint32_t m = xr.currentRenderingMode;
                uint32_t modeViewCount = (xr.renderingModeCount > 0 && m < xr.renderingModeCount)
                    ? xr.renderingModeViewCounts[m] : 2u;
                if (modeViewCount < 1) modeViewCount = 1;
                // INV-3.1 clamp: the mode's advertised count is one of three bounds.
                // `runtimeViewCount` now holds what xrLocateViews actually wrote;
                // xr.maxViewCount is the session view configuration's count, which is
                // what the atlas swapchain was worst-case-sized for (arraySize is 1 —
                // the views are tiles in image 0, so tile capacity is the slice bound).
                // Submitting past any of them fails xrEndFrame validation every frame —
                // exactly what a Quad mode did before the PRIMARY_MULTIVIEW_DXR opt-in.
                // Log ONCE per disagreeing combination, never per frame.
                {
                    uint32_t bound = modeViewCount;
                    if (runtimeViewCount > 0 && runtimeViewCount < bound) bound = runtimeViewCount;
                    if (xr.maxViewCount > 0 && xr.maxViewCount < bound) bound = xr.maxViewCount;
                    if (bound < 1) bound = 1;
                    if (bound != modeViewCount) {
                        static uint32_t s_lastClampKey = 0;
                        const uint32_t key = (modeViewCount << 16) | (runtimeViewCount << 8) | xr.maxViewCount;
                        if (key != s_lastClampKey) {
                            s_lastClampKey = key;
                            LOG_WARN("[INV-3.1] submitted view count clamped %u -> %u "
                                     "(mode=%u located=%u viewConfig=%u, %s)",
                                     modeViewCount, bound, modeViewCount, runtimeViewCount,
                                     xr.maxViewCount, DxrViewConfigTypeName(xr.viewConfigType));
                        }
                        modeViewCount = bound;
                    }
                }
                bool display3D = (xr.renderingModeCount > 0) ? xr.renderingModeDisplay3D[m] : true;
                bool monoMode = !display3D;
                uint32_t tileColumns = (xr.renderingModeCount > 0 && xr.renderingModeTileColumns[m] > 0)
                    ? xr.renderingModeTileColumns[m] : (monoMode ? 1u : 2u);
                int eyeCount = monoMode ? 1 : (int)modeViewCount;
                g_cursor.afterLocate(views, (uint32_t)eyeCount);
                if (g_cursorAdopt.endFrame(g_cursor)) LOG_INFO("%s", g_cursorAdopt.summary());

                float scaleX = (xr.renderingModeCount > 0 && m < xr.renderingModeCount) ? xr.renderingModeScaleX[m] : 1.0f;
                float scaleY = (xr.renderingModeCount > 0 && m < xr.renderingModeCount) ? xr.renderingModeScaleY[m] : 1.0f;
                uint32_t renderW = (uint32_t)((double)g_windowW * scaleX); if (renderW == 0) renderW = 1;
                uint32_t renderH = (uint32_t)((double)g_windowH * scaleY); if (renderH == 0) renderH = 1;
                // Keep the atlas inside the swapchain. It is sized from the
                // runtime's v28 worst case, so this never fires on a v28
                // runtime; an older (v27) runtime states none and a live
                // 3D-mode switch can select an entry the start-up table did not
                // show, so clamp rather than overrun.
                {
                    const uint32_t cols = tileColumns > 0 ? tileColumns : 1u;
                    const uint32_t rows = ((uint32_t)eyeCount + cols - 1) / cols;
                    if (xr.swapchain.width > 0 && cols * renderW > xr.swapchain.width)
                        renderW = xr.swapchain.width / cols;
                    if (xr.swapchain.height > 0 && rows * renderH > xr.swapchain.height)
                        renderH = xr.swapchain.height / rows;
                    if (renderW == 0) renderW = 1;
                    if (renderH == 0) renderH = 1;
                }

                // Consume the runtime's render-ready rig views (XR_DXR_view_rig).
                std::vector<Display3DView> eyeViews((size_t)eyeCount);
                // Per-eye shader/rasterizer far cull (0 = off) and the SAME
                // frustum with the rear budget removed — the coverage pass's
                // projection, so the v3 mask never depends on the budget it
                // feeds (runtime#1470). Windows: rigClipFar / rigProjUnclipped.
                std::vector<float> eyeClipFar((size_t)eyeCount, 0.0f);
                std::vector<std::array<float,16>> eyeProjUnclipped((size_t)eyeCount);
                bool hasKooima = useRig;
                if (useRig) {
                    std::vector<XrView> srcViews;
                    if (monoMode && modeViewCount >= 1) {
                        XrView cv = views[0];
                        XrVector3f c = {0,0,0}; XrFovf f = {0,0,0,0};
                        for (uint32_t v = 0; v < modeViewCount; v++) {
                            c.x += views[v].pose.position.x; c.y += views[v].pose.position.y; c.z += views[v].pose.position.z;
                            f.angleLeft += views[v].fov.angleLeft; f.angleRight += views[v].fov.angleRight;
                            f.angleUp += views[v].fov.angleUp; f.angleDown += views[v].fov.angleDown;
                        }
                        float inv = 1.0f / (float)modeViewCount;
                        cv.pose.position = {c.x*inv, c.y*inv, c.z*inv};
                        cv.fov = {f.angleLeft*inv, f.angleRight*inv, f.angleUp*inv, f.angleDown*inv};
                        srcViews.assign(1, cv);
                    } else {
                        for (int e = 0; e < eyeCount; e++)
                            srcViews.push_back(views[e < (int)runtimeViewCount ? e : 0]);
                    }
                    for (int eye = 0; eye < eyeCount; eye++) {
                        const XrView& sv = srcViews[eye];
                        float ez = RigLocalEyeZ(cameraPose, sv.pose.position);
                        // XR_DXR_depth_budget: the runtime-advised rear budget
                        // (or the pre-extension rule when rearBudgetPtr is null)
                        // resolves near/far AND the far cull in one place —
                        // exactly the Windows leg's call. Opaque frames resolve
                        // to farOffsetVH = 1000 / clipFar = 0, i.e. the
                        // unrestricted planes this leg always used.
                        const dxr::ClipPlanes clip = dxr::ResolveClipPlanes(
                            ez, rigVH, rearBudgetPtr, g_transparentBg, standalone);
                        const float near_z = clip.near_z;
                        const float far_z  = clip.far_z;
                        eyeClipFar[eye] = clip.clipFar;
                        if (eye == 0) LogRearDepthBudget(rearBudgetPtr, clip.farOffsetVH, g_transparentBg, standalone);
                        mat4_view_from_xr_pose(eyeViews[eye].view_matrix, sv.pose);
                        mat4_from_xr_fov(eyeViews[eye].projection_matrix, sv.fov, near_z, far_z);
                        convert_projection_gl_to_zero_to_one(eyeViews[eye].projection_matrix);
                        // The unrestricted twin: ResolveClipPlanes with
                        // transparent=false IS the farOffsetVH = 1000 branch, and
                        // near is budget-independent — only the far plane differs.
                        const dxr::ClipPlanes clipU = dxr::ResolveClipPlanes(
                            ez, rigVH, nullptr, /*transparent=*/false, standalone);
                        mat4_from_xr_fov(eyeProjUnclipped[eye].data(), sv.fov, clipU.near_z, clipU.far_z);
                        convert_projection_gl_to_zero_to_one(eyeProjUnclipped[eye].data());
                        eyeViews[eye].fov = sv.fov;
                        eyeViews[eye].eye_world = sv.pose.position;
                        eyeViews[eye].orientation = sv.pose.orientation;
                        eyeViews[eye].near_z = near_z; eyeViews[eye].far_z = far_z;
                    }
                }

                // Double-click focus: ray from the CENTRE physical eyes through
                // the mouse position on the display surface, pick the nearest
                // surface, then smoothly move the virtual display onto it.
                // Mirrors windows/main.cpp:3110 and macos/main.mm:2604.
                if (g_input.teleportRequested && hasKooima && eyeCount > 0) {
                    g_input.teleportRequested = false;
                    const float vpW = (float)(g_windowW > 0 ? g_windowW : 1);
                    const float vpH = (float)(g_windowH > 0 ? g_windowH : 1);
                    const float ndcX = 2.0f * g_input.teleportMouseX / vpW - 1.0f;
                    // X11 pointer y is TOP-down (like Win32), so negate — the
                    // Cocoa leg does not, because its y=0 is at the bottom.
                    const float ndcY = -(2.0f * g_input.teleportMouseY / vpH - 1.0f);

                    XrVector3f cpos = {0, 0, 0};
                    XrFovf cfov = {0, 0, 0, 0};
                    for (int e = 0; e < eyeCount; e++) {
                        cpos.x += eyeViews[e].eye_world.x;
                        cpos.y += eyeViews[e].eye_world.y;
                        cpos.z += eyeViews[e].eye_world.z;
                        cfov.angleLeft  += eyeViews[e].fov.angleLeft;
                        cfov.angleRight += eyeViews[e].fov.angleRight;
                        cfov.angleUp    += eyeViews[e].fov.angleUp;
                        cfov.angleDown  += eyeViews[e].fov.angleDown;
                    }
                    const float invE = 1.0f / (float)eyeCount;
                    XrPosef cpose;
                    cpose.position = {cpos.x * invE, cpos.y * invE, cpos.z * invE};
                    cpose.orientation = cameraPose.orientation;
                    cfov = {cfov.angleLeft * invE, cfov.angleRight * invE,
                            cfov.angleUp * invE, cfov.angleDown * invE};
                    const float ez = RigLocalEyeZ(cameraPose, cpose.position);
                    const float pickNear = (ez - rigVH > 1.0e-4f) ? (ez - rigVH) : 1.0e-4f;
                    const float pickFar = ez + 1000.0f * rigVH;
                    float pickView[16], pickProj[16];
                    mat4_view_from_xr_pose(pickView, cpose);
                    // GL convention, NO [0,1] remap — the ray is a full line.
                    mat4_from_xr_fov(pickProj, cfov, pickNear, pickFar);

                    XrVector3f rayOriginV, rayDirV;
                    display3d_unproject_ndc_to_ray(ndcX, ndcY, pickView, pickProj,
                                                   &rayOriginV, &rayDirV);
                    float rayOrigin[3] = {rayOriginV.x, rayOriginV.y, rayOriginV.z};
                    float rayDir[3]    = {rayDirV.x, rayDirV.y, rayDirV.z};
                    float hitPos[3];
                    if (g_modelRenderer.pickSurface(rayOrigin, rayDir, hitPos)) {
                        // The hit is in locate space; the orbit state (the point
                        // under the display centre) lives in MODEL space.
                        float hitModel[3];
                        g_modelRenderer.sceneToModelPoint(hitPos, hitModel);
                        XrPosef fromWorld;
                        fromWorld.orientation = orbitPose.orientation;
                        fromWorld.position = {g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ};
                        XrPosef target;
                        target.position = {hitModel[0], hitModel[1], hitModel[2]};
                        target.orientation = orbitPose.orientation;
                        g_input.transitionFrom = fromWorld;
                        g_input.transitionTo = target;
                        g_input.transitionT = 0.0f;
                        g_input.transitioning = true;
                        LOG_INFO("Focus on surface (%.3f, %.3f, %.3f)", hitPos[0], hitPos[1], hitPos[2]);
                    }
                } else if (g_input.teleportRequested) {
                    g_input.teleportRequested = false; // consume without a rig
                }

                uint32_t imageIndex;
                if (AcquireSwapchainImage(xr, imageIndex)) {
                    rendered = true;
                    // ADR-041 (runtime #1612): the layer carries EVERY located
                    // view; only [0, eyeCount) are rendered (1 in a 2D mode) and
                    // the tail is aliased onto view 0 after the loop below. Under
                    // PRIMARY_MULTIVIEW_DXR xrEndFrame rejects a shorter layer —
                    // the panel then froze on the last 3D frame.
                    const uint32_t locatedViewCount =
                        (runtimeViewCount > (uint32_t)eyeCount) ? runtimeViewCount : (uint32_t)eyeCount;
                    projectionViews.assign((size_t)locatedViewCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
                    std::vector<std::array<float,16>> viewMat((size_t)eyeCount), projMat((size_t)eyeCount);
                    std::vector<std::array<float,16>> projMatUnclipped((size_t)eyeCount);
                    std::vector<float> clipFar((size_t)eyeCount, 0.0f);
                    std::vector<std::pair<uint32_t,uint32_t>> tileOffsets((size_t)eyeCount);
                    for (int eye = 0; eye < eyeCount; eye++) {
                        int srcView = eye < (int)runtimeViewCount ? eye : 0;
                        if (hasKooima) {
                            memcpy(viewMat[eye].data(), eyeViews[eye].view_matrix, sizeof(float)*16);
                            memcpy(projMat[eye].data(), eyeViews[eye].projection_matrix, sizeof(float)*16);
                            projMatUnclipped[eye] = eyeProjUnclipped[eye];
                            clipFar[eye] = eyeClipFar[eye];
                            views[srcView].pose.position = eyeViews[eye].eye_world;
                            views[srcView].pose.orientation = cameraPose.orientation;
                        } else {
                            mat4_view_from_xr_pose(viewMat[eye].data(), views[srcView].pose);
                            mat4_from_xr_fov(projMat[eye].data(), views[srcView].fov, 0.01f, 100.0f);
                            // No rig, no budget, no mask: never clips, so the
                            // unclipped twin is itself.
                            projMatUnclipped[eye] = projMat[eye];
                        }
                        uint32_t tileX = (uint32_t)(eye % (int)tileColumns);
                        uint32_t tileY = (uint32_t)(eye / (int)tileColumns);
                        uint32_t vpX = tileX * renderW, vpY = tileY * renderH;
                        tileOffsets[eye] = {vpX, vpY};
                        auto& pv = projectionViews[eye];
                        pv.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                        pv.subImage.swapchain = xr.swapchain.swapchain;
                        pv.subImage.imageRect.offset = {(int32_t)vpX, (int32_t)vpY};
                        pv.subImage.imageRect.extent = {(int32_t)renderW, (int32_t)renderH};
                        pv.subImage.imageArrayIndex = 0;
                        pv.pose = views[srcView].pose;
                        pv.fov = hasKooima ? eyeViews[eye].fov : views[srcView].fov;
                    }
                    // Inactive tail -> view 0's tile, own located pose/fov.
                    DxrAliasInactiveViews(projectionViews.data(), views, locatedViewCount,
                                          (uint32_t)eyeCount);

                    // XR_DXR_depth_budget v2 content-bounds ROI (Windows #116 v2):
                    // the cached full-model AABB — the one auto-fit framed —
                    // projected through this frame's view-projections, unioned
                    // over the rendered eyes, canvas-normalised. Rig-only (the
                    // fallback matrices are not the GL-convention pair
                    // content_bounds.h expects) and model-only.
                    if (xr.hasDepthBudgetExt && hasKooima && g_fitValid && g_modelRenderer.hasModel()) {
                        const float halfW = 0.5f * g_fitExtentW, halfH = 0.5f * g_fitExtentH,
                                    halfD = 0.5f * g_fitExtentD;
                        const float aabbMin[3] = {g_fitCenter[0] - halfW, g_fitCenter[1] - halfH,
                                                   g_fitCenter[2] - halfD};
                        const float aabbMax[3] = {g_fitCenter[0] + halfW, g_fitCenter[1] + halfH,
                                                   g_fitCenter[2] + halfD};
                        std::vector<std::array<float,16>> viewProj((size_t)eyeCount);
                        std::vector<const float*> viewProjPtr((size_t)eyeCount);
                        for (int eye = 0; eye < eyeCount; eye++) {
                            mat4_multiply(viewProj[eye].data(), projMat[eye].data(), viewMat[eye].data());
                            viewProjPtr[eye] = viewProj[eye].data();
                        }
                        dxr::ProjectAabbToCanvasBounds(aabbMin, aabbMax, viewProjPtr.data(),
                                                        (uint32_t)eyeCount, &contentBoundsUV);
                        haveContentBounds = true;
                    }

                    // XR_DXR_depth_budget v3: arm the renderer's coverage-only
                    // pass (no far clip, unrestricted projection) so the mask is
                    // the silhouette AT AN UNRESTRICTED BUDGET, never the clipped
                    // alpha that oscillates against the budget (runtime#1470).
                    // Gated on the RUNTIME's version, transparency and an app
                    // window — the Windows gate (transparent && borderless),
                    // with "borderless" being every app-owned window here.
                    // Armed whether or not the clip is currently engaged: a
                    // source that changed when the clip engaged would jitter.
                    const VkImage targetImage = swapchainImages[imageIndex].image;
                    const VkFormat swapFormat = (VkFormat)xr.swapchain.format;
                    // The browser's 3D grid, when it is on, fills the atlas instead of
                    // the model (browser_hud.h).
                    const bool gridDrawn = browserOn &&
                        mvbrowser::render_grid_3d(targetImage, swapFormat, xr.swapchain.width, xr.swapchain.height,
                                                  renderW, renderH, tileColumns > 0 ? tileColumns : 1u,
                                                  (uint32_t)eyeCount);
                    if (gridDrawn) haveContentBounds = false;  // the model's ROI, not the grid's
                    const bool wantContentMask = !gridDrawn && xr.hasDepthBudgetExt &&
                                                 xr.depthBudgetExtVersion >= 3 && hasKooima && g_transparentBg &&
                                                 xr.hasAppWindow;
                    g_modelRenderer.beginContentMaskFrame(wantContentMask);

                    if (!gridDrawn && !g_modelRenderer.hasModel()) {
                        ClearAtlasImage(vkDevice, graphicsQueue, queueFamilyIndex,
                                        targetImage, g_transparentBg);
                    }
                    if (!gridDrawn && g_modelRenderer.hasModel()) {
                        // glTF BLEND: one back-to-front order for every view.
                        std::vector<const float*> sortViews((size_t)eyeCount);
                        for (int eye = 0; eye < eyeCount; eye++) sortViews[(size_t)eye] = viewMat[eye].data();
                        g_modelRenderer.setBlendSortViews(sortViews.data(), (uint32_t)eyeCount);
                        for (int eye = 0; eye < eyeCount; eye++)
                            g_modelRenderer.renderEye(targetImage, swapFormat,
                                xr.swapchain.width, xr.swapchain.height,
                                tileOffsets[eye].first, tileOffsets[eye].second,
                                renderW, renderH, viewMat[eye].data(), projMat[eye].data(),
                                g_transparentBg, clipFar[eye], projMatUnclipped[eye].data());
                    }

                    // v3: reduce the frame's UNCLIPPED coverage to the
                    // extension's occupancy grid (~1/4 of the coverage raster,
                    // capped at the recommended ceiling — Windows' sizing). Null
                    // coverage (no model, first armed frame) chains nothing: the
                    // runtime then uses the v2 bounds, which are clip-independent.
                    if (wantContentMask) {
                        const uint8_t* cov = g_modelRenderer.contentMaskCoverage();
                        std::vector<uint8_t> cells;
                        const uint32_t covW = ModelRenderer::kContentMaskCovW;
                        const uint32_t covH = ModelRenderer::kContentMaskCovH;
                        const uint32_t mW = std::max(1u, std::min(covW / 4u, dxr::kContentMaskRecommendedCells));
                        const uint32_t mH = std::max(1u, std::min(covH / 4u, dxr::kContentMaskRecommendedCells));
                        uint32_t winPxW = 0, winPxH = 0;
                        g_window.current_size(&winPxW, &winPxH);
                        if (winPxW == 0 || winPxH == 0) { winPxW = g_windowW; winPxH = g_windowH; }
                        const bool ok = cov != nullptr &&
                            dxr::ContentMaskFromCoverage(cov, covW, covH, covW, winPxW, winPxH,
                                                         nullptr, mW, mH, cells) &&
                            dxr::ContentMaskCoverageCells(cells) > 0;
                        if (ok) {
                            g_contentMaskCells.swap(cells);
                            g_contentMaskW = mW;
                            g_contentMaskH = mH;
                            if (!g_contentMaskChaining) {
                                g_contentMaskChaining = true;
                                LOG_INFO("XR_DXR_depth_budget v3: content mask chaining started (%ux%u cells, %u occupied)",
                                         mW, mH, dxr::ContentMaskCoverageCells(g_contentMaskCells));
                            }
                        } else {
                            g_contentMaskCells.clear();
                        }
                    }
                    if (!wantContentMask || g_contentMaskCells.empty()) {
                        g_contentMaskCells.clear();
                        if (g_contentMaskChaining) {
                            g_contentMaskChaining = false;
                            LOG_INFO("XR_DXR_depth_budget v3: content mask chaining stopped "
                                     "— falling back to the content bounds / runtime ROI");
                        }
                    }
                    // 'I' — snapshot the multi-view atlas. Runtime-owned
                    // readback via xrCaptureAtlasDXR (no app-side staging
                    // texture); skipped for mono (1x1). The prefix carries no
                    // ".png" — the runtime appends "_atlas.png".
                    if (g_input.captureAtlasRequested) {
                        g_input.captureAtlasRequested = false;
                        const uint32_t cols = tileColumns > 0 ? tileColumns : 1u;
                        const uint32_t rows =
                            (xr.renderingModeCount > 0 && xr.renderingModeTileRows[m] > 0)
                                ? xr.renderingModeTileRows[m]
                                : (((uint32_t)eyeCount + cols - 1) / cols);
                        if (!g_modelRenderer.hasModel()) {
                            LOG_WARN("Capture skipped: no model loaded");
                        } else if (cols <= 1 && rows <= 1) {
                            LOG_WARN("Capture skipped: mono (1x1) layout");
                        } else if (xr.pfnCaptureAtlasEXT && xr.session != XR_NULL_HANDLE) {
                            const auto dot = g_loadedFileName.find_last_of('.');
                            std::string stem = (dot == std::string::npos)
                                ? g_loadedFileName : g_loadedFileName.substr(0, dot);
                            if (stem.empty()) stem = "scene";
                            const std::string prefix = MakeCaptureAtlasPrefix(stem, cols, rows);
                            XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
                            info.next = nullptr;
                            info.stage = XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR;
                            strncpy(info.pathPrefix, prefix.c_str(), XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
                            const XrResult cr = xr.pfnCaptureAtlasEXT(xr.session, &info, nullptr);
                            if (XR_SUCCEEDED(cr)) LOG_INFO("Atlas capture requested -> %s_atlas.png", prefix.c_str());
                            else LOG_WARN("xrCaptureAtlasDXR failed: 0x%x", (unsigned)cr);
                        } else {
                            LOG_WARN("Capture skipped: XR_DXR_atlas_capture not available");
                        }
                    }

                    // Click-through punch (Ctrl+T). Must run BEFORE the
                    // release — it reads the atlas the frame just rendered and
                    // hands it back in COLOR_ATTACHMENT_OPTIMAL, which is the
                    // layout the runtime expects at xrReleaseSwapchainImage.
                    // Same placement as windows/main.cpp:3439.
                    if (xr.hasAppWindow) {
                        // LIVE content size, from the window helper — the
                        // rect the runtime renders and the view tiles map
                        // onto (bar excluded; the helper offsets and unions
                        // the bar itself).
                        uint32_t winPxW = 0, winPxH = 0;
                        g_window.current_size(&winPxW, &winPxH);
                        const uint32_t lastEye = (uint32_t)(eyeCount - 1);
                        ClickthroughParams cp;
                        cp.dev = vkDevice;
                        cp.phys = physDevice;
                        cp.queue = graphicsQueue;
                        cp.queueFamily = queueFamilyIndex;
                        cp.viewImage = targetImage;
                        cp.viewFormat = swapFormat;
                        cp.tileW = renderW;
                        cp.tileH = renderH;
                        cp.firstTileX = tileOffsets[0].first;
                        cp.firstTileY = tileOffsets[0].second;
                        cp.lastTileX = tileOffsets[lastEye].first;
                        cp.lastTileY = tileOffsets[lastEye].second;
                        cp.twoViews = eyeCount > 1;
                        cp.window = &g_window;
                        cp.winW = winPxW;
                        cp.winH = winPxH;
                        cp.transparentBg = g_transparentBg && !mvbrowser::showing();
                        // A WM-decorated X11 window (DXR_X11_WM_DECORATIONS=1)
                        // or a fullscreen one is never shaped: the frame needs
                        // the whole window for move/resize, and a fullscreen
                        // overlay has no desktop beside it to click through to.
                        static const bool s_wmDecorated = [] {
                            const char* e = getenv("DXR_X11_WM_DECORATIONS");
                            return e != nullptr && e[0] != '\0' && strcmp(e, "0") != 0;
                        }();
                        cp.decorated = g_window.is_fullscreen() ||
                                       (s_wmDecorated && g_window.backend() == DxrWindowBackend::X11);
                        // The header bar is always kept clickable by the
                        // helper; it also counts as "reachable" below.
                        cp.chromeVisible = g_window.header_bar_visible();
                        ClickthroughUpdate(cp);
                    }

                    ReleaseSwapchainImage(xr);
                }
            }
        }

        // XR_DXR_depth_budget ROI chain (Windows' frameEndNext): mask first,
        // then bounds, so the bounds head points at the mask — both reachable;
        // the runtime's precedence is mask -> bounds -> whole canvas regardless
        // of order. The retained mask re-chains on frames that skip rendering.
        XrFrameEndInfo roiChain = {XR_TYPE_FRAME_END_INFO};
        XrContentMaskDXR contentMask = {};
        XrContentBoundsDXR contentBounds = {};
        if (xr.hasDepthBudgetExt && xr.depthBudgetExtVersion >= 3 && !g_contentMaskCells.empty()) {
            dxr::ChainContentMask(roiChain, contentMask, g_contentMaskCells, g_contentMaskW, g_contentMaskH);
        }
        if (haveContentBounds) dxr::ChainContentBounds(roiChain, contentBounds, contentBoundsUV);

        const XrCompositionLayerBaseHeader* browserHdr =
            browserOn ? (const XrCompositionLayerBaseHeader*)&browserLayer : nullptr;
        XrResult endResult;
        if (rendered) {
            endResult = EndFrame(xr, frameState.predictedDisplayTime,
                     projectionViews.data(), (uint32_t)projectionViews.size(), roiChain.next, browserHdr);
        } else {
            XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
            ei.next = roiChain.next;
            ei.displayTime = frameState.predictedDisplayTime;
            ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            ei.layerCount = browserOn ? 1 : 0; ei.layers = browserOn ? &browserHdr : nullptr;
            endResult = xrEndFrame(xr.session, &ei);
        }
        if (browserOn) {
            if (endResult == XR_ERROR_LAYER_INVALID) mvbrowser::disable();
            else mvbrowser::report_frame(XR_SUCCEEDED(endResult));
        }
        // Between frames: a model loading in the background uploads a piece, or is
        // swapped in; a user's model that has settled gets its thumbnail, and the Library
        // makes the missing ones of the models it shows.
        g_loads.Pump(g_modelRenderer);
        g_backfill.Tick(g_modelRenderer, g_loads, mvbrowser::showing(), mvbrowser::thumbnail_candidates);
        g_thumbs.Tick(g_modelRenderer);
        if (g_thumbs.TakeWritten()) mvbrowser::thumbnails_changed();
    }

    // A load still being read is not waited for (model_load_queue.h).
    g_backfill.Stop(g_loads);  // its renderer, while the device lives
    const bool loaderEnded = g_loads.Shutdown(200);
    mvbrowser::hud_destroy();       // its swapchain and Vulkan objects, while the session and device live
    g_modelRenderer.setOverlayDraw(nullptr);
    g_modelRenderer.cleanup();      // waits for the device: the hand buffers are idle after this
    g_handRenderer.destroy();
    g_handTracking.destroy();       // trackers before the session
    if (vkDevice) vkDeviceWaitIdle(vkDevice);
    if (vkDevice) {
        ClickthroughDestroy(vkDevice);
        if (g_clearPool != VK_NULL_HANDLE) { vkDestroyCommandPool(vkDevice, g_clearPool, nullptr); g_clearPool = VK_NULL_HANDLE; }
    }
    CleanupOpenXR(xr);
    if (vkDevice) vkDestroyDevice(vkDevice, nullptr);
    if (vkInstance) vkDestroyInstance(vkInstance, nullptr);
    g_cursor.enable(0);   // restores the OS cursor while the window still exists
    g_window.destroy();   // LAST: the runtime's VkSurfaceKHR borrowed this connection
    LOG_INFO("Clean exit");
    if (!loaderEnded) modelviewer::QuitWithoutWaiting(0);
    return 0;
}
