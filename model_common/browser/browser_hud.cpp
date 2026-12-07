// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "browser_hud.h"

#include "desktop_places.h"
#include "grid_3d_renderer.h"
#include "model_browser.h"

#include "dxr_browser/grid_3d.h"
#include "dxr_browser/layout.h"

#include "ColorPolicy.h"
#include "Log.h"
#include "ui/Icons.h"
#include "ui/ImGuiLayer.h"
#include "ui/UiScale.h"

#include "imgui.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <mutex>
#include <vector>

namespace mvbrowser {

namespace {

// The touch metrics of the media player's Android leg (kTouchUiScale there).
constexpr float kTouchUiScale = 1.6f;
constexpr uint32_t kFramesInFlight = 3;

struct Hud {
	HudInit init;
	XrSwapchain swapchain = XR_NULL_HANDLE;
	uint32_t w = 0, h = 0;
	VkFormat format = VK_FORMAT_UNDEFINED;
	bool mutableHud = false;
	VkCommandPool pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd[kFramesInFlight] = {};
	VkFence fence[kFramesInFlight] = {};
	uint32_t frame = 0;
	mp::ImGuiLayer imgui;
	std::unique_ptr<ModelProvider> provider;
	ModelBrowser browser;
	bool ready = false;    // the swapchain, ImGui and the view are up
	bool failed = false;   // making them failed: the browser is off
	int failedFrames = 0;  // report_frame

	// The 3D grid's projection pass (render_grid_3d).
	Grid3DRenderer grid;
	VkFormat gridFormat = VK_FORMAT_UNDEFINED;  // what `grid` was made for; UNDEFINED: not made
	bool gridFailed = false;
	VkCommandBuffer gridCmd = VK_NULL_HANDLE;
	VkFence gridFence = VK_NULL_HANDLE;
	bool built = false;       // render() laid the page out this frame, render_grid_3d not run yet
	bool gridDrawn = false;   // the last projection pass drew the grid: the page may be see-through

	// The page's remembered settings (the 3D grid switch), and their file.
	dxr::browser::ViewPrefs prefs;
	std::string prefsPath;
};

Hud *g_hud = nullptr;  // the render thread only
std::atomic<bool> g_available{false};
std::atomic<bool> g_showing{false};
std::atomic<bool> g_show_request{false};
std::atomic<bool> g_hide_request{false};
std::atomic<bool> g_other_files{false};
std::atomic<bool> g_add_folder{false};
std::atomic<bool> g_grid3d{false};         // the "2D | 3D" switch (remembered, browser_view.txt)
std::atomic<bool> g_mode3d_available{false};  // the panel has a requestable 3D mode

std::mutex g_mutex;  // the pick, and the desktop input queue
std::string g_pick;
bool g_picked = false;

struct InputEvent {
	enum Type { Move, Button, Wheel, Leave, KeyEvent } type;
	float x = 0.0f, y = 0.0f;
	int button = 0;
	bool down = false;
	Key key = Key::Escape;
};
std::vector<InputEvent> g_input;
std::vector<std::string> g_new_folders;  // add_folder(), for the render thread

// The mode borrow (the mode-requesting thread).
dxr::browser::ModeBorrow g_borrow;

double now_s()
{
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

ImGuiKey ImKey(Key k)
{
	switch (k) {
	case Key::Escape: return ImGuiKey_Escape;
	case Key::PageUp: return ImGuiKey_PageUp;
	case Key::PageDown: return ImGuiKey_PageDown;
	case Key::Home: return ImGuiKey_Home;
	case Key::End: return ImGuiKey_End;
	case Key::Up: return ImGuiKey_UpArrow;
	case Key::Down: return ImGuiKey_DownArrow;
	case Key::Left: return ImGuiKey_LeftArrow;
	case Key::Right: return ImGuiKey_RightArrow;
	case Key::Enter: return ImGuiKey_Enter;
	}
	return ImGuiKey_None;
}

// The player's choice of HUD format: R8G8B8A8_SRGB, else _UNORM, else the first the
// runtime offers. On an sRGB HUD ImGuiLayer draws through UNORM views (MUTABLE_FORMAT).
// `mutable_hud` in: try MUTABLE_FORMAT first; out: whether that is what was made.
bool create_swapchain(Hud &hud, std::vector<VkImage> &images, VkFormat &format, bool &mutable_hud)
{
	uint32_t count = 0;
	if (xrEnumerateSwapchainFormats(hud.init.session, 0, &count, nullptr) != XR_SUCCESS || count == 0) return false;
	std::vector<int64_t> formats(count);
	if (xrEnumerateSwapchainFormats(hud.init.session, count, &count, formats.data()) != XR_SUCCESS) return false;
	int64_t fmt = formats[0];
	bool found = false;
	for (int64_t want : {(int64_t)mp::color::kR8G8B8A8_SRGB, (int64_t)mp::color::kR8G8B8A8_UNORM}) {
		for (int64_t f : formats) {
			if (f == want) {
				fmt = f;
				found = true;
				break;
			}
		}
		if (found) break;
	}
	XrSwapchainCreateInfo ci = {};
	ci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
	                XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
	ci.format = fmt;
	ci.sampleCount = 1;
	ci.width = hud.w;
	ci.height = hud.h;
	ci.faceCount = 1;
	ci.arraySize = 1;
	ci.mipCount = 1;
	const bool try_mutable = mutable_hud;
	mutable_hud = try_mutable && xrCreateSwapchain(hud.init.session, &ci, &hud.swapchain) == XR_SUCCESS;
	if (!mutable_hud) {
		if (try_mutable) LOG_WARN("browser: HUD swapchain with MUTABLE_FORMAT failed, retrying with a staging copy");
		ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
		                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
		if (xrCreateSwapchain(hud.init.session, &ci, &hud.swapchain) != XR_SUCCESS) {
			hud.swapchain = XR_NULL_HANDLE;
			return false;
		}
	}
	uint32_t n = 0;
	xrEnumerateSwapchainImages(hud.swapchain, 0, &n, nullptr);
	std::vector<XrSwapchainImageVulkanKHR> xr_images(n);
	for (auto &im : xr_images) {
		im.type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
		im.next = nullptr;
	}
	if (n == 0 || xrEnumerateSwapchainImages(hud.swapchain, n, &n,
	                                         (XrSwapchainImageBaseHeader *)xr_images.data()) != XR_SUCCESS) {
		return false;
	}
	images.clear();
	for (const auto &im : xr_images) images.push_back(im.image);
	format = (VkFormat)fmt;
	LOG_INFO("browser: HUD swapchain %ux%u, %u images, format %lld (%s)", hud.w, hud.h, n, (long long)fmt,
	         mp::color::IsSrgb8(fmt) ? "sRGB" : "UNORM");
	return true;
}

// The page's settings: <dir>/browser_view.txt, dxr::browser::ViewPrefs text (today only
// `grid3d=on`, written while the switch is on; a future settings page reads and writes the
// same file).
void load_prefs(Hud &hud, const std::string &dir)
{
	if (dir.empty()) return;
	hud.prefsPath = (std::filesystem::path(dir) / "browser_view.txt").string();
	std::ifstream in(hud.prefsPath, std::ios::binary);
	if (!in) return;  // a fresh install: 2D
	std::stringstream text;
	text << in.rdbuf();
	hud.prefs = dxr::browser::ParseViewPrefs(text.str(), 0.0f, 1.0e6f);
	g_grid3d.store(hud.prefs.grid3D, std::memory_order_relaxed);
	LOG_INFO("browser: view settings from %s (3D grid %s)", hud.prefsPath.c_str(), hud.prefs.grid3D ? "on" : "off");
}

void save_prefs(Hud &hud)
{
	if (hud.prefsPath.empty()) return;
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(hud.prefsPath).parent_path(), ec);
	std::ofstream out(hud.prefsPath, std::ios::binary | std::ios::trunc);
	out << dxr::browser::FormatViewPrefs(hud.prefs);
	if (!out) LOG_WARN("browser: could not write %s", hud.prefsPath.c_str());
}

bool create_commands(Hud &hud)
{
	VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pci.queueFamilyIndex = hud.init.queue_family;
	if (vkCreateCommandPool(hud.init.device, &pci, nullptr, &hud.pool) != VK_SUCCESS) return false;
	VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	ai.commandPool = hud.pool;
	ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	ai.commandBufferCount = kFramesInFlight;
	if (vkAllocateCommandBuffers(hud.init.device, &ai, hud.cmd) != VK_SUCCESS) return false;
	VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	for (uint32_t i = 0; i < kFramesInFlight; ++i) {
		if (vkCreateFence(hud.init.device, &fci, nullptr, &hud.fence[i]) != VK_SUCCESS) return false;
	}
	// The 3D grid's pass: one buffer, waited on before the projection image is released.
	ai.commandBufferCount = 1;
	if (vkAllocateCommandBuffers(hud.init.device, &ai, &hud.gridCmd) != VK_SUCCESS) return false;
	if (vkCreateFence(hud.init.device, &fci, nullptr, &hud.gridFence) != VK_SUCCESS) return false;
	return true;
}

void destroy(Hud &hud)
{
	if (hud.init.device != VK_NULL_HANDLE) vkDeviceWaitIdle(hud.init.device);
	hud.grid.cleanup();
	hud.gridFormat = VK_FORMAT_UNDEFINED;
	hud.browser.Shutdown();
	hud.imgui.Shutdown();
	for (VkFence &f : hud.fence) {
		if (f != VK_NULL_HANDLE) vkDestroyFence(hud.init.device, f, nullptr);
		f = VK_NULL_HANDLE;
	}
	if (hud.gridFence != VK_NULL_HANDLE) vkDestroyFence(hud.init.device, hud.gridFence, nullptr);
	hud.gridFence = VK_NULL_HANDLE;
	hud.gridCmd = VK_NULL_HANDLE;  // freed with the pool
	if (hud.pool != VK_NULL_HANDLE) vkDestroyCommandPool(hud.init.device, hud.pool, nullptr);
	hud.pool = VK_NULL_HANDLE;
	if (hud.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(hud.swapchain);
	hud.swapchain = XR_NULL_HANDLE;
	hud.ready = false;
}

// The swapchain, the command buffers, ImGui and the view, at hud.w x hud.h.
bool bring_up(Hud &hud)
{
	std::vector<VkImage> images;
	hud.mutableHud = true;
	if (!create_swapchain(hud, images, hud.format, hud.mutableHud) || !create_commands(hud)) {
		LOG_WARN("browser: HUD setup failed; Open goes to the system's file dialog");
		destroy(hud);
		return false;
	}
	hud.imgui.SetMutableHud(hud.mutableHud);
	const float scale = hud.init.ui_scale > 0.0f ? hud.init.ui_scale : 1.0f;
	if (hud.init.touch) {
		// The player's touch setup (its hud_init): metrics for fingers, the UI scale from the
		// density (dpi / 240 keeps the size it was tuned at on a 320 dpi tablet), 2 dp strokes.
		hud.imgui.SetMetricScale(kTouchUiScale);
		if (hud.init.ui_scale > 0.0f) hud.imgui.SetUiScale(hud.init.ui_scale);
		mp::ui::g_iconStroke = mp::ui::Dp(2.0f);
	} else {
		// Desktop: the player's desktop metrics (metric scale 1, the desktop type scale) at
		// the window's display scale; strokes a fixed fraction of each glyph's box.
		hud.imgui.SetUiScale(scale);
		mp::ui::g_iconStroke = 0.0f;
	}
	if (!hud.imgui.Init(nullptr, hud.init.instance, hud.init.physical_device, hud.init.device, hud.init.queue,
	                    hud.init.queue_family, hud.format, hud.w, hud.h, images, kFramesInFlight)) {
		LOG_WARN("browser: ImGuiLayer init failed; Open goes to the system's file dialog");
		destroy(hud);
		return false;
	}
	if (!hud.browser.Init(hud.init.physical_device, hud.init.device, kFramesInFlight, hud.provider.get(),
	                      hud.init.touch ? ModelBrowser::Look::Touch : ModelBrowser::Look::Desktop)) {
		destroy(hud);
		return false;
	}
	hud.ready = true;
	LOG_INFO("browser: ready (%ux%u HUD, %s)", hud.w, hud.h, hud.init.touch ? "touch" : "desktop");
	return true;
}

// A new window size: a new swapchain at it, the same ImGui context, style and font.
bool resize(Hud &hud, uint32_t w, uint32_t h)
{
	vkDeviceWaitIdle(hud.init.device);
	if (hud.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(hud.swapchain);
	hud.swapchain = XR_NULL_HANDLE;
	hud.w = w;
	hud.h = h;
	std::vector<VkImage> images;
	const bool wanted_mutable = hud.mutableHud;
	bool got_mutable = wanted_mutable;
	VkFormat format = VK_FORMAT_UNDEFINED;
	if (!create_swapchain(hud, images, format, got_mutable) || got_mutable != wanted_mutable ||
	    !hud.imgui.RecreateTarget(format, w, h, images)) {
		LOG_WARN("browser: could not follow the window to %ux%u; the browser is off", w, h);
		return false;
	}
	hud.format = format;
	return true;
}

void apply_desktop_input(Hud &hud)
{
	std::vector<InputEvent> events;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		events.swap(g_input);
	}
	if (events.empty()) return;
	ImGuiIO &io = ImGui::GetIO();
	for (const InputEvent &e : events) {
		switch (e.type) {
		case InputEvent::Move:
			io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
			io.AddMousePosEvent(e.x, e.y);
			break;
		case InputEvent::Button:
			io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
			if (e.button >= 0 && e.button < 3) io.AddMouseButtonEvent(e.button, e.down);
			break;
		case InputEvent::Wheel: io.AddMouseWheelEvent(0.0f, e.y); break;
		case InputEvent::Leave: io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); break;
		case InputEvent::KeyEvent: io.AddKeyEvent(ImKey(e.key), e.down); break;
		}
	}
	(void)hud;
}

// The folders add_folder() was handed: add them to the places, list again, and show the
// last one added once the list arrives. Render thread.
void take_folders(Hud &hud)
{
	std::vector<std::string> paths;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		paths.swap(g_new_folders);
	}
	if (paths.empty() || hud.init.places == nullptr) return;
	int select = -1;
	for (const std::string &path : paths) {
		const size_t before = hud.init.places->Folders().size();
		if (!hud.init.places->AddFolder(path)) {
			LOG_WARN("browser: not added (not a folder, or too many): %s", path.c_str());
			continue;
		}
		// A new folder goes last; one already listed keeps its place (and the view).
		const size_t after = hud.init.places->Folders().size();
		if (after > before) select = kSourceFolder + (int)(after - 1);
	}
	if (select >= 0) hud.browser.SelectTagWhenListed(select);
	hud.provider->Refresh();
}

void push_input(const InputEvent &e)
{
	if (!g_available.load(std::memory_order_relaxed)) return;
	std::lock_guard<std::mutex> lock(g_mutex);
	// Bound the queue: a stalled render thread wants the newest events, not a backlog.
	if (g_input.size() > 256) g_input.erase(g_input.begin());
	g_input.push_back(e);
}

} // namespace

bool
hud_init(const HudInit &init)
{
	if (g_hud != nullptr) return false;
	if (init.session == XR_NULL_HANDLE || init.device == VK_NULL_HANDLE || !init.io) return false;
	auto hud = std::make_unique<Hud>();
	hud->init = init;
	hud->provider = std::make_unique<ModelProvider>(init.io, init.catalog, init.async);
	load_prefs(*hud, !init.state_dir.empty() ? init.state_dir
	                 : init.places != nullptr ? init.places->Dir()
	                                          : std::string());
	if (init.width > 0 && init.height > 0) {
		hud->w = init.width;
		hud->h = init.height;
		if (!bring_up(*hud)) return false;
	}
	g_hud = hud.release();
	g_available.store(true, std::memory_order_relaxed);
	LOG_INFO("browser: available (%s)", init.touch ? "touch" : "desktop");
	return true;
}

void
hud_destroy()
{
	g_available.store(false, std::memory_order_relaxed);
	g_showing.store(false, std::memory_order_relaxed);
	if (g_hud == nullptr) return;
	destroy(*g_hud);
	delete g_hud;
	g_hud = nullptr;
}

bool
available()
{
	return g_available.load(std::memory_order_relaxed);
}

bool
request_show()
{
	if (!g_available.load(std::memory_order_relaxed)) return false;
	g_hide_request.store(false, std::memory_order_relaxed);
	g_show_request.store(true, std::memory_order_relaxed);
	return true;
}

bool
request_back()
{
	if (!g_showing.load(std::memory_order_relaxed) && !g_show_request.load(std::memory_order_relaxed)) {
		return false;
	}
	g_show_request.store(false, std::memory_order_relaxed);
	g_hide_request.store(true, std::memory_order_relaxed);
	return true;
}

bool
showing()
{
	return g_showing.load(std::memory_order_relaxed) || g_show_request.load(std::memory_order_relaxed);
}

void
push_touch(int action, float fx, float fy)
{
	Hud *hud = g_hud;
	if (hud == nullptr || !hud->ready) return;
	hud->imgui.PushPointer(action, fx * (float)hud->w, fy * (float)hud->h);
}

void
pointer_move(float x, float y)
{
	InputEvent e{InputEvent::Move};
	e.x = x;
	e.y = y;
	push_input(e);
}

void
pointer_button(int button, bool down)
{
	InputEvent e{InputEvent::Button};
	e.button = button;
	e.down = down;
	push_input(e);
}

void
pointer_wheel(float notches)
{
	InputEvent e{InputEvent::Wheel};
	e.y = notches;
	push_input(e);
}

void
pointer_leave()
{
	push_input(InputEvent{InputEvent::Leave});
}

void
key(Key k, bool down)
{
	InputEvent e{InputEvent::KeyEvent};
	e.key = k;
	e.down = down;
	push_input(e);
}

bool
take_pick(std::string &uri)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_picked) return false;
	g_picked = false;
	uri = g_pick;
	return true;
}

bool
take_other_files()
{
	return g_other_files.exchange(false, std::memory_order_relaxed);
}

bool
take_add_folder()
{
	return g_add_folder.exchange(false, std::memory_order_relaxed);
}

void
add_folder(const std::string &path)
{
	// Any thread (Windows runs its folder dialog on the window's thread): the render
	// thread adds it (take_folders) and shows it.
	if (path.empty()) return;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_new_folders.push_back(path);
	}
	request_show();
}

void
note_opened(const std::string &path)
{
	Hud *hud = g_hud;
	if (hud == nullptr || hud->init.places == nullptr) return;
	hud->init.places->NoteOpened(path);
}

void
disable()
{
	LOG_WARN("browser: the runtime rejected the HUD layer; the browser is off this session");
	g_available.store(false, std::memory_order_relaxed);
	g_showing.store(false, std::memory_order_relaxed);
	g_show_request.store(false, std::memory_order_relaxed);
}

void
report_frame(bool submitted_ok)
{
	Hud *hud = g_hud;
	if (hud == nullptr) return;
	hud->failedFrames = submitted_ok ? 0 : hud->failedFrames + 1;
	if (hud->failedFrames >= 3) {
		hud->failedFrames = 0;
		disable();
	}
}

bool
render(XrCompositionLayerWindowSpaceDXR *layer, uint32_t width, uint32_t height, float ui_scale)
{
	Hud *hud = g_hud;
	if (hud == nullptr || hud->failed || !g_available.load(std::memory_order_relaxed)) return false;
	if (g_hide_request.exchange(false, std::memory_order_relaxed)) {
		g_showing.store(false, std::memory_order_relaxed);
	}
	const bool show = g_show_request.exchange(false, std::memory_order_relaxed);
	if (!g_showing.load(std::memory_order_relaxed) && !show) {
		// Hidden: drop what arrived for the page, so an old click cannot fire on the next show.
		std::lock_guard<std::mutex> lock(g_mutex);
		g_input.clear();
		return false;
	}

	// Desktop: make the HUD on the first show, and follow the window.
	if (width > 0 && height > 0) {
		if (!hud->ready) {
			hud->w = width;
			hud->h = height;
			if (ui_scale > 0.0f) hud->init.ui_scale = ui_scale;
			if (!bring_up(*hud)) {
				hud->failed = true;
				disable();
				return false;
			}
		} else if (width != hud->w || height != hud->h) {
			if (!resize(*hud, width, height)) {
				hud->failed = true;
				disable();
				return false;
			}
		}
		if (ui_scale > 0.0f && !hud->init.touch && ui_scale != mp::ui::g_uiScale) {
			hud->imgui.SetUiScale(ui_scale);  // the window moved to a display with another scale
		}
	}
	if (!hud->ready) return false;

	if (show && !g_showing.load(std::memory_order_relaxed)) {
		hud->browser.Reset();
		hud->gridDrawn = false;  // the page starts opaque; see-through once the grid is drawn
		g_showing.store(true, std::memory_order_relaxed);
	}
	take_folders(*hud);  // after Reset, so the folder it selects survives the show

	const uint32_t f = hud->frame;
	hud->frame = (hud->frame + 1) % kFramesInFlight;
	vkWaitForFences(hud->init.device, 1, &hud->fence[f], VK_TRUE, UINT64_MAX);

	uint32_t index = 0;
	XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
	if (xrAcquireSwapchainImage(hud->swapchain, &acq, &index) != XR_SUCCESS) return false;
	XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wait.timeout = XR_INFINITE_DURATION;
	if (xrWaitSwapchainImage(hud->swapchain, &wait) != XR_SUCCESS) {
		XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		xrReleaseSwapchainImage(hud->swapchain, &rel);
		return false;
	}

	if (!hud->init.touch) apply_desktop_input(*hud);
	hud->imgui.BeginFrame((float)hud->w, (float)hud->h, 0.0f, 0.0f, 1.0f, 1.0f);
	// The 3D grid: the switch shows when the panel has a 3D mode; the page lets the grid
	// through only where the last projection pass drew it (never a hole onto nothing).
	const bool have3D = g_mode3d_available.load(std::memory_order_relaxed);
	hud->browser.SetGrid3D(have3D, have3D && g_grid3d.load(std::memory_order_relaxed), hud->gridDrawn);
	hud->gridDrawn = false;
	const ModelBrowser::Action action = hud->browser.Build((float)hud->w, (float)hud->h, now_s());
	hud->built = true;

	VkCommandBuffer cmd = hud->cmd[f];
	vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &bi);
	hud->browser.RecordUploads(cmd);
	hud->imgui.RenderToHud(index, cmd);
	vkEndCommandBuffer(cmd);
	vkResetFences(hud->init.device, 1, &hud->fence[f]);
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cmd;
	const VkResult vr = vkQueueSubmit(hud->init.queue, 1, &si, hud->fence[f]);

	XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	xrReleaseSwapchainImage(hud->swapchain, &rel);
	if (vr != VK_SUCCESS) {
		LOG_ERROR("browser: vkQueueSubmit failed (%d)", (int)vr);
		return false;
	}

	switch (action) {
	case ModelBrowser::Action::Picked: {
		std::string uri;
		if (hud->provider->TakePick(uri)) {
			std::lock_guard<std::mutex> lock(g_mutex);
			g_pick = uri;
			g_picked = true;
			LOG_INFO("browser: picked %s", uri.c_str());
		}
		g_hide_request.store(true, std::memory_order_relaxed);
		break;
	}
	case ModelBrowser::Action::OtherFiles:
		LOG_INFO("browser: other files (the system dialog)");
		g_other_files.store(true, std::memory_order_relaxed);
		g_hide_request.store(true, std::memory_order_relaxed);
		break;
	case ModelBrowser::Action::AddFolder:
		// The page stays up behind the folder dialog; add_folder() shows the new place.
		g_add_folder.store(true, std::memory_order_relaxed);
		break;
	case ModelBrowser::Action::RemoveFolder:
		if (hud->init.places != nullptr && hud->browser.RemovedFolder() >= 0) {
			hud->init.places->RemoveFolder((size_t)hud->browser.RemovedFolder());
			hud->provider->Refresh();
		}
		break;
	case ModelBrowser::Action::Close: g_hide_request.store(true, std::memory_order_relaxed); break;
	case ModelBrowser::Action::Toggle3D: {
		const bool on = !g_grid3d.load(std::memory_order_relaxed);
		g_grid3d.store(on, std::memory_order_relaxed);  // the mode borrow follows (update_mode_borrow)
		hud->prefs.grid3D = on;
		save_prefs(*hud);
		LOG_INFO("browser: 3D grid %s", on ? "on" : "off");
		break;
	}
	case ModelBrowser::Action::None: break;
	}

	*layer = {};
	layer->type = (XrStructureType)XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR;
	layer->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
	layer->subImage.swapchain = hud->swapchain;
	layer->subImage.imageRect.offset = {0, 0};
	layer->subImage.imageRect.extent = {(int32_t)hud->w, (int32_t)hud->h};
	layer->subImage.imageArrayIndex = 0;
	layer->x = 0.0f;
	layer->y = 0.0f;
	layer->width = 1.0f;
	layer->height = 1.0f;
	layer->disparity = 0.0f;
	return true;
}

bool
render_grid_3d(VkImage image, VkFormat format, uint32_t atlas_width, uint32_t atlas_height, uint32_t render_width,
               uint32_t render_height, uint32_t tile_columns, uint32_t view_count)
{
	Hud *hud = g_hud;
	if (hud == nullptr || !hud->ready || !hud->built) return false;
	hud->built = false;  // one pass per laid-out page
	if (!g_showing.load(std::memory_order_relaxed) || image == VK_NULL_HANDLE) return false;
	const dxr::browser::Grid3DFrame &frame = hud->browser.Frame3D();
	if (!frame.active) return false;
	if (hud->gridFormat != format) {
		if (hud->gridFailed) return false;
		vkDeviceWaitIdle(hud->init.device);
		hud->grid.cleanup();
		hud->gridFormat = VK_FORMAT_UNDEFINED;
		if (!hud->grid.init(hud->init.physical_device, hud->init.device, format, kFramesInFlight)) {
			LOG_WARN("browser: the 3D grid is off this session (its pass could not be made)");
			hud->grid.cleanup();
			hud->gridFailed = true;
			return false;
		}
		hud->gridFormat = format;
	}
	vkWaitForFences(hud->init.device, 1, &hud->gridFence, VK_TRUE, UINT64_MAX);
	VkCommandBuffer cmd = hud->gridCmd;
	vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &bi);
	const bool drew = hud->grid.draw(cmd, image, atlas_width, atlas_height, render_width, render_height, tile_columns,
	                                 view_count, frame);
	vkEndCommandBuffer(cmd);
	if (!drew) return false;  // nothing recorded: the caller renders as usual
	vkResetFences(hud->init.device, 1, &hud->gridFence);
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cmd;
	if (vkQueueSubmit(hud->init.queue, 1, &si, hud->gridFence) != VK_SUCCESS) {
		LOG_ERROR("browser: 3D grid submit failed");
		return false;
	}
	// Done before the caller releases the image (the model renderer waits the same way).
	vkWaitForFences(hud->init.device, 1, &hud->gridFence, VK_TRUE, UINT64_MAX);
	hud->gridDrawn = true;
	return true;
}

void
update_mode_borrow(uint32_t active, int32_t flat, int32_t mode3d, const std::function<void(uint32_t mode)> &request)
{
	g_mode3d_available.store(mode3d >= 0, std::memory_order_relaxed);
	int32_t ask = -1;
	if (showing()) {
		// The page shows flat (the 2D mode) unless its 3D grid is on: then the 3D mode.
		const int32_t want = dxr::browser::BrowserMode(g_grid3d.load(std::memory_order_relaxed), flat, mode3d);
		const bool first = !g_borrow.Borrowing();
		ask = g_borrow.Borrow(want, (int32_t)active);
		if (first && want >= 0) LOG_INFO("browser: borrowing mode %d (was %u)", want, active);
	} else if (g_borrow.Borrowing()) {
		ask = g_borrow.Return((int32_t)active);
		if (ask >= 0) LOG_INFO("browser: handing back mode %d", ask);
	}
	if (ask >= 0 && request) request((uint32_t)ask);
}

} // namespace mvbrowser
