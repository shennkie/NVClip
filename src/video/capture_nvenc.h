#pragma once

#include <functional>
#include <memory>
#include <string>

#include "types.h"

namespace nvclip {

class CaptureNvencPipeline {
public:
    using PacketCallback = std::function<void(EncodedPacket&&)>;
    using StreamInfoCallback = std::function<void(const VideoStreamInfo&)>;
    using ForegroundCallback = std::function<void(const ForegroundGameInfo&)>;

    CaptureNvencPipeline();
    ~CaptureNvencPipeline();

    CaptureNvencPipeline(const CaptureNvencPipeline&) = delete;
    CaptureNvencPipeline& operator=(const CaptureNvencPipeline&) = delete;

    bool Initialize(
        const AppConfig& config,
        PacketCallback on_packet,
        StreamInfoCallback on_stream_info,
        ForegroundCallback on_foreground_changed);

    bool Start();
    void Stop();
    void Shutdown();

    void UpdateConfig(const AppConfig& config);
    bool StepDownPreset();
    void RequestForceIdr();

    ForegroundGameInfo GetForegroundGame() const;
    VideoStreamInfo GetStreamInfo() const;
    RuntimeTelemetry GetVideoTelemetry() const;
    bool IsRunning() const;
    std::string GetLastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nvclip
