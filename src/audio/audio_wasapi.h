#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "types.h"

namespace nvclip {

struct AudioDeviceInfo {
    std::string id;
    std::string name;
    bool is_default = false;
};

class AudioWasapiPipeline {
public:
    using PacketCallback = std::function<void(EncodedPacket&&)>;
    using StreamInfoCallback = std::function<void(const AudioStreamInfo&)>;

    AudioWasapiPipeline();
    ~AudioWasapiPipeline();

    AudioWasapiPipeline(const AudioWasapiPipeline&) = delete;
    AudioWasapiPipeline& operator=(const AudioWasapiPipeline&) = delete;

    bool Initialize(
        const AppConfig& config,
        PacketCallback on_packet,
        StreamInfoCallback on_stream_info);

    bool Start();
    void Stop();
    void Shutdown();

    void SetTargetGamePid(uint32_t pid);
    void UpdateConfig(const AppConfig& config);

    AudioCaptureMode GetCaptureMode() const;
    std::string GetFallbackNotice() const;
    AudioStreamInfo GetStreamInfo() const;
    double GetMaxClockDriftMs() const;

    static std::vector<AudioDeviceInfo> EnumerateOutputDevices();
    static std::vector<AudioDeviceInfo> EnumerateInputDevices();

    // Pure helper tested by unit tests: sums enabled stereo float sources and applies soft tanh limiter.
    static void MixSourcesSoftLimit(
        const float* game_interleaved,
        const float* voice_interleaved,
        const float* mic_interleaved,
        bool game_enabled,
        bool voice_enabled,
        bool mic_enabled,
        size_t frame_count,
        uint32_t channels,
        float* out_interleaved);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nvclip
