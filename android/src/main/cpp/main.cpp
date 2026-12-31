// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// model_viewer_vk_android entry point. Android port of the DisplayXR
// Gaussian-splat demo: reuses cube_handle_vk_android's OpenXR-Android
// harness (loader → instance → Vulkan device → stereo swapchains →
// session), but swaps the cube pipeline for the 3dgs_common ModelRenderer,
// which renders the bundled sample.glb scene per eye via 8 compute
// shaders. The runtime's Leia DP weaves the two views to the 3D panel.

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/input.h>
#include <android/log.h>
#include <android_native_app_glue.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_display_info.h>  // display rendering-mode enumerate/request
#include <openxr/XR_DXR_view_rig.h>      // runtime-owned Kooima views (#396 W7)
// XrCompositionLayerWindowSpaceDXR — the shared window-space layer struct is
// declared (ifndef-guarded) in the window-binding headers; the cocoa one is
// plain C with no platform deps, so it serves as the decl source on Android.
#include <openxr/XR_DXR_cocoa_window_binding.h>

#include <algorithm>
#include <atomic>
#include <android/native_window.h>
#include <vector>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <jni.h>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/system_properties.h>
#include <unistd.h>

#include "dxr_view_config.h" // displayxr-common: DxrSelectViewConfigType (#1486/#1500) + DxrAliasInactiveViews (ADR-041)
#include "mode_table.h"      // displayxr-common: v27 table-changed event + v28 worst case (ADR-066)
#include "mode_switch.h"     // displayxr-common: dxr::ModeSwitch, the smooth 2D<->3D ramp
#include "asset_model_io.h"  // the browser's APK-asset reader + Samples catalog
#include "android_places.h"  // the browser's Samples, Recent and the user's folders
#include "library_cache.h"   // SanitizeDisplayName, PlanCopyEviction (the activity's copies)
#include "browser_hud.h"     // in-app model browser (model_common/browser/README.md)
#include "model_thumbnail.h" // a user's model gets its 3D thumbnail on first open
#include "thumbnail_backfill.h" // ... and the Library makes the missing ones without opening
#include "sample_models.h"   // the bundled models, shared with desktop
#include "model_renderer.h"
#include "model_load_queue.h"  // models load in the background (common/)
#include "model_auto_animation.h"  // modelviewer::AutoAnimation: the clip picker (Auto, or one looping clip)
#include "model_auto_rotate.h"  // modelviewer::AutoRotateAtLoad: animated models open with auto-rotate off (common/)
#include "depth_settings_hud.h"  // the 3D settings in the More sheet
#include "model_orbit.h"     // modelviewer::ScreenPlane: a third of the depth in front (common/)
#include "model_fit.h"       // modelviewer::FitVHeightContent: the web rule + the portrait rule (common/)
#include "orbit_motion.h"    // fling inertia + reset glide (docs/orbit-motion.md)
#include "render_quality.h"   // Full (the default) / Auto / Balanced / Performance (model_common/)
#include "render_info.h"      // the render lines of the Info panel (model_common/)
#include "model_safe_area.h"  // the rect the model is framed in: the whole window (common/)

#define LOG_TAG "model_viewer_vk_android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#ifdef XRT_DEBUG_ANDROID_VERBOSE
#define DXR_HW_DBG(...)      __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "HW_DBG_APP: " __VA_ARGS__)
#define DXR_HW_DBG_ONCE(...) do {                                                                  \
		static bool _logged = false;                                                                \
		if (!_logged) { __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "HW_DBG_APP[once]: " __VA_ARGS__); _logged = true; } \
	} while (0)
#else
#define DXR_HW_DBG(...)      ((void)0)
#define DXR_HW_DBG_ONCE(...) ((void)0)
#endif

namespace {

const char *
xr_result_str(XrResult r)
{
	switch (r) {
	case XR_SUCCESS:                       return "XR_SUCCESS";
	case XR_ERROR_RUNTIME_FAILURE:         return "XR_ERROR_RUNTIME_FAILURE";
	case XR_ERROR_RUNTIME_UNAVAILABLE:     return "XR_ERROR_RUNTIME_UNAVAILABLE";
	case XR_ERROR_INSTANCE_LOST:           return "XR_ERROR_INSTANCE_LOST";
	case XR_ERROR_INITIALIZATION_FAILED:   return "XR_ERROR_INITIALIZATION_FAILED";
	case XR_ERROR_API_VERSION_UNSUPPORTED: return "XR_ERROR_API_VERSION_UNSUPPORTED";
	case XR_ERROR_EXTENSION_NOT_PRESENT:   return "XR_ERROR_EXTENSION_NOT_PRESENT";
	default:                               return nullptr;
	}
}

void
log_xr_result(const char *what, XrResult r)
{
	const char *name = xr_result_str(r);
	if (name != nullptr) {
		LOGI("%s -> %s", what, name);
	} else {
		LOGI("%s -> XrResult(%d)", what, (int)r);
	}
}

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system_id = XR_NULL_SYSTEM_ID;
XrVersion g_required_vk_version = XR_MAKE_VERSION(1, 1, 0);

//! The view configuration this session runs under. Resolved once, right after
//! xrGetSystem, by DxrSelectViewConfigType (runtime #1486/#1500): the app's
//! per-frame view count comes from the ACTIVE DXR rendering mode, so it must
//! begin with PRIMARY_MULTIVIEW_DXR wherever the runtime enumerates it —
//! PRIMARY_STEREO now means EXACTLY 2 views and rejects more at xrEndFrame.
//! Degrades to PRIMARY_STEREO on an older runtime, which is today's behaviour.
XrViewConfigurationType g_view_config_type = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

VkInstance g_vk_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_vk_phys_device = VK_NULL_HANDLE;
VkDevice g_vk_device = VK_NULL_HANDLE;
VkQueue g_vk_queue = VK_NULL_HANDLE;
uint32_t g_vk_queue_family = UINT32_MAX;

XrSession g_session = XR_NULL_HANDLE;
XrSessionState g_session_state = XR_SESSION_STATE_UNKNOWN;
bool g_session_running = false;
bool g_exit_requested = false;
XrSpace g_app_space = XR_NULL_HANDLE;

// ── Display rendering-mode switching (XR_DXR_display_info) ─────────────────
// The runtime advertises a set of display rendering modes (e.g. 3D-stereo,
// 2D-mono); double-tap-with-two-fingers cycles them. Mode requests are async —
// the runtime applies them and (if view count changes) the next frame adapts.
PFN_xrEnumerateDisplayRenderingModesDXR g_pfnEnumModes = nullptr;
PFN_xrRequestDisplayRenderingModeDXR g_pfnReqMode = nullptr;
uint32_t g_rmode_count = 0;
std::atomic<uint32_t> g_rmode_current{0};
bool g_rmode_requestable = false;
// Every mode request (the Mode button, the browser's 2D borrow, the
// debug.dxr.mode hook) goes through dxr::ModeSwitch on the main thread: it eases
// the rig's ipdFactor AND parallaxFactor to 0 before a 3D->2D request fires (so
// 2D lands on the rest pose instead of jumping from the tracked head) and back
// up after a 2D->3D one. g_ms_want is this frame's request (-1 = none);
// g_ms_ipd / g_ms_parallax are what render_frame puts on the rig. The steady
// value of both is the user's 3D depth (g_depth_settings).
int32_t g_ms_want = -1;
dxr::ModeSwitch g_mode_switch;
float g_ms_ipd = 1.0f;
float g_ms_parallax = 1.0f;
char g_rmode_names[8][64] = {};  // mode names for the Mode button label
// Per-mode tiling (multiview-tiling invariant): ONE atlas swapchain created once
// at init, sized worst-case over all modes × both orientations. Per frame the app
// renders the ACTIVE mode's tiles (display × view_scale) into the atlas at the
// mode's tile-layout offsets, and submits each projection view's subImage.imageRect
// = its tile rect (the compositor maps eye→destination tile by index). 2D = 1 tile
// (1x1, scale 1.0), 3D = 2 tiles (2x1, scale 0.75). Indexed by modeIndex.
float g_rmode_scale_x[8] = {};
float g_rmode_scale_y[8] = {};
uint32_t g_rmode_vc[8] = {};   // view count per mode (2D=1, LeiaSR=2)
uint32_t g_rmode_cols[8] = {}; // tile columns (2D=1, LeiaSR=2)
uint32_t g_rmode_rows[8] = {}; // tile rows (1)
// Worst-case ATLAS dims = max over modes × orientations of (cols×tile, rows×tile)
// where tile = max(viewWidthPixels, viewHeightPixels). For a 2560×1600 panel:
// 3D 2x1 → 3840×1920, 2D 1x1 → 2560×2560 ⇒ atlas 3840×2560. The single atlas
// swapchain is sized to this and never reallocated on a mode switch / rotation.
uint32_t g_atlas_w = 0;
uint32_t g_atlas_h = 0;
// display_info v28 (XrDisplayRenderingWorstCaseDXR on XrSystemProperties):
// the largest atlas / per-view rect any mode of any claimed screen can ask for,
// fixed for the instance and stated for the CURRENT orientation. The atlas is
// sized at max(this, the both-orientations mode bound above) per dimension, so
// a live 3D-mode switch (ADR-066) always retiles into the same swapchain. All
// zero on an older runtime: the mode bound stands.
XrDisplayRenderingWorstCaseDXR g_render_worst_case = {};

// ── The viewer chrome (displayxr::ui via model_common/browser/browser_hud.h) ──
// The top bar (Back to Library, title, Open, Help, More), the dock (2D | 3D,
// play / pause, the clip picker, auto-rotate, reset, lighting) and More, drawn
// into the browser's full-window HUD layer while the Library page is hidden. It
// replaced the hud_bar window-space strip and the Kotlin pill bar. Touches land
// here from MainActivity: a press on the chrome goes to it (push_touch), any
// other to the orbit; every touch shows it again (in 3D it fades after 4 s).
// System-bar / cutout insets (window fractions l, t, r, b), from MainActivity.
std::atomic<float> g_inset_frac[4] = {{0.0f}, {0.0f}, {0.0f}, {0.0f}};
// The viewer chrome's px per dp (density / 160), set with the HUD. 0 = no chrome yet.
std::atomic<float> g_chrome_px_per_dp{0.0f};
// The rect the fit framed against (common/model_safe_area.h: the whole window, or with
// debug.dxr.mv.fit_safe_area 1 the share the chrome leaves), and the render thread's
// eased centre for the offset.
modelviewer::SafeArea g_fit_safe;
modelviewer::SafeAreaGlide g_safe_glide;

// The rect to frame the model in on a w x h window: the whole window. With
// debug.dxr.mv.fit_safe_area 1, the rect the viewer chrome leaves: under the top bar and
// left of the right rail (landscape) / above the bottom dock (portrait), inside the
// system bars; still the whole window when there is no chrome (browser off).
modelviewer::SafeArea
chrome_safe_area(uint32_t w, uint32_t h)
{
	float frac[4];
	const float insets[4] = {g_inset_frac[0].load(std::memory_order_relaxed) * (float)w,
	                         g_inset_frac[1].load(std::memory_order_relaxed) * (float)h,
	                         g_inset_frac[2].load(std::memory_order_relaxed) * (float)w,
	                         g_inset_frac[3].load(std::memory_order_relaxed) * (float)h};
	const float dp = g_chrome_px_per_dp.load(std::memory_order_relaxed);
	mvbrowser::chrome_content_area((float)w, (float)h, dp, insets, true, mvbrowser::available() && dp > 0.0f, frac);
	return modelviewer::SafeAreaFrom(frac);
}
// Render quality (More > Render quality; model_common/render_quality.h). android_main only.
modelviewer::RenderQualitySetting g_quality;
bool g_auto_rotate = true;         // the dock's Auto-rotate: the turntable advances; set per model
                                   // at load (common/model_auto_rotate.h), the dock toggles it after
bool g_info_panel = false;         // More > Info
modelviewer::RenderInfo g_render_info;  // its frame rate and render scale lines. android_main only.
std::string g_model_title;         // the loaded model's file name (load_model_path)
std::atomic<bool> g_open_picker_request{false};  // native → Kotlin (polled)
// Bring-up is over and the Library has been shown or skipped: from here "the Library is
// not showing" means the viewer is on screen (Kotlin's gesture hint waits for that).
std::atomic<bool> g_bringup_done{false};
std::mutex g_picked_path_mutex;
std::string g_picked_path;
std::string g_picked_key;  // its thumbnail key (ThumbnailKey of the document), empty = from the file
std::atomic<bool> g_picked_pending{false};
// The thumbnail a user's model gets the first time it opens (model_thumbnail.h), in
// filesDir/thumbs. `setprop debug.dxr.mv.thumbs 0` turns it off. android_main thread only.
mvbrowser::ThumbnailOnOpen g_thumbs;
// The browser's places (android_places.h): the activity hands its folders and Recent here.
mvbrowser::AndroidPlaces g_places;
// A Library pick that is not a bundled sample (a document uri, or its copy's path): the
// activity copies it if it must and opens it (nativeConsumeDocumentRequest).
std::mutex g_doc_request_mutex;
std::string g_doc_request;
// While the Library shows, the missing pictures of the user's models in it are made without
// opening them (thumbnail_backfill.h). Ticked on android_main, after g_loads.
mvbrowser::ThumbnailBackfill g_backfill;
// The activity's word on power: the battery is low (and not charging), or power saving is on.
// Pictures are not made then.
std::atomic<bool> g_thumbs_paused{false};
// A document the Library would read for its picture, copied by the activity first (a
// document uri is not a file): the loader's worker posts the request and waits for the
// answer (nativeConsumeThumbnailSource / nativeThumbnailSourceDone). The copy sits in the
// activity's own temporary folder, never among the Library's copies, and goes after the try.
struct ThumbnailSourceSlot {
	std::mutex m;
	std::condition_variable cv;
	uint64_t last_id = 0;
	uint64_t want_id = 0;    // the request waiting for its copy; 0 = none
	std::string want_uri;
	bool handed = false;     // the activity has taken it
	uint64_t done_id = 0;    // the last answer
	std::string done_path;
	int done_status = 0;     // 0 = copied, 1 = cannot be read here, 2 = not now
	std::string staged;      // the copy being read; removed by its Release
};
ThumbnailSourceSlot g_thumb_source;

// thumbnail_backfill.h's Source, on the loader's worker.
bool
thumbnail_source(std::string &path, const std::atomic<bool> &cancel, bool &transient)
{
	if (!path.empty() && path[0] == '/') return true;  // a copy here already: read as it is
	if (g_thumbs_paused.load(std::memory_order_relaxed)) {
		transient = true;
		return false;
	}
	ThumbnailSourceSlot &slot = g_thumb_source;
	std::unique_lock<std::mutex> lock(slot.m);
	const uint64_t id = ++slot.last_id;
	slot.want_id = id;
	slot.want_uri = path;
	slot.handed = false;
	const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(120);
	while (slot.done_id != id) {
		if (cancel.load(std::memory_order_relaxed) || std::chrono::steady_clock::now() > give_up) {
			slot.want_id = 0;  // the activity stops copying at its next check
			transient = true;
			return false;
		}
		slot.cv.wait_for(lock, std::chrono::milliseconds(50));
	}
	slot.want_id = 0;
	if (slot.done_status == 0 && !slot.done_path.empty()) {
		path = slot.done_path;
		slot.staged = path;
		return true;
	}
	transient = slot.done_status != 1;
	return false;
}

// thumbnail_backfill.h's Release, on android_main: the copy goes (only the one made for it).
void
thumbnail_source_release(const std::string &path)
{
	std::lock_guard<std::mutex> lock(g_thumb_source.m);
	if (g_thumb_source.staged.empty() || path != g_thumb_source.staged) return;
	std::error_code ec;
	std::filesystem::remove(path, ec);
	g_thumb_source.staged.clear();
}

// Live window pixel size (from the rig raw channel) for tap → fraction mapping.
std::atomic<uint32_t> g_win_px_w{0};
std::atomic<uint32_t> g_win_px_h{0};
// Panel pixel size of the active rendering mode (view px × the mode's tile
// grid — the anamorphic per-view scale cancels, so this is the real display
// aspect). Filled by enumerate_rendering_modes(), which runs before the first
// model load; the auto-fit rule uses it as the viewport until the live canvas
// rect arrives with the first frame.
uint32_t g_disp_px_w = 0;
uint32_t g_disp_px_h = 0;
// The app's own window, captured at APP_CMD_INIT_WINDOW. Unlike g_disp_px
// (the NATIVE panel, which is 2560x1600 whichever way up the device is held)
// this tracks ORIENTATION, so it is the correct load-time viewport before the
// live canvas rect arrives. A portrait launch is 1600x2560 = aspect 0.625,
// where the panel would claim 1.600 and leave the fit height-bound.
std::atomic<uint32_t> g_native_win_px_w{0};
std::atomic<uint32_t> g_native_win_px_h{0};

int64_t
now_ms()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

double
steady_s()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ── XR_DXR_view_rig (#396 W7) ───────────────────────────────────────────────
// When the runtime advertises XR_DXR_view_rig, chain an XrDisplayRigDXR on
// xrLocateViews and consume the render-ready off-axis XrView{pose,fov} the
// runtime computes (server-side Kooima over IPC on Android, #510/#513). The
// rig pose stays IDENTITY: this app orbits the MODEL (build_splat_model), not
// the camera, so the virtual display plane sits at the world origin and the
// model frames AT screen depth (no forward push — see load_model_index).
bool g_has_view_rig = false;
float g_rig_vh = 1.33f;  // virtual display height (app units); refit per model

// ── Viewport-change refit ───────────────────────────────────────────────────
// vHeight is a function of (content, viewport), so it must be re-derived
// whenever the viewport changes -- rotation loudly (a 2560x1600 panel held
// portrait is a 1600x2560 viewport), a zone-rect change quietly. Policy and
// rationale: displayxr-common common/auto_fit.h, "WHEN TO RECOMPUTE".
//
// The user's deviation is preserved for free here: pinch drives g_scene_scale,
// which is CONTENT-side, while g_rig_vh is VIEWPORT-side. Moving only the base
// leaves the model's world size untouched, so a zoomed-in user keeps their
// apparent size across a rotation instead of the subject jumping.
//
// Scalar mirror of dxr::FitTransition (same SmoothStep curve, same "starts
// landed" convention). Inlined because the Android build cannot link
// displayxr_common_lib -- adopting the header-only displayxr::rules target is
// the follow-up that retires every copy of this.
float g_fit_ext_w = 0.0f;   // cached CONTENT extents (already fit-scaled);
                            // _w is the SWEPT horizontal extent hypot(W, D)
float g_fit_ext_h = 0.0f;
float g_fit_ext_d = 0.0f;   // depth, for the depth backstop
float g_fit_rest_w = 0.0f;  // the portrait rule (common/model_fit.h): opening-pose width
float g_fit_turn_w = 0.0f;  // ... and the width the turn needs (0 = unknown)
float g_fit_vp_aspect = 0.0f; // aspect the current base was derived from
float g_refit_from = 0.0f;
float g_refit_to = 0.0f;
float g_refit_t = 1.0f;      // 1 = landed
constexpr float kRefitDurationS = 0.2f;

inline float
refit_curve(float x)
{
	if (x <= 0.0f) return 0.0f;
	if (x >= 1.0f) return 1.0f;
	return x * x * (3.0f - 2.0f * x);
}

//! Seconds since the previous call. Clamped so a backgrounded app does not
//! land the move instantly on resume -- that is the snap this avoids.
inline float
refit_dt_s()
{
	static int64_t prev_ns = 0;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const int64_t now_ns = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
	if (prev_ns == 0) { prev_ns = now_ns; return 0.0f; }
	const float dt = (float)(now_ns - prev_ns) * 1e-9f;
	prev_ns = now_ns;
	return (dt > 0.1f) ? 0.1f : dt;
}

//! Seconds since the previous frame, for what plays in real time: the model's
//! animation and the chrome glide. Its own clock (refit_dt_s keeps one static),
//! clamped so a resumed app does not jump a clip ahead. At a low frame rate
//! the animation then keeps its speed and only shows fewer poses.
inline float
frame_dt_s()
{
	static int64_t prev_ns = 0;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const int64_t now_ns = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
	if (prev_ns == 0) { prev_ns = now_ns; return 1.0f / 60.0f; }
	const float dt = (float)(now_ns - prev_ns) * 1e-9f;
	prev_ns = now_ns;
	return (dt > 0.25f) ? 0.25f : dt;
}

//! Compile-time CAPACITY of every per-view array, not the live view count.
//! Under PRIMARY_MULTIVIEW_DXR the runtime reports the device MAX across
//! rendering modes (4 on sim_display), so a hard 2 is no longer a safe size.
//! 8 == XRT_MAX_VIEWS.
constexpr uint32_t kMaxViews = 8;
//! Views the session's view configuration actually reports, filled in
//! create_swapchains(). This is what the one atlas swapchain was sized for.
uint32_t g_view_count = 2;

struct PerView
{
	XrSwapchain swapchain{XR_NULL_HANDLE};
	uint32_t width{0};
	uint32_t height{0};
	XrSwapchainImageVulkanKHR images[8]{};
	uint32_t image_count{0};
};
PerView g_views[kMaxViews];

VkFormat g_swapchain_format = VK_FORMAT_UNDEFINED;

// The 3DGS compute renderer (8 compute shaders). Renders sample.glb to
// each eye's swapchain image; the runtime's Leia DP weaves them.
ModelRenderer g_model;
modelviewer::AutoAnimation g_auto_animation;  // the clip picker's state (render thread, like g_model)
bool g_model_ready = false;
std::atomic<bool> g_scene_loaded{false};

// Bundled glTF models (shipped in src/main/assets/, byte-copied out of the APK
// at load). Double-tap cycles to the next one. The list is shared with the
// desktop legs: model_common/browser/sample_models.h (kSampleModels, in order,
// with each one's caption). To add a model: drop the .glb in assets/, add it
// there, and credit it in docs/CREDITS.md (the licences live there, not in the
// app). They are also the in-app browser's "Samples", each shown with
// assets/thumbs/<stem>_2x1.png (a view pair; the 2D page shows its left half).
constexpr int kModelCount = mvbrowser::kSampleModelCount;
std::atomic<int> g_model_index{0};    // which model is loaded
std::atomic<int> g_load_request{-1};  // a switch request from Java (-1 = none)
// Models load in the background (model_load_queue.h): read and parsed on its worker,
// uploaded and swapped in between frames by g_loads.Pump on android_main. A wait animation
// takes the old model's place until then; Home during a long parse no longer waits for it.
modelviewer::ModelLoadQueue g_loads;
// Double-tap = reset the viewpoint to the initial framing (pitch 0, fit zoom,
// turntable restarting from yaw 0). Lightweight — no model reload. Model
// switching moves to the (future) on-tap button UI.
std::atomic<bool> g_reset_view_request{false};
std::atomic<float> g_spin_yaw{0.0f};  // turntable angle; advanced per frame by android_main
float g_spin_ramp = 1.0f;             // android_main only: 0 -> 1 ease-in after a reset glide
// After a reset glide lands, the turntable holds still this long before it eases
// in, so the home pose reads as settled instead of turning away at once.
// debug.dxr.mv.spin_hold_s, 0 = start easing in at once (the old behaviour).
float g_spin_hold_s = 2.0f;
double g_spin_hold_until = 0.0;       // android_main only: orbit_now_s() the hold ends

// Scene framing: the .spz is centered near the world origin, which is also
// where the head/reference space sits — so by default the splat is right on
// top of the camera (huge). Recenter it and push it g_scene_push metres in
// front so it frames at a comfortable size. Pure translation => gaussian
// sizes stay correct (true perspective zoom, not a blob rescale). The push
// distance is auto-derived from the scene extent at load (bigger =
// smaller/further); tune the multiplier in load_butterfly if needed.
float g_scene_center[3] = {0.0f, 0.0f, 0.0f};
// Robust pivot minus box centre (#192), zero under box framing. The animated
// skeleton anchor is the box-centre analogue, so the per-frame pivot of a
// skinned model is anchor + this (the Windows leg's g_robustDelta).
float g_robust_delta[3] = {0.0f, 0.0f, 0.0f};
// The screen plane follows the turn (common/model_orbit.h, shared with desktop):
// a third of the depth in front of the glass at every orientation.
// `setprop debug.dxr.mv.shift_angle <share>` sets the share, `off` restores the
// fixed slide below, which box framing always has.
modelviewer::ScreenPlane g_screen_plane;
// The user's 3D settings (common/depth_settings.h): the share in front moves g_screen_plane
// unless debug.dxr.mv.shift_angle forced it at load.
modelviewer::DepthSettings g_depth_settings;
bool g_front_forced = false;
// Screen-plane slide (#192, model units, pivot.z - p75; 0 under box framing):
// the model turns about g_scene_center (the pivot) and this slide, applied in
// display space after the rotation and scaled with the model, puts the p75 depth
// on the glass (desktop twin: common/model_orbit.h).
float g_screen_shift = 0.0f;
float g_turn_r99 = 0.0f;   // turn radii about the pivot (ModelRenderer::getTurnRadii), model units
float g_turn_rmax = 0.0f;
std::atomic<float> g_scene_push{1.5f};
// glTF models come in arbitrary units (the Fox is ~155 units long); normalize
// the model to ~kTargetSize metres so it fits the display + the 0.01–100 clip.
std::atomic<float> g_scene_scale{1.0f};
float g_fit_scale = 1.0f;             // auto-fit scale; pinch-zoom multiplies around it
constexpr float kTargetSize = 0.95f;  // normalized world size of the largest model axis
// Shared load-time framing fraction: the model spans at most this much of the
// viewport in BOTH axes. Mirrors displayxr-common auto_fit.h
// dxr::kAutoFitDefaultFill — keep the two in step.
constexpr float kAutoFitFill = 0.8f;
// Backstop on total subject depth, in display heights. Mirrors
// modelviewer::kFitDepthLimit (common/model_fit.h) and the inline3d SDK's
// SceneViewer depthLimit — keep the three in step.
constexpr float kFitDepthLimit = 4.0f;
// Flip the splat vertically (some splats are trained Y-up vs Y-down).
bool g_flip_y = false;  // glTF is Y-up already (the butterfly point cloud was upside-down)
// Slow turntable spin about Y (radians per 1/60 s, so 0.6 rad/s). 0 = static.
// Auto-spin runs until the user first drags with one finger, then they control
// the orientation.
float g_spin_speed = 0.01f;  // rad per 1/60 s of real time
// True once the user turned the model: the turntable stops advancing and
// g_spin_yaw holds where it was.
std::atomic<bool> g_user_rotated{false};

// Orbit motion (docs/orbit-motion.md): a one-finger swipe released while still
// moving keeps turning and coasts down; double tap glides home instead of
// jumping, then hands back to the turntable. g_orbit_mutex serialises the
// touch thread (nativeOnTouch) and android_main around g_orbit and the user
// yaw/pitch/scale it drives.
std::mutex g_orbit_mutex;
modelviewer::OrbitMotion g_orbit;
bool g_orbit_reset_to_turntable = false;  // under g_orbit_mutex
// Trackball orbit (docs/orbit-motion.md §7, the Windows leg's rule). A drag or
// a fling does not move a yaw / pitch pair: it turns g_tb, a rotation applied in
// SCREEN space on top of the turntable angle,
//   model rotation = R(g_tb) * RotY(g_spin_yaw)
// so a horizontal swipe always turns the model about the screen's up axis and a
// vertical one about its right axis, whatever the model's current tilt. (Yaw
// then pitch has a pole: tilted 90 degrees, a horizontal swipe is a roll.)
// g_tb_u / g_tb_v are the summed drag angles (about screen-up / screen-right),
// the plane OrbitMotion samples the fling in and coasts in; g_tb_w is the third
// rotation-vector component while a reset glides the trackball home. All under
// g_orbit_mutex.
struct Quat { float x, y, z, w; };
Quat g_tb = {0.0f, 0.0f, 0.0f, 1.0f};
float g_tb_u = 0.0f, g_tb_v = 0.0f, g_tb_w = 0.0f;

// a * b: b first, then a.
Quat
quat_mul(const Quat &a, const Quat &b)
{
	return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
	        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
	        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
	        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// Rotation vector (axis * angle, radians) -> unit quaternion.
Quat
quat_from_rotvec(float x, float y, float z)
{
	const float angle = std::sqrt(x * x + y * y + z * z);
	if (angle < 1.0e-7f) return {0.0f, 0.0f, 0.0f, 1.0f};
	const float k = std::sin(0.5f * angle) / angle;
	return {x * k, y * k, z * k, std::cos(0.5f * angle)};
}

// Unit quaternion -> rotation vector, the short way (angle <= pi).
void
quat_to_rotvec(Quat q, float out[3])
{
	if (q.w < 0.0f) q = {-q.x, -q.y, -q.z, -q.w};
	const float s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
	if (s < 1.0e-7f) { out[0] = out[1] = out[2] = 0.0f; return; }
	const float k = 2.0f * std::atan2(s, q.w) / s;
	out[0] = q.x * k; out[1] = q.y * k; out[2] = q.z * k;
}

// Turn the trackball by screen-space angles: d_u about screen-up (finger moved
// right = positive), d_v about screen-right (finger moved down = positive).
// Caller holds g_orbit_mutex.
void
tb_rotate(float d_u, float d_v)
{
	Quat q = quat_mul(quat_from_rotvec(d_v, d_u, 0.0f), g_tb);
	const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
	if (n > 0.0f) q = {q.x / n, q.y / n, q.z / n, q.w / n};
	g_tb = q;
}

// Caller holds g_orbit_mutex.
void
tb_clear()
{
	g_tb = {0.0f, 0.0f, 0.0f, 1.0f};
	g_tb_u = g_tb_v = g_tb_w = 0.0f;
}
// Idle reset (kiosk, docs/orbit-motion.md §6): this long after the last touch
// the view glides home as a double tap would, and the turntable resumes.
// debug.dxr.mv.idle_reset_s, 0 = off.
float g_idle_reset_after_s = 20.0f;
std::atomic<double> g_last_touch_s{0.0};

double orbit_now_s() {
	using namespace std::chrono;
	return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() * 1e-6;
}

// DXR_MODELVIEWER_<KEY> tuning knobs as debug.dxr.mv.<key> properties (a launched
// APK has no environment): FLING_TAU -> debug.dxr.mv.fling_tau.
bool orbit_prop_lookup(const char *key, float *value) {
	char name[PROP_NAME_MAX];
	int n = snprintf(name, sizeof(name), "debug.dxr.mv.");
	for (const char *k = key; *k && n < (int)sizeof(name) - 1; ++k) name[n++] = (char)tolower(*k);
	name[n] = 0;
	char prop[PROP_VALUE_MAX] = {};
	if (__system_property_get(name, prop) <= 0) return false;
	return sscanf(prop, "%f", value) == 1;
}

std::atomic<int> g_display_rotation{0};
std::atomic<bool> g_runtime_unavailable{false};
uint64_t g_frame_count = 0;

// ─── matrix helpers (column-major float[16]) ─────────────────────────────
struct Mat4 { float m[16]; };

Mat4
view_matrix_from_pose(const XrPosef &pose)
{
	const float x = pose.orientation.x, y = pose.orientation.y;
	const float z = pose.orientation.z, w = pose.orientation.w;
	const float xx = x * x, yy = y * y, zz = z * z;
	const float xy = x * y, xz = x * z, yz = y * z;
	const float wx = w * x, wy = w * y, wz = w * z;

	const float r00 = 1.0f - 2.0f * (yy + zz);
	const float r01 = 2.0f * (xy + wz);
	const float r02 = 2.0f * (xz - wy);
	const float r10 = 2.0f * (xy - wz);
	const float r11 = 1.0f - 2.0f * (xx + zz);
	const float r12 = 2.0f * (yz + wx);
	const float r20 = 2.0f * (xz + wy);
	const float r21 = 2.0f * (yz - wx);
	const float r22 = 1.0f - 2.0f * (xx + yy);

	const float tx = -(r00 * pose.position.x + r01 * pose.position.y + r02 * pose.position.z);
	const float ty = -(r10 * pose.position.x + r11 * pose.position.y + r12 * pose.position.z);
	const float tz = -(r20 * pose.position.x + r21 * pose.position.y + r22 * pose.position.z);

	Mat4 v{};
	v.m[0]  = r00; v.m[1]  = r10; v.m[2]  = r20; v.m[3]  = 0.0f;
	v.m[4]  = r01; v.m[5]  = r11; v.m[6]  = r21; v.m[7]  = 0.0f;
	v.m[8]  = r02; v.m[9]  = r12; v.m[10] = r22; v.m[11] = 0.0f;
	v.m[12] = tx;  v.m[13] = ty;  v.m[14] = tz;  v.m[15] = 1.0f;
	return v;
}

// Display-local eye distance for the ZDP-anchored clip: z of (rigPose^-1 *
// eyeWorld). Degenerates to pose.position.z at identity rig pose. Mirrors
// rig_local_eye_z in cube_handle_vk_android / RigLocalEyeZ in the desktop legs
// (per-platform helper duplication is the accepted W7 pattern).
float
rig_local_eye_z(const XrPosef &rig, const XrVector3f &eye_world)
{
	const float dx = eye_world.x - rig.position.x;
	const float dy = eye_world.y - rig.position.y;
	const float dz = eye_world.z - rig.position.z;
	const float qx = -rig.orientation.x, qy = -rig.orientation.y;
	const float qz = -rig.orientation.z, qw = rig.orientation.w;
	const float cx = qy * dz - qz * dy + qw * dx;
	const float cy = qz * dx - qx * dz + qw * dy;
	return dz + 2.0f * (qx * cy - qy * cx);
}

// Asymmetric perspective from OpenXR FOV, direct [0,1] clip depth. NO Y
// negation here: ModelRenderer (W7, #396) consumes a clean +Y-up view +
// off-axis projection and flips Vulkan Y at the RASTER stage via a
// negative-height viewport in renderEye. aspect_w_over_h > 0 forces a
// SYMMETRIC frustum (legacy no-rig fallback only) — under XR_DXR_view_rig
// pass -1: the rig FOV is render-ready off-axis and must pass through.
Mat4
projection_matrix_from_fov(const XrFovf &fov, float aspect_w_over_h, float near_z, float far_z)
{
	const float tan_l = std::tan(fov.angleLeft);
	const float tan_r = std::tan(fov.angleRight);
	const float tan_d = std::tan(fov.angleDown);
	const float tan_u = std::tan(fov.angleUp);
	const float tan_w = tan_r - tan_l;
	const float tan_h = tan_u - tan_d;

	Mat4 p{};
	p.m[0]  = 2.0f / tan_w;
	p.m[5]  = 2.0f / tan_h;
	p.m[8]  = (tan_r + tan_l) / tan_w;
	p.m[9]  = (tan_u + tan_d) / tan_h;
	p.m[10] = -far_z / (far_z - near_z);
	p.m[11] = -1.0f;
	p.m[14] = -(far_z * near_z) / (far_z - near_z);

	if (aspect_w_over_h > 0.0f) {
		p.m[0] = (2.0f / tan_h) / aspect_w_over_h;
		p.m[8] = 0.0f;
	}
	return p;
}

Mat4
mat4_identity()
{
	Mat4 r{};
	r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
	return r;
}

// Column-major a*b.
Mat4
mat4_mul(const Mat4 &a, const Mat4 &b)
{
	Mat4 r{};
	for (int c = 0; c < 4; ++c) {
		for (int row = 0; row < 4; ++row) {
			float s = 0.0f;
			for (int k = 0; k < 4; ++k) {
				s += a.m[k * 4 + row] * b.m[c * 4 + k];
			}
			r.m[c * 4 + row] = s;
		}
	}
	return r;
}

// Model transform (same for every view): recenter on the pivot, scale,
// optional Y-flip, turntable spin about Y, the user's trackball rotation in
// screen space, then push g_scene_push m in front.
// M = Translate(0,0,-push) * R(tb) * RotY(angle) * ScaleY(flip?-1:1) * Scale * Translate(-center)
Mat4
build_splat_model(float angle, const Quat &tb, const float pivot[3])
{
	Mat4 recenter = mat4_identity();
	recenter.m[12] = -pivot[0];
	recenter.m[13] = -pivot[1];
	recenter.m[14] = -pivot[2];

	Mat4 flip = mat4_identity();
	if (g_flip_y) {
		flip.m[5] = -1.0f;
	}

	const float c = std::cos(angle), s = std::sin(angle);
	Mat4 roty = mat4_identity();
	roty.m[0] = c;  roty.m[2] = -s;
	roty.m[8] = s;  roty.m[10] = c;

	// The trackball: one-finger drags and flings, in screen space.
	Mat4 rottb = mat4_identity();
	{
		const float xx = tb.x * tb.x, yy = tb.y * tb.y, zz = tb.z * tb.z;
		const float xy = tb.x * tb.y, xz = tb.x * tb.z, yz = tb.y * tb.z;
		const float wx = tb.w * tb.x, wy = tb.w * tb.y, wz = tb.w * tb.z;
		rottb.m[0] = 1.0f - 2.0f * (yy + zz); rottb.m[4] = 2.0f * (xy - wz);        rottb.m[8] = 2.0f * (xz + wy);
		rottb.m[1] = 2.0f * (xy + wz);        rottb.m[5] = 1.0f - 2.0f * (xx + zz); rottb.m[9] = 2.0f * (yz - wx);
		rottb.m[2] = 2.0f * (xz - wy);        rottb.m[6] = 2.0f * (yz + wx);        rottb.m[10] = 1.0f - 2.0f * (xx + yy);
	}

	const float sc = g_scene_scale.load(std::memory_order_relaxed);
	Mat4 scale = mat4_identity();
	scale.m[0] = sc; scale.m[5] = sc; scale.m[10] = sc;

	// Depth slide along the view axis (+z is toward the viewer). Row 2 of the
	// rotation gives each model axis's contribution to view depth.
	const Mat4 rot = mat4_mul(rottb, mat4_mul(roty, flip));
	const float view_axis[3] = {rot.m[2], rot.m[6], rot.m[10]};
	const float slide = g_screen_plane.shiftForAxis(view_axis);
	Mat4 push = mat4_identity();
	push.m[14] = -g_scene_push.load(std::memory_order_relaxed) + sc * slide;

	// push * rottb * roty * flip * scale * recenter (orbit about the recentred origin)
	return mat4_mul(push,
	    mat4_mul(rottb, mat4_mul(roty, mat4_mul(flip, mat4_mul(scale, recenter)))));
}

// ─── OpenXR-Android bring-up (reused verbatim from cube_handle_vk_android) ─
bool
initialize_loader(struct android_app *app)
{
	PFN_xrInitializeLoaderKHR xrInitializeLoaderKHR = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    XR_NULL_HANDLE, "xrInitializeLoaderKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xrInitializeLoaderKHR));
	if (res != XR_SUCCESS || xrInitializeLoaderKHR == nullptr) {
		LOGE("xrGetInstanceProcAddr(xrInitializeLoaderKHR) failed (%d)", (int)res);
		return false;
	}
	XrLoaderInitInfoAndroidKHR loader_init = {};
	loader_init.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR;
	loader_init.applicationVM = app->activity->vm;
	loader_init.applicationContext = app->activity->clazz;
	res = xrInitializeLoaderKHR(
	    reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&loader_init));
	log_xr_result("xrInitializeLoaderKHR", res);
	return res == XR_SUCCESS;
}

bool
create_instance(struct android_app *app)
{
	g_runtime_unavailable.store(false, std::memory_order_relaxed);

	// XR_DXR_view_rig is enabled only when advertised (#396 W7); without it
	// the app keeps the legacy raw-locate + fixed-clip path.
	g_has_view_rig = false;
	{
		uint32_t n = 0;
		if (xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr) == XR_SUCCESS && n > 0) {
			std::vector<XrExtensionProperties> props(n);
			for (auto &p : props) {
				p.type = XR_TYPE_EXTENSION_PROPERTIES;
				p.next = nullptr;
			}
			if (xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props.data()) == XR_SUCCESS) {
				for (uint32_t i = 0; i < n; ++i) {
					if (std::strcmp(props[i].extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) {
						g_has_view_rig = true;
					}
				}
			}
		}
		LOGI("XR_DXR_view_rig advertised: %s", g_has_view_rig ? "yes" : "no");
	}

	const char *extensions[4] = {
	    XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
	    XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME,
	    XR_DXR_DISPLAY_INFO_EXTENSION_NAME,  // display rendering-mode switching
	};
	uint32_t extension_count = 3;
	if (g_has_view_rig) {
		extensions[extension_count++] = XR_DXR_VIEW_RIG_EXTENSION_NAME;
	}
	XrInstanceCreateInfoAndroidKHR android_info = {};
	android_info.type = XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR;
	android_info.applicationVM = app->activity->vm;
	android_info.applicationActivity = app->activity->clazz;

	XrInstanceCreateInfo create_info = {};
	create_info.type = XR_TYPE_INSTANCE_CREATE_INFO;
	create_info.next = &android_info;
	std::strncpy(create_info.applicationInfo.applicationName,
	             "DXR Model Viewer", XR_MAX_APPLICATION_NAME_SIZE - 1);
	create_info.applicationInfo.applicationVersion = 1;
	std::strncpy(create_info.applicationInfo.engineName, "displayxr",
	             XR_MAX_ENGINE_NAME_SIZE - 1);
	create_info.applicationInfo.engineVersion = 1;
	create_info.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
	create_info.enabledExtensionCount = extension_count;
	create_info.enabledExtensionNames = extensions;

	XrResult res = XR_ERROR_RUNTIME_UNAVAILABLE;
	for (int attempt = 0; attempt < 5; ++attempt) {
		res = xrCreateInstance(&create_info, &g_instance);
		if (res != XR_ERROR_RUNTIME_UNAVAILABLE) {
			break;
		}
		LOGW("xrCreateInstance: runtime unavailable (attempt %d/5); launch the "
		     "DisplayXR app once if this persists…", attempt + 1);
		usleep(400 * 1000);
	}
	log_xr_result("xrCreateInstance", res);
	if (res != XR_SUCCESS) {
		if (res == XR_ERROR_RUNTIME_UNAVAILABLE) {
			g_runtime_unavailable.store(true, std::memory_order_relaxed);
		}
		return false;
	}
	LOGI("ANDROID_POC_SENTINEL xrCreateInstance=XR_SUCCESS");
	return true;
}

bool
query_system_and_graphics_reqs()
{
	XrSystemGetInfo sys_info = {};
	sys_info.type = XR_TYPE_SYSTEM_GET_INFO;
	sys_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XrResult res = xrGetSystem(g_instance, &sys_info, &g_system_id);
	log_xr_result("xrGetSystem(HMD)", res);
	if (res != XR_SUCCESS) {
		sys_info.formFactor = XR_FORM_FACTOR_HANDHELD_DISPLAY;
		res = xrGetSystem(g_instance, &sys_info, &g_system_id);
		log_xr_result("xrGetSystem(HANDHELD)", res);
		if (res != XR_SUCCESS) {
			return false;
		}
	}

	// runtime #1486/#1500 — one call, right after xrGetSystem and before the
	// first xrEnumerateViewConfigurationViews. The instance always enables
	// XR_DXR_display_info (create_instance), which is what makes the runtime
	// enumerate PRIMARY_MULTIVIEW_DXR at all.
	g_view_config_type = DxrSelectViewConfigType(g_instance, g_system_id);
	LOGI("View configuration: %s", DxrViewConfigTypeName(g_view_config_type));

	// display_info v28: the instance's rendering worst case, which the atlas
	// swapchain is sized from (create_swapchains). XR_DXR_display_info is
	// always enabled (create_instance); an older runtime ignores the struct
	// and leaves it zero.
	{
		XrDisplayRenderingWorstCaseDXR wc = {};
		wc.type = XR_TYPE_DISPLAY_RENDERING_WORST_CASE_DXR;
		XrSystemProperties sp = {};
		sp.type = XR_TYPE_SYSTEM_PROPERTIES;
		sp.next = &wc;
		if (XR_SUCCEEDED(xrGetSystemProperties(g_instance, g_system_id, &sp))) {
			g_render_worst_case = wc;
			g_render_worst_case.next = nullptr;
		}
		LOGI("Rendering worst case (display_info v28): atlas %ux%u, view %ux%u, %u views%s",
		     g_render_worst_case.maxAtlasWidthPixels, g_render_worst_case.maxAtlasHeightPixels,
		     g_render_worst_case.maxViewWidthPixels, g_render_worst_case.maxViewHeightPixels,
		     g_render_worst_case.maxViewCount,
		     g_render_worst_case.maxAtlasWidthPixels == 0 ? " (none stated: older runtime)" : "");
	}

	PFN_xrGetVulkanGraphicsRequirements2KHR get_reqs = nullptr;
	res = xrGetInstanceProcAddr(
	    g_instance, "xrGetVulkanGraphicsRequirements2KHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&get_reqs));
	if (res != XR_SUCCESS || get_reqs == nullptr) {
		LOGE("xrGetInstanceProcAddr(GraphicsRequirements2) failed (%d)", (int)res);
		return false;
	}
	XrGraphicsRequirementsVulkanKHR reqs = {};
	reqs.type = XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR;
	res = get_reqs(g_instance, g_system_id, &reqs);
	log_xr_result("xrGetVulkanGraphicsRequirements2KHR", res);
	if (res != XR_SUCCESS) {
		return false;
	}
	g_required_vk_version = reqs.minApiVersionSupported;
	return true;
}

bool
create_vulkan_instance()
{
	PFN_xrCreateVulkanInstanceKHR xr_create_vk_instance = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrCreateVulkanInstanceKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_create_vk_instance));
	if (res != XR_SUCCESS || xr_create_vk_instance == nullptr) {
		LOGE("xrGetInstanceProcAddr(CreateVulkanInstance) failed (%d)", (int)res);
		return false;
	}
	VkApplicationInfo app_info = {};
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = "DXR Model Viewer";
	app_info.applicationVersion = 1;
	app_info.pEngineName = "displayxr";
	app_info.engineVersion = 1;
	app_info.apiVersion = VK_MAKE_VERSION(
	    XR_VERSION_MAJOR(g_required_vk_version),
	    XR_VERSION_MINOR(g_required_vk_version), 0);

	VkInstanceCreateInfo vk_ci = {};
	vk_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	vk_ci.pApplicationInfo = &app_info;

	XrVulkanInstanceCreateInfoKHR xr_ci = {};
	xr_ci.type = XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR;
	xr_ci.systemId = g_system_id;
	xr_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xr_ci.vulkanCreateInfo = &vk_ci;

	VkResult vk_result = VK_SUCCESS;
	res = xr_create_vk_instance(g_instance, &xr_ci, &g_vk_instance, &vk_result);
	log_xr_result("xrCreateVulkanInstanceKHR", res);
	if (res != XR_SUCCESS || vk_result != VK_SUCCESS) {
		LOGE("xrCreateVulkanInstanceKHR vk_result=%d", (int)vk_result);
		return false;
	}
	return true;
}

bool
pick_physical_device()
{
	PFN_xrGetVulkanGraphicsDevice2KHR xr_get_phys = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrGetVulkanGraphicsDevice2KHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_get_phys));
	if (res != XR_SUCCESS || xr_get_phys == nullptr) {
		LOGE("xrGetInstanceProcAddr(GraphicsDevice2) failed (%d)", (int)res);
		return false;
	}
	XrVulkanGraphicsDeviceGetInfoKHR info = {};
	info.type = XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR;
	info.systemId = g_system_id;
	info.vulkanInstance = g_vk_instance;
	res = xr_get_phys(g_instance, &info, &g_vk_phys_device);
	log_xr_result("xrGetVulkanGraphicsDevice2KHR", res);
	return res == XR_SUCCESS;
}

bool
create_vulkan_device()
{
	uint32_t qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys_device, &qf_count, nullptr);
	if (qf_count == 0) {
		LOGE("No Vulkan queue families");
		return false;
	}
	VkQueueFamilyProperties qf_props[16] = {};
	const uint32_t qf_cap = sizeof(qf_props) / sizeof(qf_props[0]);
	if (qf_count > qf_cap) {
		qf_count = qf_cap;
	}
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys_device, &qf_count, qf_props);

	g_vk_queue_family = UINT32_MAX;
	for (uint32_t i = 0; i < qf_count; ++i) {
		if (qf_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			g_vk_queue_family = i;
			break;
		}
	}
	if (g_vk_queue_family == UINT32_MAX) {
		LOGE("No graphics-capable queue family");
		return false;
	}

	const float priority = 1.0f;
	VkDeviceQueueCreateInfo qci = {};
	qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	qci.queueFamilyIndex = g_vk_queue_family;
	qci.queueCount = 1;
	qci.pQueuePriorities = &priority;

	// The 3DGS radix-sort compute shaders (sort/hist/preprocess_sort) use
	// uint64_t keys via GL_EXT_shader_explicit_arithmetic_types_int64, so the
	// VkDevice MUST enable shaderInt64 or those pipelines fail to LINK on
	// Adreno (-> null pipeline -> renderEye SIGSEGV). The runtime's
	// xrCreateVulkanDeviceKHR copies our pEnabledFeatures through verbatim
	// (oxr_vk_create_vulkan_device), so requesting it here is enough. Query
	// the BASE 1.0 features (not vkGetPhysicalDeviceFeatures2 — that returns
	// zeros in this 1.0-instance context and falsely reported shaderInt64
	// absent); the base query always carries shaderInt64.
	VkPhysicalDeviceFeatures supported = {};
	vkGetPhysicalDeviceFeatures(g_vk_phys_device, &supported);
	LOGI("device shaderInt64=%d", (int)supported.shaderInt64);

	VkPhysicalDeviceFeatures features = {};
	features.shaderInt64 = supported.shaderInt64;
	features.samplerAnisotropy = supported.samplerAnisotropy;

	VkDeviceCreateInfo dci = {};
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.pEnabledFeatures = &features;

	PFN_xrCreateVulkanDeviceKHR xr_create_vk_device = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrCreateVulkanDeviceKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_create_vk_device));
	if (res != XR_SUCCESS || xr_create_vk_device == nullptr) {
		LOGE("xrGetInstanceProcAddr(CreateVulkanDevice) failed (%d)", (int)res);
		return false;
	}
	XrVulkanDeviceCreateInfoKHR xr_ci = {};
	xr_ci.type = XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR;
	xr_ci.systemId = g_system_id;
	xr_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xr_ci.vulkanPhysicalDevice = g_vk_phys_device;
	xr_ci.vulkanCreateInfo = &dci;

	VkResult vk_result = VK_SUCCESS;
	res = xr_create_vk_device(g_instance, &xr_ci, &g_vk_device, &vk_result);
	log_xr_result("xrCreateVulkanDeviceKHR", res);
	if (res != XR_SUCCESS || vk_result != VK_SUCCESS) {
		LOGE("xrCreateVulkanDeviceKHR vk_result=%d", (int)vk_result);
		return false;
	}
	vkGetDeviceQueue(g_vk_device, g_vk_queue_family, 0, &g_vk_queue);
	LOGI("Vulkan device ready: queue_family=%u", g_vk_queue_family);
	return true;
}

bool
create_session()
{
	XrGraphicsBindingVulkanKHR binding = {};
	binding.type = XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR;
	binding.instance = g_vk_instance;
	binding.physicalDevice = g_vk_phys_device;
	binding.device = g_vk_device;
	binding.queueFamilyIndex = g_vk_queue_family;
	binding.queueIndex = 0;

	XrSessionCreateInfo ci = {};
	ci.type = XR_TYPE_SESSION_CREATE_INFO;
	ci.next = &binding;
	ci.systemId = g_system_id;
	XrResult res = xrCreateSession(g_instance, &ci, &g_session);
	log_xr_result("xrCreateSession", res);
	return res == XR_SUCCESS;
}

// Publish the session's rendering-mode table (g_mode_table, just re-read with
// dxr::ModeTable::refresh) into the g_rmode_* arrays (each mode in the slot its
// modeIndex names). Called once at bring-up and again on
// XrEventDataRenderingModeTableChangedDXR (display_info v27, ADR-066): a live
// 3D-mode switch remaps an entry -- view count, tiles, view scale -- while the
// active index may stay put. The frame loop reads these arrays every frame, so
// refreshing them is all it takes for the tiling to follow. The swapchain is
// NEVER recreated (ADR-066 Amendment 2): it was sized once at the runtime's
// stated worst case (create_swapchains); a table that no longer fits it is
// logged once and its tiles are clamped to the atlas by the frame loop.
// dxr::ModeTable (displayxr-common mode_table.h) does the two-call read.
dxr::ModeTable g_mode_table;

bool
apply_mode_table()
{
	if (!g_mode_table.lastRefreshOk()) {
		LOGW("xrEnumerateDisplayRenderingModesDXR failed; keeping the previous mode table");
		return false;
	}
	if (g_mode_table.empty()) {
		LOGI("xrEnumerateDisplayRenderingModesDXR: no modes");
		return false;
	}
	// Build the new table off to the side, then publish it: the names are
	// also read by the UI thread (nativeGetModeLabel).
	char names[8][64] = {};
	float scale_x[8] = {}, scale_y[8] = {};
	uint32_t vc[8] = {}, cols_a[8] = {}, rows_a[8] = {};
	uint32_t need_w = 0, need_h = 0;
	int32_t active = -1;
	bool active_requestable = false;
	uint32_t i = 0;
	for (const XrDisplayRenderingModeInfoDXR &m : g_mode_table.modes()) {
		if (m.modeIndex < 8) {
			std::strncpy(names[m.modeIndex], m.modeName, sizeof(names[0]) - 1);
			scale_x[m.modeIndex] = m.viewScaleX > 0.0f ? m.viewScaleX : 1.0f;
			scale_y[m.modeIndex] = m.viewScaleY > 0.0f ? m.viewScaleY : 1.0f;
			vc[m.modeIndex] = m.viewCount > 0 ? m.viewCount : 1;
			const uint32_t cols = m.tileColumns > 0 ? m.tileColumns : 1;
			const uint32_t rows = m.tileRows > 0 ? m.tileRows : 1;
			cols_a[m.modeIndex] = cols;
			rows_a[m.modeIndex] = rows;
			// Worst-case ATLAS over modes x orientations: a tile is at most
			// max(W,H) on a side in either orientation, so cols*edge x rows*edge
			// bounds this mode's atlas; take the per-axis max across modes.
			const uint32_t edge =
			    m.viewWidthPixels > m.viewHeightPixels ? m.viewWidthPixels : m.viewHeightPixels;
			if (cols * edge > need_w) need_w = cols * edge;
			if (rows * edge > need_h) need_h = rows * edge;
		}
		if (m.isActive) {
			active = (int32_t)m.modeIndex;
			active_requestable = m.isRequestable;
		// Panel px = per-view px / the mode's view scale. This is
		// displayxr-common's dxr::PanelPixelsFromView (common/auto_fit.h);
		// inlined because the Android build cannot link displayxr_common_lib
		// (it carries Win32/AppKit sources) — adopting displayxr::rules is
		// the follow-up.
		//
		// It is NOT per-view px × the tile grid. That yields the ATLAS, and
		// the two agree only when view_scale == 1/tile_count. This panel
		// breaks it: 2x1 tiles at scale 0.750x0.750 on a 2560x1600 panel
		// gives per-view 1920x1200, so the tile form reported 3840x1200 —
		// aspect 3.200 where the panel is 1.600. The runtime's own DP log
		// agrees: "HW_GEO: view=1920x1200 (aspect 1.600) tiles=2x1
		// atlas=3840x1200". A 2x-too-wide aspect halves AutoFitVHeight's
		// extentW/(fill*aspect) term, so the width cap stopped binding and
		// the load-time fit silently degraded to height-only — which this
		// very function's own log line confessed as "bound-by=height".
			const float sx = m.viewScaleX > 0.0f ? m.viewScaleX : 1.0f;
			const float sy = m.viewScaleY > 0.0f ? m.viewScaleY : 1.0f;
			g_disp_px_w = (uint32_t)((float)m.viewWidthPixels / sx + 0.5f);
			g_disp_px_h = (uint32_t)((float)m.viewHeightPixels / sy + 0.5f);
		}
		LOGI("RMODE[%u] idx=%u \"%s\" views=%u scale=(%.3f,%.3f) hw3D=%d tiles=%ux%u "
		     "%ux%u active=%d requestable=%d",
		     i, m.modeIndex, m.modeName, m.viewCount, m.viewScaleX, m.viewScaleY,
		     (int)m.hardwareDisplay3D, m.tileColumns, m.tileRows, m.viewWidthPixels,
		     m.viewHeightPixels, (int)m.isActive, (int)m.isRequestable);
		++i;
	}
	std::memcpy(g_rmode_names, names, sizeof(names));
	std::memcpy(g_rmode_scale_x, scale_x, sizeof(scale_x));
	std::memcpy(g_rmode_scale_y, scale_y, sizeof(scale_y));
	std::memcpy(g_rmode_vc, vc, sizeof(vc));
	std::memcpy(g_rmode_cols, cols_a, sizeof(cols_a));
	std::memcpy(g_rmode_rows, rows_a, sizeof(rows_a));
	g_rmode_count = (uint32_t)g_mode_table.size();
	if (active >= 0) {
		g_rmode_current.store((uint32_t)active, std::memory_order_relaxed);
		g_rmode_requestable = active_requestable;
	}
	if (g_views[0].swapchain == XR_NULL_HANDLE) {
		// Before the (once-only) swapchain create: this is the mode-loop bound
		// create_swapchains combines with the runtime's worst case.
		if (need_w > g_atlas_w) g_atlas_w = need_w;
		if (need_h > g_atlas_h) g_atlas_h = need_h;
	} else if (need_w > g_views[0].width || need_h > g_views[0].height) {
		static bool s_warned = false;
		if (!s_warned) {
			s_warned = true;
			LOGW("Rendering mode table needs up to %ux%u, larger than the %ux%u atlas; tiles are "
			     "clamped to the atlas (%s)",
			     need_w, need_h, g_views[0].width, g_views[0].height,
			     g_render_worst_case.maxAtlasWidthPixels == 0
			         ? "the runtime states no display_info v28 worst case"
			         : "beyond the runtime's display_info v28 worst case");
		}
	}
	LOGI("Display rendering modes: %u total, current=%u, requestable=%d",
	     g_rmode_count, g_rmode_current.load(std::memory_order_relaxed),
	     (int)g_rmode_requestable);
	return true;
}

// Resolve the rendering-mode entry points and enumerate what the runtime/DP
// advertises. Best-effort: logs each mode so we can see (on this device) whether
// modes differ in view count/tiling (-> render-loop work) or are a pure DP-side
// 2D/3D toggle (-> app just requests them). Never fails bring-up.
bool
enumerate_rendering_modes()
{
	xrGetInstanceProcAddr(g_instance, "xrEnumerateDisplayRenderingModesDXR",
	                      (PFN_xrVoidFunction *)&g_pfnEnumModes);
	xrGetInstanceProcAddr(g_instance, "xrRequestDisplayRenderingModeDXR",
	                      (PFN_xrVoidFunction *)&g_pfnReqMode);
	if (g_pfnEnumModes == nullptr || g_pfnReqMode == nullptr) {
		LOGI("Display rendering-mode ext entry points not resolved — mode switch disabled");
		return true;
	}
	g_mode_table.refresh(g_pfnEnumModes, g_session);
	apply_mode_table();
	return true;
}

bool
create_swapchains()
{
	uint32_t reported_view_count = 0;
	XrResult res = xrEnumerateViewConfigurationViews(
	    g_instance, g_system_id, g_view_config_type,
	    0, &reported_view_count, nullptr);
	// Was `!= kViewCount` (a hard 2). Under PRIMARY_MULTIVIEW_DXR the runtime
	// reports the device MAX across rendering modes (4 on sim_display), so the
	// equality check would now refuse to start. Accept anything the per-view
	// arrays can hold instead.
	if (res != XR_SUCCESS || reported_view_count < 1 || reported_view_count > kMaxViews) {
		LOGE("Runtime reports %u views under %s; supported range is 1..%u",
		     reported_view_count, DxrViewConfigTypeName(g_view_config_type), kMaxViews);
		return false;
	}
	g_view_count = reported_view_count;
	XrViewConfigurationView view_configs[kMaxViews] = {};
	for (uint32_t i = 0; i < g_view_count; ++i) {
		view_configs[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
	}
	res = xrEnumerateViewConfigurationViews(
	    g_instance, g_system_id, g_view_config_type,
	    g_view_count, &reported_view_count, view_configs);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateViewConfigurationViews", res);
		return false;
	}
	LOGI("View config: %u views (%s)", g_view_count,
	     DxrViewConfigTypeName(g_view_config_type));

	uint32_t format_count = 0;
	res = xrEnumerateSwapchainFormats(g_session, 0, &format_count, nullptr);
	if (res != XR_SUCCESS || format_count == 0) {
		log_xr_result("xrEnumerateSwapchainFormats(count)", res);
		return false;
	}
	int64_t formats[64] = {};
	if (format_count > 64) {
		format_count = 64;
	}
	res = xrEnumerateSwapchainFormats(g_session, format_count, &format_count, formats);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainFormats(fill)", res);
		return false;
	}
	// Prefer an honest `_SRGB` swapchain (INV-4.6 / ADR-021), like the desktop
	// legs. Since runtime v2.21.7 (#1589 / #1623) vk_native reads a UNORM
	// swapchain as holding LINEAR values and encodes it on output. On a UNORM
	// swapchain ModelRenderer has the shaders encode linear->sRGB themselves
	// (updateUniforms: cameraPos.w = 1) and blits those display-referred bytes
	// straight in, so the runtime encoded them a second time (washed out:
	// lifted blacks, desaturated). With `_SRGB`, renderEye sees
	// swapchainIsSrgb_: the shaders emit scene-linear, the opaque clear is
	// linearized, and the UNORM->_SRGB blit's write does the one encode. The
	// UNORM stays the fallback.
	//
	// Cost note (#168): on the runtime's in-process Vulkan compositor an
	// `_SRGB` swapchain is composed through a per-frame vkCmdCopyImage into an
	// UNORM scratch (runtime #1559), and on Adreno 740 that copy makes the
	// driver allocate + zero fresh GPU memory every frame: ~20-35 ms of CPU
	// inside xrEndFrame, growing over a run. Measured with this app's frame
	// ring: ~22 fps `_SRGB` vs ~30 fps flat on R8G8B8A8_UNORM holding linear
	// values. The format stays `_SRGB` (INV-4.6); the copy is the runtime's to
	// make cheap, not something to route around here.
	const int64_t preferred[] = {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB,
	                             VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
	for (int64_t pref : preferred) {
		for (uint32_t i = 0; i < format_count && g_swapchain_format == VK_FORMAT_UNDEFINED; ++i) {
			if (formats[i] == pref) {
				g_swapchain_format = (VkFormat)pref;
			}
		}
		if (g_swapchain_format != VK_FORMAT_UNDEFINED) {
			break;
		}
	}
	if (g_swapchain_format == VK_FORMAT_UNDEFINED) {
		g_swapchain_format = (VkFormat)formats[0];
	}
	LOGI("Chose swapchain format: 0x%x", (uint32_t)g_swapchain_format);

	// ONE atlas swapchain, sized worst-case over all modes × orientations
	// (multiview-tiling invariant). Allocated once here and never reallocated on a
	// mode switch / rotation; each frame the app renders the active mode's tiles
	// into sub-rects of this atlas (active_tile_dims + the tile-layout offsets) and
	// submits each projection view's subImage.imageRect = its tile rect. All views
	// reference this single swapchain (g_views[0]); the other g_views[] entries alias it.
	uint32_t aw = g_atlas_w, ah = g_atlas_h;
	if (aw == 0 || ah == 0) { // no mode info → 2x1 of the recommended rect
		aw = view_configs[0].recommendedImageRectWidth * 2;
		ah = view_configs[0].recommendedImageRectHeight;
	}
	// INV-4.2 / ADR-066 Amendment 2: never smaller than the worst case the
	// runtime states (display_info v28), so a live 3D-mode switch or a larger
	// declared entry always retiles into THIS swapchain. The statement is for
	// the current orientation, so it is combined per dimension with the
	// both-orientations mode bound above, which stays the fallback when the
	// runtime states none (all zero: an older runtime).
	{
		const uint32_t table_w = aw, table_h = ah;
		dxr::SizeFromWorstCase(g_render_worst_case, false, table_w, table_h, &aw, &ah);
		if (g_render_worst_case.maxAtlasWidthPixels == 0 || g_render_worst_case.maxAtlasHeightPixels == 0) {
			LOGW("Runtime states no rendering worst case (XR_DXR_display_info < v28): atlas %ux%u "
			     "from the start-up mode table",
			     aw, ah);
		} else {
			LOGI("Atlas sizing: mode table (both orientations) %ux%u, runtime worst case %ux%u -> %ux%u",
			     table_w, table_h, g_render_worst_case.maxAtlasWidthPixels,
			     g_render_worst_case.maxAtlasHeightPixels, aw, ah);
		}
	}
	g_views[0].width = aw;
	g_views[0].height = ah;

	XrSwapchainCreateInfo ci = {};
	ci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
	ci.format = g_swapchain_format;
	ci.sampleCount = view_configs[0].recommendedSwapchainSampleCount;
	ci.width = aw;
	ci.height = ah;
	ci.faceCount = 1;
	ci.arraySize = 1;
	ci.mipCount = 1;
	res = xrCreateSwapchain(g_session, &ci, &g_views[0].swapchain);
	if (res != XR_SUCCESS) {
		log_xr_result("xrCreateSwapchain", res);
		return false;
	}
	uint32_t img_count = 0;
	res = xrEnumerateSwapchainImages(g_views[0].swapchain, 0, &img_count, nullptr);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainImages(count)", res);
		return false;
	}
	if (img_count > 8) {
		img_count = 8;
	}
	for (uint32_t j = 0; j < img_count; ++j) {
		g_views[0].images[j].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
	}
	res = xrEnumerateSwapchainImages(
	    g_views[0].swapchain, img_count, &img_count,
	    reinterpret_cast<XrSwapchainImageBaseHeader *>(g_views[0].images));
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainImages(fill)", res);
		return false;
	}
	g_views[0].image_count = img_count;
	// Alias: all projection views share the one atlas swapchain. destroy_all()
	// therefore destroys g_views[0] ONLY — destroying every entry would call
	// xrDestroySwapchain N times on the same handle.
	for (uint32_t i = 1; i < g_view_count; ++i) {
		g_views[i] = g_views[0];
	}
	LOGI("Atlas swapchain: %ux%u, %u images, %u views", aw, ah, img_count, g_view_count);
	return true;
}

bool
create_reference_space()
{
	XrReferenceSpaceCreateInfo ci = {};
	ci.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
	ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	ci.poseInReferenceSpace.orientation = {0, 0, 0, 1};
	ci.poseInReferenceSpace.position = {0, 0, 0};
	XrResult res = xrCreateReferenceSpace(g_session, &ci, &g_app_space);
	log_xr_result("xrCreateReferenceSpace(LOCAL)", res);
	return res == XR_SUCCESS;
}

// Initialize the 3DGS renderer against the runtime's Vulkan resources.
bool
gs_init(const char *files_dir)
{
	// MSAA default on Android: 2x. On a 2560x1600 tablet (Adreno 740) 4x costs
	// about 17.7 ms of GPU per frame and the viewer weaves ~49 times a second
	// on a 60 Hz panel; 2x brings it to ~14.5 ms and 59-60 fps. A 1080x2400
	// phone holds 60 at either level, so it gets the same 2x: one look on every
	// device, and more GPU headroom. 1x is no better than 2x in practice: the
	// GPU governor drops the clock and fps falls to ~54. debug.dxr.mv.msaa
	// still overrides.
	g_model.setDefaultMsaa(2);
	LOGI("MSAA default 2x on Android (debug.dxr.mv.msaa overrides)");
	if (!g_model.init(g_vk_instance, g_vk_phys_device, g_vk_device, g_vk_queue,
	               g_vk_queue_family, g_views[0].width, g_views[0].height)) {
		LOGE("ModelRenderer::init failed");
		return false;
	}
	// Frame cost (#168, measured on an Adreno 740 phone). An earlier comment
	// here said fps was "capped by the runtime weave/present (~14 fps), not app
	// compute". That was wrong, and it was a gaussian-splat comment besides:
	// this renderer draws a glTF mesh, there are no gaussians. simpleperf put
	// ~80% of this thread's CPU inside xrEndFrame, in the Adreno driver
	// allocating and zeroing fresh GPU memory for the runtime's per-frame
	// sRGB->UNORM staging copy (see the note at the swapchain format choice),
	// and the rest of the frame was this app's own per-tile submit +
	// vkQueueWaitIdle, which alternated CPU and GPU so the GPU governor
	// settled at its lowest clock. Tiles are now one non-waited submit per
	// frame (beginFrame / endFrame); #168 has the before/after numbers.
	g_model_ready = true;
	{
		// Render quality: debug.dxr.mv.quality (auto, full, balanced, performance) overrides
		// the remembered choice for this launch.
		char prop[PROP_VALUE_MAX] = {};
		__system_property_get("debug.dxr.mv.quality", prop);
		LOGI("%s", g_quality.init(files_dir != nullptr ? files_dir : "", prop, steady_s(),
		                          (int64_t)std::time(nullptr)).c_str());
		g_model.setRenderScale(g_quality.scaleNow());
	}
	LOGI("ModelRenderer initialized (atlas %ux%u)", g_views[0].width, g_views[0].height);
	return true;
}

// A model is on screen (g_loads swapped it in): its title, and the auto-frame.
void
frame_loaded_model(const char *path)
{
	LOGI("Loaded model: %s", path);
	// Auto-rotate for the new model (common/model_auto_rotate.h): off for a model
	// with animation clips (the clip is the motion), on for a static one. The
	// dock's Auto-rotate toggles it after; a view reset keeps that choice.
	g_auto_rotate = modelviewer::AutoRotateAtLoad(g_model.hasAnimations(), false);
	LOGI("auto-rotate %s at load (%s model)", g_auto_rotate ? "on" : "off",
	     g_model.hasAnimations() ? "animated" : "static");
	// Two or more clips: Auto (common/model_clip_sequencer.h).
	g_auto_animation.modelLoaded(g_model, false);
	if (g_auto_animation.on()) LOGI("Auto animation: on at load");
	{
		const char *slash = std::strrchr(path, '/');
		g_model_title = slash != nullptr ? slash + 1 : path;
	}

	// Auto-frame: recenter on the model and pick a push-back distance from the
	// scene extent so it starts at a comfortable size.
	float ext[3] = {1.0f, 1.0f, 1.0f};
	if (g_model.getRobustSceneBounds(0.05f, 0.95f, g_scene_center, ext)) {
		// The world-unit normalisation stays on the full BOX (it only rescales
		// units for the clip range; the fit below is scale-invariant).
		float maxe = ext[0] > ext[1] ? ext[0] : ext[1];
		if (ext[2] > maxe) {
			maxe = ext[2];
		}
		// Robust centring (#192, the default on every leg; common/model_fit.h
		// is the desktop twin, mirrored by the web SDK's addModel,
		// displayxr-web#327/#330): the recentre point becomes the PIVOT
		// (area-weighted median x, box centre y, area-weighted median z), the
		// screen plane follows the turn through a separate slide (a third of the
		// depth in front of the glass, g_screen_plane), and the
		// extents the fit frames are the 1st-99th percentile, capped so the
		// full box (measured about the pivot) stays within 90% of the viewport.
		// A thin outlier (tail, antenna) no longer drags any of the three.
		// `setprop debug.dxr.mv.center box` restores the bounding-box rule.
		{
			char prop[PROP_VALUE_MAX] = {};
			const bool want_box =
			    __system_property_get("debug.dxr.mv.center", prop) > 0 && std::strcmp(prop, "box") == 0;
			const float box_c[3] = {g_scene_center[0], g_scene_center[1], g_scene_center[2]};
			const float box_e[3] = {ext[0], ext[1], ext[2]};
			float rc[3], rext[3], zdp = 0.0f;
			g_turn_r99 = g_turn_rmax = 0.0f;
			const char *how = "box (debug.dxr.mv.center=box)";
			g_screen_shift = 0.0f;
			g_robust_delta[0] = g_robust_delta[1] = g_robust_delta[2] = 0.0f;
			g_screen_plane.setFixed(0.0f);
			if (!want_box) {
				if (g_model.getCenteringFrame(kAutoFitFill, rc, rext, &zdp)) {
					for (int i = 0; i < 3; ++i) {
						g_robust_delta[i] = rc[i] - g_scene_center[i];
						g_scene_center[i] = rc[i];
						ext[i] = rext[i];
					}
					g_screen_shift = rc[2] - zdp;
					if (!g_model.getTurnRadii(&g_turn_r99, &g_turn_rmax)) g_turn_r99 = g_turn_rmax = 0.0f;
					const bool has_front = __system_property_get("debug.dxr.mv.shift_angle", prop) > 0;
					const float front = modelviewer::DepthFrontFromString(has_front ? prop : nullptr);
					g_front_forced = has_front;
					g_screen_plane.set(g_model.getDepthPoints(), rc, front, g_screen_shift);
					if (g_screen_plane.followsTurn()) {
						LOGI("Screen plane: follows the turn, %.3f of the depth in front of the glass", front);
						how = "robust, screen plane follows the turn";
					} else {
						how = "robust, screen plane fixed at load";
					}
				} else {
					how = "box (no surface stats)";
				}
			}
			LOGI("Centering: %s - box centre=(%.3f,%.3f,%.3f) extent=(%.3f,%.3f,%.3f) -> "
			     "pivot=(%.3f,%.3f,%.3f) screen-plane z=%.3f fit extent=(%.3f,%.3f,%.3f)",
			     how, box_c[0], box_c[1], box_c[2], box_e[0], box_e[1], box_e[2], g_scene_center[0],
			     g_scene_center[1], g_scene_center[2], g_scene_center[2] - g_screen_shift, ext[0],
			     ext[1], ext[2]);
		}
		// Normalize to kTargetSize metres. Framing depends on the locate path
		// (#396 W7): under XR_DXR_view_rig the world is display-anchored — the
		// virtual display plane sits at the identity rig pose (origin), so the
		// model frames AT screen depth with NO forward push, and the rig's
		// virtual display height fits the scaled model.
		// Without the rig keep the legacy fixed push (raw views, 0.01/100 clips).
		g_fit_scale = (maxe > 1e-4f) ? kTargetSize / maxe : 1.0f;
		g_scene_scale.store(g_fit_scale, std::memory_order_relaxed);
		g_scene_push.store(g_has_view_rig ? 0.0f : 0.45f, std::memory_order_relaxed);

		// Width-aware fit: the scaled model caps at kAutoFitFill of the
		// viewport in BOTH axes, so a wide model is bound by width instead of
		// overflowing the sides. THE HORIZONTAL EXTENT IS THE SWEPT DIAGONAL
		// hypot(W, D), not the width: the turntable swings depth into the
		// horizontal, so a deep model fitted face-on overflows the moment it
		// turns — and the page's rule (common/model_fit.h, which the desktop
		// legs use) does the same, which is what keeps an undocked model the
		// same apparent size as the tile it came from. Live canvas px when a
		// frame has landed, else the active mode's panel px (this runs before
		// the first frame). Mirrors common/model_fit.h over displayxr-common
		// auto_fit.h AutoFitVHeight — inlined because the Android leg does not
		// pull displayxr-common.
		// Live canvas > app window > native panel. The panel is LAST because
		// it is orientation-blind: display-derived px stay 2560x1600 in
		// portrait, where the real viewport is 1600x2560, and the fit then
		// stays height-bound and the model overflows sideways.
		uint32_t vp_w = g_win_px_w.load(std::memory_order_relaxed);
		uint32_t vp_h = g_win_px_h.load(std::memory_order_relaxed);
		if (vp_w == 0 || vp_h == 0) {
			vp_w = g_native_win_px_w.load(std::memory_order_relaxed);
			vp_h = g_native_win_px_h.load(std::memory_order_relaxed);
		}
		// The whole of it, chrome or not (common/model_safe_area.h). Only the
		// comparison knob takes the chrome off: then the fit's viewport is the rect
		// the chrome leaves, the vH comes back to the window's below and the model
		// is centred in that rect.
		if (vp_w == 0 || vp_h == 0) {
			vp_w = g_disp_px_w;
			vp_h = g_disp_px_h;
		}
		g_fit_safe = chrome_safe_area(vp_w, vp_h);
		if (vp_w > 0 && vp_h > 0) {
			float sw = (float)vp_w, sh = (float)vp_h;
			modelviewer::SafeViewport(g_fit_safe, sw, sh);
			vp_w = std::max<uint32_t>(1, (uint32_t)std::lround(sw));
			vp_h = std::max<uint32_t>(1, (uint32_t)std::lround(sh));
		}
		if (vp_w == 0 || vp_h == 0) {
			vp_w = g_disp_px_w;
			vp_h = g_disp_px_h;
		}
		// The web rule on a landscape canvas, the portrait rule below aspect 1
		// (common/model_fit.h, shared with the desktop legs): in portrait the
		// opening pose fills the width and the turn only has to stay on the
		// canvas, instead of the box diagonal at 80%.
		const float scaled_ext[3] = {ext[0] * g_fit_scale, ext[1] * g_fit_scale, ext[2] * g_fit_scale};
		const modelviewer::FitContent content =
		    modelviewer::MakeFitContent(scaled_ext, g_turn_r99 * g_fit_scale, g_turn_rmax * g_fit_scale);
		const float fit_d = content.extentD;
		const float fit_w = content.sweptW; // swept
		const float fit_h = content.extentH;
		const bool have_vp = (vp_w > 0 && vp_h > 0);
		const float vp_aspect = have_vp ? ((float)vp_w / (float)vp_h) : 0.0f;
		float vh = have_vp ? modelviewer::FitVHeightContent(content, (float)vp_w, (float)vp_h, kAutoFitFill)
		                   : fit_h / kAutoFitFill;
		if (!have_vp && fit_d / kFitDepthLimit > vh) {
			vh = fit_d / kFitDepthLimit;
		}
		g_rig_vh = ((vh > 1e-3f) ? vh : kTargetSize / kAutoFitFill) * modelviewer::SafeVHeightScale(g_fit_safe);
		// Cache for the viewport-change refit. The extents are CONTENT
		// properties, so a rotation re-derives the base without re-measuring.
		g_fit_ext_w = fit_w;
		g_fit_ext_h = fit_h;
		g_fit_ext_d = fit_d;
		g_fit_rest_w = content.restW;
		g_fit_turn_w = content.turnW;
		g_fit_vp_aspect = have_vp ? vp_aspect : 0.0f;
		g_refit_t = 1.0f; // landed
		const char *bound_by = !have_vp ? "height (no viewport)"
		                                : modelviewer::FitBoundByContent(content, vp_aspect, kAutoFitFill);
		LOGI("scene center=(%.2f,%.2f,%.2f) extent W=%.2f H=%.2f D=%.2f "
		     "viewport=%ux%u (aspect %.3f) bound-by=%s push=%.2f rig_vh=%.2f",
		     g_scene_center[0], g_scene_center[1], g_scene_center[2], ext[0], ext[1], ext[2],
		     vp_w, vp_h, vp_aspect, bound_by,
		     g_scene_push.load(std::memory_order_relaxed), g_rig_vh);
	}
	g_quality.loaded(steady_s());
	g_scene_loaded.store(true, std::memory_order_relaxed);
}

// Load a glTF from a filesystem path, in the background (g_loads). `landed` runs on
// android_main between frames once it is on screen and framed (ok = true), or failed
// (ok = false: the old model stays). `stage` runs on the worker first (an APK asset is
// copied out there). False: nothing to load into yet.
bool
load_model_path(const std::string &path, std::function<void(bool ok)> landed,
                modelviewer::ModelLoadQueue::Stage stage = modelviewer::ModelLoadQueue::Stage())
{
	if (!g_model_ready) {
		return false;
	}
	g_loads.Load(
	    g_model, path,
	    [landed](const modelviewer::ModelLoadOutcome &o) {
		    if (o.ok) {
			    frame_loaded_model(o.path.c_str());
		    } else {
			    LOGE("ModelRenderer: could not load %s", o.requested.c_str());
		    }
		    if (landed) landed(o.ok);
	    },
	    std::move(stage));
	return true;
}

// A new model frames at once: no glide or spin carried over from the old one.
void
reset_view_for_new_model()
{
	{
		std::lock_guard<std::mutex> lk(g_orbit_mutex);
		g_orbit.stop();
		g_orbit_reset_to_turntable = false;
		tb_clear();
	}
	g_user_rotated.store(false, std::memory_order_relaxed);
	g_spin_yaw.store(0.0f, std::memory_order_relaxed);
	g_spin_ramp = 1.0f;
	g_spin_hold_until = 0.0;
}

// Load kSampleModels[idx]: the worker copies it out of the APK assets into app-private
// storage (the glTF loader takes a filesystem path; AAssetManager may be used from any
// thread), then reads it. `reset_view`: a switch, which frames the new model afresh.
bool
load_model_index(struct android_app *app, int idx, bool reset_view = false)
{
	if (idx < 0 || idx >= kModelCount) {
		idx = 0;
	}
	const char *name = mvbrowser::kSampleModels[idx].file;
	AAssetManager *mgr = app->activity->assetManager;
	const std::string path = std::string(app->activity->internalDataPath) + "/" + name;
	auto stage = [mgr, name](std::string &out, const std::atomic<bool> &cancel) {
		if (cancel.load()) return false;
		AAsset *asset = AAssetManager_open(mgr, name, AASSET_MODE_STREAMING);
		if (asset == nullptr) {
			LOGE("%s not found in assets", name);
			return false;
		}
		bool ok = false;
		FILE *f = std::fopen(out.c_str(), "wb");
		if (f != nullptr) {
			ok = true;
			char buf[1 << 16];
			int n = 0;
			while (ok && (n = AAsset_read(asset, buf, sizeof(buf))) > 0) {
				ok = std::fwrite(buf, 1, (size_t)n, f) == (size_t)n && !cancel.load();
			}
			ok = ok && n == 0;
			ok = (std::fclose(f) == 0) && ok;
		}
		AAsset_close(asset);
		if (!ok && !cancel.load()) LOGE("failed to stage %s to %s", name, out.c_str());
		return ok;
	};
	return load_model_path(
	    path,
	    [idx, reset_view](bool ok) {
		    if (!ok) return;
		    if (reset_view) reset_view_for_new_model();
		    g_thumbs.Cancel();  // a bundled sample keeps its committed thumbnail
		    g_model_index.store(idx, std::memory_order_relaxed);
	    },
	    stage);
}

void
handle_session_state(XrSessionState new_state)
{
	g_session_state = new_state;
	switch (new_state) {
	case XR_SESSION_STATE_READY: {
		XrSessionBeginInfo begin = {};
		begin.type = XR_TYPE_SESSION_BEGIN_INFO;
		begin.primaryViewConfigurationType = g_view_config_type;
		XrResult res = xrBeginSession(g_session, &begin);
		log_xr_result("xrBeginSession", res);
		if (res == XR_SUCCESS) {
			g_session_running = true;
		}
		break;
	}
	case XR_SESSION_STATE_STOPPING: {
		XrResult res = xrEndSession(g_session);
		log_xr_result("xrEndSession", res);
		g_session_running = false;
		break;
	}
	case XR_SESSION_STATE_EXITING:
	case XR_SESSION_STATE_LOSS_PENDING:
		g_exit_requested = true;
		break;
	default:
		break;
	}
}

void
poll_xr_events()
{
	for (;;) {
		XrEventDataBuffer ev = {};
		ev.type = XR_TYPE_EVENT_DATA_BUFFER;
		XrResult res = xrPollEvent(g_instance, &ev);
		if (res == XR_EVENT_UNAVAILABLE) {
			break;
		}
		if (res != XR_SUCCESS) {
			log_xr_result("xrPollEvent", res);
			break;
		}
		if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
			const auto *e = reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
			if (e->session == g_session) {
				LOGI("session state -> %d", (int)e->state);
				handle_session_state(e->state);
			}
		} else if (ev.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
			const auto *e = reinterpret_cast<const XrEventDataRenderingModeChangedDXR *>(&ev);
			LOGI("rendering mode changed: %u -> %u", e->previousModeIndex, e->currentModeIndex);
			g_rmode_current.store(e->currentModeIndex, std::memory_order_relaxed);
			g_quality.hold(steady_s());
		} else if (ev.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR) {
			// display_info v27 (ADR-066): a screen's 3D mode was switched live --
			// the table changed, the active index need not. Re-read the table,
			// adopt the event's active index and retile: the per-frame view count,
			// tile grid and tile size all follow from the g_rmode_* arrays. The
			// atlas swapchain is NEVER recreated (ADR-066 Amendment 2).
			dxr::RenderingModeTableChange change;
			const auto *e = reinterpret_cast<const XrEventDataRenderingModeTableChangedDXR *>(&ev);
			if (e->session == g_session &&
			    dxr::DecodeRenderingModeTableChanged(reinterpret_cast<const XrEventDataBaseHeader *>(&ev),
			                                         &change)) {
				LOGI("rendering mode table changed (active mode %u): re-reading it",
				     change.activeModeIndex);
				g_quality.hold(steady_s());
				if (g_pfnEnumModes != nullptr) {
					g_mode_table.refresh(g_pfnEnumModes, g_session);
					apply_mode_table();
				}
				if (change.activeModeIndex < g_rmode_count) {
					g_rmode_current.store(change.activeModeIndex, std::memory_order_relaxed);
				}
				if (change.recreateSwapchains) {
					static bool s_recreate_logged = false;
					if (!s_recreate_logged) {
						s_recreate_logged = true;
						LOGW("rendering mode table change sets the reserved recreate bit; ignored "
						     "-- keeping the worst-case-sized atlas swapchain (ADR-066 Amendment 2)");
					}
				}
			}
		} else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
			g_exit_requested = true;
		}
	}
}

// ── The viewer chrome's state and presses (model_common/browser/browser_hud.h) ──
// Both run on android_main, inside render_frame (the renderer is not thread-safe).

mvbrowser::ViewerState
build_viewer_state(float hud_w, float hud_h)
{
	mvbrowser::ViewerState v;
	v.title = g_model_title;
	v.library = mvbrowser::available();
	v.touch = true;
	// A model is loading: the wait animation in place of the old model.
	v.loading = g_loads.UpdateWait(g_model, mvbrowser::available());
	bool any3d = false, requestable3d = false;
	for (const XrDisplayRenderingModeInfoDXR &m : g_mode_table.modes()) {
		if (!m.hardwareDisplay3D) continue;
		any3d = true;
		if (m.isRequestable) requestable3d = true;
	}
	const uint32_t cur = g_rmode_current.load(std::memory_order_relaxed);
	v.have3D = any3d;
	v.mode_locked = !requestable3d || g_pfnReqMode == nullptr;
	v.is3D = cur < 8 && g_rmode_vc[cur] > 1;
	v.mode_busy = g_mode_switch.active();
	v.has_animations = g_model.hasAnimations();
	v.playing = v.has_animations && !g_model.isPaused();
	for (int i = 0; i < g_model.animationCount(); ++i) {
		std::string name;
		float dur = 0.0f;
		if (!g_model.getAnimationInfo(i, name, dur)) continue;
		char d[32];
		std::snprintf(d, sizeof(d), "%.1f s", dur);
		v.clips.push_back(name.empty() ? "Clip " + std::to_string(i + 1) : name);
		v.clip_details.push_back(d);
	}
	v.clip = g_model.activeAnimation();
	v.clip_auto = g_auto_animation.on();
	v.clip_auto_idle = g_auto_animation.hasIdle();
	v.auto_rotate = g_auto_rotate;
	v.see_through_available = false;  // the Android window has no see-through mode
	v.lighting = g_model.lightingModeName();
	char ev[32];
	std::snprintf(ev, sizeof(ev), "%+.2f EV", g_model.exposureEV());
	v.exposure = ev;
	v.tone = g_model.toneCurveName();
	if (!g_model.renderScaleForced()) {
		v.quality = g_quality.label();
		v.quality_detail = g_quality.detail();
	}
	mvbrowser::fill_depth_state(v, g_depth_settings, /*display_rig=*/g_has_view_rig, /*front=*/!g_front_forced);
	v.info = g_info_panel;
	if (g_info_panel) {
		char line[160];
		v.info_lines.push_back(g_model_title.empty() ? std::string("No model loaded") : "Model: " + g_model_title);
		std::snprintf(line, sizeof(line), "Mode: %s (%s)",
		              cur < 8 && g_rmode_names[cur][0] != '\0' ? g_rmode_names[cur] : "?", v.is3D ? "3D" : "2D");
		v.info_lines.push_back(line);
		std::snprintf(line, sizeof(line), "Lighting: %s  EV %+.2f  Tone: %s", g_model.lightingModeName(),
		              g_model.exposureEV(), g_model.toneCurveName());
		v.info_lines.push_back(line);
		std::snprintf(line, sizeof(line), "Window: %.0fx%.0f px", hud_w, hud_h);
		v.info_lines.push_back(line);
		for (const std::string &l :
		     g_render_info.lines(steady_s(), g_quality, g_model.renderScale(), g_model.renderScaleForced()))
			v.info_lines.push_back(l);
	}
	// Insets: the system bars and the cutout (fractions from MainActivity) in HUD px.
	v.insets[0] = g_inset_frac[0].load(std::memory_order_relaxed) * hud_w;
	v.insets[1] = g_inset_frac[1].load(std::memory_order_relaxed) * hud_h;
	v.insets[2] = g_inset_frac[2].load(std::memory_order_relaxed) * hud_w;
	v.insets[3] = g_inset_frac[3].load(std::memory_order_relaxed) * hud_h;
	return v;
}

void
handle_viewer_press(const mvbrowser::ViewerPress &p)
{
	if (mvbrowser::handle_depth_press(p, g_depth_settings)) {
		LOGI("3D settings: depth %s, in front %s, %s", g_depth_settings.depthLabel().c_str(),
		     g_depth_settings.frontLabel().c_str(), g_depth_settings.followsTurn() ? "keeps position" : "fixed");
		return;
	}
	switch (p.action) {
	case mvbrowser::ViewerAction::Back:
		if (!mvbrowser::request_show()) g_open_picker_request.store(true, std::memory_order_relaxed);
		break;
	case mvbrowser::ViewerAction::Open: g_open_picker_request.store(true, std::memory_order_relaxed); break;
	case mvbrowser::ViewerAction::Mode2D:
	case mvbrowser::ViewerAction::Mode3D: {
		// Through dxr::ModeSwitch (g_ms_want), as every other mode request here.
		const bool want3d = p.action == mvbrowser::ViewerAction::Mode3D;
		for (const XrDisplayRenderingModeInfoDXR &m : g_mode_table.modes()) {
			if (!m.isRequestable) continue;
			if (want3d ? m.hardwareDisplay3D : (!m.hardwareDisplay3D && m.viewCount == 1)) {
				g_ms_want = (int32_t)m.modeIndex;
				break;
			}
		}
		break;
	}
	case mvbrowser::ViewerAction::PlayPause: g_model.setPaused(!g_model.isPaused()); break;
	case mvbrowser::ViewerAction::Clip:
		if (p.option >= 0 && p.option < g_model.animationCount()) {
			g_model.setPaused(false);
			g_auto_animation.select(g_model, p.option);
		}
		break;
	case mvbrowser::ViewerAction::ClipAuto:
		g_model.setPaused(false);
		g_auto_animation.turnOn(g_model);
		break;
	case mvbrowser::ViewerAction::AutoRotate:
		g_auto_rotate = !g_auto_rotate;
		LOGI("auto-rotate %s", g_auto_rotate ? "on" : "off");
		break;
	case mvbrowser::ViewerAction::Reset:
		g_reset_view_request.store(true, std::memory_order_relaxed);
		mvbrowser::chrome_note_reset();  // the kit's "View reset" chip
		break;
	case mvbrowser::ViewerAction::Lighting:
		g_model.cycleLightingMode();
		LOGI("lighting: %s", g_model.lightingModeName());
		break;
	case mvbrowser::ViewerAction::ExposureDown:
	case mvbrowser::ViewerAction::ExposureUp:
		g_model.setExposureEV(g_model.exposureEV() +
		                      (p.action == mvbrowser::ViewerAction::ExposureUp ? 0.25f : -0.25f));
		break;
	case mvbrowser::ViewerAction::Tone: g_model.cycleToneCurve(); break;
	case mvbrowser::ViewerAction::QualityNext:
	case mvbrowser::ViewerAction::QualityPrev:
		g_quality.step(p.action == mvbrowser::ViewerAction::QualityNext ? +1 : -1, steady_s());
		g_model.setRenderScale(g_quality.scaleNow());  // before beginFrame(): every view of this frame
		LOGI("Render quality: %s, scale=%.2f", g_quality.label(), g_quality.scaleNow());
		break;
	case mvbrowser::ViewerAction::Info: g_info_panel = !g_info_panel; break;
	case mvbrowser::ViewerAction::SeeThrough: break;  // not offered here
	default: break;  // the 3D settings, above
	}
}

bool
render_frame()
{
	XrFrameWaitInfo wait_info = {};
	wait_info.type = XR_TYPE_FRAME_WAIT_INFO;
	XrFrameState frame_state = {};
	frame_state.type = XR_TYPE_FRAME_STATE;
	XrResult res = xrWaitFrame(g_session, &wait_info, &frame_state);
	if (res != XR_SUCCESS) {
		log_xr_result("xrWaitFrame", res);
		return false;
	}
	XrFrameBeginInfo begin_info = {};
	begin_info.type = XR_TYPE_FRAME_BEGIN_INFO;
	res = xrBeginFrame(g_session, &begin_info);
	/*
	 * XR_FRAME_DISCARDED is a SUCCESS code (+9), not an error. Testing
	 * `!= XR_SUCCESS` bailed here WITHOUT calling xrEndFrame — and the runtime
	 * clears its `frame_started` flag ONLY in xrEndFrame. So one discarded
	 * frame latched the session permanently: every later xrBeginFrame returned
	 * XR_FRAME_DISCARDED, this branch skipped xrEndFrame again, and the loop
	 * spun at ~375 calls/sec pegging a core with nothing reaching the screen.
	 * Observed on an NP02J as a hard "app froze" with no crash and no error.
	 *
	 * XR_FAILED() tests result < 0, so a discard now falls through and we still
	 * reach xrEndFrame, which is what lets the runtime recover. Rendering is
	 * separately gated on frame_state.shouldRender.
	 */
	if (XR_FAILED(res)) {
		log_xr_result("xrBeginFrame", res);
		return false;
	}

	XrCompositionLayerProjectionView projection_views[kMaxViews] = {};
	bool rendered = false;
	// The in-app browser (browser_hud.h), laid out before the projection: its 3D grid is
	// drawn there, in place of the model.
	XrCompositionLayerWindowSpaceDXR browser_layer = {};
	bool browser_drawn = false;
	bool model_drawn = false;  // the views show the model, not the Library's 3D grid
	uint32_t submitted_view_count = g_view_count;
	if (frame_state.shouldRender && g_scene_loaded.load(std::memory_order_relaxed)) {
		XrViewState view_state = {};
		view_state.type = XR_TYPE_VIEW_STATE;
		XrViewLocateInfo locate_info = {};
		locate_info.type = XR_TYPE_VIEW_LOCATE_INFO;
		locate_info.viewConfigurationType = g_view_config_type;
		locate_info.displayTime = frame_state.predictedDisplayTime;
		locate_info.space = g_app_space;

		// W7 (#396): chain the display rig so the runtime returns render-ready
		// off-axis views (server-side Kooima over IPC on Android, #510/#513).
		// Identity rig pose — this app orbits the model, not the camera. The
		// raw channel reports the DP's display-space eyes + tracking state.
		XrDisplayRigDXR display_rig = {XR_TYPE_DISPLAY_RIG_DXR};
		XrViewDisplayRawDXR view_raw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
		const XrPosef rig_pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
		// Viewport-change refit: the live canvas rect is orientation-aware, so
		// a rotation shows up here as a new aspect. Gate on the ASPECT, not the
		// pixel size -- an intermediate size mid-rotation that lands on the same
		// aspect must not retrigger -- and RETARGET in flight rather than
		// restarting, so a two-step settle cannot snap back.
		{
			// The refit frames against the same rect as the load fit (common/
			// model_safe_area.h), so cw/ch below are THAT rect's: the whole window, or
			// under the comparison knob the rect the chrome leaves (then the vH is
			// scaled back to the window's when it lands).
			const uint32_t win_w = g_win_px_w.load(std::memory_order_relaxed);
			const uint32_t win_h = g_win_px_h.load(std::memory_order_relaxed);
			const modelviewer::SafeArea safe_now = chrome_safe_area(win_w, win_h);
			float safe_w = (float)win_w, safe_h = (float)win_h;
			modelviewer::SafeViewport(safe_now, safe_w, safe_h);
			const uint32_t cw = win_w > 0 ? std::max<uint32_t>(1, (uint32_t)std::lround(safe_w)) : 0;
			const uint32_t ch = win_h > 0 ? std::max<uint32_t>(1, (uint32_t)std::lround(safe_h)) : 0;
			if (cw > 0 && ch > 0 && g_fit_ext_h > 0.0f) {
				const float a = (float)cw / (float)ch;
				// DEBOUNCE. A rotation passes through transient window sizes
				// before settling -- measured 1600x2500 (system bars still
				// laying out) on the way to 1600x2560. Their aspect differs by
				// ~2.4%, far more than the equality epsilon, so refitting on
				// them produced a visible shrink-then-grow: two transitions
				// 0.6 s apart, which reads as a stutter on the first rotation.
				// Require the new aspect to HOLD before committing to it.
				static float s_pending_a = 0.0f;
				static int64_t s_pending_since_ns = 0;
				struct timespec ts_dbnc;
				clock_gettime(CLOCK_MONOTONIC, &ts_dbnc);
				const int64_t now_dbnc =
				    (int64_t)ts_dbnc.tv_sec * 1000000000ll + ts_dbnc.tv_nsec;
				// Gate on a RELATIVE aspect change, not an absolute epsilon.
				// Measured: rotating passes through 1600x2500 (nav-bar insets)
				// and HOLDS it for ~770 ms before settling at 1600x2560 -- far
				// too long for a time debounce to absorb without making every
				// real rotation feel laggy. But that transient is only a 2.4%
				// aspect change, while an actual rotation is ~156%. Below this
				// threshold a refit costs more than it buys: the animation is
				// visible, the framing gain is not.
				constexpr float kMinAspectChange = 0.05f; // 5%
				// A load with NO viewport yet (the canvas arrives with the
				// first frame, so the load-time fit was height-only and stored
				// aspect 0) must count as "differs": the first valid aspect IS
				// the refit that replaces that bootstrap. Guarding on a prior
				// aspect > 0 here silently disabled the mechanism for exactly
				// that case -- caught on device as `zone=0x0` at load followed
				// by no refit ever, on rotation or otherwise.
				const bool differs =
				    (g_fit_vp_aspect <= 0.0f) ||
				    (std::fabs(a - g_fit_vp_aspect) / g_fit_vp_aspect > kMinAspectChange);
				if (!differs) {
					s_pending_since_ns = 0;
				} else if (std::fabs(a - s_pending_a) > 1e-3f) {
					s_pending_a = a;          // a new candidate; restart the clock
					s_pending_since_ns = now_dbnc;
				}
				const bool settled =
				    differs && s_pending_since_ns != 0 &&
				    (now_dbnc - s_pending_since_ns) > 120000000ll; // 120 ms
				if (settled) {
					s_pending_since_ns = 0;
					modelviewer::FitContent content;
					content.sweptW = g_fit_ext_w;
					content.restW = g_fit_rest_w;
					content.turnW = g_fit_turn_w;
					content.extentH = g_fit_ext_h;
					content.extentD = g_fit_ext_d;
					const float vh = modelviewer::FitVHeightContent(content, (float)cw, (float)ch, kAutoFitFill);
					if (vh > 1e-3f) {
						g_refit_from = g_rig_vh;
						g_fit_safe = safe_now;
						g_refit_to = vh * modelviewer::SafeVHeightScale(safe_now);
						g_refit_t = 0.0f;
						g_fit_vp_aspect = a;
						LOGI("refit: viewport=%ux%u aspect=%.3f base %.2f -> %.2f "
						     "(scene scale %.2f preserved)",
						     cw, ch, a, g_refit_from, vh,
						     g_scene_scale.load(std::memory_order_relaxed));
					}
				}
			}
			// Sample the clock EVERY frame, not just while a transition runs.
			// refit_dt_s() keeps a static prev_ns: calling it only inside the
			// branch let prev_ns go stale between rotations, so the first tick
			// of a new transition saw "time since the last one ended", clamped
			// to 100 ms -- half the 200 ms duration. The move jumped 50% in one
			// frame and then eased the rest, which reads as a stutter at the
			// start of every rotation.
			const float dt_s = refit_dt_s();
			if (g_refit_t < 1.0f) {
				g_refit_t += dt_s / kRefitDurationS;
				if (g_refit_t > 1.0f) g_refit_t = 1.0f;
				g_rig_vh = g_refit_from +
				           (g_refit_to - g_refit_from) * refit_curve(g_refit_t);
			}
		}
		const float rig_vh = g_rig_vh;
		if (g_has_view_rig) {
			display_rig.pose = rig_pose;
			display_rig.virtualDisplayHeight = rig_vh;  // pinch zoom scales the model, not vH
			display_rig.ipdFactor = g_ms_ipd;           // dxr::ModeSwitch, this frame
			display_rig.parallaxFactor = g_ms_parallax; // (the 3D depth setting when idle in 3D)
			display_rig.perspectiveFactor = 1.0f;
			locate_info.next = &display_rig;
			view_state.next = &view_raw;
		}

		XrView views[kMaxViews] = {};
		for (uint32_t i = 0; i < kMaxViews; ++i) {
			views[i].type = XR_TYPE_VIEW;
		}
		uint32_t located = 0;
		res = xrLocateViews(g_session, &locate_info, &view_state, kMaxViews, &located, views);
		// Multiview-tiling invariant: submit the ACTIVE mode's view count — 2D = 1
		// tile (1x1), 3D = 2 tiles (2x1). Each tile is rendered at the active tile
		// size (display × view_scale; computed below once g_win_px is fresh) into a
		// sub-rect of the worst-case swapchain, and submitted as subImage.imageRect.
		// The runtime z-fix (displayxr-runtime#538) keeps the 2D eye distance right.
		// INV-3.1 clamp — min(active mode, located, view-config/atlas capacity).
		// g_view_count is what the ONE atlas swapchain was worst-case-sized for
		// (arraySize is 1: the views are tiles in image 0, so tile capacity is the
		// slice bound). Log ONCE per disagreeing combination, never per frame, and
		// never drop to a zero-view projection layer.
		const uint32_t mode = g_rmode_current.load(std::memory_order_relaxed);
		const uint32_t mode_vc = (mode < 8 && g_rmode_vc[mode] > 0) ? g_rmode_vc[mode] : g_view_count;
		uint32_t view_count = mode_vc;
		if (g_view_count < view_count)
			view_count = g_view_count;
		if (view_count > kMaxViews)
			view_count = kMaxViews;
		// `located` is the last bound. A FAILED locate leaves it 0, which
		// collapses view_count to 0 so the `>= 1` guard below still skips the
		// frame (pre-existing behaviour); that is a transient miss, not a count
		// disagreement, so only a non-zero located short of the mode count is
		// worth a line.
		const bool located_short = (located > 0 && located < view_count);
		if (located < view_count) {
			view_count = located;
		}
		if (located_short || (located > 0 && view_count != mode_vc)) {
			static uint32_t s_last_clamp_key = 0;
			const uint32_t key = (mode_vc << 16) | ((located & 0xffu) << 8) | (g_view_count & 0xffu);
			if (key != s_last_clamp_key) {
				s_last_clamp_key = key;
				LOGW("[INV-3.1] submitted view count clamped %u -> %u "
				     "(mode=%u located=%u viewConfig=%u, %s)",
				     mode_vc, view_count, mode_vc, located, g_view_count,
				     DxrViewConfigTypeName(g_view_config_type));
			}
		}
		if (res == XR_SUCCESS && view_count >= 1) {
			DXR_HW_DBG_ONCE("first xrLocateViews success");
			submitted_view_count = view_count;
			if (g_has_view_rig) {
				static bool rig_logged = false;
				if (!rig_logged) {
					rig_logged = true;
					LOGI("view_rig: located=%u raw_eyes=%u tracking=%d canvas=%dx%dpx %.3fx%.3fm",
					     located, view_raw.eyeCountOutput, (int)view_raw.isTracking,
					     view_raw.canvasRectPx.extent.width, view_raw.canvasRectPx.extent.height,
					     view_raw.canvasSizeMeters.width, view_raw.canvasSizeMeters.height);
				}
				// Live window px for the button bar (tap → fraction mapping
				// and bar aspect) — tracks rotation via the raw channel.
				if (view_raw.canvasRectPx.extent.width > 0 && view_raw.canvasRectPx.extent.height > 0) {
					g_win_px_w.store((uint32_t)view_raw.canvasRectPx.extent.width,
					                 std::memory_order_relaxed);
					g_win_px_h.store((uint32_t)view_raw.canvasRectPx.extent.height,
					                 std::memory_order_relaxed);
				}
			}
			// Active-mode tile size = display (held orientation, via the live canvas
			// px) × the mode's view_scale; tiles are laid out per the mode's grid
			// (cols×rows) inside the one worst-case atlas. tile_w/h drive both the
			// per-tile render viewport and each view's submitted subImage.imageRect.
			uint32_t tile_w = 0, tile_h = 0, cols = 1, rows = 1;
			{
				const uint32_t mode = g_rmode_current.load(std::memory_order_relaxed);
				cols = (mode < 8 && g_rmode_cols[mode] > 0) ? g_rmode_cols[mode] : 1;
				rows = (mode < 8 && g_rmode_rows[mode] > 0) ? g_rmode_rows[mode] : 1;
				uint32_t dw = g_win_px_w.load(std::memory_order_relaxed);
				uint32_t dh = g_win_px_h.load(std::memory_order_relaxed);
				if (dw == 0 || dh == 0) {
					dw = g_views[0].width / cols;
					dh = g_views[0].height / rows;
				}
				const float sx = (mode < 8 && g_rmode_scale_x[mode] > 0.0f) ? g_rmode_scale_x[mode] : 1.0f;
				const float sy = (mode < 8 && g_rmode_scale_y[mode] > 0.0f) ? g_rmode_scale_y[mode] : 1.0f;
				tile_w = (uint32_t)((float)dw * sx);
				tile_h = (uint32_t)((float)dh * sy);
				if (tile_w == 0) tile_w = dw;
				if (tile_h == 0) tile_h = dh;
				// Tiles must not overflow the atlas (cols×tile_w ≤ atlas_w, etc).
				const uint32_t max_tw = g_views[0].width / cols;
				const uint32_t max_th = g_views[0].height / rows;
				if (tile_w > max_tw) tile_w = max_tw;
				if (tile_h > max_th) tile_h = max_th;
			}
			// Model transform (recenter + scale + spin + trackball + push), the
			// same for every view. It goes to the renderer as the SCENE transform,
			// not folded into the view matrix: the renderer then moves the
			// geometry only and keeps the sky, the IBL and the lights in the
			// world, so the model turns inside a fixed environment (desktop #178).
			// Folded into the view it turned the whole world with the model, which
			// on screen is the camera orbiting, reflections frozen on the surface.
			Quat tb;
			{
				std::lock_guard<std::mutex> lk(g_orbit_mutex);
				tb = g_tb;
			}
			// Advance glTF animation (bind pose if the model has none) by the time
			// that passed, not by a fixed step: a clip plays at its own speed at
			// any frame rate.
			const float frame_dt = frame_dt_s();
			{
				std::string auto_clip;
				if (g_auto_animation.step(g_model, frame_dt, auto_clip)) LOGI("Auto animation: %s", auto_clip.c_str());
			}
			g_model.updateAnimation(frame_dt);
			// Pivot: a skinned model turns about its smoothed skeleton centroid
			// (plus the robust offset), so it stays centred and at the screen
			// plane while it animates, as on Windows. A static model has no
			// anchor and keeps the load-time pivot.
			float pivot[3] = {g_scene_center[0], g_scene_center[1], g_scene_center[2]};
			{
				float anchor[3];
				if (g_model.getAnimatedAnchor(anchor)) {
					for (int i = 0; i < 3; ++i) pivot[i] = anchor[i] + g_robust_delta[i];
				}
			}
			Mat4 splat_model =
			    build_splat_model(g_spin_yaw.load(std::memory_order_relaxed), tb, pivot);
			// Centre the model in the rect the fit used (display XY only; common/
			// model_safe_area.h): no offset on the whole window. Eased, so under the
			// comparison knob a rotation glides with the refit.
			{
				const uint32_t ow = g_win_px_w.load(std::memory_order_relaxed);
				const uint32_t oh = g_win_px_h.load(std::memory_order_relaxed);
				if (ow > 0 && oh > 0) {
					const modelviewer::SafeArea &sa = g_safe_glide.Update(g_fit_safe, frame_dt);
					float dx = 0.0f, dy = 0.0f;
					modelviewer::SafeOffset(sa, rig_vh, (float)ow / (float)oh, dx, dy);
					modelviewer::ApplySafeOffset(splat_model.m, dx, dy);
				}
			}
			g_model.setSceneTransform(splat_model.m);

			// ONE atlas swapchain (multiview-tiling invariant): acquire once, render
			// each tile into its (cols×rows) layout offset, release once. All views
			// reference g_views[0]; each signals its tile via subImage.imageRect and
			// the compositor maps eye→destination tile by index. renderEye preserves
			// earlier tiles when viewportX!=0 (first tile clears with UNDEFINED).
			XrSwapchainImageAcquireInfo acq = {};
			acq.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
			uint32_t img_idx = 0;
			res = xrAcquireSwapchainImage(g_views[0].swapchain, &acq, &img_idx);
			if (res == XR_SUCCESS) {
				XrSwapchainImageWaitInfo wait_img = {};
				wait_img.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
				wait_img.timeout = XR_INFINITE_DURATION;
				res = xrWaitSwapchainImage(g_views[0].swapchain, &wait_img);
			}
			if (res == XR_SUCCESS) {
				// #168: all of this frame's tiles go into ONE command buffer,
				// submitted at endFrame() without a CPU wait between tiles.
				// Before, every tile was its own allocate + submit +
				// vkQueueWaitIdle + free: CPU and GPU took turns, and each
				// allocate/free cost the Adreno driver a fresh zeroed
				// allocation. The ring ALLOWS up to 3 frames in flight, but
				// today the runtime ends every xrEndFrame with vkQueueWaitIdle
				// on this queue, so at most one is ever pending; the overlap
				// arrives for free once the runtime stops draining the queue.
				{
					// The HUD at the live canvas size (rotation), with the chrome's state.
					const uint32_t hw = g_win_px_w.load(std::memory_order_relaxed);
					const uint32_t hh = g_win_px_h.load(std::memory_order_relaxed);
					const mvbrowser::ViewerState viewer = build_viewer_state((float)hw, (float)hh);
					std::vector<mvbrowser::ViewerPress> presses;
					browser_drawn = mvbrowser::render(&browser_layer, hw, hh, 0.0f, &viewer, &presses);
					for (const mvbrowser::ViewerPress &press : presses) handle_viewer_press(press);
				}
				const bool grid_3d = browser_drawn &&
				                     mvbrowser::render_grid_3d(g_views[0].images[img_idx].image, g_swapchain_format,
				                                               g_views[0].width, g_views[0].height, tile_w, tile_h,
				                                               cols, view_count);
				model_drawn = !grid_3d;
				if (!grid_3d) g_model.beginFrame();
				if (!grid_3d) {
					// glTF BLEND: one back-to-front order for every view.
					std::vector<Mat4> sort_m(view_count);
					std::vector<const float *> sort_v(view_count);
					for (uint32_t i = 0; i < view_count; ++i) {
						sort_m[i] = view_matrix_from_pose(views[i].pose);
						sort_v[i] = sort_m[i].m;
					}
					g_model.setBlendSortViews(sort_v.data(), view_count);
				}
				for (uint32_t i = 0; i < view_count; ++i) {
					const uint32_t tile_x = (i % cols) * tile_w;
					const uint32_t tile_y = (i / cols) * tile_h;

					Mat4 viewM = view_matrix_from_pose(views[i].pose);
					Mat4 projM;
					if (g_has_view_rig) {
						// Render-ready off-axis FOV from the rig — pass it through
						// (aspect -1: the symmetric override would destroy the
						// off-axis skew). ZDP-anchored clips about the virtual
						// display plane: near = ez - vH, far = ez + 1000·vH.
						const float ez = rig_local_eye_z(rig_pose, views[i].pose.position);
						const float near_z = (ez - rig_vh > 1.0e-4f) ? (ez - rig_vh) : 1.0e-4f;
						const float far_z = ez + 1000.0f * rig_vh;
						projM = projection_matrix_from_fov(views[i].fov, -1.0f, near_z, far_z);
					} else {
						const float aspect = (float)tile_w / (float)tile_h;
						projM = projection_matrix_from_fov(views[i].fov, aspect, 0.01f, 100.0f);
					}
					// Render tile i into its (tile_x,tile_y) sub-rect of the atlas
					// (unless the browser's 3D grid filled the atlas).
					if (!grid_3d) g_model.renderEye(
					    g_views[0].images[img_idx].image, g_swapchain_format,
					    g_views[0].width, g_views[0].height,
					    tile_x, tile_y, tile_w, tile_h,
					    viewM.m, projM.m);

					projection_views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
					projection_views[i].pose = views[i].pose;
					projection_views[i].fov = views[i].fov;
					projection_views[i].subImage.swapchain = g_views[0].swapchain;
					projection_views[i].subImage.imageRect.offset = {(int32_t)tile_x, (int32_t)tile_y};
					projection_views[i].subImage.imageRect.extent = {(int32_t)tile_w, (int32_t)tile_h};
					projection_views[i].subImage.imageArrayIndex = 0;
				}
				// ADR-041 (runtime #1612): the layer carries EVERY located view.
				// Only [0, view_count) were rendered (1 in 2D); point the inactive
				// tail at view 0's tile — the runtime ignores those pixels. Under
				// PRIMARY_MULTIVIEW_DXR xrEndFrame rejects a shorter layer, which
				// froze the panel on the last 3D frame.
				{
					const uint32_t located_n = (located < kMaxViews) ? located : kMaxViews;
					DxrAliasInactiveViews(projection_views, views, located_n, view_count);
					if (located_n > submitted_view_count)
						submitted_view_count = located_n;
				}
				// Submit BEFORE the release: the runtime composes on this same
				// VkQueue. Submission order alone does not order memory; what
				// does is the barrier chain — each tile's blit ends with a
				// TRANSFER_WRITE -> COLOR_ATTACHMENT_OUTPUT barrier, which the
				// runtime's own barriers on the image chain onto.
				if (!grid_3d) g_model.endFrame();
				XrSwapchainImageReleaseInfo rel = {};
				rel.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;
				res = xrReleaseSwapchainImage(g_views[0].swapchain, &rel);
			} else {
				log_xr_result("xrAcquire/WaitSwapchainImage", res);
			}
			rendered = (res == XR_SUCCESS);
		} else {
			log_xr_result("xrLocateViews", res);
		}
	}

	XrCompositionLayerProjection projection_layer = {};
	projection_layer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
	projection_layer.space = g_app_space;
	projection_layer.viewCount = submitted_view_count;
	projection_layer.views = projection_views;
	// The in-app browser (browser_hud.h): a full-window layer, last so it covers the rest.
	const bool browser_active = rendered && browser_drawn;
	const XrCompositionLayerBaseHeader *layers[3] = {
	    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projection_layer)};
	uint32_t layer_count = 1;
	if (browser_active) layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&browser_layer);

	XrFrameEndInfo end_info = {};
	end_info.type = XR_TYPE_FRAME_END_INFO;
	end_info.displayTime = frame_state.predictedDisplayTime;
	end_info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	end_info.layerCount = rendered ? layer_count : 0;
	end_info.layers = rendered ? layers : nullptr;
	res = xrEndFrame(g_session, &end_info);
	if (res == XR_ERROR_LAYER_INVALID && browser_active) {
		// The runtime's window-space gate doesn't accept this session (an old
		// Android OOP runtime). Turn the HUD (Library + chrome) off for this run
		// and resubmit the frame without it so frame discipline is preserved.
		mvbrowser::disable();
		LOGW("window-space layer rejected by the runtime — the HUD is off this session");
		end_info.layerCount = 1;
		res = xrEndFrame(g_session, &end_info);
	}
	if (res != XR_SUCCESS) {
		log_xr_result("xrEndFrame", res);
		return false;
	}

	// Back from the Library onto the model already loaded: no load says so, and the first
	// seconds are slow in the same way. (After a pick, the end of its load counts instead.)
	const bool library = mvbrowser::showing();
	static bool s_library_was_showing = false;
	if (s_library_was_showing && !library) g_quality.loaded(steady_s());
	s_library_was_showing = library;
	// Auto render quality: measure this frame, unless something other than drawing the
	// model decides the frame rate (render_quality.h). A new scale starts with the next
	// frame, in every view.
	if (g_quality.choice() != modelviewer::RenderQuality::Auto || g_model.renderScaleForced()) {
		// A fixed scale (Full, the default): nothing to measure.
	} else if (!rendered || !model_drawn || g_loads.Busy() || library || g_thumbs.Pending() ||
	           g_mode_switch.active()) {
		g_quality.hold(steady_s());
	} else {
		std::string line;
		if (g_quality.frame(steady_s(), (double)frame_state.predictedDisplayPeriod / 1.0e6,
		                    (int64_t)std::time(nullptr), line)) {
			g_model.setRenderScale(g_quality.scaleNow());
			if (!line.empty()) LOGI("%s", line.c_str());
		}
	}

	if (g_info_panel) g_render_info.frame(steady_s(), (double)frame_state.predictedDisplayPeriod / 1.0e6);
	else g_render_info.off();

	g_frame_count++;
	// Frame PACING, not just the average: a stuttering spin is irregular frame
	// delivery (the spin and the clips advance by real time, so uneven frames
	// show as uneven steps), and a 120-frame mean cannot see it. Keep every dt in the window and report
	// the distribution -- max, p95, and how many frames ran long -- so a
	// "stutters" report can be matched to numbers instead of argued about.
	{
		static auto last_frame = std::chrono::steady_clock::now();
		static float dts[120];
		static int ndt = 0;
		const auto now = std::chrono::steady_clock::now();
		const float dt = std::chrono::duration<float, std::milli>(now - last_frame).count();
		last_frame = now;
		if (ndt < 120) dts[ndt++] = dt;
		if ((g_frame_count % 120) == 0) {
			float sum = 0.0f, mx = 0.0f;
			for (int i = 0; i < ndt; ++i) { sum += dts[i]; if (dts[i] > mx) mx = dts[i]; }
			const float mean = ndt > 0 ? sum / (float)ndt : 0.0f;
			// p95 via a partial sort of a copy; 120 floats, trivially cheap.
			float sorted[120];
			for (int i = 0; i < ndt; ++i) sorted[i] = dts[i];
			std::sort(sorted, sorted + ndt);
			const float p50 = ndt > 0 ? sorted[ndt / 2] : 0.0f;
			const float p95 = ndt > 0 ? sorted[(ndt * 95) / 100] : 0.0f;
			int over2x = 0, over40 = 0;
			for (int i = 0; i < ndt; ++i) {
				if (dts[i] > 2.0f * p50) over2x++;
				if (dts[i] > 40.0f) over40++;
			}
			LOGI("frame %llu  mean %.1f ms (%.1f fps)  p50 %.1f  p95 %.1f  max %.1f  "
			     ">2xmedian %d  >40ms %d  [n=%d]",
			     (unsigned long long)g_frame_count, mean, mean > 0.0f ? 1000.0f / mean : 0.0f,
			     p50, p95, mx, over2x, over40, ndt);
			ndt = 0;
		}
	}
	return true;
}

void
destroy_all()
{
	// A load still being read is dropped, not waited for (model_load_queue.h): the
	// worker owns only its own copy, and it frees that when the parse lets it stop.
	g_backfill.Stop(g_loads);  // its renderer, while the device lives
	g_loads.Shutdown(100);
	if (g_vk_device != VK_NULL_HANDLE) {
		vkDeviceWaitIdle(g_vk_device);
	}
	g_thumbs.Cancel();  // the model goes with the renderer
	if (g_model_ready) {
		g_model.cleanup();
		g_model_ready = false;
	}
	mvbrowser::hud_destroy();
	if (g_session != XR_NULL_HANDLE) {
		xrDestroySession(g_session);
		g_session = XR_NULL_HANDLE;
	}
	// ONE atlas swapchain, aliased into every g_views[] entry — destroy it once.
	if (g_views[0].swapchain != XR_NULL_HANDLE) {
		xrDestroySwapchain(g_views[0].swapchain);
	}
	for (uint32_t i = 0; i < kMaxViews; ++i) {
		g_views[i].swapchain = XR_NULL_HANDLE;
	}
	if (g_app_space != XR_NULL_HANDLE) {
		xrDestroySpace(g_app_space);
		g_app_space = XR_NULL_HANDLE;
	}
	if (g_vk_device != VK_NULL_HANDLE) {
		vkDestroyDevice(g_vk_device, nullptr);
		g_vk_device = VK_NULL_HANDLE;
	}
	if (g_vk_instance != VK_NULL_HANDLE) {
		vkDestroyInstance(g_vk_instance, nullptr);
		g_vk_instance = VK_NULL_HANDLE;
	}
	if (g_instance != XR_NULL_HANDLE) {
		xrDestroyInstance(g_instance);
		g_instance = XR_NULL_HANDLE;
	}
}

void
handle_cmd(struct android_app *app, int32_t cmd)
{
	switch (cmd) {
	case APP_CMD_INIT_WINDOW:
		LOGI("APP_CMD_INIT_WINDOW (window=%p)", app->window);
		if (app->window != nullptr) {
			const int32_t nw = ANativeWindow_getWidth(app->window);
			const int32_t nh = ANativeWindow_getHeight(app->window);
			if (nw > 0 && nh > 0) {
				g_native_win_px_w.store((uint32_t)nw, std::memory_order_relaxed);
				g_native_win_px_h.store((uint32_t)nh, std::memory_order_relaxed);
				LOGI("window px = %dx%d (aspect %.3f) — load-time fit viewport",
				     nw, nh, (float)nw / (float)nh);
			}
		}
		if (g_instance == XR_NULL_HANDLE) {
			bool ok =
			    create_instance(app) &&
			    query_system_and_graphics_reqs() &&
			    create_vulkan_instance() &&
			    pick_physical_device() &&
			    create_vulkan_device() &&
			    create_session() &&
			    // Enumerate modes BEFORE create_swapchains so the worst-case tile
			    // (g_worst_tile_edge) + per-mode scales are known when the (never-
			    // reallocated) swapchain is sized. (multiview-tiling invariant.)
			    enumerate_rendering_modes() &&
			    create_swapchains() &&
			    create_reference_space() &&
			    gs_init(app->activity->internalDataPath) &&
			    load_model_index(app, 0);
			if (ok) {
				// The in-app model browser (non-fatal: without it Open goes to the picker).
				mvbrowser::HudInit bi;
				bi.session = g_session;
				bi.instance = g_vk_instance;
				bi.physical_device = g_vk_phys_device;
				bi.device = g_vk_device;
				bi.queue = g_vk_queue;
				bi.queue_family = g_vk_queue_family;
				bi.width = (uint32_t)std::max<int32_t>(0, ANativeWindow_getWidth(app->window));
				bi.height = (uint32_t)std::max<int32_t>(0, ANativeWindow_getHeight(app->window));
				bi.touch = true;
				// The density (dpi / 240 keeps the size it was tuned at on a 320 dpi tablet).
				const int32_t dpi = AConfiguration_getDensity(app->config);
				bi.ui_scale = dpi > 0 ? (float)dpi / 240.0f : 0.0f;
				g_chrome_px_per_dp.store(bi.ui_scale * 1.5f, std::memory_order_relaxed);  // the HUD's dp scale
				// Samples from the APK, Recent and the user's folders from the activity
				// (android_places.h), listed on the provider's worker thread.
				bi.io = std::make_shared<mvbrowser::AndroidModelIo>(app->activity->assetManager);
				g_places.Init(app->activity->internalDataPath != nullptr
				                  ? std::string(app->activity->internalDataPath) + "/thumbs"
				                  : std::string());
				bi.catalog = [](std::vector<mvbrowser::ModelEntry> &e, std::vector<dxr::browser::Source> &s) {
					g_places.List(e, s);
				};
				bi.async = true;
				bi.state_dir = app->activity->internalDataPath != nullptr ? app->activity->internalDataPath : "";
				g_depth_settings.load(bi.state_dir);
				char prop[PROP_VALUE_MAX] = {0};
				{
					// Thumbnails on first open; `setprop debug.dxr.mv.thumbs 0` turns them off.
					const bool thumbsOff = __system_property_get("debug.dxr.mv.thumbs", prop) > 0 &&
					                       (prop[0] == '0' || prop[0] == 'o' || prop[0] == 'O');
					g_thumbs.Init(bi.state_dir.empty() ? std::string() : bi.state_dir + "/thumbs",
					              !thumbsOff && mvbrowser::ThumbnailsEnabledByEnv());
					// The Library's missing ones: off with them, and in deterministic runs.
					g_backfill.Init(g_thumbs, mvbrowser::BackfillLimitsAndroid(), thumbnail_source,
					                thumbnail_source_release);
					prop[0] = 0;
				}
				if (__system_property_get("debug.dxr.mv.browser", prop) > 0 && prop[0] == '0') {
					LOGI("browser: disabled by debug.dxr.mv.browser=0");
				} else {
					// The Library is the home screen (debug.dxr.mv.browser=model skips it:
					// captures, demos). The sample loaded at bring-up sits behind it.
					if (mvbrowser::hud_init(bi) &&
					    !(__system_property_get("debug.dxr.mv.browser", prop) > 0 &&
					      std::strcmp(prop, "model") == 0)) {
						mvbrowser::request_show();
					}
				}
			}
			LOGI(ok ? "Bring-up complete." : "Bring-up failed; see logs.");
			g_bringup_done.store(ok, std::memory_order_relaxed);
		}
		break;
	case APP_CMD_RESUME:
		g_quality.hold(steady_s());  // the first frames back say nothing about the drawing
		break;
	case APP_CMD_DESTROY:
		LOGI("APP_CMD_DESTROY");
		destroy_all();
		break;
	default:
		break;
	}
}

} // namespace

// ─── JNI bridge to MainActivity ──────────────────────────────────────────
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeSetRotation(
    JNIEnv * /*env*/, jobject /*thiz*/, jint rotation)
{
	g_display_rotation.store(rotation & 3, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeRuntimeUnavailable(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return g_runtime_unavailable.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

// True once bring-up succeeded: the Library is up or was skipped (UI thread, polled).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeBringUpDone(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return g_bringup_done.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeXrReady(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return (g_instance != XR_NULL_HANDLE) ? JNI_TRUE : JNI_FALSE;
}

// Pinch-to-zoom, fed from Java. The runtime's MonadoView overlay is the only
// window that receives touch (it covers our NativeActivity); David's #499 design
// forwards each event to the host Activity via dispatchTouchEvent. But a
// NativeActivity's native InputQueue (→ app->onInputEvent) is NOT driven by
// Activity.dispatchTouchEvent — so we capture the forwarded MotionEvent in
// MainActivity.dispatchTouchEvent and bridge the coordinates down here instead.
// action = MotionEvent.getActionMasked(); count = pointerCount.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeOnTouch(
    JNIEnv * /*env*/, jobject /*thiz*/, jint action, jint count,
    jfloat x0, jfloat y0, jfloat x1, jfloat y1)
{
	static float pinch_last = 0.0f;
	static float drag_x = 0.0f, drag_y = 0.0f;
	static bool drag_valid = false;  // a clean single-finger gesture is in progress
	static float drag_travel_px = 0.0f;  // since ACTION_DOWN, for the orbit touch slop
	// AMOTION_EVENT_ACTION_* values match MotionEvent.ACTION_* (0=DOWN,1=UP,2=MOVE,…).
	constexpr int kDown = 0, kUp = 1, kMove = 2;
	// Below this much finger travel a touch is a tap (or half a double tap), not
	// an orbit grab: it must not cancel the double-tap reset glide.
	constexpr float kOrbitSlopPx = 12.0f;
	// The touch thread and android_main both drive the orbit (docs/orbit-motion.md).
	std::lock_guard<std::mutex> orbit_lock(g_orbit_mutex);
	g_last_touch_s.store(orbit_now_s(), std::memory_order_relaxed);  // idle-reset clock

	// Any touch shows the chrome again (in 3D it fades after 4 s without one).
	mvbrowser::chrome_poke();

	/*
	 * EXACTLY two pointers. This panel delivers phantom contacts during an
	 * ordinary one-finger swipe (count seen as 2 and 3 on an NP02J), and with
	 * three the "second finger" at index 1 is whichever phantom the platform
	 * ordered there — there is no pinch to measure, so do not guess one.
	 */
	if (count > 2) {
		pinch_last = 0.0f;
		drag_valid = false;
		return;
	}
	if (count == 2) {
		// ── two fingers: pinch-to-zoom (scale around the auto-fit size) ──
		drag_valid = false;  // suppress rotation while pinching
		const float dx = x0 - x1, dy = y0 - y1;
		const float dist = std::sqrt(dx * dx + dy * dy);
		/*
		 * A pinch STARTS on ACTION_POINTER_DOWN and only then. It used to start
		 * on any count >= 2 event including a MOVE, so a phantom contact
		 * appearing mid-swipe opened a pinch against a distance that was never
		 * a real finger separation. Measured on an NP02J during an ordinary
		 * ONE-finger swipe: count reported as 2 AND 3, p0 frozen at ~(1171,1319)
		 * while p1 teleported 629 -> 949 -> 320 -> 285 between samples, giving
		 * ratios like 998/370 = 2.7x in a single event. The model lurched in
		 * saccades. (kPointerDown == AMOTION_EVENT_ACTION_POINTER_DOWN.)
		 */
		constexpr int kPointerDown = 5;
		if (action == kPointerDown) {
			pinch_last = dist;
			// A real second finger: no fling from the swipe it interrupts, and it
			// catches a coast / glide like any grab.
			g_orbit.cancelDrag();
			g_orbit.stop();
			g_orbit_reset_to_turntable = false;
			return;
		}
		if (action == kMove && pinch_last > 1.0f) {
			/*
			 * Clamp the PER-EVENT ratio. Real fingers change separation smoothly
			 * at touch-sample rate. The lo/hi clamp below bounds only the
			 * ACCUMULATED scale, so a single 2.7x sample sailed straight through
			 * it — which is why that existing clamp never caught this.
			 */
			float ratio = dist / pinch_last;
			if (ratio < 0.9f) ratio = 0.9f;
			if (ratio > 1.111f) ratio = 1.111f;
			float s = g_scene_scale.load(std::memory_order_relaxed) * ratio;
			const float lo = g_fit_scale * 0.15f, hi = g_fit_scale * 8.0f;
			if (s < lo) s = lo;
			if (s > hi) s = hi;
			g_scene_scale.store(s, std::memory_order_relaxed);
		}
		pinch_last = dist;
		return;
	}
	pinch_last = 0.0f;  // <2 fingers

	// ── one finger: drag to orbit (trackball: horizontal = about screen-up,
	// vertical = about screen-right) ──
	constexpr float kYawPerPx = 0.01f, kPitchPerPx = 0.01f;
	if (action == kDown) {
		drag_x = x0;
		drag_y = y0;
		drag_valid = true;
		drag_travel_px = 0.0f;
		// A finger on the glass catches a coasting spin (a tap stops it dead).
		// A reset glide is only interrupted once the finger actually drags
		// (below): the second tap of the double tap lands here too.
		if (g_orbit.coasting()) g_orbit.stop();
	} else if (action == kMove && !drag_valid) {
		/*
		 * Re-arm mid-gesture instead of waiting for a fresh ACTION_DOWN.
		 *
		 * `drag_valid` is cleared by ANY event reporting count >= 2, and used
		 * to be re-armed ONLY by ACTION_DOWN. So a single transient two-pointer
		 * report during a one-finger swipe — a palm graze, a thumb edge, one
		 * spurious digitizer contact — killed the drag permanently: the model
		 * stopped rotating, further finger movement did nothing, and the user
		 * had to lift and swipe again. That is exactly how it presented on an
		 * NP02J ("rotation stops; I have to lift my finger and swipe again").
		 *
		 * Re-seed the anchor from the current position and consume this event
		 * without applying a delta, so recovery costs one sample rather than
		 * snapping the model by the whole gap since the drag was lost.
		 */
		drag_x = x0;
		drag_y = y0;
		drag_valid = true;
	} else if (action == kMove && drag_valid) {
		const float dx = x0 - drag_x, dy = y0 - drag_y;
		drag_x = x0;
		drag_y = y0;
		drag_travel_px += std::sqrt(dx * dx + dy * dy);
		const float d_u = dx * kYawPerPx, d_v = dy * kPitchPerPx;
		// Fling samples. The touch thread receives events as they arrive (not in
		// per-frame bursts), so the handling time spaces them correctly — and
		// this matters here: android_main renders at 10-20 fps (#168).
		const double t = orbit_now_s();
		if (!g_orbit.dragging() && drag_travel_px > kOrbitSlopPx) {
			const bool wasGliding = g_orbit.resetting();
			g_orbit.beginDrag(modelviewer::OrbitSource::Touch, t, g_tb_u, g_tb_v);
			if (wasGliding && !g_orbit.resetting()) g_orbit_reset_to_turntable = false;  // user took over
		}
		// While a reset glide still owns the trackball (the finger has not
		// travelled past the slop), the glide's rotation vector is the state:
		// leave it alone. Otherwise the swipe turns the model in screen space.
		if (!g_orbit.resetting()) {
			tb_rotate(d_u, d_v);
			g_tb_u += d_u;
			g_tb_v += d_v;
			g_user_rotated.store(true, std::memory_order_relaxed);
		}
		g_orbit.dragSample(t, g_tb_u, g_tb_v);
	} else if (action == kUp) {
		drag_valid = false;
		if (g_orbit.dragging() && g_orbit.dragSource() == modelviewer::OrbitSource::Touch) {
			g_orbit.endDrag(orbit_now_s(), g_tb_u, g_tb_v);
			const modelviewer::FlingVerdict &v = g_orbit.lastVerdict();
			LOGI("orbit: touch release -> %s: %s (%.2f rad/s, peak %.2f, travel %.2f rad)",
			     v.fling ? "FLING" : "stop", v.reason, v.speed, v.peak, v.travel);
		} else {
			g_orbit.cancelDrag();
		}
	}
}

// Double-tap (from Java's GestureDetector) resets the viewpoint to the
// initial framing. Just records the request; the reset runs on the
// android_main thread (see the loop). Model switching is no longer on
// double-tap — it moves to the planned on-tap button UI (g_load_request
// stays as its hook).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeResetView(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	g_reset_view_request.store(true, std::memory_order_relaxed);
	mvbrowser::chrome_note_reset();  // the kit's "View reset" chip (thread-safe)
}

// Kotlin polls this; true means the native Open button was tapped and the
// SAF document picker should be launched (native code can't start an Intent).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeConsumeOpenRequest(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return g_open_picker_request.exchange(false, std::memory_order_relaxed) ? JNI_TRUE
	                                                                        : JNI_FALSE;
}


// A picked document, already copied by Kotlin into app-private storage (the
// glTF loader needs a filesystem path). Loaded on the android_main thread.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeOpenModelPath(
    JNIEnv *env, jobject /*thiz*/, jstring jpath)
{
	const char *chars = env->GetStringUTFChars(jpath, nullptr);
	if (chars != nullptr) {
		{
			std::lock_guard<std::mutex> lock(g_picked_path_mutex);
			g_picked_path = chars;
			g_picked_key.clear();
		}
		env->ReleaseStringUTFChars(jpath, chars);
		g_picked_pending.store(true, std::memory_order_relaxed);
	}
}

// Strings that carry file names cross JNI as UTF-8 byte arrays: GetStringUTFChars and
// NewStringUTF speak "modified" UTF-8, which differs for characters outside the BMP.
static std::string FromBytes(JNIEnv *env, jbyteArray bytes)
{
	if (bytes == nullptr) return std::string();
	const jsize n = env->GetArrayLength(bytes);
	std::string out((size_t)n, '\0');
	if (n > 0) env->GetByteArrayRegion(bytes, 0, n, (jbyte *)&out[0]);
	return out;
}

static jbyteArray ToBytes(JNIEnv *env, const std::string &s)
{
	jbyteArray out = env->NewByteArray((jsize)s.size());
	if (out != nullptr && !s.empty()) env->SetByteArrayRegion(out, 0, (jsize)s.size(), (const jbyte *)s.data());
	return out;
}

// A user's document the activity copied into its cache (and, for a .gltf, the files it
// refers to): `path` is the copy, `uri`, `size` and `mtimeMs` the document's, so its
// thumbnail is keyed like the catalog's (ThumbnailKey(uri, size, mtime)). Any thread.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeOpenModelDocument(
    JNIEnv *env, jobject /*thiz*/, jbyteArray jpath, jbyteArray juri, jlong size, jlong mtimeMs)
{
	const std::string path = FromBytes(env, jpath);
	const std::string uri = FromBytes(env, juri);
	if (path.empty()) return;
	{
		std::lock_guard<std::mutex> lock(g_picked_path_mutex);
		g_picked_path = path;
		g_picked_key = !uri.empty() ? dxr::library::ThumbnailKey(uri, (int64_t)size, (int64_t)mtimeMs) : std::string();
	}
	g_picked_pending.store(true, std::memory_order_relaxed);
}

// The activity's places, as one JSON snapshot (android_places.h). Any thread (its scan thread).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeSetLibrary(
    JNIEnv *env, jobject /*thiz*/, jbyteArray jjson)
{
	if (g_places.SetSnapshot(FromBytes(env, jjson))) mvbrowser::places_changed();
}

// Polled (UI thread): a Library pick for the activity to open, once; null = none.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeConsumeDocumentRequest(
    JNIEnv *env, jobject /*thiz*/)
{
	std::string uri;
	{
		std::lock_guard<std::mutex> lock(g_doc_request_mutex);
		uri.swap(g_doc_request);
	}
	return uri.empty() ? nullptr : ToBytes(env, uri);
}

// Polled (UI thread): "Add folder..." was tapped, once.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeConsumeAddFolder(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return mvbrowser::take_add_folder() ? JNI_TRUE : JNI_FALSE;
}

// Polled (UI thread): the index of a folder whose cross was tapped, once; -1 = none.
extern "C" JNIEXPORT jint JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeConsumeRemoveFolder(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	int index = -1;
	return mvbrowser::take_remove_folder(index) ? (jint)index : (jint)-1;
}

// Polled (UI thread): a document the Library wants copied for its picture, once, as
// "<id>\n<uri>"; null = none (thumbnail_source).
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeConsumeThumbnailSource(
    JNIEnv *env, jobject /*thiz*/)
{
	std::string out;
	{
		std::lock_guard<std::mutex> lock(g_thumb_source.m);
		if (g_thumb_source.want_id == 0 || g_thumb_source.handed) return nullptr;
		g_thumb_source.handed = true;
		out = std::to_string(g_thumb_source.want_id) + "\n" + g_thumb_source.want_uri;
	}
	return ToBytes(env, out);
}

// Any thread, during the copy: whether request `id` is still wanted (the user opened a model,
// or left the Library: stop copying).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeThumbnailSourceWanted(
    JNIEnv * /*env*/, jobject /*thiz*/, jlong id)
{
	std::lock_guard<std::mutex> lock(g_thumb_source.m);
	return g_thumb_source.want_id == (uint64_t)id ? JNI_TRUE : JNI_FALSE;
}

// The activity's copy for request `id`: its path (status 0), or none (1 = cannot be read on
// this device, 2 = not now). False: no longer wanted, so the activity removes the copy.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeThumbnailSourceDone(
    JNIEnv *env, jobject /*thiz*/, jlong id, jbyteArray jpath, jint status)
{
	std::string path = jpath != nullptr ? FromBytes(env, jpath) : std::string();
	{
		std::lock_guard<std::mutex> lock(g_thumb_source.m);
		if (g_thumb_source.want_id != (uint64_t)id) return JNI_FALSE;
		g_thumb_source.done_id = (uint64_t)id;
		g_thumb_source.done_path = std::move(path);
		g_thumb_source.done_status = (int)status;
	}
	g_thumb_source.cv.notify_all();
	return JNI_TRUE;
}

// The activity's word on power (any thread): true = low battery or power saving.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeSetThumbnailsPaused(
    JNIEnv * /*env*/, jobject /*thiz*/, jboolean paused)
{
	g_thumbs_paused.store(paused == JNI_TRUE, std::memory_order_relaxed);
}

// After "Add folder...": show the Library on folder `index` once the next list has it.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeShowFolder(
    JNIEnv * /*env*/, jobject /*thiz*/, jint index)
{
	mvbrowser::show_folder((int)index);
}

// Which of the activity's copies to remove (PlanCopyEviction, library_cache.h): the copies'
// folders with their sizes and when they were last used, the bytes about to be written, the
// free bytes now, and the open model's copy (never chosen). Returns indices into `paths`.
extern "C" JNIEXPORT jintArray JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativePlanCopyEviction(
    JNIEnv *env, jobject /*thiz*/, jobjectArray jpaths, jlongArray jbytes, jlongArray jlastUsed, jlong incoming,
    jlong freeBytes, jstring jkeep)
{
	std::vector<dxr::library::CachedCopy> copies;
	const jsize n = jpaths != nullptr ? env->GetArrayLength(jpaths) : 0;
	if (n > 0 && env->GetArrayLength(jbytes) == n && env->GetArrayLength(jlastUsed) == n) {
		std::vector<jlong> bytes((size_t)n), used((size_t)n);
		env->GetLongArrayRegion(jbytes, 0, n, bytes.data());
		env->GetLongArrayRegion(jlastUsed, 0, n, used.data());
		for (jsize i = 0; i < n; ++i) {
			dxr::library::CachedCopy c;
			if (auto js = (jstring)env->GetObjectArrayElement(jpaths, i)) {
				const char *chars = env->GetStringUTFChars(js, nullptr);  // the copies' folders: ASCII
				if (chars != nullptr) c.path = chars;
				if (chars != nullptr) env->ReleaseStringUTFChars(js, chars);
				env->DeleteLocalRef(js);
			}
			c.bytes = (int64_t)bytes[(size_t)i];
			c.lastUsed = (int64_t)used[(size_t)i];
			copies.push_back(std::move(c));
		}
	}
	std::string keep;
	if (jkeep != nullptr) {
		const char *chars = env->GetStringUTFChars(jkeep, nullptr);
		if (chars != nullptr) keep = chars;
		if (chars != nullptr) env->ReleaseStringUTFChars(jkeep, chars);
	}
	const std::vector<size_t> out = dxr::library::PlanCopyEviction(copies, (int64_t)incoming, (int64_t)freeBytes,
	                                                            dxr::library::kMaxCopyBytes, dxr::library::kMinFreeBytes, keep);
	jintArray result = env->NewIntArray((jsize)out.size());
	if (result != nullptr && !out.empty()) {
		std::vector<jint> v(out.begin(), out.end());
		env->SetIntArrayRegion(result, 0, (jsize)v.size(), v.data());
	}
	return result;
}

// A document's display name made safe as one file name in the cache (library_cache.h), so
// the activity and the native code sanitise alike. UTF-8 in, UTF-8 out.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeSanitizeDisplayName(
    JNIEnv *env, jobject /*thiz*/, jbyteArray jname)
{
	return ToBytes(env, dxr::library::SanitizeDisplayName(FromBytes(env, jname)));
}

// ── In-app model browser JNI (browser/browser_hud.h); UI thread ─────────────

// True while the browser shows: touches go to it, not to the orbit.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeBrowserShowing(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return mvbrowser::showing() ? JNI_TRUE : JNI_FALSE;
}

// One touch for the browser, window fractions; action = MotionEvent.getActionMasked().
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeBrowserTouch(
    JNIEnv * /*env*/, jobject /*thiz*/, jint action, jfloat fx, jfloat fy)
{
	mvbrowser::push_touch((int)action, (float)fx, (float)fy);
}

// Back: true if it closed the browser, false to let the system handle it.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeBrowserBack(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	// An open chrome sheet (More, a menu, Gestures) closes first, then the Library.
	if (mvbrowser::chrome_escape()) return JNI_TRUE;
	return mvbrowser::request_back() ? JNI_TRUE : JNI_FALSE;
}

// ── The viewer chrome JNI (UI thread) ────────────────────────────────────────

// Does a press at window fraction (fx, fy) land on the chrome (its bars, or anywhere
// while a sheet is open)? True: MainActivity sends the whole gesture to
// nativeBrowserTouch instead of the orbit.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeChromeHit(
    JNIEnv * /*env*/, jobject /*thiz*/, jfloat fx, jfloat fy)
{
	const uint32_t w = g_win_px_w.load(std::memory_order_relaxed);
	const uint32_t h = g_win_px_h.load(std::memory_order_relaxed);
	if (w == 0 || h == 0) return JNI_FALSE;
	return mvbrowser::chrome_hit((float)fx * (float)w, (float)fy * (float)h) ? JNI_TRUE : JNI_FALSE;
}

// The system bars' and the display cutout's insets, as fractions of the window
// (left, top, right, bottom): the chrome keeps its controls inside them.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_model_1viewer_1vk_1android_MainActivity_nativeSetInsets(
    JNIEnv * /*env*/, jobject /*thiz*/, jfloat l, jfloat t, jfloat r, jfloat b)
{
	g_inset_frac[0].store((float)l, std::memory_order_relaxed);
	g_inset_frac[1].store((float)t, std::memory_order_relaxed);
	g_inset_frac[2].store((float)r, std::memory_order_relaxed);
	g_inset_frac[3].store((float)b, std::memory_order_relaxed);
}

extern "C" void
android_main(struct android_app *app)
{
	LOGI("model_viewer_vk_android: android_main entered");
	{
		// Orbit motion tuning (docs/orbit-motion.md §5) from debug.dxr.mv.* props.
		modelviewer::OrbitMotionConfig ocfg;
		ocfg.applyLookup(orbit_prop_lookup);
		std::lock_guard<std::mutex> lk(g_orbit_mutex);
		g_orbit.setConfig(ocfg);
		g_orbit.setPitchLimit(0.0f);  // free pitch: tumbles through the poles
		float idle_s = 0.0f;
		if (orbit_prop_lookup("IDLE_RESET_S", &idle_s)) g_idle_reset_after_s = idle_s;
		float hold_s = 0.0f;
		if (orbit_prop_lookup("SPIN_HOLD_S", &hold_s) && hold_s >= 0.0f) g_spin_hold_s = hold_s;
		LOGI("orbit: fling %s, tau %.2f s, reset omega %.1f", ocfg.flingEnabled ? "on" : "off",
		     ocfg.tauS, ocfg.resetOmega);
	}
	app->onAppCmd = handle_cmd;
	// Touch is NOT consumed via app->onInputEvent: the runtime's MonadoView
	// overlay covers our window, so a NativeActivity never sees native input.
	// Gestures arrive via MainActivity.dispatchTouchEvent → nativeOnTouch JNI.

	if (!initialize_loader(app)) {
		LOGE("OpenXR loader init failed");
	}

	while (true) {
		const int poll_timeout_ms = g_session_running ? 0 : 250;
		int events;
		struct android_poll_source *source;
		while (ALooper_pollAll(poll_timeout_ms, nullptr, &events, (void **)&source) >= 0) {
			if (source != nullptr) {
				source->process(app, source);
			}
			if (app->destroyRequested != 0) {
				destroy_all();
				return;
			}
		}
		if (g_instance != XR_NULL_HANDLE) {
			poll_xr_events();
			if (g_exit_requested) {
				destroy_all();
				return;
			}
			// #533 test hook: absolute mode select via adb (the UI button bar is
			// dormant pending the window-space layer). `setprop debug.dxr.mode N` →
			// request mode N (0=2D, 1=3D). Re-request only on change.
			{
				static int last_prop_mode = -1;
				char prop[PROP_VALUE_MAX] = {0};
				if (__system_property_get("debug.dxr.mode", prop) > 0) {
					int want = atoi(prop);
					if (want >= 0 && want != last_prop_mode && g_pfnReqMode != nullptr &&
					    (uint32_t)want < g_rmode_count) {
						last_prop_mode = want;
						LOGI("debug.dxr.mode=%d -> requesting rendering mode", want);
						g_ms_want = want;
					}
				}
			}
			// A model picked via SAF (Kotlin copies it to app storage first).
			if (g_picked_pending.exchange(false, std::memory_order_relaxed)) {
				std::string path, key;
				{
					std::lock_guard<std::mutex> lock(g_picked_path_mutex);
					path = g_picked_path;
					key = g_picked_key;
				}
				if (!path.empty()) {
					const bool started = load_model_path(path, [path, key](bool ok) {
						if (!ok) {
							g_thumbs.Cancel();
							return;
						}
						reset_view_for_new_model();  // a new model frames at once
						g_thumbs.Opened(path, key);  // its thumbnail, once it has settled
					});
					if (!started) g_thumbs.Cancel();
				}
			}
			// Double-tap: glide back to the initial framing (pitch 0, fit zoom,
			// the turntable's yaw 0, by the shortest arc), then hand over to the
			// turntable, which eases back in. No Vulkan work, no reload.
			{
				std::lock_guard<std::mutex> lk(g_orbit_mutex);
				// Idle reset: the user moved the model, then left it alone.
				static double s_idle_fired_for = -1.0;  // once per touch
				const double last_touch = g_last_touch_s.load(std::memory_order_relaxed);
				if (g_idle_reset_after_s > 0.0f && !g_orbit.active() && !g_orbit.dragging() &&
				    last_touch != s_idle_fired_for &&
				    (g_user_rotated.load(std::memory_order_relaxed) ||
				     g_scene_scale.load(std::memory_order_relaxed) != g_fit_scale) &&
				    orbit_now_s() - last_touch >= (double)g_idle_reset_after_s) {
					s_idle_fired_for = last_touch;
					LOGI("orbit: idle for %.0f s -> reset view", g_idle_reset_after_s);
					g_reset_view_request.store(true, std::memory_order_relaxed);
				}
				if (g_reset_view_request.exchange(false, std::memory_order_relaxed)) {
					// The turntable jumps to its target (yaw 0) now and the
					// trackball takes up the difference, so the picture does not
					// move; the trackball's rotation vector then glides to zero:
					// one rotation about one axis, the short way.
					const float spin = g_spin_yaw.load(std::memory_order_relaxed);
					const Quat q_from = quat_mul(g_tb, quat_from_rotvec(0.0f, spin, 0.0f));
					float rv[3];
					quat_to_rotvec(q_from, rv);
					g_spin_yaw.store(0.0f, std::memory_order_relaxed);
					g_tb = quat_from_rotvec(rv[0], rv[1], rv[2]);
					g_tb_v = rv[0]; g_tb_u = rv[1]; g_tb_w = rv[2];
					modelviewer::OrbitPose from, to;
					from.pitch = rv[0]; from.yaw = rv[1]; from.roll = rv[2];
					from.zoom = g_scene_scale.load(std::memory_order_relaxed);
					to.zoom = g_fit_scale;
					g_user_rotated.store(true, std::memory_order_relaxed);
					g_orbit.startReset(from, to);
					g_orbit_reset_to_turntable = true;
				}
				// Per-iteration orbit update: the coast / glide, or the turntable.
				static double s_orbit_last = orbit_now_s();
				const double orbit_now = orbit_now_s();
				float orbit_dt = (float)(orbit_now - s_orbit_last);
				s_orbit_last = orbit_now;
				if (orbit_dt > 0.1f) orbit_dt = 0.1f;
				if (g_user_rotated.load(std::memory_order_relaxed)) {
					modelviewer::OrbitPose cur;
					// The motion runs on the trackball: a coast adds screen-space
					// angles, a reset glide drives its rotation vector to zero.
					cur.yaw = g_tb_u;
					cur.pitch = g_tb_v;
					cur.roll = g_tb_w;
					cur.zoom = g_scene_scale.load(std::memory_order_relaxed);
					const bool gliding = g_orbit.resetting();
					if (g_orbit.step(orbit_dt, cur)) {
						if (gliding) {
							g_tb = quat_from_rotvec(cur.pitch, cur.yaw, cur.roll);
							g_tb_w = cur.roll;
						} else {
							tb_rotate(cur.yaw - g_tb_u, cur.pitch - g_tb_v);
						}
						g_tb_u = cur.yaw;
						g_tb_v = cur.pitch;
						g_scene_scale.store(cur.zoom, std::memory_order_relaxed);
					}
					if (g_orbit_reset_to_turntable && !g_orbit.resetting()) {
						// Landed: the trackball is home and the turntable takes
						// over from yaw 0.
						g_orbit_reset_to_turntable = false;
						tb_clear();
						g_spin_ramp = 0.0f;
						g_spin_hold_until = orbit_now + (double)g_spin_hold_s;
						g_user_rotated.store(false, std::memory_order_relaxed);
					}
				} else if (orbit_now < g_spin_hold_until) {
					// Just landed from a reset: hold the home pose before easing in.
				} else if (!g_auto_rotate) {
					// The dock's Auto-rotate is off: the turntable holds its angle.
				} else {
					// Turntable: 0.01 rad per 1/60 s of real time (the same turn
					// rate at any frame rate), eased in (smoothstep over ~1.5 s)
					// after a reset glide so it does not lurch off.
					g_spin_ramp += orbit_dt / 1.5f;
					if (g_spin_ramp > 1.0f) g_spin_ramp = 1.0f;
					const float e = g_spin_ramp * g_spin_ramp * (3.0f - 2.0f * g_spin_ramp);
					g_spin_yaw.store(g_spin_yaw.load(std::memory_order_relaxed) + g_spin_speed * e * (orbit_dt * 60.0f),
					                 std::memory_order_relaxed);
				}
			}
			// Service a pending model switch on this thread: load_model_index starts a
			// background load (g_loads), swapped in by the Pump below.
			// The in-app browser: a picked sample loads through the same request as
			// any switch; "Other files..." opens today's system picker; the flat
			// mode is borrowed while it shows.
			{
				std::string pick;
				if (mvbrowser::take_pick(pick)) {
					// An APK asset name: back to its index in the samples. Anything else is the
					// user's (a document, or its copy): the activity opens it.
					bool sample = false;
					for (int i = 0; i < kModelCount; ++i) {
						if (pick == mvbrowser::kSampleModels[i].file) {
							g_load_request.store(i, std::memory_order_relaxed);
							sample = true;
						}
					}
					if (!sample) {
						std::lock_guard<std::mutex> lock(g_doc_request_mutex);
						g_doc_request = pick;
					}
				}
				if (mvbrowser::take_other_files()) g_open_picker_request.store(true, std::memory_order_relaxed);
				int32_t flat = -1, mode3d = -1;
				for (const XrDisplayRenderingModeInfoDXR &m : g_mode_table.modes()) {
					if (!m.isRequestable) continue;
					if (flat < 0 && !m.hardwareDisplay3D && m.viewCount == 1) flat = (int32_t)m.modeIndex;
					if (mode3d < 0 && m.hardwareDisplay3D) mode3d = (int32_t)m.modeIndex;
				}
				mvbrowser::update_mode_borrow(g_rmode_current.load(std::memory_order_relaxed), flat, mode3d,
				                              [](uint32_t mode) { g_ms_want = (int32_t)mode; });
			}
			const int req = g_load_request.exchange(-1, std::memory_order_relaxed);
			if (req >= 0) {
				// Orientation/zoom reset once it lands, so the new model auto-frames cleanly.
				load_model_index(app, req, /*reset_view=*/true);
			}
			// A model loading in the background uploads a piece, or is swapped in (its
			// `landed` runs here). Also while the session is not running: the device lives.
			if (g_model_ready) g_loads.Pump(g_model);
			// The Library's missing pictures: only while it is on screen and frames run (in
			// the background it stops and lets its renderer go).
			if (g_model_ready) {
				const bool shown = app->window != nullptr && g_session_running && mvbrowser::showing();
				g_backfill.Tick(g_model, g_loads, shown, mvbrowser::thumbnail_candidates,
				                g_thumbs_paused.load(std::memory_order_relaxed));
			}
			// Drive frames from READY (not SYNCHRONIZED+): a CTS-compliant
			// runtime only advances READY->SYNCHRONIZED on the first
			// xrBeginFrame, so gating on SYNCHRONIZED+ deadlocks at READY ->
			// black (David's #507). render_frame honors shouldRender.
			// The smooth mode switch: one step per frame, before the rig is built.
			{
				static int64_t s_ms_prev_ns = 0;
				struct timespec ts;
				clock_gettime(CLOCK_MONOTONIC, &ts);
				const int64_t now_ns = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
				float ms_dt = s_ms_prev_ns == 0 ? 0.0f : (float)(now_ns - s_ms_prev_ns) * 1e-9f;
				if (ms_dt > 0.1f) ms_dt = 0.1f;
				s_ms_prev_ns = now_ns;
				const bool can_request = g_pfnReqMode != nullptr && g_session != XR_NULL_HANDLE;
				const uint32_t ms_count = g_rmode_count < 8 ? g_rmode_count : 8;
				const dxr::ModeSwitchFrame f = g_mode_switch.step(
				    ms_dt, can_request ? g_ms_want : -1, ms_count, g_rmode_vc,
				    g_rmode_current.load(std::memory_order_relaxed), g_depth_settings.depth(),
				    g_depth_settings.depth());
				if (!g_front_forced)
					g_screen_plane.glide(g_depth_settings.frontShare(), g_depth_settings.followsTurn(), ms_dt);
				g_ms_want = -1;
				g_ms_ipd = f.ipd;
				g_ms_parallax = f.parallax;
				if (f.fire && can_request) g_pfnReqMode(g_session, f.mode);
			}
			if (app->window != nullptr && g_session_running) {
				render_frame();
				// Between frames: a user's model that has settled gets its thumbnail.
				if (g_model_ready) g_thumbs.Tick(g_model);
				if (g_thumbs.TakeWritten()) mvbrowser::thumbnails_changed();
			}
		}
	}
}
