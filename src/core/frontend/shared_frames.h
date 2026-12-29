// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Core::Frontend {

struct SharedImage {
    u32 index;
    int memory_fd; ///< Opaque Vulkan memory. An import takes the descriptor it is given: dup it.
};

/// Finished frames in GPU memory (B8G8R8A8_UNORM, optimal tiling, dedicated allocations) that a
/// frontend imports into its own Vulkan device. A published image is released to
/// VK_QUEUE_FAMILY_EXTERNAL, from TRANSFER_DST_OPTIMAL to SHADER_READ_ONLY_OPTIMAL.
class SharedFrames {
public:
    /// Returns null when every image is in use: held by anyone besides `pictures`.
    std::shared_ptr<SharedImage> Acquire() {
        std::scoped_lock lock{mutex};
        const auto free = std::ranges::find_if(
            pictures, [](const auto& picture) { return picture.use_count() == 1; });
        return free != pictures.end() ? *free : nullptr;
    }

    void Publish(std::shared_ptr<SharedImage> picture) {
        {
            std::scoped_lock lock{mutex};
            latest = std::move(picture);
        }
        available.notify_one();
    }

    /// Returns null when no new image arrives in time.
    std::shared_ptr<SharedImage> Take(std::chrono::milliseconds timeout) {
        std::unique_lock lock{mutex};
        available.wait_for(lock, timeout, [this] { return latest != nullptr; });
        return std::exchange(latest, nullptr);
    }

    // The renderer sets these before the first Acquire, and doesn't change them after it.
    std::vector<std::shared_ptr<SharedImage>> pictures;
    std::array<u8, 16> device_uuid{};
    std::array<u8, 16> driver_uuid{};
    u32 width{};
    u32 height{};
    u64 memory_size{};
    u32 memory_type{};

private:
    std::shared_ptr<SharedImage> latest;
    std::mutex mutex;
    std::condition_variable available;
};

} // namespace Core::Frontend
