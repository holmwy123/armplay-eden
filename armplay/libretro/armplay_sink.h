// SPDX-FileCopyrightText: Copyright 2026 ArmPlay
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Sound through the libretro frontend (ArmPlay) instead of straight to the device: so the frontend's volume, mute, pause and its
// party stream (Cast) carry the game's sound. Each retro_run pulls one frame's worth (48000 / 60 samples) from every output stream,
// the same way a device's audio callback would: that pull is what paces Eden's audio, so nothing piles up or bursts.

#pragma once

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "audio_core/sink/sink.h"
#include "audio_core/sink/sink_stream.h"

namespace AudioCore::Sink {

// Set by the core; sink_details.cpp (ArmPlay's patch) makes this sink when the setting is "null" and this is set
extern std::unique_ptr<Sink> (*g_armplay_sink)(std::string_view);

class ArmPlaySinkStream final : public SinkStream {
public:
    ArmPlaySinkStream(Host& host, StreamType type_, u32 system_channels_) : SinkStream{host, type_} {
        system_channels = system_channels_;
        device_channels = 2;
    }
    void Start(bool) override { paused = false; }
    void Stop() override {
        if (!paused) SignalPause();
        paused = true;
    }
    bool IsOutput() const { return type != StreamType::In; }
    bool IsPaused() const { return paused; }
};

class ArmPlaySink final : public Sink {
public:
    explicit ArmPlaySink(std::string_view) {}
    ~ArmPlaySink() override { if (Instance() == this) Instance() = nullptr; }

    static ArmPlaySink*& Instance() {
        static ArmPlaySink* s = nullptr;
        return s;
    }

    SinkStream* AcquireSinkStream(Host& host, u32 system_channels_, const std::string&, StreamType type) override {
        std::scoped_lock lock{mutex};
        streams.push_back(std::make_unique<ArmPlaySinkStream>(host, type, system_channels_));
        auto* s = streams.back().get();
        s->SetDeviceVolume(volume);
        return s;
    }
    void CloseStream(SinkStream* stream) override {
        std::scoped_lock lock{mutex};
        std::erase_if(streams, [stream](const auto& s) { return s.get() == stream; });
    }
    void CloseStreams() override {
        std::scoped_lock lock{mutex};
        streams.clear();
    }
    f32 GetDeviceVolume() const override { return volume; }
    void SetDeviceVolume(f32 v) override {
        std::scoped_lock lock{mutex};
        volume = v;
        for (auto& s : streams) s->SetDeviceVolume(v);
    }
    void SetSystemVolume(f32) override {}

    /// one frame of sound: every playing output stream mixed into out (stereo, frames * 2 samples)
    void Pull(std::vector<s16>& out, size_t frames) {
        out.assign(frames * 2, 0);
        std::scoped_lock lock{mutex};
        std::vector<s16> one(frames * 2);
        for (auto& s : streams) {
            if (!s->IsOutput() || s->IsPaused()) continue;
            std::fill(one.begin(), one.end(), s16{0});
            s->ProcessAudioOutAndRender(one, frames);
            for (size_t i = 0; i < out.size(); ++i)
                out[i] = static_cast<s16>(std::clamp(int(out[i]) + int(one[i]), -32768, 32767));
        }
    }

private:
    std::mutex mutex;
    std::vector<std::unique_ptr<ArmPlaySinkStream>> streams;
    f32 volume{1.0f};
};

} // namespace AudioCore::Sink
