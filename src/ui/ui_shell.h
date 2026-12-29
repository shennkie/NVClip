#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "audio/audio_wasapi.h"
#include "types.h"

namespace nvclip {

struct UiCallbacks {
    std::function<void(bool enable)> on_toggle_instant_replay;
    std::function<void()> on_save_instant_replay;
    std::function<void()> on_toggle_manual_record;
    std::function<void(const AppConfig&)> on_config_changed;
    std::function<void()> on_auto_fit;
    std::function<void(const std::string& clip_id)> on_delete_clip;
    std::function<void()> on_refresh_clips;
};

struct UiSnapshot {
    HardwareProfile hardware;
    GuardrailStatus guardrails;
    BottleneckAlert alert;
    RuntimeTelemetry telemetry;
    ForegroundGameInfo foreground_game;
    RecordingState recording_state = RecordingState::Idle;
    AudioCaptureMode audio_mode = AudioCaptureMode::ProcessLoopback;
    std::string audio_fallback_notice;
    std::string status_notice;
    double buffered_duration_seconds = 0.0;
    uint64_t buffered_bytes = 0;
    uint64_t free_disk_bytes = 0;
    AppConfig config;
    std::vector<ClipMeta> clips;
    std::vector<AudioDeviceInfo> output_devices;
    std::vector<AudioDeviceInfo> input_devices;
};

class UiShell {
public:
    UiShell();
    ~UiShell();

    UiShell(const UiShell&) = delete;
    UiShell& operator=(const UiShell&) = delete;

    bool Initialize(HINSTANCE hInstance, const AppConfig& initial_config, UiCallbacks callbacks);
    void RunMessageLoop();
    void Shutdown();

    void UpdateSnapshot(const UiSnapshot& snapshot);
    void NotifyClipSaved(const SaveResult& result);
    HWND GetMainHwnd() const;

    static AppConfig LoadConfig();
    static bool SaveConfig(const AppConfig& config);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nvclip
