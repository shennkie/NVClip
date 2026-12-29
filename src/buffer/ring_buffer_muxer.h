#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "types.h"

namespace nvclip {

class RingBufferMuxer {
public:
    using SaveCompleteCallback = std::function<void(const SaveResult&)>;

    RingBufferMuxer();
    ~RingBufferMuxer();

    RingBufferMuxer(const RingBufferMuxer&) = delete;
    RingBufferMuxer& operator=(const RingBufferMuxer&) = delete;

    bool Initialize(const AppConfig& config, SaveCompleteCallback on_save_complete);
    void Shutdown();

    void UpdateConfig(const AppConfig& config);
    void UpdateVideoStreamInfo(const VideoStreamInfo& info);
    void UpdateAudioStreamInfo(const AudioStreamInfo& info);
    void SetDynamicRamCapBytes(uint64_t max_bytes);

    void PushPacket(EncodedPacket&& pkt);
    void ClearBuffer();

    // Instant Replay: snapshots packet shared_ptrs in < 1 ms and flushes on background thread.
    void TriggerInstantReplaySave(const std::string& game_name, uint64_t dropped_frames);

    // Manual recording: streams directly to save folder.
    bool StartManualRecording(const std::string& game_name);
    void StopManualRecording();
    bool IsManualRecording() const;

    uint64_t GetBufferedBytes() const;
    double GetBufferedDurationSeconds() const;
    size_t GetBufferedGopCount() const;

    // Lightweight snapshot helper for unit tests.
    std::vector<EncodedPacket> SnapshotForTest() const;

    static std::vector<ClipMeta> ScanClipFolder(const std::string& folder_utf8);
    static bool DeleteClip(const ClipMeta& clip);
    static uint64_t GetFreeDiskSpaceBytes(const std::string& folder_utf8);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nvclip
