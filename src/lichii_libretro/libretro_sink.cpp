// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <limits>
#include <mutex>
#include <vector>

#include "audio_core/sink/null_sink.h"
#include "lichii_libretro/libretro_sink.h"

namespace Libretro {
namespace {

using AudioCore::Sink::SinkStream;
using AudioCore::Sink::StreamType;

class Stream;

// Streams of every sink: the frontend pulls one mix, on its own thread.
std::mutex streams_mutex;
std::vector<Stream*> streams;

class Stream final : public SinkStream {
public:
    explicit Stream(Core::System& system_, StreamType type_) : SinkStream{system_, type_} {
        std::scoped_lock lock{streams_mutex};
        streams.push_back(this);
    }

    ~Stream() override {
        std::scoped_lock lock{streams_mutex};
        std::erase(streams, this);
    }

    bool IsReady() const override {
        return true;
    }

    void Start(bool = false) override {
        paused = false;
    }

    void Stop() override {
        SignalPause();
    }

    bool IsPlaying() const {
        return type != StreamType::In && !paused;
    }
};

} // Anonymous namespace

std::unique_ptr<AudioCore::Sink::Sink> CreateSink() {
    return std::make_unique<AudioCore::Sink::BasicSink<Stream>>("");
}

void MixAudio(std::span<s16> output) {
    static std::vector<s16> samples;
    samples.resize(output.size());
    std::ranges::fill(output, s16{});

    std::scoped_lock lock{streams_mutex};
    for (Stream* const stream : streams) {
        if (!stream->IsPlaying()) {
            continue;
        }
        stream->ProcessAudioOutAndRender(samples, samples.size() / 2);
        for (std::size_t i = 0; i < output.size(); ++i) {
            output[i] = static_cast<s16>(std::clamp<s32>(s32{output[i]} + samples[i],
                                                         std::numeric_limits<s16>::min(),
                                                         std::numeric_limits<s16>::max()));
        }
    }
}

} // namespace Libretro
