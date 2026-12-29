// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#include <vector>

#include <unistd.h>

#include "common/logging.h"
#include "lichii_libretro/libretro_video.h"
#include "video_core/renderer_vulkan/vk_frame_exporter.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

#include <libretro_vulkan.h>

namespace Libretro {
namespace {

using Core::Frontend::SharedFrames;
using Core::Frontend::SharedImage;
namespace vk = Vulkan::vk;

/// Lichii's wrapper around a handle the frontend owns: leaves it alone in the end.
template <typename T>
struct Borrowed : T {
    using T::T;
    ~Borrowed() {
        this->release();
    }
};

/// The shared images on the frontend's device.
class ImportedFrames {
public:
    ImportedFrames(const retro_hw_render_interface_vulkan& frontend_,
                   std::shared_ptr<SharedFrames> frames_)
        : frames{std::move(frames_)}, frontend{frontend_}, device{frontend.device, dld} {
        dld.vkGetDeviceProcAddr = frontend.get_device_proc_addr;
        vk::Load(frontend.device, dld);
        // Only there when the frontend's device was made by CreateDevice below.
        if (dld.vkGetMemoryFdKHR == nullptr) {
            throw vk::Exception(VK_ERROR_EXTENSION_NOT_PRESENT);
        }
        images.resize(frames->pictures.size());
        pool = device.CreateCommandPool({
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = frontend.queue_index,
        });
        acquires = pool.Allocate(images.size());
        for (std::size_t i = 0; i < images.size(); ++i) {
            Import(images[i], frames->pictures[i]->memory_fd, acquires[i]);
        }
    }

    ~ImportedFrames() {
        frontend.lock_queue(frontend.handle);
        device.WaitIdle();
        frontend.unlock_queue(frontend.handle);
    }

    void Show(u32 index) const {
        frontend.set_image(frontend.handle, &images[index].shown, 0, nullptr,
                           VK_QUEUE_FAMILY_IGNORED);
        // Takes the image over from the renderer's device
        frontend.set_command_buffers(frontend.handle, 1, acquires.data() + index);
    }

    const std::shared_ptr<SharedFrames> frames;

private:
    struct Image {
        vk::DeviceMemory memory;
        Vulkan::SharedImageHandle image;
        vk::ImageView view;
        retro_vulkan_image shown{};
    };

    void Import(Image& image, int memory_fd, VkCommandBuffer acquire) {
        image.image =
            Vulkan::CreateSharedImage(frontend.device, dld, frames->width, frames->height);
        const VkMemoryDedicatedAllocateInfo dedicated{
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .image = *image.image,
        };
        const VkImportMemoryFdInfoKHR import_info{
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
            .pNext = &dedicated,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
            .fd = dup(memory_fd),
        };
        image.memory = device.TryAllocateMemory({
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &import_info,
            .allocationSize = frames->memory_size,
            .memoryTypeIndex = frames->memory_type,
        });
        if (!image.memory) {
            close(import_info.fd); // Only a successful import takes it
            throw vk::Exception(VK_ERROR_INVALID_EXTERNAL_HANDLE);
        }
        vk::Check(dld.vkBindImageMemory(frontend.device, *image.image, *image.memory, 0));

        image.shown.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        image.shown.create_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = *image.image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = Vulkan::SharedImageFormat,
            .components = {.a = VK_COMPONENT_SWIZZLE_ONE},
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        image.view = device.CreateImageView(image.shown.create_info);
        image.shown.image_view = *image.view;

        const vk::CommandBuffer cmdbuf{acquire, dld};
        cmdbuf.Begin({.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
        // The other half of the release in FrameExporter::Export
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
            .dstQueueFamilyIndex = frontend.queue_index,
            .image = *image.image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        // Not cmdbuf.PipelineBarrier: it may use synchronization2, which this device hasn't enabled
        dld.vkCmdPipelineBarrier(acquire, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &barrier);
        cmdbuf.End();
    }

    const retro_hw_render_interface_vulkan frontend;
    vk::DeviceDispatch dld;
    Borrowed<vk::Device> device;
    std::vector<Image> images;
    vk::CommandPool pool;
    vk::CommandBuffers acquires;
};

retro_environment_t environment;
/// The loaded game's. A restarted game brings new ones while the old are still on screen.
std::shared_ptr<SharedFrames> frames;
const retro_hw_render_interface_vulkan* frontend;
std::unique_ptr<ImportedFrames> imported;
std::shared_ptr<SharedImage> current;
/// What the frontend's GPU may still read, by its sync index. The frontend has waited for the
/// earlier use of an index when it hands it out again.
std::array<std::shared_ptr<SharedImage>, 32> in_flight;

void ReleaseImages() {
    imported.reset();
    current.reset();
    in_flight.fill(nullptr);
}

void ContextReset() {
    ReleaseImages();
    frontend = nullptr;
    const retro_hw_render_interface* found = nullptr;
    if (environment(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &found) && found != nullptr &&
        found->interface_type == RETRO_HW_RENDER_INTERFACE_VULKAN) {
        frontend = reinterpret_cast<const retro_hw_render_interface_vulkan*>(found);
    }
}

void ContextDestroy() {
    ReleaseImages();
    frontend = nullptr;
}

const VkApplicationInfo* GetApplicationInfo() {
    static constexpr VkApplicationInfo info{
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Lichii",
        .apiVersion = VK_API_VERSION_1_1,
    };
    return &info;
}

/// Makes the frontend's device on the renderer's GPU, able to import its memory.
bool CreateDevice(retro_vulkan_context* context, VkInstance instance, VkPhysicalDevice gpu,
                  VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_proc,
                  retro_vulkan_create_device_wrapper_t create_device, void* opaque) try {
    vk::DeviceDispatch dld;
    dld.vkGetInstanceProcAddr = get_proc;
    if (!frames || !vk::Load(instance, dld)) {
        return false;
    }
    const auto gpus = gpu != VK_NULL_HANDLE
                          ? std::vector{gpu}
                          : Borrowed<vk::Instance>{instance, dld}.EnumeratePhysicalDevices();
    const auto found = std::ranges::find_if(gpus, [&dld](VkPhysicalDevice candidate) {
        VkPhysicalDeviceIDProperties ids{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &ids};
        vk::PhysicalDevice{candidate, dld}.GetProperties2(properties);
        return std::ranges::equal(ids.deviceUUID, frames->device_uuid) &&
               std::ranges::equal(ids.driverUUID, frames->driver_uuid);
    });
    if (found == gpus.end()) {
        return false; // If the frontend chose the GPU, it asks again and lets us choose
    }

    const vk::PhysicalDevice physical{*found, dld};
    const auto [graphics, present] = Vulkan::SelectQueueFamilies(
        physical.GetQueueFamilyProperties(), surface != VK_NULL_HANDLE,
        [&](u32 index) { return physical.GetSurfaceSupportKHR(index, surface); });
    if (!graphics || graphics != present) {
        return false;
    }
    const u32 family = *graphics;

    static constexpr float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_ci{
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    static constexpr const char* extension = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
    const VkDeviceCreateInfo device_ci{
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_ci,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = &extension,
    };
    const VkDevice device = create_device(physical, opaque, &device_ci);
    if (device == VK_NULL_HANDLE) {
        return false;
    }
    vk::Load(device, dld);
    VkQueue queue{};
    dld.vkGetDeviceQueue(device, family, 0, &queue);
    *context = {
        .gpu = physical,
        .device = device,
        .queue = queue,
        .queue_family_index = family,
        .presentation_queue = queue,
        .presentation_queue_family_index = family,
    };
    return true;
} catch (const vk::Exception& exception) {
    LOG_ERROR(Frontend, "Cannot make the frontend's Vulkan device: {}", exception.what());
    return false;
}

} // Anonymous namespace

bool StartVideo(retro_environment_t environment_, std::shared_ptr<SharedFrames> frames_) {
    if (frames_->pictures.empty()) {
        return false;
    }
    environment = environment_;
    if (std::exchange(frames, std::move(frames_)) != nullptr) {
        return true; // The game restarted: the frontend already renders with Vulkan
    }

    retro_hw_render_context_negotiation_interface support{
        .interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN,
        .interface_version = 0,
    };
    retro_hw_render_callback callback{
        .context_type = RETRO_HW_CONTEXT_VULKAN,
        .context_reset = ContextReset,
        .version_major = VK_API_VERSION_1_1,
        .context_destroy = ContextDestroy,
    };
    if (!environment(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT,
                     &support) ||
        support.interface_version < 2 || !environment(RETRO_ENVIRONMENT_SET_HW_RENDER, &callback)) {
        frames.reset();
        return false;
    }
    static constexpr retro_hw_render_context_negotiation_interface_vulkan negotiation{
        .interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN,
        .interface_version = 2,
        .get_application_info = GetApplicationInfo,
        // RetroArch ignores create_device2 unless this is there too.
        .create_device = [](auto...) { return false; },
        .create_device2 = CreateDevice,
    };
    environment(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE,
                const_cast<retro_hw_render_context_negotiation_interface_vulkan*>(&negotiation));
    LOG_INFO(Frontend, "Sharing frames with the frontend's Vulkan device");
    return true;
}

void StopVideo() {
    // Normally the frontend destroyed its context first, and this has nothing left to do.
    ReleaseImages();
    frontend = nullptr;
    frames.reset();
}

void ShowFrame(retro_video_refresh_t video_refresh, std::chrono::milliseconds timeout) {
    auto next = frames->Take(timeout);
    const bool show = next != nullptr && frontend != nullptr;
    if (show) {
        if (!imported || imported->frames != frames) {
            ReleaseImages();
            imported = std::make_unique<ImportedFrames>(*frontend, frames);
        }
        imported->Show(next->index);
        current = std::move(next);
    }
    if (frontend != nullptr) {
        in_flight[frontend->get_sync_index(frontend->handle) % in_flight.size()] = current;
    }
    video_refresh(show ? RETRO_HW_FRAME_BUFFER_VALID : nullptr, frames->width, frames->height, 0);
}

} // namespace Libretro
