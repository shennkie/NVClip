#include "buffer/ring_buffer_muxer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}

namespace nvclip {

namespace {

constexpr uint64_t kHardMaxRamBytes = 16ULL * 1024ULL * 1024ULL * 1024ULL; // 16 GiB safety ceiling
constexpr size_t kHardMaxGopCount = 2400;                                 // 40 minutes @ 1s GOPs
constexpr size_t kMaxPendingPreKeyframeAudioPackets = 256;
constexpr uint64_t kMaxPendingPreKeyframeAudioBytes = 4ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMinManualFreeDiskBytes = 256ULL * 1024ULL * 1024ULL;  // 256 MB
constexpr uint64_t kMinReplayFreeDiskBytes = 64ULL * 1024ULL * 1024ULL;   // 64 MB
constexpr int64_t kMaxAudioLeadBeforeFirstKeyframeUs = 50000LL;           // 50 ms
constexpr int kThumbnailWidth = 320;
constexpr int kThumbnailHeight = 180;

// Fallback 2-byte AudioSpecificConfig for 48 kHz Stereo AAC-LC
constexpr uint8_t kFallbackAacExtradata[2] = {0x11, 0x90};

std::string FfmpegErrorString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

bool IsAudioPacket(PacketKind kind) {
    return kind == PacketKind::AudioMix ||
           kind == PacketKind::AudioGame ||
           kind == PacketKind::AudioVoice ||
           kind == PacketKind::AudioMic;
}

int StreamIndexForPacketKind(PacketKind kind) {
    switch (kind) {
        case PacketKind::VideoAV1:   return 0;
        case PacketKind::AudioMix:   return 1;
        case PacketKind::AudioGame:  return 2;
        case PacketKind::AudioVoice: return 3;
        case PacketKind::AudioMic:   return 4;
    }
    return -1;
}

std::string StripExeSuffix(const std::string& name) {
    if (name.size() >= 4) {
        std::string tail = name.substr(name.size() - 4);
        for (char& c : tail) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (tail == ".exe") {
            return name.substr(0, name.size() - 4);
        }
    }
    return name;
}

bool IsWindowsReservedName(const std::string& upper_name) {
    static constexpr const char* kReserved[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };
    for (const char* r : kReserved) {
        if (upper_name == r) {
            return true;
        }
    }
    return false;
}

std::string SanitizeFilenamePrefix(const std::string& raw_game_name) {
    std::string base = StripExeSuffix(raw_game_name);
    std::string out;
    out.reserve(base.size());

    bool prev_underscore = false;
    for (unsigned char ch : base) {
        if (ch < 32 || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
            ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
            if (!prev_underscore && !out.empty()) {
                out.push_back('_');
                prev_underscore = true;
            }
        } else if (std::isspace(ch)) {
            if (!prev_underscore && !out.empty()) {
                out.push_back('_');
                prev_underscore = true;
            }
        } else {
            out.push_back(static_cast<char>(ch));
            prev_underscore = (ch == '_');
        }
    }

    while (!out.empty() && (out.back() == '_' || out.back() == '.' || out.back() == ' ')) {
        out.pop_back();
    }
    while (!out.empty() && (out.front() == '_' || out.front() == '.' || out.front() == ' ')) {
        out.erase(out.begin());
    }

    if (out.size() > 48) {
        out.resize(48);
        while (!out.empty() && (out.back() == '_' || out.back() == '.')) {
            out.pop_back();
        }
    }

    if (out.empty()) {
        out = "Clip";
    }

    std::string upper = out;
    for (char& c : upper) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    if (IsWindowsReservedName(upper)) {
        out = "Clip_" + out;
    }
    return out;
}

std::string FormatTimestampNow() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_local{};
    localtime_s(&tm_local, &t);

    char buf[32]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "%04d%02d%02d_%02d%02d%02d",
        tm_local.tm_year + 1900,
        tm_local.tm_mon + 1,
        tm_local.tm_mday,
        tm_local.tm_hour,
        tm_local.tm_min,
        tm_local.tm_sec);
    return std::string(buf);
}

std::filesystem::path ResolveSaveDirectory(const std::string& configured_folder) {
    std::string folder = configured_folder.empty() ? GetDefaultSaveFolder() : configured_folder;
    std::filesystem::path dir(Utf8ToWide(folder));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path BuildUniqueClipBasePath(
    const std::filesystem::path& dir,
    const std::string& game_name) {
    const std::string prefix = SanitizeFilenamePrefix(game_name);
    const std::string ts = FormatTimestampNow();
    const std::string stem_base = prefix + "_" + ts;

    std::error_code ec;
    for (int suffix = 0; suffix < 1000; ++suffix) {
        std::string stem = stem_base;
        if (suffix > 0) {
            stem += "_" + std::to_string(suffix);
        }
        std::filesystem::path candidate_base = dir / Utf8ToWide(stem);
        std::filesystem::path mp4_path = candidate_base;
        mp4_path.replace_extension(L".mp4");
        std::filesystem::path json_path = candidate_base;
        json_path.replace_extension(L".json");
        if (!std::filesystem::exists(mp4_path, ec) && !std::filesystem::exists(json_path, ec)) {
            return candidate_base;
        }
    }
    return dir / Utf8ToWide(stem_base + "_" + std::to_string(GetTickCount64()));
}

HealthLevel ComputeHealthBadge(uint64_t dropped_frames) {
    if (dropped_frames == 0) {
        return HealthLevel::Green;
    }
    if (dropped_frames <= 10) {
        return HealthLevel::Amber;
    }
    return HealthLevel::Red;
}

bool WriteSidecarJson(const std::filesystem::path& json_path, const ClipMeta& meta) {
    nlohmann::json j;
    j["id"] = meta.id;
    j["game_name"] = meta.game_name;
    j["created_unix_time"] = meta.created_unix_time;
    j["duration_seconds"] = meta.duration_seconds;
    j["file_size_bytes"] = meta.file_size_bytes;
    j["width"] = meta.width;
    j["height"] = meta.height;
    j["fps"] = meta.fps;
    j["dropped_frames"] = meta.dropped_frames;
    j["health_badge"] = static_cast<int>(meta.health_badge);
    j["is_instant_replay"] = meta.is_instant_replay;

    std::ofstream ofs(json_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    const std::string serialized = j.dump(2);
    ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    return ofs.good();
}

int64_t FileTimeToUnixSeconds(const std::filesystem::file_time_type& ft) {
    const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    return static_cast<int64_t>(std::chrono::system_clock::to_time_t(sctp));
}

bool ParseStemFallback(const std::string& stem, std::string& out_game, int64_t& out_unix_time) {
    // Expected pattern: <GameName>_YYYYMMDD_HHMMSS (with optional _N collision suffix)
    out_game = stem;
    out_unix_time = 0;

    if (stem.size() < 16) {
        return false;
    }

    auto try_parse_at = [&](size_t pos) -> bool {
        if (pos == 0 || pos + 15 > stem.size()) {
            return false;
        }
        if (stem[pos - 1] != '_' || stem[pos + 8] != '_') {
            return false;
        }
        for (size_t i = 0; i < 15; ++i) {
            if (i == 8) {
                continue;
            }
            if (!std::isdigit(static_cast<unsigned char>(stem[pos + i]))) {
                return false;
            }
        }
        std::tm tm_val{};
        tm_val.tm_year = std::stoi(stem.substr(pos, 4)) - 1900;
        tm_val.tm_mon = std::stoi(stem.substr(pos + 4, 2)) - 1;
        tm_val.tm_mday = std::stoi(stem.substr(pos + 6, 2));
        tm_val.tm_hour = std::stoi(stem.substr(pos + 9, 2));
        tm_val.tm_min = std::stoi(stem.substr(pos + 11, 2));
        tm_val.tm_sec = std::stoi(stem.substr(pos + 13, 2));
        tm_val.tm_isdst = -1;
        const std::time_t t = std::mktime(&tm_val);
        if (t == static_cast<std::time_t>(-1)) {
            return false;
        }
        out_game = stem.substr(0, pos - 1);
        out_unix_time = static_cast<int64_t>(t);
        return true;
    };

    if (stem.size() >= 16 && try_parse_at(stem.size() - 15)) {
        return true;
    }
    const size_t last_underscore = stem.rfind('_');
    if (last_underscore != std::string::npos && last_underscore >= 16) {
        if (try_parse_at(last_underscore - 15)) {
            return true;
        }
    }
    return false;
}

void ProbeMp4MetadataFallback(const std::string& mp4_path_utf8, ClipMeta& meta) {
    AVFormatContext* in_fmt = nullptr;
    if (avformat_open_input(&in_fmt, mp4_path_utf8.c_str(), nullptr, nullptr) != 0 || !in_fmt) {
        return;
    }
    if (avformat_find_stream_info(in_fmt, nullptr) >= 0) {
        if (meta.duration_seconds <= 0.0 && in_fmt->duration != AV_NOPTS_VALUE && in_fmt->duration > 0) {
            meta.duration_seconds = static_cast<double>(in_fmt->duration) / static_cast<double>(AV_TIME_BASE);
        }
        for (unsigned int i = 0; i < in_fmt->nb_streams; ++i) {
            const AVStream* st = in_fmt->streams[i];
            if (st && st->codecpar && st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                if (meta.width == 0 && st->codecpar->width > 0) {
                    meta.width = static_cast<uint32_t>(st->codecpar->width);
                }
                if (meta.height == 0 && st->codecpar->height > 0) {
                    meta.height = static_cast<uint32_t>(st->codecpar->height);
                }
                if (meta.fps == 0 && st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0) {
                    meta.fps = static_cast<uint32_t>(
                        (st->avg_frame_rate.num + st->avg_frame_rate.den / 2) / st->avg_frame_rate.den);
                }
                if (meta.duration_seconds <= 0.0 && st->duration != AV_NOPTS_VALUE && st->duration > 0 &&
                    st->time_base.den > 0) {
                    meta.duration_seconds =
                        static_cast<double>(st->duration) * av_q2d(st->time_base);
                }
                break;
            }
        }
    }
    avformat_close_input(&in_fmt);
}

// Generate a 320x180 JPEG thumbnail from the first AV1 keyframe packet.
// Returns false gracefully on dummy/un-decodable packets without failing the clip save.
bool GenerateThumbnailFromKeyframe(
    const std::vector<uint8_t>& keyframe_bytes,
    const std::vector<uint8_t>& av1_sequence_header,
    const std::filesystem::path& jpg_path) {
    if (keyframe_bytes.empty()) {
        return false;
    }

    const AVCodec* dec = avcodec_find_decoder_by_name("libdav1d");
    if (!dec) {
        dec = avcodec_find_decoder(AV_CODEC_ID_AV1);
    }
    if (!dec) {
        return false;
    }

    AVCodecContext* dec_ctx = avcodec_alloc_context3(dec);
    if (!dec_ctx) {
        return false;
    }

    AVPacket* in_pkt = av_packet_alloc();
    AVFrame* dec_frame = av_frame_alloc();
    AVFrame* scaled_frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    AVCodecContext* enc_ctx = nullptr;
    AVPacket* jpg_pkt = av_packet_alloc();

    auto cleanup = [&]() {
        if (jpg_pkt) av_packet_free(&jpg_pkt);
        if (enc_ctx) avcodec_free_context(&enc_ctx);
        if (sws) sws_freeContext(sws);
        if (scaled_frame) av_frame_free(&scaled_frame);
        if (dec_frame) av_frame_free(&dec_frame);
        if (in_pkt) av_packet_free(&in_pkt);
        if (dec_ctx) avcodec_free_context(&dec_ctx);
    };

    if (!in_pkt || !dec_frame || !scaled_frame || !jpg_pkt) {
        cleanup();
        return false;
    }

    if (!av1_sequence_header.empty()) {
        dec_ctx->extradata = static_cast<uint8_t*>(
            av_mallocz(av1_sequence_header.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (dec_ctx->extradata) {
            std::memcpy(dec_ctx->extradata, av1_sequence_header.data(), av1_sequence_header.size());
            dec_ctx->extradata_size = static_cast<int>(av1_sequence_header.size());
        }
    }

    if (avcodec_open2(dec_ctx, dec, nullptr) < 0) {
        cleanup();
        return false;
    }

    if (av_new_packet(in_pkt, static_cast<int>(keyframe_bytes.size())) < 0) {
        cleanup();
        return false;
    }
    std::memcpy(in_pkt->data, keyframe_bytes.data(), keyframe_bytes.size());

    int ret = avcodec_send_packet(dec_ctx, in_pkt);
    if (ret < 0) {
        cleanup();
        return false;
    }

    ret = avcodec_receive_frame(dec_ctx, dec_frame);
    if (ret == AVERROR(EAGAIN)) {
        // Flush decoder so single-keyframe input outputs its frame.
        if (avcodec_send_packet(dec_ctx, nullptr) >= 0) {
            ret = avcodec_receive_frame(dec_ctx, dec_frame);
        }
    }
    if (ret < 0 || dec_frame->width <= 0 || dec_frame->height <= 0) {
        cleanup();
        return false;
    }

    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!enc) {
        cleanup();
        return false;
    }

    auto try_encode_jpeg = [&](AVPixelFormat target_fmt) -> bool {
        if (enc_ctx) {
            avcodec_free_context(&enc_ctx);
        }
        enc_ctx = avcodec_alloc_context3(enc);
        if (!enc_ctx) {
            return false;
        }
        enc_ctx->width = kThumbnailWidth;
        enc_ctx->height = kThumbnailHeight;
        enc_ctx->pix_fmt = target_fmt;
        enc_ctx->color_range = AVCOL_RANGE_JPEG;
        enc_ctx->time_base = AVRational{1, 25};
        enc_ctx->flags |= AV_CODEC_FLAG_QSCALE;
        enc_ctx->global_quality = 3 * FF_QP2LAMBDA;

        if (avcodec_open2(enc_ctx, enc, nullptr) < 0) {
            return false;
        }

        if (sws) {
            sws_freeContext(sws);
            sws = nullptr;
        }
        sws = sws_getContext(
            dec_frame->width,
            dec_frame->height,
            static_cast<AVPixelFormat>(dec_frame->format),
            kThumbnailWidth,
            kThumbnailHeight,
            target_fmt,
            SWS_BILINEAR,
            nullptr,
            nullptr,
            nullptr);
        if (!sws) {
            return false;
        }

        av_frame_unref(scaled_frame);
        scaled_frame->format = target_fmt;
        scaled_frame->width = kThumbnailWidth;
        scaled_frame->height = kThumbnailHeight;
        scaled_frame->color_range = AVCOL_RANGE_JPEG;
        if (av_frame_get_buffer(scaled_frame, 32) < 0) {
            return false;
        }

        sws_scale(
            sws,
            dec_frame->data,
            dec_frame->linesize,
            0,
            dec_frame->height,
            scaled_frame->data,
            scaled_frame->linesize);

        scaled_frame->pts = 0;
        if (avcodec_send_frame(enc_ctx, scaled_frame) < 0) {
            return false;
        }
        int eret = avcodec_receive_packet(enc_ctx, jpg_pkt);
        if (eret == AVERROR(EAGAIN)) {
            if (avcodec_send_frame(enc_ctx, nullptr) >= 0) {
                eret = avcodec_receive_packet(enc_ctx, jpg_pkt);
            }
        }
        return eret >= 0 && jpg_pkt->size > 0;
    };

    bool encoded = try_encode_jpeg(AV_PIX_FMT_YUVJ420P);
    if (!encoded) {
        encoded = try_encode_jpeg(AV_PIX_FMT_YUV420P);
    }
    if (!encoded) {
        cleanup();
        return false;
    }

    std::ofstream ofs(jpg_path, std::ios::binary | std::ios::trunc);
    const bool written = ofs.is_open() &&
                         ofs.write(reinterpret_cast<const char*>(jpg_pkt->data), jpg_pkt->size).good();
    ofs.close();

    cleanup();
    return written;
}

class Mp4MuxerSession {
public:
    Mp4MuxerSession() = default;
    ~Mp4MuxerSession() {
        CloseAndFree(false);
    }

    Mp4MuxerSession(const Mp4MuxerSession&) = delete;
    Mp4MuxerSession& operator=(const Mp4MuxerSession&) = delete;

    bool OpenFile(
        const std::string& mp4_path_utf8,
        const VideoStreamInfo& vinfo,
        const AudioStreamInfo& ainfo,
        bool write_header_now,
        std::string& out_error) {
        mp4_path_utf8_ = mp4_path_utf8;
        video_info_ = vinfo;
        audio_info_ = ainfo;

        int ret = avformat_alloc_output_context2(&fmt_, nullptr, "mp4", mp4_path_utf8_.c_str());
        if (ret < 0 || !fmt_) {
            out_error = "Failed to allocate MP4 muxer context: " + FfmpegErrorString(ret);
            return false;
        }

        // Stream 0: Video AV1
        AVStream* vst = avformat_new_stream(fmt_, nullptr);
        if (!vst) {
            out_error = "Failed to allocate video stream.";
            CloseAndFree(false);
            return false;
        }
        vst->id = 0;
        vst->time_base = AVRational{1, 90000};
        const int fps = static_cast<int>(vinfo.fps > 0 ? vinfo.fps : 60);
        vst->avg_frame_rate = AVRational{fps, 1};
        vst->r_frame_rate = vst->avg_frame_rate;
        vst->disposition |= AV_DISPOSITION_DEFAULT;

        AVCodecParameters* vpar = vst->codecpar;
        vpar->codec_type = AVMEDIA_TYPE_VIDEO;
        vpar->codec_id = AV_CODEC_ID_AV1;
        vpar->width = static_cast<int>(vinfo.width > 0 ? vinfo.width : 1920);
        vpar->height = static_cast<int>(vinfo.height > 0 ? vinfo.height : 1080);
        vpar->format = AV_PIX_FMT_YUV420P;
        vpar->bit_rate = static_cast<int64_t>(vinfo.bitrate_kbps > 0 ? vinfo.bitrate_kbps : 20000) * 1000LL;
        CopyExtradata(vpar, vinfo.av1_sequence_header);

        // Streams 1..4: AAC 48 kHz Stereo (Mix=Default, Game, Voice, Mic)
        static constexpr const char* kTrackTitles[4] = {
            "Mix (All Audio)",
            "Game",
            "Voice Chat",
            "Microphone"
        };
        const int sample_rate = ainfo.sample_rate > 0 ? ainfo.sample_rate : static_cast<int>(kDefaultSampleRate);
        const int channels = ainfo.channels > 0 ? ainfo.channels : static_cast<int>(kDefaultAudioChannels);
        const int64_t audio_bitrate = ainfo.bitrate_bps > 0 ? ainfo.bitrate_bps : 192000;

        for (int i = 0; i < 4; ++i) {
            AVStream* ast = avformat_new_stream(fmt_, nullptr);
            if (!ast) {
                out_error = "Failed to allocate audio stream.";
                CloseAndFree(false);
                return false;
            }
            ast->id = i + 1;
            ast->time_base = AVRational{1, sample_rate};
            if (i == 0) {
                ast->disposition |= AV_DISPOSITION_DEFAULT;
            } else {
                ast->disposition &= ~AV_DISPOSITION_DEFAULT;
            }
            av_dict_set(&ast->metadata, "title", kTrackTitles[i], 0);

            AVCodecParameters* apar = ast->codecpar;
            apar->codec_type = AVMEDIA_TYPE_AUDIO;
            apar->codec_id = AV_CODEC_ID_AAC;
            apar->sample_rate = sample_rate;
            apar->bit_rate = audio_bitrate;
            av_channel_layout_default(&apar->ch_layout, channels);

            if (!ainfo.aac_extradata.empty()) {
                CopyExtradata(apar, ainfo.aac_extradata);
            } else {
                std::vector<uint8_t> fallback(std::begin(kFallbackAacExtradata), std::end(kFallbackAacExtradata));
                CopyExtradata(apar, fallback);
            }
        }

        if (!(fmt_->oformat->flags & AVFMT_NOFILE)) {
            ret = avio_open(&fmt_->pb, mp4_path_utf8_.c_str(), AVIO_FLAG_WRITE);
            if (ret < 0) {
                out_error = "Failed to open output MP4 file: " + FfmpegErrorString(ret);
                CloseAndFree(false);
                return false;
            }
        }

        pkt_ = av_packet_alloc();
        if (!pkt_) {
            out_error = "Failed to allocate AVPacket.";
            CloseAndFree(false);
            return false;
        }

        last_dts_.fill(-1);

        if (write_header_now) {
            return EnsureHeaderWritten(out_error);
        }
        return true;
    }

    void UpdateStreamExtradataIfHeaderNotWritten(
        const VideoStreamInfo& vinfo,
        const AudioStreamInfo& ainfo) {
        if (!fmt_ || header_written_) {
            return;
        }
        if (vinfo.width > 0 && vinfo.height > 0 && fmt_->nb_streams >= 1) {
            video_info_ = vinfo;
            AVStream* vst = fmt_->streams[0];
            vst->codecpar->width = static_cast<int>(vinfo.width);
            vst->codecpar->height = static_cast<int>(vinfo.height);
            vst->codecpar->bit_rate =
                static_cast<int64_t>(vinfo.bitrate_kbps > 0 ? vinfo.bitrate_kbps : 20000) * 1000LL;
            const int fps = static_cast<int>(vinfo.fps > 0 ? vinfo.fps : 60);
            vst->avg_frame_rate = AVRational{fps, 1};
            vst->r_frame_rate = vst->avg_frame_rate;
            if (!vinfo.av1_sequence_header.empty()) {
                av_freep(&vst->codecpar->extradata);
                vst->codecpar->extradata_size = 0;
                CopyExtradata(vst->codecpar, vinfo.av1_sequence_header);
            }
        }
        if (!ainfo.aac_extradata.empty() && fmt_->nb_streams >= 5) {
            audio_info_ = ainfo;
            for (unsigned int i = 1; i < 5; ++i) {
                AVStream* ast = fmt_->streams[i];
                av_freep(&ast->codecpar->extradata);
                ast->codecpar->extradata_size = 0;
                CopyExtradata(ast->codecpar, ainfo.aac_extradata);
            }
        }
    }

    bool WritePacket(const EncodedPacket& epkt, std::string& out_error) {
        if (!fmt_ || !pkt_) {
            out_error = "Muxer session is not open.";
            return false;
        }

        if (!seen_first_keyframe_) {
            if (epkt.kind != PacketKind::VideoAV1 || !epkt.is_keyframe) {
                return true; // Wait until the first video keyframe arrives
            }
            seen_first_keyframe_ = true;
            base_pts_us_ = epkt.pts_us;
            first_keyframe_bytes_ = epkt.data;

            if (!header_written_) {
                if (!EnsureHeaderWritten(out_error)) {
                    return false;
                }
            }
        }

        const int stream_idx = StreamIndexForPacketKind(epkt.kind);
        if (stream_idx < 0 || static_cast<unsigned int>(stream_idx) >= fmt_->nb_streams) {
            return true;
        }

        if (epkt.data.empty()) {
            return true;
        }

        if (IsAudioPacket(epkt.kind) && epkt.pts_us + kMaxAudioLeadBeforeFirstKeyframeUs < base_pts_us_) {
            return true; // Skip audio far older than first video keyframe
        }

        AVStream* st = fmt_->streams[stream_idx];

        const int64_t raw_dts_us = (epkt.dts_us == 0 && epkt.pts_us != 0) ? epkt.pts_us : epkt.dts_us;
        const int64_t rel_pts_us = std::max<int64_t>(0, epkt.pts_us - base_pts_us_);
        const int64_t rel_dts_us = std::max<int64_t>(0, raw_dts_us - base_pts_us_);

        constexpr AVRational kMicrosecondBase{1, 1000000};
        int64_t pts = av_rescale_q(rel_pts_us, kMicrosecondBase, st->time_base);
        int64_t dts = av_rescale_q(rel_dts_us, kMicrosecondBase, st->time_base);
        int64_t dur = epkt.duration_us > 0
                          ? av_rescale_q(epkt.duration_us, kMicrosecondBase, st->time_base)
                          : 0;

        if (dts < 0) dts = 0;
        if (pts < 0) pts = 0;
        if (dts <= last_dts_[stream_idx]) {
            dts = last_dts_[stream_idx] + 1;
        }
        if (pts < dts) {
            pts = dts;
        }
        last_dts_[stream_idx] = dts;

        const int64_t pkt_end_us = rel_pts_us + std::max<int64_t>(0, epkt.duration_us);
        if (pkt_end_us > max_rel_end_us_) {
            max_rel_end_us_ = pkt_end_us;
        }

        av_packet_unref(pkt_);
        if (av_new_packet(pkt_, static_cast<int>(epkt.data.size())) < 0) {
            out_error = "Out of memory allocating AVPacket payload.";
            return false;
        }
        std::memcpy(pkt_->data, epkt.data.data(), epkt.data.size());
        pkt_->stream_index = stream_idx;
        pkt_->pts = pts;
        pkt_->dts = dts;
        pkt_->duration = dur;
        if ((epkt.kind == PacketKind::VideoAV1 && epkt.is_keyframe) || IsAudioPacket(epkt.kind)) {
            pkt_->flags |= AV_PKT_FLAG_KEY;
        }

        const int ret = av_interleaved_write_frame(fmt_, pkt_);
        av_packet_unref(pkt_);
        if (ret < 0) {
            out_error = "Failed writing muxed frame: " + FfmpegErrorString(ret);
            return false;
        }

        ++packets_written_;
        return true;
    }

    bool Finalize(std::string& out_error) {
        if (!fmt_) {
            out_error = "Muxer context not initialized.";
            return false;
        }
        if (!seen_first_keyframe_ || packets_written_ == 0) {
            AbortAndRemove();
            out_error = "No video keyframe packets were available to save.";
            return false;
        }
        if (!header_written_) {
            if (!EnsureHeaderWritten(out_error)) {
                AbortAndRemove();
                return false;
            }
        }

        const int ret = av_write_trailer(fmt_);
        CloseAndFree(true);
        if (ret < 0) {
            out_error = "Failed finalizing MP4 trailer: " + FfmpegErrorString(ret);
            return false;
        }
        return true;
    }

    void AbortAndRemove() {
        CloseAndFree(false);
        if (!mp4_path_utf8_.empty()) {
            std::error_code ec;
            std::filesystem::remove(Utf8ToWide(mp4_path_utf8_), ec);
        }
    }

    bool HasSeenFirstKeyframe() const {
        return seen_first_keyframe_;
    }

    const std::vector<uint8_t>& FirstKeyframeBytes() const {
        return first_keyframe_bytes_;
    }

    const VideoStreamInfo& GetVideoInfo() const {
        return video_info_;
    }

    double GetDurationSeconds() const {
        if (max_rel_end_us_ <= 0) {
            const uint32_t fps = video_info_.fps > 0 ? video_info_.fps : 60;
            return packets_written_ > 0 ? (1.0 / static_cast<double>(fps)) : 0.0;
        }
        return static_cast<double>(max_rel_end_us_) / 1000000.0;
    }

private:
    bool EnsureHeaderWritten(std::string& out_error) {
        if (header_written_) {
            return true;
        }
        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
        const int ret = avformat_write_header(fmt_, &opts);
        av_dict_free(&opts);
        if (ret < 0) {
            out_error = "avformat_write_header failed: " + FfmpegErrorString(ret);
            return false;
        }
        header_written_ = true;
        return true;
    }

    static void CopyExtradata(AVCodecParameters* par, const std::vector<uint8_t>& bytes) {
        if (!par || bytes.empty()) {
            return;
        }
        par->extradata = static_cast<uint8_t*>(
            av_mallocz(bytes.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (par->extradata) {
            std::memcpy(par->extradata, bytes.data(), bytes.size());
            par->extradata_size = static_cast<int>(bytes.size());
        }
    }

    void CloseAndFree(bool /*trailer_written*/) {
        if (pkt_) {
            av_packet_free(&pkt_);
        }
        if (fmt_) {
            if (fmt_->oformat && !(fmt_->oformat->flags & AVFMT_NOFILE) && fmt_->pb) {
                avio_closep(&fmt_->pb);
            }
            avformat_free_context(fmt_);
            fmt_ = nullptr;
        }
        header_written_ = false;
    }

    std::string mp4_path_utf8_;
    VideoStreamInfo video_info_;
    AudioStreamInfo audio_info_;
    AVFormatContext* fmt_ = nullptr;
    AVPacket* pkt_ = nullptr;
    bool header_written_ = false;
    bool seen_first_keyframe_ = false;
    int64_t base_pts_us_ = 0;
    int64_t max_rel_end_us_ = 0;
    uint64_t packets_written_ = 0;
    std::array<int64_t, 5> last_dts_{};
    std::vector<uint8_t> first_keyframe_bytes_;
};

struct GopBucket {
    uint64_t gop_id = 0;
    int64_t start_pts_us = 0;
    int64_t end_pts_us = 0;
    uint64_t total_bytes = 0;
    std::vector<std::shared_ptr<const EncodedPacket>> packets;
};

struct SaveJob {
    std::string game_name;
    uint64_t dropped_frames = 0;
    AppConfig config;
    VideoStreamInfo video_info;
    AudioStreamInfo audio_info;
    std::vector<std::shared_ptr<const EncodedPacket>> packets;
    RingBufferMuxer::SaveCompleteCallback callback;
};

struct ManualJobState {
    std::string game_name;
    std::filesystem::path clip_base_path;
    std::filesystem::path mp4_path;
    AppConfig config;
    VideoStreamInfo video_info;
    AudioStreamInfo audio_info;
    RingBufferMuxer::SaveCompleteCallback callback;
    Mp4MuxerSession muxer;
    bool disk_write_failed = false;
    std::string write_error;
};

SaveResult FinalizeClipArtifacts(
    const std::filesystem::path& clip_base_path,
    const std::filesystem::path& mp4_path,
    const std::string& game_name,
    const VideoStreamInfo& vinfo,
    const std::vector<uint8_t>& first_keyframe_bytes,
    double duration_seconds,
    uint64_t dropped_frames,
    bool is_instant_replay) {
    SaveResult result;
    std::error_code ec;

    ClipMeta meta;
    meta.id = WideToUtf8(clip_base_path.filename().wstring());
    meta.file_path = WideToUtf8(mp4_path.wstring());
    meta.game_name = game_name.empty() ? "Clip" : StripExeSuffix(game_name);
    meta.created_unix_time = static_cast<int64_t>(
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    meta.duration_seconds = duration_seconds;
    meta.file_size_bytes = std::filesystem::exists(mp4_path, ec) ? std::filesystem::file_size(mp4_path, ec) : 0;
    meta.width = vinfo.width;
    meta.height = vinfo.height;
    meta.fps = vinfo.fps;
    meta.dropped_frames = dropped_frames;
    meta.health_badge = ComputeHealthBadge(dropped_frames);
    meta.is_instant_replay = is_instant_replay;

    std::filesystem::path jpg_path = clip_base_path;
    jpg_path.replace_extension(L".jpg");
    if (GenerateThumbnailFromKeyframe(first_keyframe_bytes, vinfo.av1_sequence_header, jpg_path)) {
        meta.thumbnail_path = WideToUtf8(jpg_path.wstring());
    }

    std::filesystem::path json_path = clip_base_path;
    json_path.replace_extension(L".json");
    WriteSidecarJson(json_path, meta);

    result.ok = true;
    result.meta = std::move(meta);
    return result;
}

} // namespace

struct RingBufferMuxer::Impl {
    // Buffer & configuration state
    mutable std::mutex buffer_mutex_;
    AppConfig config_;
    VideoStreamInfo video_info_;
    AudioStreamInfo audio_info_;
    SaveCompleteCallback on_save_complete_;
    uint64_t dynamic_ram_cap_bytes_ = 0;

    std::deque<GopBucket> gops_;
    std::deque<std::shared_ptr<const EncodedPacket>> pending_pre_keyframe_audio_;
    uint64_t pending_audio_bytes_ = 0;
    uint64_t buffered_bytes_ = 0;
    uint64_t next_gop_id_ = 0;

    // Background Instant Replay writer state
    std::mutex save_mutex_;
    std::condition_variable save_cv_;
    std::deque<SaveJob> save_queue_;
    bool stop_save_worker_ = false;
    std::thread save_thread_;

    // Manual recording state
    std::atomic<bool> manual_active_{false};
    std::mutex manual_mutex_;
    std::condition_variable manual_cv_;
    std::deque<std::shared_ptr<const EncodedPacket>> manual_queue_;
    bool manual_stop_requested_ = false;
    std::unique_ptr<ManualJobState> manual_session_;
    std::thread manual_thread_;

    void StartSaveWorkerIfNeeded() {
        std::lock_guard<std::mutex> lock(save_mutex_);
        if (!save_thread_.joinable()) {
            stop_save_worker_ = false;
            save_thread_ = std::thread([this]() { SaveWorkerLoop(); });
        }
    }

    void StopSaveWorker() {
        {
            std::lock_guard<std::mutex> lock(save_mutex_);
            stop_save_worker_ = true;
        }
        save_cv_.notify_all();
        if (save_thread_.joinable()) {
            save_thread_.join();
        }
    }

    double GetBufferedDurationSecondsUnlocked() const {
        if (gops_.empty()) {
            return 0.0;
        }
        const int64_t start_us = gops_.front().start_pts_us;
        const int64_t end_us = gops_.back().end_pts_us;
        int64_t span_us = std::max<int64_t>(0, end_us - start_us);

        // Include a 1-frame tail estimate if the trailing packet had duration_us == 0
        if (!gops_.back().packets.empty()) {
            const auto& last_pkt = gops_.back().packets.back();
            if (last_pkt->duration_us <= 0) {
                const uint32_t fps = video_info_.fps > 0 ? video_info_.fps : 60;
                span_us += 1000000LL / static_cast<int64_t>(fps);
            }
        }
        return static_cast<double>(span_us) / 1000000.0;
    }

    void PopFrontGopUnlocked() {
        if (gops_.empty()) {
            return;
        }
        const uint64_t bytes = gops_.front().total_bytes;
        buffered_bytes_ = (buffered_bytes_ >= bytes) ? (buffered_bytes_ - bytes) : 0;
        gops_.pop_front();
    }

    void EvictIfNeededUnlocked() {
        const int clamped_minutes = std::clamp(config_.replay_minutes, kMinReplayMinutes, kMaxReplayMinutes);
        const double max_duration_sec = static_cast<double>(clamped_minutes) * 60.0;

        // 1. Hard safety ceiling
        while (gops_.size() > kHardMaxGopCount ||
               (gops_.size() > 1 && buffered_bytes_ > kHardMaxRamBytes)) {
            PopFrontGopUnlocked();
        }

        // 2. Replay duration ceiling (always keep at least the latest GOP while active)
        while (gops_.size() > 1 && GetBufferedDurationSecondsUnlocked() > max_duration_sec) {
            PopFrontGopUnlocked();
        }

        // 3. Dynamic RAM cap ceiling (when cap > 0)
        if (dynamic_ram_cap_bytes_ > 0) {
            while (gops_.size() > 1 && buffered_bytes_ > dynamic_ram_cap_bytes_) {
                PopFrontGopUnlocked();
            }
        }
    }

    void PushToRingBuffer(const std::shared_ptr<const EncodedPacket>& pkt, uint64_t raw_gop_id) {
        std::lock_guard<std::mutex> lock(buffer_mutex_);

        // If Instant Replay is disabled while only Manual Recording is running, avoid buffering RAM.
        if (!config_.instant_replay_enabled && manual_active_.load(std::memory_order_acquire)) {
            return;
        }

        const uint64_t pkt_bytes = static_cast<uint64_t>(pkt->data.size());

        if (pkt->kind == PacketKind::VideoAV1) {
            if (pkt->is_keyframe) {
                uint64_t assigned_gop_id = next_gop_id_ + 1;
                if (raw_gop_id != 0 && (gops_.empty() || raw_gop_id != gops_.back().gop_id)) {
                    assigned_gop_id = raw_gop_id;
                }
                next_gop_id_ = std::max(next_gop_id_, assigned_gop_id);

                // Ensure the stored packet carries the assigned gop_id if it started as 0
                std::shared_ptr<const EncodedPacket> kf_pkt = pkt;
                if (pkt->gop_id != assigned_gop_id) {
                    auto copy = std::make_shared<EncodedPacket>(*pkt);
                    copy->gop_id = assigned_gop_id;
                    kf_pkt = std::move(copy);
                }

                GopBucket bucket;
                bucket.gop_id = assigned_gop_id;
                bucket.start_pts_us = kf_pkt->pts_us;
                bucket.end_pts_us = kf_pkt->pts_us + std::max<int64_t>(0, kf_pkt->duration_us);
                bucket.total_bytes = pkt_bytes;
                bucket.packets.push_back(kf_pkt);
                buffered_bytes_ += pkt_bytes;

                // Attach any buffered pre-keyframe audio close to this first keyframe
                if (gops_.empty() && !pending_pre_keyframe_audio_.empty()) {
                    for (const auto& apkt : pending_pre_keyframe_audio_) {
                        if (apkt->pts_us + kMaxAudioLeadBeforeFirstKeyframeUs >= bucket.start_pts_us) {
                            const uint64_t abytes = static_cast<uint64_t>(apkt->data.size());
                            bucket.packets.push_back(apkt);
                            bucket.total_bytes += abytes;
                            buffered_bytes_ += abytes;
                            const int64_t apkt_end = apkt->pts_us + std::max<int64_t>(0, apkt->duration_us);
                            bucket.end_pts_us = std::max(bucket.end_pts_us, apkt_end);
                        }
                    }
                    pending_pre_keyframe_audio_.clear();
                    pending_audio_bytes_ = 0;
                }

                gops_.push_back(std::move(bucket));
                EvictIfNeededUnlocked();
            } else {
                if (gops_.empty()) {
                    return; // Wait for first keyframe before buffering P/B frames
                }
                GopBucket& current = gops_.back();
                std::shared_ptr<const EncodedPacket> vpkt = pkt;
                if (pkt->gop_id != current.gop_id) {
                    auto copy = std::make_shared<EncodedPacket>(*pkt);
                    copy->gop_id = current.gop_id;
                    vpkt = std::move(copy);
                }
                current.packets.push_back(vpkt);
                current.total_bytes += pkt_bytes;
                current.end_pts_us = std::max(
                    current.end_pts_us,
                    vpkt->pts_us + std::max<int64_t>(0, vpkt->duration_us));
                buffered_bytes_ += pkt_bytes;
                EvictIfNeededUnlocked();
            }
            return;
        }

        // Audio packet
        if (!IsAudioPacket(pkt->kind)) {
            return;
        }

        if (gops_.empty()) {
            pending_pre_keyframe_audio_.push_back(pkt);
            pending_audio_bytes_ += pkt_bytes;
            while (pending_pre_keyframe_audio_.size() > kMaxPendingPreKeyframeAudioPackets ||
                   pending_audio_bytes_ > kMaxPendingPreKeyframeAudioBytes) {
                const uint64_t oldest_bytes = static_cast<uint64_t>(
                    pending_pre_keyframe_audio_.front()->data.size());
                pending_audio_bytes_ =
                    (pending_audio_bytes_ >= oldest_bytes) ? (pending_audio_bytes_ - oldest_bytes) : 0;
                pending_pre_keyframe_audio_.pop_front();
            }
            return;
        }

        // Match to the latest GOP bucket whose start_pts_us <= pkt->pts_us (usually gops_.back())
        GopBucket* target = &gops_.back();
        for (auto it = gops_.rbegin(); it != gops_.rend(); ++it) {
            if (it->start_pts_us <= pkt->pts_us) {
                target = &(*it);
                break;
            }
            if (std::next(it) == gops_.rend()) {
                // Slightly earlier than oldest GOP start; attach to oldest GOP if close
                if (pkt->pts_us + kMaxAudioLeadBeforeFirstKeyframeUs >= it->start_pts_us) {
                    target = &(*it);
                } else {
                    return;
                }
            }
        }

        target->packets.push_back(pkt);
        target->total_bytes += pkt_bytes;
        target->end_pts_us = std::max(
            target->end_pts_us,
            pkt->pts_us + std::max<int64_t>(0, pkt->duration_us));
        buffered_bytes_ += pkt_bytes;
        EvictIfNeededUnlocked();
    }

    void SaveWorkerLoop() {
        while (true) {
            SaveJob job;
            {
                std::unique_lock<std::mutex> lock(save_mutex_);
                save_cv_.wait(lock, [this]() {
                    return stop_save_worker_ || !save_queue_.empty();
                });
                if (stop_save_worker_ && save_queue_.empty()) {
                    return;
                }
                job = std::move(save_queue_.front());
                save_queue_.pop_front();
            }

            SaveResult res = ExecuteInstantReplayJob(job);
            job.packets.clear();
            job.packets.shrink_to_fit();
            if (job.callback) {
                job.callback(res);
            }
        }
    }

    SaveResult ExecuteInstantReplayJob(const SaveJob& job) {
        SaveResult res;
        if (job.packets.empty()) {
            res.error = "Instant Replay buffer is empty.";
            return res;
        }

        const std::filesystem::path save_dir = ResolveSaveDirectory(job.config.save_folder);
        const uint64_t free_bytes = RingBufferMuxer::GetFreeDiskSpaceBytes(WideToUtf8(save_dir.wstring()));
        if (free_bytes < kMinReplayFreeDiskBytes) {
            res.error = "Not enough free disk space to save Instant Replay clip.";
            return res;
        }

        const std::filesystem::path base_path = BuildUniqueClipBasePath(save_dir, job.game_name);
        std::filesystem::path mp4_path = base_path;
        mp4_path.replace_extension(L".mp4");
        const std::string mp4_utf8 = WideToUtf8(mp4_path.wstring());

        Mp4MuxerSession muxer;
        std::string err;
        if (!muxer.OpenFile(mp4_utf8, job.video_info, job.audio_info, true, err)) {
            res.error = err;
            return res;
        }

        for (const auto& pkt : job.packets) {
            if (!pkt) {
                continue;
            }
            if (!muxer.WritePacket(*pkt, err)) {
                res.error = err;
                muxer.AbortAndRemove();
                return res;
            }
        }

        if (!muxer.Finalize(err)) {
            res.error = err;
            return res;
        }

        return FinalizeClipArtifacts(
            base_path,
            mp4_path,
            job.game_name,
            job.video_info,
            muxer.FirstKeyframeBytes(),
            muxer.GetDurationSeconds(),
            job.dropped_frames,
            true);
    }

    void ManualWriterLoop(ManualJobState* state) {
        while (true) {
            std::deque<std::shared_ptr<const EncodedPacket>> batch;
            bool should_stop = false;
            {
                std::unique_lock<std::mutex> lock(manual_mutex_);
                manual_cv_.wait(lock, [this]() {
                    return manual_stop_requested_ || !manual_queue_.empty();
                });
                batch.swap(manual_queue_);
                should_stop = manual_stop_requested_;
            }

            if (!state->disk_write_failed) {
                // Keep extradata updated from latest VideoStreamInfo / AudioStreamInfo until header is written
                if (!state->muxer.HasSeenFirstKeyframe()) {
                    VideoStreamInfo latest_v;
                    AudioStreamInfo latest_a;
                    {
                        std::lock_guard<std::mutex> lock(buffer_mutex_);
                        latest_v = video_info_;
                        latest_a = audio_info_;
                    }
                    state->video_info = latest_v;
                    state->audio_info = latest_a;
                    state->muxer.UpdateStreamExtradataIfHeaderNotWritten(latest_v, latest_a);
                }

                for (const auto& pkt : batch) {
                    if (!pkt) {
                        continue;
                    }
                    std::string err;
                    if (!state->muxer.WritePacket(*pkt, err)) {
                        state->disk_write_failed = true;
                        state->write_error = err;
                        break;
                    }
                }
            }

            if (should_stop) {
                break;
            }
        }
    }
};

RingBufferMuxer::RingBufferMuxer() : impl_(std::make_unique<Impl>()) {}

RingBufferMuxer::~RingBufferMuxer() {
    Shutdown();
}

bool RingBufferMuxer::Initialize(const AppConfig& config, SaveCompleteCallback on_save_complete) {
    {
        std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
        impl_->config_ = config;
        impl_->on_save_complete_ = std::move(on_save_complete);
    }
    impl_->StartSaveWorkerIfNeeded();
    return true;
}

void RingBufferMuxer::Shutdown() {
    if (!impl_) {
        return;
    }
    StopManualRecording();
    impl_->StopSaveWorker();
    ClearBuffer();
}

void RingBufferMuxer::UpdateConfig(const AppConfig& config) {
    {
        std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
        impl_->config_ = config;
        impl_->EvictIfNeededUnlocked();
    }
}

void RingBufferMuxer::UpdateVideoStreamInfo(const VideoStreamInfo& info) {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    impl_->video_info_ = info;
}

void RingBufferMuxer::UpdateAudioStreamInfo(const AudioStreamInfo& info) {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    impl_->audio_info_ = info;
}

void RingBufferMuxer::SetDynamicRamCapBytes(uint64_t max_bytes) {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    impl_->dynamic_ram_cap_bytes_ = max_bytes;
    impl_->EvictIfNeededUnlocked();
}

void RingBufferMuxer::PushPacket(EncodedPacket&& pkt) {
    const uint64_t raw_gop_id = pkt.gop_id;
    auto shared_pkt = std::make_shared<const EncodedPacket>(std::move(pkt));

    impl_->PushToRingBuffer(shared_pkt, raw_gop_id);

    if (impl_->manual_active_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lock(impl_->manual_mutex_);
            if (impl_->manual_active_.load(std::memory_order_relaxed) && !impl_->manual_stop_requested_) {
                impl_->manual_queue_.push_back(std::move(shared_pkt));
            }
        }
        impl_->manual_cv_.notify_one();
    }
}

void RingBufferMuxer::ClearBuffer() {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    impl_->gops_.clear();
    impl_->pending_pre_keyframe_audio_.clear();
    impl_->pending_audio_bytes_ = 0;
    impl_->buffered_bytes_ = 0;
}

void RingBufferMuxer::TriggerInstantReplaySave(const std::string& game_name, uint64_t dropped_frames) {
    impl_->StartSaveWorkerIfNeeded();

    std::string save_folder;
    {
        std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
        save_folder = impl_->config_.save_folder;
    }

    const std::filesystem::path save_dir = ResolveSaveDirectory(save_folder);
    const bool has_disk_space =
        (GetFreeDiskSpaceBytes(WideToUtf8(save_dir.wstring())) >= kMinReplayFreeDiskBytes);

    SaveJob job;
    job.game_name = game_name.empty() ? "Clip" : game_name;
    job.dropped_frames = dropped_frames;

    {
        std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
        job.config = impl_->config_;
        job.video_info = impl_->video_info_;
        job.audio_info = impl_->audio_info_;
        job.callback = impl_->on_save_complete_;

        if (!impl_->gops_.empty()) {
            size_t total_packets = 0;
            for (const auto& gop : impl_->gops_) {
                total_packets += gop.packets.size();
            }
            job.packets.reserve(total_packets);

            if (has_disk_space) {
                for (auto& gop : impl_->gops_) {
                    for (auto& pkt : gop.packets) {
                        job.packets.push_back(std::move(pkt));
                    }
                }
                impl_->gops_.clear();
                impl_->pending_pre_keyframe_audio_.clear();
                impl_->pending_audio_bytes_ = 0;
                impl_->buffered_bytes_ = 0;
            } else {
                // Keep the buffered footage safe in RAM if disk space is insufficient.
                for (const auto& gop : impl_->gops_) {
                    job.packets.insert(job.packets.end(), gop.packets.begin(), gop.packets.end());
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(impl_->save_mutex_);
        impl_->save_queue_.push_back(std::move(job));
    }
    impl_->save_cv_.notify_one();
}

bool RingBufferMuxer::StartManualRecording(const std::string& game_name) {
    AppConfig cfg;
    VideoStreamInfo vinfo;
    AudioStreamInfo ainfo;
    SaveCompleteCallback cb;
    {
        std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
        cfg = impl_->config_;
        vinfo = impl_->video_info_;
        ainfo = impl_->audio_info_;
        cb = impl_->on_save_complete_;
    }

    const std::filesystem::path save_dir = ResolveSaveDirectory(cfg.save_folder);
    const uint64_t free_bytes = GetFreeDiskSpaceBytes(WideToUtf8(save_dir.wstring()));
    if (free_bytes < kMinManualFreeDiskBytes) {
        return false;
    }

    std::lock_guard<std::mutex> mlock(impl_->manual_mutex_);
    if (impl_->manual_active_.load(std::memory_order_acquire) || impl_->manual_thread_.joinable()) {
        return false;
    }

    auto state = std::make_unique<ManualJobState>();
    state->game_name = game_name.empty() ? "Clip" : game_name;
    state->clip_base_path = BuildUniqueClipBasePath(save_dir, state->game_name);
    state->mp4_path = state->clip_base_path;
    state->mp4_path.replace_extension(L".mp4");
    state->config = std::move(cfg);
    state->video_info = std::move(vinfo);
    state->audio_info = std::move(ainfo);
    state->callback = std::move(cb);

    // Open the Fragmented MP4 immediately; write header right away if AV1 sequence header is already known,
    // or right when the first keyframe arrives so cold-start capture still receives the sequence header.
    const bool write_header_now = !state->video_info.av1_sequence_header.empty();
    std::string err;
    if (!state->muxer.OpenFile(
            WideToUtf8(state->mp4_path.wstring()),
            state->video_info,
            state->audio_info,
            write_header_now,
            err)) {
        return false;
    }

    impl_->manual_queue_.clear();
    impl_->manual_stop_requested_ = false;
    impl_->manual_session_ = std::move(state);
    impl_->manual_active_.store(true, std::memory_order_release);

    ManualJobState* raw_state = impl_->manual_session_.get();
    impl_->manual_thread_ = std::thread([this, raw_state]() {
        impl_->ManualWriterLoop(raw_state);
    });
    return true;
}

void RingBufferMuxer::StopManualRecording() {
    std::unique_ptr<ManualJobState> finished_state;
    std::thread writer_thread;

    {
        std::lock_guard<std::mutex> mlock(impl_->manual_mutex_);
        if (!impl_->manual_session_ && !impl_->manual_thread_.joinable()) {
            impl_->manual_active_.store(false, std::memory_order_release);
            return;
        }
        impl_->manual_stop_requested_ = true;
        impl_->manual_active_.store(false, std::memory_order_release);
        writer_thread = std::move(impl_->manual_thread_);
    }

    impl_->manual_cv_.notify_all();
    if (writer_thread.joinable()) {
        writer_thread.join();
    }

    {
        std::lock_guard<std::mutex> mlock(impl_->manual_mutex_);
        finished_state = std::move(impl_->manual_session_);
        impl_->manual_queue_.clear();
        impl_->manual_stop_requested_ = false;
    }

    if (!finished_state) {
        return;
    }

    SaveResult res;
    std::string err;
    if (!finished_state->muxer.Finalize(err)) {
        res.ok = false;
        res.error = finished_state->disk_write_failed ? finished_state->write_error : err;
    } else if (finished_state->disk_write_failed) {
        res.ok = false;
        res.error = finished_state->write_error;
    } else {
        res = FinalizeClipArtifacts(
            finished_state->clip_base_path,
            finished_state->mp4_path,
            finished_state->game_name,
            finished_state->muxer.GetVideoInfo(),
            finished_state->muxer.FirstKeyframeBytes(),
            finished_state->muxer.GetDurationSeconds(),
            0,
            false);
    }

    if (finished_state->callback) {
        finished_state->callback(res);
    }
}

bool RingBufferMuxer::IsManualRecording() const {
    return impl_->manual_active_.load(std::memory_order_acquire);
}

uint64_t RingBufferMuxer::GetBufferedBytes() const {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    return impl_->buffered_bytes_;
}

double RingBufferMuxer::GetBufferedDurationSeconds() const {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    return impl_->GetBufferedDurationSecondsUnlocked();
}

size_t RingBufferMuxer::GetBufferedGopCount() const {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    return impl_->gops_.size();
}

std::vector<EncodedPacket> RingBufferMuxer::SnapshotForTest() const {
    std::lock_guard<std::mutex> lock(impl_->buffer_mutex_);
    size_t total = 0;
    for (const auto& gop : impl_->gops_) {
        total += gop.packets.size();
    }
    std::vector<EncodedPacket> snapshot;
    snapshot.reserve(total);
    for (const auto& gop : impl_->gops_) {
        for (const auto& pkt : gop.packets) {
            if (pkt) {
                snapshot.push_back(*pkt);
            }
        }
    }
    return snapshot;
}

std::vector<ClipMeta> RingBufferMuxer::ScanClipFolder(const std::string& folder_utf8) {
    std::vector<ClipMeta> clips;
    if (folder_utf8.empty()) {
        return clips;
    }

    const std::filesystem::path dir(Utf8ToWide(folder_utf8));
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return clips;
    }

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code item_ec;
        if (!entry.is_regular_file(item_ec)) {
            continue;
        }

        std::wstring ext = entry.path().extension().wstring();
        for (wchar_t& wc : ext) {
            wc = static_cast<wchar_t>(std::towlower(wc));
        }
        if (ext != L".mp4") {
            continue;
        }

        ClipMeta meta;
        meta.file_path = WideToUtf8(entry.path().wstring());
        meta.id = WideToUtf8(entry.path().stem().wstring());
        meta.file_size_bytes = entry.file_size(item_ec);
        if (item_ec) {
            meta.file_size_bytes = 0;
        }

        std::filesystem::path jpg_path = entry.path();
        jpg_path.replace_extension(L".jpg");
        if (std::filesystem::exists(jpg_path, item_ec) && std::filesystem::file_size(jpg_path, item_ec) > 0) {
            meta.thumbnail_path = WideToUtf8(jpg_path.wstring());
        }

        bool loaded_sidecar = false;
        std::filesystem::path json_path = entry.path();
        json_path.replace_extension(L".json");
        if (std::filesystem::exists(json_path, item_ec)) {
            std::ifstream ifs(json_path, std::ios::binary);
            if (ifs.is_open()) {
                nlohmann::json j = nlohmann::json::parse(ifs, nullptr, false);
                if (!j.is_discarded() && j.is_object()) {
                    loaded_sidecar = true;
                    if (j.contains("id") && j["id"].is_string()) {
                        meta.id = j["id"].get<std::string>();
                    }
                    if (j.contains("game_name") && j["game_name"].is_string()) {
                        meta.game_name = j["game_name"].get<std::string>();
                    }
                    if (j.contains("created_unix_time") && j["created_unix_time"].is_number_integer()) {
                        meta.created_unix_time = j["created_unix_time"].get<int64_t>();
                    }
                    if (j.contains("duration_seconds") && j["duration_seconds"].is_number()) {
                        meta.duration_seconds = j["duration_seconds"].get<double>();
                    }
                    if (j.contains("width") && j["width"].is_number_unsigned()) {
                        meta.width = j["width"].get<uint32_t>();
                    }
                    if (j.contains("height") && j["height"].is_number_unsigned()) {
                        meta.height = j["height"].get<uint32_t>();
                    }
                    if (j.contains("fps") && j["fps"].is_number_unsigned()) {
                        meta.fps = j["fps"].get<uint32_t>();
                    }
                    if (j.contains("dropped_frames") && j["dropped_frames"].is_number_unsigned()) {
                        meta.dropped_frames = j["dropped_frames"].get<uint64_t>();
                    }
                    if (j.contains("health_badge") && j["health_badge"].is_number_integer()) {
                        const int lvl = std::clamp(j["health_badge"].get<int>(), 0, 2);
                        meta.health_badge = static_cast<HealthLevel>(lvl);
                    }
                    if (j.contains("is_instant_replay") && j["is_instant_replay"].is_boolean()) {
                        meta.is_instant_replay = j["is_instant_replay"].get<bool>();
                    }
                }
            }
        }

        if (!loaded_sidecar || meta.game_name.empty() || meta.created_unix_time == 0) {
            std::string parsed_game;
            int64_t parsed_time = 0;
            ParseStemFallback(meta.id, parsed_game, parsed_time);
            if (meta.game_name.empty()) {
                meta.game_name = parsed_game;
            }
            if (meta.created_unix_time == 0) {
                meta.created_unix_time = parsed_time;
            }
        }

        if (meta.created_unix_time == 0) {
            const auto ftime = entry.last_write_time(item_ec);
            if (!item_ec) {
                meta.created_unix_time = FileTimeToUnixSeconds(ftime);
            }
        }

        if (!loaded_sidecar || meta.duration_seconds <= 0.0 || meta.width == 0 || meta.height == 0) {
            ProbeMp4MetadataFallback(meta.file_path, meta);
        }

        clips.push_back(std::move(meta));
    }

    std::sort(clips.begin(), clips.end(), [](const ClipMeta& a, const ClipMeta& b) {
        if (a.created_unix_time != b.created_unix_time) {
            return a.created_unix_time > b.created_unix_time;
        }
        return a.file_path > b.file_path;
    });

    return clips;
}

bool RingBufferMuxer::DeleteClip(const ClipMeta& clip) {
    if (clip.file_path.empty()) {
        return false;
    }

    std::error_code ec;
    const std::filesystem::path mp4_path(Utf8ToWide(clip.file_path));
    bool mp4_ok = true;
    if (std::filesystem::exists(mp4_path, ec)) {
        mp4_ok = std::filesystem::remove(mp4_path, ec) && !ec;
    }

    if (!clip.thumbnail_path.empty()) {
        std::error_code thumb_ec;
        std::filesystem::remove(Utf8ToWide(clip.thumbnail_path), thumb_ec);
    }

    std::filesystem::path derived_jpg = mp4_path;
    derived_jpg.replace_extension(L".jpg");
    {
        std::error_code jpg_ec;
        std::filesystem::remove(derived_jpg, jpg_ec);
    }

    std::filesystem::path derived_json = mp4_path;
    derived_json.replace_extension(L".json");
    {
        std::error_code json_ec;
        std::filesystem::remove(derived_json, json_ec);
    }

    return mp4_ok;
}

uint64_t RingBufferMuxer::GetFreeDiskSpaceBytes(const std::string& folder_utf8) {
    if (folder_utf8.empty()) {
        return 0;
    }
    std::filesystem::path target(Utf8ToWide(folder_utf8));
    std::error_code ec;

    while (!target.empty() && !std::filesystem::exists(target, ec)) {
        const auto parent = target.parent_path();
        if (parent == target) {
            break;
        }
        target = parent;
    }

    if (target.empty()) {
        return 0;
    }

    const std::filesystem::space_info info = std::filesystem::space(target, ec);
    if (ec) {
        return 0;
    }
    return static_cast<uint64_t>(info.available);
}

} // namespace nvclip
