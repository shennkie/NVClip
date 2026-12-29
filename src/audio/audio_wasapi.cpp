#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "audio/audio_wasapi.h"

#include <windows.h>
#include <initguid.h>
#include <objbase.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace nvclip {
namespace {

using Microsoft::WRL::ComPtr;

constexpr int kTargetSampleRate = static_cast<int>(kDefaultSampleRate); // 48000
constexpr uint32_t kTargetChannels = kDefaultAudioChannels;             // 2
constexpr int kTargetBitrateBps = 192000;
constexpr size_t kDefaultAacFrameSize = 1024;
constexpr size_t kFifoCapacityFrames = 24000; // 500 ms @ 48 kHz
constexpr size_t kFifoMaxLatencyFrames = 4800; // 100 ms max buffered latency before trimming
constexpr size_t kFifoTrimTargetFrames = 2048;

struct ScopedComInit {
    bool should_uninit = false;

    explicit ScopedComInit(DWORD coinit_flags) {
        const HRESULT hr = CoInitializeEx(nullptr, coinit_flags);
        if (hr == S_OK || hr == S_FALSE) {
            should_uninit = true;
        }
    }

    ~ScopedComInit() {
        if (should_uninit) {
            CoUninitialize();
        }
    }

    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;
};

struct ScopedMmcssThread {
    HANDLE task_handle = nullptr;

    explicit ScopedMmcssThread(const wchar_t* task_name) {
        DWORD task_index = 0;
        task_handle = AvSetMmThreadCharacteristicsW(task_name, &task_index);
    }

    ~ScopedMmcssThread() {
        if (task_handle) {
            AvRevertMmThreadCharacteristics(task_handle);
        }
    }

    ScopedMmcssThread(const ScopedMmcssThread&) = delete;
    ScopedMmcssThread& operator=(const ScopedMmcssThread&) = delete;
};

template <typename T>
struct ScopedCoTaskMem {
    T* ptr = nullptr;

    ~ScopedCoTaskMem() {
        if (ptr) {
            CoTaskMemFree(ptr);
        }
    }

    T** put() {
        if (ptr) {
            CoTaskMemFree(ptr);
            ptr = nullptr;
        }
        return &ptr;
    }
};

struct ScopedHandle {
    HANDLE handle = nullptr;

    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE h) : handle(h) {}
    ~ScopedHandle() { reset(); }

    void reset(HANDLE h = nullptr) {
        if (handle && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
        handle = h;
    }

    HANDLE get() const { return handle; }
    explicit operator bool() const { return handle != nullptr && handle != INVALID_HANDLE_VALUE; }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
};

WAVEFORMATEX MakeTargetWaveFormat() {
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = static_cast<WORD>(kTargetChannels);
    wfx.nSamplesPerSec = static_cast<DWORD>(kTargetSampleRate);
    wfx.wBitsPerSample = 32;
    wfx.nBlockAlign = static_cast<WORD>((wfx.nChannels * wfx.wBitsPerSample) / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;
    return wfx;
}

class ProcessLoopbackCompletionHandler final
    : public IActivateAudioInterfaceCompletionHandler,
      public IAgileObject {
public:
    explicit ProcessLoopbackCompletionHandler(HANDLE completed_event)
        : completed_event_(completed_event) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        } else if (riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IAgileObject*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(
        IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT hr = E_FAIL;
        ComPtr<IAudioClient> client;
        if (operation) {
            HRESULT act_hr = E_FAIL;
            ComPtr<IUnknown> unk;
            const HRESULT op_hr = operation->GetActivateResult(&act_hr, &unk);
            if (SUCCEEDED(op_hr) && SUCCEEDED(act_hr) && unk) {
                hr = unk.As(&client);
            } else {
                hr = SUCCEEDED(op_hr) ? act_hr : op_hr;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            activate_hr_ = hr;
            audio_client_ = std::move(client);
        }
        if (completed_event_) {
            SetEvent(completed_event_);
        }
        return S_OK;
    }

    HRESULT GetResult(ComPtr<IAudioClient>& out_client) const {
        std::lock_guard<std::mutex> lock(mutex_);
        out_client = audio_client_;
        return activate_hr_;
    }

private:
    ~ProcessLoopbackCompletionHandler() = default;

    std::atomic<ULONG> ref_count_{1};
    HANDLE completed_event_ = nullptr;
    mutable std::mutex mutex_;
    HRESULT activate_hr_ = E_FAIL;
    ComPtr<IAudioClient> audio_client_;
};

class AudioFifo {
public:
    explicit AudioFifo(size_t capacity_frames = kFifoCapacityFrames)
        : capacity_frames_(capacity_frames),
          buffer_(capacity_frames * kTargetChannels, 0.0f) {}

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        read_pos_ = 0;
        write_pos_ = 0;
        size_frames_ = 0;
    }

    void Push(const float* interleaved_stereo, size_t frame_count) {
        if (!interleaved_stereo || frame_count == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);

        if (frame_count >= capacity_frames_) {
            const size_t skip = frame_count - capacity_frames_;
            const float* src = interleaved_stereo + skip * kTargetChannels;
            std::memcpy(buffer_.data(), src, capacity_frames_ * kTargetChannels * sizeof(float));
            read_pos_ = 0;
            write_pos_ = 0;
            size_frames_ = capacity_frames_;
            return;
        }

        if (size_frames_ + frame_count > capacity_frames_) {
            const size_t drop = (size_frames_ + frame_count) - capacity_frames_;
            read_pos_ = (read_pos_ + drop) % capacity_frames_;
            size_frames_ -= drop;
        }

        const size_t first_chunk = std::min(frame_count, capacity_frames_ - write_pos_);
        std::memcpy(
            buffer_.data() + write_pos_ * kTargetChannels,
            interleaved_stereo,
            first_chunk * kTargetChannels * sizeof(float));

        const size_t second_chunk = frame_count - first_chunk;
        if (second_chunk > 0) {
            std::memcpy(
                buffer_.data(),
                interleaved_stereo + first_chunk * kTargetChannels,
                second_chunk * kTargetChannels * sizeof(float));
        }

        write_pos_ = (write_pos_ + frame_count) % capacity_frames_;
        size_frames_ += frame_count;
    }

    void PopPadded(float* out_interleaved_stereo, size_t requested_frames) {
        if (!out_interleaved_stereo || requested_frames == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);

        // Keep latency bounded if capture thread got ahead of the encoder clock.
        if (size_frames_ > kFifoMaxLatencyFrames && size_frames_ > kFifoTrimTargetFrames) {
            const size_t drop = size_frames_ - kFifoTrimTargetFrames;
            read_pos_ = (read_pos_ + drop) % capacity_frames_;
            size_frames_ -= drop;
        }

        const size_t avail = std::min(size_frames_, requested_frames);
        if (avail > 0) {
            const size_t first_chunk = std::min(avail, capacity_frames_ - read_pos_);
            std::memcpy(
                out_interleaved_stereo,
                buffer_.data() + read_pos_ * kTargetChannels,
                first_chunk * kTargetChannels * sizeof(float));

            const size_t second_chunk = avail - first_chunk;
            if (second_chunk > 0) {
                std::memcpy(
                    out_interleaved_stereo + first_chunk * kTargetChannels,
                    buffer_.data(),
                    second_chunk * kTargetChannels * sizeof(float));
            }

            read_pos_ = (read_pos_ + avail) % capacity_frames_;
            size_frames_ -= avail;
        }

        if (avail < requested_frames) {
            std::memset(
                out_interleaved_stereo + avail * kTargetChannels,
                0,
                (requested_frames - avail) * kTargetChannels * sizeof(float));
        }
    }

private:
    const size_t capacity_frames_;
    std::vector<float> buffer_;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
    size_t size_frames_ = 0;
    std::mutex mutex_;
};

struct WasapiCaptureSession {
    ComPtr<IAudioClient> audio_client;
    ComPtr<IAudioCaptureClient> capture_client;
    SwrContext* swr = nullptr;
    int source_sample_rate = kTargetSampleRate;
    int source_channels = static_cast<int>(kTargetChannels);
    AVSampleFormat source_sample_fmt = AV_SAMPLE_FMT_FLT;
    bool source_is_24bit_packed = false;
    bool direct_target_format = false;
    bool started = false;
    std::vector<float> unpack_buf;
    std::vector<float> convert_buf;

    ~WasapiCaptureSession() {
        Close();
    }

    void Close() {
        if (audio_client && started) {
            audio_client->Stop();
        }
        started = false;
        capture_client.Reset();
        audio_client.Reset();
        if (swr) {
            swr_free(&swr);
        }
        source_is_24bit_packed = false;
        direct_target_format = false;
    }

    bool SetupResamplerFromWaveFormat(const WAVEFORMATEX* wfx) {
        if (!wfx || wfx->nChannels == 0 || wfx->nSamplesPerSec == 0) {
            return false;
        }

        source_sample_rate = static_cast<int>(wfx->nSamplesPerSec);
        source_channels = static_cast<int>(wfx->nChannels);
        source_is_24bit_packed = false;

        DWORD channel_mask = 0;
        bool is_float = false;
        bool is_pcm = false;

        if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            is_float = true;
        } else if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
            is_pcm = true;
        } else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                   wfx->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
            const auto* wfxe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
            channel_mask = wfxe->dwChannelMask;
            if (IsEqualGUID(wfxe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
                is_float = true;
            } else if (IsEqualGUID(wfxe->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
                is_pcm = true;
            }
        }

        if (is_float && wfx->wBitsPerSample == 32) {
            source_sample_fmt = AV_SAMPLE_FMT_FLT;
        } else if (is_pcm && wfx->wBitsPerSample == 16) {
            source_sample_fmt = AV_SAMPLE_FMT_S16;
        } else if (is_pcm && wfx->wBitsPerSample == 32) {
            source_sample_fmt = AV_SAMPLE_FMT_S32;
        } else if (is_pcm && wfx->wBitsPerSample == 8) {
            source_sample_fmt = AV_SAMPLE_FMT_U8;
        } else if (is_pcm && wfx->wBitsPerSample == 24) {
            source_sample_fmt = AV_SAMPLE_FMT_FLT;
            source_is_24bit_packed = true;
        } else {
            return false;
        }

        if (!source_is_24bit_packed &&
            source_sample_rate == kTargetSampleRate &&
            source_channels == static_cast<int>(kTargetChannels) &&
            source_sample_fmt == AV_SAMPLE_FMT_FLT) {
            direct_target_format = true;
            return true;
        }

        AVChannelLayout in_layout{};
        if (channel_mask != 0) {
            if (av_channel_layout_from_mask(&in_layout, channel_mask) < 0 ||
                in_layout.nb_channels != source_channels) {
                av_channel_layout_uninit(&in_layout);
                av_channel_layout_default(&in_layout, source_channels);
            }
        } else {
            av_channel_layout_default(&in_layout, source_channels);
        }

        AVChannelLayout out_layout{};
        av_channel_layout_default(&out_layout, static_cast<int>(kTargetChannels));

        const int ret = swr_alloc_set_opts2(
            &swr,
            &out_layout,
            AV_SAMPLE_FMT_FLT,
            kTargetSampleRate,
            &in_layout,
            source_sample_fmt,
            source_sample_rate,
            0,
            nullptr);

        av_channel_layout_uninit(&in_layout);
        av_channel_layout_uninit(&out_layout);

        if (ret < 0 || !swr || swr_init(swr) < 0) {
            if (swr) {
                swr_free(&swr);
            }
            return false;
        }

        direct_target_format = false;
        return true;
    }

    bool OpenProcessLoopback(uint32_t target_pid, HANDLE stop_event, HANDLE rebind_event) {
        Close();
        if (target_pid == 0) {
            return false;
        }

        ScopedHandle completed_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!completed_event) {
            return false;
        }

        AUDIOCLIENT_ACTIVATION_PARAMS params{};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.TargetProcessId = target_pid;
        params.ProcessLoopbackParams.ProcessLoopbackMode =
            PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT activate_params{};
        PropVariantInit(&activate_params);
        activate_params.vt = VT_BLOB;
        activate_params.blob.cbSize = sizeof(params);
        activate_params.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

        ComPtr<ProcessLoopbackCompletionHandler> handler;
        handler.Attach(new ProcessLoopbackCompletionHandler(completed_event.get()));

        ComPtr<IActivateAudioInterfaceAsyncOperation> async_op;
        HRESULT hr = ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient),
            &activate_params,
            handler.Get(),
            &async_op);
        if (FAILED(hr)) {
            return false;
        }

        HANDLE wait_handles[3] = {completed_event.get(), stop_event, rebind_event};
        const DWORD wait_count = rebind_event ? 3 : 2;
        const DWORD wait_res = WaitForMultipleObjects(wait_count, wait_handles, FALSE, 3000);
        if (wait_res != WAIT_OBJECT_0) {
            return false;
        }

        ComPtr<IAudioClient> client;
        hr = handler->GetResult(client);
        if (FAILED(hr) || !client) {
            return false;
        }

        // Process loopback does NOT support GetMixFormat(); initialize directly with 48kHz stereo float.
        WAVEFORMATEX wfx = MakeTargetWaveFormat();
        constexpr DWORD kFlags =
            AUDCLNT_STREAMFLAGS_LOOPBACK |
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
            AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            kFlags,
            1000000, // 100 ms buffer in 100-ns units
            0,
            &wfx,
            nullptr);
        if (FAILED(hr)) {
            return false;
        }

        ComPtr<IAudioCaptureClient> cap;
        hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(cap.GetAddressOf()));
        if (FAILED(hr) || !cap) {
            return false;
        }

        hr = client->Start();
        if (FAILED(hr)) {
            return false;
        }

        audio_client = std::move(client);
        capture_client = std::move(cap);
        source_sample_rate = kTargetSampleRate;
        source_channels = static_cast<int>(kTargetChannels);
        source_sample_fmt = AV_SAMPLE_FMT_FLT;
        direct_target_format = true;
        started = true;
        return true;
    }

    bool OpenDevice(
        IMMDeviceEnumerator* enumerator,
        EDataFlow flow,
        ERole fallback_role,
        const std::wstring& device_id,
        bool loopback) {
        Close();
        if (!enumerator) {
            return false;
        }

        ComPtr<IMMDevice> device;
        HRESULT hr = E_FAIL;
        if (!device_id.empty()) {
            hr = enumerator->GetDevice(device_id.c_str(), &device);
        }
        if (FAILED(hr) || !device) {
            hr = enumerator->GetDefaultAudioEndpoint(flow, fallback_role, &device);
            if (FAILED(hr) || !device) {
                const ERole alt_role = (fallback_role == eCommunications) ? eConsole : eMultimedia;
                hr = enumerator->GetDefaultAudioEndpoint(flow, alt_role, &device);
            }
        }
        if (FAILED(hr) || !device) {
            return false;
        }

        ComPtr<IAudioClient> client;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr) || !client) {
            return false;
        }

        // Fast path: request WASAPI shared-mode autoconversion directly to 48 kHz stereo float.
        WAVEFORMATEX target_wfx = MakeTargetWaveFormat();
        DWORD flags = (loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0) |
                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                      AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            flags,
            1000000,
            0,
            &target_wfx,
            nullptr);

        if (SUCCEEDED(hr)) {
            direct_target_format = true;
            source_sample_rate = kTargetSampleRate;
            source_channels = static_cast<int>(kTargetChannels);
            source_sample_fmt = AV_SAMPLE_FMT_FLT;
        } else {
            // Fallback path: initialize with native mix format and resample via libswresample.
            client.Reset();
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
            if (FAILED(hr) || !client) {
                return false;
            }

            ScopedCoTaskMem<WAVEFORMATEX> mix_fmt;
            hr = client->GetMixFormat(mix_fmt.put());
            if (FAILED(hr) || !mix_fmt.ptr) {
                return false;
            }

            if (!SetupResamplerFromWaveFormat(mix_fmt.ptr)) {
                return false;
            }

            const DWORD native_flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
            hr = client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                native_flags,
                1000000,
                0,
                mix_fmt.ptr,
                nullptr);
            if (FAILED(hr)) {
                Close();
                return false;
            }
        }

        ComPtr<IAudioCaptureClient> cap;
        hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(cap.GetAddressOf()));
        if (FAILED(hr) || !cap) {
            Close();
            return false;
        }

        hr = client->Start();
        if (FAILED(hr)) {
            Close();
            return false;
        }

        audio_client = std::move(client);
        capture_client = std::move(cap);
        started = true;
        return true;
    }

    // Returns false if the device was invalidated / fatal capture error occurred.
    bool PumpAvailablePackets(AudioFifo& fifo, bool write_to_fifo) {
        if (!capture_client) {
            return false;
        }

        UINT32 packet_frames = 0;
        HRESULT hr = capture_client->GetNextPacketSize(&packet_frames);
        if (FAILED(hr)) {
            return false;
        }

        while (packet_frames > 0) {
            BYTE* raw_data = nullptr;
            UINT32 num_frames = 0;
            DWORD flags = 0;
            hr = capture_client->GetBuffer(&raw_data, &num_frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                return false;
            }

            if (num_frames > 0 && write_to_fifo) {
                const bool is_silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !raw_data;
                if (is_silent) {
                    const size_t out_samples = static_cast<size_t>(num_frames) * kTargetChannels;
                    if (convert_buf.size() < out_samples) {
                        convert_buf.resize(out_samples);
                    }
                    std::fill_n(convert_buf.data(), out_samples, 0.0f);
                    fifo.Push(convert_buf.data(), num_frames);
                } else if (direct_target_format) {
                    fifo.Push(reinterpret_cast<const float*>(raw_data), num_frames);
                } else if (swr) {
                    const uint8_t* in_planes[1] = {raw_data};
                    if (source_is_24bit_packed) {
                        const size_t total_samples = static_cast<size_t>(num_frames) * static_cast<size_t>(source_channels);
                        if (unpack_buf.size() < total_samples) {
                            unpack_buf.resize(total_samples);
                        }
                        for (size_t i = 0; i < total_samples; ++i) {
                            const uint8_t* b = raw_data + i * 3;
                            int32_t sample = static_cast<int32_t>(
                                (static_cast<uint32_t>(b[0]) << 8) |
                                (static_cast<uint32_t>(b[1]) << 16) |
                                (static_cast<uint32_t>(b[2]) << 24));
                            unpack_buf[i] = static_cast<float>(sample) / 2147483648.0f;
                        }
                        in_planes[0] = reinterpret_cast<const uint8_t*>(unpack_buf.data());
                    }

                    const int64_t delay = swr_get_delay(swr, source_sample_rate);
                    const int max_out_frames = static_cast<int>(av_rescale_rnd(
                        delay + static_cast<int64_t>(num_frames),
                        kTargetSampleRate,
                        source_sample_rate,
                        AV_ROUND_UP));
                    if (max_out_frames > 0) {
                        const size_t needed = static_cast<size_t>(max_out_frames) * kTargetChannels;
                        if (convert_buf.size() < needed) {
                            convert_buf.resize(needed);
                        }
                        uint8_t* out_planes[1] = {reinterpret_cast<uint8_t*>(convert_buf.data())};
                        const int converted = swr_convert(
                            swr,
                            out_planes,
                            max_out_frames,
                            in_planes,
                            static_cast<int>(num_frames));
                        if (converted > 0) {
                            fifo.Push(convert_buf.data(), static_cast<size_t>(converted));
                        }
                    }
                }
            }

            capture_client->ReleaseBuffer(num_frames);
            hr = capture_client->GetNextPacketSize(&packet_frames);
            if (FAILED(hr)) {
                return false;
            }
        }
        return true;
    }
};

struct TrackEncoder {
    PacketKind kind = PacketKind::AudioMix;
    AVCodecContext* codec_ctx = nullptr;
    SwrContext* swr = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    int frame_size = static_cast<int>(kDefaultAacFrameSize);
    int64_t samples_sent = 0;
    uint64_t packets_emitted = 0;
    uint64_t sequence_index = 0;
    int64_t last_pts_us = -1;

    ~TrackEncoder() {
        Destroy();
    }

    void Destroy() {
        if (packet) {
            av_packet_free(&packet);
        }
        if (frame) {
            av_frame_free(&frame);
        }
        if (swr) {
            swr_free(&swr);
        }
        if (codec_ctx) {
            avcodec_free_context(&codec_ctx);
        }
        samples_sent = 0;
        packets_emitted = 0;
        sequence_index = 0;
        last_pts_us = -1;
    }

    bool Init(PacketKind track_kind, std::vector<uint8_t>* out_extradata) {
        Destroy();
        kind = track_kind;

        const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!codec) {
            return false;
        }

        codec_ctx = avcodec_alloc_context3(codec);
        if (!codec_ctx) {
            return false;
        }

        codec_ctx->sample_rate = kTargetSampleRate;
        av_channel_layout_default(&codec_ctx->ch_layout, static_cast<int>(kTargetChannels));
        codec_ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
        codec_ctx->bit_rate = kTargetBitrateBps;
        codec_ctx->time_base = AVRational{1, kTargetSampleRate};
        codec_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

        if (avcodec_open2(codec_ctx, codec, nullptr) < 0) {
            Destroy();
            return false;
        }

        frame_size = codec_ctx->frame_size > 0
            ? codec_ctx->frame_size
            : static_cast<int>(kDefaultAacFrameSize);

        AVChannelLayout in_layout{};
        AVChannelLayout out_layout{};
        av_channel_layout_default(&in_layout, static_cast<int>(kTargetChannels));
        av_channel_layout_default(&out_layout, static_cast<int>(kTargetChannels));

        const int swr_ret = swr_alloc_set_opts2(
            &swr,
            &out_layout,
            AV_SAMPLE_FMT_FLTP,
            kTargetSampleRate,
            &in_layout,
            AV_SAMPLE_FMT_FLT,
            kTargetSampleRate,
            0,
            nullptr);

        av_channel_layout_uninit(&in_layout);
        av_channel_layout_uninit(&out_layout);

        if (swr_ret < 0 || !swr || swr_init(swr) < 0) {
            Destroy();
            return false;
        }

        frame = av_frame_alloc();
        packet = av_packet_alloc();
        if (!frame || !packet) {
            Destroy();
            return false;
        }

        frame->nb_samples = frame_size;
        frame->format = AV_SAMPLE_FMT_FLTP;
        av_channel_layout_default(&frame->ch_layout, static_cast<int>(kTargetChannels));
        if (av_frame_get_buffer(frame, 0) < 0) {
            Destroy();
            return false;
        }

        if (out_extradata) {
            if (codec_ctx->extradata && codec_ctx->extradata_size > 0) {
                out_extradata->assign(
                    codec_ctx->extradata,
                    codec_ctx->extradata + codec_ctx->extradata_size);
            } else {
                out_extradata->clear();
            }
        }
        return true;
    }

    template <typename EmitFn>
    void EncodeFrame(
        const float* interleaved_stereo,
        int64_t& emit_epoch_us,
        int64_t now_us,
        double& max_drift_ms,
        EmitFn&& emit_fn) {
        if (!codec_ctx || !swr || !frame || !packet || !interleaved_stereo) {
            return;
        }

        if (av_frame_make_writable(frame) < 0) {
            return;
        }

        const uint8_t* in_planes[1] = {reinterpret_cast<const uint8_t*>(interleaved_stereo)};
        const int converted = swr_convert(
            swr,
            frame->data,
            frame_size,
            in_planes,
            frame_size);
        if (converted < frame_size) {
            return;
        }

        frame->pts = samples_sent;
        samples_sent += frame_size;

        if (avcodec_send_frame(codec_ctx, frame) < 0) {
            return;
        }

        while (true) {
            const int rx = avcodec_receive_packet(codec_ctx, packet);
            if (rx == AVERROR(EAGAIN) || rx == AVERROR_EOF || rx < 0) {
                break;
            }

            if (emit_epoch_us < 0) {
                emit_epoch_us = now_us;
            }

            const int64_t start_samples = static_cast<int64_t>(packets_emitted) * frame_size;
            const int64_t end_samples = start_samples + frame_size;
            int64_t pts_us = emit_epoch_us + (start_samples * 1000000LL) / kDefaultSampleRate;
            const int64_t next_pts_us = emit_epoch_us + (end_samples * 1000000LL) / kDefaultSampleRate;

            if (pts_us <= last_pts_us) {
                pts_us = last_pts_us + 1;
            }
            last_pts_us = pts_us;
            ++packets_emitted;

            const double drift_ms = std::abs(static_cast<double>(pts_us - now_us)) / 1000.0;
            if (drift_ms > max_drift_ms) {
                max_drift_ms = drift_ms;
            }

            EncodedPacket out_pkt;
            out_pkt.kind = kind;
            out_pkt.pts_us = pts_us;
            out_pkt.dts_us = pts_us;
            out_pkt.duration_us = std::max<int64_t>(1, next_pts_us - pts_us);
            out_pkt.is_keyframe = true;
            out_pkt.gop_id = 0;
            out_pkt.sequence_index = sequence_index++;
            out_pkt.data.assign(packet->data, packet->data + packet->size);

            av_packet_unref(packet);
            emit_fn(std::move(out_pkt));
        }
    }
};

std::vector<AudioDeviceInfo> EnumerateEndpoints(EDataFlow flow) {
    std::vector<AudioDeviceInfo> result;
    ScopedComInit com(COINIT_MULTITHREADED);

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) {
        return result;
    }

    std::string default_id;
    {
        ComPtr<IMMDevice> def_dev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &def_dev)) && def_dev) {
            ScopedCoTaskMem<wchar_t> raw_id;
            if (SUCCEEDED(def_dev->GetId(raw_id.put())) && raw_id.ptr) {
                default_id = WideToUtf8(raw_id.ptr);
            }
        }
    }

    ComPtr<IMMDeviceCollection> collection;
    hr = enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr) || !collection) {
        return result;
    }

    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) {
        return result;
    }

    result.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) {
            continue;
        }

        ScopedCoTaskMem<wchar_t> raw_id;
        if (FAILED(dev->GetId(raw_id.put())) || !raw_id.ptr) {
            continue;
        }

        AudioDeviceInfo info;
        info.id = WideToUtf8(raw_id.ptr);
        info.is_default = (!default_id.empty() && info.id == default_id);

        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var))) {
                if (var.vt == VT_LPWSTR && var.pwszVal) {
                    info.name = WideToUtf8(var.pwszVal);
                }
            }
            PropVariantClear(&var);
        }

        if (info.name.empty()) {
            info.name = info.id;
        }
        result.push_back(std::move(info));
    }

    return result;
}

} // namespace

struct AudioWasapiPipeline::Impl {
    std::mutex lifecycle_mutex;
    mutable std::mutex state_mutex;

    AppConfig config{};
    PacketCallback on_packet;
    StreamInfoCallback on_stream_info;
    AudioStreamInfo stream_info{};

    std::atomic<uint32_t> target_game_pid{0};
    std::atomic<bool> initialized{false};
    std::atomic<bool> running{false};
    std::atomic<AudioCaptureMode> capture_mode{AudioCaptureMode::SystemLoopbackFallback};
    std::atomic<double> max_clock_drift_ms{0.0};
    std::string fallback_notice;

    AudioFifo game_fifo;
    AudioFifo voice_fifo;
    AudioFifo mic_fifo;

    std::array<TrackEncoder, 4> encoders;

    ScopedHandle stop_event;
    ScopedHandle game_rebind_event;
    ScopedHandle voice_rebind_event;
    ScopedHandle mic_rebind_event;

    std::thread game_thread;
    std::thread voice_thread;
    std::thread mic_thread;
    std::thread mix_encode_thread;

    bool InitEncoders(AudioStreamInfo& out_info) {
        std::vector<uint8_t> extradata;
        if (!encoders[0].Init(PacketKind::AudioMix, &extradata)) {
            return false;
        }
        if (!encoders[1].Init(PacketKind::AudioGame, nullptr) ||
            !encoders[2].Init(PacketKind::AudioVoice, nullptr) ||
            !encoders[3].Init(PacketKind::AudioMic, nullptr)) {
            for (auto& enc : encoders) {
                enc.Destroy();
            }
            return false;
        }

        out_info.sample_rate = kTargetSampleRate;
        out_info.channels = static_cast<int>(kTargetChannels);
        out_info.bitrate_bps = kTargetBitrateBps;
        out_info.aac_extradata = std::move(extradata);
        return true;
    }

    void SetFallbackState(AudioCaptureMode mode, std::string notice) {
        capture_mode.store(mode, std::memory_order_release);
        std::lock_guard<std::mutex> lock(state_mutex);
        fallback_notice = std::move(notice);
    }

    void GameCaptureLoop() {
        ScopedComInit com(COINIT_MULTITHREADED);
        ScopedMmcssThread mmcss(L"Pro Audio");

        ComPtr<IMMDeviceEnumerator> enumerator;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));

        WasapiCaptureSession session;
        uint32_t bound_pid = 0;
        bool using_process_loopback = false;

        while (running.load(std::memory_order_acquire)) {
            const uint32_t desired_pid = target_game_pid.load(std::memory_order_acquire);
            const bool need_open = !session.capture_client || (desired_pid != bound_pid);

            if (need_open) {
                session.Close();
                bound_pid = desired_pid;
                using_process_loopback = false;

                if (desired_pid != 0) {
                    if (session.OpenProcessLoopback(desired_pid, stop_event.get(), game_rebind_event.get())) {
                        using_process_loopback = true;
                        SetFallbackState(AudioCaptureMode::ProcessLoopback, "");
                    }
                }

                if (!using_process_loopback) {
                    if (session.OpenDevice(enumerator.Get(), eRender, eConsole, L"", true)) {
                        if (desired_pid == 0) {
                            SetFallbackState(
                                AudioCaptureMode::SystemLoopbackFallback,
                                "Waiting for a game window - capturing full system audio for now.");
                        } else {
                            SetFallbackState(
                                AudioCaptureMode::SystemLoopbackFallback,
                                "Per-game audio isolation is unavailable on this Windows version or process, so NVClip is capturing all system audio instead.");
                        }
                    } else {
                        SetFallbackState(
                            AudioCaptureMode::SystemLoopbackFallback,
                            "No audio playback device detected - game audio track will record silence.");
                    }
                }
            }

            bool game_enabled = true;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                game_enabled = config.audio_game_enabled;
            }

            if (session.capture_client) {
                if (!session.PumpAvailablePackets(game_fifo, game_enabled)) {
                    session.Close();
                    HANDLE handles[2] = {stop_event.get(), game_rebind_event.get()};
                    const DWORD res = WaitForMultipleObjects(2, handles, FALSE, 250);
                    if (res == WAIT_OBJECT_0) {
                        break;
                    }
                    continue;
                }
            }

            HANDLE handles[2] = {stop_event.get(), game_rebind_event.get()};
            const DWORD timeout_ms = session.capture_client ? 10 : 500;
            const DWORD res = WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
            if (res == WAIT_OBJECT_0) {
                break;
            }
        }

        session.Close();
    }

    void VoiceCaptureLoop() {
        ScopedComInit com(COINIT_MULTITHREADED);
        ScopedMmcssThread mmcss(L"Pro Audio");

        ComPtr<IMMDeviceEnumerator> enumerator;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));

        WasapiCaptureSession session;
        std::string bound_device_id;
        bool has_opened_once = false;

        while (running.load(std::memory_order_acquire)) {
            std::string desired_id;
            bool voice_enabled = true;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                desired_id = config.voice_device_id;
                voice_enabled = config.audio_voice_enabled;
            }

            if (!session.capture_client || !has_opened_once || desired_id != bound_device_id) {
                session.Close();
                bound_device_id = desired_id;
                has_opened_once = true;
                session.OpenDevice(
                    enumerator.Get(),
                    eRender,
                    eCommunications,
                    Utf8ToWide(desired_id),
                    true);
            }

            if (session.capture_client) {
                if (!session.PumpAvailablePackets(voice_fifo, voice_enabled)) {
                    session.Close();
                    HANDLE handles[2] = {stop_event.get(), voice_rebind_event.get()};
                    const DWORD res = WaitForMultipleObjects(2, handles, FALSE, 250);
                    if (res == WAIT_OBJECT_0) {
                        break;
                    }
                    continue;
                }
            }

            HANDLE handles[2] = {stop_event.get(), voice_rebind_event.get()};
            const DWORD timeout_ms = session.capture_client ? 10 : 500;
            const DWORD res = WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
            if (res == WAIT_OBJECT_0) {
                break;
            }
        }

        session.Close();
    }

    void MicCaptureLoop() {
        ScopedComInit com(COINIT_MULTITHREADED);
        ScopedMmcssThread mmcss(L"Pro Audio");

        ComPtr<IMMDeviceEnumerator> enumerator;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));

        WasapiCaptureSession session;
        std::string bound_device_id;
        bool has_opened_once = false;

        while (running.load(std::memory_order_acquire)) {
            std::string desired_id;
            bool mic_enabled = true;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                desired_id = config.mic_device_id;
                mic_enabled = config.audio_mic_enabled;
            }

            if (!session.capture_client || !has_opened_once || desired_id != bound_device_id) {
                session.Close();
                bound_device_id = desired_id;
                has_opened_once = true;
                session.OpenDevice(
                    enumerator.Get(),
                    eCapture,
                    eConsole,
                    Utf8ToWide(desired_id),
                    false);
            }

            if (session.capture_client) {
                if (!session.PumpAvailablePackets(mic_fifo, mic_enabled)) {
                    session.Close();
                    HANDLE handles[2] = {stop_event.get(), mic_rebind_event.get()};
                    const DWORD res = WaitForMultipleObjects(2, handles, FALSE, 250);
                    if (res == WAIT_OBJECT_0) {
                        break;
                    }
                    continue;
                }
            }

            HANDLE handles[2] = {stop_event.get(), mic_rebind_event.get()};
            const DWORD timeout_ms = session.capture_client ? 10 : 500;
            const DWORD res = WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
            if (res == WAIT_OBJECT_0) {
                break;
            }
        }

        session.Close();
    }

    void MixEncodeLoop() {
        ScopedMmcssThread mmcss(L"Pro Audio");

        const size_t frame_size = static_cast<size_t>(
            encoders[0].frame_size > 0 ? encoders[0].frame_size : kDefaultAacFrameSize);
        const size_t sample_count = frame_size * kTargetChannels;

        std::vector<float> game_buf(sample_count, 0.0f);
        std::vector<float> voice_buf(sample_count, 0.0f);
        std::vector<float> mic_buf(sample_count, 0.0f);
        std::vector<float> mix_buf(sample_count, 0.0f);

        ScopedHandle wait_timer(CreateWaitableTimerExW(
            nullptr,
            nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_ALL_ACCESS));
        if (!wait_timer) {
            wait_timer.reset(CreateWaitableTimerW(nullptr, FALSE, nullptr));
        }

        int64_t feed_epoch_us = MasterClock::Instance().NowUs();
        int64_t total_frames_fed = 0;
        int64_t emit_epoch_us = -1;
        double local_max_drift_ms = 0.0;

        auto emit_cb = [&](EncodedPacket&& pkt) {
            PacketCallback cb;
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                cb = on_packet;
            }
            if (cb) {
                cb(std::move(pkt));
            }
        };

        while (running.load(std::memory_order_acquire)) {
            int64_t now_us = MasterClock::Instance().NowUs();
            int64_t next_tick_us = feed_epoch_us +
                ((total_frames_fed + static_cast<int64_t>(frame_size)) * 1000000LL) / kDefaultSampleRate;

            if (now_us < next_tick_us) {
                const int64_t remaining_us = next_tick_us - now_us;
                if (wait_timer) {
                    LARGE_INTEGER due_time{};
                    due_time.QuadPart = -std::max<int64_t>(1000, remaining_us * 10LL);
                    SetWaitableTimer(wait_timer.get(), &due_time, 0, nullptr, nullptr, FALSE);
                    HANDLE handles[2] = {stop_event.get(), wait_timer.get()};
                    const DWORD res = WaitForMultipleObjects(2, handles, FALSE, 50);
                    if (res == WAIT_OBJECT_0) {
                        break;
                    }
                } else {
                    const DWORD wait_ms = static_cast<DWORD>(std::clamp<int64_t>(remaining_us / 1000LL, 1, 20));
                    if (WaitForSingleObject(stop_event.get(), wait_ms) == WAIT_OBJECT_0) {
                        break;
                    }
                }
                continue;
            }

            // Guard against large OS sleep / debugger pause without flooding packets.
            if (now_us - next_tick_us > 250000LL) {
                const int64_t shift_us = (now_us - next_tick_us);
                feed_epoch_us += shift_us;
                if (emit_epoch_us >= 0) {
                    emit_epoch_us += shift_us;
                }
                next_tick_us = feed_epoch_us +
                    ((total_frames_fed + static_cast<int64_t>(frame_size)) * 1000000LL) / kDefaultSampleRate;
            }

            int burst = 0;
            while (running.load(std::memory_order_acquire) &&
                   now_us >= next_tick_us &&
                   burst < 4) {
                bool game_enabled = true;
                bool voice_enabled = true;
                bool mic_enabled = true;
                {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    game_enabled = config.audio_game_enabled;
                    voice_enabled = config.audio_voice_enabled;
                    mic_enabled = config.audio_mic_enabled;
                }

                game_fifo.PopPadded(game_buf.data(), frame_size);
                voice_fifo.PopPadded(voice_buf.data(), frame_size);
                mic_fifo.PopPadded(mic_buf.data(), frame_size);

                if (!game_enabled) {
                    std::fill(game_buf.begin(), game_buf.end(), 0.0f);
                }
                if (!voice_enabled) {
                    std::fill(voice_buf.begin(), voice_buf.end(), 0.0f);
                }
                if (!mic_enabled) {
                    std::fill(mic_buf.begin(), mic_buf.end(), 0.0f);
                }

                MixSourcesSoftLimit(
                    game_buf.data(),
                    voice_buf.data(),
                    mic_buf.data(),
                    game_enabled,
                    voice_enabled,
                    mic_enabled,
                    frame_size,
                    kTargetChannels,
                    mix_buf.data());

                const int64_t encode_now_us = MasterClock::Instance().NowUs();
                encoders[0].EncodeFrame(mix_buf.data(), emit_epoch_us, encode_now_us, local_max_drift_ms, emit_cb);
                encoders[1].EncodeFrame(game_buf.data(), emit_epoch_us, encode_now_us, local_max_drift_ms, emit_cb);
                encoders[2].EncodeFrame(voice_buf.data(), emit_epoch_us, encode_now_us, local_max_drift_ms, emit_cb);
                encoders[3].EncodeFrame(mic_buf.data(), emit_epoch_us, encode_now_us, local_max_drift_ms, emit_cb);

                max_clock_drift_ms.store(local_max_drift_ms, std::memory_order_release);

                total_frames_fed += static_cast<int64_t>(frame_size);
                ++burst;
                now_us = MasterClock::Instance().NowUs();
                next_tick_us = feed_epoch_us +
                    ((total_frames_fed + static_cast<int64_t>(frame_size)) * 1000000LL) / kDefaultSampleRate;
            }
        }
    }
};

AudioWasapiPipeline::AudioWasapiPipeline()
    : impl_(std::make_unique<Impl>()) {}

AudioWasapiPipeline::~AudioWasapiPipeline() {
    Shutdown();
}

bool AudioWasapiPipeline::Initialize(
    const AppConfig& config,
    PacketCallback on_packet,
    StreamInfoCallback on_stream_info) {
    Shutdown();

    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);

    AudioStreamInfo info;
    if (!impl_->InitEncoders(info)) {
        return false;
    }

    info.track_game_enabled = config.audio_game_enabled;
    info.track_voice_enabled = config.audio_voice_enabled;
    info.track_mic_enabled = config.audio_mic_enabled;

    {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        impl_->config = config;
        impl_->on_packet = std::move(on_packet);
        impl_->on_stream_info = std::move(on_stream_info);
        impl_->stream_info = info;
        impl_->fallback_notice.clear();
    }

    impl_->max_clock_drift_ms.store(0.0, std::memory_order_release);
    impl_->capture_mode.store(AudioCaptureMode::SystemLoopbackFallback, std::memory_order_release);
    impl_->initialized.store(true, std::memory_order_release);

    if (impl_->on_stream_info) {
        impl_->on_stream_info(info);
    }
    return true;
}

bool AudioWasapiPipeline::Start() {
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);

    if (impl_->running.load(std::memory_order_acquire)) {
        return true;
    }
    if (!impl_->initialized.load(std::memory_order_acquire)) {
        return false;
    }

    // Re-open fresh encoder contexts so each session starts cleanly without stale priming state.
    AudioStreamInfo info;
    if (!impl_->InitEncoders(info)) {
        return false;
    }

    StreamInfoCallback info_cb;
    {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        info.track_game_enabled = impl_->config.audio_game_enabled;
        info.track_voice_enabled = impl_->config.audio_voice_enabled;
        info.track_mic_enabled = impl_->config.audio_mic_enabled;
        impl_->stream_info = info;
        info_cb = impl_->on_stream_info;
    }
    if (info_cb) {
        info_cb(info);
    }

    impl_->game_fifo.Clear();
    impl_->voice_fifo.Clear();
    impl_->mic_fifo.Clear();
    impl_->max_clock_drift_ms.store(0.0, std::memory_order_release);

    impl_->stop_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    impl_->game_rebind_event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    impl_->voice_rebind_event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    impl_->mic_rebind_event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));

    if (!impl_->stop_event || !impl_->game_rebind_event ||
        !impl_->voice_rebind_event || !impl_->mic_rebind_event) {
        impl_->stop_event.reset();
        impl_->game_rebind_event.reset();
        impl_->voice_rebind_event.reset();
        impl_->mic_rebind_event.reset();
        return false;
    }

    impl_->running.store(true, std::memory_order_release);
    impl_->game_thread = std::thread(&Impl::GameCaptureLoop, impl_.get());
    impl_->voice_thread = std::thread(&Impl::VoiceCaptureLoop, impl_.get());
    impl_->mic_thread = std::thread(&Impl::MicCaptureLoop, impl_.get());
    impl_->mix_encode_thread = std::thread(&Impl::MixEncodeLoop, impl_.get());
    return true;
}

void AudioWasapiPipeline::Stop() {
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);

    if (!impl_->running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (impl_->stop_event) {
        SetEvent(impl_->stop_event.get());
    }

    if (impl_->game_thread.joinable()) {
        impl_->game_thread.join();
    }
    if (impl_->voice_thread.joinable()) {
        impl_->voice_thread.join();
    }
    if (impl_->mic_thread.joinable()) {
        impl_->mic_thread.join();
    }
    if (impl_->mix_encode_thread.joinable()) {
        impl_->mix_encode_thread.join();
    }

    impl_->stop_event.reset();
    impl_->game_rebind_event.reset();
    impl_->voice_rebind_event.reset();
    impl_->mic_rebind_event.reset();
}

void AudioWasapiPipeline::Shutdown() {
    Stop();

    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    for (auto& enc : impl_->encoders) {
        enc.Destroy();
    }
    impl_->game_fifo.Clear();
    impl_->voice_fifo.Clear();
    impl_->mic_fifo.Clear();

    {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        impl_->on_packet = nullptr;
        impl_->on_stream_info = nullptr;
        impl_->fallback_notice.clear();
    }
    impl_->initialized.store(false, std::memory_order_release);
}

void AudioWasapiPipeline::SetTargetGamePid(uint32_t pid) {
    const uint32_t prev = impl_->target_game_pid.exchange(pid, std::memory_order_acq_rel);
    if (prev != pid && impl_->running.load(std::memory_order_acquire) && impl_->game_rebind_event) {
        SetEvent(impl_->game_rebind_event.get());
    }
}

void AudioWasapiPipeline::UpdateConfig(const AppConfig& config) {
    bool voice_changed = false;
    bool mic_changed = false;
    bool track_flags_changed = false;
    AudioStreamInfo updated_info;
    StreamInfoCallback info_cb;

    {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        voice_changed = (impl_->config.voice_device_id != config.voice_device_id);
        mic_changed = (impl_->config.mic_device_id != config.mic_device_id);
        track_flags_changed =
            (impl_->stream_info.track_game_enabled != config.audio_game_enabled) ||
            (impl_->stream_info.track_voice_enabled != config.audio_voice_enabled) ||
            (impl_->stream_info.track_mic_enabled != config.audio_mic_enabled);

        impl_->config = config;
        impl_->stream_info.track_game_enabled = config.audio_game_enabled;
        impl_->stream_info.track_voice_enabled = config.audio_voice_enabled;
        impl_->stream_info.track_mic_enabled = config.audio_mic_enabled;

        updated_info = impl_->stream_info;
        info_cb = impl_->on_stream_info;
    }

    if (impl_->running.load(std::memory_order_acquire)) {
        if (voice_changed && impl_->voice_rebind_event) {
            SetEvent(impl_->voice_rebind_event.get());
        }
        if (mic_changed && impl_->mic_rebind_event) {
            SetEvent(impl_->mic_rebind_event.get());
        }
    }

    if (track_flags_changed && info_cb) {
        info_cb(updated_info);
    }
}

AudioCaptureMode AudioWasapiPipeline::GetCaptureMode() const {
    return impl_->capture_mode.load(std::memory_order_acquire);
}

std::string AudioWasapiPipeline::GetFallbackNotice() const {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    return impl_->fallback_notice;
}

AudioStreamInfo AudioWasapiPipeline::GetStreamInfo() const {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    return impl_->stream_info;
}

double AudioWasapiPipeline::GetMaxClockDriftMs() const {
    return impl_->max_clock_drift_ms.load(std::memory_order_acquire);
}

std::vector<AudioDeviceInfo> AudioWasapiPipeline::EnumerateOutputDevices() {
    return EnumerateEndpoints(eRender);
}

std::vector<AudioDeviceInfo> AudioWasapiPipeline::EnumerateInputDevices() {
    return EnumerateEndpoints(eCapture);
}

void AudioWasapiPipeline::MixSourcesSoftLimit(
    const float* game_interleaved,
    const float* voice_interleaved,
    const float* mic_interleaved,
    bool game_enabled,
    bool voice_enabled,
    bool mic_enabled,
    size_t frame_count,
    uint32_t channels,
    float* out_interleaved) {
    if (!out_interleaved || frame_count == 0 || channels == 0) {
        return;
    }

    const size_t total_samples = frame_count * static_cast<size_t>(channels);
    const bool use_game = game_enabled && (game_interleaved != nullptr);
    const bool use_voice = voice_enabled && (voice_interleaved != nullptr);
    const bool use_mic = mic_enabled && (mic_interleaved != nullptr);

    auto clean_sample = [](float v) -> float {
        return std::isfinite(v) ? v : 0.0f;
    };

    for (size_t i = 0; i < total_samples; ++i) {
        float sum = 0.0f;
        if (use_game) {
            sum += clean_sample(game_interleaved[i]);
        }
        if (use_voice) {
            sum += clean_sample(voice_interleaved[i]);
        }
        if (use_mic) {
            sum += clean_sample(mic_interleaved[i]);
        }
        const float limited = std::tanh(sum);
        out_interleaved[i] = std::clamp(limited, -1.0f, 1.0f);
    }
}

} // namespace nvclip
