#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#include "types.h"
#include "audio/audio_wasapi.h"
#include "buffer/ring_buffer_muxer.h"
#include "hardware/hardware_guardrails.h"

namespace {

int g_failed_checks = 0;

void Expect(bool condition, const std::string& message, const char* file, int line) {
    if (!condition) {
        ++g_failed_checks;
        std::cerr << "  [FAIL] " << file << ":" << line << " - " << message << "\n";
    }
}

#define EXPECT_TRUE(cond, msg) Expect((cond), (msg), __FILE__, __LINE__)
#define EXPECT_NEAR(actual, expected, eps, msg) \
    Expect(std::fabs((actual) - (expected)) <= (eps), (msg), __FILE__, __LINE__)

bool TestRamHeadroomAndGuardrails() {
    std::cout << "[TEST 1] HardwareGuardrails RAM headroom math, config defaults & evaluation\n";
    const int before = g_failed_checks;

    // Desktop capture must be opt-in (false by default)
    EXPECT_TRUE(
        nvclip::AppConfig{}.allow_desktop_capture == false,
        "AppConfig::allow_desktop_capture must default to false");

    // min(15% of total, available - 2048)
    EXPECT_TRUE(
        nvclip::HardwareGuardrails::ComputeSafeReplayRamMB(32000, 16000) == 4800,
        "32000 MB total, 16000 MB available should yield 15% cap = 4800 MB");

    EXPECT_TRUE(
        nvclip::HardwareGuardrails::ComputeSafeReplayRamMB(32000, 4048) == 2000,
        "32000 MB total, 4048 MB available should yield available - 2048 = 2000 MB");

    // Clamping to 0 when available <= 2048 MB
    EXPECT_TRUE(
        nvclip::HardwareGuardrails::ComputeSafeReplayRamMB(32000, 2048) == 0,
        "available == 2048 MB should clamp safe replay RAM to 0");
    EXPECT_TRUE(
        nvclip::HardwareGuardrails::ComputeSafeReplayRamMB(32000, 1024) == 0,
        "available < 2048 MB should clamp safe replay RAM to 0");
    EXPECT_TRUE(
        nvclip::HardwareGuardrails::ComputeSafeReplayRamMB(16000, 0) == 0,
        "available == 0 MB should clamp safe replay RAM to 0");

    // Bitrate to MB/min = bitrate_mbps * 7.5
    EXPECT_NEAR(
        nvclip::HardwareGuardrails::ComputeBitrateMBPerMin(20), 150.0, 1e-6,
        "20 Mbps should equal 150.0 MB/min");
    EXPECT_NEAR(
        nvclip::HardwareGuardrails::ComputeBitrateMBPerMin(40), 300.0, 1e-6,
        "40 Mbps should equal 300.0 MB/min");
    EXPECT_NEAR(
        nvclip::HardwareGuardrails::ComputeBitrateMBPerMin(0), 0.0, 1e-6,
        "0 Mbps should equal 0.0 MB/min");

    // Frame budget: 1000 / fps
    EXPECT_NEAR(
        nvclip::HardwareGuardrails::ComputeFrameBudgetMs(60), 16.6667, 0.01,
        "60 FPS frame budget should be ~16.67 ms");
    EXPECT_NEAR(
        nvclip::HardwareGuardrails::ComputeFrameBudgetMs(120), 8.3333, 0.01,
        "120 FPS frame budget should be ~8.33 ms");
    EXPECT_NEAR(
        nvclip::HardwareGuardrails::ComputeFrameBudgetMs(144), 6.9444, 0.02,
        "144 FPS frame budget should be ~6.94 ms");
    EXPECT_NEAR(
        nvclip::HardwareGuardrails::ComputeFrameBudgetMs(240), 4.1667, 0.02,
        "240 FPS frame budget should be ~4.17 ms");

    // RecommendedBitrateMbps: monotonic FPS scaling at 1080p
    const int br_30 = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::FHD_1080p, 30, 5, 0);
    const int br_60 = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::FHD_1080p, 60, 5, 0);
    const int br_120 = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::FHD_1080p, 120, 5, 0);
    const int br_144 = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::FHD_1080p, 144, 5, 0);
    const int br_180 = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::FHD_1080p, 180, 5, 0);
    const int br_240 = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::FHD_1080p, 240, 5, 0);
    EXPECT_TRUE(
        br_30 < br_60 && br_60 < br_120 && br_120 < br_144 && br_144 < br_180 && br_180 < br_240,
        "RecommendedBitrateMbps must increase monotonically across 30 < 60 < 120 < 144 < 180 < 240 FPS at 1080p");

    // RecommendedBitrateMbps: monotonic resolution scaling at 60 FPS
    const int br_720p = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::HD_720p, 60, 5, 0);
    const int br_1080p = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::FHD_1080p, 60, 5, 0);
    const int br_1440p = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::QHD_1440p, 60, 5, 0);
    const int br_4k = nvclip::HardwareGuardrails::RecommendedBitrateMbps(nvclip::ResolutionPreset::UHD_4K, 60, 5, 0);
    EXPECT_TRUE(
        br_720p < br_1080p && br_1080p < br_1440p && br_1440p < br_4k,
        "RecommendedBitrateMbps must increase across 720p < 1080p < 1440p < 4K at 60 FPS");

    // RecommendedBitrateMbps: RAM-cap reduction when replay_minutes is long and safe_ram_mb is tight
    const int br_tight_ram = nvclip::HardwareGuardrails::RecommendedBitrateMbps(
        nvclip::ResolutionPreset::FHD_1080p, 120, 15, 2000);
    EXPECT_TRUE(
        br_tight_ram < br_120 && br_tight_ram >= 5,
        "RecommendedBitrateMbps must reduce bitrate when replay_minutes is long and safe_ram_mb is tight");

    // RecommendedBitrateMbps: clamping to [5, 80]
    const int br_high_clamp = nvclip::HardwareGuardrails::RecommendedBitrateMbps(
        nvclip::ResolutionPreset::UHD_4K, 240, 5, 0);
    const int br_low_clamp = nvclip::HardwareGuardrails::RecommendedBitrateMbps(
        nvclip::ResolutionPreset::HD_720p, 30, 20, 200);
    EXPECT_TRUE(br_high_clamp == 80, "RecommendedBitrateMbps should clamp upper bound to 80 Mbps");
    EXPECT_TRUE(br_low_clamp == 5, "RecommendedBitrateMbps should clamp lower bound to 5 Mbps");

    // ComputeAutoFitConfig stays within safe budget
    nvclip::HardwareProfile hw;
    hw.is_nvidia = true;
    hw.is_rtx_40_or_50 = true;
    hw.av1_nvenc_supported = true;
    hw.driver_meets_minimum = true;
    hw.hardware_eligible = true;
    hw.total_ram_mb = 16000;
    hw.available_ram_mb = 6048;
    hw.safe_replay_ram_mb = nvclip::HardwareGuardrails::ComputeSafeReplayRamMB(hw.total_ram_mb, hw.available_ram_mb);
    hw.total_vram_mb = 12288;
    hw.budget_vram_mb = 11000;
    hw.used_vram_mb = 3000;

    nvclip::AppConfig heavy_cfg;
    heavy_cfg.replay_minutes = 20;
    heavy_cfg.bitrate_mbps = 60;
    heavy_cfg.fps = 120;
    heavy_cfg.resolution = nvclip::ResolutionPreset::UHD_4K;
    heavy_cfg.nvenc_preset = nvclip::NvencPreset::P5;

    const nvclip::AppConfig fitted = nvclip::HardwareGuardrails::ComputeAutoFitConfig(heavy_cfg, hw);
    const double fitted_mb = static_cast<double>(fitted.replay_minutes) *
        nvclip::HardwareGuardrails::ComputeBitrateMBPerMin(fitted.bitrate_mbps);
    EXPECT_TRUE(fitted.replay_minutes >= nvclip::kMinReplayMinutes, "AutoFit replay_minutes >= minimum");
    EXPECT_TRUE(fitted.bitrate_mbps > 0, "AutoFit bitrate_mbps > 0");
    EXPECT_TRUE(
        fitted_mb <= static_cast<double>(hw.safe_replay_ram_mb) + 1e-3,
        "AutoFit estimated replay RAM must stay within safe_replay_ram_mb");

    // EvaluateConfig Green / Amber / Red zones
    nvclip::HardwareGuardrails guardrails;
    nvclip::HardwareProfile eval_hw = hw;
    eval_hw.safe_replay_ram_mb = 1000;
    eval_hw.available_ram_mb = 8192;

    nvclip::AppConfig green_cfg;
    green_cfg.replay_minutes = 2;
    green_cfg.bitrate_mbps = 10; // 150 MB of 1000 MB (15%)
    const nvclip::GuardrailStatus green_status =
        guardrails.EvaluateConfig(green_cfg, eval_hw, false, false, false);
    EXPECT_TRUE(green_status.level == nvclip::HealthLevel::Green, "15% RAM usage should be Green");
    EXPECT_TRUE(!green_status.ram_in_amber_zone, "15% RAM usage should not be in amber zone");
    EXPECT_TRUE(!green_status.ram_exceeds_safe_budget, "15% RAM usage should not exceed safe budget");

    nvclip::AppConfig amber_cfg;
    amber_cfg.replay_minutes = 6;
    amber_cfg.bitrate_mbps = 20; // 900 MB of 1000 MB (90% > 75%)
    const nvclip::GuardrailStatus amber_status =
        guardrails.EvaluateConfig(amber_cfg, eval_hw, false, false, false);
    EXPECT_TRUE(amber_status.ram_in_amber_zone, "90% RAM usage should flag amber zone");
    EXPECT_TRUE(!amber_status.ram_exceeds_safe_budget, "90% RAM usage should not exceed safe budget");
    EXPECT_TRUE(amber_status.level == nvclip::HealthLevel::Amber, "90% RAM usage should report Amber level");

    nvclip::AppConfig red_cfg;
    red_cfg.replay_minutes = 10;
    red_cfg.bitrate_mbps = 20; // 1500 MB of 1000 MB (150% > 100%)
    const nvclip::GuardrailStatus red_status =
        guardrails.EvaluateConfig(red_cfg, eval_hw, false, false, false);
    EXPECT_TRUE(red_status.ram_exceeds_safe_budget, "150% RAM usage should exceed safe budget");
    EXPECT_TRUE(red_status.level == nvclip::HealthLevel::Red, "150% RAM usage should report Red level");

    return g_failed_checks == before;
}

bool TestRingBufferGopWrapAroundAndEviction() {
    std::cout << "[TEST 2] RingBufferMuxer GOP wrap-around, eviction, snapshot & clear\n";
    const int before = g_failed_checks;

    nvclip::RingBufferMuxer muxer;
    nvclip::AppConfig cfg;
    cfg.replay_minutes = 5;
    cfg.instant_replay_enabled = true;
    EXPECT_TRUE(muxer.Initialize(cfg, nullptr), "RingBufferMuxer::Initialize should succeed");

    // Generous cap initially so all 5 GOPs fit.
    muxer.SetDynamicRamCapBytes(2ULL * 1024ULL * 1024ULL);

    uint64_t seq = 1;
    auto push_gop = [&](uint64_t gop_id, int64_t start_us) {
        // 1 keyframe (20 KB) + 2 delta frames (10 KB each) + 1 AudioMix packet (4 KB) = 44 KB per GOP
        nvclip::EncodedPacket kf;
        kf.kind = nvclip::PacketKind::VideoAV1;
        kf.pts_us = start_us;
        kf.dts_us = start_us;
        kf.duration_us = 333333;
        kf.is_keyframe = true;
        kf.gop_id = gop_id;
        kf.sequence_index = seq++;
        kf.data.assign(20000, static_cast<uint8_t>(gop_id & 0xFF));
        muxer.PushPacket(std::move(kf));

        nvclip::EncodedPacket audio;
        audio.kind = nvclip::PacketKind::AudioMix;
        audio.pts_us = start_us + 100000;
        audio.dts_us = start_us + 100000;
        audio.duration_us = 21333;
        audio.is_keyframe = true;
        audio.gop_id = gop_id;
        audio.sequence_index = seq++;
        audio.data.assign(4000, static_cast<uint8_t>((gop_id + 10) & 0xFF));
        muxer.PushPacket(std::move(audio));

        for (int p = 1; p <= 2; ++p) {
            nvclip::EncodedPacket pf;
            pf.kind = nvclip::PacketKind::VideoAV1;
            pf.pts_us = start_us + p * 333333;
            pf.dts_us = start_us + p * 333333;
            pf.duration_us = 333333;
            pf.is_keyframe = false;
            pf.gop_id = gop_id;
            pf.sequence_index = seq++;
            pf.data.assign(10000, static_cast<uint8_t>((gop_id + p) & 0xFF));
            muxer.PushPacket(std::move(pf));
        }
    };

    for (uint64_t g = 1; g <= 5; ++g) {
        push_gop(g, static_cast<int64_t>(g - 1) * 1000000LL);
    }

    EXPECT_TRUE(muxer.GetBufferedGopCount() == 5, "Should buffer 5 complete GOPs before cap reduction");
    EXPECT_TRUE(muxer.GetBufferedBytes() >= 5ULL * 44000ULL, "Buffered bytes should reflect all 5 GOPs");

    {
        const auto snap = muxer.SnapshotForTest();
        EXPECT_TRUE(snap.size() == 20, "SnapshotForTest should contain all 20 packets across 5 GOPs");
        int64_t last_video_pts = -1;
        bool saw_first_video = false;
        for (const auto& pkt : snap) {
            if (pkt.kind == nvclip::PacketKind::VideoAV1) {
                if (!saw_first_video) {
                    EXPECT_TRUE(pkt.is_keyframe, "First video packet in snapshot must be a keyframe");
                    saw_first_video = true;
                }
                EXPECT_TRUE(pkt.pts_us >= last_video_pts, "Video packet timestamps must be non-decreasing");
                last_video_pts = pkt.pts_us;
            }
        }
        EXPECT_TRUE(saw_first_video, "Snapshot must contain video packets");
    }

    // Apply tight dynamic RAM cap (~100 KB -> fits at most 2 GOPs of 44 KB each) and push GOP 6.
    muxer.SetDynamicRamCapBytes(100000ULL);
    push_gop(6, 5LL * 1000000LL);

    EXPECT_TRUE(muxer.GetBufferedBytes() <= 100000ULL, "Dynamic RAM cap must keep buffered bytes <= 100 KB");
    EXPECT_TRUE(muxer.GetBufferedGopCount() >= 1 && muxer.GetBufferedGopCount() <= 2,
        "Dynamic RAM cap should retain 1-2 newest GOPs after evicting oldest complete GOPs");

    {
        const auto snap = muxer.SnapshotForTest();
        EXPECT_TRUE(!snap.empty(), "Snapshot after eviction must not be empty");

        bool checked_first_video = false;
        int64_t prev_video_pts = -1;
        int64_t min_video_pts = INT64_MAX;
        int64_t max_video_pts = -1;
        for (const auto& pkt : snap) {
            if (pkt.kind == nvclip::PacketKind::VideoAV1) {
                if (!checked_first_video) {
                    EXPECT_TRUE(pkt.is_keyframe, "Oldest surviving video packet after eviction must be a keyframe");
                    checked_first_video = true;
                }
                EXPECT_TRUE(pkt.pts_us >= prev_video_pts, "Surviving video packets must remain ordered");
                prev_video_pts = pkt.pts_us;
                if (pkt.pts_us < min_video_pts) min_video_pts = pkt.pts_us;
                if (pkt.pts_us > max_video_pts) max_video_pts = pkt.pts_us;
            }
        }
        EXPECT_TRUE(checked_first_video, "Surviving snapshot must include video packets");
        EXPECT_TRUE(min_video_pts >= 4000000LL, "Oldest GOPs (0s..3s) must have been evicted");
        EXPECT_TRUE(max_video_pts >= 5000000LL, "Newest GOP (5s) must be retained");
    }

    // ClearBuffer must empty all GOPs and bytes
    muxer.ClearBuffer();
    EXPECT_TRUE(muxer.GetBufferedGopCount() == 0, "ClearBuffer should set GOP count to 0");
    EXPECT_TRUE(muxer.GetBufferedBytes() == 0, "ClearBuffer should set buffered bytes to 0");
    EXPECT_TRUE(muxer.SnapshotForTest().empty(), "ClearBuffer should produce empty SnapshotForTest");

    muxer.Shutdown();
    return g_failed_checks == before;
}

bool TestAudioSoftLimiterMixing() {
    std::cout << "[TEST 3] AudioWasapiPipeline::MixSourcesSoftLimit\n";
    const int before = g_failed_checks;

    constexpr size_t kFrames = 128;
    constexpr uint32_t kChannels = 2;
    constexpr size_t kSamples = kFrames * kChannels;

    std::vector<float> zeros(kSamples, 0.0f);
    std::vector<float> game(kSamples, 0.5f);
    std::vector<float> voice(kSamples, 0.8f);
    std::vector<float> mic(kSamples, 0.9f);
    std::vector<float> out(kSamples, 99.0f);

    // 1. Silence produces exact 0.0f
    nvclip::AudioWasapiPipeline::MixSourcesSoftLimit(
        zeros.data(), zeros.data(), zeros.data(),
        true, true, true, kFrames, kChannels, out.data());
    for (size_t i = 0; i < kSamples; ++i) {
        EXPECT_TRUE(std::isfinite(out[i]) && std::fabs(out[i]) < 1e-6f,
            "Silence input must produce 0.0f output");
    }

    // 2. All sources disabled produces 0.0f even with loud inputs
    nvclip::AudioWasapiPipeline::MixSourcesSoftLimit(
        game.data(), voice.data(), mic.data(),
        false, false, false, kFrames, kChannels, out.data());
    for (size_t i = 0; i < kSamples; ++i) {
        EXPECT_TRUE(std::isfinite(out[i]) && std::fabs(out[i]) < 1e-6f,
            "All disabled sources must produce 0.0f");
    }

    // 3. Disabled voice/mic do not bleed into game-only output
    std::vector<float> out_game_only_quiet_others(kSamples, 0.0f);
    std::vector<float> out_game_only_loud_others(kSamples, 0.0f);
    std::vector<float> huge(kSamples, 10.0f);

    nvclip::AudioWasapiPipeline::MixSourcesSoftLimit(
        game.data(), zeros.data(), zeros.data(),
        true, false, false, kFrames, kChannels, out_game_only_quiet_others.data());
    nvclip::AudioWasapiPipeline::MixSourcesSoftLimit(
        game.data(), huge.data(), huge.data(),
        true, false, false, kFrames, kChannels, out_game_only_loud_others.data());

    for (size_t i = 0; i < kSamples; ++i) {
        EXPECT_TRUE(out_game_only_quiet_others[i] > 0.1f, "Enabled game source must produce non-zero output");
        EXPECT_NEAR(out_game_only_quiet_others[i], out_game_only_loud_others[i], 1e-6f,
            "Disabled sources must be muted completely");
    }

    // 4. Summing 3 very loud positive and negative sources stays strictly in [-1.0f, 1.0f] with no NaN/Inf
    std::vector<float> loud_a(kSamples);
    std::vector<float> loud_b(kSamples);
    std::vector<float> loud_c(kSamples);
    for (size_t i = 0; i < kSamples; ++i) {
        const float sign = (i % 2 == 0) ? 1.0f : -1.0f;
        loud_a[i] = sign * 1.0f;
        loud_b[i] = sign * 1.5f;
        loud_c[i] = sign * 2.0f;
    }

    nvclip::AudioWasapiPipeline::MixSourcesSoftLimit(
        loud_a.data(), loud_b.data(), loud_c.data(),
        true, true, true, kFrames, kChannels, out.data());

    for (size_t i = 0; i < kSamples; ++i) {
        const float v = out[i];
        EXPECT_TRUE(std::isfinite(v), "Soft-limited output must never be NaN or Inf");
        EXPECT_TRUE(v >= -1.0f && v <= 1.0f, "Soft-limited output must stay strictly within [-1.0f, 1.0f]");
        if (i % 2 == 0) {
            EXPECT_TRUE(v > 0.5f, "Loud positive sum should remain strongly positive");
        } else {
            EXPECT_TRUE(v < -0.5f, "Loud negative sum should remain strongly negative");
        }
    }

    return g_failed_checks == before;
}

bool TestBottleneckAlertHysteresis() {
    std::cout << "[TEST 4] HardwareGuardrails::TickHealthCheck 3-second hysteresis\n";
    const int before = g_failed_checks;

    nvclip::HardwareGuardrails guardrails;

    nvclip::HardwareProfile hw;
    hw.is_nvidia = true;
    hw.is_rtx_40_or_50 = true;
    hw.av1_nvenc_supported = true;
    hw.driver_meets_minimum = true;
    hw.hardware_eligible = true;
    hw.total_ram_mb = 32768;
    hw.available_ram_mb = 16384;
    hw.safe_replay_ram_mb = 4915;
    hw.total_vram_mb = 16384;
    hw.budget_vram_mb = 14000;
    hw.used_vram_mb = 4000;

    nvclip::RuntimeTelemetry overloaded;
    overloaded.is_capturing = true;
    overloaded.total_frames_captured = 60;
    overloaded.avg_encode_latency_ms = 25.0; // Exceeds 16.6667 ms frame budget
    overloaded.max_encode_latency_ms = 30.0;
    overloaded.av_clock_drift_ms = 2.0;
    overloaded.current_fps = 45.0;

    // 1.0s continuous overload -> must NOT trigger alert yet
    const nvclip::BottleneckAlert a1 = guardrails.TickHealthCheck(overloaded, hw, 1.0, 16.6667);
    EXPECT_TRUE(!a1.active, "1.0s continuous overload must NOT activate alert");

    // 2.0s continuous overload -> must NOT trigger alert yet
    overloaded.total_frames_captured = 120;
    const nvclip::BottleneckAlert a2 = guardrails.TickHealthCheck(overloaded, hw, 1.0, 16.6667);
    EXPECT_TRUE(!a2.active, "2.0s continuous overload must NOT activate alert");

    // 3.1s continuous overload -> MUST trigger alert with message and fix_tip
    overloaded.total_frames_captured = 180;
    const nvclip::BottleneckAlert a3 = guardrails.TickHealthCheck(overloaded, hw, 1.1, 16.6667);
    EXPECT_TRUE(a3.active, ">= 3.0s continuous overload MUST activate alert");
    EXPECT_TRUE(!a3.message.empty(), "Active bottleneck alert must include a non-empty message");
    EXPECT_TRUE(!a3.fix_tip.empty(), "Active bottleneck alert must include a non-empty fix_tip");
    EXPECT_TRUE(a3.continuous_seconds >= 3.0, "Active alert continuous_seconds should be >= 3.0");

    // Healthy tick must reset continuous timer and clear alert
    nvclip::RuntimeTelemetry healthy;
    healthy.is_capturing = true;
    healthy.total_frames_captured = 240;
    healthy.avg_encode_latency_ms = 4.0;
    healthy.max_encode_latency_ms = 6.0;
    healthy.av_clock_drift_ms = 1.0;
    healthy.current_fps = 60.0;

    const nvclip::BottleneckAlert a4 = guardrails.TickHealthCheck(healthy, hw, 1.0, 16.6667);
    EXPECT_TRUE(!a4.active, "Healthy tick must clear active bottleneck alert");
    EXPECT_NEAR(a4.continuous_seconds, 0.0, 1e-6, "Healthy tick must reset continuous_seconds to 0");

    // Single overloaded tick after reset must NOT immediately re-trigger alert
    overloaded.total_frames_captured = 300;
    const nvclip::BottleneckAlert a5 = guardrails.TickHealthCheck(overloaded, hw, 1.0, 16.6667);
    EXPECT_TRUE(!a5.active, "1.0s overload after healthy reset must NOT immediately re-activate alert");

    return g_failed_checks == before;
}

bool TestInstantReplaySaveClearsRam() {
    std::cout << "[TEST 5] RingBufferMuxer Instant Replay save clears RAM buffer\n";
    const int before = g_failed_checks;

    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() / "nvclip_test_f10_clear";
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir, ec);

    std::mutex cb_mutex;
    std::condition_variable cb_cv;
    bool callback_fired = false;

    nvclip::RingBufferMuxer muxer;
    nvclip::AppConfig cfg;
    cfg.replay_minutes = 5;
    cfg.instant_replay_enabled = true;
    cfg.save_folder = nvclip::WideToUtf8(temp_dir.wstring());

    EXPECT_TRUE(
        muxer.Initialize(cfg, [&](const nvclip::SaveResult& /*res*/) {
            {
                std::lock_guard<std::mutex> lock(cb_mutex);
                callback_fired = true;
            }
            cb_cv.notify_one();
        }),
        "RingBufferMuxer::Initialize should succeed for F10 clear test");

    muxer.SetDynamicRamCapBytes(4ULL * 1024ULL * 1024ULL);

    nvclip::VideoStreamInfo vinfo;
    vinfo.width = 1280;
    vinfo.height = 720;
    vinfo.fps = 60;
    vinfo.bitrate_kbps = 10000;
    muxer.UpdateVideoStreamInfo(vinfo);

    nvclip::AudioStreamInfo ainfo;
    ainfo.sample_rate = 48000;
    ainfo.channels = 2;
    ainfo.bitrate_bps = 192000;
    muxer.UpdateAudioStreamInfo(ainfo);

    uint64_t seq = 1;
    for (uint64_t g = 1; g <= 2; ++g) {
        const int64_t start_us = static_cast<int64_t>(g - 1) * 1000000LL;

        nvclip::EncodedPacket kf;
        kf.kind = nvclip::PacketKind::VideoAV1;
        kf.pts_us = start_us;
        kf.dts_us = start_us;
        kf.duration_us = 500000;
        kf.is_keyframe = true;
        kf.gop_id = g;
        kf.sequence_index = seq++;
        kf.data.assign(16384, static_cast<uint8_t>(0x10 + g));
        muxer.PushPacket(std::move(kf));

        nvclip::EncodedPacket pf;
        pf.kind = nvclip::PacketKind::VideoAV1;
        pf.pts_us = start_us + 500000;
        pf.dts_us = start_us + 500000;
        pf.duration_us = 500000;
        pf.is_keyframe = false;
        pf.gop_id = g;
        pf.sequence_index = seq++;
        pf.data.assign(8192, static_cast<uint8_t>(0x20 + g));
        muxer.PushPacket(std::move(pf));

        nvclip::EncodedPacket audio;
        audio.kind = nvclip::PacketKind::AudioMix;
        audio.pts_us = start_us + 100000;
        audio.dts_us = start_us + 100000;
        audio.duration_us = 21333;
        audio.is_keyframe = true;
        audio.gop_id = g;
        audio.sequence_index = seq++;
        audio.data.assign(2048, static_cast<uint8_t>(0x30 + g));
        muxer.PushPacket(std::move(audio));
    }

    EXPECT_TRUE(muxer.GetBufferedGopCount() == 2, "Should buffer 2 dummy GOPs before TriggerInstantReplaySave");
    EXPECT_TRUE(muxer.GetBufferedBytes() > 0, "Buffered bytes should be > 0 before TriggerInstantReplaySave");

    muxer.TriggerInstantReplaySave("TestGame", 0);

    {
        std::unique_lock<std::mutex> lock(cb_mutex);
        const bool completed = cb_cv.wait_for(
            lock, std::chrono::seconds(10), [&]() { return callback_fired; });
        EXPECT_TRUE(completed, "TriggerInstantReplaySave completion callback must fire within timeout");
    }

    EXPECT_TRUE(muxer.GetBufferedBytes() == 0, "Buffered bytes must be 0 after Instant Replay save");
    EXPECT_TRUE(muxer.GetBufferedGopCount() == 0, "Buffered GOP count must be 0 after Instant Replay save");
    EXPECT_TRUE(muxer.SnapshotForTest().empty(), "SnapshotForTest must be empty after Instant Replay save");

    muxer.Shutdown();
    std::filesystem::remove_all(temp_dir, ec);

    return g_failed_checks == before;
}

} // namespace

int main() {
    std::cout << "=== NVClip Unit Tests ===\n";

    const bool t1 = TestRamHeadroomAndGuardrails();
    std::cout << (t1 ? "  -> PASS\n" : "  -> FAIL\n");

    const bool t2 = TestRingBufferGopWrapAroundAndEviction();
    std::cout << (t2 ? "  -> PASS\n" : "  -> FAIL\n");

    const bool t3 = TestAudioSoftLimiterMixing();
    std::cout << (t3 ? "  -> PASS\n" : "  -> FAIL\n");

    const bool t4 = TestBottleneckAlertHysteresis();
    std::cout << (t4 ? "  -> PASS\n" : "  -> FAIL\n");

    const bool t5 = TestInstantReplaySaveClearsRam();
    std::cout << (t5 ? "  -> PASS\n" : "  -> FAIL\n");

    if (g_failed_checks == 0) {
        std::cout << "=== ALL TESTS PASSED ===\n";
        return 0;
    }

    std::cerr << "=== TESTS FAILED (" << g_failed_checks << " failed check(s)) ===\n";
    return 1;
}
