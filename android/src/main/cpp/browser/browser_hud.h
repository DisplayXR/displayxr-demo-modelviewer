// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// browser_hud: the in-app model browser as a full-window HUD layer, next to the
// existing button bar (hud_bar.{h,cpp}, which keeps working). It owns:
//   - a full-window swapchain submitted as an XrCompositionLayerWindowSpaceDXR
//     (x = y = 0, w = h = 1, disparity 0), the media player's HUD recipe;
//   - Dear ImGui through the player's ImGuiLayer (copied verbatim under
//     from_mediaplayer/), with its own command buffers and fences, because the
//     model renderer records and submits its own;
//   - the browser view (model_browser.h) over one source, "Samples" (sample_provider.h);
//   - the flat-mode borrow: while the browser shows, the panel is asked for its 2D
//     mode so the page reads cleanly, and the previous mode is handed back on close
//     unless something else changed the mode meanwhile.
//
// Threads: request_show / request_back / showing / push_touch are safe from any thread
// (the Java UI thread calls them through JNI). Everything else runs on android_main,
// which is also where main.cpp renders.
#pragma once

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <android/asset_manager.h>
#include <android/native_window.h>
#include <jni.h>
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_cocoa_window_binding.h>  // XrCompositionLayerWindowSpaceDXR

#include <cstdint>
#include <string>
#include <vector>

namespace mvbrowser {

struct BrowserModel {
	std::string file;   // asset file name, e.g. "Fox.glb"
	std::string title;  // tile caption, e.g. "Fox"
};

struct HudInit {
	XrSession session = XR_NULL_HANDLE;
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	uint32_t queue_family = 0;
	ANativeWindow *window = nullptr;  // the HUD is the window's pixel size
	int32_t density_dpi = 0;          // AConfiguration_getDensity; 0 = unknown
	AAssetManager *assets = nullptr;
	std::vector<BrowserModel> models;  // in the order main.cpp indexes them
	std::string credits;               // the footer: licences of the bundled models
};

// Bring the browser up. Non-fatal: false leaves the app as it was (Open goes straight
// to the system picker). `debug.dxr.mv.browser 0` disables it.
bool hud_init(const HudInit &init);
void hud_destroy();

// Show the browser. False when it is not available (the caller falls back to the picker).
bool request_show();
// Back: true if the browser was showing (it closes), false to let the system handle it.
bool request_back();
bool showing();
// One pointer event, window fractions (0..1). action: 0 down, 1 up, 2 move (MotionEvent).
void push_touch(int action, float fx, float fy);

// What the user did, for android_main to service. take_pick: the model's index or -1.
int take_pick();
bool take_other_files();

// Render thread, between xrBeginFrame and xrEndFrame: when showing, draw this frame and
// fill `layer` (returns true). The layer goes last, over the projection and the bar.
bool render(XrCompositionLayerWindowSpaceDXR *layer);

// android_main, every loop: the flat-mode borrow. `active` is the current rendering-mode
// index, `flat` the requestable 2D mode (or -1 when there is none), `request` asks the
// runtime for a mode.
void update_mode_borrow(uint32_t active, int32_t flat, void (*request)(uint32_t mode));

// The runtime rejected the layer: stop showing it this session (Open falls back to the picker).
void disable();

} // namespace mvbrowser
