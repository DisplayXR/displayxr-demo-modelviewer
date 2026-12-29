// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  SR 3DGS OpenXR Ext VK - glTF 2.0 PBR model viewer with OpenXR (Vulkan)
 *
 * Renders glTF 2.0 models on tracked 3D displays via OpenXR.
 * Based on cube_handle_vk with the cube/grid renderer replaced by
 * a 3DGS.cpp compute pipeline.  Features a "Load Scene" button as a
 * window-space layer overlay.
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>   // DragAcceptFiles / DragQueryFileA / DragFinish (WM_DROPFILES)
#include <shlwapi.h>
#include <shlobj.h>
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

#include "logging.h"
#include "input_handler.h"
#include "mode_keys.h"         // dxr::kModeChordHint (input_handler.cpp resolves Ctrl+Shift+3/2/1)
#include "xr_session.h"
#include "model_renderer.h"
#include "gltf_siblings.h"   // .gltf external buffer/image URI policy (#114)
#include "display3d_view.h"
#include "projection_depth.h"
#include "clip_policy.h"       // dxr::ResolveClipPlanes / ChainRearDepthBudget (#116, XR_DXR_depth_budget)
#include "content_bounds.h"    // dxr::ProjectAabbToCanvasBounds / ChainContentBounds (v2 content-bounds ROI, brief §5)
#include "content_mask.h"      // dxr::ContentMaskFromCoverage / ChainContentMask (v3 silhouette-mask ROI, brief §6)

#include "hud_renderer.h"
#include "text_overlay.h"
#include "atlas_capture.h"
#include "vk_overlay_kit.h"   // dxr::CachedLayerUploader (#837 — no per-frame layer upload+wait)
#include "vk_clickthrough_region.h" // dxr::ClickThroughRegion (#833 — transparent-mode punch-through)
#include "win_window_drag.h"        // dxr::RmbWindowDrag (move the borderless overlay)
#include "recenter_control.h"  // dynamic-recenter per-axis pins (P then X/Y/Z; DXR_RECENTER_PIN)
#include "toast.h"             // dxr::ToastState — transient on-screen confirmation
#include "hand_tracking.h"     // XR_EXT_hand_tracking consumer + display->world joint map
#include "hand_gestures.h"     // pinch gestures -> orbit deltas (pure math, unit-tested)
#include "orbit_motion.h"      // fling inertia + reset glide (docs/orbit-motion.md)
#include "hand_renderer.h"     // translucent hand mesh via ModelRenderer's overlay hook
#include "model_auto_animation.h"  // modelviewer::AutoAnimation: the clip picker (Auto, or one looping clip)
#include "model_auto_rotate.h"  // modelviewer::AutoRotateAtLoad: animated models open with auto-rotate off
#include "model_orbit.h"       // turntable: orbit state -> model transform, rig stays fixed
#include "zone_default.h"      // dxr::FullWindowZone — zones-by-default (#63 / INV-5.6)
#include "auto_fit.h"          // dxr::AutoFitVHeight / FitTransition — shared width-aware framing
#include "auto_fit_canvas.h"   // dxr::AutoFitCanvas — the runtime-resolved viewport (shell tile)
#include "model_fit.h"         // modelviewer::FitVHeight — the page-parity framing rule
#include "model_safe_area.h"   // modelviewer::SafeArea — the rect the model is framed in
#include "headset_view.h"     // dxr::HeadsetViewToRig: a VR headset's own OpenXR runtime
#include "tile_clamp.h"       // modelviewer::ClampTileToAtlas: a window larger than the display
#include "model_cursor_depth.h" // depth-aware cursor (XR_DXR_cursor_depth): runtime-drawn, model ray cast
#include "browser_hud.h"       // the in-app model browser (model_common/browser/), standalone only
#include "desktop_places.h"    // its Samples / Recent / folders
#include "model_load_queue.h"  // models load in the background
#include "model_thumbnail.h"   // a user's model gets its 3D thumbnail on first open
#include "thumbnail_backfill.h" // ... and the Library makes the missing ones without opening
#include <shobjidl.h>          // IFileOpenDialog (the browser's "Add folder...")
#include <windowsx.h>          // GET_X_LPARAM / GET_Y_LPARAM
// ── The undock launch contract (displayxr-common v2.9.0) ──────────────────
// One grammar + one security policy shared with the splat viewer: a web page
// or a CAD app spawns this viewer transparent, borderless and topmost at a
// given screen rect showing a given asset — with no post-creation style flip.
#include "launch_args.h"       // dxr::ParseLaunchArgsFromCommandLine / LaunchArgs
#include "url_fetch.h"         // dxr::FetchUrlToCache / DefaultCacheDir
#include "view_protocol.h"     // dxr::EnsureViewProtocolRegistered / single-instance

#include <atomic>
#include <cstdarg>   // ToastF varargs
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>   // snprintf (XR_DXR_mcp_tools JSON formatting, #47)
#include <cstdlib>  // strtod
#include <cstring>  // strcmp / strstr / strchr
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace DirectX;

static const char* APP_NAME = "model_viewer_handle_vk_win";

static const wchar_t* WINDOW_CLASS = L"DisplayXRModelViewerClass";
static const wchar_t* WINDOW_TITLE = L"DXR Model Viewer";

// ── Launch contract state ────────────────────────────────────────────────
// Parsed ONCE at the top of WinMain and read-only afterwards, so every
// consumer below (window creation, auto-fit, the --src fetch) sees the same
// validated values. A hostile protocol URL never reaches any of them: an
// entry in `errors` aborts the launch before the window exists.
static dxr::LaunchArgs g_launch;
// True once any launch (startup or forwarded over WM_COPYDATA) carried a
// --rect: an undock, whose page tile framed with the web rule, so the fit
// keeps the web rule too (common/model_fit.h, the portrait rule). g_launch is
// startup-only; this follows forwarded launches. Read by the fit on the
// render thread, written on the window thread.
static std::atomic<bool> g_undockRect{false};
// Held for the process lifetime when THIS process is the single instance —
// a second launch of the same scheme forwards its URL here by WM_COPYDATA
// instead of opening a second floating window over the desktop.
static HANDLE g_singleInstanceMutex = nullptr;
// Window title. `--title` is a SUFFIX, never a replacement: the base string
// is load-bearing for the repo's AppActivate-driven capture workflow
// (CLAUDE.md § Self-verifying a render).
static std::wstring g_windowTitle;
// `--vh` pins the virtual display height the asset was authored at. Auto-fit
// must then NOT re-derive it — the caller is asserting the asset's real-world
// scale, which is the whole point of undocking a CAD part at 1:1. 0 = no pin.
static std::atomic<float> g_vhOverride{0.0f};
// `--pose=YAW,PITCH[,ZOOM]` (protocol `pose=`) is the orbit the SENDER was
// showing the asset at when the user undocked it. Applied once per load, after
// the fit has framed the model, so the undocked view opens on the same face the
// page tile was showing rather than snapping face-on. Degrees, page (web SDK
// `setPose`) convention; zoom is a multiplier on the fit. See the mapping note
// on ApplyLaunchPose_locked for the sign convention and how it was established.
static std::atomic<bool>  g_hasLaunchPose{false};
static std::atomic<float> g_launchPoseYawDeg{0.0f};
static std::atomic<float> g_launchPosePitchDeg{0.0f};
static std::atomic<float> g_launchPoseZoom{1.0f};
// `--margin=` (protocol `margin=`) is the fraction of the window the framed
// asset may fill — the sender's own fit margin. The page only sends it when a
// product overrides the SDK default, so absent means "use ours", which is the
// same number (dxr::kAutoFitDefaultFill = 0.8). `--vh` still outranks it: a
// margin tunes the GUESS, a vh pin replaces it.
static std::atomic<float> g_fitFill{dxr::kAutoFitDefaultFill};
static std::atomic<bool>  g_marginPinned{false};  //!< g_fitFill came from --margin (for logging)
// One --src download at a time (a WM_COPYDATA re-drive while a fetch is in
// flight would otherwise race two workers onto the same toast + load queue).
static std::atomic<bool> g_srcFetchInFlight{false};

// DXR_LAUNCH_QUIET=1 suppresses every launch-time dialog (refusal,
// sibling-not-installed, sibling-launch-failed). Those boxes exist for a
// PERSON: a protocol launch has no console, so without one a rejected link
// looks identical to a crash. Under an automated check the same box is a
// liability — it is modal, it sits on the panel until someone clicks OK, and
// the check that raised it has already exited. So agents and CI set this and
// read the log line + the exit code instead, which are the authority the box
// only ever restated. Never suppresses a log line and never changes an exit
// code. `DXR_LAUNCH_QUIET=0` explicitly disarms it.
static bool LaunchQuiet() {
    wchar_t buf[8] = {};
    const DWORD n = GetEnvironmentVariableW(L"DXR_LAUNCH_QUIET", buf, 8);
    return n > 0 && n < 8 && buf[0] != L'0';
}

// Every launch-path MessageBoxW goes through here so the quiet override
// cannot be forgotten at one call site.
static void LaunchDialog(const wchar_t* text, const wchar_t* caption, UINT icon) {
    if (LaunchQuiet()) {
        LOG_INFO("DXR_LAUNCH_QUIET=1 — dialog suppressed: %ls", text);
        return;
    }
    MessageBoxW(nullptr, text, caption, MB_OK | icon);
}

// HUD overlay fractions. Layer spans full window height so chrome buttons
// can sit at the window top while the info panel anchors to the bottom-left
// (matching the macOS demo's split). The vk_native compositor now uses an
// alpha-blended draw pass for window-space layers, so the empty middle of
// the texture stays invisible. Font sizing is anchored to the legacy
// 0.5-fraction so text doesn't grow with the taller texture.
static const float HUD_WIDTH_FRACTION = 0.30f;
static const float HUD_HEIGHT_FRACTION = 1.0f;
static const float HUD_FONT_BASE_FRACTION = 0.50f;

// ── Toast layer (transient confirmation chip) ────────────────────────────────
// Its own window-space layer, bottom-centre, submitted ONLY while a toast is
// live (dxr::ToastState decides) — so it is a true toggle, not a transparent
// layer, and it is independent of the Tab-toggled HUD info panel: a confirmation
// must be visible at the moment of the action whether or not the HUD is up.
// Geometry comes from dxr::ComputeToastLayerRect (displayxr-common): the chip
// is sized off the window's SHORTER side so it looks identical in this
// landscape window and in the avatar demo's portrait one.
static const uint32_t TOAST_TEX_W = 768;
static const uint32_t TOAST_TEX_H = 96;
static const uint32_t TOAST_FONT_BASE = TOAST_TEX_H * 11;   // ~45px glyphs in a 96px pill
static const float    TOAST_SIZE_FRACTION = 0.60f;          // of the shorter window side
static const float    TOAST_Y_FRACTION = 0.84f;             // near the bottom edge


// ── XR_DXR_view_rig consume-path math (#396 W7) ──────────────────────────────
// View/projection builders for the runtime's render-ready XrView{pose, fov}:
// GL convention, column-major float[16], matching the macOS main.mm helpers
// (per-platform duplication is the accepted pattern for these ~20 lines).

static void mat4_identity(float* m) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_multiply(float* out, const float* a, const float* b) {
    float tmp[16];
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) {
                sum += a[k * 4 + row] * b[col * 4 + k];
            }
            tmp[col * 4 + row] = sum;
        }
    }
    memcpy(out, tmp, sizeof(tmp));
}

static void mat4_translation(float* m, float tx, float ty, float tz) {
    mat4_identity(m);
    m[12] = tx; m[13] = ty; m[14] = tz;
}

static void mat4_from_xr_fov(float* m, XrFovf fov, float nearZ, float farZ) {
    float tanL = tanf(fov.angleLeft);
    float tanR = tanf(fov.angleRight);
    float tanU = tanf(fov.angleUp);
    float tanD = tanf(fov.angleDown);
    float w = tanR - tanL;
    float h = tanU - tanD;
    memset(m, 0, 16 * sizeof(float));
    m[0]  = 2.0f / w;
    m[5]  = 2.0f / h;
    m[8]  = (tanR + tanL) / w;
    m[9]  = (tanU + tanD) / h;
    m[10] = -(farZ + nearZ) / (farZ - nearZ);
    m[11] = -1.0f;
    m[14] = -(2.0f * farZ * nearZ) / (farZ - nearZ);
}

static void mat4_view_from_xr_pose(float* viewMat, XrPosef pose) {
    float qx = pose.orientation.x, qy = pose.orientation.y;
    float qz = pose.orientation.z, qw = pose.orientation.w;
    float rot[16];
    mat4_identity(rot);
    rot[0]  = 1 - 2*(qy*qy + qz*qz);
    rot[1]  = 2*(qx*qy + qz*qw);
    rot[2]  = 2*(qx*qz - qy*qw);
    rot[4]  = 2*(qx*qy - qz*qw);
    rot[5]  = 1 - 2*(qx*qx + qz*qz);
    rot[6]  = 2*(qy*qz + qx*qw);
    rot[8]  = 2*(qx*qz + qy*qw);
    rot[9]  = 2*(qy*qz - qx*qw);
    rot[10] = 1 - 2*(qx*qx + qy*qy);
    float invRot[16];
    mat4_identity(invRot);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            invRot[j*4+i] = rot[i*4+j];
    float invTrans[16];
    mat4_translation(invTrans, -pose.position.x, -pose.position.y, -pose.position.z);
    mat4_multiply(viewMat, invRot, invTrans);
}

static void quat_rotate_vec3(XrQuaternionf q, float vx, float vy, float vz,
    float* ox, float* oy, float* oz) {
    float tx = 2.0f * (q.y * vz - q.z * vy);
    float ty = 2.0f * (q.z * vx - q.x * vz);
    float tz = 2.0f * (q.x * vy - q.y * vx);
    *ox = vx + q.w * tx + (q.y * tz - q.z * ty);
    *oy = vy + q.w * ty + (q.z * tx - q.x * tz);
    *oz = vz + q.w * tz + (q.x * ty - q.y * tx);
}

// Display-local eye distance for the ZDP-anchored clip (#396 W7 consume path):
// z of (rigPose^-1 * eyeWorld). Equals the old eye_display.z so near = ez - vH /
// far = ez + far_offset stays identical. fov is clip-independent — this is all
// the app keeps of the old per-eye Kooima math.
static float RigLocalEyeZ(const XrPosef& rig, const XrVector3f& eyeWorld) {
    XrQuaternionf inv = {-rig.orientation.x, -rig.orientation.y,
                         -rig.orientation.z, rig.orientation.w};
    float ox, oy, oz;
    quat_rotate_vec3(inv,
                     eyeWorld.x - rig.position.x,
                     eyeWorld.y - rig.position.y,
                     eyeWorld.z - rig.position.z,
                     &ox, &oy, &oz);
    return oz;
}

// sim_display output mode switching (legacy — replaced by unified rendering mode)
typedef void (*PFN_sim_display_set_output_mode)(int mode);
static PFN_sim_display_set_output_mode g_pfnSetOutputMode = nullptr;

// Global state
static InputState g_inputState;
// Standalone demo: bare TAB toggles the HUD (displayxr::common defaults to
// SHIFT+TAB so runtime test apps don't shadow the workspace shell's
// focus-cycle binding).
static const bool g_inputInit = [] {
    g_inputState.hudToggleRequiresShift = false;
    return true;
}();
static std::mutex g_inputMutex;
// Fling inertia + the reset glide (docs/orbit-motion.md). Guarded by
// g_inputMutex: the mouse hooks run on the window thread, the hands and the
// per-frame step on the render thread.
static modelviewer::OrbitMotion g_orbitMotion;
// The next reset lands at once instead of gliding (a model load, MCP
// frame_model, deterministic captures). Guarded by g_inputMutex.
static bool g_orbitResetInstant = false;
// Trackball orbit (docs/orbit-motion.md §7). The user's drags, pinches and
// flings do not move InputState::yaw / ::pitch any more: they turn g_orbitTb,
// a rotation applied in SCREEN space on top of the turntable pose, so the
// model always turns the way the hand moves, about any axis, with no pole.
//   orientation = turntable(yaw, pitch, roll) * g_orbitTb
// yaw / pitch stay what the fit, the auto-orbit, a reset and the MCP tools set.
// g_tbU / g_tbV are the summed drag angles (about screen-up / screen-right):
// the plane OrbitMotion samples for the fling and coasts in. g_tbW is the
// third rotation-vector component while a reset glides the trackball home.
// All under g_inputMutex.
static XMFLOAT4 g_orbitTb = {0.0f, 0.0f, 0.0f, 1.0f};
static float g_tbU = 0.0f, g_tbV = 0.0f, g_tbW = 0.0f;

//! Turn the trackball by screen-space angles (same signs as the old yaw /
//! pitch / roll deltas).
static void OrbitTbRotate(float dYaw, float dPitch, float dRoll) {
    const XMVECTOR d = XMQuaternionRotationRollPitchYaw(dPitch, dYaw, dRoll);
    const XMVECTOR q = XMQuaternionNormalize(XMQuaternionMultiply(d, XMLoadFloat4(&g_orbitTb)));
    XMStoreFloat4(&g_orbitTb, q);
}

//! Trackball <- rotation vector (x = about screen-right, y = about screen-up,
//! z = about the view axis), radians.
static void OrbitTbFromRotVec(float x, float y, float z) {
    const float angle = std::sqrt(x * x + y * y + z * z);
    if (angle < 1.0e-7f) {
        g_orbitTb = {0.0f, 0.0f, 0.0f, 1.0f};
        return;
    }
    XMStoreFloat4(&g_orbitTb, XMQuaternionRotationAxis(XMVectorSet(x, y, z, 0.0f), angle));
}

//! Rotation vector of a unit quaternion, shortest way (angle <= pi).
static void OrbitRotVec(FXMVECTOR qIn, float out[3]) {
    XMFLOAT4 q;
    XMStoreFloat4(&q, XMQuaternionNormalize(qIn));
    if (q.w < 0.0f) { q.x = -q.x; q.y = -q.y; q.z = -q.z; q.w = -q.w; }
    const float s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    if (s < 1.0e-7f) { out[0] = out[1] = out[2] = 0.0f; return; }
    const float k = 2.0f * std::atan2(s, q.w) / s;
    out[0] = q.x * k; out[1] = q.y * k; out[2] = q.z * k;
}

static void OrbitTbClear() {
    g_orbitTb = {0.0f, 0.0f, 0.0f, 1.0f};
    g_tbU = g_tbV = g_tbW = 0.0f;
}

//! The turntable yaw / pitch that best describe the pose on screen (the
//! trackball folded in, any roll dropped), for the MCP read-back.
static void OrbitEffectiveYawPitch(float yaw, float pitch, float roll, float* outYaw, float* outPitch) {
    if (g_orbitTb.x == 0.0f && g_orbitTb.y == 0.0f && g_orbitTb.z == 0.0f) {
        *outYaw = yaw; *outPitch = pitch;
        return;
    }
    const XMVECTOR q = XMQuaternionMultiply(XMLoadFloat4(&g_orbitTb),
                                            XMQuaternionRotationRollPitchYaw(pitch, yaw, roll));
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, XMMatrixRotationQuaternion(q));
    float sp = -m._32;
    sp = sp > 1.0f ? 1.0f : (sp < -1.0f ? -1.0f : sp);
    *outPitch = std::asin(sp);
    *outYaw = std::atan2(m._31, m._33);
}
// Idle reset (kiosk): after this long without user input the view glides home
// by itself, once per idle period. DXR_MODELVIEWER_IDLE_RESET_S, 0 = off.
// "User input" is any change of InputState::lastInputTimeSec the frame loop
// did not write itself, or a held drag. Render-thread state.
static double g_idleResetAfterS = 20.0;
static double g_idleActivitySec = 0.0;   //!< last user input (OrbitNowSec clock)
static double g_idlePrevStamp = -1.0;    //!< lastInputTimeSec the frame loop last saw / wrote
static bool g_idleResetDone = false;     //!< this idle period already reset
static bool g_idleGlide = false;         //!< the glide in flight is an idle reset
static bool g_idleKeepYaw = false;       //!< ...and leaves yaw to the running auto-orbit

static double OrbitNowSec() {
    using namespace std::chrono;
    return (double)duration_cast<microseconds>(high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
}

static void LogFlingVerdict(const char* who) {
    const modelviewer::FlingVerdict& v = g_orbitMotion.lastVerdict();
    LOG_INFO("orbit: %s release -> %s: %s (%.2f rad/s, peak %.2f, travel %.2f rad)", who,
             v.fling ? "FLING" : "stop", v.reason, v.speed, v.peak, v.travel);
}

// Mouse side of the fling, called under g_inputMutex right after the shared
// UpdateInputState (which owns the drag itself and mutates yaw/pitch). The
// samples carry the message time, so the release speed is measured from the
// events, not from frame sampling.
static void OrbitMouseHook(UINT msg, float dYaw, float dPitch) {
    const bool mouseDrag = g_orbitMotion.dragging() &&
                           g_orbitMotion.dragSource() == modelviewer::OrbitSource::Mouse;
    if (msg == WM_MOUSEMOVE && g_inputState.dragging) {
        const double t = OrbitNowSec();
        if (!mouseDrag) g_orbitMotion.beginDrag(modelviewer::OrbitSource::Mouse, t, g_tbU, g_tbV);
        // beginDrag is a no-op for a drag held through a reset: it drives nothing.
        if (g_orbitMotion.dragging() && g_orbitMotion.dragSource() == modelviewer::OrbitSource::Mouse) {
            g_tbU += dYaw;
            g_tbV += dPitch;
            OrbitTbRotate(dYaw, dPitch, 0.0f);
            g_orbitMotion.dragSample(t, g_tbU, g_tbV);
        }
    } else if (msg == WM_LBUTTONUP) {
        if (mouseDrag) {
            g_orbitMotion.endDrag(OrbitNowSec(), g_tbU, g_tbV);
            LogFlingVerdict("mouse");
        } else {
            g_orbitMotion.cancelDrag();  // clears a reset-suppressed drag
        }
    }
}
static std::atomic<bool> g_running{true};
static XrSessionManager* g_xr = nullptr;
// The load fit's look-around scale (common/model_safe_area.h), kept for the viewport refits.
static float g_lookScale = 1.0f;

// Hand tracking (XR_EXT_hand_tracking): joints -> pinch gestures -> orbit
// deltas on the shared input state, plus a translucent hand mesh drawn
// through the renderer's overlay hook. Render-thread owned; inert when the
// runtime has no hand-tracking provider.
static modelviewer::HandTracking          g_handTracking;
static modelviewer::HandGestureController g_handGestures;
// VR headset (IsHeadsetSession): where the rig's display stands in the room, and the
// request to put it in front of the viewer again. Render thread only.
static bool IsHeadsetSession(const XrSessionManager* xr);
static dxr::HeadsetPanel g_headsetPanel;
static bool g_headsetPlace = true;
// The canvas height the runtime resolved for the latest view locate (raw
// channel); with the display height it gives the gesture math its length
// scale, so a pinch drag reads in full-display metres in any window size.
static float g_handCanvasHeightM = 0.f;
static modelviewer::HandRenderer          g_handRenderer;
static float g_handRoll = 0.0f;          // model roll (two-hand twist); render thread only
static bool  g_handsEverSeen = false;    // first detection -> toast
static const float kHandColorLeft[3]  = {0.30f, 0.75f, 1.00f};   // cyan
static const float kHandColorRight[3] = {1.00f, 0.62f, 0.28f};   // amber

// Same clock as displayxr-common's input_handler.cpp NowSec() (which is
// file-local there): InputState::lastInputTimeSec is compared against it.
static double HandNowSec() {
    using namespace std::chrono;
    return (double)duration_cast<microseconds>(
        high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
}
static UINT g_windowWidth = 1280;
static UINT g_windowHeight = 720;
// The app window, published as soon as CreateAppWindow() returns. Auto-fit
// needs the *live* client rect (its aspect is what the width rule keys off),
// and the WM_SIZE-maintained statics above still hold the requested creation
// size until the first resize lands. Null before window creation and after
// teardown — callers must fall back to the statics.
static HWND g_appHwnd = nullptr;

// 3DGS state
static ModelRenderer g_modelRenderer;
static modelviewer::AutoAnimation g_autoAnimation;   // the clip picker's state (render thread, like the renderer)
// Cross-thread scene-load queue: the file dialog runs on the main (message-pump)
// thread, but the actual ModelRenderer::loadScene() submits Vulkan work on the
// graphics queue and so MUST run on the same thread that drives per-frame
// rendering — otherwise concurrent vkQueueSubmit/vkQueueWaitIdle from two
// threads on a single VkQueue is undefined behaviour and crashes some drivers
// (NVIDIA in particular). Main thread posts the picked path here; the render
// thread picks it up between frames.
static std::atomic<bool> g_loadRequested{false};
static std::string g_pendingLoadPath;
// True when the queued path came from a --src download rather than from the
// user. A remote asset must never be able to raise a MODAL dialog on the
// render thread: under the undock contract the window is topmost and shaped,
// the box would stop the scene and sit on the panel until someone clicked it,
// and that someone may be a web page away. Guarded by g_pendingLoadPathMutex
// with the path it belongs to.
static bool g_pendingLoadFromUrl = false;
static std::mutex g_pendingLoadPathMutex;
// 'L' cycles the lighting mode, and since the `room` mode was added that is no
// longer a pure uniform change: entering or leaving room REBAKES the IBL cubes
// (sky.glsl <-> room.glsl), which is vkQueueWaitIdle + a few dozen submits on
// the same single graphics queue the paragraph above is about. So L goes
// through the same door the file dialog does - the key handler only counts the
// presses, the render thread performs them between frames. A counter rather
// than a flag so a fast lll is three modes on, not one.
static std::atomic<int> g_lightingCyclePending{0};
// 'I' key: capture the multi-view atlas region (cols × rows × renderW × renderH)
// of the swapchain to a PNG in %USERPROFILE%\Pictures\DisplayXR\. Skipped for
// 1×1 (mono) layouts. Helper lives in test_apps/common/atlas_capture*.
static std::atomic<bool> g_captureAtlasRequested{false};
// Ctrl+T: opaque ⇄ transparent background. Always-on session-level
// transparency is wired at xrCreateSession; this flag only flips the
// renderer's output alpha (1 → 1-T) so background-uncovered pixels
// punch through to the desktop.
static std::atomic<bool> g_transparentBg{false};
// #833 punch-through: under opaque present (DXR_PRESENT_OPAQUE) DWM completes
// no blends, so transparent mode must CARVE the uncovered pixels out of the
// window (dxr::ClickThroughRegion) instead of relying on alpha — and a shaped
// WS_EX_NOREDIRECTIONBITMAP window can never paint an OS frame, so Ctrl+T
// also goes borderless (WS_POPUP) while transparent. kBorderlessMsg runs the
// style swap on the window-owning thread; the render thread posts it.
static const UINT kBorderlessMsg = WM_APP + 0x33;
static std::atomic<bool> g_borderless{false};
static dxr::ClickThroughRegion g_punch; // render-thread owned
static dxr::RmbWindowDrag g_windowDrag; // window-thread owned (WndProc)
// Toast band published by the render thread's toast block so the region
// keeps the chip visible (a shaped window clips ANY pixel outside the
// region — including post-weave Local2D layers).
static std::mutex g_toastBandMtx;
static RECT g_toastBand = {0, 0, 0, 0};
static bool g_toastBandLive = false;
static std::string g_loadedFileName;
static std::mutex g_sceneMutex;

// The thumbnail a user's model gets the first time it opens (model_thumbnail.h): the
// browser lists it in Recent and in the user's folders, in 2D and in the 3D grid. Opened /
// Cancel from whichever thread loaded the model (under g_sceneMutex); Tick on the render
// thread, under g_sceneMutex too.
static mvbrowser::ThumbnailOnOpen g_thumbs;

// Models load in the background (model_load_queue.h): a wait animation takes the old
// model's place until the new one is ready. Every call holds g_sceneMutex; Pump runs on the
// render thread between frames. g_loadingAlpha is what the chrome reads (no lock).
static modelviewer::ModelLoadQueue g_loads;
// While the Library shows, the missing pictures of the user's models in it are made
// without opening them (thumbnail_backfill.h). Ticked on the render thread between
// frames, under g_sceneMutex like g_loads.
static mvbrowser::ThumbnailBackfill g_backfill;
static std::atomic<float> g_loadingAlpha{0.0f};
static bool DeterministicCaptureRequested();

// The folder this executable is in (the bundled samples sit beside it).
static std::string ThumbExeDir() {
    char exePath[MAX_PATH] = {0};
    if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH)) return std::string();
    char* slash = strrchr(exePath, '\\');
    if (!slash) slash = strrchr(exePath, '/');
    if (!slash) return std::string();
    *slash = '\0';
    return exePath;
}

// A model loaded from `path`: a user's file gets its thumbnail once it has settled; a
// bundled sample (or a URL download, a temporary file) does not, and drops a capture
// still pending.
static void NoteModelLoaded(const std::string& path, bool userFile = true) {
    if (!userFile || mvbrowser::DesktopPlaces::IsSample(path, ThumbExeDir())) g_thumbs.Cancel();
    else g_thumbs.Opened(path);
}
// True when the loaded model has animation clips — gates the animation button
// layer + its click hit-test (read on the UI thread, set on load).
static std::atomic<bool> g_hasAnimations{false};
// Auto-rotate as chosen for the CURRENT model: the load rule's default
// (common/model_auto_rotate.h: off for a model with clips, on for a static one),
// then whatever M / the dock's Auto-rotate set. A view reset restores this --
// the shared UpdateCameraMovement clears animateEnabled on Space -- so the
// user's toggle holds for the model until another model loads.
static std::atomic<bool> g_autoRotateChoice{true};
static bool DeterministicCaptureRequested();   // below

// Animation-button window-space layer resources: created in main() (when the
// HUD swapchain — i.e. window-space layers — is available), used by the render
// thread. The swapchain is app-owned state (displayxr::common's
// XrSessionManager carries no app-named fields, #396 W4) — created via the
// lib's CreateWindowSpaceSwapchain generic, destroyed before CleanupOpenXR.
// Zones-by-default (#63 / INV-5.6): one full-window XrDisplayZoneDXR chained
// on locate + projection every frame. Buys the zones-frame composition rules —
// most visibly, the toast below can be a Local2D layer composited POST-weave,
// so it stops being clipped by the transparency silhouette in Ctrl+T mode.
// Unavailable (old runtime / extension pair absent / headless): both chain
// calls return NULL and every path below degrades to the legacy frame.
static dxr::FullWindowZone g_fwZone;

// Toast layer resources (the legacy chip, when the viewer chrome is not drawing
// it); the layer is only submitted on the frames dxr::ToastState says a message is live.
static dxr::ToastState g_toast;

// Post a toast from a printf-style ASCII string. Every user-visible confirmation
// in this app goes through here so the wording and lifetime stay consistent.
// ASCII in / wide out: the chip rasterizer takes std::wstring, but every message
// we produce is ASCII, so %hs widening is enough and avoids a locale dependency.
static void ToastF(const char* fmt, ...) {
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    wchar_t w[160];
    swprintf(w, 160, L"%hs", buf);
    g_toast.Show(w);
}
static SwapchainInfo  g_toastSwapchain;
static bool           g_hasToastSwapchain = false;
static HudRenderer    g_toastHud = {};
static bool           g_toastReady = false;
static VkBuffer       g_toastStaging = VK_NULL_HANDLE;
static VkDeviceMemory g_toastStagingMem = VK_NULL_HANDLE;
static void*          g_toastStagingMapped = nullptr;
static VkCommandPool  g_toastCmdPool = VK_NULL_HANDLE;
static std::vector<XrSwapchainImageVulkanKHR> g_toastSwapImages;


// Fallback vHeight when no scene is loaded or auto-fit hits a degenerate
// extent. Matches macOS demo's kDefaultVirtualDisplayHeightM (1.5m).
static constexpr float kFallbackVirtualDisplayHeightM = 1.5f;
// Load-time framing is the page's rule (common/model_fit.h), which composes
// the shared width-aware rule from displayxr-common (dxr::AutoFitVHeight,
// default dxr::kAutoFitDefaultFill = 80%): the model spans at most 80% of the
// viewport in BOTH axes, with the SWEPT horizontal extent hypot(W, D) as the
// width so a deep asset still fits once the turntable turns it, plus a depth
// backstop. There is no separate vertical comfort multiplier — the fill
// fraction IS the headroom. Keeping this identical to the inline3d SDK's
// SceneViewer.fitTo is what makes an UNDOCKED model the same apparent size as
// the page tile it was lifted out of; see common/model_fit.h.

// Cached auto-fit pose for the currently loaded scene. Reused by Reset
// so 'Space' returns to the framed pose rather than world origin.
static float g_fitCenter[3] = {0.0f, 0.0f, 0.0f};
static float g_fitVHeight   = kFallbackVirtualDisplayHeightM;
static float g_fitYaw       = 0.0f;
// Pitch and zoom join yaw as part of the framed pose so `--pose` survives a
// Space-reset the same way the framed yaw always has. No launch pose leaves
// them at the historical 0 / 1.
static float g_fitPitch     = 0.0f;
static float g_fitZoom      = 1.0f;
static std::atomic<bool> g_fitValid{false};

// Refit state (displayxr-common common/auto_fit_canvas.h). vHeight is a
// function of (content, viewport): the CONTENT half is cached here so a
// viewport change re-derives the base without re-measuring the model.
static std::atomic<float> g_fitExtentW{0.0f};  //!< SWEPT horizontal extent hypot(W, D)
static std::atomic<float> g_fitExtentH{0.0f};
// Also reconstructs the full-model world-space AABB (center ± extent/2) for the
// v2 content-bounds ROI (#116 XR_DXR_depth_budget v2) without re-measuring.
static std::atomic<float> g_fitExtentD{0.0f};  //!< depth, for the depth backstop
// The portrait rule's content half (common/model_fit.h): the opening-pose
// width (fit extent x) and the width the turn needs (0 = unknown).
static std::atomic<float> g_fitRestW{0.0f};
static std::atomic<float> g_fitTurnW{0.0f};
static std::atomic<float> g_fitAspect{0.0f};   //!< viewport the current base was derived for
static dxr::AutoFitCanvas g_autoFitCanvas;     //!< runtime-resolved canvas, published post-locate
static dxr::FitTransition g_fitTransition;     //!< render-thread only

// Dynamic-recenter pins. Default X Y Z = the modelviewer's historical hard-pin
// of all three axes onto the animated centroid; DXR_RECENTER_PIN overrides.
static dxr::RecenterControl g_recenter;

// XR_DXR_mcp_tools (#47): late (un)registration of the animation tools —
// list/play/stop_animation exist only while a model with clips is loaded.
// Called from ApplyAutoFitForLoadedScene_locked (the single choke point every
// model load funnels through). Defined with the rest of the MCP block below.
static void UpdateMcpAnimationTools();

// Viewport the auto-fit rule frames against. The demo's display zone is the
// full window (dxr::FullWindowZone), so the viewport is that window's canvas;
// only its aspect matters to dxr::AutoFitVHeight, so metres and pixels mix.
//
// Our own client rect is NOT that canvas under the shell. A shell-launched app
// is composed into a 3D window tile the shell owns; this window is hidden
// (SW_HIDE), is never what the user sees, and the runtime only resizes it to
// the tile later — deferred and async, once the client is placed. The bundled
// model auto-loads during init, long before that, so the rect read here was
// always the creation size. This comment used to acknowledge the ordering ("a
// load can run before the first WM_SIZE") and answer it with the WM_SIZE
// statics, which are the same wrong window.
//
// So: prefer the canvas the runtime RESOLVED (XR_DXR_view_rig's raw channel —
// the shell tile under a workspace, this window's client rect standalone), and
// keep the client rect only as the bootstrap for the fit that runs before the
// first locate. RefitForViewport re-derives once the real canvas arrives.
// (0,0) is still a legal result: AutoFitVHeight degrades to height-only.
//
// Returns true when the dims came from the runtime canvas (metres) rather than
// the client-rect bootstrap (pixels) — the two are not comparable numbers, only
// their aspects are, so anything logging them must say which it got.
//
// The whole of it, whether the viewer chrome shows or not (common/model_safe_area.h).
// Only under DXR_MODELVIEWER_FIT_SAFE_AREA=1 does the fit frame against the rect the
// chrome leaves, under the top bar and left of the right rail (landscape) / above the
// bottom dock (portrait), and the render path centres the model in it. The chrome is laid out in client pixels at the window's
// DPI scale; its fractions apply to the runtime canvas (the same window). None in
// see-through (no chrome) or for an undock launch (`--rect`: the page tile framed
// against its full rect, and the copy must match it). Every caller of this function
// publishes the rect it used here (g_viewSafe), for the scale and the offset.
static std::mutex g_safeMutex;
static modelviewer::SafeArea g_viewSafe;       //!< the safe rect the last fit / refit framed against
static modelviewer::SafeAreaGlide g_safeGlide; //!< render thread: the offset's eased centre

static modelviewer::SafeArea ViewSafeArea() {
    std::lock_guard<std::mutex> lock(g_safeMutex);
    return g_viewSafe;
}

static bool GetAutoFitViewportPx(float& outW, float& outH) {
    if (g_xr != nullptr && IsHeadsetSession(g_xr)) {
        // The panel in the room, not the desktop window: a fixed 16:9, and no chrome
        // to keep clear of.
        outW = 1600.0f;
        outH = 900.0f;
        std::lock_guard<std::mutex> lock(g_safeMutex);
        g_viewSafe = modelviewer::SafeArea{};
        return false;
    }
    float fallbackW = (float)g_windowWidth;
    float fallbackH = (float)g_windowHeight;
    RECT client = {};
    if (g_appHwnd && GetClientRect(g_appHwnd, &client) &&
        client.right > client.left && client.bottom > client.top) {
        fallbackW = (float)(client.right - client.left);
        fallbackH = (float)(client.bottom - client.top);
    }
    const bool fromCanvas = g_autoFitCanvas.Viewport(fallbackW, fallbackH, outW, outH);
    float frac[4];
    const float dpiScale = g_appHwnd ? (float)GetDpiForWindow(g_appHwnd) / 96.0f : 1.0f;
    mvbrowser::chrome_content_area(fallbackW, fallbackH, dpiScale > 0.0f ? dpiScale : 1.0f, nullptr, false,
                                   !g_launch.hasRect && !g_transparentBg.load(), frac);
    const modelviewer::SafeArea safe = modelviewer::SafeAreaFrom(frac);
    modelviewer::SafeViewport(safe, outW, outH);
    {
        std::lock_guard<std::mutex> lock(g_safeMutex);
        g_viewSafe = safe;
    }
    return fromCanvas;
}

// ---------------------------------------------------------------------------
// `--pose` -> the framed orbit.  MAPPING, AND HOW IT WAS ESTABLISHED.
//
// The sender's convention is the inline3d web SDK's `setPose({yaw, pitch,
// zoom})`, which rotates the SUBJECT under a fixed camera sitting on +Z:
//
//     pivot.rotation.set(pitch_rad, yaw_rad, 0, 'XYZ')   // R = Rx * Ry
//
// so +yaw swings the subject's front (+Z) toward +X, i.e. the front panel
// turns to the LEFT of frame, and +pitch tips its top toward the camera, i.e.
// you look at it slightly from ABOVE.
//
// This viewer does the opposite thing to reach the same picture: it rotates
// the DISPLAY RIG around a fixed subject (`InputState::yaw` / `::pitch`, the
// same pair the MCP `set_orbit` tool drives as `azimuth_deg` / `elevation_deg`
// and the same pair a left-drag moves). Orbiting the viewpoint by +a and
// spinning the subject by +a are mirror images, so the two conventions differ
// by a sign that is NOT worth deriving from DirectXMath's Euler order and the
// renderer's raster-stage Y flip on paper. It was MEASURED instead: the CDN
// backpack (DXR-501, the product whose tile sends `pose=-40,10`) was launched
// at -40,10 / +40,10 / 0,0 and the atlas captures compared against the
// product's own thumbnail, which is the page's rendering of that exact pose.
// The thumbnail shows the front panel (Trakke label) turned to the LEFT with
// the pack's side to the right, seen slightly from above. The measured answer
// is that BOTH axes invert -- rig yaw = -page yaw, rig pitch = -page pitch:
// `--pose=-40,10` reproduces the thumbnail's silhouette, `--pose=40,10` gives
// its mirror (front panel to the right), and `--pose=0,0` is bit-for-bit the
// face-on framing this viewer produced before the flag existed. See the PR.
//
// Zoom needs no sign: the page multiplies the fit SCALE, and the rig divides
// the fit vHeight by `scaleFactor` (rigVH = vHeight / scaleFactor), so both
// make the subject bigger as the number grows.
static constexpr float kPoseYawSign = -1.0f;
static constexpr float kPosePitchSign = -1.0f;

//! Fold a `--pose` launch hint into the just-computed framed pose. Writes only
//! the g_fit* framed-pose statics, which ApplyAutoFitForLoadedScene_locked owns
//! under g_sceneMutex; the copy into InputState happens at that function's tail
//! under g_inputMutex.
//!
//! AUTO-ORBIT IS NOT TOUCHED. Undock mode (transparent + standalone session)
//! already holds the turntable off via AutoOrbitSuppressed(), and the pose is
//! staged as the FRAMED pose rather than as a user input, so nothing here
//! resets the idle clock or flips animateEnabled. The undocked view therefore
//! holds the opening pose until the user drags -- which is deliberately unlike
//! the page, where `addModel` passes a non-zero `idleSpin` and the product
//! starts turning a few seconds after it appears.
static void ApplyLaunchPose_locked() {
    if (!g_hasLaunchPose.load(std::memory_order_relaxed)) {
        return;
    }
    const float yawDeg = g_launchPoseYawDeg.load(std::memory_order_relaxed);
    const float pitchDeg = g_launchPosePitchDeg.load(std::memory_order_relaxed);
    const float zoom = g_launchPoseZoom.load(std::memory_order_relaxed);
    // The rig's own pitch clamp (input_handler.cpp: +/-1.4 rad ~ +/-80 deg) is
    // the authority on what the camera may reach; common already rejected
    // anything outside +/-90.
    float pitchRad = kPosePitchSign * pitchDeg * 0.0174532925f;
    if (pitchRad > 1.4f) pitchRad = 1.4f;
    if (pitchRad < -1.4f) pitchRad = -1.4f;
    g_fitYaw = kPoseYawSign * yawDeg * 0.0174532925f;
    g_fitPitch = pitchRad;
    g_fitZoom = (zoom > 0.0f) ? zoom : 1.0f;
    LOG_INFO("Launch pose applied: page yaw=%.1fdeg pitch=%.1fdeg zoom=%.2f -> "
             "rig yaw=%.1fdeg pitch=%.1fdeg scaleFactor=%.2f",
             yawDeg, pitchDeg, zoom,
             g_fitYaw * 57.2957795f, g_fitPitch * 57.2957795f, g_fitZoom);
}

//! Stage the `--pose` / `--margin` launch hints so the NEXT fit picks them up.
//! Shared by the startup path and the WM_COPYDATA re-launch path, so a URL
//! opened into a running window frames identically to the same URL opening a
//! new one. Absent hints leave the current values alone.
static void ApplyLaunchPoseAndMargin(const dxr::LaunchArgs& a, const char* where) {
    if (a.hasPose) {
        g_launchPoseYawDeg.store(a.poseYawDeg, std::memory_order_relaxed);
        g_launchPosePitchDeg.store(a.posePitchDeg, std::memory_order_relaxed);
        g_launchPoseZoom.store(a.poseZoom, std::memory_order_relaxed);
        g_hasLaunchPose.store(true, std::memory_order_relaxed);
        LOG_INFO("%s: opening pose yaw=%.1fdeg pitch=%.1fdeg zoom=%.2f (page convention)",
                 where, a.poseYawDeg, a.posePitchDeg, a.poseZoom);
    }
    if (a.hasMargin) {
        g_fitFill.store(a.margin, std::memory_order_relaxed);
        g_marginPinned.store(true, std::memory_order_relaxed);
        LOG_INFO("%s: fit margin %.0f%% of the window (default %.0f%%)",
                 where, a.margin * 100.0f, dxr::kAutoFitDefaultFill * 100.0f);
    }
}

// Compute robust scene bounds (5th–95th percentile per axis) and stage
// new display-rig pose + vHeight on g_inputState. Display orientation is
// kept identity (forward = world −Z): splats have no canonical front, and
// any heuristic (PCA, etc.) can pick the wrong side; the user can rotate
// with mouse drag from a predictable starting pose.
// Caller must hold g_sceneMutex (we read pickData_ from the renderer).
// Robust-centring offset (robust centre - AABB centre, #192), zero under box. The
// per-frame skeleton anchor of a skinned model is the AABB-centre analogue, so the
// anchor binding in the render loop adds this to keep the robust screen plane
// while the model animates.
static float g_robustDelta[3] = {0.0f, 0.0f, 0.0f};
// Screen-plane slide (#192, model units, pivot.z - p75; 0 under box): the
// turntable turns about g_fitCenter (the pivot) and this puts the p75 depth on
// the glass (common/model_orbit.h). Written at load, read by the render thread.
static std::atomic<float> g_screenPlaneShift{0.0f};
// The screen plane follows the TURN (the default; common/model_orbit.h): a third of the depth in
// front of the glass at every orientation. DXR_MODELVIEWER_SHIFT_ANGLE=<share> sets the share,
// =off restores the slide fixed at load, which box framing always has. Set at load, read by the
// render thread, hence the mutex.
static std::mutex g_screenPlaneMutex;
static modelviewer::ScreenPlane g_screenPlane;
static float ScreenPlaneShiftNow(const XrQuaternionf& q) {
    std::lock_guard<std::mutex> lock(g_screenPlaneMutex);
    return g_screenPlane.shiftFor(q);
}

static void ApplyAutoFitForLoadedScene_locked() {
    // Gate the right-justified animation button on whether this model has clips.
    g_hasAnimations.store(g_modelRenderer.hasAnimations());
    // Two or more clips: Auto (common/model_clip_sequencer.h), off for a capture run.
    g_autoAnimation.modelLoaded(g_modelRenderer, DeterministicCaptureRequested());
    if (g_autoAnimation.on()) LOG_INFO("Auto animation: on at load");
    float center[3], extent[3];
    // Full model AABB: the box centre/extent (FULL sizes, not half-extents) that
    // the centring rule below starts from.
    bool ok = g_modelRenderer.getRobustSceneBounds(0.05f, 0.95f, center, extent);
    // Robust centring (#192, the default; common/model_fit.h): pivot x at the
    // area-weighted surface median, the screen plane at the 75th-percentile depth
    // (~25% of the surface in front of the glass), fit extents trimmed to the
    // 1st-99th percentile but never so far that the full box (from the new centre)
    // exceeds 90% of the viewport. Mirrors the web SDK's addModel
    // (displayxr-web#327). DXR_MODELVIEWER_CENTER=box restores the AABB rule.
    g_robustDelta[0] = g_robustDelta[1] = g_robustDelta[2] = 0.0f;
    g_screenPlaneShift.store(0.0f, std::memory_order_relaxed);
    bool robustCentring = false;
    float lookBoxC[3] = {0.0f, 0.0f, 0.0f}, lookBoxE[3] = {0.0f, 0.0f, 0.0f};  // the full box, for the look-around room
    if (ok) {
        const float boxCenter[3] = {center[0], center[1], center[2]};
        const float boxExtent[3] = {extent[0], extent[1], extent[2]};
        for (int i = 0; i < 3; ++i) lookBoxC[i] = boxCenter[i], lookBoxE[i] = boxExtent[i];
        float shift = 0.0f;
        const char* how = modelviewer::ApplyCentering(
            g_modelRenderer, modelviewer::CenteringFromString(std::getenv("DXR_MODELVIEWER_CENTER")),
            g_fitFill.load(std::memory_order_relaxed), center, extent, g_robustDelta, &shift);
        robustCentring = how[0] == 'r';
        // EXPERIMENTAL, opt-in (default off): DXR_MODELVIEWER_SHIFT_RADIAL=<k> replaces the rest-pose p75
        // slide with a ROTATION-INVARIANT one: k x the subject's horizontal radius about the
        // pivot's vertical axis (half the swept diagonal of the fit extent). The glass then sits
        // k radii in front of the pivot whatever the yaw the model was authored or opened at.
        const char* howShift = "rest-pose p75";
        if (const char* rk = std::getenv("DXR_MODELVIEWER_SHIFT_RADIAL")) {
            const float k = (float)std::atof(rk);
            if (k >= 0.0f) {
                const float radius = 0.5f * std::sqrt(extent[0] * extent[0] + extent[2] * extent[2]);
                // Same sign convention as ApplyCentering: shift = pivot.z - screenPlaneZ (negative = pushed back).
                shift = -k * radius;
                howShift = "radial (experimental)";
                LOG_INFO("Screen-plane shift: radial (experimental) k=%.2f radius=%.3f -> shift=%.3f", k, radius, shift);
            }
        }
        (void)howShift;
        // Default on under robust centring; box framing keeps its plain box-centre plane.
        {
            std::lock_guard<std::mutex> lock(g_screenPlaneMutex);
            if (robustCentring && !std::getenv("DXR_MODELVIEWER_SHIFT_RADIAL")) {
                const float front = modelviewer::DepthFrontFromString(std::getenv("DXR_MODELVIEWER_SHIFT_ANGLE"));
                g_screenPlane.set(g_modelRenderer.getDepthPoints(), center, front, shift);
                if (g_screenPlane.followsTurn()) {
                    const float facingZ[3] = {0.0f, 0.0f, 1.0f}, facingX[3] = {1.0f, 0.0f, 0.0f};
                    LOG_INFO("Screen-plane shift: follows the turn, %.3f of the depth in front of the glass -> "
                             "glass %.3f in front of the pivot facing +z, %.3f facing +x",
                             front, -g_screenPlane.shiftForAxis(facingZ), -g_screenPlane.shiftForAxis(facingX));
                } else {
                    LOG_INFO("Screen-plane shift: rest-pose slide (DXR_MODELVIEWER_SHIFT_ANGLE=off)");
                }
            } else {
                g_screenPlane.setFixed(shift);
            }
        }
        g_screenPlaneShift.store(shift, std::memory_order_relaxed);
        LOG_INFO("Centering: %s - box centre=(%.3f, %.3f, %.3f) extent=(%.3f, %.3f, %.3f) -> "
                 "pivot=(%.3f, %.3f, %.3f) screen-plane z=%.3f fit extent=(%.3f, %.3f, %.3f)",
                 how, boxCenter[0], boxCenter[1], boxCenter[2], boxExtent[0], boxExtent[1], boxExtent[2],
                 center[0], center[1], center[2], center[2] - shift, extent[0], extent[1], extent[2]);
    }
    if (ok) {
        g_fitCenter[0] = center[0];
        g_fitCenter[1] = center[1];
        g_fitCenter[2] = center[2];
        float viewportW = 0.0f, viewportH = 0.0f;
        const bool fromCanvas = GetAutoFitViewportPx(viewportW, viewportH);
        const float fill = g_fitFill.load(std::memory_order_relaxed);
        // The portrait rule (common/model_fit.h) needs the turn radii about the
        // pivot (none under box centring -> the web rule's width), and is off
        // for an undock launch: the page tile framed with the web rule.
        float r99 = 0.0f, rMax = 0.0f;
        if (!(robustCentring && g_modelRenderer.getTurnRadii(&r99, &rMax))) r99 = rMax = 0.0f;
        const modelviewer::FitContent content = modelviewer::MakeFitContent(extent, r99, rMax);
        const bool portraitRule = !g_undockRect.load(std::memory_order_relaxed);
        const float sweptW = content.sweptW;
        float vh = modelviewer::FitVHeightContent(content, viewportW, viewportH, fill, portraitRule);
        // Degenerate scene (all splats in a thin slice) — fall back to a
        // sensible vHeight rather than failing the fit. Mirrors macOS:1399.
        if (!(vh > 1e-3f)) vh = kFallbackVirtualDisplayHeightM;
        vh *= modelviewer::SafeVHeightScale(ViewSafeArea());  // the safe rect's vH -> the window's
        // Room for the look-around (common/model_safe_area.h): the full box, seen from the
        // display's NOMINAL viewer (+-8.5 deg), inside the safe rect; at most a 15% shrink.
        // Skipped in see-through, for an undock launch, under --vh and without display info.
        g_lookScale = 1.0f;
        if (g_xr != nullptr && g_xr->displayPixelHeight > 0 && !g_transparentBg.load() &&
            !g_undockRect.load(std::memory_order_relaxed) && !(g_vhOverride.load(std::memory_order_relaxed) > 0.0f) &&
            g_windowWidth > 0 && g_windowHeight > 0 &&
            modelviewer::LookRoomEnabled(std::getenv("DXR_MODELVIEWER_LOOK_ROOM"))) {
            const XrQuaternionf rest = {0.0f, 0.0f, 0.0f, 1.0f};
            const float nominal[3] = {g_xr->nominalViewerX, g_xr->nominalViewerY, g_xr->nominalViewerZ};
            g_lookScale = modelviewer::NominalLookAroundScaleForFit(
                lookBoxC, lookBoxE, center, ScreenPlaneShiftNow(rest), vh,
                (float)g_windowWidth / (float)g_windowHeight, (float)g_windowHeight, (float)g_xr->displayPixelHeight,
                g_xr->displayHeightM, nominal, ViewSafeArea());
            LOG_INFO("Auto-fit look-around: scale %.3f (vHeight %.3f -> %.3f; nominal viewer %.3f, %.3f, %.3f m)",
                     g_lookScale, vh, vh / g_lookScale, nominal[0], nominal[1], nominal[2]);
            vh /= g_lookScale;
        }
        // --vh wins over the fit. The caller is asserting the scale the asset
        // was authored at (a CAD part undocked at 1:1); auto-fit's job is to
        // guess one when nobody said, not to overrule someone who did.
        const float vhPin = g_vhOverride.load(std::memory_order_relaxed);
        if (vhPin > 0.0f) {
            LOG_INFO("Auto-fit: vHeight pinned to %.3f m by --vh (fit would have used %.3f)",
                     vhPin, vh);
            vh = vhPin;
        }
        g_fitVHeight = vh;
        // Cache the CONTENT half of the fit (extents are model properties) and
        // the viewport this base was derived for, so RefitForViewport can
        // re-derive on an aspect change without re-measuring the model. A load
        // lands the base immediately — the framing IS the load's result.
        g_fitExtentW.store(sweptW, std::memory_order_relaxed);
        g_fitExtentH.store(extent[1], std::memory_order_relaxed);
        g_fitExtentD.store(extent[2], std::memory_order_relaxed);
        g_fitRestW.store(content.restW, std::memory_order_relaxed);
        g_fitTurnW.store(content.turnW, std::memory_order_relaxed);
        g_fitAspect.store((viewportH > 0.0f) ? (viewportW / viewportH) : 0.0f,
                          std::memory_order_relaxed);
        g_fitTransition.start(vh, vh, 0.0f);
        // Anchor at yaw=0 and trust the loader's RUB convention (PLY loader
        // converts RDF+X-mirror → RUB at load time; SPZ is RUB-native and
        // SuperSplat-authored scenes already face −Z at yaw=0). Matches
        // macOS:1407 — the user can drag with LMB if a particular asset's
        // authored orientation is off.
        g_fitYaw = 0.0f;
        g_fitPitch = 0.0f;
        g_fitZoom = 1.0f;
        ApplyLaunchPose_locked();
        // Which axis bound the fit: width wins when the model is wider than
        // the viewport aspect can hold at the height-only vHeight. With no
        // usable viewport the rule degrades to height-only.
        const bool haveViewport = (viewportW > 0.0f && viewportH > 0.0f);
        const float aspect = haveViewport ? (viewportW / viewportH) : 0.0f;
        const char* boundBy = !haveViewport
                            ? "height (no viewport)"
                            : modelviewer::FitBoundByContent(content, aspect, fill, portraitRule);
        LOG_INFO("Auto-fit: center=(%.3f, %.3f, %.3f) extent W=%.3f H=%.3f D=%.3f swept-W=%.3f turn-W=%.3f "
                 "viewport=%.3fx%.3f (%s) (aspect %.3f) bound-by=%s fill=%.0f%%%s vHeight=%.3f "
                 "yaw=%.0fdeg pitch=%.0fdeg zoom=%.2f",
                 center[0], center[1], center[2],
                 extent[0], extent[1], extent[2], sweptW, content.turnW,
                 viewportW, viewportH,
                 fromCanvas ? "runtime canvas, m" : "client rect, px", aspect, boundBy,
                 fill * 100.0f, g_marginPinned.load(std::memory_order_relaxed) ? " (--margin)" : "",
                 vh, g_fitYaw * 57.2957795f, g_fitPitch * 57.2957795f, g_fitZoom);
    }
    g_fitValid.store(ok);

    std::lock_guard<std::mutex> lock(g_inputMutex);
    // Auto-rotate for the new model (common/model_auto_rotate.h). The reset this
    // load requests below re-asserts the same choice.
    {
        const bool animated = g_modelRenderer.hasAnimations();
        const bool on = modelviewer::AutoRotateAtLoad(animated, DeterministicCaptureRequested());
        g_autoRotateChoice.store(on);
        g_inputState.animateEnabled = on;
        LOG_INFO("Auto-rotate: %s at load (%s model)", on ? "on" : "off", animated ? "animated" : "static");
    }
    g_inputState.cameraPosX = ok ? g_fitCenter[0] : 0.0f;
    g_inputState.cameraPosY = ok ? g_fitCenter[1] : 0.0f;
    g_inputState.cameraPosZ = ok ? g_fitCenter[2] : 0.0f;
    g_inputState.yaw = ok ? g_fitYaw : 0.0f;
    g_inputState.pitch = ok ? g_fitPitch : 0.0f;
    {
        const float vhPin = g_vhOverride.load(std::memory_order_relaxed);
        g_inputState.viewParams.virtualDisplayHeight =
            (vhPin > 0.0f) ? vhPin
                           : (ok ? g_fitVHeight : kFallbackVirtualDisplayHeightM);
        // Keep the Space-reset target on the pin too, so a reset does not
        // quietly drop back to the fallback on a degenerate-bounds model.
        if (vhPin > 0.0f) g_fitVHeight = vhPin;
    }
    g_inputState.viewParams.scaleFactor = ok ? g_fitZoom : 1.0f;

    // Per-format orientation correction is now done at load time (PLY loader
    // converts RDF+X-mirror → canonical RUB; SPZ loader uses RUB natively).
    // Renderer's ModelRenderer::updateUniforms negates the Y row of proj_mat to
    // match the +Y-up convention. No runtime view-stage flips needed.

    // Route the first post-load frame through the same reset path Space uses,
    // so app-start view params (perspectiveFactor, scaleFactor, etc.) match
    // the Space-reset state.
    g_inputState.resetViewRequested = true;
    // A new model frames at once: no coast carried over, no glide.
    g_orbitMotion.stop();
    g_orbitResetInstant = true;

    // Treat scene load as a fresh user interaction so the auto-orbit idle
    // timer restarts. Without this, an asset loaded after the 10s idle
    // threshold starts rotating immediately on first display.
    {
        using namespace std::chrono;
        g_inputState.lastInputTimeSec = (double)duration_cast<microseconds>(
            high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
        g_inputState.animationActive = false;
    }

    // Sync the agent-facing animation tools to the newly-loaded model: appear
    // when it has clips, disappear when it doesn't (#47). No-op until the base
    // tools are registered (MCP capability off / older runtime).
    UpdateMcpAnimationTools();
}

// Re-derive the base vHeight when the viewport's ASPECT changes, and animate
// the move. Render thread only.
//
// This is what makes the load-time fit correct under the shell. The model
// auto-loads during init, before the first xrLocateViews, so the only viewport
// available then is this window's own client rect — which under a workspace is
// the hidden creation-size window, not the tile the user sees. The first
// located frame publishes the real canvas, the aspect gate sees it differ from
// the bootstrap one, and the fit lands on the tile. The same path handles a
// live 3D-window resize, which mis-framed identically before.
//
// Only the BASE moves: the render path computes rigVH = virtualDisplayHeight /
// scaleFactor, so the user's zoom stays relative (2x of the old fit becomes 2x
// of the new one) and orbit/pivot are untouched. A viewport change is not a
// request to undo deliberate user state — recentring belongs on Space.
static void RefitForViewport(float dtSeconds) {
    if (!g_fitValid.load(std::memory_order_relaxed)) {
        return;
    }
    // --vh pinned the base: a viewport change must not re-derive it. (The
    // transition below still runs so an in-flight animation lands.)
    if (g_vhOverride.load(std::memory_order_relaxed) > 0.0f) {
        float pinned = 0.0f;
        if (g_fitTransition.update(dtSeconds, &pinned)) {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.viewParams.virtualDisplayHeight = pinned;
        }
        return;
    }
    const float extW = g_fitExtentW.load(std::memory_order_relaxed);  // swept
    const float extH = g_fitExtentH.load(std::memory_order_relaxed);
    const float extD = g_fitExtentD.load(std::memory_order_relaxed);
    if (!(extH > 0.0f)) {
        return;
    }

    float vpW = 0.0f, vpH = 0.0f;
    const bool fromCanvas = GetAutoFitViewportPx(vpW, vpH);
    const float aspect = (vpH > 0.0f) ? (vpW / vpH) : 0.0f;
    if (dxr::AutoFitAspectChanged(g_fitAspect.load(std::memory_order_relaxed), aspect)) {
        const float fill = g_fitFill.load(std::memory_order_relaxed);
        modelviewer::FitContent content;
        content.sweptW = extW;
        content.restW = g_fitRestW.load(std::memory_order_relaxed);
        content.turnW = g_fitTurnW.load(std::memory_order_relaxed);
        content.extentH = extH;
        content.extentD = extD;
        const bool portraitRule = !g_undockRect.load(std::memory_order_relaxed);
        const float vh = modelviewer::FitVHeightContent(content, vpW, vpH, fill, portraitRule);
        if (vh > 1e-3f) {
            // Retarget rather than restart: a resize that settles in two steps
            // must not snap back to where it started.
            // (The fit ran on the chrome's safe rect: scale its vH to the window's.)
            g_fitTransition.start(g_fitTransition.value(), vh * modelviewer::SafeVHeightScale(ViewSafeArea()) / g_lookScale);
            const float prev = g_fitVHeight;
            g_fitAspect.store(aspect, std::memory_order_relaxed);
            g_fitVHeight = vh * modelviewer::SafeVHeightScale(ViewSafeArea()) / g_lookScale;  // Space-reset target follows the live viewport
            LOG_INFO("Auto-fit refit: viewport=%.3fx%.3f (%s) aspect=%.3f bound-by=%s "
                     "base %.3f -> %.3f (zoom preserved)",
                     vpW, vpH, fromCanvas ? "runtime canvas, m" : "client rect, px", aspect,
                     modelviewer::FitBoundByContent(content, aspect, fill, portraitRule),
                     prev, vh);
        }
    }

    float animated = 0.0f;
    if (g_fitTransition.update(dtSeconds, &animated)) {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_inputState.viewParams.virtualDisplayHeight = animated;
    }
}

// ============================================================================
// XR_DXR_mcp_tools dispatch (#47) — ported from macos/main.mm
// ============================================================================
// The model viewer exposes its controls as agent tools on the per-process MCP
// server the runtime hosts. appId "modelviewer" matches the `id` field in
// windows/displayxr/model_viewer_handle_vk_win.displayxr.json (INV-10.1). Tool
// names, descriptions, and JSON input schemas are copied verbatim from the
// macOS build so agents behave identically across platforms. The whole path is
// inert when McpToolsResolved() is false (older runtime / MCP capability off).
//
// All handlers below run on the render thread (dispatched from the shared
// PollEvents), the same thread that owns g_modelRenderer and drives
// per-frame rendering — so model loads are safe here, exactly like the queued-
// load drain. g_inputState is shared with the window-message thread and so is
// guarded by g_inputMutex; g_loadedFileName / scene state by g_sceneMutex.

// appId declared + base tools registered. Set by RegisterModelViewerMcpTools.
static bool g_mcpToolsReady = false;
// list/play/stop_animation currently live (late-registered on model load).
static bool g_mcpAnimToolsRegistered = false;

// Minimal JSON helpers — hand-rolled on purpose (matching macos/main.mm): tool
// args are tiny one-level objects, so a JSON dependency isn't warranted.
static std::string McpJsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", (unsigned char)c);
                    out += b;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

// Extract "key":"value" (string) with backslash-escape handling incl. a basic
// \uXXXX → UTF-8 decode (no surrogate pairs — file paths don't need them).
// False when the key is absent or its value is not a string.
static bool McpJsonGetString(const char* json, const char* key, std::string& out) {
    std::string pat = "\"" + std::string(key) + "\"";
    const char* k = strstr(json, pat.c_str());
    if (!k) return false;
    const char* c = strchr(k + pat.size(), ':');
    if (!c) return false;
    c++;
    while (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r') c++;
    if (*c != '"') return false;
    c++;
    out.clear();
    while (*c && *c != '"') {
        if (*c == '\\' && c[1]) {
            c++;
            switch (*c) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    unsigned cp = 0;
                    int ndig = 0;
                    while (ndig < 4 && c[1]) {
                        char h = c[1];
                        unsigned v;
                        if (h >= '0' && h <= '9') v = (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') v = (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') v = (unsigned)(h - 'A' + 10);
                        else break;
                        cp = (cp << 4) | v;
                        c++;
                        ndig++;
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) {
                        out += (char)(0xC0 | (cp >> 6));
                        out += (char)(0x80 | (cp & 0x3F));
                    } else {
                        out += (char)(0xE0 | (cp >> 12));
                        out += (char)(0x80 | ((cp >> 6) & 0x3F));
                        out += (char)(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default: out += *c; break;  // \" \\ \/
            }
        } else {
            out += *c;
        }
        c++;
    }
    return *c == '"';
}

// Extract "key": <number>. False when absent or not numeric (strtod refuses a
// leading quote, so string values correctly fail).
static bool McpJsonGetNumber(const char* json, const char* key, double& out) {
    std::string pat = "\"" + std::string(key) + "\"";
    const char* k = strstr(json, pat.c_str());
    if (!k) return false;
    const char* c = strchr(k + pat.size(), ':');
    if (!c) return false;
    char* end = nullptr;
    double v = strtod(c + 1, &end);
    if (end == c + 1) return false;
    out = v;
    return true;
}

// Extract "key": true|false. False when the key is absent or its value is not
// a JSON boolean — so an omitted argument keeps whatever default the caller
// pre-loaded into `out` (set_transparent_background relies on that to toggle).
static bool McpJsonGetBool(const char* json, const char* key, bool& out) {
    std::string pat = "\"" + std::string(key) + "\"";
    const char* k = strstr(json, pat.c_str());
    if (!k) return false;
    const char* c = strchr(k + pat.size(), ':');
    if (!c) return false;
    c++;
    while (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r') c++;
    if (strncmp(c, "true", 4) == 0)  { out = true;  return true; }
    if (strncmp(c, "false", 5) == 0) { out = false; return true; }
    return false;
}

// Late (un)registration of the animation tools. They exist only while a model
// with clips is loaded, so each transition makes the runtime broadcast the MCP
// tool-list change to connected agents. Called from
// ApplyAutoFitForLoadedScene_locked (every load funnels through it) — always on
// the render thread once setup is complete.
static void UpdateMcpAnimationTools() {
    if (!g_mcpToolsReady || !g_pfnRegisterMcpTool || !g_pfnUnregisterMcpTool)
        return;
    const bool want = g_modelRenderer.hasAnimations();
    if (want == g_mcpAnimToolsRegistered) return;

    if (want) {
        XrMCPToolInfoDXR listTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
        listTool.name = "list_animations";
        listTool.description =
            "List the loaded model's animation clips: index, name and duration in "
            "seconds, plus the active clip index and whether playback is running. "
            "Only available while a model with animation clips is loaded.";
        listTool.inputSchemaJson = "{\"type\":\"object\"}";
        XrResult r1 = g_pfnRegisterMcpTool(g_xr->session, &listTool);

        XrMCPToolInfoDXR playTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
        playTool.name = "play_animation";
        playTool.description =
            "Loop an animation clip, selected by 'index' or 'name' (see "
            "list_animations), or set 'auto' to play the clips in random order "
            "(two or more clips; how such a model opens). Omit all to resume. "
            "A different clip starts from t=0. Returns the now-playing clip; "
            "verify visually with capture_frame.";
        playTool.inputSchemaJson =
            "{\"type\":\"object\",\"properties\":{"
            "\"index\":{\"type\":\"integer\",\"description\":\"Clip index from list_animations.\"},"
            "\"name\":{\"type\":\"string\",\"description\":\"Clip name from list_animations, or auto.\"},"
            "\"auto\":{\"type\":\"boolean\",\"description\":\"true: random clips, with the idle clip in between when there is one. false: loop the active clip.\"}}}";
        XrResult r2 = g_pfnRegisterMcpTool(g_xr->session, &playTool);

        XrMCPToolInfoDXR stopTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
        stopTool.name = "stop_animation";
        stopTool.description =
            "Pause animation playback, freezing the model at its current pose. "
            "Resume with play_animation.";
        stopTool.inputSchemaJson = "{\"type\":\"object\"}";
        XrResult r3 = g_pfnRegisterMcpTool(g_xr->session, &stopTool);

        g_mcpAnimToolsRegistered = XR_SUCCEEDED(r1) || XR_SUCCEEDED(r2) || XR_SUCCEEDED(r3);
        LOG_INFO("XR_DXR_mcp_tools: animation tools registered (%d clip(s)) [%d %d %d]",
                 g_modelRenderer.animationCount(), r1, r2, r3);
    } else {
        g_pfnUnregisterMcpTool(g_xr->session, "list_animations");
        g_pfnUnregisterMcpTool(g_xr->session, "play_animation");
        g_pfnUnregisterMcpTool(g_xr->session, "stop_animation");
        g_mcpAnimToolsRegistered = false;
        LOG_INFO("XR_DXR_mcp_tools: animation tools unregistered (model has no clips)");
    }
}

// Dispatch one agent tool call to the Windows app state. Runs on the render
// thread (from the shared PollEvents, common v2.1.0). Answers EVERY call —
// success=false + {"error":…} on bad args — because an unanswered call only
// fails to the agent after the runtime's ~5 s timeout. Installed by assigning
// it to XrSessionManager::mcpToolHandler; PollEvents fetches the args and
// submits this return value, so the handler is a pure (tool,args)→resultJson
// map. Matches XrSessionManager::McpToolHandler.
static std::string McpDispatchToolCall(const std::string& toolName,
                                       const std::string& argsJson, bool& ok) {
    const char* a = argsJson.c_str();  // JSON helpers below take a C string
    ok = true;
    std::string result;
    char buf[1024];

    if (toolName == "load_model") {
        std::string path;
        if (!McpJsonGetString(a, "path", path) || path.empty()) {
            ok = false;
            result = "{\"error\":\"missing required string argument 'path'\"}";
        } else if (!model_validate_file(path)) {
            ok = false;
            result = "{\"error\":\"not a readable supported model file: " +
                     McpJsonEscape(path) + "\"}";
        } else {
            std::lock_guard<std::mutex> lock(g_sceneMutex);
            if (!g_loads.LoadNow(g_modelRenderer, path)) {  // the agent waits for it
                ok = false;
                result = "{\"error\":\"failed to load (corrupt or unsupported): " +
                         McpJsonEscape(path) + "\"}";
            } else {
                g_loadedFileName = model_basename(path);
                LOG_INFO("Model loaded via MCP: %s (%s)", g_loadedFileName.c_str(),
                         model_filesize_str(path).c_str());
                // Re-frames the camera and registers/unregisters the agent
                // animation tools for the new model.
                ApplyAutoFitForLoadedScene_locked();
                NoteModelLoaded(path);
                snprintf(buf, sizeof(buf),
                         "{\"file\":\"%s\",\"primitives\":%u,\"animation_count\":%d}",
                         McpJsonEscape(g_loadedFileName).c_str(),
                         g_modelRenderer.primitiveCount(),
                         g_modelRenderer.animationCount());
                result = buf;
            }
        }
    } else if (toolName == "get_status") {
        std::string clip; int ci = -1, cn = 0; float ct = 0, cd = 0; bool playing = false;
        const bool hasClip = g_modelRenderer.getPlaybackInfo(clip, ci, cn, ct, cd, playing);
        // Snapshot the shared camera/scene state under their locks.
        float yaw, pitch, px, py, pz, zoom;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            yaw = g_inputState.yaw;
            pitch = g_inputState.pitch;
            OrbitEffectiveYawPitch(yaw, pitch, 0.0f, &yaw, &pitch);   // trackball folded in
            px = g_inputState.cameraPosX;
            py = g_inputState.cameraPosY;
            pz = g_inputState.cameraPosZ;
            zoom = g_inputState.viewParams.scaleFactor;
        }
        std::string file;
        {
            std::lock_guard<std::mutex> lock(g_sceneMutex);
            file = g_loadedFileName;
        }
        const float azDeg = fmodf(yaw * 57.29578f, 360.0f);
        const float elDeg = pitch * 57.29578f;
        std::string clipJson = hasClip ? "\"" + McpJsonEscape(clip) + "\"" : "null";
        snprintf(buf, sizeof(buf),
                 "{\"file\":\"%s\",\"loaded\":%s,\"primitives\":%u,"
                 "\"animation_count\":%d,\"active_animation\":%d,"
                 "\"active_animation_name\":%s,\"animation_playing\":%s,\"animation_auto\":%s,"
                 "\"camera\":{\"azimuth_deg\":%.1f,\"elevation_deg\":%.1f,"
                 "\"position\":[%.3f,%.3f,%.3f],\"zoom\":%.2f},"
                 "\"transparent_background\":%s,"
                 "\"rendering_mode\":%u,\"session_running\":%s}",
                 McpJsonEscape(file).c_str(),
                 g_modelRenderer.hasModel() ? "true" : "false",
                 g_modelRenderer.primitiveCount(),
                 g_modelRenderer.animationCount(),
                 hasClip ? ci : -1, clipJson.c_str(),
                 (hasClip && playing) ? "true" : "false",
                 g_autoAnimation.on() ? "true" : "false",
                 azDeg, elDeg, px, py, pz, zoom,
                 g_transparentBg.load() ? "true" : "false",
                 g_xr ? g_xr->currentModeIndex : 0u,
                 (g_xr && g_xr->sessionRunning) ? "true" : "false");
        result = buf;
    } else if (toolName == "set_orbit") {
        double az, el, zm;
        bool any = false;
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_orbitMotion.stop();  // an absolute pose from the agent ends any coast/glide
        // An absolute azimuth / elevation is a turntable pose: fold what the
        // trackball holds into yaw / pitch first (so the axis not given keeps
        // what is on screen), then drop the trackball.
        const bool hasAz = McpJsonGetNumber(a, "azimuth_deg", az);
        const bool hasEl = McpJsonGetNumber(a, "elevation_deg", el);
        if (hasAz || hasEl) {
            OrbitEffectiveYawPitch(g_inputState.yaw, g_inputState.pitch, 0.0f, &g_inputState.yaw,
                                   &g_inputState.pitch);
            OrbitTbClear();
        }
        if (hasAz) {
            g_inputState.yaw = (float)(az * 0.0174532925);
            any = true;
        }
        if (hasEl) {
            if (el > 85.0) el = 85.0;
            if (el < -85.0) el = -85.0;
            g_inputState.pitch = (float)(el * 0.0174532925);
            any = true;
        }
        if (McpJsonGetNumber(a, "zoom", zm)) {
            if (zm < 0.1) zm = 0.1;
            if (zm > 10.0) zm = 10.0;
            g_inputState.viewParams.scaleFactor = (float)zm;
            any = true;
        }
        if (!any) {
            ok = false;
            result = "{\"error\":\"provide at least one of azimuth_deg, elevation_deg, zoom\"}";
        } else {
            // Agent input is input: reset the auto-orbit idle timer (mirrors the
            // shared MarkUserInput, which is private to the input handler).
            using namespace std::chrono;
            g_inputState.lastInputTimeSec = (double)duration_cast<microseconds>(
                high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
            g_inputState.animationActive = false;
            snprintf(buf, sizeof(buf),
                     "{\"azimuth_deg\":%.1f,\"elevation_deg\":%.1f,\"zoom\":%.2f}",
                     g_inputState.yaw * 57.29578f, g_inputState.pitch * 57.29578f,
                     g_inputState.viewParams.scaleFactor);
            result = buf;
        }
    } else if (toolName == "frame_model") {
        if (!g_modelRenderer.hasModel()) {
            ok = false;
            result = "{\"error\":\"no model loaded — call load_model first\"}";
        } else {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.resetViewRequested = true;  // applied by the render loop next frame
            g_orbitResetInstant = true;  // an agent captures right after: frame at once
            result = "{\"framed\":true}";
        }
    } else if (toolName == "set_transparent_background") {
        // Same code path as Ctrl+T: raise the shared input handler's request
        // flag and let the render loop stay the single place that flips
        // g_transparentBg, logs, toasts, and posts kBorderlessMsg. Omitting
        // 'enabled' toggles; passing it makes the call idempotent — the flag is
        // raised only when the target differs from the live state.
        const bool current = g_transparentBg.load();
        bool want = !current;               // no 'enabled' → toggle, like Ctrl+T
        McpJsonGetBool(a, "enabled", want); // absent/non-boolean keeps the toggle target
        const bool changing = (want != current);
        if (changing) {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.transparentBgToggleRequested = true;
        }
        snprintf(buf, sizeof(buf), "{\"transparent_background\":%s,\"changed\":%s}",
                 want ? "true" : "false", changing ? "true" : "false");
        result = buf;
    } else if (toolName == "list_animations") {
        const int n = g_modelRenderer.animationCount();
        std::string clips = "[";
        for (int i = 0; i < n; i++) {
            std::string nm; float dur = 0;
            g_modelRenderer.getAnimationInfo(i, nm, dur);
            snprintf(buf, sizeof(buf), "%s{\"index\":%d,\"name\":\"%s\",\"duration_s\":%.2f}",
                     i ? "," : "", i, McpJsonEscape(nm).c_str(), dur);
            clips += buf;
        }
        clips += "]";
        snprintf(buf, sizeof(buf), ",\"active_index\":%d,\"playing\":%s,\"animation_auto\":%s}",
                 g_modelRenderer.activeAnimation(),
                 (g_modelRenderer.hasAnimations() && !g_modelRenderer.isPaused()) ? "true" : "false",
                 g_autoAnimation.on() ? "true" : "false");
        result = "{\"animations\":" + clips + buf;
    } else if (toolName == "play_animation") {
        const int n = g_modelRenderer.animationCount();
        int target = -1;
        double idx; std::string nm;
        bool wantAuto = false, clipGiven = false;
        const bool autoGiven = McpJsonGetBool(a, "auto", wantAuto);
        if (wantAuto) {
            // turned on below, once the model is known to have clips for it
        } else if (McpJsonGetNumber(a, "index", idx)) {
            target = (int)idx;
            clipGiven = true;
            if (target < 0 || target >= n) {
                ok = false;
                snprintf(buf, sizeof(buf), "{\"error\":\"index out of range (0..%d)\"}", n - 1);
                result = buf;
            }
        } else if (McpJsonGetString(a, "name", nm)) {
            for (int i = 0; i < n && target < 0; i++) {
                std::string c; float d;
                g_modelRenderer.getAnimationInfo(i, c, d);
                if (c == nm) target = i;
            }
            clipGiven = target >= 0;
            if (target < 0 && modelviewer::IsAutoClipName(nm)) {
                wantAuto = true;
            } else if (target < 0) {
                ok = false;
                result = "{\"error\":\"no clip named '" + McpJsonEscape(nm) +
                         "' — see list_animations\"}";
            }
        } else {
            target = g_modelRenderer.activeAnimation();  // resume, in Auto or not
            if (target < 0) target = 0;
            if (autoGiven) g_autoAnimation.turnOff();
        }
        if (ok) {
            if (n == 0) {
                ok = false;
                result = "{\"error\":\"the loaded model has no animation clips\"}";
            } else if (wantAuto && !g_autoAnimation.available()) {
                ok = false;
                result = "{\"error\":\"auto needs a model with two or more clips\"}";
            } else {
                g_modelRenderer.setPaused(false);
                if (wantAuto) {
                    g_autoAnimation.turnOn(g_modelRenderer);
                    target = g_modelRenderer.activeAnimation();
                } else if (target != g_modelRenderer.activeAnimation()) {
                    g_autoAnimation.select(g_modelRenderer, target);
                } else if (clipGiven) {
                    g_autoAnimation.turnOff();   // it is playing already: let it loop
                }
                std::string c; float d = 0;
                g_modelRenderer.getAnimationInfo(target, c, d);
                snprintf(buf, sizeof(buf),
                         "{\"playing\":\"%s\",\"index\":%d,\"duration_s\":%.2f,\"animation_auto\":%s}",
                         McpJsonEscape(c).c_str(), target, d, g_autoAnimation.on() ? "true" : "false");
                result = buf;
            }
        }
    } else if (toolName == "stop_animation") {
        g_modelRenderer.setPaused(true);
        std::string c; float d = 0;
        const int active = g_modelRenderer.activeAnimation();
        if (active >= 0) g_modelRenderer.getAnimationInfo(active, c, d);
        snprintf(buf, sizeof(buf), "{\"playing\":false,\"paused_clip\":%s%s%s}",
                 active >= 0 ? "\"" : "", active >= 0 ? McpJsonEscape(c).c_str() : "null",
                 active >= 0 ? "\"" : "");
        result = buf;
    } else {
        ok = false;
        result = "{\"error\":\"unhandled tool\"}";
    }

    return result;
}

// Declare the app identity + register the base agent tools (#47). Called once
// after xrCreateSession, on the main thread (before the render thread spawns).
// The animation tools are NOT registered here — they appear only once a model
// with clips loads (UpdateMcpAnimationTools). Failure is non-fatal by design:
// the MCP capability gate may simply be off; the viewer runs identically
// without an agent surface.
static void RegisterModelViewerMcpTools(XrSessionManager& xr) {
    if (!McpToolsResolved()) {
        LOG_INFO("XR_DXR_mcp_tools: not available — no agent surface");
        return;
    }
    XrMCPAppInfoDXR mcpAppInfo = {XR_TYPE_MCP_APP_INFO_DXR};
    strncpy(mcpAppInfo.appId, "modelviewer", sizeof(mcpAppInfo.appId) - 1);
    XrResult ar = g_pfnSetMcpAppInfo(xr.session, &mcpAppInfo);
    if (XR_FAILED(ar)) {
        LOG_INFO("XR_DXR_mcp_tools: appId not accepted (%d) — no agent surface", ar);
        return;
    }

    XrMCPToolInfoDXR loadTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
    loadTool.name = "load_model";
    loadTool.description =
        "Load a 3D model file into the viewer, replacing the current model. "
        "Supported formats: glTF (.glb/.gltf), STL, OBJ, FBX, USD "
        "(.usdz/.usd/.usda/.usdc). The path must be absolute and readable by "
        "the viewer process. On success the camera re-frames the model "
        "automatically, and the animation tools (list_animations / "
        "play_animation / stop_animation) appear or disappear depending on "
        "whether the new model has animation clips.";
    loadTool.inputSchemaJson =
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\","
        "\"description\":\"Absolute filesystem path of the model file to load.\"}},"
        "\"required\":[\"path\"]}";
    XrResult t1 = g_pfnRegisterMcpTool(xr.session, &loadTool);

    XrMCPToolInfoDXR statusTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
    statusTool.name = "get_status";
    statusTool.description =
        "Read the viewer's live state: loaded model file and primitive count, "
        "animation clip count + active clip + playing flag, camera orbit "
        "(azimuth/elevation in degrees, world position, zoom factor), the "
        "transparent-background flag, active rendering-mode index, and whether "
        "the XR session is running.";
    statusTool.inputSchemaJson = "{\"type\":\"object\"}";
    XrResult t2 = g_pfnRegisterMcpTool(xr.session, &statusTool);

    XrMCPToolInfoDXR orbitTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
    orbitTool.name = "set_orbit";
    orbitTool.description =
        "Orbit the camera around the model. azimuth_deg rotates around the "
        "vertical axis (0 = the model's authored front, increasing turns the "
        "model to the right), elevation_deg tilts the view up/down (clamped to "
        "±85), zoom scales the model on screen (>1 = larger, clamped 0.1–10, "
        "default 1). All fields are optional; omitted ones keep their current "
        "value. Also resets the idle auto-orbit timer, like any user input. "
        "Verify the result visually with capture_frame.";
    orbitTool.inputSchemaJson =
        "{\"type\":\"object\",\"properties\":{"
        "\"azimuth_deg\":{\"type\":\"number\",\"description\":\"Orbit angle around the vertical axis, degrees.\"},"
        "\"elevation_deg\":{\"type\":\"number\",\"description\":\"Tilt above (+) / below (−) the horizon, degrees, clamped to ±85.\"},"
        "\"zoom\":{\"type\":\"number\",\"description\":\"View scale factor, 0.1–10; 1 = the auto-fit framing.\"}}}";
    XrResult t3 = g_pfnRegisterMcpTool(xr.session, &orbitTool);

    XrMCPToolInfoDXR frameTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
    frameTool.name = "frame_model";
    frameTool.description =
        "Reset the camera to the loaded model's auto-fit framed pose (same as "
        "pressing Space): centers the model with comfortable headroom and "
        "restores zoom to 1. Requires a model to be loaded.";
    frameTool.inputSchemaJson = "{\"type\":\"object\"}";
    XrResult t4 = g_pfnRegisterMcpTool(xr.session, &frameTool);

    XrMCPToolInfoDXR transparencyTool = {XR_TYPE_MCP_TOOL_INFO_DXR};
    transparencyTool.name = "set_transparent_background";
    transparencyTool.description =
        "Turn the transparent background on or off — the agent equivalent of "
        "Ctrl+T: with it on, the model is composited over the desktop instead "
        "of the viewer's opaque background, and the window goes borderless. "
        "Omit 'enabled' to toggle the current state. The flip is applied by the "
        "render thread on the next frame, so the returned value is the "
        "REQUESTED state — read the settled one back with get_status.";
    transparencyTool.inputSchemaJson =
        "{\"type\":\"object\",\"properties\":{"
        "\"enabled\":{\"type\":\"boolean\",\"description\":\"Target state; omit to toggle.\"}}}";
    XrResult t5 = g_pfnRegisterMcpTool(xr.session, &transparencyTool);

    g_mcpToolsReady = true;
    // Install the app dispatcher on the shared PollEvents hook (common v2.1.0):
    // PollEvents fetches the call args, invokes this, and submits the result —
    // so the model viewer no longer forks PollEvents to route its tool calls.
    xr.mcpToolHandler = McpDispatchToolCall;
    LOG_INFO("XR_DXR_mcp_tools: appId=modelviewer load_model=%d get_status=%d "
             "set_orbit=%d frame_model=%d set_transparent_background=%d",
             t1, t2, t3, t4, t5);

    // Sync the animation tools with whatever model is already loaded (the
    // bundled sample may have loaded before this call, depending on ordering).
    UpdateMcpAnimationTools();
}

// Fullscreen state
static bool g_fullscreen = false;
static RECT g_savedWindowRect = {};
static DWORD g_savedWindowStyle = 0;

static void ToggleFullscreen(HWND hwnd) {
    // Same rule as kBorderlessMsg below: a style swap must never change whether
    // this window is on screen. Under the DisplayXR workspace the runtime hides
    // the HWND at xrCreateSession, so preserve the WS_VISIBLE / WS_MINIMIZE bits
    // and only touch the z-order while the window is actually on screen.
    const LONG cur = GetWindowLong(hwnd, GWL_STYLE);
    const LONG keep = cur & (WS_VISIBLE | WS_MINIMIZE);
    const bool onScreen = (cur & WS_VISIBLE) != 0 && (cur & WS_MINIMIZE) == 0;
    HWND zOrder = onScreen ? HWND_TOP : nullptr;
    UINT swpFlags = SWP_FRAMECHANGED | (onScreen ? 0u : SWP_NOZORDER);
    if (g_fullscreen) {
        SetWindowLong(hwnd, GWL_STYLE,
            (LONG)((g_savedWindowStyle & ~(DWORD)(WS_VISIBLE | WS_MINIMIZE)) | (DWORD)keep));
        SetWindowPos(hwnd, zOrder,
            g_savedWindowRect.left, g_savedWindowRect.top,
            g_savedWindowRect.right - g_savedWindowRect.left,
            g_savedWindowRect.bottom - g_savedWindowRect.top,
            swpFlags);
        g_fullscreen = false;
        LOG_INFO("Exited fullscreen mode");
    } else {
        g_savedWindowStyle = (DWORD)cur;
        GetWindowRect(hwnd, &g_savedWindowRect);

        HMONITOR hMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfo(hMonitor, &mi);

        SetWindowLong(hwnd, GWL_STYLE, (LONG)(WS_POPUP | (DWORD)keep));
        SetWindowPos(hwnd, zOrder,
            mi.rcMonitor.left, mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
            swpFlags);
        g_fullscreen = true;
        LOG_INFO("Entered fullscreen mode");
    }
}

// Atlas capture is runtime-owned via xrCaptureAtlasDXR (XR_DXR_atlas_capture).
// App-side helpers (filename numbering + flash overlay) live in
// common/atlas_capture* — see dxr_capture::MakeCaptureAtlasPrefix /
// TriggerCaptureFlash / PostFlashRequest.

// A bundled environment.hdr, when present next to the exe, becomes the IBL
// source at startup (issue #70). Absent, the viewer keeps the procedural
// analytic sky — purely additive, and the HUD names whichever is active so a
// reference capture is self-documenting.
// Deterministic-capture switch (issue #70 phase 3). Reference renders are only
// comparable if nothing moves between them, and this viewer's idle auto-orbit
// starts rotating the scene ~10 s after the last input — long enough that a
// scripted "launch, wait, capture" sequence lands at an unpredictable angle.
// Every regression measurement taken during phases 0-2 needed auto-orbit
// disabled by hand-editing the source, which is not a workflow anyone should
// inherit. DXR_MODELVIEWER_DETERMINISTIC=1 pins it off at startup.
//
// An environment variable rather than a CLI flag because the macOS build is an
// .app bundle with no argv to parse, and a capture harness has to be able to set
// this identically on every platform.
static bool DeterministicCaptureRequested() {
    const char* v = getenv("DXR_MODELVIEWER_DETERMINISTIC");
    return v && v[0] && v[0] != '0';
}

// Standalone (own window) vs. running as a client of the workspace shell's
// external multi-compositor — signalled by the current rendering mode not being
// requestable (the shell owns the mode). Same predicate the foreground-clip
// path uses; kept in one place so the two can't drift.
// The active OpenXR runtime is a VR headset's own: no XR_DXR_* extension at all.
// Everything on this path is behind this one test, so a DisplayXR session never
// takes it. The rig's display then stands in the room as a panel (headset_view.h).
static bool IsHeadsetSession(const XrSessionManager* xr) {
    return dxr::UseHeadsetViews(xr->hasDisplayInfoExt, g_hasViewRigExt);
}

static bool IsStandaloneSession(const XrSessionManager* xr) {
    return (xr->renderingModeCount == 0) ||
           (xr->currentModeIndex < xr->renderingModeCount &&
            xr->renderingModeIsRequestable[xr->currentModeIndex]);
}

// Idle auto-orbit gate. The turntable exists to show off a *static* asset
// sitting in its own opaque window; there is one state where it works against
// the content instead:
//   • Standalone transparent background (Ctrl+T) — the model is punched through
//     onto the user's desktop as a floating object, and a floating object that
//     spins by itself reads as a glitch, not as an idle screensaver. Under the
//     workspace shell there is no punch-through illusion to break (the app is a
//     framed tile in a composed scene), so a static asset keeps orbiting there.
// (A playing clip used to hold it here too. Since 2026-12-18 a model with clips
// opens with auto-rotate OFF instead (common/model_auto_rotate.h), so the user
// can turn it on for an animated model and it then turns.)
// This is a live gate, NOT a state change: 'M' still owns animateEnabled, and
// the turntable resumes (after a fresh 10 s idle countdown — the caller holds
// lastInputTimeSec at "now" while held) as soon as the condition clears.
static bool AutoOrbitSuppressed(const XrSessionManager* xr) {
    if (g_transparentBg.load() && IsStandaloneSession(xr)) return true;
    return false;
}

static void TryAutoLoadBundledEnvironment() {
    char exePath[MAX_PATH] = {0};
    if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH)) return;
    char* lastSlash = strrchr(exePath, '\\');
    if (!lastSlash) lastSlash = strrchr(exePath, '/');
    if (!lastSlash) return;
    *(lastSlash + 1) = '\0';
    const std::string path = std::string(exePath) + "environment.hdr";
    if (!PathFileExistsA(path.c_str())) {
        LOG_INFO("No bundled environment.hdr (using the procedural analytic sky)");
        return;
    }
    if (g_modelRenderer.setEnvironment(path.c_str())) {
        LOG_INFO("Environment: %s", g_modelRenderer.environmentName().c_str());
    }
}

// Load a scene at startup. With an explicit path (first CLI arg) load that;
// otherwise fall back to the bundled sample.glb next to the exe.
static void TryAutoLoadBundledScene(const std::string& overridePath = std::string()) {
    std::string path;
    if (!overridePath.empty()) {
        if (!model_validate_file(overridePath)) {
            LOG_WARN("CLI model '%s' invalid/missing — falling back to bundled sample",
                     overridePath.c_str());
        } else {
            path = overridePath;
        }
    }
    if (path.empty()) {
        char exePath[MAX_PATH] = {0};
        if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH)) return;
        // Strip basename
        char *lastSlash = strrchr(exePath, '\\');
        if (!lastSlash) lastSlash = strrchr(exePath, '/');
        if (!lastSlash) return;
        *(lastSlash + 1) = '\0';
        path = std::string(exePath) + "sample.glb";
        if (!PathFileExistsA(path.c_str())) {
            LOG_INFO("No bundled scene at %s (skipping auto-load)", path.c_str());
            return;
        }
        if (!model_validate_file(path)) return;
    }
    LOG_INFO("Auto-loading scene: %s", path.c_str());
    std::lock_guard<std::mutex> lock(g_sceneMutex);
    // In the background (the render thread swaps it in); a deterministic capture
    // run loads it here, at once, as before.
    auto landed = [path](bool ok) {  // under g_sceneMutex
        if (ok) {
            g_loadedFileName = model_basename(path);
            LOG_INFO("Loaded %s (%s)", g_loadedFileName.c_str(), model_filesize_str(path).c_str());
            ApplyAutoFitForLoadedScene_locked();
            NoteModelLoaded(path);
        } else {
            LOG_WARN("Auto-load failed for %s", path.c_str());
        }
    };
    if (DeterministicCaptureRequested()) landed(g_loads.LoadNow(g_modelRenderer, path));
    else g_loads.Load(g_modelRenderer, path, [landed](const modelviewer::ModelLoadOutcome& o) { landed(o.ok); });
}

// Hand a picked path off to the render thread for scene load. Validates the
// extension first; on failure pops a MessageBox and returns false. Used by
// both the Win32 GetOpenFileNameA path and the #228 spatial picker result
// drained in the main loop.
static bool QueueSceneLoad(HWND hwnd, const std::string& path, bool fromUrl = false) {
    if (!model_validate_file(path)) {
        MessageBoxA(hwnd, "Invalid model file. Supported formats: .glb, .gltf", "Load Error", MB_OK | MB_ICONERROR);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_pendingLoadPathMutex);
        g_pendingLoadPath = path;
        g_pendingLoadFromUrl = fromUrl;
    }
    g_loadRequested.store(true, std::memory_order_release);
    LOG_INFO("Queued model load: %s", path.c_str());
    return true;
}

// ============================================================================
// --src: fetch a remote asset into the per-user cache, then load it
// ============================================================================
// The launch contract lets a page hand the viewer a URL. The download is
// SYNCHRONOUS (WinHTTP) so it runs on a detached worker; the loaded result
// crosses back to the render thread through the SAME g_pendingLoadPath queue
// Ctrl+O, drag-drop and the spatial picker use — loading from the worker would
// put a second thread on the single VkQueue.

// Everything model_loader.cpp dispatches on. url_fetch.h resolves the cache
// file's extension against this list (URL path → Content-Type → magic bytes),
// so an extension NOT here is refused rather than saved under a guess.
static const std::vector<std::string>& SrcAllowedExtensions() {
    static const std::vector<std::string> kExts = {
        ".glb", ".gltf", ".stl", ".obj", ".fbx", ".usdz", ".usd", ".usda", ".usdc"};
    return kExts;
}

//! Percent-encode every byte that is not an unreserved URL character, so the
//! result can be embedded in a query value the parser will decode verbatim.
static std::string PercentEncodeComponent(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// Re-apply the launch policy to the FINAL URL after redirects. Re-running the
// real parser (rather than re-implementing "https or loopback") is the point:
// there is exactly one copy of the policy, and a redirect chain cannot walk a
// protocol launch out of it. A protocol launch is re-checked through the
// protocol form, which is what carries the stricter `fromProtocol` rules.
static bool SrcUrlAllowed(const std::string& finalUrl, bool fromProtocol) {
    if (fromProtocol) {
        const std::string probe =
            "displayxr-view://open?src=" + PercentEncodeComponent(finalUrl) + "&v=1";
        const dxr::LaunchArgs a = dxr::ParseLaunchArgs({probe});
        return a.ok() && a.srcKind == dxr::LaunchSrcKind::Url;
    }
    const dxr::LaunchArgs a = dxr::ParseLaunchArgs({std::string("--src=") + finalUrl});
    return a.ok() && a.srcKind == dxr::LaunchSrcKind::Url;
}

// ── Multi-file .gltf: fetch the buffers and images the JSON points at (#114) ─
//
// A `.gltf` is JSON that POINTS at its payload — `buffers[].uri` and
// `images[].uri` are paths relative to the .gltf itself — so downloading the
// one file the URL names loads nothing. Every sibling is fetched through the
// SAME FetchUrlToCache policy (final-URL re-check, byte cap, timeouts) with an
// extra same-origin requirement, and placed under a per-asset directory
// `<cache>\<sha1(url)>\` at the relative path the JSON spells, so the tree on
// disk mirrors the server's and tinygltf resolves it with no rewriting. The
// URI validator (model_common/gltf_siblings.*) is the security boundary: it
// refuses anything absolute, off-origin, or able to climb out of that
// directory. Nothing here runs for `.glb` — it is self-contained by
// definition.

//! What a .gltf may legally reference. NOT the SrcAllowedExtensions() list: a
//! buffer/image is payload, never another model.
static const std::vector<std::string>& GltfSiblingAllowedExtensions() {
    static const std::vector<std::string> kExts = {".bin",   ".png",  ".jpg", ".jpeg",
                                                   ".webp", ".ktx2", ".basis"};
    return kExts;
}

static bool ReadWholeFile(const std::wstring& path, std::string* out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart > (64ll << 20)) {
        CloseHandle(h);
        return false;  // a .gltf JSON document is never 64 MiB
    }
    std::string data((size_t)size.QuadPart, '\0');
    DWORD read = 0;
    const bool ok = data.empty() ||
                    (ReadFile(h, data.data(), (DWORD)data.size(), &read, nullptr) &&
                     read == data.size());
    CloseHandle(h);
    if (ok && out) *out = std::move(data);
    return ok;
}

static bool FileExistsW(const std::wstring& p) {
    const DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static uint64_t FileSizeW(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}

//! mkdir -p. Best effort, like url_fetch.cpp's own cache-dir creation.
static void EnsureDirectoriesW(const std::wstring& dir) {
    std::wstring p;
    for (size_t i = 0; i < dir.size(); ++i) {
        p.push_back(dir[i]);
        if ((dir[i] == L'\\' || i + 1 == dir.size()) && p.size() > 3)
            CreateDirectoryW(p.c_str(), nullptr);
    }
}

//! Last path segment of a URL, query/fragment stripped. Empty if it is not a
//! plain file name (the .gltf's own name is the only thing taken from the URL,
//! and it names a file INSIDE the per-asset directory — never the directory).
static std::string UrlFileName(const std::string& url) {
    std::string path = url.substr(0, url.find_first_of("?#"));
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return {};
    std::string name = path.substr(slash + 1);
    std::string decoded;
    if (!gltf_siblings::percent_decode(name, &decoded)) return {};
    std::string reason;
    // Reuse the sibling validator: a file name is a one-segment relative
    // reference, so every rule it enforces is exactly the rule wanted here.
    if (!gltf_siblings::uri_is_safe_relative(decoded, &reason)) return {};
    if (decoded.find('/') != std::string::npos) return {};
    return decoded;
}

/*!
 * Turn a downloaded `.gltf` into a complete asset directory and return the
 * path to load. On failure the reason is logged + toasted and false comes
 * back — a half-fetched asset is never handed to the loader.
 *
 * `gltfCachePath` is the primary download (`<cache>\<sha1>.gltf`); the asset
 * directory is that path minus its extension.
 */
static bool PrepareGltfAsset(const std::string& finalUrl, const std::wstring& gltfCachePath,
                             bool fromProtocol, uint64_t maxBytes, bool noCache,
                             uint64_t primaryBytes, std::wstring* loadPath) {
    const std::wstring assetDir = gltfCachePath.substr(0, gltfCachePath.size() - 5);  // ".gltf"
    std::string json;
    if (!ReadWholeFile(gltfCachePath, &json)) {
        LOG_ERROR("--src: could not read the downloaded .gltf back");
        ToastF("Download failed - could not read the .gltf");
        return false;
    }
    std::vector<gltf_siblings::SiblingRef> refs;
    std::string err;
    if (!gltf_siblings::collect_external_refs(json, finalUrl, &refs, &err)) {
        LOG_ERROR("--src: .gltf references cannot be fetched: %s", err.c_str());
        ToastF("Unsupported asset - %s", err.c_str());
        return false;
    }

    std::string fileName = UrlFileName(finalUrl);
    if (fileName.size() < 6 ||
        gltf_siblings::path_extension(fileName) != ".gltf")
        fileName = "model.gltf";  // URL ends in a redirect/query with no name
    const std::wstring gltfInDir = assetDir + L"\\" + dxr::WideFromUtf8(fileName);

    // Pre-flight: every reference must be a payload extension this viewer can
    // load, and none may collide with the .gltf itself.
    std::vector<std::wstring> targets;
    targets.reserve(refs.size());
    for (const gltf_siblings::SiblingRef& ref : refs) {
        const std::string ext = gltf_siblings::path_extension(ref.relativePath);
        const std::vector<std::string>& allowed = GltfSiblingAllowedExtensions();
        if (std::find(allowed.begin(), allowed.end(), ext) == allowed.end()) {
            LOG_ERROR("--src: .gltf references '%s' — extension '%s' is not fetchable",
                      ref.relativePath.c_str(), ext.c_str());
            ToastF("Unsupported asset - %s", ref.relativePath.c_str());
            return false;
        }
        std::wstring rel = dxr::WideFromUtf8(ref.relativePath);
        for (wchar_t& c : rel)
            if (c == L'/') c = L'\\';
        const std::wstring target = assetDir + L"\\" + rel;
        if (target == gltfInDir) {
            LOG_ERROR("--src: .gltf references its own file name ('%s')",
                      ref.relativePath.c_str());
            ToastF("Unsupported asset - self-referencing .gltf");
            return false;
        }
        targets.push_back(target);
    }

    // Cache hit = the directory already holds the .gltf AND every sibling. No
    // network at all, which is what makes the second undock instant.
    bool complete = !noCache && FileExistsW(gltfInDir);
    for (size_t i = 0; complete && i < targets.size(); ++i) complete = FileExistsW(targets[i]);
    if (complete) {
        LOG_INFO("--src: glTF asset dir complete (%zu sibling(s), cache hit): %s",
                 refs.size(), dxr::Utf8FromWide(assetDir).c_str());
        *loadPath = gltfInDir;
        return true;
    }

    EnsureDirectoriesW(assetDir);
    if (!CopyFileW(gltfCachePath.c_str(), gltfInDir.c_str(), FALSE)) {
        LOG_ERROR("--src: could not place the .gltf in its asset dir (error %lu)",
                  (unsigned long)GetLastError());
        ToastF("Download failed - cache write");
        return false;
    }

    uint64_t consumed = primaryBytes ? primaryBytes : FileSizeW(gltfCachePath);
    const size_t total = refs.size();
    LOG_INFO("--src: .gltf references %zu external file(s); fetching relative to %s",
             total, finalUrl.c_str());
    for (size_t i = 0; i < total; ++i) {
        const gltf_siblings::SiblingRef& ref = refs[i];
        const std::wstring& target = targets[i];
        if (!noCache && FileExistsW(target)) {
            consumed += FileSizeW(target);
            LOG_INFO("--src:   [%zu/%zu] %s (cache hit)", i + 1, total,
                     ref.relativePath.c_str());
            continue;
        }
        ToastF("Downloading %zu/%zu...", i + 1, total);
        if (consumed >= maxBytes) {
            LOG_ERROR("--src: asset larger than the download cap (%llu bytes)",
                      (unsigned long long)maxBytes);
            ToastF("Download failed - asset larger than the cap");
            return false;
        }
        dxr::UrlFetchOptions opt;
        opt.cacheDir = assetDir;
        opt.allowedExtensions = GltfSiblingAllowedExtensions();
        opt.maxBytes = maxBytes - consumed;  // the CAP IS THE SUM, not per file
        opt.noCache = noCache;
        // Same policy as the primary, plus: a sibling may not leave the
        // .gltf's origin, before OR after a redirect.
        const std::string origin = finalUrl;
        opt.urlAllowed = [fromProtocol, origin](const std::string& u) {
            return SrcUrlAllowed(u, fromProtocol) && gltf_siblings::same_origin(u, origin);
        };
        const dxr::UrlFetchResult sr = dxr::FetchUrlToCache(ref.url, opt);
        if (!sr.ok) {
            LOG_ERROR("--src: sibling %s failed: %s", ref.url.c_str(), sr.error.c_str());
            ToastF("Download failed - %s (%s)", ref.relativePath.c_str(), sr.error.c_str());
            return false;
        }
        // FetchUrlToCache names its output by the SHA-1 of the URL; move it to
        // the path the JSON references so the loader resolves it unmodified.
        const size_t sep = target.find_last_of(L'\\');
        if (sep != std::wstring::npos) EnsureDirectoriesW(target.substr(0, sep));
        if (sr.path != target &&
            !MoveFileExW(sr.path.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            LOG_ERROR("--src: could not place '%s' (error %lu)", ref.relativePath.c_str(),
                      (unsigned long)GetLastError());
            ToastF("Download failed - %s", ref.relativePath.c_str());
            return false;
        }
        consumed += sr.bytes ? sr.bytes : FileSizeW(target);
        LOG_INFO("--src:   [%zu/%zu] %s <- %s (%llu bytes, %s)", i + 1, total,
                 ref.relativePath.c_str(), ref.url.c_str(), (unsigned long long)sr.bytes,
                 sr.fromCache ? "cache hit" : "downloaded");
    }
    LOG_INFO("--src: glTF asset complete: %s (%zu sibling(s), %llu bytes total)",
             dxr::Utf8FromWide(gltfInDir).c_str(), total, (unsigned long long)consumed);
    *loadPath = gltfInDir;
    return true;
}

static void StartSrcFetch(HWND hwnd, const std::string& url, bool fromProtocol,
                          uint64_t maxBytes, bool noCache) {
    if (g_srcFetchInFlight.exchange(true)) {
        LOG_WARN("--src: a download is already in flight — ignoring %s", url.c_str());
        return;
    }
    std::thread([hwnd, url, fromProtocol, maxBytes, noCache]() {
        dxr::UrlFetchOptions opt;
        opt.cacheDir = dxr::DefaultCacheDir(L"ModelViewer");
        opt.allowedExtensions = SrcAllowedExtensions();
        opt.maxBytes = maxBytes;
        opt.noCache = noCache;
        opt.urlAllowed = [fromProtocol](const std::string& finalUrl) {
            return SrcUrlAllowed(finalUrl, fromProtocol);
        };
        // ~4 Hz. The toast chip re-rasterizes on every Show(), and this runs
        // inside the read loop — a per-chunk toast would cost more than the
        // download.
        auto lastToast = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        opt.progress = [&lastToast](uint64_t done, uint64_t total) {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastToast < std::chrono::milliseconds(250)) return;
            lastToast = now;
            if (total > 0) {
                ToastF("Downloading... %d%%", (int)((done * 100ull) / total));
            } else {
                ToastF("Downloading... %llu KB", (unsigned long long)(done / 1024));
            }
        };

        LOG_INFO("--src: fetching %s (max %llu bytes%s%s)", url.c_str(),
                 (unsigned long long)maxBytes, noCache ? ", no-cache" : "",
                 fromProtocol ? ", protocol policy" : "");
        const dxr::UrlFetchResult r = dxr::FetchUrlToCache(url, opt);
        if (!r.ok) {
            LOG_ERROR("--src: download failed: %s", r.error.c_str());
            ToastF("Download failed - %s", r.error.c_str());
            g_srcFetchInFlight.store(false);
            return;
        }
        std::wstring assetPath = r.path;
        LOG_INFO("--src: %s -> %s (%llu bytes, %s)", url.c_str(),
                 dxr::Utf8FromWide(r.path).c_str(), (unsigned long long)r.bytes,
                 r.fromCache ? "cache hit" : "downloaded");
        // A .gltf is not the asset, it is the manifest — fetch what it points
        // at (#114) and load the copy inside the completed asset directory.
        // `.glb` and every single-file format skip this entirely.
        if (gltf_siblings::path_extension(dxr::Utf8FromWide(r.path)) == ".gltf") {
            const std::string finalUrl = r.finalUrl.empty() ? url : r.finalUrl;
            if (!PrepareGltfAsset(finalUrl, r.path, fromProtocol, maxBytes, noCache, r.bytes,
                                  &assetPath)) {
                g_srcFetchInFlight.store(false);
                return;
            }
        }
        const std::string path = dxr::NarrowPathForFopen(dxr::Utf8FromWide(assetPath));
        if (!model_validate_file(path)) {
            // Toast, never MessageBox: a modal dialog from a worker thread
            // under a topmost shaped window is a trap the user cannot see.
            LOG_ERROR("--src: cached file is not a loadable model: %s", path.c_str());
            ToastF("Unsupported asset - %s", model_basename(path).c_str());
            g_srcFetchInFlight.store(false);
            return;
        }
        ToastF("%s  %s", r.fromCache ? "Cached" : "Downloaded",
               model_basename(path).c_str());
        QueueSceneLoad(hwnd, path, /*fromUrl=*/true);
        g_srcFetchInFlight.store(false);
    }).detach();
}

// Clamp a requested window rect INTO the 3D panel's desktop rect — never snap
// TO it. A caller that asked for 800x800 at (300,300) gets exactly that size;
// only the origin moves, and only far enough to bring the window fully onto
// the panel. Gated on XR_DXR_display_info v18's isPanelConfirmed: an
// unconfirmed rect is just the primary monitor's (sim_display, or a platform
// whose panel-origin plumbing is still open), and clamping onto the WRONG
// monitor is worse than not clamping at all. An all-zero rect is "unresolved".
static void ClampRectIntoPanel(int32_t& x, int32_t& y, int32_t w, int32_t h) {
    if (!g_displayPanelConfirmed) return;
    const XrRect2Di& r = g_displayDesktopRect;
    if (r.extent.width <= 0 || r.extent.height <= 0) return;
    const int32_t left = r.offset.x;
    const int32_t top = r.offset.y;
    const int32_t right = left + r.extent.width;
    const int32_t bottom = top + r.extent.height;
    const int32_t nx = (w >= r.extent.width) ? left
                                             : (std::min)((std::max)(x, left), right - w);
    const int32_t ny = (h >= r.extent.height) ? top
                                              : (std::min)((std::max)(y, top), bottom - h);
    if (nx != x || ny != y) {
        LOG_INFO("Undock rect clamped into panel rect (%d,%d %dx%d): (%d,%d) -> (%d,%d)",
                 left, top, r.extent.width, r.extent.height, x, y, nx, ny);
    }
    x = nx;
    y = ny;
}

// Apply a launch that arrived AFTER startup (WM_COPYDATA from a second
// process the single-instance guard turned away). Only the things a running,
// possibly-shaped window may legally change: position/size (a SetWindowPos
// move is not a style change, so transparency rule 2 holds), the vHeight pin,
// and the asset. Window-owning thread only.
static void ApplyForwardedLaunch(HWND hwnd, const dxr::LaunchArgs& a) {
    // Publish the undock state BEFORE the move (whose resize refits) and the
    // load below. A forward without a rect re-drives the same window and
    // leaves it as it was.
    if (a.hasRect) g_undockRect.store(true, std::memory_order_relaxed);
    if (a.hasRect) {
        int32_t x = a.rectX, y = a.rectY;
        ClampRectIntoPanel(x, y, a.rectW, a.rectH);
        // The rect names the CONTENT area, exactly as it does at creation: a
        // popup's client rect IS its window rect, and a framed window's is
        // inflated by the non-client area. Applying the raw rect to a framed
        // window would make the same URL frame the model differently
        // depending on whether it opened a new window or moved an old one.
        RECT want = {x, y, x + a.rectW, y + a.rectH};
        if (!g_borderless.load()) {
            // The frame at THIS window's DPI: AdjustWindowRect uses the 96-dpi frame.
            AdjustWindowRectExForDpi(&want, (DWORD)GetWindowLong(hwnd, GWL_STYLE), FALSE,
                                     (DWORD)GetWindowLong(hwnd, GWL_EXSTYLE), GetDpiForWindow(hwnd));
        }
        LOG_INFO("Forwarded launch: moving to (%d,%d %dx%d) [content (%d,%d %dx%d)]",
                 (int)want.left, (int)want.top, (int)(want.right - want.left),
                 (int)(want.bottom - want.top), x, y, a.rectW, a.rectH);
        SetWindowPos(hwnd, nullptr, want.left, want.top, want.right - want.left,
                     want.bottom - want.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (a.hasVh) {
        LOG_INFO("Forwarded launch: vHeight pinned to %.3f m", a.vh);
        g_vhOverride.store(a.vh, std::memory_order_relaxed);
        g_fitVHeight = a.vh;
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_inputState.viewParams.virtualDisplayHeight = a.vh;
        g_inputState.viewParams.scaleFactor = 1.0f;
    }
    // Pose + margin are load-time framing inputs, so stage them BEFORE the
    // load below: ApplyAutoFitForLoadedScene_locked reads both. A re-launch
    // that omits either leaves the previous value in place — the same window
    // is being re-driven, not reset.
    ApplyLaunchPoseAndMargin(a, "Forwarded launch");
    if (a.srcKind == dxr::LaunchSrcKind::Url) {
        StartSrcFetch(hwnd, a.src, a.fromProtocol, a.maxBytes, a.noCache);
    } else if (a.srcKind == dxr::LaunchSrcKind::LocalPath) {
        QueueSceneLoad(hwnd, dxr::NarrowPathForFopen(a.src));
    } else if (!a.positionalPath.empty()) {
        QueueSceneLoad(hwnd, dxr::NarrowPathForFopen(a.positionalPath));
    }
}

// Open a file dialog and load a .ply or .spz scene (called from main thread).
//
// Path A — workspace + Tier 1 picker available:
//     xrRequestFilePickerDXR fires async. The completion event is drained
//     by PollEvents (common/xr_session_common.cpp) into xr.filePickerLast*;
//     the main loop dispatches to QueueSceneLoad on result arrival.
//
// Path B — workspace mode but no controller / no Tier 1 picker, OR running
// outside a workspace (standalone window), OR running on a non-DisplayXR
// OpenXR runtime: xrRequestFilePickerDXR either returns
// XR_FILE_PICKER_FALLBACK_TIER0_DXR (workspace fallback) or the PFN is
// null (extension absent). Either way fall through to GetOpenFileNameA
// and keep the existing standalone UX.
static void OpenSystemLoadDialog(HWND hwnd);

// ── In-app model browser (model_common/browser/) ──────────────────────────
// Standalone (no workspace controller), Ctrl+O and the chrome's Library show the
// browser: Samples, Recent and the user's folders, with "Other files..." for the
// dialog below (WM_USER + 2). Under a workspace controller Open keeps asking the
// workspace for the file (XR_DXR_workspace_file_dialog, Path A). The browser is
// a full-window XR_DXR window-space layer over everything (the last extra layer
// at xrEndFrame); while it shows, the panel is asked for its 2D mode and handed
// back its previous one on close, and the window's mouse and keys go to it.
static mvbrowser::DesktopPlaces g_places;
static constexpr UINT kBrowserOtherFilesMsg = WM_USER + 2;  // "Other files...": the system dialog
static constexpr UINT kBrowserAddFolderMsg = WM_USER + 3;   // "Add folder...": a folder dialog

static void OpenLoadDialog(HWND hwnd) {
    if (mvbrowser::showing()) {  // Ctrl+O again closes it
        mvbrowser::request_back();
        return;
    }
    if (g_xr != nullptr && IsStandaloneSession(g_xr) && mvbrowser::request_show()) return;
    OpenSystemLoadDialog(hwnd);
}

// "Add folder...": the shell's folder picker; the browser lists the folder and shows it.
//
// On a thread of its own. The picker is a single-threaded-apartment COM object, and the
// window thread may already be in the multithreaded apartment (a loaded library can put
// it there, and CoInitializeEx cannot change that afterwards). The dialog then runs in
// another apartment and needs its owner window to answer messages, while the window
// thread waits inside Show() without pumping: the app hangs. From this thread the window
// thread keeps pumping, so the owner works. mvbrowser::add_folder takes its own lock.
static std::atomic<bool> g_folderPickerOpen{false};

static void ChooseBrowserFolder(HWND hwnd) {
    if (g_folderPickerOpen.exchange(true)) return;  // one picker at a time
    std::thread([hwnd] {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        IFileOpenDialog* dlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
            DWORD opts = 0;
            dlg->GetOptions(&opts);
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
            dlg->SetTitle(L"Add a folder of models");
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->Show(hwnd)) && SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR wpath = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &wpath)) && wpath != nullptr) {
                    // The viewer's paths are narrow (the ANSI code page), as GetOpenFileNameA's are.
                    char path[MAX_PATH * 2] = {};
                    if (WideCharToMultiByte(CP_ACP, 0, wpath, -1, path, (int)sizeof(path), nullptr, nullptr) > 0)
                        mvbrowser::add_folder(path);
                    CoTaskMemFree(wpath);
                }
                item->Release();
            }
            dlg->Release();
        }
        if (SUCCEEDED(init)) CoUninitialize();
        g_folderPickerOpen.store(false);
    }).detach();
}

// The system's file dialog: the workspace's picker when under one (Path A), else
// GetOpenFileNameA (Path B).
static void OpenSystemLoadDialog(HWND hwnd) {
    // Already showing a spatial picker — second click on Open is a
    // no-op. Without this guard the prior "filePickerInFlight" check
    // would skip Path A and fall through to GetOpenFileNameA, opening
    // BOTH the spatial picker AND a flat Win32 dialog stacked on top.
    if (g_xr != nullptr && g_xr->filePickerInFlight) {
        LOG_INFO("[#228] OpenLoadDialog: spatial picker already in flight, ignoring");
        return;
    }

    // Path A: spatial picker, when available + not already in flight.
    if (g_xr != nullptr && g_xr->pfnRequestFilePickerEXT != nullptr &&
        !g_xr->filePickerInFlight) {
        XrFilePickerInfoDXR info = {XR_TYPE_FILE_PICKER_INFO_DXR};
        info.mode = XR_FILE_PICKER_MODE_OPEN_DXR;
        strncpy(info.title, "Load 3D Model",
                sizeof(info.title) - 1);
        info.filterCount = 3;
        strncpy(info.filters[0].description, "3D Models",
                sizeof(info.filters[0].description) - 1);
        strncpy(info.filters[0].extensions, "*.glb;*.gltf;*.stl;*.obj;*.fbx;*.usdz;*.usd;*.usda;*.usdc",
                sizeof(info.filters[0].extensions) - 1);
        strncpy(info.filters[1].description, "Binary glTF",
                sizeof(info.filters[1].description) - 1);
        strncpy(info.filters[1].extensions, "*.glb",
                sizeof(info.filters[1].extensions) - 1);
        strncpy(info.filters[2].description, "glTF",
                sizeof(info.filters[2].description) - 1);
        strncpy(info.filters[2].extensions, "*.gltf",
                sizeof(info.filters[2].extensions) - 1);

        XrAsyncRequestIdDXR rid = 0;
        XrResult r = g_xr->pfnRequestFilePickerEXT(g_xr->session, &info, &rid);
        if (r == XR_SUCCESS) {
            g_xr->filePickerInFlight = true;
            g_xr->filePickerRequestId = rid;
            LOG_INFO("[#228] xrRequestFilePickerDXR -> rc=0x%x requestId=%llu",
                r, (unsigned long long)rid);
            return; // wait for completion event in the main loop
        }
        // r == XR_FILE_PICKER_FALLBACK_TIER0_DXR or an error → fall through.
        LOG_INFO("[#228] xrRequestFilePickerDXR -> rc=0x%x (falling back to Win32)", r);
    }

    // Path B: existing Win32 file dialog (unchanged behavior).
    OPENFILENAMEA ofn = {};
    char filePath[MAX_PATH] = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = "3D Models (glb;gltf;stl;obj;fbx;usd*)\0*.glb;*.gltf;*.stl;*.obj;*.fbx;*.usdz;*.usd;*.usda;*.usdc\0glTF (*.glb;*.gltf)\0*.glb;*.gltf\0STL (*.stl)\0*.stl\0OBJ (*.obj)\0*.obj\0FBX (*.fbx)\0*.fbx\0USD (*.usd*)\0*.usdz;*.usd;*.usda;*.usdc\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = "Load 3D Model";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameA(&ofn)) {
        QueueSceneLoad(hwnd, std::string(filePath));
    }
}

// The browser's keys, by virtual key.
static bool BrowserKeyFromVk(WPARAM vk, mvbrowser::Key& k) {
    switch (vk) {
        case VK_ESCAPE: k = mvbrowser::Key::Escape; return true;
        case VK_PRIOR: k = mvbrowser::Key::PageUp; return true;
        case VK_NEXT: k = mvbrowser::Key::PageDown; return true;
        case VK_HOME: k = mvbrowser::Key::Home; return true;
        case VK_END: k = mvbrowser::Key::End; return true;
        case VK_UP: k = mvbrowser::Key::Up; return true;
        case VK_DOWN: k = mvbrowser::Key::Down; return true;
        case VK_LEFT: k = mvbrowser::Key::Left; return true;
        case VK_RIGHT: k = mvbrowser::Key::Right; return true;
        case VK_RETURN: k = mvbrowser::Key::Enter; return true;
        default: return false;
    }
}

// The browser's share of a window message while it shows; true = consumed.
static bool BrowserWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    mvbrowser::Key k;
    switch (msg) {
    case WM_MOUSEMOVE: {
        mvbrowser::pointer_move((float)GET_X_LPARAM(lParam), (float)GET_Y_LPARAM(lParam));
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return true;
    }
    case WM_MOUSELEAVE:
        mvbrowser::pointer_leave();
        return true;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK:
        SetCapture(hwnd);
        mvbrowser::pointer_move((float)GET_X_LPARAM(lParam), (float)GET_Y_LPARAM(lParam));
        mvbrowser::pointer_button(msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK ? 0
                                  : msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK ? 1 : 2, true);
        return true;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        ReleaseCapture();
        mvbrowser::pointer_move((float)GET_X_LPARAM(lParam), (float)GET_Y_LPARAM(lParam));
        mvbrowser::pointer_button(msg == WM_LBUTTONUP ? 0 : msg == WM_RBUTTONUP ? 1 : 2, false);
        return true;
    case WM_MOUSEWHEEL:
        mvbrowser::pointer_wheel((float)GET_WHEEL_DELTA_WPARAM(wParam) / (float)WHEEL_DELTA);
        return true;
    case WM_KEYDOWN:
        // Esc (or Ctrl+O again) goes back; the paging keys scroll; F11 still
        // toggles full screen (the Library is the home screen, so swallowing it
        // made F11 look dead at start); the rest (the mode keys, WASD) waits
        // until it closes.
        if (wParam == VK_F11) return false;
        if (wParam == 'O' && (GetKeyState(VK_CONTROL) & 0x8000)) mvbrowser::request_back();
        else if (BrowserKeyFromVk(wParam, k)) mvbrowser::key(k, true);
        return true;
    case WM_KEYUP:
        if (BrowserKeyFromVk(wParam, k)) mvbrowser::key(k, false);
        return false;  // the app's own key-up bookkeeping still runs
    case WM_CHAR:
        return true;
    default:
        return false;
    }
}

// ── The viewer chrome (displayxr::ui via browser_hud.h) ────────────────────
// The top bar, the dock, More, the shortcuts sheet, the info panel and the toast:
// the browser's full-window HUD layer, drawn by model_common/browser/browser_hud.cpp
// while the Library page is hidden. Replaces the old D2D top button bar and the
// Tab info panel. The window thread routes presses on it here; the render thread
// describes the viewer every frame (BuildViewerState) and services the presses
// (HandleViewerPress).
// Transparent (see-through, Ctrl+T) mode shows NO chrome at all: the model floats
// clean over the desktop (product call); Ctrl+T leaves it. Only the toast stays,
// through the legacy toast layer.
static bool g_chromeCapture = false;     // window thread: a left press started on the chrome

// The chrome's share of a window message while the Library page is hidden; true =
// consumed (the model never sees it). HUD pixels are client pixels.
static bool ChromeWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEMOVE: {
        mvbrowser::pointer_move((float)GET_X_LPARAM(lParam), (float)GET_Y_LPARAM(lParam));  // hover, tooltips
        mvbrowser::chrome_poke();
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return g_chromeCapture;
    }
    case WM_MOUSELEAVE:
        mvbrowser::pointer_leave();
        return false;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        mvbrowser::chrome_poke();
        const float x = (float)GET_X_LPARAM(lParam), y = (float)GET_Y_LPARAM(lParam);
        if (!mvbrowser::chrome_hit(x, y)) return false;
        g_chromeCapture = true;
        SetCapture(hwnd);
        mvbrowser::pointer_move(x, y);
        mvbrowser::pointer_button(0, true);
        return true;
    }
    case WM_LBUTTONUP:
        if (!g_chromeCapture) return false;
        g_chromeCapture = false;
        ReleaseCapture();
        mvbrowser::pointer_move((float)GET_X_LPARAM(lParam), (float)GET_Y_LPARAM(lParam));
        mvbrowser::pointer_button(0, false);
        return true;
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        mvbrowser::chrome_poke();
        return false;
    case WM_MOUSEWHEEL: {
        mvbrowser::chrome_poke();
        POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};  // screen coordinates
        ScreenToClient(hwnd, &pt);
        if (!mvbrowser::chrome_hit((float)pt.x, (float)pt.y)) return false;
        mvbrowser::pointer_wheel((float)GET_WHEEL_DELTA_WPARAM(wParam) / (float)WHEEL_DELTA);
        return true;
    }
    case WM_KEYDOWN:
        // No chrome_poke(): a shortcut changes a setting and the kit's setting chip
        // names it; it must not bring the auto-hidden chrome back in 3D.
        if (wParam == VK_F1) {
            mvbrowser::chrome_toggle_help();
            return true;
        }
        // Esc closes the chrome's open sheet first; with none open it quits as before.
        if (wParam == VK_ESCAPE && mvbrowser::chrome_escape()) return true;
        return false;
    case WM_CHAR:
        if (wParam == L'?') {
            mvbrowser::chrome_toggle_help();
            return true;
        }
        return false;
    default:
        return false;
    }
}

// DXR_MODELVIEWER_CHROME_LAYER=window keeps the chrome a window-space layer at
// disparity 0 even on a zones frame (A/B against the Local2D post-weave zone).
static bool ChromeAsLocal2D() {
    static const bool s_local2D = [] {
        char v[16] = {};
        GetEnvironmentVariableA("DXR_MODELVIEWER_CHROME_LAYER", v, sizeof(v));
        const bool local2D = strcmp(v, "window") != 0;
        LOG_INFO("Viewer chrome layer: %s", local2D ? "Local2D on zones frames (post-weave 2D zone)"
                                                    : "window-space, disparity 0 (DXR_MODELVIEWER_CHROME_LAYER=window)");
        return local2D;
    }();
    return s_local2D;
}

static std::string ChromeUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}

// Render thread, every frame: the viewer as the chrome shows it. `in` is this
// frame's input snapshot; `autoRotate` the user's M state (the snapshot's flag is
// cleared for a frame the auto-orbit is held); `chromeToast`: the chrome draws the
// toast (dxr::ToastState) this frame.
static mvbrowser::ViewerState BuildViewerState(const XrSessionManager* xr, const InputState& in, float hudW,
                                               float hudH, float fps, bool autoRotate, bool orbitHeld,
                                               bool chromeToast) {
    mvbrowser::ViewerState v;
    v.title = g_loadedFileName;
    v.library = IsStandaloneSession(xr) && mvbrowser::available();
    v.mac_keys = false;
    bool any3D = false, requestable3D = false;
    for (uint32_t i = 0; i < xr->renderingModeCount && i < 8; i++) {
        if (!xr->renderingModeDisplay3D[i]) continue;
        any3D = true;
        if (xr->renderingModeIsRequestable[i]) requestable3D = true;
    }
    v.have3D = any3D;
    v.mode_locked = !requestable3D;  // a workspace controller owns the mode
    v.is3D = xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount &&
             xr->renderingModeDisplay3D[xr->currentModeIndex];
    v.mode_busy = xr->modeSwitch.active();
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
    v.auto_rotate = autoRotate;
    // Ctrl+T works in every session (standalone: borderless + region punch-through).
    v.see_through_available = true;
    v.see_through = g_transparentBg.load();
    // Transparent: draw nothing (no bars, no dock, no mini dock); the toast layer
    // carries the confirmations.
    v.visible = !v.see_through;
    v.lighting = g_modelRenderer.lightingModeName();
    char ev[32];
    snprintf(ev, sizeof(ev), "%+.2f EV", g_modelRenderer.exposureEV());
    v.exposure = ev;
    v.tone = g_modelRenderer.toneCurveName();
    v.info = in.hudVisible;
    if (in.hudVisible) {
        char line[256];
        v.info_lines.push_back(g_modelRenderer.hasModel() ? "Model: " + g_loadedFileName
                                                          : std::string("No model loaded (Ctrl+O)"));
        const uint32_t m = xr->currentModeIndex;
        const char* modeName = (xr->renderingModeCount > 0 && m < xr->renderingModeCount) ? xr->renderingModeNames[m] : "";
        snprintf(line, sizeof(line), "%s  Mode %u of %u: %s (%s)%s", xr->systemName, m, xr->renderingModeCount,
                 modeName, v.is3D ? "3D" : "2D", v.mode_locked ? " [locked]" : "");
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "%.0f fps  Window %ux%u  Display %.3f x %.3f m", fps, (unsigned)hudW,
                 (unsigned)hudH, xr->displayWidthM, xr->displayHeightM);
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "Eye tracking: %s", xr->isEyeTracking ? "tracking" : "not tracking");
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "Lighting: %s  EV %+.2f  Tone: %s  Env: %s", g_modelRenderer.lightingModeName(),
                 g_modelRenderer.exposureEV(), g_modelRenderer.toneCurveName(),
                 g_modelRenderer.environmentName().c_str());
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "vHeight %.3f  Depth/IPD %d%%  Zoom %.2fx  Auto-Orbit %s",
                 in.viewParams.virtualDisplayHeight, (int)(in.viewParams.ipdFactor * 100.0f + 0.5f),
                 in.viewParams.scaleFactor,
                 !autoRotate ? "OFF" : orbitHeld ? "ON (held)" : in.animationActive ? "ON (running)" : "ON (idle)");
        v.info_lines.push_back(line);
        char pin[24];
        g_recenter.hudLabel(pin, sizeof(pin));
        snprintf(line, sizeof(line), "Recenter: %s", pin);
        v.info_lines.push_back(line);
    }
    if (chromeToast) {
        std::wstring text;
        float alpha = 0.0f;
        if (g_toast.Snapshot(text, alpha)) {
            v.toast = ChromeUtf8(text);
            v.toast_alpha = alpha;
        }
    }
    v.loading = g_loadingAlpha.load();  // a model is loading: the wait animation in its place
    return v;
}

// Render thread: one press on the chrome. Every request goes through the door the
// matching key uses, so the result is the same (the 2D/3D switch raises the
// Ctrl+Shift+2/1 request and the dxr::ModeSwitch glide runs; Lighting queues on
// g_lightingCyclePending, drained by this thread next frame).
static void HandleViewerPress(HWND hwnd, const XrSessionManager* xr, const mvbrowser::ViewerPress& p) {
    (void)xr;
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_inputState.lastInputTimeSec = OrbitNowSec();  // user input: the idle clocks restart
        g_inputState.animationActive = false;
        switch (p.action) {
        case mvbrowser::ViewerAction::Mode2D: dxr::ApplyModeKey(g_inputState, dxr::ModeKeyAction::To2D); break;
        case mvbrowser::ViewerAction::Mode3D: dxr::ApplyModeKey(g_inputState, dxr::ModeKeyAction::To3D); break;
        case mvbrowser::ViewerAction::PlayPause: g_inputState.playPauseRequested = true; break;
        case mvbrowser::ViewerAction::AutoRotate: g_inputState.animateToggleRequested = true; break;
        case mvbrowser::ViewerAction::Reset: g_inputState.resetViewRequested = true; break;
        case mvbrowser::ViewerAction::SeeThrough: g_inputState.transparentBgToggleRequested = true; break;
        case mvbrowser::ViewerAction::Info: g_inputState.hudVisible = !g_inputState.hudVisible; break;
        default: break;
        }
    }
    switch (p.action) {
    case mvbrowser::ViewerAction::Back:
        if (!mvbrowser::request_show()) PostMessage(hwnd, kBrowserOtherFilesMsg, 0, 0);
        break;
    case mvbrowser::ViewerAction::Open:
        // The Library has "Other files..."; Open goes to the system's dialog directly.
        PostMessage(hwnd, kBrowserOtherFilesMsg, 0, 0);
        break;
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
    case mvbrowser::ViewerAction::Lighting:
        g_lightingCyclePending.fetch_add(1, std::memory_order_release);
        break;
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
    default: break;
    }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (mvbrowser::showing()) {
        g_chromeCapture = false;  // the page owns the mouse now (it releases any capture)
        if (BrowserWindowMessage(hwnd, msg, wParam, lParam)) return 0;
    } else if (ChromeWindowMessage(hwnd, msg, wParam, lParam)) {
        return 0;
    }
    // #833: RMB-drag moves the borderless punch-through window (Unity
    // desktop-avatar convention). Consumed BEFORE the input handler so a
    // window-drag doesn't double as camera input. Opaque-element gating is
    // free: shaped-out pixels never deliver mouse messages.
    if (g_windowDrag.handleMessage(hwnd, msg, wParam, lParam, g_borderless.load())) {
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        const float yawBefore = g_inputState.yaw, pitchBefore = g_inputState.pitch;
        // The shared drag adds to yaw / pitch (and clamps pitch to +/-1.4 rad).
        // Run it from pitch 0, take what it moved as the trackball delta, and
        // put the turntable pose back: the drag turns g_orbitTb instead.
        const bool orbitDrag = msg == WM_MOUSEMOVE && g_inputState.dragging;
        if (orbitDrag) g_inputState.pitch = 0.0f;
        UpdateInputState(g_inputState, msg, wParam, lParam);
        // The shared C key swaps the display rig for a camera rig. This viewer only
        // submits a display rig, and the request was never cleared here, so one
        // press converted every later frame and the model left the picture.
        g_inputState.rigModeToggleRequested = false;
        float dYaw = 0.0f, dPitch = 0.0f;
        if (orbitDrag) {
            dYaw = g_inputState.yaw - yawBefore;
            dPitch = g_inputState.pitch;
            g_inputState.yaw = yawBefore;
            g_inputState.pitch = pitchBefore;
        }
        OrbitMouseHook(msg, dYaw, dPitch);
    }

    switch (msg) {
    case WM_LBUTTONDOWN: {
        // A press on the viewer chrome never gets here (ChromeWindowMessage).
        {
            // A press on the model catches a coasting spin or a reset glide,
            // like a hand on a spinning globe.
            std::lock_guard<std::mutex> lock(g_inputMutex);
            if (!g_orbitMotion.inputSuppressed()) g_orbitMotion.stop();
        }
        SetCapture(hwnd);
        return 0;
    }
    case WM_LBUTTONUP:
        ReleaseCapture();
        return 0;

    case WM_USER + 1:
        OpenLoadDialog(hwnd);
        return 0;

    case kBrowserOtherFilesMsg:
        OpenSystemLoadDialog(hwnd);
        return 0;

    case kBrowserAddFolderMsg:
        ChooseBrowserFolder(hwnd);
        return 0;

    case WM_DROPFILES: {
        // Drop a model or an .hdr environment onto the window. macOS has had
        // this since the Cocoa entry point was written; Windows never wired it,
        // even though model_validate_file() already accepts .hdr expressly so
        // "the existing open dialog / drag-drop paths can deliver one". The
        // whole load path is reused as-is: QueueSceneLoad hands the path to the
        // render thread under g_pendingLoadPathMutex, exactly as Ctrl+O and the
        // #228 spatial picker do, so a drop is indistinguishable downstream.
        HDROP drop = (HDROP)wParam;
        const UINT count = DragQueryFileA(drop, 0xFFFFFFFF, nullptr, 0);
        if (count > 0) {
            char path[MAX_PATH] = {};
            if (DragQueryFileA(drop, 0, path, MAX_PATH) > 0) {
                if (count > 1)
                    LOG_INFO("Drop: %u files, loading the first (%s)", count, path);
                QueueSceneLoad(hwnd, std::string(path));
            }
        }
        DragFinish(drop);
        return 0;
    }

    case WM_COPYDATA: {
        // A second launch of displayxr-view: hit the single-instance mutex and
        // handed its URL here rather than opening a second floating window.
        // The payload is UNTRUSTED (any page on an allowed origin can produce
        // it), so it goes through the same parser + policy the original launch
        // did — never straight into SetWindowPos or a load.
        const COPYDATASTRUCT* cds = (const COPYDATASTRUCT*)lParam;
        if (!cds || cds->dwData != dxr::kViewProtocolCopyDataId) break;
        std::string url;
        if (cds->lpData && cds->cbData > 0) {
            const char* p = (const char*)cds->lpData;
            url.assign(p, strnlen(p, cds->cbData));
        }
        if (url.empty()) {
            LOG_WARN("WM_COPYDATA: empty displayxr-view payload ignored");
            return 0;
        }
        LOG_INFO("WM_COPYDATA: forwarded launch %s", url.c_str());
        const dxr::LaunchArgs a = dxr::ParseLaunchArgs({url});
        for (const std::string& w : a.warnings) LOG_WARN("forwarded launch: %s", w.c_str());
        if (!a.ok()) {
            for (const std::string& e : a.errors) LOG_ERROR("forwarded launch: %s", e.c_str());
            ToastF("Refused - %s", a.errors.front().c_str());
            return 0;
        }
        ApplyForwardedLaunch(hwnd, a);
        return 0;
    }

    case dxr_capture::kFlashUserMsg:
        // Render thread requested a capture-flash; start it on this thread
        // (the message-pump thread that owns the HWND).
        dxr_capture::TriggerCaptureFlash(hwnd);
        return 0;

    case WM_NCHITTEST:
        // Shaped borderless mode: the OS only delivers hits inside the
        // region; claim them for normal app input (outside reaches the
        // desktop natively).
        if (g_borderless.load()) return HTCLIENT;
        break;

    case kBorderlessMsg: {
        // Ctrl+T style swap, on the window-owning thread. Client rect is
        // preserved across the swap (the avatar recipe); shaping happens on
        // the render thread once coverage lands.
        const bool borderless = wParam != 0;
        RECT client = {};
        GetClientRect(hwnd, &client);
        POINT tl = {0, 0};
        ClientToScreen(hwnd, &tl);
        // Ctrl+T must never change whether this window is on screen. Under the
        // DisplayXR workspace the runtime hides this HWND at xrCreateSession
        // (its pixels reach the panel through the composed atlas); writing
        // WS_VISIBLE here un-hid it and HWND_TOPMOST then put it on top of the
        // shell. Keep the WS_VISIBLE / WS_MINIMIZE bits exactly as they are,
        // and only touch the z-order while the window is actually on screen.
        const LONG cur = GetWindowLong(hwnd, GWL_STYLE);
        const LONG keep = cur & (WS_VISIBLE | WS_MINIMIZE);
        const bool onScreen = (cur & WS_VISIBLE) != 0 && (cur & WS_MINIMIZE) == 0;
        const DWORD style = (borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW) | (DWORD)keep;
        SetWindowLong(hwnd, GWL_STYLE, (LONG)style);
        RECT want = {tl.x, tl.y, tl.x + client.right, tl.y + client.bottom};
        // The frame at THIS window's DPI. AdjustWindowRect uses the 96-dpi frame, so on a
        // scaled display the window came back smaller by the difference at every
        // see-through OFF, and the model with it.
        AdjustWindowRectExForDpi(&want, style, FALSE, (DWORD)GetWindowLong(hwnd, GWL_EXSTYLE),
                                 GetDpiForWindow(hwnd));
        // Transparent mode floats above other apps (the avatar behavior):
        // clicks punched through to a window behind activate it, but the
        // scene stays on top. Ctrl+T off returns to the normal z-band.
        HWND zOrder = onScreen ? (borderless ? HWND_TOPMOST : HWND_NOTOPMOST) : nullptr;
        UINT swpFlags = SWP_FRAMECHANGED | SWP_NOACTIVATE | (onScreen ? 0u : SWP_NOZORDER);
        SetWindowPos(hwnd, zOrder, want.left, want.top,
                     want.right - want.left, want.bottom - want.top,
                     swpFlags);
        g_borderless.store(borderless);
        return 0;
    }

    case WM_TIMER:
        if (wParam == dxr_capture::kFlashTimerId) {
            dxr_capture::TickCaptureFlash(hwnd);
            return 0;
        }
        break;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            PostMessage(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (wParam == VK_F11) {
            ToggleFullscreen(hwnd);
            return 0;
        }
        // Ctrl+O = open a model (uniform across demos + platforms, incl. the
        // mediaplayer). Strict: Ctrl must be held. WM_USER+1 runs the picker on
        // the message loop. (Was bare L — retired for the uniform chord.)
        if (wParam == 'O' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            PostMessage(hwnd, WM_USER + 1, 0, 0);
            return 0;
        }
        // I key = capture multi-view atlas
        if (wParam == 'I' || wParam == 'i') {
            g_captureAtlasRequested.store(true);
        }
        // Viewing conditions (issue #70): [ / ] step exposure in quarter stops,
        // G cycles the tone curve. Both show in the HUD, so a screen capture
        // records the grading it was taken under.
        if (wParam == VK_OEM_4 || wParam == VK_OEM_6) {   // '[' and ']'
            const float step = (wParam == VK_OEM_6) ? 0.25f : -0.25f;
            g_modelRenderer.setExposureEV(g_modelRenderer.exposureEV() + step);
            LOG_INFO("Exposure: %+.2f EV", g_modelRenderer.exposureEV());
            return 0;
        }
        if (wParam == 'G') {
            g_modelRenderer.cycleToneCurve();
            LOG_INFO("Tone curve: %s", g_modelRenderer.toneCurveName());
            return 0;
        }
        // L cycles the lighting mode: sky -> studio -> room -> none. Bare L is free -
        // the open-file binding moved to Ctrl+O. Each mode re-pins exposure and
        // the tone curve (see setLightingMode), so [ / ] and G after an L are
        // deviations FROM the mode rather than leftovers from the last one.
        if (wParam == 'L' && !(GetKeyState(VK_CONTROL) & 0x8000)) {
            // Queue it; the render thread cycles and reports (see
            // g_lightingCyclePending). Nothing is logged or toasted here,
            // because the mode this press lands on is not known until the
            // render thread has applied every press queued ahead of it.
            g_lightingCyclePending.fetch_add(1, std::memory_order_release);
            return 0;
        }
        // Dynamic-recenter pins: P arms, then X/Y/Z toggle that axis' pin.
        // onKey consumes P (arm) and X/Y/Z (while armed); otherwise it falls
        // through untouched (X/Y/Z are not bound elsewhere).
        if (wParam == 'P' || wParam == 'X' || wParam == 'Y' || wParam == 'Z') {
            const bool wasArmed = g_recenter.armed();
            if (g_recenter.onKey((char)wParam)) {
                char lbl[24];
                g_recenter.hudLabel(lbl, sizeof(lbl));
                LOG_INFO("Recenter: %s", lbl);
                // Confirm on screen. The arm prompt stays up for the whole arm
                // window so the toast and the armed state expire together; a
                // completed toggle uses the default (shorter) toast lifetime.
                wchar_t w[64];
                swprintf(w, 64, L"Recenter  %hs", lbl);
                g_toast.Show(w, wasArmed ? dxr::ToastState::kDefaultSeconds
                                         : dxr::RecenterControl::kArmSeconds);
                return 0;
            }
        }
        break;

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_windowWidth = LOWORD(lParam);
            g_windowHeight = HIWORD(lParam);
        }
        return 0;

    case WM_CLOSE:
        // Leave the closing to the session's own exit only while the render thread still
        // reads its events. After a lost session (exitRequested) nobody does, and the
        // window would never close.
        if (g_xr && g_xr->session != XR_NULL_HANDLE && g_xr->sessionRunning && !g_xr->exitRequested &&
            XR_SUCCEEDED(xrRequestExitSession(g_xr->session))) {
            return 0;
        }
        g_running.store(false);
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// `borderless` = the undock contract's --transparent: create the window
// WS_POPUP + topmost from the FIRST frame instead of flipping styles after
// creation. Transparency rule 2 (#833): never change window styles while the
// window is shaped — Ctrl+T can only do it because it un-shapes first, and a
// startup flip would make the undocked window flash a frame it never wanted.
static HWND CreateAppWindow(HINSTANCE hInstance, int width, int height, int x, int y,
                            bool borderless) {
    LOG_INFO("Creating application window (%dx%d) at (%d,%d) style=%s", width, height, x, y,
             borderless ? "WS_POPUP topmost (undock)" : "WS_OVERLAPPEDWINDOW");

    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // Null background brush + WS_EX_NOREDIRECTIONBITMAP (below) are required
    // by the runtime's transparent-window bridge (DComp + KMT shared texture).
    // Both must be set even when the demo defaults to opaque, because session
    // transparency is wired at xrCreateSession time and cannot be toggled later.
    wc.hbrBackground = nullptr;
    wc.lpszClassName = WINDOW_CLASS;

    if (!RegisterClassEx(&wc)) {
        DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            LOG_ERROR("Failed to register window class, error: %lu", err);
            return nullptr;
        }
    }

    // A popup has no non-client area, so client rect == window rect: do NOT
    // grow the requested rect. An undock caller placed the window to match a
    // rect it measured on its own page — inflating it by a title bar and
    // borders would put the model somewhere else than where the page expects.
    // NOT WS_VISIBLE: a visible top-level window is ACTIVATED at creation, and
    // undocking must not pull focus off the page that spawned us. The window
    // is shown later with SW_SHOWNOACTIVATE, exactly where the framed path
    // already shows itself — which also spares the user an empty frame for
    // the couple of seconds OpenXR + Vulkan init takes.
    const DWORD style = borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    RECT rect = { 0, 0, width, height };
    if (!borderless) {
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    }

    // WS_EX_TOPMOST while borderless: the undocked model floats over whatever
    // spawned it (the avatar recipe) — a click that punches through activates
    // the window behind without ever covering the asset.
    const DWORD exStyle = WS_EX_NOREDIRECTIONBITMAP | (borderless ? WS_EX_TOPMOST : 0u);

    // INV-1.3 (runtime#715): (x, y) is the 3D panel top-left in virtual-screen
    // pixels (XrDisplayDesktopPositionDXR) — open the window on the panel, not
    // the primary monitor. (0,0) = primary/unknown, a safe create position.
    // With --rect it is instead the caller's requested origin.
    HWND hwnd = CreateWindowEx(exStyle, WINDOW_CLASS,
        g_windowTitle.empty() ? WINDOW_TITLE : g_windowTitle.c_str(),
        style,
        x, y,
        rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, hInstance, nullptr);

    if (!hwnd) {
        LOG_ERROR("Failed to create window, error: %lu", GetLastError());
        return nullptr;
    }

    // Accept dropped models / .hdr environments (WM_DROPFILES). This sets the
    // WS_EX_ACCEPTFILES *extended* style, so it survives the Ctrl+T borderless
    // swap, which rewrites GWL_STYLE only.
    DragAcceptFiles(hwnd, TRUE);

    LOG_INFO("Window created: 0x%p", hwnd);
    return hwnd;
}

struct PerformanceStats {
    std::chrono::high_resolution_clock::time_point lastTime;
    float deltaTime = 0.0f;
    float fps = 0.0f;
    float frameTimeMs = 0.0f;
    int frameCount = 0;
    float fpsAccumulator = 0.0f;
};

// Wall time inside ModelRenderer::renderEye, summed over the frame's views.
//
// The fps line above cannot answer "what did this cost": the session is
// vsync-locked, so a change that eats real GPU time still reports a flat 16.67
// ms right up until it blows the budget entirely. renderEye ends in a wait
// on its own submit's fence (this leg never calls beginFrame/endFrame), so its
// wall time IS that view's GPU pass - which makes this
// the honest number for a before/after (MSAA, a new lobe) at a workload that
// still fits in the frame. Published only under DXR_MODELVIEWER_PERF_LOG.
static std::atomic<double> g_sceneMsAccum{0.0};
static std::atomic<int>    g_sceneMsFrames{0};

static void UpdatePerformanceStats(PerformanceStats& stats) {
    auto now = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(now - stats.lastTime);
    stats.deltaTime = duration.count() / 1000000.0f;
    stats.frameTimeMs = duration.count() / 1000.0f;
    stats.lastTime = now;
    stats.fpsAccumulator += stats.deltaTime;
    stats.frameCount++;
    if (stats.fpsAccumulator >= 1.0f) {
        stats.fps = stats.frameCount / stats.fpsAccumulator;
        stats.frameCount = 0;
        stats.fpsAccumulator = 0.0f;
        // DXR_MODELVIEWER_PERF_LOG=1 puts what the HUD shows into the log too.
        // The HUD is a separate composited layer, so it is not in an atlas
        // capture and cannot be read back headlessly - which makes a claim
        // about a change's frame-time cost (MSAA, say) unverifiable without
        // someone at the panel. One line per second, opt-in, off by default.
        static const bool perfLog = [] {
            const char* e = std::getenv("DXR_MODELVIEWER_PERF_LOG");
            return e && *e && *e != '0';
        }();
        if (perfLog) {
            const int    n  = g_sceneMsFrames.exchange(0);
            const double ms = g_sceneMsAccum.exchange(0.0);
            LOG_INFO("perf: %.1f fps, %.2f ms/frame, scene %.3f ms/frame (%d frames)",
                     stats.fps, 1000.0f / stats.fps, (n > 0) ? (ms / n) : 0.0, n);
        }
    }
}

// Render a simple "no scene" placeholder by clearing to dark gray
static void RenderPlaceholder(VkDevice device, VkQueue queue, VkCommandPool cmdPool,
                               VkImage image, uint32_t width, uint32_t height) {
    VkCommandBufferAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocInfo.commandPool = cmdPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(device, &allocInfo, &cmd);

    VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &beginInfo);

    // Transition to TRANSFER_DST
    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    // Transparent mode punches through on alpha, and the click-through region
    // is derived from it — so an opaque slate here would park a dark rectangle
    // over the desktop for as long as no model is loaded (exactly the window
    // an undock launch spends downloading its --src). Clear to fully
    // transparent instead; the toast band stays in-region and carries the
    // progress. Opaque mode keeps the slate it always had.
    VkClearColorValue clearColor = g_transparentBg.load()
        ? VkClearColorValue{{0.0f, 0.0f, 0.0f, 0.0f}}
        : VkClearColorValue{{0.1f, 0.1f, 0.12f, 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColor, 1, &range);

    // Transition to COLOR_ATTACHMENT
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(cmd);

    VkSubmitInfo submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);

    vkFreeCommandBuffers(device, cmdPool, 1, &cmd);
}

static void RenderThreadFunc(
    HWND hwnd,
    XrSessionManager* xr,
    VkDevice vkDevice,
    VkQueue graphicsQueue,
    uint32_t queueFamilyIndex,
    VkInstance vkInstance,
    VkPhysicalDevice physDevice,
    std::vector<VkImage>* swapchainVkImages,
    HudRenderer* hud,
    uint32_t hudWidth,
    uint32_t hudHeight,
    VkBuffer hudStagingBuffer,
    void* hudStagingMapped,
    VkCommandPool hudCmdPool,
    std::vector<XrSwapchainImageVulkanKHR>* hudSwapchainImages,
    VkCommandPool loadBtnCmdPool,
    std::vector<XrSwapchainImageVulkanKHR>* loadBtnSwapchainImages,
    uint32_t loadBtnWidth,
    uint32_t loadBtnHeight)
{
    LOG_INFO("[RenderThread] Started");

    // Depth-aware cursor: the runtime draws it in front of the model where the
    // model pops out of the glass; the app supplies the depth
    // (ModelRenderer::raycast). Until the D3D11/D3D12 compositors draw it
    // (runtime #1944) willDraw stays false here and the OS cursor stays: inert.
    dxr::CursorDepth cursor;
    modelviewer::CursorDepthAdoption cursorAdopt;
    cursorAdopt.setup(cursor, g_modelRenderer, g_cursorDepthSpecVersion);
    if (!cursorAdopt.scripted()) cursor.setWindowWin32(hwnd);
    bool browserHeldCursor = false;  // the browser parked the depth cursor off the canvas

    PerformanceStats perfStats = {};
    perfStats.lastTime = std::chrono::high_resolution_clock::now();

    // Command pool for placeholder rendering
    VkCommandPool renderCmdPool = VK_NULL_HANDLE;
    {
        VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queueFamilyIndex;
        vkCreateCommandPool(vkDevice, &poolInfo, nullptr, &renderCmdPool);
    }

    while (g_running.load() && !xr->exitRequested) {
        InputState inputSnapshot;
        bool resetRequested = false;
        bool animateToggle = false;
        bool loadReq = false;
        bool cycleClip = false;
        bool playPause = false;
        // Toast-worthy state changes latched under the input lock, posted after
        // it is released (ToastState takes its own lock — no nesting).
        bool bgToggled = false, bgNow = false;
        bool modeKeyHint = false;   // bare V under the chord -> dxr::kModeChordHint toast
        uint32_t windowW, windowH;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            inputSnapshot = g_inputState;
        }
        // Pitch is used as-is (#396 W7): shared input_handler.cpp mutates pitch
        // with `-= dy` (cube_handle convention), and model_renderer now flips
        // Vulkan-Y at the RASTER stage (negative VkViewport.height) instead of
        // reflecting the view matrix — a raster flip doesn't invert rotational
        // handedness, so no app-side negation is needed anymore.
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            resetRequested = g_inputState.resetViewRequested;
            // Space, a double pinch or a model load; never the idle reset below. Kept
            // here because UpdateCameraMovement clears the snapshot's flag.
            if (resetRequested) g_headsetPlace = true;
            // Idle reset (docs/orbit-motion.md §6).
            {
                const double nowS = OrbitNowSec();
                if (g_inputState.lastInputTimeSec != g_idlePrevStamp || g_orbitMotion.dragging()) {
                    g_idlePrevStamp = g_inputState.lastInputTimeSec;
                    g_idleActivitySec = nowS;
                    g_idleResetDone = false;
                }
                if (resetRequested) {
                    g_idleGlide = false;
                    g_idleKeepYaw = false;
                } else if (!g_idleResetDone && g_idleResetAfterS > 0.0 &&
                           nowS - g_idleActivitySec >= g_idleResetAfterS && g_fitValid.load() &&
                           !g_orbitMotion.active() && !DeterministicCaptureRequested()) {
                    g_idleResetDone = true;
                    g_idleGlide = true;
                    // A running turntable keeps turning: only pitch, roll, zoom
                    // and the pivot go home.
                    g_idleKeepYaw = g_inputState.animationActive;
                    resetRequested = true;
                    LOG_INFO("orbit: idle for %.0f s -> reset view", g_idleResetAfterS);
                }
            }
            animateToggle = g_inputState.animateToggleRequested;
            loadReq = g_inputState.loadRequested;
            g_inputState.resetViewRequested = false;
            g_inputState.teleportRequested = false;
            g_inputState.fullscreenToggleRequested = false;
            // ModeSwitch consumes the mode-key flags (Ctrl+Shift+3/2/1, 2-8) off inputSnapshot (captured
            // above); clear them on the shared state so they fire exactly once.
            g_inputState.cycleRenderingModeRequested = false;
            g_inputState.absoluteRenderingModeRequested = -1;
            // Bare V under the chord (one release): toast where 2D/3D went.
            modeKeyHint = g_inputState.modeKeyHintRequested;
            g_inputState.modeKeyHintRequested = false;
            // T (eye-tracking MANAGED/MANUAL) is a cube-test-app key only: this
            // demo stays on the runtime default (MANAGED). Clear the shared flag
            // so it never latches.
            g_inputState.eyeTrackingModeToggleRequested = false;
            if (g_inputState.transparentBgToggleRequested) {
                g_inputState.transparentBgToggleRequested = false;
                bool now = !g_transparentBg.load();
                g_transparentBg.store(now);
                LOG_INFO("Transparent background: %s (Ctrl+T)", now ? "ON" : "OFF");
                bgToggled = true;
                bgNow = now;
                // #833: transparent mode is borderless + region punch-through
                // (see kBorderlessMsg); the style swap runs on the window
                // thread. Un-shaping on OFF happens in the render loop below.
                PostMessage(hwnd, kBorderlessMsg, now ? 1 : 0, 0);
            }
            g_inputState.animateToggleRequested = false;
            g_inputState.loadRequested = false;
            cycleClip = g_inputState.cycleClipRequested;
            g_inputState.cycleClipRequested = false;
            playPause = g_inputState.playPauseRequested;
            g_inputState.playPauseRequested = false;
            if (animateToggle) {
                g_inputState.animateEnabled = !g_inputState.animateEnabled;
                inputSnapshot.animateEnabled = g_inputState.animateEnabled;
                g_autoRotateChoice.store(g_inputState.animateEnabled);  // holds for this model
            }
            windowW = g_windowWidth;
            windowH = g_windowHeight;
        }

        // ── Confirmations for state the user just changed ────────────────────
        // Outside the input lock. Auto-orbit and reset are toasted here rather
        // than at the keypress because the app decides the RESULTING state.
        if (modeKeyHint) {
            g_toast.Show(dxr::kModeChordHint);
        }
        // Background and auto-orbit: the kit's setting chip names the new state by
        // itself (browser_hud derives it from the ViewerState) -- "Transparent off"
        // only on the opaque side, since see-through shows no UI at all. The chrome
        // being unavailable is the one case left to the legacy toast.
        if (animateToggle && !mvbrowser::available()) {
            ToastF("Auto-Orbit  %s", inputSnapshot.animateEnabled ? "ON" : "OFF");
        }
        (void)bgToggled;
        (void)bgNow;
        // Reset glide origin: the pose on screen right now (Space also levels the
        // two-hand roll, which glides home with the rest). Hand-gesture anchors
        // are deltas and are left alone: resetting them would drop the swallow
        // of a double pinch's second pinch and let it grab the model mid-glide.
        modelviewer::OrbitPose resetFrom;
        if (resetRequested) {
            resetFrom.yaw = inputSnapshot.yaw;
            resetFrom.pitch = inputSnapshot.pitch;
            resetFrom.roll = g_handRoll;
            resetFrom.zoom = inputSnapshot.viewParams.scaleFactor;
            resetFrom.pos[0] = inputSnapshot.cameraPosX;
            resetFrom.pos[1] = inputSnapshot.cameraPosY;
            resetFrom.pos[2] = inputSnapshot.cameraPosZ;
            if (!g_idleGlide) mvbrowser::chrome_note_reset();  // the kit's "View reset" chip
        }

        // Request main thread to open file dialog when L key or Load button was pressed.
        if (loadReq) {
            PostMessage(hwnd, WM_USER + 1, 0, 0);
        }

        // Drain queued 'L' presses. Same rule as the scene load below: entering
        // or leaving `room` rebakes the IBL cubes on the graphics queue, so the
        // mode change belongs to this thread. Toast + log from here too, so
        // they name the mode that was actually applied.
        if (int cycles = g_lightingCyclePending.exchange(0, std::memory_order_acquire)) {
            for (int i = 0; i < cycles; ++i) g_modelRenderer.cycleLightingMode();
            LOG_INFO("Lighting: %s (env %s, exposure %+.2f EV, tone %s)",
                     g_modelRenderer.lightingModeName(),
                     g_modelRenderer.environmentName().c_str(),
                     g_modelRenderer.exposureEV(), g_modelRenderer.toneCurveName());
            // The kit's setting chip names it ("Lighting · Studio").
        }

        // Drain a queued scene load (set by OpenLoadDialog on the main
        // thread). We must run loadScene here because it submits Vulkan work
        // on the graphics queue, and that queue is exclusively driven by this
        // (render) thread for per-frame submissions — see g_pendingLoadPath.
        if (g_loadRequested.exchange(false, std::memory_order_acquire)) {
            std::string path;
            bool loadFromUrl = false;
            {
                std::lock_guard<std::mutex> lock(g_pendingLoadPathMutex);
                path = std::move(g_pendingLoadPath);
                g_pendingLoadPath.clear();
                loadFromUrl = g_pendingLoadFromUrl;
                g_pendingLoadFromUrl = false;
            }
            if (!path.empty()) {
                LOG_INFO("Loading model: %s", path.c_str());
                std::lock_guard<std::mutex> lock(g_sceneMutex);
                // Read in the background; `landed` runs in g_loads.Pump below, on this
                // thread under g_sceneMutex, once the model is on screen (or failed).
                auto landed = [path, loadFromUrl, hwnd](bool ok) {
                    if (ok) {
                        g_loadedFileName = model_basename(path);
                        LOG_INFO("Scene loaded: %s (%s)", g_loadedFileName.c_str(),
                            model_filesize_str(path).c_str());
                        ApplyAutoFitForLoadedScene_locked();
                        ToastF("Loaded  %s", g_loadedFileName.c_str());
                        if (!loadFromUrl) mvbrowser::note_opened(path);  // the browser's Recent
                        NoteModelLoaded(path, !loadFromUrl);
                    } else {
                        LOG_ERROR("Failed to load scene: %s", path.c_str());
                        // A file the USER picked still gets the modal box it
                        // always got. A file a URL supplied gets a toast: this
                        // runs on the render thread, so the box stops the scene,
                        // and under the undock contract it would sit on a topmost
                        // shaped window that whoever sent the link cannot dismiss.
                        ToastF("Load failed - %s", model_basename(path).c_str());
                        if (!loadFromUrl && !LaunchQuiet()) {
                            MessageBoxA(hwnd,
                                "Failed to load scene file.\nThe file may be corrupt or unsupported.",
                                "Load Error", MB_OK | MB_ICONERROR);
                        }
                    }
                };
                if (DeterministicCaptureRequested()) landed(g_loads.LoadNow(g_modelRenderer, path));
                else g_loads.Load(g_modelRenderer, path, [landed](const modelviewer::ModelLoadOutcome& o) { landed(o.ok); });
            }
        }
        // A model loading in the background uploads a piece, or is swapped in (and its
        // `landed` runs). Here, before this frame's scene is read.
        {
            std::lock_guard<std::mutex> lock(g_sceneMutex);
            g_loads.Pump(g_modelRenderer);
            // See-through draws no HUD, so there the old model stays until the new one is in.
            g_loadingAlpha.store(g_loads.UpdateWait(g_modelRenderer, mvbrowser::available() && !g_transparentBg.load()));
        }

        // Rendering mode requests (Ctrl+Shift+3/mode-button=cycle, Ctrl+Shift+2/1 and 2-8=absolute) through the
        // shared ModeSwitch sequencer: eases viewParams.ipdFactor AND parallaxFactor
        // around the switch (parallax to 0 so 2D lands on the rest pose instead of
        // jumping from the tracked head) and fires xrRequestDisplayRenderingModeDXR on
        // the right frame. The ramped values land on inputSnapshot.viewParams.ipdFactor /
        // parallaxFactor (what the rig below submits); the steady* values stay the
        // user's settings.
        // Runtime owns current mode via xr->currentModeIndex.
        // The in-app browser: a pick loads through the same queue as Ctrl+O;
        // "Other files..." and "Add folder..." run their dialogs on the window's
        // thread; while it shows, the flat mode (or the 3D one, its grid switch on)
        // is borrowed (handed back on close).
        {
            std::string pick;
            if (mvbrowser::take_pick(pick)) QueueSceneLoad(hwnd, pick);
            if (mvbrowser::take_other_files()) PostMessage(hwnd, kBrowserOtherFilesMsg, 0, 0);
            if (mvbrowser::take_add_folder()) PostMessage(hwnd, kBrowserAddFolderMsg, 0, 0);
            int32_t flat = -1, mode3d = -1;
            for (uint32_t i = 0; i < xr->renderingModeCount; i++) {
                if (!xr->renderingModeIsRequestable[i]) continue;
                if (flat < 0 && !xr->renderingModeDisplay3D[i]) flat = (int32_t)i;
                if (mode3d < 0 && xr->renderingModeDisplay3D[i]) mode3d = (int32_t)i;
            }
            mvbrowser::update_mode_borrow(xr->currentModeIndex, flat, mode3d, [&inputSnapshot](uint32_t mode) {
                inputSnapshot.absoluteRenderingModeRequested = (int32_t)mode;
            });
            if (mvbrowser::showing()) {
                cursor.setPointerUV(-1.0f, -1.0f);  // off the canvas: the OS cursor, no depth cursor
                browserHeldCursor = true;
            } else if (browserHeldCursor) {
                browserHeldCursor = false;
                if (!cursorAdopt.scripted()) cursor.clearPointerUV();  // the window's pointer again
            }
        }
        XrSessionUpdateModeSwitch(*xr, inputSnapshot, perfStats.deltaTime);

        UpdatePerformanceStats(perfStats);
        // Clip playback (N=next, K=play/pause). Render-thread only, like the
        // updateAnimation call below; apply before it so this frame reflects it.
        // Applied BEFORE the camera update so the auto-orbit gate below sees
        // this frame's play/pause state, not the previous frame's.
        if (cycleClip) g_autoAnimation.cycle(g_modelRenderer);
        if (playPause) g_modelRenderer.togglePaused();

        // Auto-orbit gate (see AutoOrbitSuppressed). Drop the turntable for this
        // frame without touching the user's 'M' state, and hold the idle clock
        // at "now" so the 10 s countdown restarts when the gate clears — leaving
        // it stale would snap the orbit on the instant the user exits
        // transparent mode or pauses the clip.
        const bool orbitEnabledByUser = inputSnapshot.animateEnabled;
        const bool orbitSuppressed = orbitEnabledByUser && AutoOrbitSuppressed(xr);
        if (orbitSuppressed) {
            using namespace std::chrono;
            inputSnapshot.animateEnabled = false;
            inputSnapshot.lastInputTimeSec = (double)duration_cast<microseconds>(
                high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
        }
        UpdateCameraMovement(inputSnapshot, perfStats.deltaTime, xr->displayHeightM);
        const float yawAfterMove = inputSnapshot.yaw;   // incl. this frame's auto-orbit step
        // Report the clip state AFTER applying, so the toast names the clip the
        // user actually landed on rather than echoing the keypress. A static
        // model has no clips — say so instead of flashing an empty chip.
        if (cycleClip || playPause) {
            std::string clip; int ci = 0, cn = 0; float ct = 0, cd = 0; bool playing = false;
            std::lock_guard<std::mutex> lk(g_sceneMutex);
            if (!g_modelRenderer.getPlaybackInfo(clip, ci, cn, ct, cd, playing)) {
                // (With clips, the kit's setting chip names the clip / play state.)
                ToastF("No animation in this model");
            }
        }
        // Advance node/TRS animation once per frame (no-op for static models).
        {
            std::string autoClip;
            if (g_autoAnimation.step(g_modelRenderer, perfStats.deltaTime, autoClip)) LOG_INFO("Auto animation: %s", autoClip.c_str());
        }
        g_modelRenderer.updateAnimation(perfStats.deltaTime);

        // Re-derive the base against the viewport the runtime actually resolved
        // (published from the previous frame's locate) and advance the move.
        // Runs before the reset block so a Space in the same frame wins.
        RefitForViewport(perfStats.deltaTime);
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            inputSnapshot.viewParams.virtualDisplayHeight =
                g_inputState.viewParams.virtualDisplayHeight;
        }

        // On Space-reset: shared UpdateCameraMovement returns to (0,0,0) + default
        // vHeight. For the splat demo, restore the per-scene auto-fit pose instead.
        if (resetRequested && g_fitValid.load()) {
            inputSnapshot.cameraPosX = g_fitCenter[0];
            inputSnapshot.cameraPosY = g_fitCenter[1];
            inputSnapshot.cameraPosZ = g_fitCenter[2];
            inputSnapshot.yaw = g_fitYaw;
            // Pitch and zoom are part of the framed pose too now that `--pose`
            // can set them: a reset that restored only yaw would quietly drop a
            // launch pose's tilt the first time the user pressed Space.
            inputSnapshot.pitch = g_fitPitch;
            inputSnapshot.viewParams.scaleFactor = g_fitZoom;
            inputSnapshot.viewParams.virtualDisplayHeight = g_fitVHeight;
            // Land any in-flight refit on the reset target so the animation
            // cannot drag the base back off it over the next frames.
            g_fitTransition.start(g_fitVHeight, g_fitVHeight, 0.0f);
        }

        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            // Orbit motion (docs/orbit-motion.md): a reset glides from the pose
            // on screen to the target computed above instead of jumping, and a
            // fling coasts. Either one owns yaw/pitch/roll/zoom/pivot this frame.
            if (resetRequested) {
                modelviewer::OrbitPose to;
                to.yaw = inputSnapshot.yaw;
                to.pitch = inputSnapshot.pitch;
                to.roll = 0.0f;
                to.zoom = inputSnapshot.viewParams.scaleFactor;
                to.pos[0] = inputSnapshot.cameraPosX;
                to.pos[1] = inputSnapshot.cameraPosY;
                to.pos[2] = inputSnapshot.cameraPosZ;
                if (g_idleGlide && g_idleKeepYaw) {
                    resetFrom.yaw = inputSnapshot.yaw = yawAfterMove;
                }
                // The turntable pose jumps to its target now; the trackball
                // takes up the difference, so the picture does not move, and
                // then glides to identity (as a rotation vector: the short way,
                // about one axis).
                const XMVECTOR qFrom = XMQuaternionMultiply(
                    XMLoadFloat4(&g_orbitTb),
                    XMQuaternionRotationRollPitchYaw(resetFrom.pitch, resetFrom.yaw, resetFrom.roll));
                const XMVECTOR qTo =
                    XMQuaternionRotationRollPitchYaw(inputSnapshot.pitch, inputSnapshot.yaw, 0.0f);
                g_handRoll = 0.0f;
                if (g_orbitResetInstant || DeterministicCaptureRequested()) {
                    g_orbitMotion.stop();
                    OrbitTbClear();
                } else {
                    float rv[3];
                    OrbitRotVec(XMQuaternionMultiply(qFrom, XMQuaternionInverse(qTo)), rv);
                    OrbitTbFromRotVec(rv[0], rv[1], rv[2]);
                    g_tbV = rv[0]; g_tbU = rv[1]; g_tbW = rv[2];
                    resetFrom.pitch = rv[0]; resetFrom.yaw = rv[1]; resetFrom.roll = rv[2];
                    to.pitch = to.yaw = to.roll = 0.0f;
                    g_orbitMotion.startReset(resetFrom, to);
                }
                g_orbitResetInstant = false;
            }
            {
                modelviewer::OrbitPose cur;
                // The motion runs on the trackball: a coast adds screen-space
                // angles, a reset glide drives its rotation vector to zero.
                cur.yaw = g_tbU;
                cur.pitch = g_tbV;
                cur.roll = g_tbW;
                cur.zoom = inputSnapshot.viewParams.scaleFactor;
                cur.pos[0] = inputSnapshot.cameraPosX;
                cur.pos[1] = inputSnapshot.cameraPosY;
                cur.pos[2] = inputSnapshot.cameraPosZ;
                const bool gliding = g_orbitMotion.resetting();
                if (g_orbitMotion.step(perfStats.deltaTime, cur)) {
                    if (gliding) {
                        OrbitTbFromRotVec(cur.pitch, cur.yaw, cur.roll);
                        g_tbW = cur.roll;
                    } else {
                        OrbitTbRotate(cur.yaw - g_tbU, cur.pitch - g_tbV, 0.0f);
                    }
                    g_tbU = cur.yaw;
                    g_tbV = cur.pitch;
                    inputSnapshot.viewParams.scaleFactor = cur.zoom;
                    inputSnapshot.cameraPosX = cur.pos[0];
                    inputSnapshot.cameraPosY = cur.pos[1];
                    inputSnapshot.cameraPosZ = cur.pos[2];
                    // Coasting/gliding is user motion: auto-orbit's 10 s idle
                    // countdown starts when it settles. An idle reset is not:
                    // it leaves both idle clocks (and the turntable) alone.
                    if (!g_idleGlide) {
                        inputSnapshot.lastInputTimeSec = OrbitNowSec();
                        inputSnapshot.animationActive = false;
                        g_inputState.lastInputTimeSec = inputSnapshot.lastInputTimeSec;
                        g_idlePrevStamp = g_inputState.lastInputTimeSec;
                        g_idleActivitySec = OrbitNowSec();
                        g_idleResetDone = false;
                    }
                    g_inputState.viewParams.scaleFactor = cur.zoom;
                }
                if (!g_orbitMotion.resetting()) g_idleGlide = g_idleKeepYaw = false;
            }
            g_inputState.cameraPosX = inputSnapshot.cameraPosX;
            g_inputState.cameraPosY = inputSnapshot.cameraPosY;
            g_inputState.cameraPosZ = inputSnapshot.cameraPosZ;
            // Pose slerp and auto-orbit mutate yaw/pitch each frame — copy back.
            g_inputState.yaw = inputSnapshot.yaw;
            g_inputState.pitch = inputSnapshot.pitch;
            g_inputState.transitioning = inputSnapshot.transitioning;
            g_inputState.transitionT = inputSnapshot.transitionT;
            g_inputState.animationActive = inputSnapshot.animationActive;
            // Held idle clock (gate above) — persist it, otherwise the shared
            // state keeps the stale timestamp and the countdown never restarts.
            if (orbitSuppressed) {
                g_inputState.lastInputTimeSec = inputSnapshot.lastInputTimeSec;
                g_idlePrevStamp = g_inputState.lastInputTimeSec;   // ours, not the user's
            }
            if (resetRequested) {
                g_inputState.viewParams = inputSnapshot.viewParams;
                // Reset only clears the in-flight transition. The shared
                // UpdateCameraMovement sets animateEnabled=false on Space —
                // restore the current model's auto-rotate choice here (the load
                // rule's default, or the user's M / dock toggle since). That
                // choice is already off under DXR_MODELVIEWER_DETERMINISTIC:
                // loading a scene requests a reset (TryAutoLoadBundledScene), so
                // an unconditional true here restarted the orbit on every launch
                // and no two captures framed the model the same way.
                if (!g_idleGlide)
                    g_inputState.animateEnabled = g_autoRotateChoice.load() && !DeterministicCaptureRequested();
                g_inputState.transitioning = false;
            }
        }

        // Bind the virtual-display rig to a moving/skinned subject: center the
        // convergence plane on the smoothed skeleton centroid so the subject
        // stays framed and at the ZDP as it animates. Position-only — yaw/pitch
        // (orbit) and vHeight (zoom) stay user-driven. No-op for static models
        // (getAnimatedAnchor returns false). Applied to inputSnapshot only, so
        // g_inputState keeps the user's intended pose for when no model is bound.
        //
        // Per-axis pins (P then X/Y/Z; DXR_RECENTER_PIN): a pinned axis tracks the
        // anchor, an unpinned axis returns to the fit centre. The user's WASDEQ
        // offset (cameraPos - fitCentre, applied by UpdateCameraMovement above)
        // adds on top of both, so pinning never disables movement. Default XYZ +
        // zero offset == the historical hard-pin (no behaviour change).
        {
            float anchor[3];
            if (g_fitValid.load() && g_modelRenderer.getAnimatedAnchor(anchor)) {
                for (int i = 0; i < 3; ++i) anchor[i] += g_robustDelta[i];
                const dxr::RecenterPins pins = g_recenter.pins();
                const float offX = inputSnapshot.cameraPosX - g_fitCenter[0];
                const float offY = inputSnapshot.cameraPosY - g_fitCenter[1];
                const float offZ = inputSnapshot.cameraPosZ - g_fitCenter[2];
                inputSnapshot.cameraPosX = (pins.x ? anchor[0] : g_fitCenter[0]) + offX;
                inputSnapshot.cameraPosY = (pins.y ? anchor[1] : g_fitCenter[1]) + offY;
                inputSnapshot.cameraPosZ = (pins.z ? anchor[2] : g_fitCenter[2]) + offZ;
            }
        }

        // Shared poll (common v2.1.0): standard events + XR_DXR_mcp_tools
        // dispatch via xr.mcpToolHandler (installed in RegisterModelViewerMcpTools).
        // The app used to fork this as PollEventsModelViewer solely to swap the
        // MCP handler — the v2.1.0 hook makes that fork unnecessary.
        PollEvents(*xr);

        // #228 Tier 1: drain a spatial-picker result if one arrived this
        // tick. PollEvents wrote the path + result code onto the session
        // manager; we route it through the same QueueSceneLoad path the
        // Win32 GetOpenFileNameA branch uses. The render thread picks the
        // queued path up via g_pendingLoadPath.
        if (xr->filePickerHasResult) {
            xr->filePickerHasResult = false;
            if (xr->filePickerLastResult == XR_FILE_PICKER_RESULT_SUCCESS_DXR &&
                xr->filePickerLastPath[0] != '\0') {
                QueueSceneLoad(hwnd, std::string(xr->filePickerLastPath));
            } else if (xr->filePickerLastResult == XR_FILE_PICKER_RESULT_CANCELLED_DXR) {
                LOG_INFO("[#228] User cancelled spatial picker — no scene load");
            } else {
                // PICKER_FAILED / INVALID_PATH — log and silently drop.
                // Don't auto-fall-back to Win32: the user already cancelled
                // out of the spatial flow, surfacing another dialog would
                // feel like a bug. They can click Load again if needed.
                LOG_WARN("[#228] Spatial picker delivered result=%d (no load)",
                    (int)xr->filePickerLastResult);
            }
        }

        if (xr->sessionRunning) {
            XrFrameState frameState;
            if (BeginFrame(*xr, frameState)) {
                // Sized to runtime's max possible view count (sim_display Quad mode = 4).
                // Active mode's view count drives how many slots are actually filled and submitted.
                XrCompositionLayerProjectionView projectionViews[8] = {};
                // How many of projectionViews[] the projection layer carries this
                // frame. Set in the locate/render block below (which does not survive
                // to the Submit-frame section) and consumed there. ADR-041 (runtime
                // #1612): this is the LOCATED view count, not the active mode's —
                // the render block renders [0, eyeCount) and aliases the inactive
                // tail onto view 0 with DxrAliasInactiveViews. Under
                // PRIMARY_MULTIVIEW_DXR xrEndFrame rejects a shorter layer, which
                // froze the panel on the last 3D frame in 2D mode. 0 until set.
                uint32_t submittedViewCount = 0;
                bool rendered = false;
                // #116 v2 (XR_DXR_depth_budget content-bounds ROI, brief §5):
                // populated inside the LocateViews block below (which does not
                // survive to the Submit-frame section further down — this
                // outer scope does), then consumed at the
                // EndFrameWithWindowSpaceLayers call (frameEndNext).
                XrRect2Df contentBoundsUV{};
                bool haveContentBounds = false;
                // #116 v3 (XR_DXR_depth_budget SPEC_VERSION 3, silhouette content-
                // mask ROI, brief §6): populated after the click-through region
                // (dxr::ClickThroughRegion, g_punch) applies its per-frame coverage
                // further down in the Submit-frame section, then consumed at the
                // same EndFrameWithWindowSpaceLayers call as contentBoundsUV above.
                // maskCells must outlive the xrEndFrame call (XrContentMaskDXR::cells
                // is a pointer, not a copy), so it lives at this frame-outer scope,
                // not inside the block that fills it.
                std::vector<uint8_t> maskCells;
                uint32_t maskW = 0, maskH = 0;
                bool haveContentMask = false;
                // The in-app browser's page, over everything (last), at the window's
                // client size and DPI scale. Laid out BEFORE the projection: its 3D
                // grid is drawn there, in place of the model (render_grid_3d below).
                // While the page is hidden the same HUD draws the viewer chrome
                // (displayxr::ui): the top bar, the dock, More, help, the info panel
                // and the toast, sized in dp at the window's DPI / 96 px per dp.
                // HUD pixels = client pixels (the window thread's chrome_hit).
                XrCompositionLayerWindowSpaceDXR browserLayer = {};
                const uint32_t hudW = g_windowWidth, hudH = g_windowHeight;
                // The chrome draws the toast, except in transparent mode, where
                // the chrome is hidden and the legacy toast layer (which keeps
                // its own chip band in the window region) draws it.
                // Settings > Accessibility > Animation effects off: the setting chip
                // shows and hides without fading (read about once a second).
                {
                    static int s_rmFrames = 0;
                    if (s_rmFrames++ % 60 == 0) {
                        BOOL anim = TRUE;
                        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0))
                            mvbrowser::chrome_reduced_motion(anim == FALSE);
                    }
                }
                bool chromeToast = mvbrowser::available() && !mvbrowser::showing() && !g_transparentBg.load();
                const mvbrowser::ViewerState viewer = BuildViewerState(xr, inputSnapshot, (float)hudW, (float)hudH,
                    perfStats.fps, orbitEnabledByUser, orbitSuppressed, chromeToast);
                std::vector<mvbrowser::ViewerPress> presses;
                const bool browserOn = mvbrowser::render(&browserLayer, hudW, hudH,
                                                         (float)GetDpiForWindow(hwnd) / 96.0f, &viewer, &presses);
                // What was drawn: showing() is only set inside render(), so read
                // right after it, it names this frame's content (page or chrome).
                const bool chromeDrawn = browserOn && !mvbrowser::showing();
                if (!chromeDrawn) chromeToast = false;  // the chrome did not draw it: the toast layer does
                for (const mvbrowser::ViewerPress& press : presses) HandleViewerPress(hwnd, xr, press);

                // Aspect-preserving HUD layer footprint (fixes demo-gs#8).
                // The HUD swapchain has a fixed pixel aspect (hudWidth × hudHeight,
                // sized once at session create). When the workspace tile is
                // resized to a different aspect, the runtime stretches the
                // swapchain per-axis to fit the layer rect — which distorts
                // glyphs and button shapes. Fix: pick layer-rect fractions
                // (layerFracW × layerFracH, in HWND fractions) that match the
                // swapchain aspect so both axes stretch by the same factor
                // (uniform scaling, no distortion). Same pattern as the runtime
                // test apps (test_apps/cube_handle_d3d11_win/main.cpp ~L800).
                // Prefer layerFracH = 1.0 (full window height, keeps the info
                // panel anchored to the window bottom); on extremely tall tiles
                // where that would push layerFracW past 1.0, clamp width and
                // shrink height instead.
                const float hudAR = (hudHeight > 0)
                    ? (float)hudWidth / (float)hudHeight : 1.0f;
                const float windowAR = (windowW > 0 && windowH > 0)
                    ? (float)windowW / (float)windowH : 1.0f;
                float layerFracH = 1.0f;
                float layerFracW = hudAR / windowAR;
                if (layerFracW > 1.0f) {
                    layerFracW = 1.0f;
                    layerFracH = windowAR / hudAR;
                }

                // Hands (XR_EXT_hand_tracking): locate both hands at display time
                // in the view locate space, turn the pinches into orbit deltas and
                // apply them exactly where the mouse drag would — on the shared
                // input state (so the input thread sees them) AND on this frame's
                // snapshot (which the orbit pose below is built from). The joints
                // are physical display metres; the gesture math runs on them
                // untransformed, only the RENDERED hand is rebased further down.
                if (frameState.shouldRender && g_handTracking.enabled()) {
                    g_handTracking.locate(xr->localSpace, frameState.predictedDisplayTime);
                    modelviewer::HandGestureFrame hf;
                    hf.timeSec = HandNowSec();
                    // RIG_LOCAL joints are scaled to the canvas (runtime ADR-034
                    // Amendment 7): undo that for the drag so a window-wide pinch
                    // drag turns the model as far as a screen-wide one. The pinch
                    // itself is hand-relative (palm length), scale-free.
                    hf.lengthScale = (g_handCanvasHeightM > 0.f && xr->displayHeightM > 0.f)
                                         ? xr->displayHeightM / g_handCanvasHeightM
                                         : 1.f;
                    for (int h = 0; h < 2; h++)
                        modelviewer::HandTracking::toGestureSample(g_handTracking.hand(h), hf.hand[h]);
                    if (IsHeadsetSession(xr)) {
                        // Drags are judged against the panel, wherever it stands.
                        for (modelviewer::HandGestureSample& gs : hf.hand) {
                            if (!gs.tracked) continue;
                            for (float* t : {gs.thumbTip, gs.indexTip}) {
                                const XrVector3f q = dxr::HeadsetPointToPanel(g_headsetPanel, {t[0], t[1], t[2]});
                                t[0] = q.x; t[1] = q.y; t[2] = q.z;
                            }
                        }
                    }
                    const modelviewer::HandGestureDelta hg = g_handGestures.update(hf);
                    // DXR_MODELVIEWER_HAND_TRACE=<csv path>: one row per tracked hand
                    // per frame (tip distance, palm, tip radii, pinch state), for
                    // tuning the pinch thresholds against a real tracker.
                    {
                        static FILE* trace = nullptr;
                        static bool traceTried = false;
                        if (!traceTried) {
                            traceTried = true;
                            if (const char* tp = std::getenv("DXR_MODELVIEWER_HAND_TRACE")) {
                                trace = std::fopen(tp, "w");
                                if (trace) std::fprintf(trace, "t,hand,dist_mm,palm_mm,r_thumb_mm,r_index_mm,pinched,double,ax,ay,az\n");
                            }
                        }
                        if (trace) {
                            for (int h = 0; h < 2; h++) {
                                if (!hf.hand[h].tracked) continue;
                                const auto& js = g_handTracking.hand(h);
                                const auto& gs = hf.hand[h];
                                const float ax = gs.indexTip[0] - gs.thumbTip[0], ay = gs.indexTip[1] - gs.thumbTip[1],
                                            az = gs.indexTip[2] - gs.thumbTip[2];
                                const float an = std::sqrt(ax * ax + ay * ay + az * az) + 1.0e-9f;
                                std::fprintf(trace, "%.4f,%d,%.2f,%.2f,%.2f,%.2f,%d,%d,%.2f,%.2f,%.2f\n", hf.timeSec, h,
                                             g_handGestures.tipDistance(h) * 1000.f,
                                             hf.hand[h].palmLengthM * hf.lengthScale * 1000.f,
                                             js.joints[XR_HAND_JOINT_THUMB_TIP_EXT].radius * hf.lengthScale * 1000.f,
                                             js.joints[XR_HAND_JOINT_INDEX_TIP_EXT].radius * hf.lengthScale * 1000.f,
                                             g_handGestures.pinched(h) ? 1 : 0, hg.doublePinch ? 1 : 0, ax / an, ay / an, az / an);
                            }
                            std::fflush(trace);
                        }
                    }
                    // Orbit motion for the hands (docs/orbit-motion.md): a clean
                    // one-hand release may fling, a lost hand never does, a
                    // two-hand gesture catches any coast, a double pinch resets.
                    bool applyHands = hg.any();
                    if (hg.any() || hg.doublePinch || hg.orbitEnd != modelviewer::OrbitEnd::Ongoing) {
                        std::lock_guard<std::mutex> lock(g_inputMutex);
                        const double ht = HandNowSec();
                        const bool handDrag = g_orbitMotion.dragging() &&
                                              g_orbitMotion.dragSource() == modelviewer::OrbitSource::Hand;
                        if (hg.orbitEnd != modelviewer::OrbitEnd::Ongoing) {
                            if (hg.orbitEnd == modelviewer::OrbitEnd::Released) {
                                if (handDrag) {
                                    g_orbitMotion.endDrag(ht, g_tbU, g_tbV);
                                    LogFlingVerdict("pinch");
                                } else {
                                    g_orbitMotion.cancelDrag();
                                }
                            } else if (handDrag || g_orbitMotion.inputSuppressed()) {
                                g_orbitMotion.cancelDrag();
                            }
                        }
                        if (hg.doublePinch) {
                            g_inputState.resetViewRequested = true;   // glides home next frame
                            LOG_INFO("Hands: double pinch -> reset view");
                        }
                        if (hg.oneHandOrbit) {
                            const bool still = g_orbitMotion.dragging() &&
                                               g_orbitMotion.dragSource() == modelviewer::OrbitSource::Hand;
                            if (!still)
                                g_orbitMotion.beginDrag(modelviewer::OrbitSource::Hand, ht, g_tbU, g_tbV);
                        } else if (hg.twoHand && !g_orbitMotion.inputSuppressed()) {
                            if (g_orbitMotion.dragging()) g_orbitMotion.cancelDrag();
                            g_orbitMotion.stop();
                        }
                        // A glide owns the pose until the user grabs anew: a pinch
                        // held through the reset drives nothing (it would only
                        // jitter against the glide).
                        if (g_orbitMotion.resetting()) applyHands = false;
                    }
                    if (applyHands) {
                        std::lock_guard<std::mutex> lock(g_inputMutex);
                        // Trackball: the pinch turns the model in screen space
                        // (the two-hand twist about the view axis included).
                        OrbitTbRotate(hg.yaw, hg.pitch, hg.roll);
                        g_tbU += hg.yaw;
                        g_tbV += hg.pitch;
                        float sf = g_inputState.viewParams.scaleFactor * hg.zoom;
                        if (sf < 0.1f) sf = 0.1f;
                        if (sf > 10.0f) sf = 10.0f;
                        g_inputState.viewParams.scaleFactor = sf;
                        g_inputState.lastInputTimeSec = HandNowSec();   // a pinch is user input: parks auto-orbit
                        g_inputState.animationActive = false;
                        inputSnapshot.viewParams.scaleFactor = sf;
                        if (hg.oneHandOrbit && g_orbitMotion.dragging())
                            g_orbitMotion.dragSample(HandNowSec(), g_tbU, g_tbV);
                    }
                    if (g_handTracking.anyActive() && !g_handsEverSeen) {
                        g_handsEverSeen = true;
                        ToastF("Hands detected - pinch+drag rotates, two-hand pinch zooms/rolls");
                        LOG_INFO("Hands detected: pinch+drag rotates, two-hand pinch zooms/rolls");
                    }
                }

                if (frameState.shouldRender) {
                    if (LocateViews(*xr, frameState.predictedDisplayTime,
                        inputSnapshot.cameraPosX, inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ,
                        inputSnapshot.yaw, inputSnapshot.pitch,
                        inputSnapshot.viewParams)) {

                        XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
                        locateInfo.viewConfigurationType = xr->viewConfigType;
                        locateInfo.displayTime = frameState.predictedDisplayTime;
                        locateInfo.space = xr->localSpace;

                        XrViewState viewState = {XR_TYPE_VIEW_STATE};

                        // Clean +Y-up world camera pose (no Y negation — the ModelRenderer
                        // now flips Vulkan-Y via a negative viewport, not a view/world
                        // reflection; see model_renderer.cpp).
                        // Turntable (common/model_orbit.h): the orbit state — the point
                        // under the display centre, yaw/pitch (+ the two-hand roll),
                        // zoom — is a MODEL transform about its pivot. Under the rig
                        // the pose the runtime sees is a fixed identity at the locate
                        // origin with the fit's vH, so the display plane, convergence,
                        // depth budget and the hand space never move; only the model
                        // does. Without the rig the app-side camera fallback from
                        // LocateViews() above stands, untouched.
                        XrPosef orbitPose;
                        {
                            XMFLOAT4 tb;
                            {
                                std::lock_guard<std::mutex> lock(g_inputMutex);
                                tb = g_orbitTb;
                            }
                            XMVECTOR camOri = XMQuaternionMultiply(
                                XMLoadFloat4(&tb),
                                XMQuaternionRotationRollPitchYaw(inputSnapshot.pitch, inputSnapshot.yaw,
                                                                 g_handRoll));
                            XMFLOAT4 cq;
                            XMStoreFloat4(&cq, camOri);
                            orbitPose.orientation = {cq.x, cq.y, cq.z, cq.w};
                        }
                        orbitPose.position = {inputSnapshot.cameraPosX,
                            inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ};
                        const bool headset = IsHeadsetSession(xr);
                        const bool turntable = headset ||
                            (g_hasViewRigExt && xr->displayWidthM > 0 && xr->displayHeightM > 0);
                        if (turntable) {
                            float sceneXf[16];
                            modelviewer::BuildSceneTransform(sceneXf, orbitPose,
                                                             inputSnapshot.viewParams.scaleFactor,
                                                             ScreenPlaneShiftNow(orbitPose.orientation));
                            // Centre the model in the rect the fit used (display XY only;
                            // common/model_safe_area.h): no offset on the whole window.
                            // --vh pins the framing: none.
                            RECT cr = {};
                            if (g_vhOverride.load(std::memory_order_relaxed) <= 0.0f && GetClientRect(hwnd, &cr) &&
                                cr.right > cr.left && cr.bottom > cr.top) {
                                const modelviewer::SafeArea& sa = g_safeGlide.Update(ViewSafeArea(), perfStats.deltaTime);
                                float dx = 0.0f, dy = 0.0f;
                                modelviewer::SafeOffset(sa, inputSnapshot.viewParams.virtualDisplayHeight,
                                                        (float)(cr.right - cr.left) / (float)(cr.bottom - cr.top), dx, dy);
                                modelviewer::ApplySafeOffset(sceneXf, dx, dy);
                            }
                            g_modelRenderer.setSceneTransform(sceneXf);
                        } else {
                            g_modelRenderer.clearSceneTransform();
                        }
                        // No-rig fallback (camera orbit): the display plane passes
                        // through the camera position, so the screen-plane slide is the
                        // camera moved to pivot + R * (0, 0, -shift): the turntable's
                        // picture in world units (zoom scales the display there, not the
                        // model, so it holds under zoom too).
                        XrPosef cameraPose = turntable ? modelviewer::OrbitRigPose() : orbitPose;
                        if (!turntable) {
                            const float shift = g_screenPlaneShift.load(std::memory_order_relaxed);
                            if (shift != 0.0f) {
                                const XMVECTOR q = XMVectorSet(orbitPose.orientation.x, orbitPose.orientation.y,
                                                               orbitPose.orientation.z, orbitPose.orientation.w);
                                XMFLOAT3 off;
                                XMStoreFloat3(&off, XMVector3Rotate(XMVectorSet(0.0f, 0.0f, -shift, 0.0f), q));
                                cameraPose.position.x += off.x;
                                cameraPose.position.y += off.y;
                                cameraPose.position.z += off.z;
                            }
                        }
                        const float rigVH = turntable
                            ? inputSnapshot.viewParams.virtualDisplayHeight
                            : inputSnapshot.viewParams.virtualDisplayHeight
                                  / inputSnapshot.viewParams.scaleFactor;

                        // XR_DXR_view_rig (#396 W7): chain the display rig so the runtime
                        // owns the off-axis Kooima + window resolve, returning render-ready
                        // XrView{pose, fov}. The raw channel carries display-space eyes for HUD.
                        const bool useRig =
                            g_hasViewRigExt && xr->displayWidthM > 0 && xr->displayHeightM > 0;
                        XrDisplayRigDXR displayRig = {XR_TYPE_DISPLAY_RIG_DXR};
                        XrViewDisplayRawDXR viewRigRaw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
                        if (useRig) {
                            displayRig.pose = cameraPose;
                            displayRig.virtualDisplayHeight = rigVH;
                            displayRig.ipdFactor = inputSnapshot.viewParams.ipdFactor;
                            displayRig.parallaxFactor = inputSnapshot.viewParams.parallaxFactor;
                            displayRig.perspectiveFactor = inputSnapshot.viewParams.perspectiveFactor;
                            locateInfo.next = &displayRig;
                            viewState.next = &viewRigRaw;
                        }

                        // XR_DXR_depth_budget (#116): chain the advisory rear depth
                        // budget beside the view rig's raw channel. Only meaningful
                        // under the rig (ez/vH — the ClipPolicy inputs — come from
                        // RigLocalEyeZ below); a runtime lacking the extension, or an
                        // app that never enabled it, leaves rearBudgetPtr null and
                        // dxr::ResolveClipPlanes falls back to today's rule untouched.
                        XrRearDepthBudgetDXR rearBudget = {};
                        const bool useDepthBudget = g_hasDepthBudgetExt && useRig;
                        if (useDepthBudget) {
                            dxr::ChainRearDepthBudget(viewState, rearBudget);
                        }

                        // Zones-by-default (#63): lazy one-time caps probe, then a
                        // zone-scoped locate — the full-window zone with the rig
                        // chained THROUGH it. Requires the rig (a zone locate
                        // without a rig descriptor has no framing to scope), so
                        // gate on useRig; NULL chain = legacy locate unchanged.
                        {
                            static bool s_zoneTried = false;
                            if (!s_zoneTried && g_hasDisplayZonesExt && useRig) {
                                s_zoneTried = true;
                                dxr::FullWindowZoneInit(g_fwZone, xr->instance, xr->session);
                            }
                            if (useRig) {
                                const XrDisplayZoneDXR* zc = dxr::FullWindowZoneLocateChain(
                                    g_fwZone, windowW, windowH, &displayRig);
                                if (zc != nullptr) locateInfo.next = zc;
                            }
                        }

                        // Over-allocate to the runtime's max possible view_count (sim_display
                        // reports 4 for Quad mode; LeiaSR reports 2). Hardcoding 2 here used
                        // to fail with XR_ERROR_SIZE_INSUFFICIENT under sim_display.
                        uint32_t viewCount = 8;
                        XrView rawViews[8];
                        for (uint32_t i = 0; i < 8; i++) rawViews[i] = {XR_TYPE_VIEW};
                        cursor.chain(locateInfo, viewState);
                        xrLocateViews(xr->session, &locateInfo, &viewState, 8, &viewCount, rawViews);

                        // VR headset: the runtime returned the eyes in the room. Keep
                        // those for the submission (its compositor reprojects with them)
                        // and map a copy into the rig's world, so everything below
                        // renders exactly as it does with the runtime's rig views.
                        XrView roomViews[8];
                        if (headset) {
                            // The headset's own recenter moved the origin of the room.
                            if (xr->localSpaceChangeTime != 0 &&
                                frameState.predictedDisplayTime >= xr->localSpaceChangeTime) {
                                xr->localSpaceChangeTime = 0;
                                g_headsetPlace = true;
                            }
                            // Only from a tracked head: the first frames may have none.
                            const XrViewStateFlags tracked =
                                XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
                            if (g_headsetPlace && viewCount > 0 &&
                                (viewState.viewStateFlags & tracked) == tracked) {
                                XrPosef head = rawViews[0].pose;
                                if (viewCount > 1) {
                                    head.position.x = 0.5f * (head.position.x + rawViews[1].pose.position.x);
                                    head.position.y = 0.5f * (head.position.y + rawViews[1].pose.position.y);
                                    head.position.z = 0.5f * (head.position.z + rawViews[1].pose.position.z);
                                }
                                g_headsetPanel = dxr::PlaceHeadsetPanel(head);
                                g_headsetPlace = false;
                                LOG_INFO("Headset: panel placed at (%.2f, %.2f, %.2f), %.2f m tall",
                                    g_headsetPanel.pose.position.x, g_headsetPanel.pose.position.y,
                                    g_headsetPanel.pose.position.z, g_headsetPanel.heightM);
                            }
                            for (uint32_t i = 0; i < 8; i++) {
                                roomViews[i] = rawViews[i];
                                if (i < viewCount)
                                    rawViews[i] = dxr::HeadsetViewToRig(g_headsetPanel, cameraPose, rigVH, roomViews[i]);
                            }
                        }

                        // A runtime that recognizes the chained struct always overwrites
                        // `type` with XR_TYPE_REAR_DEPTH_BUDGET_DXR — that's how an
                        // untouched ChainRearDepthBudget() zero-init (pre-extension
                        // runtime, or one that ignored the chain) is told apart from a
                        // genuine advisory value (clip_policy.h contract).
                        const XrRearDepthBudgetDXR* rearBudgetPtr =
                            (useDepthBudget && rearBudget.type == XR_TYPE_REAR_DEPTH_BUDGET_DXR)
                                ? &rearBudget : nullptr;

                        // HUD eye readout. Under the rig, rawViews[] carries render-ready
                        // WORLD eyes, so the display-space eyes come from the raw channel
                        // (XrViewDisplayRawDXR); without the rig, the fill from the common
                        // LocateViews call above stands.
                        // The same raw channel carries the canvas the runtime
                        // RESOLVED for this locate — the shell's 3D window tile
                        // under a workspace, this window's client rect
                        // standalone. That, not our own (hidden, creation-size)
                        // window, is the viewport the auto-fit must frame
                        // against; RefitForViewport picks it up next tick.
                        if (useRig) {
                            g_autoFitCanvas.PublishFromRaw(
                                viewRigRaw.canvasSizeMeters.width,
                                viewRigRaw.canvasSizeMeters.height,
                                viewRigRaw.canvasRectPx.extent.width,
                                viewRigRaw.canvasRectPx.extent.height);
                            g_handCanvasHeightM = viewRigRaw.canvasSizeMeters.height;
                        }

                        if (useRig && viewRigRaw.eyeCountOutput > 0) {
                            for (uint32_t v = 0; v < viewRigRaw.eyeCountOutput && v < 8; v++) {
                                xr->eyePositions[v][0] = viewRigRaw.rawEyes[v].x;
                                xr->eyePositions[v][1] = viewRigRaw.rawEyes[v].y;
                                xr->eyePositions[v][2] = viewRigRaw.rawEyes[v].z;
                            }
                        }

                        // Hand mesh for this frame: joints (physical metres, locate
                        // space) -> the model's world through the FIXED rig (display
                        // plane -> canvas -> m2v -> rig pose). Never through the scene
                        // transform: the hands live in the reference space, the model
                        // turns under them.
                        // Preferred (XR_DXR_view_rig spec >= 4): the runtime returns the
                        // joints in the rig frame for the same descriptor the views
                        // used, located AFTER the views (it uses that locate's canvas);
                        // the map is then the identity. HandRigMap is the fallback.
                        if (g_handRenderer.initialized()) {
                            const bool rigScoped = useRig &&
                                g_handTracking.locateRig(xr->localSpace, frameState.predictedDisplayTime, &displayRig);
                            modelviewer::HandRigMap map = rigScoped ? modelviewer::HandRigMap{}
                                : modelviewer::MakeHandRigMap(
                                useRig ? &viewRigRaw : nullptr,
                                xr->displayPixelWidth, xr->displayPixelHeight,
                                xr->displayWidthM, xr->displayHeightM, cameraPose, rigVH);
                            if (headset) {
                                map.displayPlane = g_headsetPanel.pose;
                                map.rig = cameraPose;
                                map.m2v = dxr::HeadsetWorldScale(g_headsetPanel, rigVH);
                                map.identity = false;
                            }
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
                            g_handRenderer.update(hands, perfStats.deltaTime);
                        }

                        bool monoMode = (xr->renderingModeCount > 0 && !xr->renderingModeDisplay3D[xr->currentModeIndex]);

                        // View count for the active rendering mode (1=mono, 2=stereo, 4=quad).
                        // Sized off the runtime's per-mode advertisement so the eye-loop and
                        // per-view buffers (rawEyes / stereoViews / viewMat / projectionViews)
                        // all line up with what xrEndFrame expects.
                        uint32_t activeViewCount = (xr->renderingModeCount > 0)
                            ? xr->renderingModeViewCounts[xr->currentModeIndex] : 2u;
                        if (activeViewCount == 0) activeViewCount = 1u;
                        if (activeViewCount > 8) activeViewCount = 8u;

                        // INV-3.1 clamp. The mode's advertised count is only ONE of the
                        // three bounds; the other two are what xrLocateViews actually
                        // wrote (`viewCount`) and what the session's view configuration
                        // reports (`configViews`, which is what the atlas swapchain was
                        // worst-case-sized for — arraySize is 1, the views are tiles in
                        // image 0, so the tile capacity is the slice bound here).
                        // Submitting past any of them is an xrEndFrame validation
                        // failure every frame; that is exactly what happened before the
                        // PRIMARY_MULTIVIEW_DXR opt-in above (Quad mode advertises 4,
                        // PRIMARY_STEREO reports and accepts 2). Log ONCE per disagreeing
                        // combination — never per frame, and never silently drop to 0.
                        {
                            const uint32_t configCount = xr->configViews.empty()
                                ? activeViewCount : (uint32_t)xr->configViews.size();
                            uint32_t bound = activeViewCount;
                            if (viewCount > 0 && viewCount < bound) bound = viewCount;
                            if (configCount > 0 && configCount < bound) bound = configCount;
                            if (bound < 1) bound = 1;
                            if (bound != activeViewCount) {
                                static uint32_t s_lastClampKey = 0;
                                const uint32_t key = (activeViewCount << 16) | (viewCount << 8) | configCount;
                                if (key != s_lastClampKey) {
                                    s_lastClampKey = key;
                                    LOG_WARN("[INV-3.1] submitted view count clamped %u -> %u "
                                             "(mode=%u located=%u viewConfig=%u, %s)",
                                             activeViewCount, bound, activeViewCount, viewCount,
                                             configCount, DxrViewConfigTypeName(xr->viewConfigType));
                                }
                                activeViewCount = bound;
                            }
                        }
                        const int eyeCount = monoMode ? 1 : (int)activeViewCount;
                        submittedViewCount = (uint32_t)eyeCount;
                        cursor.afterLocate(rawViews, (uint32_t)eyeCount);
                        if (cursorAdopt.endFrame(cursor)) LOG_INFO("%s", cursorAdopt.summary());

                        // Per-view extent driven entirely by the current rendering
                        // mode's view_scale and the live window size. Atlas dims
                        // (cols × renderW, rows × renderH) are what gets written to
                        // the swapchain and snapshotted by the 'I' key. Swapchain
                        // creation sized it for a window that fills the display;
                        // ClampTileToAtlas covers a larger one.
                        // Falls back to the global recommendedViewScale (and 1.0 for
                        // mono) if the runtime didn't advertise per-mode info.
                        float scaleX, scaleY;
                        uint32_t cols, rows;
                        if (xr->renderingModeCount > 0) {
                            uint32_t mode = xr->currentModeIndex;
                            scaleX = xr->renderingModeScaleX[mode];
                            scaleY = xr->renderingModeScaleY[mode];
                            cols   = xr->renderingModeTileColumns[mode] ? xr->renderingModeTileColumns[mode] : 1u;
                            rows   = xr->renderingModeTileRows[mode]    ? xr->renderingModeTileRows[mode]    : 1u;
                        } else if (monoMode) {
                            scaleX = 1.0f; scaleY = 1.0f; cols = 1u; rows = 1u;
                        } else {
                            scaleX = xr->recommendedViewScaleX;
                            scaleY = xr->recommendedViewScaleY;
                            cols = 2u; rows = 1u;  // legacy SBS default
                        }
                        uint32_t renderW = (uint32_t)((double)windowW * scaleX);
                        uint32_t renderH = (uint32_t)((double)windowH * scaleY);
                        if (headset) {
                            // The headset's recommended size (CreateSwapchain made the
                            // image for it), not the desktop window's.
                            renderW = xr->swapchain.width / cols;
                            renderH = xr->swapchain.height / rows;
                        }
                        if (renderW == 0) renderW = 1;
                        if (renderH == 0) renderH = 1;
                        modelviewer::ClampTileToAtlas(renderW, renderH, cols, rows, xr->swapchain.width, xr->swapchain.height);

                        // --- Consume the runtime's render-ready XrView{pose, fov} (#396 W7) ---
                        // The runtime owns the off-axis Kooima (window resolve included —
                        // it tracks resize via GetClientRect runtime-side); the app keeps
                        // only the clip policy (fov is clip-independent). near/far/clipFar
                        // are resolved by dxr::ResolveClipPlanes (#116, XR_DXR_depth_budget)
                        // from ez = RigLocalEyeZ (== the display-space eye Z display3d
                        // resolved) — see the per-eye loop below. The view matrix is the
                        // plain clean-frame mat4_view_from_xr_pose — ModelRenderer owns the
                        // Vulkan Y-down flip via a negative viewport. GL projection → [0,1]
                        // depth remap kept (mesh uses the depth buffer).
                        Display3DView stereoViews[8];
                        float rigClipFar[8] = {0};  // per-eye shader/rasterizer far cull (0 = off)
                        // #127 follow-up: the SAME per-eye frustum with the rear
                        // budget removed (far = ez + 1000·vH). The depth-budget
                        // content mask must describe the silhouette at an
                        // unrestricted budget, and the rasterizer's own NDC z > 1
                        // clip is part of what has to be removed to get it — so
                        // the coverage pass needs its own projection, not just a
                        // fragment shader without a discard. See the comment in
                        // model_renderer.h's coverage block.
                        float rigProjUnclipped[8][16] = {};
                        bool useAppProjection = useRig || headset;
                        if (useAppProjection) {
                            // Mono: collapse the active views to their centroid (pose + fov).
                            // Clamp to the count the runtime actually wrote (macOS clamps
                            // modeViewCount to runtimeViewCount the same way).
                            uint32_t monoN = activeViewCount > viewCount ? viewCount : activeViewCount;
                            XrView srcViews[8];
                            if (monoMode && monoN >= 1) {
                                XrView cv = rawViews[0];
                                XrVector3f c = {0, 0, 0};
                                XrFovf f = {0, 0, 0, 0};
                                for (uint32_t v = 0; v < monoN; v++) {
                                    c.x += rawViews[v].pose.position.x;
                                    c.y += rawViews[v].pose.position.y;
                                    c.z += rawViews[v].pose.position.z;
                                    f.angleLeft  += rawViews[v].fov.angleLeft;
                                    f.angleRight += rawViews[v].fov.angleRight;
                                    f.angleUp    += rawViews[v].fov.angleUp;
                                    f.angleDown  += rawViews[v].fov.angleDown;
                                }
                                float inv = 1.0f / (float)monoN;
                                cv.pose.position = {c.x * inv, c.y * inv, c.z * inv};
                                cv.fov = {f.angleLeft * inv, f.angleRight * inv,
                                          f.angleUp * inv, f.angleDown * inv};
                                srcViews[0] = cv;
                            } else {
                                for (int e = 0; e < eyeCount; e++)
                                    srcViews[e] = rawViews[e < (int)viewCount ? e : 0];
                            }

                            for (int eye = 0; eye < eyeCount; eye++) {
                                const XrView& sv = srcViews[eye];
                                float ez = RigLocalEyeZ(cameraPose, sv.pose.position);
                                // #116: runtime-advised rear depth budget (or the
                                // pre-#116 fallback rule, bit-for-bit, when rearBudgetPtr
                                // is null) resolves near/far for the projection AND the
                                // shader/rasterizer far-cull in one place.
                                dxr::ClipPlanes clip = dxr::ResolveClipPlanes(ez, rigVH,
                                    rearBudgetPtr, g_transparentBg.load(), IsStandaloneSession(xr));
                                if (headset) {
                                    // The viewer can step up to or through the panel, so
                                    // no plane may depend on it.
                                    const dxr::HeadsetClip hc = dxr::HeadsetClipPlanes(g_headsetPanel, rigVH);
                                    clip.near_z = hc.nearZ;
                                    clip.far_z = hc.farZ;
                                    clip.clipFar = 0.0f;
                                }
                                float near_z = clip.near_z;
                                float far_z  = clip.far_z;
                                rigClipFar[eye] = clip.clipFar;
                                mat4_view_from_xr_pose(stereoViews[eye].view_matrix, sv.pose);
                                mat4_from_xr_fov(stereoViews[eye].projection_matrix, sv.fov, near_z, far_z);
                                // GL ([-1,1] clip-z) → Vulkan [0,1] depth for the mesh's depth buffer.
                                convert_projection_gl_to_zero_to_one(stereoViews[eye].projection_matrix);

                                // The unrestricted twin. Derived from the SAME
                                // policy helper rather than hand-writing
                                // "ez + 1000·vH": ResolveClipPlanes with
                                // transparent=false is by definition the
                                // farOffsetVH = 1000 (unrestricted) branch, and
                                // near is budget-independent, so this differs
                                // from the real frustum in the far plane ONLY.
                                dxr::ClipPlanes clipU =
                                    dxr::ResolveClipPlanes(ez, rigVH, nullptr,
                                                           /*transparent=*/false,
                                                           IsStandaloneSession(xr));
                                if (headset) clipU = clip;
                                mat4_from_xr_fov(rigProjUnclipped[eye], sv.fov,
                                                 clipU.near_z, clipU.far_z);
                                convert_projection_gl_to_zero_to_one(rigProjUnclipped[eye]);
                                stereoViews[eye].fov = sv.fov;
                                stereoViews[eye].eye_world = sv.pose.position;
                                stereoViews[eye].orientation = sv.pose.orientation;
                                stereoViews[eye].eye_display = {0.0f, 0.0f, ez};
                                stereoViews[eye].near_z = near_z;
                                stereoViews[eye].far_z = far_z;
                            }
                        }

                        // Double-click focus: center-eye ray through mouse, pick nearest
                        // surface, smoothly re-pose the virtual display to face back
                        // along the ray.
                        if (inputSnapshot.teleportRequested && useRig) {
                            float ndcX = 2.0f * inputSnapshot.teleportMouseX / (float)windowW - 1.0f;
                            float ndcY = -(2.0f * inputSnapshot.teleportMouseY / (float)windowH - 1.0f);

                            // Center-eye pick view reconstructed from the render-ready rig
                            // views: average the active eye poses + fovs into a symmetric
                            // center frustum in the clean +Y-up world frame the model lives
                            // in (no Y flip — the pick ray must match the world, not the
                            // Vulkan raster). GL projection (no [0,1] remap) since the ray
                            // is a full line.
                            XrVector3f cpos = {0, 0, 0};
                            XrFovf cfov = {0, 0, 0, 0};
                            for (int e = 0; e < eyeCount; e++) {
                                cpos.x += stereoViews[e].eye_world.x;
                                cpos.y += stereoViews[e].eye_world.y;
                                cpos.z += stereoViews[e].eye_world.z;
                                cfov.angleLeft  += stereoViews[e].fov.angleLeft;
                                cfov.angleRight += stereoViews[e].fov.angleRight;
                                cfov.angleUp    += stereoViews[e].fov.angleUp;
                                cfov.angleDown  += stereoViews[e].fov.angleDown;
                            }
                            float invE = 1.0f / (float)eyeCount;
                            XrPosef cpose;
                            cpose.position = {cpos.x * invE, cpos.y * invE, cpos.z * invE};
                            cpose.orientation = cameraPose.orientation;
                            cfov = {cfov.angleLeft * invE, cfov.angleRight * invE,
                                    cfov.angleUp * invE, cfov.angleDown * invE};
                            float ez = RigLocalEyeZ(cameraPose, cpose.position);
                            float pickNear = (ez - rigVH > 1.0e-4f) ? (ez - rigVH) : 1.0e-4f;
                            float pickFar = ez + 1000.0f * rigVH;
                            float pickView[16], pickProj[16];
                            mat4_view_from_xr_pose(pickView, cpose);
                            mat4_from_xr_fov(pickProj, cfov, pickNear, pickFar);

                            XrVector3f rayOriginV, rayDirV;
                            display3d_unproject_ndc_to_ray(ndcX, ndcY,
                                pickView, pickProj, &rayOriginV, &rayDirV);

                            float rayOrigin[3] = {rayOriginV.x, rayOriginV.y, rayOriginV.z};
                            float rayDir[3]    = {rayDirV.x,    rayDirV.y,    rayDirV.z};
                            float hitPos[3];
                            std::lock_guard<std::mutex> sceneLock(g_sceneMutex);
                            if (g_modelRenderer.pickSurface(rayOrigin, rayDir, hitPos)) {
                                // Both endpoints stored in the clean +Y-up WORLD frame
                                // (the same frame as inputSnapshot.cameraPosX/Y/Z and the
                                // model) so the slerp interpolates consistently. (#396 W7:
                                // the camera pose is no longer Y-negated/pitch-flipped for
                                // rendering — the renderer flips at the raster stage — so
                                // cameraPose.orientation IS the world orientation.)
                                // The hit is in locate space; the orbit state (the
                                // point under the display centre) lives in MODEL space.
                                float hitModel[3];
                                g_modelRenderer.sceneToModelPoint(hitPos, hitModel);
                                XrPosef fromWorld;
                                fromWorld.orientation = orbitPose.orientation;
                                fromWorld.position = {inputSnapshot.cameraPosX, inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ};
                                XrPosef target;
                                target.position = {hitModel[0], hitModel[1], hitModel[2]};
                                target.orientation = orbitPose.orientation;  // preserve current orientation — translate-only
                                std::lock_guard<std::mutex> inputLock(g_inputMutex);
                                g_inputState.transitionFrom = fromWorld;
                                g_inputState.transitionTo = target;
                                g_inputState.transitionT = 0.0f;
                                g_inputState.transitioning = true;
                                LOG_INFO("Focus on splat (%.3f, %.3f, %.3f)",
                                    hitPos[0], hitPos[1], hitPos[2]);
                            }
                        }

                        rendered = true;
                        // eyeCount already computed above from active mode's view count

                        // Mono center eye
                        XMMATRIX monoViewMatrix, monoProjMatrix;
                        XrPosef monoPose = rawViews[0].pose;
                        if (monoMode) {
                            monoPose.position.x = (rawViews[0].pose.position.x + rawViews[1].pose.position.x) * 0.5f;
                            monoPose.position.y = (rawViews[0].pose.position.y + rawViews[1].pose.position.y) * 0.5f;
                            monoPose.position.z = (rawViews[0].pose.position.z + rawViews[1].pose.position.z) * 0.5f;

                            if (!useAppProjection) {
                                monoProjMatrix = xr->projMatrices[0];
                                XMVECTOR centerLocalPos = XMVectorSet(
                                    monoPose.position.x, monoPose.position.y, monoPose.position.z, 0.0f);
                                XMVECTOR localOri = XMVectorSet(
                                    rawViews[0].pose.orientation.x, rawViews[0].pose.orientation.y,
                                    rawViews[0].pose.orientation.z, rawViews[0].pose.orientation.w);
                                float monoM2vView = 1.0f;
                                if (inputSnapshot.viewParams.virtualDisplayHeight > 0.0f && xr->displayHeightM > 0.0f)
                                    monoM2vView = inputSnapshot.viewParams.virtualDisplayHeight / xr->displayHeightM;
                                float eyeScale = inputSnapshot.viewParams.perspectiveFactor * monoM2vView / inputSnapshot.viewParams.scaleFactor;
                                XMVECTOR playerOri = XMQuaternionRotationRollPitchYaw(
                                    inputSnapshot.pitch, inputSnapshot.yaw, 0);
                                XMVECTOR playerPos = XMVectorSet(
                                    inputSnapshot.cameraPosX, inputSnapshot.cameraPosY,
                                    inputSnapshot.cameraPosZ, 0.0f);
                                XMVECTOR worldPos = XMVector3Rotate(centerLocalPos * eyeScale, playerOri) + playerPos;
                                XMVECTOR worldOri = XMQuaternionMultiply(localOri, playerOri);
                                XMMATRIX rot = XMMatrixTranspose(XMMatrixRotationQuaternion(worldOri));
                                XMFLOAT3 wp;
                                XMStoreFloat3(&wp, worldPos);
                                monoViewMatrix = XMMatrixTranslation(-wp.x, -wp.y, -wp.z) * rot;
                            }
                        }

                        // Foreground-only clip: in transparent mode, cull content behind
                        // the virtual display plane so only popping-out content shows.
                        // Suppressed under the shell's external multi-compositor
                        // (non-controller workspace session, where the per-app
                        // transparent bridge is bypassed). #116: the cull distance itself
                        // now comes from dxr::ResolveClipPlanes (rigClipFar, computed
                        // alongside near/far above) instead of being re-derived here —
                        // one call, one rule, whether or not the runtime advertises
                        // XR_DXR_depth_budget.

                        // Build per-eye view/projection matrices (column-major float[16]).
                        // Sized to the runtime's max view count so Quad mode (4 views) fits.
                        float viewMat[8][16], projMat[8][16];
                        // Same frustum, unrestricted far plane — the coverage
                        // pass's projection (#127 follow-up).
                        float projMatUnclipped[8][16];
                        float clipFar[8] = {0};  // per-eye view-space far cull (0 = off)
                        for (int eye = 0; eye < eyeCount; eye++) {
                            if (useAppProjection) {
                                int srcEye = monoMode ? 0 : eye;
                                memcpy(viewMat[eye], stereoViews[srcEye].view_matrix, sizeof(float) * 16);
                                memcpy(projMat[eye], stereoViews[srcEye].projection_matrix, sizeof(float) * 16);
                                memcpy(projMatUnclipped[eye], rigProjUnclipped[srcEye], sizeof(float) * 16);
                                clipFar[eye] = rigClipFar[srcEye];
                            } else {
                                // Fallback: use DirectXMath mono matrices, store as column-major
                                XMMATRIX v = monoMode ? monoViewMatrix :
                                    XMMatrixLookAtRH(XMLoadFloat3((XMFLOAT3*)&rawViews[eye].pose.position),
                                        XMLoadFloat3((XMFLOAT3*)&rawViews[eye].pose.position) + XMVectorSet(0,0,-1,0),
                                        XMVectorSet(0,1,0,0));
                                XMMATRIX p = monoMode ? monoProjMatrix : xr->projMatrices[0];
                                // XMMatrix is row-major; transpose to get column-major for shader
                                XMMATRIX vT = XMMatrixTranspose(v);
                                XMMATRIX pT = XMMatrixTranspose(p);
                                XMStoreFloat4x4((XMFLOAT4X4*)viewMat[eye], vT);
                                XMStoreFloat4x4((XMFLOAT4X4*)projMat[eye], pT);
                                // No rig, no depth budget, no mask: this leg
                                // never clips, so its unclipped twin is itself.
                                memcpy(projMatUnclipped[eye], projMat[eye], sizeof(float) * 16);
                            }
                        }

                        // #116 v2 (XR_DXR_depth_budget SPEC_VERSION 2, content-bounds
                        // ROI, brief §5): project the cached full-model world-space AABB
                        // — the SAME AABB AutoFit framed against, g_fitCenter ± the
                        // extents cached in ApplyAutoFitForLoadedScene_locked — through
                        // this frame's per-eye view-projection matrices, union over every
                        // eye actually rendered, and hand the canvas-normalised rect to
                        // the EndFrameWithWindowSpaceLayers call below (frameEndNext).
                        // Gated on useAppProjection
                        // (viewMat/projMat are only the GL-convention column-major
                        // matrices content_bounds.h expects in that branch — the
                        // DirectXMath fallback path never populates a rig, so it never
                        // enables the extension either) and on a loaded model
                        // (g_fitValid — no AABB, nothing to project, brief step 3's
                        // "if the model is not loaded, do not chain"). If the projection
                        // fails (a corner behind an eye) ProjectAabbToCanvasBounds already
                        // yields the whole canvas — chained anyway, matching the runtime's
                        // own no-bounds fallback exactly (a no-op, never a regression).
                        if (g_hasDepthBudgetExt && useAppProjection &&
                            g_fitValid.load(std::memory_order_relaxed)) {
                            const float halfW = 0.5f * g_fitExtentW.load(std::memory_order_relaxed);
                            const float halfH = 0.5f * g_fitExtentH.load(std::memory_order_relaxed);
                            const float halfD = 0.5f * g_fitExtentD.load(std::memory_order_relaxed);
                            const float aabbMin[3] = {g_fitCenter[0] - halfW, g_fitCenter[1] - halfH,
                                                       g_fitCenter[2] - halfD};
                            const float aabbMax[3] = {g_fitCenter[0] + halfW, g_fitCenter[1] + halfH,
                                                       g_fitCenter[2] + halfD};

                            // viewProj = proj * view per eye (column-major, matches
                            // mat4_multiply's out=a*b convention — same one
                            // model_renderer.cpp's mat4Mul and content_bounds.h's own
                            // row-0/1/3 dot products assume).
                            float viewProj[8][16];
                            const float* viewProjPtr[8];
                            for (int eye = 0; eye < eyeCount; eye++) {
                                mat4_multiply(viewProj[eye], projMat[eye], viewMat[eye]);
                                viewProjPtr[eye] = viewProj[eye];
                            }
                            dxr::ProjectAabbToCanvasBounds(aabbMin, aabbMax, viewProjPtr,
                                                            (uint32_t)eyeCount, &contentBoundsUV);
                            haveContentBounds = true;
                        }

                        uint32_t imageIndex;
                        if (AcquireSwapchainImage(*xr, imageIndex)) {
                            VkFormat colorFormat = (VkFormat)xr->swapchain.format;

                            bool hasGsScene;
                            {
                                std::lock_guard<std::mutex> lock(g_sceneMutex);
                                hasGsScene = g_modelRenderer.hasModel();
                            }

                            // #127 / runtime#1470: arm the renderer's
                            // coverage-only pass for this frame's views when a
                            // v3 content mask is going to be chained below. It
                            // redraws the model with the far clip absent, so
                            // the mask describes the silhouette AS IT WOULD
                            // RENDER AT UNRESTRICTED BUDGET (spec v4) instead
                            // of the post-clip alpha — which is a function of
                            // the budget the runtime published, and therefore
                            // oscillates against it. There are TWO clips and
                            // both have to go: pbr.frag's discard (removed in
                            // #128) and the rasterizer's own NDC z > 1 cull,
                            // which is why projMatUnclipped is handed to
                            // renderEye alongside the real projection. Armed on
                            // exactly the condition the mask block below chains on, and
                            // armed regardless of whether clipFar is currently
                            // nonzero: a source that switched rasterisation
                            // when the clip engaged would jitter on its own.
                            // The browser's 3D grid, when it is on, fills the atlas
                            // instead of the model (browser_hud.h).
                            const bool gridDrawn = browserOn &&
                                mvbrowser::render_grid_3d((*swapchainVkImages)[imageIndex], colorFormat,
                                                          xr->swapchain.width, xr->swapchain.height, renderW,
                                                          renderH, cols, (uint32_t)eyeCount);
                            if (gridDrawn) haveContentBounds = false;  // the model's ROI, not the grid's
                            const bool wantContentMask = !gridDrawn &&
                                g_hasDepthBudgetExt && g_depthBudgetExtVersion >= 3 &&
                                g_transparentBg.load() && g_borderless.load();
                            g_modelRenderer.beginContentMaskFrame(wantContentMask);

                            if (gridDrawn) {
                                // Drawn.
                            } else if (hasGsScene) {
                                const auto sceneT0 = std::chrono::high_resolution_clock::now();
                                // glTF BLEND: one back-to-front order for every view.
                                {
                                    const float* sortViews[8];
                                    for (int eye = 0; eye < eyeCount && eye < 8; eye++) sortViews[eye] = viewMat[eye];
                                    g_modelRenderer.setBlendSortViews(sortViews, (uint32_t)(eyeCount < 8 ? eyeCount : 8));
                                }
                                for (int eye = 0; eye < eyeCount; eye++) {
                                    // Row-major eye placement in the atlas; for 2×1 SBS
                                    // this is (0, renderW) at row 0; for mono (cols=1)
                                    // it collapses to (0, 0).
                                    uint32_t col = (uint32_t)eye % cols;
                                    uint32_t row = (uint32_t)eye / cols;
                                    uint32_t vpX = col * renderW;
                                    uint32_t vpY = row * renderH;
                                    g_modelRenderer.renderEye(
                                        (*swapchainVkImages)[imageIndex], colorFormat,
                                        xr->swapchain.width, xr->swapchain.height,
                                        vpX, vpY, renderW, renderH,
                                        viewMat[eye], projMat[eye],
                                        g_transparentBg.load(), clipFar[eye],
                                        projMatUnclipped[eye]);
                                }
                                g_sceneMsAccum.store(
                                    g_sceneMsAccum.load(std::memory_order_relaxed) +
                                    std::chrono::duration<double, std::milli>(
                                        std::chrono::high_resolution_clock::now() - sceneT0).count(),
                                    std::memory_order_relaxed);
                                g_sceneMsFrames.fetch_add(1, std::memory_order_relaxed);
                            } else {
                                RenderPlaceholder(vkDevice, graphicsQueue, renderCmdPool,
                                    (*swapchainVkImages)[imageIndex], xr->swapchain.width, xr->swapchain.height);
                            }

                            // 'I' key: snapshot the multi-view atlas the runtime
                            // composes for this session via xrCaptureAtlasDXR
                            // (XR_DXR_atlas_capture, W6 of #396). The runtime owns
                            // the readback — no app-side staging texture. Works for
                            // any multi-view layout the runtime advertises; skipped
                            // for mono (1×1). Filename auto-increments. The prefix
                            // has no ".png"; the runtime appends "_atlas.png".
                            if (g_captureAtlasRequested.exchange(false)) {
                                if (!hasGsScene) {
                                    LOG_WARN("Capture skipped: no model loaded");
                                    // Without this the I key is silently inert —
                                    // no flash, no file, no explanation.
                                    ToastF("Capture skipped - no model loaded");
                                } else if (cols <= 1 && rows <= 1) {
                                    LOG_WARN("Capture skipped: mono (1×1) layout");
                                    ToastF("Capture skipped - mono (1x1) layout");
                                } else if (xr->pfnCaptureAtlasEXT &&
                                           xr->session != XR_NULL_HANDLE) {
                                    std::string sceneName;
                                    {
                                        std::lock_guard<std::mutex> lock(g_sceneMutex);
                                        sceneName = g_loadedFileName;
                                    }
                                    // Strip extension from model filename
                                    // (e.g. "sample.glb" → "sample").
                                    auto dot = sceneName.find_last_of('.');
                                    std::string stem = (dot == std::string::npos)
                                        ? sceneName : sceneName.substr(0, dot);
                                    if (stem.empty()) stem = "scene";
                                    std::string prefix = dxr_capture::MakeCaptureAtlasPrefix(
                                        stem, cols, rows);
                                    XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
                                    info.next = nullptr;
                                    info.stage = XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR;
                                    strncpy_s(info.pathPrefix, prefix.c_str(), _TRUNCATE);
                                    XrResult cr = xr->pfnCaptureAtlasEXT(xr->session, &info, nullptr);
                                    if (XR_SUCCEEDED(cr)) {
                                        LOG_INFO("Atlas capture requested -> %s_atlas.png",
                                                 prefix.c_str());
                                        dxr_capture::PostFlashRequest(hwnd);
                                        // Complements the flash: the flash says
                                        // "something happened", the toast says WHAT
                                        // and, more usefully, WHERE it landed.
                                        ToastF("Captured  %s_atlas.png", prefix.c_str());
                                    } else {
                                        LOG_WARN("xrCaptureAtlasDXR failed: 0x%x", (unsigned)cr);
                                        ToastF("Capture failed (0x%x)", (unsigned)cr);
                                    }
                                } else {
                                    LOG_WARN("Capture skipped: XR_DXR_atlas_capture not available");
                                    ToastF("Capture unavailable - no atlas-capture ext");
                                }
                            }

                            for (int eye = 0; eye < eyeCount; eye++) {
                                uint32_t col = (uint32_t)eye % cols;
                                uint32_t row = (uint32_t)eye / cols;
                                projectionViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                                projectionViews[eye].subImage.swapchain = xr->swapchain.swapchain;
                                projectionViews[eye].subImage.imageRect.offset = {
                                    (int32_t)(col * renderW), (int32_t)(row * renderH)};
                                projectionViews[eye].subImage.imageRect.extent = {
                                    (int32_t)renderW, (int32_t)renderH};
                                projectionViews[eye].subImage.imageArrayIndex = 0;
                                if (headset) {
                                    projectionViews[eye].pose = roomViews[eye].pose;
                                    projectionViews[eye].fov = roomViews[eye].fov;
                                } else if (useRig) {
                                    // Render-ready rig views: submit the per-eye world pose
                                    // (mono = the collapsed centroid) + the rig fov.
                                    int srcEye = monoMode ? 0 : eye;
                                    projectionViews[eye].pose.position = stereoViews[srcEye].eye_world;
                                    projectionViews[eye].pose.orientation = cameraPose.orientation;
                                    projectionViews[eye].fov = stereoViews[srcEye].fov;
                                } else {
                                    projectionViews[eye].pose = monoMode ? monoPose : rawViews[eye].pose;
                                    projectionViews[eye].fov = monoMode ? rawViews[0].fov : rawViews[eye].fov;
                                }
                            }

                            // ADR-041 (runtime #1612): the layer carries EVERY
                            // located view. Only [0, eyeCount) were rendered (1 in
                            // a 2D mode); point the inactive tail at view 0's tile
                            // — the runtime ignores those pixels. Each aliased view
                            // keeps its own located pose/fov.
                            {
                                const uint32_t located = (viewCount < 8u) ? viewCount : 8u;
                                DxrAliasInactiveViews(projectionViews, headset ? roomViews : rawViews, located,
                                                      (uint32_t)eyeCount);
                                if (located > submittedViewCount) submittedViewCount = located;
                            }

                            // #833 punch-through: while Ctrl+T transparent AND
                            // borderless, shape the window from view 0's alpha
                            // (fence-pipelined, ~2-frame lag — no waits). The
                            // toast band stays in-region. Leaving the mode
                            // un-shapes; the framed style returns via
                            // kBorderlessMsg.
                            if (g_transparentBg.load() && g_borderless.load()) {
                                static bool s_punchInit = false;
                                if (!s_punchInit) {
                                    s_punchInit = g_punch.init(vkDevice, physDevice, queueFamilyIndex);
                                }
                                if (s_punchInit) {
                                    // In-region: the live toast band, plus any
                                    // live chrome rects (none while transparent:
                                    // the chrome is hidden then; the union only
                                    // matters for the frames around a toggle).
                                    std::vector<RECT> chrome;
                                    {
                                        // Previous frame's toast band — the region
                                        // lags a couple frames anyway.
                                        std::lock_guard<std::mutex> tb(g_toastBandMtx);
                                        if (g_toastBandLive) chrome.push_back(g_toastBand);
                                    }
                                    for (const auto& r : mvbrowser::chrome_rects()) {
                                        RECT cr;
                                        cr.left = (LONG)std::floor(r[0]);
                                        cr.top = (LONG)std::floor(r[1]);
                                        cr.right = (LONG)std::ceil(r[0] + r[2]);
                                        cr.bottom = (LONG)std::ceil(r[1] + r[3]);
                                        chrome.push_back(cr);
                                    }
                                    const uint32_t nChrome = (uint32_t)chrome.size();
                                    // Union the LAST view's tile too — a view-0-only
                                    // region clips the other views' parallax edges
                                    // once content moves off ZDP.
                                    const uint32_t lastV = (uint32_t)(eyeCount - 1);
                                    g_punch.update(graphicsQueue, (*swapchainVkImages)[imageIndex],
                                                   renderW, renderH, hwnd, windowW, windowH,
                                                   nChrome ? chrome.data() : nullptr, nChrome,
                                                   (lastV % cols) * renderW, (lastV / cols) * renderH,
                                                   eyeCount > 1);

                                    // #116 v3 (XR_DXR_depth_budget SPEC_VERSION 3,
                                    // silhouette content-mask ROI, brief §6), as
                                    // amended by #127 / runtime#1470: reduce the
                                    // frame's silhouette to a small occupancy grid
                                    // here; chained at xrEndFrame below (the
                                    // contentBounds/contentMask block) alongside the
                                    // v2 bounds rect, which stays chained regardless
                                    // as the runtime's own fallback. Gated on
                                    // extensionVersion >= 3: a v2 runtime still
                                    // advertises XR_DXR_depth_budget (rearBudgetPtr
                                    // above stays live) but has neither
                                    // XR_TYPE_CONTENT_MASK_DXR nor the mask precedence
                                    // logic, so chaining one there would just be
                                    // ignored bytes copied for nothing — never chain
                                    // the mask on a v2 runtime.
                                    //
                                    // The source is the RENDERER's unclipped coverage
                                    // pass, NOT g_punch.coverage(). The click-through
                                    // region legitimately wants the post-clip alpha
                                    // (it is a visual clip, and the window must not be
                                    // clickable where nothing is drawn); the budget
                                    // mask must not, because pbr.frag's far discard
                                    // makes that alpha a function of the budget the
                                    // runtime published — mask shrinks when clipped,
                                    // grows when open, and the two drive a ~0.6-1.1 s
                                    // open/close cycle the runtime's dwell/grace
                                    // hysteresis cannot damp (runtime#1470). The two
                                    // artefacts diverge here, deliberately.
                                    if (wantContentMask) {
                                        const uint8_t* cov = g_modelRenderer.contentMaskCoverage();
                                        // Null when no model is loaded, when no view
                                        // has been rendered into the accumulator this
                                        // frame, or when the pass could not be
                                        // created. Chain nothing rather than fall back
                                        // to the clipped alpha: with no mask the
                                        // runtime uses the v2 bounds, which are
                                        // clip-independent by construction — a coarser
                                        // ROI, never an oscillating one.
                                        if (cov != nullptr) {
                                            const uint32_t covW = ModelRenderer::kContentMaskCovW;
                                            const uint32_t covH = ModelRenderer::kContentMaskCovH;
                                            // ~1/4 of the coverage dims, capped to the
                                            // extension's recommended ceiling (finer
                                            // buys nothing — the runtime dilates by its
                                            // own disparity band before measuring).
                                            maskW = (std::max)(1u, (std::min)(covW / 4u,
                                                dxr::kContentMaskRecommendedCells));
                                            maskH = (std::max)(1u, (std::min)(covH / 4u,
                                                dxr::kContentMaskRecommendedCells));
                                            if (dxr::ContentMaskFromCoverage(cov, covW, covH, covW,
                                                    windowW, windowH, nullptr, maskW, maskH, maskCells) &&
                                                dxr::ContentMaskCoverageCells(maskCells) > 0) {
                                                haveContentMask = true;
                                            }
                                        }
                                    }
                                }
                            } else if (g_punch.shaped()) {
                                g_punch.disable(hwnd);
                            }
                            ReleaseSwapchainImage(*xr);
                        } else {
                            rendered = false;
                        }
                    }
                }

                // ── Toast layer ──────────────────────────────────────────────
                // Only built + submitted while a message is live; once it
                // expires the layer is simply absent from the submission.
                //
                // Two shapes, one uploaded image (#63): on a zones frame the
                // chip is a LOCAL2D layer — composited post-weave, so it stays
                // intact over the transparency silhouette in Ctrl+T mode. On
                // the legacy fallback it stays a window-space layer (stamped
                // into the atlas; silhouette-clipped in transparent mode — the
                // pre-#63 behaviour, kept for old runtimes).
                // While the viewer chrome is up (chromeToast, set where it was
                // drawn) the chrome draws the toast above its dock instead, and
                // this layer stays out of the submission.
                XrCompositionLayerWindowSpaceDXR toastLayer = {};
                XrCompositionLayerLocal2DDXR toastLayer2D = {(XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                bool toastLayerReady = false;       // window-space shape valid
                bool toastLayer2DReady = false;     // Local2D shape valid
                {
                    std::wstring toastText;
                    float toastAlpha = 1.0f;
                    {
                        std::lock_guard<std::mutex> tb(g_toastBandMtx);
                        g_toastBandLive = false; // republished below while live
                    }
                    // Not on a VR headset: both toast layers are XR_DXR types.
                    if (!IsHeadsetSession(xr) && !chromeToast && g_toastReady && g_hasToastSwapchain &&
                        g_toast.Snapshot(toastText, toastAlpha)) {
                        // #837 overlay kit: re-rasterize only when the text or the
                        // (quantized, 1/32 steps) fade alpha changes — the fade
                        // re-uploads a handful of times instead of every frame,
                        // and the steady chip costs nothing. Fence, no wait.
                        static dxr::CachedLayerUploader s_toastUp;
                        static bool s_toastUpInit = false;
                        static bool s_toastUploadedOnce = false;
                        if (!s_toastUpInit) {
                            s_toastUpInit = s_toastUp.init(vkDevice, physDevice, queueFamilyIndex,
                                TOAST_TEX_W, TOAST_TEX_H);
                        }
                        const uint32_t alphaQ = (uint32_t)(toastAlpha * 32.0f + 0.5f);
                        uint64_t th = dxr::HashBytes(toastText.data(),
                            toastText.size() * sizeof(wchar_t));
                        th = dxr::HashBytes(&alphaQ, sizeof(alphaQ), th);

                        if (s_toastUpInit && s_toastUp.needsUpload(th)) {
                            uint32_t pitch = 0;
                            const void* px = RenderToastStandalone(g_toastHud, &pitch,
                                toastText, toastAlpha);
                            uint32_t idx = 0;
                            if (px && AcquireWindowSpaceImage(g_toastSwapchain, idx)) {
                                if (s_toastUp.upload(graphicsQueue, g_toastSwapImages[idx].image, px,
                                        pitch, TOAST_TEX_W * 4, TOAST_TEX_H, th)) {
                                    s_toastUploadedOnce = true;
                                }
                                UnmapHud(g_toastHud);
                                ReleaseWindowSpaceImage(g_toastSwapchain);
                            } else if (px) {
                                UnmapHud(g_toastHud);
                            }
                        }

                        if (s_toastUploadedOnce) {
                            const dxr::ToastLayerRect tr = dxr::ComputeToastLayerRect(
                                windowW, windowH, (float)TOAST_TEX_W / (float)TOAST_TEX_H,
                                TOAST_SIZE_FRACTION, TOAST_Y_FRACTION);
                            // #833: publish the chip's client-px band so the
                            // punch-through region keeps it visible — the shape
                            // clips ANY pixel outside the region, including
                            // post-weave Local2D layers (this is not the #63
                            // WSUI-vs-Local2D clipping, which stays fixed).
                            {
                                std::lock_guard<std::mutex> tb(g_toastBandMtx);
                                g_toastBand.left = (LONG)(tr.x * (float)windowW);
                                g_toastBand.top = (LONG)(tr.y * (float)windowH);
                                g_toastBand.right = (LONG)((tr.x + tr.width) * (float)windowW + 1.0f);
                                g_toastBand.bottom = (LONG)((tr.y + tr.height) * (float)windowH + 1.0f);
                                g_toastBandLive = true;
                            }
                            if (g_fwZone.available) {
                                // Local2D takes a PIXEL rect in the window.
                                int32_t rx = (int32_t)(tr.x * (float)windowW + 0.5f);
                                int32_t ry = (int32_t)(tr.y * (float)windowH + 0.5f);
                                int32_t rw = (int32_t)(tr.width  * (float)windowW + 0.5f);
                                int32_t rh = (int32_t)(tr.height * (float)windowH + 0.5f);
                                if (rw < 2) rw = 2;
                                if (rh < 2) rh = 2;
                                toastLayer2D.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                                toastLayer2D.subImage.swapchain = g_toastSwapchain.swapchain;
                                toastLayer2D.subImage.imageRect.offset = {0, 0};
                                toastLayer2D.subImage.imageRect.extent = {(int32_t)TOAST_TEX_W, (int32_t)TOAST_TEX_H};
                                toastLayer2D.subImage.imageArrayIndex = 0;
                                toastLayer2D.rect.offset = {rx, ry};
                                toastLayer2D.rect.extent = {rw, rh};
                                toastLayer2DReady = true;
                            } else {
                                toastLayer.type = (XrStructureType)XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR;
                                toastLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                                toastLayer.subImage.swapchain = g_toastSwapchain.swapchain;
                                toastLayer.subImage.imageRect.offset = {0, 0};
                                toastLayer.subImage.imageRect.extent = {(int32_t)TOAST_TEX_W, (int32_t)TOAST_TEX_H};
                                toastLayer.subImage.imageArrayIndex = 0;
                                toastLayer.x = tr.x;
                                toastLayer.y = tr.y;
                                toastLayer.width = tr.width;
                                toastLayer.height = tr.height;
                                toastLayer.disparity = 0.0f;   // screen depth — UI chrome sits at ZDP
                                toastLayerReady = true;
                            }
                        }
                    }
                }

                // Submit frame. Submit exactly the views the locate/render block
                // wrote into projectionViews[]: the rendered [0, eyeCount) (clamped
                // there to min(active mode, located, view-config/atlas capacity) —
                // INV-3.1) plus the aliased inactive tail up to the located count
                // (ADR-041). Re-deriving it from the mode here is what let a
                // Quad-mode (4-view) submission outrun a 2-view locate. The fallback
                // only covers the (unreachable) case of `rendered` true with
                // nothing recorded.
                uint32_t submitViewCount = submittedViewCount;
                if (submitViewCount == 0) submitViewCount = 1;
                if (submitViewCount > 8) submitViewCount = 8;  // matches projectionViews[8] sizing
                if (rendered) {
                    // The window-space-layers path. The common HUD layer is never
                    // submitted any more (submitHud = false): the Tab info panel is
                    // the viewer chrome's (BuildViewerState). SOURCE_ALPHA on the
                    // projection layer: displayxr::common defaults
                    // projectionLayerFlags to 0, so pass the bit explicitly
                    // (required for the Ctrl+T transparent-background path).
                    // Extra window-space layers: the toast, on the legacy
                    // (non-zones) fallback only.
                    XrCompositionLayerWindowSpaceDXR uiLayers[1] = {};
                    uint32_t uiLayerCount = 0;
                    if (toastLayerReady) uiLayers[uiLayerCount++] = toastLayer;
                    // Zones frame (#63): the same XrDisplayZoneDXR instance the
                    // locate used chains on the projection layer, and the toast
                    // rides as a Local2D extra layer (composited post-weave, on
                    // top of everything). Both are NULL/empty on the legacy
                    // fallback, collapsing to the exact pre-#63 submission.
                    const XrCompositionLayerBaseHeader* extraLayers[2] = {};
                    uint32_t extraLayerCount = 0;
                    if (toastLayer2DReady)
                        extraLayers[extraLayerCount++] = (const XrCompositionLayerBaseHeader*)&toastLayer2D;
                    // The in-app browser's page or the viewer chrome (laid out above),
                    // over everything, last. On a zones frame the chrome (never the
                    // page) goes in as a full-window Local2D layer, the flat
                    // post-weave 2D zone: same swapchain, same image rect, the
                    // window's client pixels as its rect. The page keeps its
                    // window-space shape (its 3D grid shows through it).
                    XrCompositionLayerLocal2DDXR chromeLayer2D = {(XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                    if (browserOn && chromeDrawn && g_fwZone.available && ChromeAsLocal2D()) {
                        chromeLayer2D.layerFlags = browserLayer.layerFlags;
                        chromeLayer2D.subImage = browserLayer.subImage;
                        chromeLayer2D.rect.offset = {0, 0};
                        chromeLayer2D.rect.extent = browserLayer.subImage.imageRect.extent;
                        extraLayers[extraLayerCount++] = (const XrCompositionLayerBaseHeader*)&chromeLayer2D;
                    } else if (browserOn) {
                        extraLayers[extraLayerCount++] = (const XrCompositionLayerBaseHeader*)&browserLayer;
                    }
                    // #116 v2: displayxr-common v2.11.1's EndFrameWithWindowSpaceLayers
                    // gained a trailing frameEndNext param that lands straight on
                    // XrFrameEndInfo::next — build XrContentBoundsDXR here and hand it
                    // the address (no local wrapper needed any more). frameEndNext is
                    // written directly (not chained through an existing fei.next), so
                    // this is built by hand rather than via dxr::ChainContentBounds
                    // (which expects an XrFrameEndInfo& to link onto).
                    // #116 v3: XrContentMaskDXR (haveContentMask, built above from the
                    // click-through region's coverage) chains AHEAD of the bounds rect
                    // — mask.next stays null (nothing else on this sub-chain), bounds
                    // .next points at the mask, and the head handed to frameEndNext is
                    // whichever of the two is actually populated this frame. Bounds
                    // keeps chaining unconditionally whenever haveContentBounds (the
                    // runtime's own fallback: mask -> bounds -> 3D zones -> whole
                    // canvas), so a v2 runtime — or a v3 runtime on a frame with no
                    // mask yet — degrades to exactly today's v2 behaviour.
                    XrContentBoundsDXR contentBounds = {};
                    if (haveContentBounds) {
                        contentBounds.type = (XrStructureType)XR_TYPE_CONTENT_BOUNDS_DXR;
                        contentBounds.next = nullptr;
                        contentBounds.bounds = contentBoundsUV;
                        contentBounds.marginNormalized = 0.0f;
                    }
                    XrContentMaskDXR contentMask = {};
                    if (haveContentMask) {
                        contentMask.type = (XrStructureType)XR_TYPE_CONTENT_MASK_DXR;
                        contentMask.next = nullptr;
                        contentMask.width = maskW;
                        contentMask.height = maskH;
                        contentMask.strideBytes = maskW;
                        contentMask.cells = maskCells.data();
                        contentMask.marginNormalized = 0.0f;
                        if (haveContentBounds) contentBounds.next = &contentMask;
                    }
                    const void* frameEndNext = haveContentBounds
                        ? (const void*)&contentBounds
                        : (haveContentMask ? (const void*)&contentMask : nullptr);
                    const bool ended = EndFrameWithWindowSpaceLayers(*xr, frameState.predictedDisplayTime, projectionViews,
                        0.0f, 0.0f, layerFracW, layerFracH, 0.0f, submitViewCount,
                        uiLayerCount ? uiLayers : nullptr, uiLayerCount,
                        0, 0, -1, -1, /*submitHud=*/false,
                        // A headset shows the image opaque: nothing is behind it.
                        IsHeadsetSession(xr) ? 0 : XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
                        dxr::FullWindowZoneSubmitChain(g_fwZone),
                        extraLayerCount ? extraLayers : nullptr, extraLayerCount,
                        frameEndNext);
                    if (browserOn) mvbrowser::report_frame(ended);  // three failures in a row: browser off
                } else {
                    const XrCompositionLayerBaseHeader* browserHdr =
                        (const XrCompositionLayerBaseHeader*)&browserLayer;
                    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                    endInfo.displayTime = frameState.predictedDisplayTime;
                    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    endInfo.layerCount = browserOn ? 1 : 0;
                    endInfo.layers = browserOn ? &browserHdr : nullptr;
                    const XrResult er = xrEndFrame(xr->session, &endInfo);
                    if (browserOn) {
                        if (er == XR_ERROR_LAYER_INVALID) mvbrowser::disable();
                        else mvbrowser::report_frame(XR_SUCCEEDED(er));
                    }
                }
            }
            // Between frames: a user's model that has settled gets its thumbnail, and the
            // Library makes the missing ones of the models it shows.
            {
                std::lock_guard<std::mutex> lk(g_sceneMutex);
                g_backfill.Tick(g_modelRenderer, g_loads, mvbrowser::showing(), mvbrowser::thumbnail_candidates);
                g_thumbs.Tick(g_modelRenderer);
            }
            if (g_thumbs.TakeWritten()) mvbrowser::thumbnails_changed();
        } else {
            Sleep(100);
        }
    }

    if (renderCmdPool != VK_NULL_HANDLE)
        vkDestroyCommandPool(vkDevice, renderCmdPool, nullptr);

    if (xr->exitRequested && g_running.load()) {
        PostMessage(hwnd, WM_CLOSE, 0, 0);
    }

    LOG_INFO("[RenderThread] Exiting");
}

// Global crash handler
static LONG WINAPI CrashHandler(EXCEPTION_POINTERS* exInfo) {
    const char* excName = "UNKNOWN";
    switch (exInfo->ExceptionRecord->ExceptionCode) {
        case EXCEPTION_ACCESS_VIOLATION:      excName = "ACCESS_VIOLATION"; break;
        case EXCEPTION_STACK_OVERFLOW:        excName = "STACK_OVERFLOW"; break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO:    excName = "INT_DIVIDE_BY_ZERO"; break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:   excName = "ILLEGAL_INSTRUCTION"; break;
        case EXCEPTION_IN_PAGE_ERROR:         excName = "IN_PAGE_ERROR"; break;
        case EXCEPTION_GUARD_PAGE:            excName = "GUARD_PAGE"; break;
    }
    LOG_ERROR("!!! UNHANDLED EXCEPTION: %s (0x%08X) at address 0x%p !!!",
        excName, exInfo->ExceptionRecord->ExceptionCode,
        exInfo->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_CONTINUE_SEARCH;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hPrevInstance;

    (void)lpCmdLine;  // superseded by ParseLaunchArgsFromCommandLine (GetCommandLineW)

    // The undock launch contract (displayxr-common): the legacy positional
    // model path, the --transparent/--rect/--src/--vh flags, and a
    // displayxr-view: protocol URL all land in ONE validated struct, under one
    // security policy shared with the splat viewer. Parsed from
    // GetCommandLineW rather than WinMain's ANSI lpCmdLine, so non-ASCII paths
    // survive. Logging is not up yet — errors/warnings are reported below.
    g_launch = dxr::ParseLaunchArgsFromCommandLine();
    g_undockRect.store(g_launch.hasRect, std::memory_order_relaxed);
    // The model loaders fopen a narrow path, so convert once here (same
    // lossiness the old lpCmdLine trim always had — no worse).
    std::string cliModelPath = dxr::NarrowPathForFopen(g_launch.positionalPath);

    SetUnhandledExceptionFilter(CrashHandler);

    if (!InitializeLogging(APP_NAME)) {
        MessageBox(nullptr, L"Failed to initialize logging", L"Warning", MB_OK | MB_ICONWARNING);
    }

    LOG_INFO("=== DXR Model Viewer (Vulkan) ===");

    // ── Launch contract: report, refuse, route, then configure ───────────
    for (const std::string& w : g_launch.warnings) LOG_WARN("launch: %s", w.c_str());
    // An undocked viewer must run its OWN in-process compositor. A protocol handler
    // inherits the browser's environment (XRT_FORCE_MODE=ipc), which would make this
    // process an IPC client that is not the panel owner: 2D whenever the browser holds
    // the panel, no drag phase-snap. Must run before xrCreateInstance loads the runtime.
    // Inherited IPC routing cannot be overridden in place (the runtime DLL's dynamic CRT
    // snapshots the environment at process start), so re-launch once with a scrubbed
    // block and let the child run. The in-place override below stays as the fallback.
    if (dxr::ReexecWithCleanRuntimeEnvIfNeeded(g_launch)) {
        LOG_WARN("launch: inherited IPC routing -> re-launched with a clean environment; this instance exits");
        ShutdownLogging();
        return 0;
    }
    if (dxr::ForceInProcessRuntimeForUndock(g_launch))
        LOG_WARN("launch: inherited IPC routing overridden -> XRT_FORCE_MODE=native (undock is standalone)");
    if (!g_launch.ok()) {
        for (const std::string& e : g_launch.errors) LOG_ERROR("launch: %s", e.c_str());
        // A protocol launch has no console and no parent reading stderr — the
        // refusal has to be visible, or a page whose URL was rejected sees
        // nothing at all and cannot tell "refused" from "crashed". A CLI
        // launch gets the log plus the exit code.
        if (g_launch.fromProtocol) {
            LaunchDialog(dxr::WideFromUtf8(g_launch.errors.front()).c_str(),
                         L"DXR Model Viewer — launch refused", MB_ICONERROR);
        }
        ShutdownLogging();
        return 2;
    }
    LOG_INFO("launch: transparent=%d rect=%s(%d,%d %dx%d) vh=%s(%.4f) src='%s' kind=%d "
             "type='%s' title='%s' protocol=%d max-bytes=%llu no-cache=%d dpr=%s(%.3f)",
             (int)g_launch.transparent, g_launch.hasRect ? "yes" : "no",
             g_launch.rectX, g_launch.rectY, g_launch.rectW, g_launch.rectH,
             g_launch.hasVh ? "yes" : "no", g_launch.vh,
             g_launch.src.c_str(), (int)g_launch.srcKind,
             g_launch.type.c_str(), g_launch.title.c_str(), (int)g_launch.fromProtocol,
             (unsigned long long)g_launch.maxBytes, (int)g_launch.noCache,
             g_launch.hasDpr ? "yes" : "no", g_launch.dpr);
    if (!g_launch.positionalPath.empty())
        LOG_INFO("launch: positional model path '%s'", cliModelPath.c_str());

    // Self-register the displayxr-view: scheme on EVERY launch, protocol or
    // not. HKCU, because the installers run elevated and an HKCU write there
    // lands in the elevating admin's hive. Idempotent, and it leaves a LIVE
    // sibling that owns the scheme alone (type forwarding covers that).
    {
        const bool reg = dxr::EnsureViewProtocolRegistered(dxr::ThisExePath(),
                                                           L"DXR Model Viewer");
        LOG_INFO("displayxr-view: protocol association %s", reg ? "OK" : "FAILED");
    }

    if (g_launch.fromProtocol) {
        // (a) Not our type — one scheme serves every viewer, so hand the
        //     IDENTICAL URL to the sibling that owns this asset kind. One
        //     scheme is what makes the browser ask the user only once.
        if (!g_launch.type.empty() && g_launch.type != "model") {
            const std::wstring sibling =
                dxr::FindSiblingViewer(L"GaussianSplat", L"gaussian_splatting_handle_vk_win.exe");
            if (sibling.empty()) {
                LOG_ERROR("launch: type='%s' is not ours and no sibling viewer is installed",
                          g_launch.type.c_str());
                LaunchDialog(
                            L"This link opens a Gaussian splat scene.\n\n"
                            L"Please install the DisplayXR Gaussian Splat viewer to open it.",
                            L"DXR Model Viewer", MB_ICONINFORMATION);
                ShutdownLogging();
                return 3;
            }
            const bool launched =
                dxr::LaunchViewerWithUrl(sibling, dxr::WideFromUtf8(g_launch.protocolUrl));
            LOG_INFO("launch: forwarded type='%s' to %ls (%s)", g_launch.type.c_str(),
                     sibling.c_str(), launched ? "OK" : "FAILED");
            if (!launched) {
                LaunchDialog(L"Could not start the DisplayXR Gaussian Splat viewer.",
                             L"DXR Model Viewer", MB_ICONERROR);
                ShutdownLogging();
                return 3;
            }
            ShutdownLogging();
            return 0;
        }

        // (b) Single instance: a second undock of the same viewer moves and
        //     re-points the window that is already floating instead of
        //     stacking another one over the desktop.
        g_singleInstanceMutex = dxr::AcquireSingleInstanceOrForward(
            L"Local\\DisplayXR.ModelViewer.Undock", WINDOW_CLASS, g_launch.protocolUrl);
        if (!g_singleInstanceMutex) {
            LOG_INFO("launch: handed the URL to the running instance — exiting");
            ShutdownLogging();
            return 0;
        }
    }

    // Transparent/borderless/topmost FROM FRAME 0 (transparency rule 2: never
    // change window styles while shaped). These are stores rather than atomic
    // initialisers because g_launch does not exist until this function runs;
    // nothing reads either flag before here. Ctrl+T remains the live toggle.
    if (g_launch.transparent) {
        g_transparentBg.store(true);
        g_borderless.store(true);
        LOG_INFO("launch: --transparent — creating the window borderless + topmost");
    }
    // --title is a SUFFIX. The base title is load-bearing for the repo's
    // AppActivate capture workflow, so it never gets replaced.
    g_windowTitle = WINDOW_TITLE;
    if (!g_launch.title.empty()) {
        g_windowTitle += L" - " + dxr::WideFromUtf8(g_launch.title);
    }
    if (g_launch.hasVh) {
        g_vhOverride.store(g_launch.vh, std::memory_order_relaxed);
        LOG_INFO("launch: --vh=%.4f m pins the virtual display height (auto-fit will not "
                 "re-derive it)", g_launch.vh);
    }
    // Both are load-time framing inputs; the first fit runs later in this
    // function (bundled auto-load) or off the --src download, and reads them.
    ApplyLaunchPoseAndMargin(g_launch, "launch");
    // --src=<local path> is just another way to say the positional path.
    // --src=<url> suppresses the bundled auto-load: the download replaces it,
    // and auto-loading the helmet first would flash a model the caller never
    // asked for over the desktop.
    bool suppressAutoLoad = false;
    if (g_launch.srcKind == dxr::LaunchSrcKind::LocalPath) {
        cliModelPath = dxr::NarrowPathForFopen(g_launch.src);
        LOG_INFO("launch: --src local path '%s'", cliModelPath.c_str());
    } else if (g_launch.srcKind == dxr::LaunchSrcKind::Url) {
        suppressAutoLoad = true;
        cliModelPath.clear();
    }

    // Dynamic-recenter pins: default hard-pin X+Y+Z (modelviewer's historical
    // behaviour); DXR_RECENTER_PIN=XYZ|XY|Z|- overrides for headless testing.
    g_recenter.init(/*x=*/true, /*y=*/true, /*z=*/true);

    // Add DisplayXR to DLL search path
    {
        HKEY hKey;
        char installPath[MAX_PATH] = {0};
        DWORD pathSize = sizeof(installPath);
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "Software\\DisplayXR\\Runtime", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            if (RegQueryValueExA(hKey, "InstallPath", nullptr, nullptr, (LPBYTE)installPath, &pathSize) == ERROR_SUCCESS) {
                LOG_INFO("Adding DisplayXR install path to DLL search: %s", installPath);
                SetDllDirectoryA(installPath);
            }
            RegCloseKey(hKey);
        }
    }

    // Initialize OpenXR BEFORE creating the window, so the window can be
    // created directly at the 3D panel's desktop position (INV-1.3,
    // XrDisplayDesktopPositionDXR, runtime#715). Nothing in the OpenXR /
    // Vulkan init below needs the HWND until CreateSession.
    XrSessionManager xr = {};
    g_xr = &xr;
    if (!InitializeOpenXR(xr)) {
        LOG_ERROR("OpenXR initialization failed");
        g_xr = nullptr;
        ShutdownLogging();
        return 1;
    }

    // Placement. Default: the panel's top-left at the historical 1280x720
    // (INV-1.3). With --rect: exactly the rect the caller measured, in physical
    // virtual-screen pixels — this exe is PerMonitorV2
    // (model_viewer_openxr_ext_vk.manifest), so no DPI scaling is applied to
    // what it was handed.
    int32_t winX = g_displayDesktopLeft;
    int32_t winY = g_displayDesktopTop;
    int32_t winW = (int32_t)g_windowWidth;
    int32_t winH = (int32_t)g_windowHeight;
    if (g_launch.hasRect) {
        winX = g_launch.rectX;
        winY = g_launch.rectY;
        winW = g_launch.rectW;
        winH = g_launch.rectH;
        LOG_INFO("Undock rect requested: (%d,%d %dx%d)%s%.3f", winX, winY, winW, winH,
                 g_launch.hasDpr ? "  dpr=" : "  dpr=n/a ", g_launch.hasDpr ? g_launch.dpr : 0.0f);
        ClampRectIntoPanel(winX, winY, winW, winH);
        g_windowWidth = (UINT)winW;
        g_windowHeight = (UINT)winH;
    }
    LOG_INFO("Undock rect final: (%d,%d %dx%d) panel-confirmed=%d panel-rect=(%d,%d %dx%d)",
             winX, winY, winW, winH, (int)g_displayPanelConfirmed,
             g_displayDesktopRect.offset.x, g_displayDesktopRect.offset.y,
             g_displayDesktopRect.extent.width, g_displayDesktopRect.extent.height);

    HWND hwnd = CreateAppWindow(hInstance, winW, winH, winX, winY, g_launch.transparent);
    if (!hwnd) {
        LOG_ERROR("Failed to create window");
        CleanupOpenXR(xr);
        g_xr = nullptr;
        ShutdownLogging();
        return 1;
    }
    // Publish for GetAutoFitViewportPx — the bundled scene auto-loads further
    // down in init, before the message loop, and its framing needs the real
    // client rect.
    g_appHwnd = hwnd;

    // Try to load sim_display_set_output_mode
    {
        HMODULE rtModule = GetModuleHandleA("openxr_displayxr.dll");
        if (!rtModule) rtModule = GetModuleHandleA("openxr_displayxr");
        if (rtModule) {
            g_pfnSetOutputMode = (PFN_sim_display_set_output_mode)GetProcAddress(rtModule, "sim_display_set_output_mode");
        }
        LOG_INFO("sim_display output mode: %s", g_pfnSetOutputMode ? "available" : "not available");
    }

    // Get Vulkan graphics requirements
    if (!GetVulkanGraphicsRequirements(xr)) {
        LOG_ERROR("Failed to get Vulkan graphics requirements");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create Vulkan instance
    VkInstance vkInstance = VK_NULL_HANDLE;
    if (!CreateVulkanInstance(xr, vkInstance)) {
        LOG_ERROR("Vulkan instance creation failed");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Get physical device
    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    if (!GetVulkanPhysicalDevice(xr, vkInstance, physDevice)) {
        LOG_ERROR("Failed to get Vulkan physical device");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Find graphics queue family
    uint32_t queueFamilyIndex = 0;
    if (!FindGraphicsQueueFamily(physDevice, queueFamilyIndex)) {
        LOG_ERROR("No graphics queue family found");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create logical device
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    if (!CreateVulkanDevice(xr, physDevice, queueFamilyIndex, vkDevice, graphicsQueue)) {
        LOG_ERROR("Vulkan device creation failed");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create session
    if (!CreateSession(xr, vkInstance, physDevice, vkDevice, queueFamilyIndex, 0, hwnd)) {
        LOG_ERROR("OpenXR session creation failed");
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // XR_DXR_mcp_tools (#47): declare appId "modelviewer" + register the base
    // agent tools now that the session exists. Runs on the main thread before
    // the render thread spawns and before the bundled scene auto-loads, so the
    // animation tools sync correctly. No-op when the extension / MCP capability
    // is unavailable.
    RegisterModelViewerMcpTools(xr);

    if (!CreateSpaces(xr)) {
        LOG_ERROR("Reference space creation failed");
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        ShutdownLogging();
        return 1;
    }

    if (!CreateSwapchain(xr)) {
        LOG_ERROR("Swapchain creation failed");
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        ShutdownLogging();
        return 1;
    }

    // Enumerate Vulkan swapchain images
    std::vector<XrSwapchainImageVulkanKHR> swapchainImages;
    {
        uint32_t count = xr.swapchain.imageCount;
        swapchainImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
            (XrSwapchainImageBaseHeader*)swapchainImages.data());
        LOG_INFO("Enumerated %u Vulkan swapchain images", count);

        // Extract VkImage handles for render thread access
    }
    std::vector<VkImage> swapchainVkImages(swapchainImages.size());
    for (uint32_t i = 0; i < (uint32_t)swapchainImages.size(); i++) {
        swapchainVkImages[i] = swapchainImages[i].image;
    }

    // Initialize model renderer with the OpenXR Vulkan device
    {
        uint32_t renderW = xr.swapchain.width;   // Full width — mono uses entire swapchain
        uint32_t renderH = xr.swapchain.height;
        if (!g_modelRenderer.init(vkInstance, physDevice, vkDevice, graphicsQueue,
                               queueFamilyIndex, renderW, renderH)) {
            LOG_WARN("model renderer init failed - scene rendering will not be available");
        } else {
            // Hand tracking: trackers on the session (inert without a provider)
            // and the hand mesh pipeline against the renderer's own render pass,
            // so the overlay hook draws it inside every view's tile after the
            // opaque model. Render-thread objects, created before it starts.
            g_handTracking.init(xr.instance, xr.systemId, xr.session, g_hasHandTrackingExt);
            g_handTracking.setViewRigSpecVersion(g_hasViewRigExt ? g_viewRigSpecVersion : 0);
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
            // Environment first: setEnvironment rebakes the IBL cubes, so doing
            // it before the model means frame one is already lit correctly.
            {
                modelviewer::OrbitMotionConfig ocfg;
                ocfg.applyEnvironment();
                if (const char* e = std::getenv("DXR_MODELVIEWER_IDLE_RESET_S")) {
                    g_idleResetAfterS = std::atof(e);
                    LOG_INFO("orbit: DXR_MODELVIEWER_IDLE_RESET_S -> %.1f s%s", g_idleResetAfterS,
                             g_idleResetAfterS > 0.0 ? "" : " (off)");
                }
                std::lock_guard<std::mutex> lock(g_inputMutex);
                g_orbitMotion.setConfig(ocfg);
                g_orbitMotion.setPitchLimit(0.0f);   // free pitch: tumbles through the poles
            }
            if (DeterministicCaptureRequested()) {
                g_inputState.animateEnabled = false;
                LOG_INFO("Deterministic capture: auto-orbit disabled (DXR_MODELVIEWER_DETERMINISTIC)");
            }
            // --env= / protocol env= -> lighting mode (common v2.9.5).
            //
            // A PROTOCOL launch is by definition an undock from a storefront
            // page, so the default is whatever that page's SDK lights a tile
            // with when the page says nothing - and that is now Room (three.js
            // RoomEnvironment through a PMREM), not the three-point studio rig
            // it used to be. A page that still lights with the rig says so
            // explicitly with env=studio, which is why following the SDK's
            // default here is safe: the only launches this changes are the ones
            // that named no environment at all, and those are exactly the ones
            // the page renders as room. A plain desktop launch keeps Sky, this
            // viewer's own look. DXR_MODELVIEWER_LIGHTING (pinned by the renderer
            // at init) replaces both defaults; an explicit --env always wins.
            {
                ModelRenderer::LightingMode lm =
                    g_launch.fromProtocol ? ModelRenderer::LightingMode::Room
                                          : ModelRenderer::LightingMode::Sky;
                g_modelRenderer.lightingPinned(lm);
                if (!g_launch.env.empty() &&
                    !ModelRenderer::parseLightingMode(g_launch.env, lm)) {
                    LOG_WARN("launch: env='%s' is not a lighting mode this viewer "
                             "knows (studio|sky|room|none) - ignored", g_launch.env.c_str());
                }
                g_modelRenderer.setLightingMode(lm);
                LOG_INFO("Lighting: %s (env='%s', protocol=%d), MSAA %ux",
                         g_modelRenderer.lightingModeName(),
                         g_launch.env.c_str(), (int)g_launch.fromProtocol,
                         g_modelRenderer.sampleCount());
            }
            // Environment first: setEnvironment rebakes the IBL cubes.
            TryAutoLoadBundledEnvironment();
            // Thumbnails on first open, in the browser's state folder (on even with the
            // browser off, so the Library has them when it is back). DXR_MODELVIEWER_THUMBS=0
            // turns them off; deterministic captures never make one.
            g_thumbs.Init(mvbrowser::DesktopPlaces::ThumbnailDirFor(), mvbrowser::ThumbnailsEnabledByEnv());
            g_backfill.Init(g_thumbs, mvbrowser::BackfillLimitsDesktop());
            if (suppressAutoLoad) {
                LOG_INFO("--src is a URL — skipping the bundled auto-load; the download "
                         "below supplies the scene");
            } else {
                TryAutoLoadBundledScene(cliModelPath);
            }
        }
    }

    // Initialize HUD renderer
    uint32_t hudWidth = (uint32_t)(xr.swapchain.width * HUD_WIDTH_FRACTION);
    uint32_t hudHeight = (uint32_t)(xr.swapchain.height * HUD_HEIGHT_FRACTION);

    HudRenderer hudRenderer = {};
    uint32_t hudFontBaseHeight = (uint32_t)(xr.swapchain.height * HUD_FONT_BASE_FRACTION);
    bool hudOk = InitializeHudRenderer(hudRenderer, hudWidth, hudHeight, hudFontBaseHeight);
    if (!hudOk) {
        LOG_WARN("HUD renderer init failed - HUD will not be displayed");
    }

    // Create HUD swapchain
    std::vector<XrSwapchainImageVulkanKHR> hudSwapImages;
    if (hudOk) {
        if (CreateHudSwapchain(xr, hudWidth, hudHeight)) {
            uint32_t count = xr.hudSwapchain.imageCount;
            hudSwapImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
            xrEnumerateSwapchainImages(xr.hudSwapchain.swapchain, count, &count,
                (XrSwapchainImageBaseHeader*)hudSwapImages.data());
            LOG_INFO("HUD swapchain: enumerated %u Vulkan images", count);
        } else {
            LOG_WARN("HUD swapchain creation failed - HUD will not be displayed");
            hudOk = false;
        }
    }

    // Create HUD staging buffer
    VkBuffer hudStagingBuffer = VK_NULL_HANDLE;
    VkDeviceMemory hudStagingMemory = VK_NULL_HANDLE;
    void* hudStagingMapped = nullptr;
    VkCommandPool hudCmdPool = VK_NULL_HANDLE;

    if (hudOk) {
        VkBufferCreateInfo bufInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufInfo.size = (VkDeviceSize)hudWidth * hudHeight * 4;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (vkCreateBuffer(vkDevice, &bufInfo, nullptr, &hudStagingBuffer) != VK_SUCCESS) {
            LOG_WARN("Failed to create HUD staging buffer");
            hudOk = false;
        }

        if (hudOk) {
            VkMemoryRequirements memReqs;
            vkGetBufferMemoryRequirements(vkDevice, hudStagingBuffer, &memReqs);

            VkPhysicalDeviceMemoryProperties memProps;
            vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);

            uint32_t memTypeIndex = UINT32_MAX;
            for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
                if ((memReqs.memoryTypeBits & (1 << i)) &&
                    (memProps.memoryTypes[i].propertyFlags &
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                    memTypeIndex = i;
                    break;
                }
            }

            if (memTypeIndex == UINT32_MAX) {
                LOG_WARN("No suitable memory type for HUD staging buffer");
                hudOk = false;
            } else {
                VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                allocInfo.allocationSize = memReqs.size;
                allocInfo.memoryTypeIndex = memTypeIndex;
                vkAllocateMemory(vkDevice, &allocInfo, nullptr, &hudStagingMemory);
                vkBindBufferMemory(vkDevice, hudStagingBuffer, hudStagingMemory, 0);
                vkMapMemory(vkDevice, hudStagingMemory, 0, bufInfo.size, 0, &hudStagingMapped);
            }
        }

        if (hudOk) {
            VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolInfo.queueFamilyIndex = queueFamilyIndex;
            if (vkCreateCommandPool(vkDevice, &poolInfo, nullptr, &hudCmdPool) != VK_SUCCESS) {
                LOG_WARN("Failed to create HUD command pool");
                hudOk = false;
            }
        }

        if (hudOk) {
            LOG_INFO("HUD Vulkan resources created (%ux%u)", hudWidth, hudHeight);
        }
    }

    // ── Toast window-space layer resources ───────────────────────────────────
    // Own swapchain + text renderer + staging + cmd pool, sized to the chip: the
    // toast whenever the viewer chrome is not drawing it. Failure is non-fatal:
    // without it that toast simply doesn't draw.
    if (hudOk && xr.hasHudSwapchain) {
        if (InitializeHudRenderer(g_toastHud, TOAST_TEX_W, TOAST_TEX_H, TOAST_FONT_BASE) &&
            CreateWindowSpaceSwapchain(xr, g_toastSwapchain, TOAST_TEX_W, TOAST_TEX_H)) {
            g_hasToastSwapchain = true;
            uint32_t c = g_toastSwapchain.imageCount;
            g_toastSwapImages.resize(c, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
            xrEnumerateSwapchainImages(g_toastSwapchain.swapchain, c, &c,
                (XrSwapchainImageBaseHeader*)g_toastSwapImages.data());

            VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = (VkDeviceSize)TOAST_TEX_W * TOAST_TEX_H * 4;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            bool ok = vkCreateBuffer(vkDevice, &bi, nullptr, &g_toastStaging) == VK_SUCCESS;
            if (ok) {
                VkMemoryRequirements mr; vkGetBufferMemoryRequirements(vkDevice, g_toastStaging, &mr);
                VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(physDevice, &mp);
                uint32_t mt = UINT32_MAX;
                for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
                    if ((mr.memoryTypeBits & (1u << i)) &&
                        (mp.memoryTypes[i].propertyFlags &
                         (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                         (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { mt = i; break; }
                if (mt != UINT32_MAX) {
                    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                    ai.allocationSize = mr.size; ai.memoryTypeIndex = mt;
                    vkAllocateMemory(vkDevice, &ai, nullptr, &g_toastStagingMem);
                    vkBindBufferMemory(vkDevice, g_toastStaging, g_toastStagingMem, 0);
                    vkMapMemory(vkDevice, g_toastStagingMem, 0, bi.size, 0, &g_toastStagingMapped);
                } else ok = false;
            }
            if (ok) {
                VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                pci.queueFamilyIndex = queueFamilyIndex;
                ok = vkCreateCommandPool(vkDevice, &pci, nullptr, &g_toastCmdPool) == VK_SUCCESS;
            }
            g_toastReady = ok;
            LOG_INFO("Toast layer resources %s", ok ? "created" : "FAILED");
        } else {
            LOG_WARN("Toast layer init failed — toasts will not show");
        }
    }

    // Undocking must not steal focus from whatever spawned us — the browser
    // tab stays active while the model appears beside it. SW_SHOWNOACTIVATE
    // shows without activating; the window is already WS_VISIBLE|WS_EX_TOPMOST
    // from creation, so it is on top without being foreground.
    if (g_launch.transparent) {
        // Twice on purpose: the FIRST ShowWindow of a process started with
        // SW_SHOWDEFAULT is overridden by the launcher's STARTUPINFO, which
        // would activate the window and defeat the whole point. The second
        // call is the one that is honoured verbatim.
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    } else {
        ShowWindow(hwnd, nCmdShow);
    }
    UpdateWindow(hwnd);

    // --src=<url>: start the download now that the toast layer exists, so the
    // progress chip has somewhere to land. Detached worker; the loaded path
    // crosses back through the render thread's load queue.
    if (g_launch.srcKind == dxr::LaunchSrcKind::Url) {
        StartSrcFetch(hwnd, g_launch.src, g_launch.fromProtocol, g_launch.maxBytes,
                      g_launch.noCache);
    }

    LOG_INFO("");
    LOG_INFO("=== Entering main loop ===");
    LOG_INFO("Controls: WASDEQ=Move  LMB-drag=Rotate  Scroll=Zoom  DblClick=Focus");
    LOG_INFO("          -/= Depth  Space=Reset  M=Auto-Orbit  Ctrl+Shift+3=2D/3D");
    LOG_INFO("          L=Load  Tab=HUD  F11=Fullscreen  ESC=Quit");
    LOG_INFO("");

    g_inputState.viewParams.virtualDisplayHeight = kFallbackVirtualDisplayHeightM;
    g_inputState.renderingModeCount = xr.renderingModeCount;
    // Adopt the display's active mode rather than forcing mode 1, so a 4-view
    // Quad display renders 4 tiles instead of a hard-coded 2. Gated on that mode
    // being 3D: a display commonly reports its 2D mode active at startup (it
    // stays 2D until something asks for 3D), and adopting it verbatim opens this
    // 3D demo in mono — verified on macOS as a 1-tile atlas where the build
    // before produced 2. Falls back to mode 1 (first 3D mode) otherwise. The
    // main loop's dispatch re-asserts it; the runtime event keeps it current.
    const bool activeIs3D =
        xr.currentModeIndex < xr.renderingModeCount &&
        xr.renderingModeDisplay3D[xr.currentModeIndex];
    g_inputState.absoluteRenderingModeRequested =
        activeIs3D ? (int)xr.currentModeIndex : 1;
    g_inputState.hudVisible = false;     // hidden by default; toggle with Tab
    // Auto-orbit on after 10 s idle — unless a deterministic capture asked for it
    // off. This runs AFTER the renderer-init block that honours
    // DXR_MODELVIEWER_DETERMINISTIC, so an unconditional true here silently undid
    // the pin and every capture came out at a different rotation.
    // Auto-rotate follows the loaded model (g_autoRotateChoice, set at load by
    // the common/model_auto_rotate.h rule: off for an animated model).
    g_inputState.animateEnabled = g_autoRotateChoice.load() && !DeterministicCaptureRequested();
    {
        using namespace std::chrono;
        g_inputState.lastInputTimeSec = (double)duration_cast<microseconds>(
            high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
    }

    // The in-app model browser (non-fatal: without it Open is today's dialog).
    // Made on its first show, at the window's size, on the render thread; lists
    // on its own thread. DXR_MODELVIEWER_BROWSER=0 turns it off; =open shows it
    // at start, =model never. While it is hidden the same HUD draws the viewer
    // chrome (BuildViewerState).
    {
        char browserEnv[16] = {};
        GetEnvironmentVariableA("DXR_MODELVIEWER_BROWSER", browserEnv, sizeof(browserEnv));
        if (browserEnv[0] == '0') {
            LOG_INFO("In-app browser off (DXR_MODELVIEWER_BROWSER=0)");
        } else {
            char exePath[MAX_PATH] = {0};
            std::string exeDir;
            if (GetModuleFileNameA(nullptr, exePath, MAX_PATH)) {
                char* slash = strrchr(exePath, '\\');
                if (slash) { *slash = '\0'; exeDir = exePath; }
            }
            g_places.Init(exeDir);  // the samples sit beside the exe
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
            // The Library is the home screen: a standalone launch that named no model
            // (no path, no --src) opens on it, with the bundled sample loaded behind it
            // so Back shows a model at once. DXR_MODELVIEWER_BROWSER=open always opens
            // on it, =model never (captures); a deterministic capture never does.
            const bool namedModel = !cliModelPath.empty() || g_launch.srcKind == dxr::LaunchSrcKind::Url;
            const bool home = browserEnv[0] != '\0'
                                  ? strcmp(browserEnv, "open") == 0
                                  : IsStandaloneSession(&xr) && !namedModel && !DeterministicCaptureRequested();
            // Not on a VR headset: the browser and the viewer chrome are XR_DXR
            // window-space layers, which its runtime rejects with the whole frame.
            if (!IsHeadsetSession(&xr) && mvbrowser::hud_init(bi) && home) mvbrowser::request_show();
        }
    }

    std::thread renderThread(RenderThreadFunc, hwnd, &xr, vkDevice, graphicsQueue,
        queueFamilyIndex, vkInstance, physDevice,
        &swapchainVkImages,
        hudOk ? &hudRenderer : nullptr, hudWidth, hudHeight,
        hudStagingBuffer, hudStagingMapped, hudCmdPool,
        hudOk ? &hudSwapImages : nullptr,
        (VkCommandPool)VK_NULL_HANDLE, (std::vector<XrSwapchainImageVulkanKHR>*)nullptr,
        (uint32_t)0, (uint32_t)0);

    MSG msg = {};
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    g_running.store(false);
    LOG_INFO("Main thread: waiting for render thread...");
    renderThread.join();
    // A load still being read is not waited for (model_load_queue.h).
    bool loaderEnded = true;
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        g_backfill.Stop(g_loads);  // its renderer, while the device lives
        loaderEnded = g_loads.Shutdown(200);
    }
    mvbrowser::hud_destroy();  // its swapchain and Vulkan objects, while the session and device live
    g_modelRenderer.setOverlayDraw(nullptr);
    LOG_INFO("Main thread: render thread joined");

    LOG_INFO("");
    LOG_INFO("=== Shutting down ===");

    g_modelRenderer.cleanup();      // waits for the device: the hand buffers are idle after this
    g_handRenderer.destroy();
    g_handTracking.destroy();       // trackers before the session

    if (hudCmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(vkDevice, hudCmdPool, nullptr);
    if (hudStagingBuffer != VK_NULL_HANDLE) {
        vkUnmapMemory(vkDevice, hudStagingMemory);
        vkDestroyBuffer(vkDevice, hudStagingBuffer, nullptr);
    }
    if (hudStagingMemory != VK_NULL_HANDLE) vkFreeMemory(vkDevice, hudStagingMemory, nullptr);
    if (hudOk) CleanupHudRenderer(hudRenderer);

    // Toast layer resources.
    if (g_toastCmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(vkDevice, g_toastCmdPool, nullptr);
    if (g_toastStaging != VK_NULL_HANDLE) {
        if (g_toastStagingMapped) vkUnmapMemory(vkDevice, g_toastStagingMem);
        vkDestroyBuffer(vkDevice, g_toastStaging, nullptr);
    }
    if (g_toastStagingMem != VK_NULL_HANDLE) vkFreeMemory(vkDevice, g_toastStagingMem, nullptr);
    if (g_toastReady) CleanupHudRenderer(g_toastHud);
    if (g_toastSwapchain.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_toastSwapchain.swapchain);
        g_toastSwapchain.swapchain = XR_NULL_HANDLE;
        g_hasToastSwapchain = false;
    }

    g_xr = nullptr;
    CleanupOpenXR(xr);
    vkDestroyDevice(vkDevice, nullptr);
    vkDestroyInstance(vkInstance, nullptr);

    g_appHwnd = nullptr;
    DestroyWindow(hwnd);
    UnregisterClass(WINDOW_CLASS, hInstance);

    // Held for the process lifetime so a second protocol launch forwards here
    // instead of opening a second window; released last, after the window is
    // gone, so the next instance cannot find a dying HWND to SendMessage.
    if (g_singleInstanceMutex) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }

    LOG_INFO("Application shutdown complete");
    ShutdownLogging();
    if (!loaderEnded) modelviewer::QuitWithoutWaiting(0);

    return 0;
}
