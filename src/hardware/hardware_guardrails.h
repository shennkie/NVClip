#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#include "types.h"

namespace nvclip {

class HardwareGuardrails {
public:
    HardwareGuardrails();
    ~HardwareGuardrails();

    HardwareGuardrails(const HardwareGuardrails&) = delete;
    HardwareGuardrails& operator=(const HardwareGuardrails&) = delete;
    HardwareGuardrails(HardwareGuardrails&&) = delete;
    HardwareGuardrails& operator=(HardwareGuardrails&&) = delete;

    HardwareProfile ProbeHardware();

    static uint64_t ComputeSafeReplayRamMB(uint64_t total_ram_mb, uint64_t available_ram_mb);
    static double ComputeBitrateMBPerMin(int bitrate_mbps);
    static double ComputeFrameBudgetMs(int fps);
    static int RecommendedBitrateMbps(
        ResolutionPreset resolution,
        int fps,
        int replay_minutes = 5,
        uint64_t safe_ram_mb = 0);
    static AppConfig ComputeAutoFitConfig(const AppConfig& current, const HardwareProfile& hw);

    GuardrailStatus EvaluateConfig(
        const AppConfig& config,
        const HardwareProfile& hw,
        bool elevated_game,
        bool monitor_fallback,
        bool audio_fallback) const;

    void StartMonitor(
        std::function<RuntimeTelemetry()> telemetry_cb,
        std::function<void(const HardwareProfile&, const BottleneckAlert&)> on_tick_cb);
    void StopMonitor();

    // Also callable directly from unit tests with an explicit dt_seconds!
    BottleneckAlert TickHealthCheck(
        const RuntimeTelemetry& telemetry,
        const HardwareProfile& hw,
        double dt_seconds,
        double target_frame_budget_ms = 16.6667);

    HardwareProfile GetLatestProfile() const;
    BottleneckAlert GetLatestAlert() const;
    HealthLevel GetOverallHealth() const;

private:
    void MonitorLoop(
        std::function<RuntimeTelemetry()> telemetry_cb,
        std::function<void(const HardwareProfile&, const BottleneckAlert&)> on_tick_cb);

    static void RefreshLiveMetrics(HardwareProfile& profile);

    mutable std::mutex state_mutex_;
    HardwareProfile latest_profile_{};
    BottleneckAlert latest_alert_{};

    double overload_seconds_ = 0.0;
    bool step_down_emitted_for_event_ = false;
    bool has_prev_telemetry_ = false;
    uint64_t prev_late_capture_frames_ = 0;
    uint64_t prev_total_frames_captured_ = 0;

    std::mutex monitor_mutex_;
    std::condition_variable monitor_cv_;
    std::atomic<bool> stop_requested_{false};
    std::thread monitor_thread_;
};

} // namespace nvclip
