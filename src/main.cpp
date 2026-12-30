#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <objbase.h>

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include "types.h"
#include "audio/audio_wasapi.h"
#include "buffer/ring_buffer_muxer.h"
#include "hardware/hardware_guardrails.h"
#include "ui/ui_shell.h"
#include "video/capture_nvenc.h"

namespace {

void BringExistingInstanceToFront() {
    HWND existing = FindWindowW(nvclip::kMainWindowClassName, nullptr);
    if (!existing) {
        return;
    }
    if (IsIconic(existing)) {
        ShowWindow(existing, SW_RESTORE);
    } else {
        ShowWindow(existing, SW_SHOW);
    }
    SetForegroundWindow(existing);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*pCmdLine*/, int /*nCmdShow*/) {
    // 1. Single-instance lock
    HANDLE instance_mutex = CreateMutexW(nullptr, FALSE, nvclip::kSingleInstanceMutex);
    if (instance_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        BringExistingInstanceToFront();
        CloseHandle(instance_mutex);
        return 0;
    }

    // 2. Per-monitor DPI awareness v2 (safe fallback on older builds)
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 3. Initialize COM for shell dialogs / WIC / UI thread
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool com_initialized = SUCCEEDED(com_hr);

    // Reset master clock at app startup
    nvclip::MasterClock::Instance().Reset();

    // 4. Load configuration and ensure save folder exists
    nvclip::AppConfig config = nvclip::UiShell::LoadConfig();
    if (config.save_folder.empty()) {
        config.save_folder = nvclip::GetDefaultSaveFolder();
    }
    {
        std::error_code ec;
        std::filesystem::create_directories(nvclip::Utf8ToWide(config.save_folder), ec);
    }

    // 5. Probe hardware capabilities
    nvclip::HardwareGuardrails guardrails;
    nvclip::HardwareProfile initial_hw = guardrails.ProbeHardware();

    // 6. Create core subsystems
    nvclip::RingBufferMuxer muxer;
    nvclip::CaptureNvencPipeline capture;
    nvclip::AudioWasapiPipeline audio;
    nvclip::UiShell ui;

    std::mutex state_mutex;
    nvclip::AppConfig active_config = config;
    nvclip::RecordingState recording_state = initial_hw.hardware_eligible
        ? nvclip::RecordingState::Idle
        : nvclip::RecordingState::Blocked;
    std::string last_status_note;
    std::vector<nvclip::ClipMeta> clips;

    auto push_snapshot = [&]() {
        nvclip::UiSnapshot snap;
        nvclip::AppConfig cfg_copy;
        nvclip::RecordingState rec_copy;
        std::string note_copy;
        std::vector<nvclip::ClipMeta> clips_copy;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            cfg_copy = active_config;
            rec_copy = recording_state;
            note_copy = last_status_note;
            clips_copy = clips;
        }

        const nvclip::HardwareProfile hw = guardrails.GetLatestProfile();
        const nvclip::ForegroundGameInfo fg = capture.GetForegroundGame();
        nvclip::RuntimeTelemetry tel = capture.GetVideoTelemetry();
        tel.av_clock_drift_ms = audio.GetMaxClockDriftMs();
        tel.ring_buffer_bytes = muxer.GetBufferedBytes();
        tel.is_capturing = capture.IsRunning();

        const bool monitor_fallback = (fg.capture_mode == nvclip::CaptureMode::MonitorFallback);
        const bool audio_fallback = (audio.GetCaptureMode() == nvclip::AudioCaptureMode::SystemLoopbackFallback);

        snap.hardware = hw;
        snap.guardrails = guardrails.EvaluateConfig(
            cfg_copy, hw, fg.is_elevated, monitor_fallback, audio_fallback);
        snap.alert = guardrails.GetLatestAlert();
        snap.telemetry = tel;
        snap.foreground_game = fg;
        snap.recording_state = rec_copy;
        snap.audio_mode = audio.GetCaptureMode();
        snap.audio_fallback_notice = audio.GetFallbackNotice();
        snap.status_notice = std::move(note_copy);
        snap.buffered_duration_seconds = muxer.GetBufferedDurationSeconds();
        snap.buffered_bytes = tel.ring_buffer_bytes;
        snap.free_disk_bytes = nvclip::RingBufferMuxer::GetFreeDiskSpaceBytes(cfg_copy.save_folder);
        snap.config = cfg_copy;
        snap.clips = std::move(clips_copy);
        snap.output_devices = nvclip::AudioWasapiPipeline::EnumerateOutputDevices();
        snap.input_devices = nvclip::AudioWasapiPipeline::EnumerateInputDevices();

        ui.UpdateSnapshot(snap);
    };

    auto refresh_clips = [&]() {
        std::string folder;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            folder = active_config.save_folder;
        }
        auto scanned = nvclip::RingBufferMuxer::ScanClipFolder(folder);
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            clips = std::move(scanned);
        }
        push_snapshot();
    };

    // 7. Initialize muxer
    muxer.Initialize(
        config,
        [&](const nvclip::SaveResult& res) {
            if (res.ok) {
                ui.NotifyClipSaved(res);
                refresh_clips();
            } else {
                {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    last_status_note = res.error.empty() ? "Clip save failed." : res.error;
                }
                ui.NotifyClipSaved(res);
                push_snapshot();
            }
        });
    muxer.SetDynamicRamCapBytes(initial_hw.safe_replay_ram_mb * 1024ULL * 1024ULL);

    // 8. Initialize audio pipeline
    audio.Initialize(
        config,
        [&](nvclip::EncodedPacket&& pkt) {
            muxer.PushPacket(std::move(pkt));
        },
        [&](const nvclip::AudioStreamInfo& info) {
            muxer.UpdateAudioStreamInfo(info);
        });

    // 9. Initialize video capture + NVENC pipeline (only start if hardware is eligible)
    capture.Initialize(
        config,
        [&](nvclip::EncodedPacket&& pkt) {
            muxer.PushPacket(std::move(pkt));
        },
        [&](const nvclip::VideoStreamInfo& info) {
            muxer.UpdateVideoStreamInfo(info);
        },
        [&](const nvclip::ForegroundGameInfo& fg) {
            if (fg.connected && fg.process_id != 0) {
                audio.SetTargetGamePid(fg.process_id);
                std::lock_guard<std::mutex> lock(state_mutex);
                if (last_status_note == "Instant Replay is armed and waiting for a game. Desktop will not be recorded.") {
                    last_status_note.clear();
                }
            }
            push_snapshot();
        });

    // 10. Helper routines for starting/stopping capture pipelines
    auto ensure_capture_running = [&]() -> bool {
        if (!initial_hw.hardware_eligible) {
            std::lock_guard<std::mutex> lock(state_mutex);
            recording_state = nvclip::RecordingState::Blocked;
            last_status_note = initial_hw.blocking_reason;
            return false;
        }
        if (!capture.IsRunning()) {
            if (!capture.Start()) {
                std::lock_guard<std::mutex> lock(state_mutex);
                last_status_note = capture.GetLastError();
                return false;
            }
            audio.Start();
        }
        return true;
    };

    auto stop_capture_if_idle = [&]() {
        bool replay_on = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            replay_on = active_config.instant_replay_enabled;
        }
        if (!replay_on && !muxer.IsManualRecording()) {
            capture.Stop();
            audio.Stop();
            std::lock_guard<std::mutex> lock(state_mutex);
            recording_state = initial_hw.hardware_eligible
                ? nvclip::RecordingState::Idle
                : nvclip::RecordingState::Blocked;
        }
    };

    // 11. Wire UI callbacks
    nvclip::UiCallbacks callbacks;
    callbacks.on_toggle_instant_replay = [&](bool enable) {
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            active_config.instant_replay_enabled = enable;
            nvclip::UiShell::SaveConfig(active_config);
        }
        if (enable) {
            if (ensure_capture_running()) {
                capture.RequestForceIdr();
                const nvclip::ForegroundGameInfo fg = capture.GetForegroundGame();
                std::lock_guard<std::mutex> lock(state_mutex);
                recording_state = muxer.IsManualRecording()
                    ? nvclip::RecordingState::ManualRecording
                    : nvclip::RecordingState::ReplayActive;
                if (!fg.connected && !active_config.allow_desktop_capture) {
                    last_status_note = "Instant Replay is armed and waiting for a game. Desktop will not be recorded.";
                } else {
                    last_status_note.clear();
                }
            } else {
                std::lock_guard<std::mutex> lock(state_mutex);
                active_config.instant_replay_enabled = false;
                nvclip::UiShell::SaveConfig(active_config);
            }
        } else {
            muxer.ClearBuffer();
            stop_capture_if_idle();
        }
        push_snapshot();
    };

    callbacks.on_save_instant_replay = [&]() {
        const nvclip::ForegroundGameInfo fg = capture.GetForegroundGame();
        bool allow_desktop = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            allow_desktop = active_config.allow_desktop_capture;
        }
        if (!fg.connected && !allow_desktop && muxer.GetBufferedBytes() == 0) {
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                last_status_note = "No game clip buffered yet. Open a game, or check 'Allow desktop recording' to record your desktop.";
            }
            push_snapshot();
            return;
        }
        const std::string game_name = fg.connected && !fg.exe_name.empty() ? fg.exe_name : "Desktop";
        const nvclip::RuntimeTelemetry tel = capture.GetVideoTelemetry();
        muxer.TriggerInstantReplaySave(game_name, tel.dropped_frames);
        if (capture.IsRunning()) {
            capture.RequestForceIdr();
        }
        push_snapshot();
    };

    callbacks.on_toggle_manual_record = [&]() {
        if (muxer.IsManualRecording()) {
            muxer.StopManualRecording();
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                if (active_config.instant_replay_enabled) {
                    recording_state = nvclip::RecordingState::ReplayActive;
                } else {
                    recording_state = initial_hw.hardware_eligible
                        ? nvclip::RecordingState::Idle
                        : nvclip::RecordingState::Blocked;
                }
            }
            stop_capture_if_idle();
        } else {
            const nvclip::ForegroundGameInfo fg_check = capture.GetForegroundGame();
            bool allow_desktop = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                allow_desktop = active_config.allow_desktop_capture;
            }
            if (!fg_check.connected && !allow_desktop) {
                {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    last_status_note = "No game detected. Open a game first, or check 'Allow desktop recording' to record your desktop.";
                }
                push_snapshot();
                return;
            }
            if (ensure_capture_running()) {
                capture.RequestForceIdr();
                const nvclip::ForegroundGameInfo fg = capture.GetForegroundGame();
                const std::string game_name = fg.connected && !fg.exe_name.empty() ? fg.exe_name : "Desktop";
                if (muxer.StartManualRecording(game_name)) {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    recording_state = nvclip::RecordingState::ManualRecording;
                    last_status_note.clear();
                } else {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    last_status_note = "Could not start manual recording. Check free disk space and save folder.";
                }
            }
        }
        push_snapshot();
    };

    callbacks.on_config_changed = [&](const nvclip::AppConfig& updated) {
        bool was_desktop_allowed = false;
        bool video_changed = false;
        bool audio_changed = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            was_desktop_allowed = active_config.allow_desktop_capture;
            video_changed =
                (active_config.resolution != updated.resolution) ||
                (active_config.fps != updated.fps) ||
                (active_config.bitrate_mbps != updated.bitrate_mbps) ||
                (active_config.nvenc_preset != updated.nvenc_preset) ||
                (active_config.b_frames != updated.b_frames);
            audio_changed =
                (active_config.audio_game_enabled != updated.audio_game_enabled) ||
                (active_config.audio_voice_enabled != updated.audio_voice_enabled) ||
                (active_config.audio_mic_enabled != updated.audio_mic_enabled) ||
                (active_config.voice_device_id != updated.voice_device_id) ||
                (active_config.mic_device_id != updated.mic_device_id);
            active_config = updated;
        }
        if (!updated.save_folder.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(nvclip::Utf8ToWide(updated.save_folder), ec);
        }
        nvclip::UiShell::SaveConfig(updated);
        capture.UpdateConfig(updated);
        audio.UpdateConfig(updated);
        muxer.UpdateConfig(updated);

        if ((video_changed || audio_changed) && !muxer.IsManualRecording()) {
            muxer.ClearBuffer();
        }
        if (video_changed && capture.IsRunning()) {
            capture.RequestForceIdr();
        }

        if (was_desktop_allowed && !updated.allow_desktop_capture) {
            const nvclip::ForegroundGameInfo fg = capture.GetForegroundGame();
            if (!fg.connected || fg.capture_mode == nvclip::CaptureMode::MonitorFallback) {
                if (muxer.IsManualRecording()) {
                    muxer.StopManualRecording();
                    {
                        std::lock_guard<std::mutex> lock(state_mutex);
                        if (active_config.instant_replay_enabled) {
                            recording_state = nvclip::RecordingState::ReplayActive;
                        } else {
                            recording_state = initial_hw.hardware_eligible
                                ? nvclip::RecordingState::Idle
                                : nvclip::RecordingState::Blocked;
                        }
                    }
                    stop_capture_if_idle();
                }
                muxer.ClearBuffer();
            }
        }

        refresh_clips();
    };

    callbacks.on_auto_fit = [&]() {
        nvclip::AppConfig cfg_copy;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            cfg_copy = active_config;
        }
        const nvclip::HardwareProfile hw = guardrails.GetLatestProfile();
        nvclip::AppConfig fitted = guardrails.ComputeAutoFitConfig(cfg_copy, hw);
        const bool video_changed =
            (cfg_copy.resolution != fitted.resolution) ||
            (cfg_copy.fps != fitted.fps) ||
            (cfg_copy.bitrate_mbps != fitted.bitrate_mbps) ||
            (cfg_copy.nvenc_preset != fitted.nvenc_preset) ||
            (cfg_copy.b_frames != fitted.b_frames);
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            active_config = fitted;
            last_status_note = "Auto-Fit applied safe settings for your GPU and RAM.";
        }
        nvclip::UiShell::SaveConfig(fitted);
        capture.UpdateConfig(fitted);
        audio.UpdateConfig(fitted);
        muxer.UpdateConfig(fitted);
        if (video_changed && !muxer.IsManualRecording()) {
            muxer.ClearBuffer();
        }
        if (video_changed && capture.IsRunning()) {
            capture.RequestForceIdr();
        }
        push_snapshot();
    };

    callbacks.on_delete_clip = [&](const std::string& clip_id) {
        nvclip::ClipMeta target;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            for (const auto& c : clips) {
                if (c.id == clip_id) {
                    target = c;
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            nvclip::RingBufferMuxer::DeleteClip(target);
        }
        refresh_clips();
    };

    callbacks.on_refresh_clips = [&]() {
        refresh_clips();
    };

    // 12. Initialize UI window
    if (!ui.Initialize(hInstance, config, callbacks)) {
        capture.Shutdown();
        audio.Shutdown();
        muxer.Shutdown();
        if (com_initialized) {
            CoUninitialize();
        }
        if (instance_mutex) {
            CloseHandle(instance_mutex);
        }
        return 1;
    }

    // Load existing clips on startup
    refresh_clips();

    // Auto-start Instant Replay if enabled in saved config and hardware is eligible
    if (config.instant_replay_enabled && initial_hw.hardware_eligible) {
        if (ensure_capture_running()) {
            std::lock_guard<std::mutex> lock(state_mutex);
            recording_state = nvclip::RecordingState::ReplayActive;
        }
    }

    // 13. Start 1 Hz health monitor
    guardrails.StartMonitor(
        [&]() -> nvclip::RuntimeTelemetry {
            nvclip::RuntimeTelemetry tel = capture.GetVideoTelemetry();
            tel.av_clock_drift_ms = audio.GetMaxClockDriftMs();
            tel.ring_buffer_bytes = muxer.GetBufferedBytes();
            tel.is_capturing = capture.IsRunning();
            return tel;
        },
        [&](const nvclip::HardwareProfile& hw, const nvclip::BottleneckAlert& alert) {
            muxer.SetDynamicRamCapBytes(hw.safe_replay_ram_mb * 1024ULL * 1024ULL);

            bool allow_step_down = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                allow_step_down = active_config.auto_step_down_preset;
            }
            if (allow_step_down && alert.auto_step_down_triggered) {
                if (capture.StepDownPreset()) {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    last_status_note = "Encoder overloaded: automatically lowered NVENC preset for smoother gameplay.";
                }
            }
            push_snapshot();
        });

    push_snapshot();

    // 14. Run event-driven UI message loop
    ui.RunMessageLoop();

    // 15. Clean shutdown in reverse order
    guardrails.StopMonitor();
    capture.Shutdown();
    audio.Shutdown();
    muxer.Shutdown();

    {
        std::lock_guard<std::mutex> lock(state_mutex);
        nvclip::UiShell::SaveConfig(active_config);
    }
    ui.Shutdown();

    if (com_initialized) {
        CoUninitialize();
    }
    if (instance_mutex) {
        CloseHandle(instance_mutex);
    }
    return 0;
}
