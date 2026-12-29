// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <memory>

#include <libretro.h>

#include "core/frontend/shared_frames.h"

/// Shows the renderer's shared frames on the frontend's Vulkan device.
namespace Libretro {

/// Call from retro_load_game. Returns false when the frontend has no suitable Vulkan driver.
bool StartVideo(retro_environment_t environment,
                std::shared_ptr<Core::Frontend::SharedFrames> frames);

/// Call when the frontend unloads the game.
void StopVideo();

/// Shows the next frame, or repeats the last one when none arrives in time. Throws when the frames
/// cannot be used on the frontend's device.
void ShowFrame(retro_video_refresh_t video_refresh, std::chrono::milliseconds timeout);

} // namespace Libretro
