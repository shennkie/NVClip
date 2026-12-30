#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace nvclip {

inline constexpr wchar_t kSingleInstanceMutex[] = L"Global\\NVClip_SingleInstance";
inline constexpr wchar_t kMainWindowClassName[] = L"NVClipMainWindowClass";

inline constexpr const char* kAppVersion = "1.0.2";
inline constexpr wchar_t kLatestInstallerUrl[] =
    L"https://github.com/shennkie/NVClip/releases/latest/download/NVClip-Setup.exe";
inline constexpr wchar_t kLatestReleasePageUrl[] =
    L"https://github.com/shennkie/NVClip/releases/latest";

inline constexpr int kMinReplayMinutes = 1;
inline constexpr int kMaxReplayMinutes = 20;
inline constexpr uint64_t kOsRamReserveMB = 2048;
inline constexpr int64_t kDefaultSampleRate = 48000;
inline constexpr uint32_t kDefaultAudioChannels = 2;

// Monotonic high-resolution clock backed by QueryPerformanceCounter.
// Shared across video capture, audio capture, ring buffer, and health telemetry.
class MasterClock {
public:
    static MasterClock& Instance() {
        static MasterClock instance;
        return instance;
    }

    int64_t RawQpc() const {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        return counter.QuadPart;
    }

    int64_t Frequency() const {
        return frequency_;
    }

    void Reset() {
        start_qpc_.store(RawQpc(), std::memory_order_release);
    }

    int64_t NowUs() const {
        const int64_t start = start_qpc_.load(std::memory_order_acquire);
        const int64_t delta = RawQpc() - start;
        return TicksToScaled(delta, 1000000LL);
    }

    int64_t NowMs() const {
        return NowUs() / 1000LL;
    }

    int64_t Now90kHz() const {
        const int64_t start = start_qpc_.load(std::memory_order_acquire);
        const int64_t delta = RawQpc() - start;
        return TicksToScaled(delta, 90000LL);
    }

    int64_t NowAudioPts48k() const {
        const int64_t start = start_qpc_.load(std::memory_order_acquire);
        const int64_t delta = RawQpc() - start;
        return TicksToScaled(delta, kDefaultSampleRate);
    }

    double ElapsedSeconds() const {
        const int64_t start = start_qpc_.load(std::memory_order_acquire);
        const int64_t delta = RawQpc() - start;
        return static_cast<double>(delta) / static_cast<double>(frequency_);
    }

private:
    MasterClock() {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        frequency_ = freq.QuadPart > 0 ? freq.QuadPart : 10000000LL;
        start_qpc_.store(RawQpc(), std::memory_order_release);
    }

    int64_t TicksToScaled(int64_t delta, int64_t scale) const {
        const int64_t q = delta / frequency_;
        const int64_t r = delta % frequency_;
        return q * scale + (r * scale) / frequency_;
    }

    int64_t frequency_ = 10000000LL;
    std::atomic<int64_t> start_qpc_{0};
};

enum class ResolutionPreset : int {
    MatchGame = 0,
    UHD_4K = 1,
    QHD_1440p = 2,
    FHD_1080p = 3,
    HD_720p = 4
};

enum class NvencPreset : int {
    P1 = 1,
    P2 = 2,
    P3 = 3,
    P4 = 4,
    P5 = 5
};

enum class HealthLevel : int {
    Green = 0,
    Amber = 1,
    Red = 2
};

enum class PacketKind : int {
    VideoAV1 = 0,
    AudioMix = 1,
    AudioGame = 2,
    AudioVoice = 3,
    AudioMic = 4
};

enum class CaptureMode : int {
    Idle = 0,
    WindowCapture = 1,
    MonitorFallback = 2
};

enum class AudioCaptureMode : int {
    ProcessLoopback = 0,
    SystemLoopbackFallback = 1
};

enum class RecordingState : int {
    Idle = 0,
    ReplayActive = 1,
    ManualRecording = 2,
    Blocked = 3
};

struct HardwareProfile {
    bool is_nvidia = false;
    bool is_rtx_40_or_50 = false;
    bool av1_nvenc_supported = false;
    bool driver_meets_minimum = false;
    bool hardware_eligible = false;

    std::string gpu_name;
    uint32_t gpu_vendor_id = 0;
    uint32_t gpu_device_id = 0;

    int driver_major = 0;
    int driver_minor = 0;
    std::string driver_version_str;

    uint32_t nvenc_api_major = 0;
    uint32_t nvenc_api_minor = 0;

    uint64_t total_vram_mb = 0;
    uint64_t used_vram_mb = 0;
    uint64_t budget_vram_mb = 0;

    uint64_t total_ram_mb = 0;
    uint64_t available_ram_mb = 0;
    uint64_t safe_replay_ram_mb = 0;

    bool hdr_active = false;
    std::string blocking_reason;
    std::string hdr_warning;
};

struct GuardrailStatus {
    HealthLevel level = HealthLevel::Green;
    double bitrate_mb_per_min = 0.0;
    double estimated_replay_mb = 0.0;
    uint64_t safe_ram_budget_mb = 0;
    double target_frame_budget_ms = 16.6667;

    bool ram_in_amber_zone = false;
    bool ram_exceeds_safe_budget = false;
    bool vram_pressure = false;
    bool hdr_warning_active = false;
    bool elevated_game_warning = false;
    bool monitor_fallback_active = false;
    bool audio_fallback_active = false;

    std::string summary;
    std::string fix_tip;
};

struct BottleneckAlert {
    bool active = false;
    HealthLevel severity = HealthLevel::Green;
    std::string category;
    std::string message;
    std::string fix_tip;
    double continuous_seconds = 0.0;
    bool auto_step_down_triggered = false;
};

struct RuntimeTelemetry {
    uint64_t total_frames_captured = 0;
    uint64_t late_capture_frames = 0;
    uint64_t dropped_frames = 0;
    double avg_encode_latency_ms = 0.0;
    double max_encode_latency_ms = 0.0;
    double av_clock_drift_ms = 0.0;
    uint64_t ring_buffer_bytes = 0;
    double current_fps = 0.0;
    bool is_capturing = false;
};

struct EncodedPacket {
    PacketKind kind = PacketKind::VideoAV1;
    int64_t pts_us = 0;
    int64_t dts_us = 0;
    int64_t duration_us = 0;
    bool is_keyframe = false;
    uint64_t gop_id = 0;
    uint64_t sequence_index = 0;
    std::vector<uint8_t> data;
};

struct VideoStreamInfo {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 20000;
    std::vector<uint8_t> av1_sequence_header;
};

struct AudioStreamInfo {
    int sample_rate = 48000;
    int channels = 2;
    int bitrate_bps = 192000;
    bool track_game_enabled = true;
    bool track_voice_enabled = true;
    bool track_mic_enabled = true;
    std::vector<uint8_t> aac_extradata;
};

struct ClipMeta {
    std::string id;
    std::string file_path;
    std::string thumbnail_path;
    std::string game_name;
    int64_t created_unix_time = 0;
    double duration_seconds = 0.0;
    uint64_t file_size_bytes = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint64_t dropped_frames = 0;
    HealthLevel health_badge = HealthLevel::Green;
    bool is_instant_replay = true;
};

struct SaveResult {
    bool ok = false;
    ClipMeta meta;
    std::string error;
};

struct ForegroundGameInfo {
    bool connected = false;
    uint32_t process_id = 0;
    std::string exe_name;
    std::string window_title;
    uintptr_t hwnd = 0;
    bool is_elevated = false;
    CaptureMode capture_mode = CaptureMode::Idle;
};

struct AppConfig {
    bool instant_replay_enabled = false;
    int replay_minutes = 5;
    ResolutionPreset resolution = ResolutionPreset::MatchGame;
    int fps = 60;
    int bitrate_mbps = 20;
    NvencPreset nvenc_preset = NvencPreset::P3;
    int b_frames = 0;
    bool auto_step_down_preset = true;
    bool capture_cursor = false;
    bool allow_desktop_capture = false;

    bool audio_game_enabled = true;
    bool audio_voice_enabled = true;
    bool audio_mic_enabled = true;
    std::string voice_device_id;
    std::string mic_device_id;

    std::string save_folder;
    uint32_t hotkey_vk = VK_F10; // 0x79
    uint32_t hotkey_modifiers = 0;
};

// --- Shared UTF-8 / Path / Dimension Utilities ---

inline std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

inline std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

inline std::filesystem::path GetAppDataDir() {
    std::filesystem::path dir;
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_CREATE, nullptr, &raw_path)) && raw_path) {
        dir = std::filesystem::path(raw_path) / L"NVClip";
        CoTaskMemFree(raw_path);
    } else {
        wchar_t buf[MAX_PATH]{};
        const DWORD len = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            dir = std::filesystem::path(buf) / L"NVClip";
        } else {
            dir = std::filesystem::temp_directory_path() / L"NVClip";
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

inline std::filesystem::path GetConfigFilePath() {
    return GetAppDataDir() / L"config.json";
}

inline std::string GetDefaultSaveFolder() {
    std::filesystem::path dir;
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr, &raw_path)) && raw_path) {
        dir = std::filesystem::path(raw_path) / L"NVClip";
        CoTaskMemFree(raw_path);
    } else {
        wchar_t buf[MAX_PATH]{};
        const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            dir = std::filesystem::path(buf) / L"Videos" / L"NVClip";
        } else {
            dir = GetAppDataDir() / L"Clips";
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return WideToUtf8(dir.wstring());
}

inline void ResolveTargetDimensions(
    ResolutionPreset preset,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t& out_w,
    uint32_t& out_h) {
    uint32_t w = src_w;
    uint32_t h = src_h;

    switch (preset) {
        case ResolutionPreset::UHD_4K:
            w = 3840;
            h = 2160;
            break;
        case ResolutionPreset::QHD_1440p:
            w = 2560;
            h = 1440;
            break;
        case ResolutionPreset::FHD_1080p:
            w = 1920;
            h = 1080;
            break;
        case ResolutionPreset::HD_720p:
            w = 1280;
            h = 720;
            break;
        case ResolutionPreset::MatchGame:
        default:
            if (w == 0 || h == 0) {
                w = 1920;
                h = 1080;
            }
            break;
    }

    w = std::max<uint32_t>(64, w & ~1u);
    h = std::max<uint32_t>(64, h & ~1u);
    out_w = w;
    out_h = h;
}

} // namespace nvclip
