// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "browser_hud.h"

#include "model_browser.h"
#include "sample_provider.h"

#include "ColorPolicy.h"
#include "Log.h"
#include "ui/Icons.h"
#include "ui/ImGuiLayer.h"
#include "ui/UiScale.h"

#include <sys/system_properties.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>

namespace mvbrowser {

namespace {

// The touch metrics of the media player's Android leg (kTouchUiScale there).
constexpr float kTouchUiScale = 1.6f;
constexpr uint32_t kFramesInFlight = 3;

struct Hud {
	XrSession session = XR_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	XrSwapchain swapchain = XR_NULL_HANDLE;
	uint32_t w = 0, h = 0;
	VkCommandPool pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd[kFramesInFlight] = {};
	VkFence fence[kFramesInFlight] = {};
	uint32_t frame = 0;
	mp::ImGuiLayer imgui;
	std::unique_ptr<SampleProvider> provider;
	ModelBrowser browser;
	bool ready = false;
};

Hud *g_hud = nullptr;  // android_main only
std::atomic<bool> g_available{false};
std::atomic<bool> g_showing{false};
std::atomic<bool> g_show_request{false};
std::atomic<bool> g_hide_request{false};
std::atomic<int> g_pick{-1};
std::atomic<bool> g_other_files{false};

// The flat-mode borrow (android_main).
enum class Borrow { Idle, Borrowed, NotNeeded };
Borrow g_borrow = Borrow::Idle;
uint32_t g_borrow_prev = 0;
uint32_t g_borrow_flat = 0;

double now_s()
{
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// The player's choice of HUD format: R8G8B8A8_SRGB, else _UNORM, else the first the
// runtime offers. On an sRGB HUD ImGuiLayer draws through UNORM views (MUTABLE_FORMAT).
bool create_swapchain(Hud &hud, std::vector<VkImage> &images, VkFormat &format, bool &mutable_hud)
{
	uint32_t count = 0;
	if (xrEnumerateSwapchainFormats(hud.session, 0, &count, nullptr) != XR_SUCCESS || count == 0) return false;
	std::vector<int64_t> formats(count);
	if (xrEnumerateSwapchainFormats(hud.session, count, &count, formats.data()) != XR_SUCCESS) return false;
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
	mutable_hud = xrCreateSwapchain(hud.session, &ci, &hud.swapchain) == XR_SUCCESS;
	if (!mutable_hud) {
		LOG_WARN("browser: HUD swapchain with MUTABLE_FORMAT failed, retrying with a staging copy");
		ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
		                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
		if (xrCreateSwapchain(hud.session, &ci, &hud.swapchain) != XR_SUCCESS) {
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

bool create_commands(Hud &hud, uint32_t queue_family)
{
	VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pci.queueFamilyIndex = queue_family;
	if (vkCreateCommandPool(hud.device, &pci, nullptr, &hud.pool) != VK_SUCCESS) return false;
	VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	ai.commandPool = hud.pool;
	ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	ai.commandBufferCount = kFramesInFlight;
	if (vkAllocateCommandBuffers(hud.device, &ai, hud.cmd) != VK_SUCCESS) return false;
	VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	for (uint32_t i = 0; i < kFramesInFlight; ++i) {
		if (vkCreateFence(hud.device, &fci, nullptr, &hud.fence[i]) != VK_SUCCESS) return false;
	}
	return true;
}

void destroy(Hud &hud)
{
	if (hud.device != VK_NULL_HANDLE) vkDeviceWaitIdle(hud.device);
	hud.browser.Shutdown();
	hud.imgui.Shutdown();
	for (VkFence &f : hud.fence) {
		if (f != VK_NULL_HANDLE) vkDestroyFence(hud.device, f, nullptr);
		f = VK_NULL_HANDLE;
	}
	if (hud.pool != VK_NULL_HANDLE) vkDestroyCommandPool(hud.device, hud.pool, nullptr);
	hud.pool = VK_NULL_HANDLE;
	if (hud.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(hud.swapchain);
	hud.swapchain = XR_NULL_HANDLE;
}

} // namespace

bool
hud_init(const HudInit &init)
{
	char prop[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.mv.browser", prop) > 0 && prop[0] == '0') {
		LOG_INFO("browser: disabled by debug.dxr.mv.browser=0");
		return false;
	}
	if (g_hud != nullptr || init.window == nullptr) return false;
	const int32_t ww = ANativeWindow_getWidth(init.window);
	const int32_t wh = ANativeWindow_getHeight(init.window);
	if (ww <= 0 || wh <= 0) return false;

	auto hud = std::make_unique<Hud>();
	hud->session = init.session;
	hud->device = init.device;
	hud->queue = init.queue;
	hud->w = (uint32_t)ww;
	hud->h = (uint32_t)wh;

	std::vector<VkImage> images;
	VkFormat format = VK_FORMAT_UNDEFINED;
	bool mutable_hud = false;
	if (!create_swapchain(*hud, images, format, mutable_hud) || !create_commands(*hud, init.queue_family)) {
		LOG_WARN("browser: HUD setup failed; Open goes to the system picker");
		destroy(*hud);
		return false;
	}

	// The player's touch setup (its hud_init): metrics for fingers, the UI scale from the
	// density (dpi / 240 keeps the size it was tuned at on a 320 dpi tablet), 2 dp strokes.
	hud->imgui.SetMutableHud(mutable_hud);
	hud->imgui.SetMetricScale(kTouchUiScale);
	if (init.density_dpi > 0) hud->imgui.SetUiScale((float)init.density_dpi / 240.0f);
	mp::ui::g_iconStroke = mp::ui::Dp(2.0f);
	if (!hud->imgui.Init(nullptr, init.instance, init.physical_device, init.device, init.queue,
	                     init.queue_family, format, hud->w, hud->h, images, kFramesInFlight)) {
		LOG_WARN("browser: ImGuiLayer init failed; Open goes to the system picker");
		destroy(*hud);
		return false;
	}

	std::vector<SampleModel> models;
	for (const BrowserModel &m : init.models) models.push_back({m.file, m.title});
	hud->provider = std::make_unique<SampleProvider>(init.assets, std::move(models));
	if (!hud->browser.Init(init.physical_device, init.device, kFramesInFlight, hud->provider.get(),
	                       init.credits)) {
		destroy(*hud);
		return false;
	}
	hud->ready = true;
	g_hud = hud.release();
	g_available.store(true, std::memory_order_relaxed);
	LOG_INFO("browser: ready (%ux%u HUD, %zu samples)", g_hud->w, g_hud->h, init.models.size());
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

int
take_pick()
{
	return g_pick.exchange(-1, std::memory_order_relaxed);
}

bool
take_other_files()
{
	return g_other_files.exchange(false, std::memory_order_relaxed);
}

void
disable()
{
	LOG_WARN("browser: the runtime rejected the HUD layer; the browser is off this session");
	g_available.store(false, std::memory_order_relaxed);
	g_showing.store(false, std::memory_order_relaxed);
	g_show_request.store(false, std::memory_order_relaxed);
}

bool
render(XrCompositionLayerWindowSpaceDXR *layer)
{
	Hud *hud = g_hud;
	if (hud == nullptr || !hud->ready || !g_available.load(std::memory_order_relaxed)) return false;
	if (g_hide_request.exchange(false, std::memory_order_relaxed)) {
		g_showing.store(false, std::memory_order_relaxed);
	}
	if (g_show_request.exchange(false, std::memory_order_relaxed) && !g_showing.load(std::memory_order_relaxed)) {
		hud->browser.Reset();
		g_showing.store(true, std::memory_order_relaxed);
	}
	if (!g_showing.load(std::memory_order_relaxed)) return false;

	const uint32_t f = hud->frame;
	hud->frame = (hud->frame + 1) % kFramesInFlight;
	vkWaitForFences(hud->device, 1, &hud->fence[f], VK_TRUE, UINT64_MAX);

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

	hud->imgui.BeginFrame((float)hud->w, (float)hud->h, 0.0f, 0.0f, 1.0f, 1.0f);
	const ModelBrowser::Action action = hud->browser.Build((float)hud->w, (float)hud->h, now_s());

	VkCommandBuffer cmd = hud->cmd[f];
	vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &bi);
	hud->browser.RecordUploads(cmd);
	hud->imgui.RenderToHud(index, cmd);
	vkEndCommandBuffer(cmd);
	vkResetFences(hud->device, 1, &hud->fence[f]);
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cmd;
	const VkResult vr = vkQueueSubmit(hud->queue, 1, &si, hud->fence[f]);

	XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	xrReleaseSwapchainImage(hud->swapchain, &rel);
	if (vr != VK_SUCCESS) {
		LOG_ERROR("browser: vkQueueSubmit failed (%d)", (int)vr);
		return false;
	}

	switch (action) {
	case ModelBrowser::Action::Picked:
		g_pick.store(hud->provider->TakePick(), std::memory_order_relaxed);
		g_hide_request.store(true, std::memory_order_relaxed);
		break;
	case ModelBrowser::Action::OtherFiles:
		g_other_files.store(true, std::memory_order_relaxed);
		g_hide_request.store(true, std::memory_order_relaxed);
		break;
	case ModelBrowser::Action::Close: g_hide_request.store(true, std::memory_order_relaxed); break;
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

void
update_mode_borrow(uint32_t active, int32_t flat, void (*request)(uint32_t mode))
{
	const bool show = showing();
	switch (g_borrow) {
	case Borrow::Idle:
		if (!show) return;
		if (flat < 0 || active == (uint32_t)flat || request == nullptr) {
			g_borrow = Borrow::NotNeeded;  // already flat, or no flat mode to ask for
			return;
		}
		g_borrow_prev = active;
		g_borrow_flat = (uint32_t)flat;
		LOG_INFO("browser: borrowing the flat mode %d (was %u)", flat, active);
		request((uint32_t)flat);
		g_borrow = Borrow::Borrowed;
		return;
	case Borrow::Borrowed:
		if (show) return;
		// Hand the mode back only if it is still the one we asked for: a mode the user
		// (or the runtime) chose meanwhile wins.
		if (active == g_borrow_flat && request != nullptr) {
			LOG_INFO("browser: handing back mode %u", g_borrow_prev);
			request(g_borrow_prev);
		}
		g_borrow = Borrow::Idle;
		return;
	case Borrow::NotNeeded:
		if (!show) g_borrow = Borrow::Idle;
		return;
	}
}

} // namespace mvbrowser
