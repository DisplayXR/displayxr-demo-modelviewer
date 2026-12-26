// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Vulkan buffer/image creation helpers for glTF model renderer
 */

#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>

// Find a memory type index matching the required properties.
uint32_t modelFindMemoryType(VkPhysicalDevice physDevice,
                          uint32_t typeFilter,
                          VkMemoryPropertyFlags properties);

struct ModelBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

// Create a GPU buffer with the specified usage and memory properties.
ModelBuffer modelCreateBuffer(VkDevice device,
                        VkPhysicalDevice physDevice,
                        VkDeviceSize size,
                        VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags memProps);

// Destroy a buffer and free its memory.
// A buffer the CPU rewrites per frame and the GPU reads several times per frame (moving
// vertices, joints): GPU memory the CPU can write when there is any, else system memory.
// Write-combined: write it in order, never read it back.
ModelBuffer modelCreateDynamicBuffer(VkDevice device, VkPhysicalDevice physDevice,
                                     VkDeviceSize size, VkBufferUsageFlags usage);

void modelDestroyBuffer(VkDevice device, ModelBuffer& buf);

struct ModelImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
};

// Create a 2D image with a view.
ModelImage modelCreateImage2D(VkDevice device,
                        VkPhysicalDevice physDevice,
                        uint32_t width,
                        uint32_t height,
                        VkFormat format,
                        VkImageUsageFlags usage);

// Destroy an image, its view, and free memory.
void modelDestroyImage(VkDevice device, ModelImage& img);

// Upload `size` bytes of CPU data to `dst` at `dstOffset` via a staging buffer
// (submits and waits). A large buffer goes up in pieces, one per call. `staging`:
// a host-visible, host-coherent TRANSFER_SRC buffer of at least `size` bytes to
// copy through (kept); null or too small = one made and freed for this call.
bool modelUploadBufferRange(VkDevice device,
                    VkPhysicalDevice physDevice,
                    VkQueue queue,
                    VkCommandPool cmdPool,
                    ModelBuffer& dst,
                    VkDeviceSize dstOffset,
                    const void* data,
                    VkDeviceSize size,
                    const ModelBuffer* staging = nullptr);

// Upload CPU data to a device-local buffer via a staging buffer.
bool modelUploadBuffer(VkDevice device,
                    VkPhysicalDevice physDevice,
                    VkQueue queue,
                    VkCommandPool cmdPool,
                    ModelBuffer& dst,
                    const void* data,
                    VkDeviceSize size);
