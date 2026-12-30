// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "model_thumbnail.h"

#include "model_orbit.h"         // common/: BuildSceneTransform, ScreenPlane
#include "model_renderer.h"
#include "model_vulkan_utils.h"

#include "Log.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace mvbrowser {

namespace {

constexpr float kCentringFill = 0.8f;  // dxr::kAutoFitDefaultFill: the robust frame's guard
constexpr double kSettleSeconds = 1.0;
constexpr int kSettleFrames = 30;

// Copies the renderer's state a capture changes, and puts it back.
struct SavedState {
	float scene[16];
	bool sceneSet = false;
	bool animated = false;
	int clip = 0;
	float time = 0.0f;
};

// A host-visible memory type for the readback that the CPU reads through its caches when
// the device has one: reading the copy out of uncached memory costs the render thread
// several frames on a mobile GPU.
VkMemoryPropertyFlags
ReadbackMemoryFlags(VkPhysicalDevice phys)
{
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(phys, &mp);
	const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
	for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
		if ((mp.memoryTypes[i].propertyFlags & cached) == cached) return cached;
	}
	return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}

} // namespace

bool
RenderThumbnailPair(ModelRenderer &renderer, const ThumbnailShot &shot, ThumbnailCapture &cap)
{
	if (!renderer.hasModel() || shot.viewPx == 0 || shot.side == 0) return false;
	VkDevice dev = renderer.device();
	VkPhysicalDevice phys = renderer.physicalDevice();
	VkQueue queue = renderer.queue();
	if (dev == VK_NULL_HANDLE || phys == VK_NULL_HANDLE || queue == VK_NULL_HANDLE) return false;

	// The opening frame: the robust centring every leg opens with (the box centre on the
	// glass when the renderer has no surface statistics), no turn.
	float pivot[3], extent[3], zdp = 0.0f, restShift = 0.0f;
	if (renderer.getCenteringFrame(kCentringFill, pivot, extent, &zdp)) {
		restShift = pivot[2] - zdp;
	} else if (!renderer.getRobustSceneBounds(0.05f, 0.95f, pivot, extent)) {
		return false;
	}
	const float larger = std::max(extent[0], extent[1]);
	if (!(larger > 1e-6f) || !std::isfinite(larger)) return false;
	const float vH = larger / shot.canvasFill;

	SavedState saved;
	saved.sceneSet = renderer.hasSceneTransform();
	std::memcpy(saved.scene, renderer.sceneTransform(), sizeof(saved.scene));
	{
		std::string name;
		int count = 0;
		float duration = 0.0f;
		bool playing = false;
		saved.animated = renderer.getPlaybackInfo(name, saved.clip, count, saved.time, duration, playing);
	}

	// The opening pose: clip 0 at 0 s, no turn, the viewer's own screen plane.
	if (saved.animated) renderer.poseAnimation(0, 0.0f);
	const XrPosef pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {pivot[0], pivot[1], pivot[2]}};
	modelviewer::ScreenPlane screenPlane;  // the fixed slide without surface statistics
	screenPlane.set(renderer.getDepthPoints(), pivot, shot.depthFront, restShift);
	const float shift = screenPlane.shiftFor(pose.orientation);
	float scene[16];
	modelviewer::BuildSceneTransform(scene, pose, 1.0f, shift);
	renderer.setSceneTransform(scene);
	renderer.setOverlayEnabled(false);
	renderer.setCaptureFullScale(true);
	const bool wasHidden = renderer.modelHidden();  // another model is loading (model_load_queue.h)
	renderer.setModelHidden(false);
	renderer.beginContentMaskFrame(false);  // a capture adds nothing to the frame's mask

	// One image: the opaque views in the top row, the see-through ones (for the
	// silhouettes) below. At least the renderer's own target size, so it renders without
	// recreating its targets.
	const uint32_t R = shot.viewPx;
	uint32_t tw = 0, th = 0;
	renderer.targetExtent(tw, th);
	const uint32_t iw = std::max(tw, 2 * R), ih = std::max(th, 2 * R);
	const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;  // the shader encodes: sRGB-encoded bytes
	ModelImage image = modelCreateImage2D(dev, phys, iw, ih, format,
	                                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	                                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
	const VkDeviceSize bytes = (VkDeviceSize)2 * R * 2 * R * 4;
	ModelBuffer readback =
	    modelCreateBuffer(dev, phys, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, ReadbackMemoryFlags(phys));
	VkCommandPool pool = VK_NULL_HANDLE;
	VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
	pci.queueFamilyIndex = renderer.queueFamily();
	bool ok = image.image != VK_NULL_HANDLE && readback.buffer != VK_NULL_HANDLE &&
	          vkCreateCommandPool(dev, &pci, nullptr, &pool) == VK_SUCCESS;

	if (ok) {
		float view[2][16], proj[2][16];
		for (int v = 0; v < 2; ++v) ThumbnailViewMatrices(shot, vH, v, view[v], proj[v]);
		// glTF BLEND: one back-to-front order for both views.
		const float* sortViews[2] = {view[0], view[1]};
		renderer.setBlendSortViews(sortViews, 2);
		// renderEye submits and waits per view outside a beginFrame()/endFrame() bracket.
		// The first view at (0, 0) starts the image from UNDEFINED; each later one keeps it.
		for (int v = 0; v < 2; ++v) {
			renderer.renderEye(image.image, format, iw, ih, (uint32_t)v * R, 0, R, R, view[v], proj[v],
			                   /*transparentBg=*/false, 0.0f, nullptr);
		}
		for (int v = 0; v < 2; ++v) {
			renderer.renderEye(image.image, format, iw, ih, (uint32_t)v * R, R, R, R, view[v], proj[v],
			                   /*transparentBg=*/true, 0.0f, nullptr);
		}

		// The image is in COLOR_ATTACHMENT_OPTIMAL now (renderEye's last barrier).
		VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		ai.commandPool = pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 1;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkFence fence = VK_NULL_HANDLE;
		VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		ok = vkAllocateCommandBuffers(dev, &ai, &cmd) == VK_SUCCESS &&
		     vkCreateFence(dev, &fci, nullptr, &fence) == VK_SUCCESS;
		if (ok) {
			VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
			bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			vkBeginCommandBuffer(cmd, &bi);
			VkImageMemoryBarrier toSrc = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
			toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			toSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toSrc.image = image.image;
			toSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toSrc);
			VkBufferImageCopy region = {};
			region.bufferRowLength = 2 * R;
			region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			region.imageExtent = {2 * R, 2 * R, 1};
			vkCmdCopyImageToBuffer(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1,
			                       &region);
			VkBufferMemoryBarrier toHost = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
			toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
			toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toHost.buffer = readback.buffer;
			toHost.size = VK_WHOLE_SIZE;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
			                     &toHost, 0, nullptr);
			vkEndCommandBuffer(cmd);
			VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
			si.commandBufferCount = 1;
			si.pCommandBuffers = &cmd;
			ok = vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS &&
			     vkWaitForFences(dev, 1, &fence, VK_TRUE, 5ull * 1000 * 1000 * 1000) == VK_SUCCESS;
		}
		if (fence != VK_NULL_HANDLE) vkDestroyFence(dev, fence, nullptr);
	}

	// The viewer as it was.
	renderer.setOverlayEnabled(true);
	renderer.setCaptureFullScale(false);
	renderer.setModelHidden(wasHidden);
	if (saved.sceneSet) {
		renderer.setSceneTransform(saved.scene);
	} else {
		renderer.clearSceneTransform();
	}
	if (saved.animated) renderer.poseAnimation(saved.clip, saved.time);

	if (ok) {
		// Only a copy out here; the crop and resample are ComposeThumbnailPair's, elsewhere.
		void *mapped = nullptr;
		ok = vkMapMemory(dev, readback.memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS && mapped != nullptr;
		if (ok) {
			VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
			range.memory = readback.memory;
			range.size = VK_WHOLE_SIZE;
			vkInvalidateMappedMemoryRanges(dev, 1, &range);  // a no-op for coherent memory
			const uint8_t *px = static_cast<const uint8_t *>(mapped);
			cap.viewPx = R;
			cap.rgba.assign(px, px + bytes);
			vkUnmapMemory(dev, readback.memory);
		}
	}
	if (pool != VK_NULL_HANDLE) vkDestroyCommandPool(dev, pool, nullptr);
	modelDestroyBuffer(dev, readback);
	modelDestroyImage(dev, image);
	return ok;
}

bool
ThumbnailsEnabledByEnv()
{
	const char *det = std::getenv("DXR_MODELVIEWER_DETERMINISTIC");
	if (det != nullptr && det[0] != '\0' && det[0] != '0') return false;
	const char *v = std::getenv("DXR_MODELVIEWER_THUMBS");
	return !(v != nullptr && (v[0] == '0' || v[0] == 'o' || v[0] == 'O'));  // "0", "off"
}

// ── ThumbnailOnOpen ──────────────────────────────────────────────────────────

void
ThumbnailOnOpen::Init(const std::string &dir, bool enabled)
{
	dir_ = dir;
	writer_.reset();
	pending_ = false;
	if (enabled && !dir.empty()) writer_ = std::make_unique<ThumbnailWriter>(dir);
	LOG_INFO("thumbnail: on open %s%s%s", writer_ ? "on, in " : "off", writer_ ? dir.c_str() : "",
	         !enabled ? " (DXR_MODELVIEWER_THUMBS=0 or a deterministic run)" : "");
}

void
ThumbnailOnOpen::Opened(const std::string &path, const std::string &key)
{
	pending_ = false;
	if (!writer_) return;
	int64_t size = -1, mtime = 0;
	if (!ThumbnailFileStat(path, size, mtime)) return;
	const std::string k = key.empty() ? ThumbnailKeyForFile(path) : key;
	if (k.empty() || writer_->Failed(k)) return;
	std::error_code ec;
	if (std::filesystem::exists(std::filesystem::path(ThumbnailCacheFile(dir_, k)), ec)) return;  // made before
	path_ = path;
	key_ = k;
	size_ = size;
	mtime_ = mtime;
	frames_ = 0;
	openedAt_ = std::chrono::steady_clock::now();
	pending_ = true;
}

void
ThumbnailOnOpen::Cancel()
{
	pending_ = false;
}

void
ThumbnailOnOpen::Tick(ModelRenderer &renderer)
{
	if (!pending_ || !writer_) return;
	if (++frames_ < kSettleFrames) return;
	const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - openedAt_).count();
	if (s < kSettleSeconds) return;
	pending_ = false;  // one try per open, whatever happens below
	int64_t size = -1, mtime = 0;
	if (!ThumbnailFileStat(path_, size, mtime) || size != size_ || mtime != mtime_) {
		LOG_INFO("thumbnail: %s changed since it opened; skipped", path_.c_str());
		return;
	}
	if (!renderer.hasModel()) return;
	const auto t0 = std::chrono::steady_clock::now();
	auto cap = std::make_shared<ThumbnailCapture>();
	if (!RenderThumbnailPair(renderer, shot_, *cap)) {
		LOG_INFO("thumbnail: nothing captured for %s (left as the plain icon)", path_.c_str());
		return;
	}
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	LOG_INFO("thumbnail: captured %s in %.0f ms; writing %s", path_.c_str(), ms, ThumbnailCacheFile(dir_, key_).c_str());
	const ThumbnailShot shot = shot_;
	writer_->WriteLater(key_, [cap, shot](std::vector<uint8_t> &rgba, uint32_t &w, uint32_t &h) {
		return ComposeThumbnailPair(*cap, shot, rgba, w, h);
	});
}

bool
ThumbnailOnOpen::TakeWritten()
{
	return writer_ && writer_->TakeWritten();
}

} // namespace mvbrowser
