// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <mutex>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "common/nx2_activity.h"
#include "video_core/renderer_vulkan/vk_frame_exporter.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vma.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {
namespace {

using Core::Frontend::SharedImage;

/// Three being shown by the frontend's frames in flight, its next one, the newest, the one being
/// copied, and two to spare.
constexpr u32 ImageCount = 8;

void CloseAndDelete(SharedImage* image) {
#ifndef _WIN32
    close(image->memory_fd);
#endif
    delete image;
}

} // Anonymous namespace

SharedImageHandle CreateSharedImage(VkDevice device, const vk::DeviceDispatch& dld, u32 width,
                                    u32 height) {
    static constexpr VkExternalMemoryImageCreateInfo external{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
    };
    const VkImageCreateInfo image_ci{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &external,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = SharedImageFormat,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage image;
    vk::Check(dld.vkCreateImage(device, &image_ci, nullptr, &image));
    return SharedImageHandle(image, device, dld);
}

FrameExporter::FrameExporter(const Device& device_, Scheduler& scheduler_,
                             std::shared_ptr<Core::Frontend::SharedFrames> frames_, u32 width,
                             u32 height)
    : device{device_}, scheduler{scheduler_}, frames{std::move(frames_)} {
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    if (dld.vkGetMemoryFdKHR == nullptr) {
        throw vk::Exception(VK_ERROR_EXTENSION_NOT_PRESENT);
    }

    VkPhysicalDeviceIDProperties ids{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                           .pNext = &ids};
    device.GetPhysical().GetProperties2(properties);
    std::ranges::copy(ids.deviceUUID, frames->device_uuid.begin());
    std::ranges::copy(ids.driverUUID, frames->driver_uuid.begin());
    frames->width = width;
    frames->height = height;

    static constexpr VmaAllocationCreateInfo device_local{
        .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
    };
    std::vector<std::shared_ptr<SharedImage>> pictures;
    for (u32 index = 0; index < ImageCount; ++index) {
        const VkImage image = *images.emplace_back(CreateSharedImage(logical, dld, width, height));
        const auto requirements = device.GetLogical().GetImageMemoryRequirements(image);
        frames->memory_size = requirements.size;
        vk::Check(vmaFindMemoryTypeIndex(device.GetAllocator(), requirements.memoryTypeBits,
                                         &device_local, &frames->memory_type));

        const VkMemoryDedicatedAllocateInfo dedicated{
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .image = image,
        };
        const VkExportMemoryAllocateInfo exported{
            .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
            .pNext = &dedicated,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
        };
        memories.push_back(device.GetLogical().AllocateMemory({
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &exported,
            .allocationSize = requirements.size,
            .memoryTypeIndex = frames->memory_type,
        }));
        vk::Check(dld.vkBindImageMemory(logical, image, *memories.back(), 0));
        pictures.emplace_back(new SharedImage{index, memories.back().GetMemoryFdKHR()},
                              CloseAndDelete);
    }
    frames->pictures = std::move(pictures);
}

bool FrameExporter::Export(const Frame& frame, const VkImageBlit& blit) {
    auto picture = frames->Acquire();
    if (!picture) {
        return false;
    }
    const VkImage image = *images[picture->index];
    VkImageMemoryBarrier barrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };

    const vk::CommandBuffer cmdbuf{frame.cmdbuf};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    });
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           barrier);
    // Waiting for render_ready made the frame visible to transfers, and it stays in GENERAL.
    cmdbuf.BlitImage(*frame.image, VK_IMAGE_LAYOUT_GENERAL, image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, blit, VK_FILTER_LINEAR);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = device.GetGraphicsFamily();
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                           barrier);
    cmdbuf.End();

    static constexpr VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = frame.render_ready.address(),
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = cmdbuf.address(),
    };
    VkResult result;
    {
        std::scoped_lock lock{scheduler.submit_mutex};
        result = device.GetGraphicsQueue().Submit(submit_info, *frame.present_done);
    }
    // The frontend's queue has no semaphore from this one: publish only what is finished.
    if (result == VK_SUCCESS) {
        result = frame.present_done.Wait();
    }
    if (result == VK_ERROR_DEVICE_LOST) {
        device.ReportLoss();
    }
    vk::Check(result);

    frames->Publish(std::move(picture));
    Common::Nx2Activity::NoteHostPresent();
    return true;
}

} // namespace Vulkan
