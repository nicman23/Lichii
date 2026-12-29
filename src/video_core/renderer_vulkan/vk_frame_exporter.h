// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <vector>

#include "common/common_types.h"
#include "core/frontend/shared_frames.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;
struct Frame;

using SharedImageHandle = vk::Handle<VkImage, VkDevice, vk::DeviceDispatch>;

constexpr VkFormat SharedImageFormat = VK_FORMAT_B8G8R8A8_UNORM;

/// Creates a shared image, without memory. Both devices must describe it the same way.
[[nodiscard]] SharedImageHandle CreateSharedImage(VkDevice device, const vk::DeviceDispatch& dld,
                                                  u32 width, u32 height);

/// Hands finished frames to a frontend's own Vulkan device instead of a swapchain.
class FrameExporter {
public:
    /// Fills `frames`. Throws when the device cannot share memory.
    explicit FrameExporter(const Device& device, Scheduler& scheduler,
                           std::shared_ptr<Core::Frontend::SharedFrames> frames, u32 width,
                           u32 height);

    /// Copies the frame, waits for the GPU and publishes the copy. Returns false, having submitted
    /// nothing, when the frontend holds every image.
    bool Export(const Frame& frame, const VkImageBlit& blit);

private:
    const Device& device;
    Scheduler& scheduler;
    std::shared_ptr<Core::Frontend::SharedFrames> frames;
    std::vector<vk::DeviceMemory> memories;
    std::vector<SharedImageHandle> images;
};

} // namespace Vulkan
