// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <span>

#include "audio_core/sink/sink.h"
#include "common/common_types.h"

namespace Libretro {

/// Factory for AudioCore::Sink::SetFrontendSinkFactory.
std::unique_ptr<AudioCore::Sink::Sink> CreateSink();

/// Mixes the next samples of every playing stream into `output` (interleaved stereo, 48 kHz).
void MixAudio(std::span<s16> output);

} // namespace Libretro
